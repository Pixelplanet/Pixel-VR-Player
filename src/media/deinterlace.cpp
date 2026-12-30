#include "media/deinterlace.hpp"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

namespace pixelvr {

namespace {

// The mean comb score of one 16-sample block of a filled row, from up to four samples (sample units).
template <typename T>
int blockScore(const T* row, const T* up1, const T* dn1, const T* up2, const T* dn2, int x0, int bw) {
    int sum = 0;
    for (int k = 0; k < 4; ++k) {
        const int x = x0 + (k * bw) / 4;
        sum += deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
    }
    return sum / 4;
}

// The five direction candidates of the search, in tie-break order (straight first, then the near
// diagonals): the first minimum wins.
constexpr int kDirs[5] = {0, 1, -1, 2, -2};

// One sample of a filled row, interpolated between the kept field's rows above and below, along the
// direction in which those two rows agree most (against stair steps on moving edges). Clamped at the
// row's ends.
template <typename T>
inline T interpolateSample(const T* up1, const T* dn1, int x, int w) {
    int bestA = 0, bestB = 0, bestDiff = 0;
    for (int k = 0; k < 5; ++k) {
        const int d = kDirs[k];
        const int xa = std::clamp(x - d, 0, w - 1);
        const int xb = std::clamp(x + d, 0, w - 1);
        const int a = up1[xa], b = dn1[xb];
        const int diff = a > b ? a - b : b - a;
        if (k == 0 || diff < bestDiff) {
            bestDiff = diff;
            bestA = a;
            bestB = b;
        }
    }
    return static_cast<T>((bestA + bestB + 1) >> 1);
}

// The same for a run inside the row (no clamping needed there). The five candidates are written out
// and the whole loop is branchless, so the compiler vectorises it across samples (NEON on the headset,
// SSE/AVX here); the tie-break order is the same as interpolateSample's, so both give the same picture.
template <typename T>
void interpolateBlock(const T* up1, const T* dn1, T* out, int x0, int bw, int w) {
    const int end = x0 + bw;
    int x = x0;
    for (; x < end && x < 2; ++x) out[x] = interpolateSample(up1, dn1, x, w);
    const int midEnd = std::min(end, w - 2);
    for (; x < midEnd; ++x) {
        const int a0 = up1[x],     b0 = dn1[x];
        const int a1 = up1[x - 1], b1 = dn1[x + 1];
        const int a2 = up1[x + 1], b2 = dn1[x - 1];
        const int a3 = up1[x - 2], b3 = dn1[x + 2];
        const int a4 = up1[x + 2], b4 = dn1[x - 2];
        const int d0 = a0 > b0 ? a0 - b0 : b0 - a0;
        const int d1 = a1 > b1 ? a1 - b1 : b1 - a1;
        const int d2 = a2 > b2 ? a2 - b2 : b2 - a2;
        const int d3 = a3 > b3 ? a3 - b3 : b3 - a3;
        const int d4 = a4 > b4 ? a4 - b4 : b4 - a4;
        int bestA = a0, bestB = b0, bestD = d0;
        if (d1 < bestD) { bestD = d1; bestA = a1; bestB = b1; }
        if (d2 < bestD) { bestD = d2; bestA = a2; bestB = b2; }
        if (d3 < bestD) { bestD = d3; bestA = a3; bestB = b3; }
        if (d4 < bestD) { bestD = d4; bestA = a4; bestB = b4; }
        out[x] = static_cast<T>((bestA + bestB + 1) >> 1);
    }
    for (; x < end; ++x) out[x] = interpolateSample(up1, dn1, x, w);
}

// Within a block that scored above the still threshold, each sample decides for itself: a sample whose
// own comb score is at most the threshold keeps its woven value (still detail stays bit for bit, even
// inside a moving block - a still line that crosses a moving edge survives except at the crossing
// itself); the runs of samples that really comb are interpolated with the vectorised block search.
// The scores go into a plain array first: a counted loop over contiguous samples is what the compiler
// vectorises, the run walk below is at most 16 steps.
template <typename T>
void interpolateBlockAdaptive(const T* row, const T* up1, const T* dn1, const T* up2, const T* dn2,
                              T* out, int x0, int bw, int w, int stillThreshold) {
    int score[16];
    for (int i = 0; i < bw; ++i) {
        const int x = x0 + i;
        score[i] = deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
    }
    int i = 0;
    while (i < bw) {
        while (i < bw && score[i] <= stillThreshold) ++i;
        const int runStart = i;
        while (i < bw && score[i] > stillThreshold) ++i;
        if (i > runStart) interpolateBlock(up1, dn1, out, x0 + runStart, i - runStart, w);
    }
}

// The comb score of a plane, sampled (every other filled row, every fourth block), in sample units.
template <typename T>
double planeScore(const T* src, ptrdiff_t stride, int w, int h, int keepParity) {
    const int fillParity = keepParity ^ 1;
    double sum = 0.0;
    long count = 0;
    for (int y = fillParity; y < h; y += 4) {
        const T* row = src + static_cast<ptrdiff_t>(y) * stride;
        const T* up1 = src + static_cast<ptrdiff_t>(y > 0 ? y - 1 : 1) * stride;
        const T* dn1 = src + static_cast<ptrdiff_t>(y + 1 < h ? y + 1 : y - 1) * stride;
        const T* up2 = src + static_cast<ptrdiff_t>(y >= 2 ? y - 2 : y) * stride;
        const T* dn2 = src + static_cast<ptrdiff_t>(y + 2 < h ? y + 2 : y) * stride;
        for (int x0 = 0; x0 < w; x0 += 64) {
            sum += blockScore(row, up1, dn1, up2, dn2, x0, std::min(16, w - x0));
            ++count;
        }
    }
    return count > 0 ? sum / static_cast<double>(count) : 0.0;
}

// Deinterlaces one plane into dst (same geometry as src): the whole plane is copied first, so kept
// rows and still blocks stay verbatim (full detail); only moving blocks of the filled rows are
// overwritten with the directional interpolation.
template <typename T>
void deinterlacePlane(const T* src, ptrdiff_t sStride, T* dst, ptrdiff_t dStride, int w, int h,
                      int keepParity, int stillThreshold) {
    for (int y = 0; y < h; ++y) {
        std::memcpy(dst + static_cast<ptrdiff_t>(y) * dStride, src + static_cast<ptrdiff_t>(y) * sStride,
                    static_cast<size_t>(w) * sizeof(T));
    }
    const int fillParity = keepParity ^ 1;
    for (int y = fillParity; y < h; y += 2) {
        const T* row = src + static_cast<ptrdiff_t>(y) * sStride;
        const T* up1 = src + static_cast<ptrdiff_t>(y > 0 ? y - 1 : 1) * sStride;
        const T* dn1 = src + static_cast<ptrdiff_t>(y + 1 < h ? y + 1 : y - 1) * sStride;
        const T* up2 = src + static_cast<ptrdiff_t>(y >= 2 ? y - 2 : y) * sStride;
        const T* dn2 = src + static_cast<ptrdiff_t>(y + 2 < h ? y + 2 : y) * sStride;
        T* out = dst + static_cast<ptrdiff_t>(y) * dStride;
        for (int x0 = 0; x0 < w; x0 += 16) {
            const int bw = std::min(16, w - x0);
            if (blockScore(row, up1, dn1, up2, dn2, x0, bw) > stillThreshold) {
                interpolateBlockAdaptive(row, up1, dn1, up2, dn2, out, x0, bw, w, stillThreshold);
            }
        }
    }
}

// A supported picture: planar YUV, three planes of the same 8- or 16-bit-sample depth, little endian,
// no alpha / palette / RGB. Everything else is returned unchanged (as before this existed).
bool planarYuvOk(const AVPixFmtDescriptor* desc, const AVFrame* in) {
    if (desc == nullptr) return false;
    if ((desc->flags & AV_PIX_FMT_FLAG_PLANAR) == 0) return false;
    if ((desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_PAL |
                        AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BE)) != 0) {
        return false;
    }
    if (desc->nb_components != 3) return false;
    const int step = desc->comp[0].step;
    if (step != 1 && step != 2) return false;
    if (desc->comp[0].depth < 8 || desc->comp[0].depth > step * 8) return false;
    for (int p = 0; p < 3; ++p) {
        if (in->data[p] == nullptr || desc->comp[p].step != step || desc->comp[p].depth != desc->comp[0].depth) {
            return false;
        }
        if (in->linesize[p] % step != 0) return false;
    }
    return true;
}

inline int ceilShift(int v, int log2) { return log2 > 0 ? (v + (1 << log2) - 1) >> log2 : v; }

}  // namespace

