#include "media/stereo_detect.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/spherical.h>
#include <libavutil/stereo3d.h>
#include <libswscale/swscale.h>
}

namespace pixelvr {

FormatHint formatFromMetadata(const AVStream* stream) {
    FormatHint hint;
    if (!stream || !stream->codecpar) return hint;
    const AVCodecParameters* cp = stream->codecpar;
    if (const AVPacketSideData* sd =
            av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_STEREO3D)) {
        const auto* s3d = reinterpret_cast<const AVStereo3D*>(sd->data);
        switch (s3d->type) {
            case AV_STEREO3D_2D: hint.stereo = 0; break;
            case AV_STEREO3D_SIDEBYSIDE:
            case AV_STEREO3D_SIDEBYSIDE_QUINCUNX: hint.stereo = 1; break;
            case AV_STEREO3D_TOPBOTTOM: hint.stereo = 2; break;
            default: break;  // frame / line / column interleaving: not supported
        }
        hint.rightFirst = hint.stereo > 0 && (s3d->flags & AV_STEREO3D_FLAG_INVERT) != 0;
    }
    if (const AVPacketSideData* sd =
            av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_SPHERICAL)) {
        const auto* sph = reinterpret_cast<const AVSphericalMapping*>(sd->data);
        if (sph->projection == AV_SPHERICAL_EQUIRECTANGULAR || sph->projection == AV_SPHERICAL_EQUIRECTANGULAR_TILE) {
            // Bounds crop the sphere (0.32 fixed point): half the width = 180.
            const double l = static_cast<double>(sph->bound_left) / 4294967296.0;
            const double r = static_cast<double>(sph->bound_right) / 4294967296.0;
            const double t = static_cast<double>(sph->bound_top) / 4294967296.0;
            const double b = static_cast<double>(sph->bound_bottom) / 4294967296.0;
            // Centred bounds (left = right, top = bottom, within a degree) under 300° across say the
            // real span: keep it instead of stretching everything to 180 (or counting 220° as 360).
            const double hSpan = 1.0 - l - r;
            if (std::abs(l - r) <= 1.0 / 360.0 && std::abs(t - b) <= 1.0 / 180.0 && hSpan * 360.0 < 300.0) {
                hint.projection = 2;
                hint.hAngle = static_cast<int>(std::lround(hSpan * 360.0));
                hint.vAngle = static_cast<int>(std::lround((1.0 - t - b) * 180.0));
            } else {
                // Otherwise exactly what the player did before: cropped over 0.4 = a 180, else 360.
                hint.projection = (l + r) > 0.4 ? 2 : 1;
            }
        }
    }
    return hint;
}

int stereoFromPicture(const AVFrame* frame, float* scores) {
    if (!frame || frame->width < 64 || frame->height < 36) return -1;
    constexpr int W = 192, H = 108;
    SwsContext* sws = sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), W, H,
                                     AV_PIX_FMT_GRAY8, SWS_AREA, nullptr, nullptr, nullptr);
    if (!sws) return -1;
    std::vector<uint8_t> g(static_cast<size_t>(W) * H);
    uint8_t* dst[4] = {g.data(), nullptr, nullptr, nullptr};
    int dstStride[4] = {W, 0, 0, 0};
    sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, dstStride);
    sws_freeContext(sws);
    auto at = [&](int x, int y) { return static_cast<int>(g[static_cast<size_t>(y) * W + x]); };

    // Detail: mean absolute deviation from the mean (flat / black frames can't tell).
    double mean = 0.0;
    for (uint8_t v : g) mean += v;
    mean /= static_cast<double>(g.size());
    double dev = 0.0;
    for (uint8_t v : g) dev += std::abs(v - mean);
    dev /= static_cast<double>(g.size());
    if (dev < 10.0) return -1;

    // Smallest mean difference between two half-images, trying small
    // horizontal shifts (the disparity between the eyes).
    auto halfDiff = [&](bool sideBySide) {
        const int hw = sideBySide ? W / 2 : W;
        const int hh = sideBySide ? H : H / 2;
        const int ox = sideBySide ? W / 2 : 0;
        const int oy = sideBySide ? 0 : H / 2;
        double best = 1e9;
        for (int s = -6; s <= 6; ++s) {
            double sum = 0.0;
            int n = 0;
            for (int y = 2; y < hh - 2; ++y) {
                for (int x = 8; x < hw - 8; ++x) {
                    sum += std::abs(at(x, y) - at(x + ox + s, y + oy));
                    ++n;
                }
            }
            best = std::min(best, sum / std::max(n, 1));
        }
        return best / dev;  // relative to the picture's own contrast
    };
    const double sbs = halfDiff(true);
    const double tb = halfDiff(false);
    if (scores) {
        scores[0] = static_cast<float>(sbs);
        scores[1] = static_cast<float>(tb);
    }
    // A clear match that clearly beats the other layout.
    // Measured: stereo pairs ~0.05-0.25 against ~1.2-1.6 for the other
    // layout; normal video ~0.7-1.4 for both.
    constexpr double kMatch = 0.30;
    if (sbs < kMatch && sbs * 2.5 < tb) return 1;
    if (tb < kMatch && tb * 2.5 < sbs) return 2;
    return 0;
}

bool nameSays3dVertical(const std::string& n) {
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    for (size_t at = n.find("3dv"); at != std::string::npos; at = n.find("3dv", at + 1)) {
        if ((at == 0 || !word(n[at - 1])) && (at + 3 == n.size() || !word(n[at + 3]))) return true;
    }
    return false;
}

int stereoFromName(const std::string& n) {
    auto has = [&n](const char* t) { return n.find(t) != std::string::npos; };
    // (Bare "tb" / "ou" would match "youtube" or "tour": only with a separator, as the player does.)
    if (has("_tb") || has("-tb") || has("_ou") || has("overunder") ||
        has("over-under") || has("htab") || has("h-tab") || nameSays3dVertical(n)) {
        return 2;
    }
    if (has("sbs") || has("_lr") || has("sidebyside") || has("side-by-side") || has("3d")) return 1;
    if (has("vr180") || has("180vr") || has("180x180") || has("fisheye")) return 1;  // VR180 is side-by-side
    return -1;
}

}  // namespace pixelvr