struct Deinterlacer::Impl {
    deinterlace::CombGate gate;
    Stats stats;
};

Deinterlacer::Deinterlacer() : impl_(new Impl) {}
Deinterlacer::~Deinterlacer() { delete impl_; }

void Deinterlacer::reset() { impl_->gate.reset(); }

Deinterlacer::Stats Deinterlacer::stats() const { return impl_->stats; }

const AVFrame* Deinterlacer::process(const AVFrame* in, AVFrame* work) {
    Impl& im = *impl_;
    ++im.stats.seen;
    if (in == nullptr || work == nullptr || in->data[0] == nullptr) return in;
    if (in->format == AV_PIX_FMT_DRM_PRIME) return in;  // hardware pictures are never touched
    if ((in->flags & AV_FRAME_FLAG_INTERLACED) == 0) {
        im.gate.reset();  // progressive: no cost, and the comb memory starts over
        return in;
    }
    ++im.stats.marked;
    const int w = in->width, h = in->height;
    if (w < 2 || h < 2) return in;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(in->format));
    if (!planarYuvOk(desc, in)) return in;
    const int depth = desc->comp[0].depth;
    const int step = desc->comp[0].step;
    const int scale = depth > 8 ? 1 << (depth - 8) : 1;
    const double maxValue = static_cast<double>((1u << depth) - 1u);
    const int keepParity = (in->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0 ? 0 : 1;

    // The comb check on the luma plane (sampled), then the memory's decision.
    double score = 0.0;
    if (step == 1) {
        score = planeScore<uint8_t>(in->data[0], in->linesize[0], w, h, keepParity) / maxValue;
    } else {
        score = planeScore<uint16_t>(reinterpret_cast<const uint16_t*>(in->data[0]),
                                     in->linesize[0] / 2, w, h, keepParity) /
                maxValue;
    }
    im.stats.lastScore = score;
    const bool active = im.gate.accept(static_cast<float>(score));
    im.stats.active = active;
    if (!active) return in;  // really progressive: bit for bit unchanged

    if (work->data[0] == nullptr || work->format != in->format || work->width != w || work->height != h) {
        av_frame_unref(work);
        work->format = in->format;
        work->width = w;
        work->height = h;
        if (av_frame_get_buffer(work, 0) < 0) return in;
    }
    av_frame_copy_props(work, in);
    work->flags &= ~(AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST);

    const int stillThreshold = deinterlace::kStillBlockScore * scale;
    for (int p = 0; p < 3; ++p) {
        const int pw = p == 0 ? w : ceilShift(w, desc->log2_chroma_w);
        const int ph = p == 0 ? h : ceilShift(h, desc->log2_chroma_h);
        if (pw < 1 || ph < 1) continue;
        if (step == 1) {
            deinterlacePlane<uint8_t>(in->data[p], in->linesize[p], work->data[p], work->linesize[p], pw, ph,
                                      keepParity, stillThreshold);
        } else {
            deinterlacePlane<uint16_t>(reinterpret_cast<const uint16_t*>(in->data[p]), in->linesize[p] / 2,
                                       reinterpret_cast<uint16_t*>(work->data[p]), work->linesize[p] / 2, pw, ph,
                                       keepParity, stillThreshold);
        }
    }
    ++im.stats.deinterlaced;
    return work;
}

}  // namespace pixelvr
