// Checks the HDR to SDR conversion (src/media/hdr_tone, docs/HDR_TO_SDR.md): the exact function
// against the design's worked numbers, the GPU curves against it, monotonicity, the peak rules,
// and the tags from generated clips (HDR10 / HLG in MKV / MP4, SEI 147, SDR controls).
// Development tool, never released. Exit code 0 = all checks passed, 77 = a mode needs something
// this sandbox does not have.
//
//   hdr_test [work dir]  the value checks; with a work dir, also the tag checks (needs ffmpeg)
//   hdr_test --render    also render the conversion with software Vulkan (needs a Vulkan device)

#include "media/hdr_tone.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef PIXELVR_HAVE_MEDIA
#include "media/hdr_tags.hpp"
#include "media/media_engine.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/rational.h>
#include <libswscale/swscale.h>
}
#endif

using namespace pixelvr;

namespace {

int failures = 0;
int checks = 0;

void expectTrue(const char* what, bool ok) {
    ++checks;
    if (ok) return;
    ++failures;
    std::printf("FAIL %s\n", what);
}

void expectNear(const char* what, double got, double want, double tol) {
    ++checks;
    if (std::fabs(got - want) <= tol) return;
    ++failures;
    std::printf("FAIL %s: got %.17g, want %.17g (tol %g)\n", what, got, want, tol);
}

void expectInt(const char* what, int got, int want) {
    ++checks;
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: got %d, want %d\n", what, got, want);
}

HdrInfo pq(int peak = 1000, bool bt2020 = true) {
    HdrInfo h;
    h.transfer = HdrInfo::Transfer::Pq;
    h.bt2020 = bt2020;
    h.peak = peak;
    return h;
}

HdrInfo hlg(bool bt2020 = true) {
    HdrInfo h;
    h.transfer = HdrInfo::Transfer::Hlg;
    h.bt2020 = bt2020;
    return h;
}

// The worked numbers of docs/HDR_TO_SDR.md section 2, computed at full precision by
// tools/hdr_reference.py (written independently from the standards' constants).
struct Row {
    const char* name;
    float in[3];
    float out[3];
    int code[3];  // the 8-bit codes the design's table gives
    HdrInfo hdr;
    float gain;
};

const Row kRows[] = {
    {"black", {0, 0, 0}, {0, 0, 0}, {0, 0, 0}, pq(), 1.0f},
    {"grey 1 cd/m2", {0.14994573210018022f, 0.14994573210018022f, 0.14994573210018022f},
     {0.060291098495796495f, 0.060291146533740188f, 0.060291098495796495f}, {15, 15, 15}, pq(), 1.0f},
    {"grey 5", {0.24784769746923505f, 0.24784769746923505f, 0.24784769746923505f},
     {0.17044119558811927f, 0.17044128952192336f, 0.17044119558811927f}, {43, 43, 43}, pq(), 1.0f},
    {"grey 26", {0.38003227433340558f, 0.38003227433340558f, 0.38003227433340558f},
     {0.39309284107399828f, 0.39309302777929434f, 0.39309284107399833f}, {100, 100, 100}, pq(), 1.0f},
    {"grey 100", {0.50807842151739901f, 0.50807842151739901f, 0.50807842151739901f},
     {0.72837415346013057f, 0.72837447986593273f, 0.72837415346013057f}, {186, 186, 186}, pq(), 1.0f},
    {"grey 203", {0.58068888104161087f, 0.58068888104161087f, 0.58068888104161087f},
     {0.8979982864621695f, 0.89799868354467305f, 0.8979982864621695f}, {229, 229, 229}, pq(), 1.0f},
    {"grey 400", {0.65257859756306724f, 0.65257859756306724f, 0.65257859756306724f},
     {0.97938287599184293f, 0.97938330698458198f, 0.97938287599184271f}, {250, 250, 250}, pq(), 1.0f},
    {"grey 1000", {0.75182709624704103f, 0.75182709624704103f, 0.75182709624704103f},
     {0.99999956041698235f, 0.99999999999999989f, 0.99999956041698235f}, {255, 255, 255}, pq(), 1.0f},
    {"grey 10000", {1, 1, 1},
     {0.99999956041698257f, 0.99999999999999989f, 0.99999956041698257f}, {255, 255, 255}, pq(), 1.0f},
    {"red 203", {0.58068888104161087f, 0, 0},
     {0.96593616317762654f, 0.0082226498696042292f, 0.027920905525677164f}, {246, 2, 7}, pq(), 1.0f},
    {"green 203", {0, 0.58068888104161087f, 0},
     {0.016505247518082539f, 0.9188896779890231f, 0.060744449272902463f}, {4, 234, 15}, pq(), 1.0f},
    {"blue 203", {0, 0, 0.58068888104161087f},
     {0.0010588942117889721f, 0.0058416819758904739f, 0.9169094263204538f}, {0, 1, 234}, pq(), 1.0f},
    {"red 1000", {0.75182709624704103f, 0, 0},
     {0.99999999999999989f, 0.0088965390839431235f, 0.030209169940033736f}, {255, 2, 8}, pq(), 1.0f},
    {"red 203 bt709", {0.58068888104161087f, 0, 0},
     {0.89799850486756472f, 0.052494253478175233f, 0.052494253478175233f}, {229, 13, 13}, pq(1000, false), 1.0f},
    {"warm (600,300,80)", {0.69629408567824114f, 0.62186283702260692f, 0.4858567653886785f},
     {0.99976120561025905f, 0.60520706152962755f, 0.27046296997868097f}, {255, 154, 69}, pq(), 1.0f},
    {"skin (90,60,45)", {0.4975422814819711f, 0.45775203572908835f, 0.43031320417732116f},
     {0.75813289430813691f, 0.55842036088920766f, 0.49117453803784356f}, {193, 142, 125}, pq(), 1.0f},
    {"grey 203 P4000", {0.58068888104161087f, 0.58068888104161087f, 0.58068888104161087f},
     {0.81537647811343372f, 0.81537684077019379f, 0.81537647811343372f}, {208, 208, 208}, pq(4000), 1.0f},
    {"grey 1000 P4000", {0.75182709624704103f, 0.75182709624704103f, 0.75182709624704103f},
     {0.97957695240162923f, 0.9795773834752336f, 0.97957695240162923f}, {250, 250, 250}, pq(4000), 1.0f},
    {"grey 26 darker", {0.38003227433340558f, 0.38003227433340558f, 0.38003227433340558f},
     {0.34247534829238929f, 0.34247551390706943f, 0.34247534829238929f}, {87, 87, 87}, pq(), 0.75f},
    {"grey 26 brighter", {0.38003227433340558f, 0.38003227433340558f, 0.38003227433340558f},
     {0.47556593595081048f, 0.47556615701988608f, 0.47556593595081059f}, {121, 121, 121}, pq(), 1.5f},
    {"grey 203 darker", {0.58068888104161087f, 0.58068888104161087f, 0.58068888104161087f},
     {0.85404333403604527f, 0.85404371280399072f, 0.85404333403604527f}, {218, 218, 218}, pq(), 0.75f},
    {"grey 203 brighter", {0.58068888104161087f, 0.58068888104161087f, 0.58068888104161087f},
     {0.93287872578664077f, 0.93287913740265638f, 0.93287872578664077f}, {238, 238, 238}, pq(), 1.5f},
    {"hlg grey 0.25", {0.25f, 0.25f, 0.25f},
     {0.24092057247964827f, 0.24092069577985081f, 0.24092057247964827f}, {61, 61, 61}, hlg(), 1.0f},
    {"hlg grey 0.5", {0.5f, 0.5f, 0.5f},
     {0.53684114495928059f, 0.5368413915596858f, 0.53684114495928059f}, {137, 137, 137}, hlg(), 1.0f},
    {"hlg grey 0.75", {0.75f, 0.75f, 0.75f},
     {0.89813210179297698f, 0.89813249893123703f, 0.89813210179297709f}, {229, 229, 229}, hlg(), 1.0f},
    {"hlg grey 1", {1, 1, 1},
     {0.99999956041698257f, 0.99999999999999989f, 0.99999956041698257f}, {255, 255, 255}, hlg(), 1.0f},
    {"hlg red 0.75", {0.75f, 0, 0},
     {0.93577664667636351f, 0.007651683807362729f, 0.025982127913226041f}, {239, 2, 7}, hlg(), 1.0f},
};

void valueTests() {
    // The exact function against the worked table (design section 9: 0.0002, and the 8-bit codes).
    for (const Row& row : kRows) {
        float rgb[3] = {row.in[0], row.in[1], row.in[2]};
        hdrToSdr(rgb, row.hdr, row.gain);
        for (int c = 0; c < 3; ++c) {
            char what[128];
            std::snprintf(what, sizeof(what), "%s channel %d", row.name, c);
            expectNear(what, rgb[c], row.out[c], 0.0002);
            std::snprintf(what, sizeof(what), "%s channel %d code", row.name, c);
            expectInt(what, static_cast<int>(std::lround(rgb[c] * 255.0f)), row.code[c]);
        }
    }

    // The curves against the exact function (design section 9: within 0.5 of an output code):
    // a grey ramp and random inputs, every peak and brightness step, PQ and HLG.
    std::vector<std::array<float, 3>> points;
    for (int i = 0; i <= 2000; ++i) {
        const float v = i / 2000.0f;
        points.push_back({v, v, v});
    }
    uint32_t rng = 12345;  // own LCG: the same points on every run
    for (int i = 0; i < 6000; ++i) {
        std::array<float, 3> p;
        for (float& v : p) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<float>((rng >> 8) & 0xffffff) / static_cast<float>(1 << 24);
        }
        points.push_back(p);
    }
    std::vector<float> curves(kHdrCurveSize * 4);
    for (const HdrInfo hdr : {pq(400), pq(1000), pq(4000), hlg()}) {
        for (const float gain : {0.75f, 1.0f, 1.5f}) {
            hdrBuildCurves(curves.data(), hdr, gain);
            double worst = 0.0;
            for (const auto& p : points) {
                float a[3] = {p[0], p[1], p[2]};
                float b[3] = {p[0], p[1], p[2]};
                hdrToSdr(a, hdr, gain);
                hdrToSdrCurves(b, curves.data(), hdr);
                for (int c = 0; c < 3; ++c) {
                    worst = std::max(worst, static_cast<double>(std::fabs(a[c] - b[c])) * 255.0);
                }
            }
            char what[128];
            std::snprintf(what, sizeof(what), "curves vs exact (transfer %d peak %d gain %.2f): worst %.3f codes",
                          static_cast<int>(hdr.transfer), hdr.peak, gain, worst);
            expectTrue(what, worst <= 0.5);
        }
    }

    // Grey and pure-colour ramps never go down; no NaN or negative over a 33^3 sweep; black is 0;
    // grey stays grey (the matrix rows sum to 1 within 1e-6, so not exactly).
    for (const HdrInfo hdr : {pq(400), pq(1000), pq(4000), hlg()}) {
        for (const float gain : {0.75f, 1.0f, 1.5f}) {
            for (int ramp = 0; ramp < 4; ++ramp) {
                float prev[3] = {0, 0, 0};
                bool ok = true;
                for (int i = 0; i <= 4096 && ok; ++i) {
                    const float s = i / 4096.0f;
                    float rgb[3] = {ramp == 1 ? s : 0.0f, ramp == 0 || ramp == 2 ? s : 0.0f,
                                    ramp == 3 ? s : 0.0f};
                    if (ramp == 0) rgb[0] = rgb[1] = rgb[2] = s;
                    hdrToSdr(rgb, hdr, gain);
                    for (int c = 0; c < 3; ++c) {
                        if (!(rgb[c] >= prev[c] - 1e-6f) || !std::isfinite(rgb[c])) ok = false;
                    }
                    std::memcpy(prev, rgb, sizeof(prev));
                }
                char what[128];
                std::snprintf(what, sizeof(what), "ramp %d monotonic (transfer %d peak %d gain %.2f)", ramp,
                              static_cast<int>(hdr.transfer), hdr.peak, gain);
                expectTrue(what, ok);
            }
        }
    }
    {
        bool ok = true;
        for (int r = 0; r < 33 && ok; ++r)
            for (int g = 0; g < 33 && ok; ++g)
                for (int b = 0; b < 33 && ok; ++b) {
                    float rgb[3] = {r / 32.0f, g / 32.0f, b / 32.0f};
                    hdrToSdr(rgb, pq(), 1.0f);
                    for (float v : rgb) {
                        if (!std::isfinite(v) || v < 0.0f || v > 1.0f) ok = false;
                    }
                }
        expectTrue("33^3 sweep: finite, in [0,1]", ok);
    }
    {
        float black[3] = {0, 0, 0};
        hdrToSdr(black, pq(), 1.0f);
        expectTrue("PQ black is 0", black[0] == 0.0f && black[1] == 0.0f && black[2] == 0.0f);
        hdrToSdr(black, hlg(), 1.0f);
        expectTrue("HLG black is 0", black[0] == 0.0f && black[1] == 0.0f && black[2] == 0.0f);
        float worst = 0.0f;
        for (int i = 0; i <= 4096; ++i) {
            const float s = i / 4096.0f;
            float rgb[3] = {s, s, s};
            hdrToSdr(rgb, pq(), 1.0f);
            worst = std::max(worst, std::max({rgb[0], rgb[1], rgb[2]}) - std::min({rgb[0], rgb[1], rgb[2]}));
        }
        expectNear("grey stays grey", worst, 0.0, 1e-5);
    }

    // The peak rules (section 2 step 2): missing, 0, 50, 10000, 65535, MaxCLL above the mastering max.
    expectNear("peak missing -> 1000", hdrPeakCdM2(pq(0), 1.0f), 1000.0, 1e-6);
    expectNear("peak 0 -> 1000", hdrPeakCdM2(pq(0), 1.0f), 1000.0, 1e-6);
    expectNear("peak 50 not believed -> 1000", hdrPeakCdM2(pq(hdrCombinePeak(50, 0)), 1.0f), 1000.0, 1e-6);
    expectNear("peak 10000 -> clamped 4000", hdrPeakCdM2(pq(hdrCombinePeak(10000, 0)), 1.0f), 4000.0, 1e-6);
    expectNear("peak 65535 not believed -> 1000", hdrPeakCdM2(pq(hdrCombinePeak(65535, 0)), 1.0f), 1000.0, 1e-6);
    expectInt("MaxCLL above mastering max -> the smaller", hdrCombinePeak(2000, 1000), 1000);
    expectInt("only MaxCLL", hdrCombinePeak(1500, 0), 1500);
    expectInt("only mastering max", hdrCombinePeak(0, 1200), 1200);
    expectInt("neither believed", hdrCombinePeak(50, 20000), 0);
    expectNear("HLG peak is 1000 whatever the metadata", hdrPeakCdM2(hlg(), 1.0f), 1000.0, 1e-6);
    expectNear("gain scales the peak", hdrPeakCdM2(pq(1000), 1.5f), 1500.0, 1e-6);
    expectNear("peak 100 -> clamped 400", hdrPeakCdM2(pq(100), 1.0f), 400.0, 1e-6);

    // Half float round-trip: the curve values survive the texture's format exactly.
    {
        bool ok = true;
        for (int i = 0; i < kHdrCurveSize * 4; ++i) {
            hdrBuildCurves(curves.data(), pq(), 1.0f);
            const float v = curves[i];
            if (hdrHalfToFloat(hdrFloatToHalf(v)) != v) ok = false;
        }
        expectTrue("curve values are exact half floats", ok);
        expectNear("half(1.0)", hdrHalfToFloat(hdrFloatToHalf(1.0f)), 1.0, 0.0);
        expectNear("half(0.1)", hdrHalfToFloat(hdrFloatToHalf(0.1f)), 0.0999755859375, 0.0);
        expectTrue("half(65536) is inf", std::isinf(hdrHalfToFloat(hdrFloatToHalf(65536.0f))));
        expectTrue("half(-2.5)", hdrHalfToFloat(hdrFloatToHalf(-2.5f)) == -2.5f);
    }
}

#ifdef PIXELVR_HAVE_MEDIA
// ---- The tags (docs/HDR_TO_SDR.md section 6) ------------------------------------------------

void expectTransfer(const char* what, const HdrInfo& h, HdrInfo::Transfer want) {
    ++checks;
    if (h.transfer == want) return;
    ++failures;
    std::printf("FAIL %s: got transfer %d, want %d\n", what, static_cast<int>(h.transfer),
                static_cast<int>(want));
}

// One HEVC Annex B packet with the given SEI payloads (type, bytes), for hdrScanPacket.
std::vector<uint8_t> seiPacket(std::initializer_list<std::pair<int, std::vector<uint8_t>>> payloads) {
    std::vector<uint8_t> p = {0, 0, 0, 1, 0x4E, 0x01};  // start code, prefix SEI NAL header
    for (const auto& [type, bytes] : payloads) {
        p.push_back(static_cast<uint8_t>(type));
        p.push_back(static_cast<uint8_t>(bytes.size()));
        p.insert(p.end(), bytes.begin(), bytes.end());
    }
    p.push_back(0x80);  // rbsp trailing bits
    return p;
}

void scanUnitTests() {
    // Payload 137: mastering display, max luminance u(32) at byte 16 in units of 0.0001 cd/m2.
    std::vector<uint8_t> m137(24, 0);
    const uint32_t maxLum = 10000000u;  // 1000 cd/m2
    m137[16] = static_cast<uint8_t>(maxLum >> 24);
    m137[17] = static_cast<uint8_t>(maxLum >> 16);
    m137[18] = static_cast<uint8_t>(maxLum >> 8);
    m137[19] = static_cast<uint8_t>(maxLum);
    // Payload 144: MaxCLL u(16) in cd/m2.
    std::vector<uint8_t> m144 = {0x05, 0xDC};  // 1500
    HdrSeiScan s;
    auto pkt = seiPacket({{137, m137}, {144, m144}});
    hdrScanPacket(pkt.data(), pkt.size(), 0, s);
    expectInt("SEI 137+144: mastering max", s.masteringMax, 1000);
    expectInt("SEI 137+144: MaxCLL", s.maxCll, 1500);
    expectInt("SEI 137+144: combined peak (the smaller)", s.peak(), 1000);
    expectTrue("SEI 137+144: not HLG", !s.hlg);

    // Payload 147: alternative transfer; 18 = HLG wins over the header, anything else does not.
    HdrSeiScan h;
    auto pktH = seiPacket({{147, {18}}});
    hdrScanPacket(pktH.data(), pktH.size(), 0, h);
    expectTrue("SEI 147 = 18: HLG", h.hlg);
    HdrSeiScan n;
    auto pktN = seiPacket({{147, {16}}});
    hdrScanPacket(pktN.data(), pktN.size(), 0, n);
    expectTrue("SEI 147 = 16: not HLG", !n.hlg);

    // Length-prefixed NALs (hvcC).
    std::vector<uint8_t> lp = {0, 0, 0, static_cast<uint8_t>(pktH.size() - 4)};
    lp.insert(lp.end(), pktH.begin() + 4, pktH.end());
    HdrSeiScan l;
    hdrScanPacket(lp.data(), lp.size(), 4, l);
    expectTrue("length-prefixed packet: HLG found", l.hlg);

    // Emulation prevention: the payload holds 00 00 01, written as 00 00 03 01 in the NAL.
    // The payload size counts the bytes after the 03 is removed (the RBSP), as in a real stream.
    // Payload 137: the escaped bytes sit in the primaries (skipped); max luminance is at
    // payload bytes 16..19, u(32) in units of 0.0001 cd/m2.
    const uint8_t pktE[] = {0, 0, 0, 1, 0x4E, 0x01, 137, 24,
                            0x00, 0x00, 0x03, 0x01,                    // -> 00 00 01
                            0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,  // payload bytes 3..15
                            0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
                            0x00, 0x98, 0x96, 0x80,                    // 10,000,000 -> 1000 cd/m2
                            0x01, 0x01, 0x01, 0x01, 0x80};             // min luminance, trailing bits
    HdrSeiScan e;
    hdrScanPacket(pktE, sizeof(pktE), 0, e);
    expectInt("emulation prevention: payload read after rbsp", e.masteringMax, 1000);

    // A packet without SEI changes nothing.
    HdrSeiScan z;
    const uint8_t slice[] = {0, 0, 0, 1, 0x26, 0x01, 0xAF};
    hdrScanPacket(slice, sizeof(slice), 0, z);
    expectTrue("no SEI: nothing found", !z.hlg && z.peak() == 0);
}

void frameTagUnitTests() {
    AVCodecParameters* par = avcodec_parameters_alloc();
    AVFrame* f = av_frame_alloc();
    HdrInfo stream;
    stream.transfer = HdrInfo::Transfer::Pq;
    stream.bt2020 = true;
    stream.peak = 1000;

    // Software: the frame's own tag wins (the decoder applies SEI 147).
    par->color_trc = AVCOL_TRC_BT2020_10;
    par->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = AVCOL_TRC_ARIB_STD_B67;
    f->color_primaries = AVCOL_PRI_BT2020;
    HdrInfo h = hdrFrameTags(*f, par, stream, false);
    expectTransfer("software: frame HLG wins over stream bt2020-10", h, HdrInfo::Transfer::Hlg);
    expectTrue("software: bt2020 kept", h.bt2020);
    expectInt("software: peak from the stream", h.peak, 1000);

    // Hardware: the stream's tag first, else the frame's.
    par->color_trc = AVCOL_TRC_SMPTE2084;
    f->color_trc = AVCOL_TRC_UNSPECIFIED;
    h = hdrFrameTags(*f, par, stream, true);
    expectTransfer("hardware: stream PQ wins", h, HdrInfo::Transfer::Pq);
    par->color_trc = AVCOL_TRC_UNSPECIFIED;
    stream.transfer = HdrInfo::Transfer::None;
    f->color_trc = AVCOL_TRC_ARIB_STD_B67;
    h = hdrFrameTags(*f, par, stream, true);
    expectTransfer("hardware: untagged stream -> the frame's HLG", h, HdrInfo::Transfer::Hlg);
    // A tagged stream that is not HDR still wins on hardware (the driver's values are weaker).
    par->color_trc = AVCOL_TRC_BT2020_10;
    f->color_trc = AVCOL_TRC_SMPTE2084;
    h = hdrFrameTags(*f, par, stream, true);
    expectTransfer("hardware: tagged bt2020-10 stream beats the frame's PQ", h, HdrInfo::Transfer::None);

    // Primaries: untagged with PQ / HLG is BT.2020; tagged BT.709 skips the matrix. On hardware
    // the stream's tags are returned as they are, so recompute them from `par` like the engine
    // does at open.
    par->color_trc = AVCOL_TRC_SMPTE2084;
    par->color_primaries = AVCOL_PRI_UNSPECIFIED;
    f->color_trc = AVCOL_TRC_UNSPECIFIED;
    f->color_primaries = AVCOL_PRI_UNSPECIFIED;
    stream = hdrStreamTags(par, nullptr);
    h = hdrFrameTags(*f, par, stream, true);
    expectTrue("untagged primaries with PQ: BT.2020", h.bt2020);
    par->color_primaries = AVCOL_PRI_BT709;
    stream = hdrStreamTags(par, nullptr);
    h = hdrFrameTags(*f, par, stream, true);
    expectTrue("PQ tagged BT.709: no matrix", !h.bt2020);
    par->color_primaries = AVCOL_PRI_BT2020;
    stream = hdrStreamTags(par, nullptr);
    h = hdrFrameTags(*f, par, stream, true);
    expectTrue("PQ tagged BT.2020: matrix", h.bt2020);

    // The peak in a frame's side data (the first software frame).
    av_frame_unref(f);
    AVFrameSideData* clmSd =
        av_frame_new_side_data(f, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata));
    auto* clm = reinterpret_cast<AVContentLightMetadata*>(clmSd->data);
    clm->MaxCLL = 1500;
    clm->MaxFALL = 400;
    AVFrameSideData* mdmSd = av_frame_new_side_data(f, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA,
                                                    sizeof(AVMasteringDisplayMetadata));
    auto* mdm = reinterpret_cast<AVMasteringDisplayMetadata*>(mdmSd->data);
    std::memset(mdm, 0, sizeof(*mdm));
    mdm->has_luminance = 1;
    mdm->max_luminance = av_make_q(10000000, 10000);  // 1000 cd/m2
    expectInt("frame side data: the smaller peak", hdrFramePeak(*f), 1000);

    av_frame_free(&f);
    avcodec_parameters_free(&par);
}

void dolbyUnitTests() {
    AVDOVIDecoderConfigurationRecord r{};
    r.dv_profile = 5;
    r.dv_bl_signal_compatibility_id = 0;
    expectTrue("DV profile 5, no base layer: blocked", hdrDolbyVisionNoBaseRecord(
                   reinterpret_cast<const uint8_t*>(&r), sizeof(r)));
    r.dv_profile = 10;
    expectTrue("DV profile 10, no base layer: blocked", hdrDolbyVisionNoBaseRecord(
                   reinterpret_cast<const uint8_t*>(&r), sizeof(r)));
    r.dv_profile = 5;
    r.dv_bl_signal_compatibility_id = 1;
    expectTrue("DV profile 5 with a compatible base layer: not blocked",
               !hdrDolbyVisionNoBaseRecord(reinterpret_cast<const uint8_t*>(&r), sizeof(r)));
    r.dv_profile = 8;
    r.dv_bl_signal_compatibility_id = 1;
    expectTrue("DV profile 8.1: plays through its base layer",
               !hdrDolbyVisionNoBaseRecord(reinterpret_cast<const uint8_t*>(&r), sizeof(r)));
    r.dv_profile = 7;
    r.dv_bl_signal_compatibility_id = 0;
    expectTrue("DV profile 7 with bl id 0: not the blocked shape",
               !hdrDolbyVisionNoBaseRecord(reinterpret_cast<const uint8_t*>(&r), sizeof(r)));
    expectTrue("no record: not blocked", !hdrDolbyVisionNoBaseRecord(nullptr, 0));
}

// ---- The CPU picture paths (docs/HDR_TO_SDR.md section 1) -------------------------------------

// ---- The matrix rule and the SEI 147 primaries (docs/HDR_TO_SDR.md section 6) ------------------

void matrixUnitTests() {
    AVCodecParameters* par = avcodec_parameters_alloc();
    AVFrame* f = av_frame_alloc();
    f->width = 320;
    f->height = 180;
    HdrInfo stream;  // no tags
    const int bt709 = static_cast<int>(AVCOL_SPC_BT709);
    const int bt2020 = static_cast<int>(AVCOL_SPC_BT2020_NCL);

    // Tagged: the frame's own matrix tag wins, then the stream's.
    par->color_space = AVCOL_SPC_BT2020_NCL;
    f->colorspace = AVCOL_SPC_BT709;
    expectInt("matrix: the frame's tag wins", hdrMatrixColorspace(*f, par, stream, bt709), bt709);
    f->colorspace = AVCOL_SPC_UNSPECIFIED;
    expectInt("matrix: the stream's tag when the frame has none", hdrMatrixColorspace(*f, par, stream, bt709),
              bt2020);
    par->color_space = AVCOL_SPC_UNSPECIFIED;

    // Untagged: an HDR picture is BT.2020 whatever its size (design section 6) — at 320x180 the
    // old size-based guess said BT.709.
    stream.transfer = HdrInfo::Transfer::Pq;
    expectInt("matrix: untagged PQ at 320x180 is BT.2020", hdrMatrixColorspace(*f, par, stream, bt709), bt2020);
    stream.transfer = HdrInfo::Transfer::Hlg;
    expectInt("matrix: untagged HLG at 320x180 is BT.2020", hdrMatrixColorspace(*f, par, stream, bt709), bt2020);
    // The frame's own transfer counts when the stream's does not say HDR.
    stream.transfer = HdrInfo::Transfer::None;
    f->color_trc = AVCOL_TRC_SMPTE2084;
    expectInt("matrix: untagged, the frame says PQ", hdrMatrixColorspace(*f, par, stream, bt709), bt2020);
    f->color_trc = AVCOL_TRC_UNSPECIFIED;
    // An SDR picture keeps the caller's guess (today: 10-bit UHD is BT.2020, else BT.709).
    expectInt("matrix: untagged SDR keeps the guess (BT.709)", hdrMatrixColorspace(*f, par, stream, bt709), bt709);
    expectInt("matrix: untagged SDR keeps the guess (BT.2020)", hdrMatrixColorspace(*f, par, stream, bt2020), bt2020);

    // SEI 147 says HLG: the transfer changes and the primaries are re-evaluated with it (before,
    // bt2020 was computed while the transfer was still "none", so untagged primaries stayed 709).
    par->color_primaries = AVCOL_PRI_UNSPECIFIED;
    HdrInfo h;
    hdrApplyHlgSei(h, par);
    expectTransfer("SEI 147: the transfer becomes HLG", h, HdrInfo::Transfer::Hlg);
    expectTrue("SEI 147: untagged primaries become BT.2020", h.bt2020);
    par->color_primaries = AVCOL_PRI_BT709;
    h = HdrInfo{};
    hdrApplyHlgSei(h, par);
    expectTrue("SEI 147: tagged BT.709 primaries stay BT.709", !h.bt2020);
    par->color_primaries = AVCOL_PRI_BT2020;
    h = HdrInfo{};
    hdrApplyHlgSei(h, par);
    expectTrue("SEI 147: tagged BT.2020 primaries stay BT.2020", h.bt2020);
    h = HdrInfo{};
    hdrApplyHlgSei(h, nullptr);
    expectTrue("SEI 147: no par means untagged primaries, so BT.2020", h.bt2020);

    av_frame_free(&f);
    avcodec_parameters_free(&par);
}

void pictureTagUnitTests() {
    AVFormatContext* fmt = avformat_alloc_context();
    AVStream* st = avformat_new_stream(fmt, nullptr);
    AVFrame* f = av_frame_alloc();
    AVCodecParameters* par = st->codecpar;

    // hdrMayCarrySei: only HEVC that looks HDR-ish scans; SDR BT.709 never does.
    par->codec_id = AV_CODEC_ID_HEVC;
    par->color_trc = AVCOL_TRC_SMPTE2084;
    expectTrue("HEVC PQ scans", hdrMayCarrySei(par));
    par->color_trc = AVCOL_TRC_BT2020_10;
    expectTrue("HEVC bt2020-10 scans", hdrMayCarrySei(par));
    par->color_trc = AVCOL_TRC_BT709;
    expectTrue("HEVC BT.709 never scans", !hdrMayCarrySei(par));
    par->color_trc = AVCOL_TRC_UNSPECIFIED;
    par->format = AV_PIX_FMT_YUV420P;
    expectTrue("HEVC untagged 8-bit never scans", !hdrMayCarrySei(par));
    par->format = AV_PIX_FMT_YUV420P10LE;
    expectTrue("HEVC untagged 10-bit scans", hdrMayCarrySei(par));
    par->codec_id = AV_CODEC_ID_H264;
    par->color_trc = AVCOL_TRC_SMPTE2084;
    expectTrue("H.264 never scans", !hdrMayCarrySei(par));

    // hdrSeiLenSize: hvcC extradata byte 21 holds the NAL length size minus one.
    par->codec_id = AV_CODEC_ID_HEVC;
    uint8_t ex[23] = {};
    ex[0] = 1;
    ex[21] = 3;
    par->extradata = ex;
    par->extradata_size = static_cast<int>(sizeof(ex));
    expectInt("hvcC length size 4", hdrSeiLenSize(par), 4);
    ex[21] = 0;
    expectInt("hvcC length size 1", hdrSeiLenSize(par), 1);
    par->extradata = nullptr;
    par->extradata_size = 0;
    expectInt("Annex B: length size 0", hdrSeiLenSize(par), 0);

    // hdrPictureTags: the stream's tags, the SEI scan's findings, the frame's own, the peak.
    par->color_trc = AVCOL_TRC_SMPTE2084;
    par->color_primaries = AVCOL_PRI_BT2020;
    par->format = AV_PIX_FMT_YUV420P10LE;
    f->color_trc = AVCOL_TRC_UNSPECIFIED;
    f->color_primaries = AVCOL_PRI_UNSPECIFIED;
    HdrSeiScan scan;
    HdrInfo h = hdrPictureTags(*st, *f, scan);
    expectTransfer("picture tags: stream PQ", h, HdrInfo::Transfer::Pq);
    expectTrue("picture tags: BT.2020", h.bt2020);
    expectInt("picture tags: no peak anywhere", h.peak, 0);

    scan.hlg = true;  // SEI 147 wins over the header
    par->color_trc = AVCOL_TRC_BT2020_10;
    h = hdrPictureTags(*st, *f, scan);
    expectTransfer("picture tags: SEI 147 says HLG", h, HdrInfo::Transfer::Hlg);
    // ...and the primaries are re-evaluated with HLG: untagged primaries become BT.2020.
    par->color_primaries = AVCOL_PRI_UNSPECIFIED;
    h = hdrPictureTags(*st, *f, scan);
    expectTransfer("picture tags: SEI 147 with untagged primaries says HLG", h, HdrInfo::Transfer::Hlg);
    expectTrue("picture tags: SEI 147 with untagged primaries is BT.2020", h.bt2020);
    par->color_primaries = AVCOL_PRI_BT2020;
    scan.hlg = false;

    scan.maxCll = 1500;
    scan.masteringMax = 1000;
    h = hdrPictureTags(*st, *f, scan);
    expectInt("picture tags: the SEI peak (the smaller)", h.peak, 1000);
    scan = HdrSeiScan{};

    // The peak in the frame's side data when the stream had none (the stream says PQ again).
    par->color_trc = AVCOL_TRC_SMPTE2084;
    AVFrameSideData* sd =
        av_frame_new_side_data(f, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata));
    auto* clm = reinterpret_cast<AVContentLightMetadata*>(sd->data);
    clm->MaxCLL = 800;
    clm->MaxFALL = 400;
    h = hdrPictureTags(*st, *f, scan);
    expectInt("picture tags: the frame's side-data peak", h.peak, 800);
    av_frame_unref(f);

    // Dolby Vision without a base layer: not converted, whatever the other tags say.
    AVDOVIDecoderConfigurationRecord r{};
    r.dv_profile = 5;
    r.dv_bl_signal_compatibility_id = 0;
    AVPacketSideData* psd = av_packet_side_data_new(&par->coded_side_data, &par->nb_coded_side_data,
                                                    AV_PKT_DATA_DOVI_CONF, sizeof(r), 0);
    std::memcpy(psd->data, &r, sizeof(r));
    h = hdrPictureTags(*st, *f, scan);
    expectTransfer("picture tags: DV without a base layer is not converted", h, HdrInfo::Transfer::None);

    av_frame_free(&f);
    avformat_free_context(fmt);
}

// A 10-bit grey ramp: column x holds the signal E' = x / (w - 1) as luma (limited range 64..940,
// or full range 0..1023 when `full`), neutral chroma. Vertically uniform.
AVFrame* greyRamp10(int w, int h, bool full) {
    AVFrame* f = av_frame_alloc();
    f->format = AV_PIX_FMT_YUV420P10LE;
    f->width = w;
    f->height = h;
    f->color_range = full ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    if (av_frame_get_buffer(f, 32) < 0) {
        av_frame_free(&f);
        return nullptr;
    }
    const int lo = full ? 0 : 64, hi = full ? 1023 : 940;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = f->data[0] + y * f->linesize[0];
        for (int x = 0; x < w; ++x) {
            const uint16_t v = static_cast<uint16_t>(
                std::lround(lo + (hi - lo) * (static_cast<double>(x) / (w - 1))));
            row[2 * x] = static_cast<uint8_t>(v & 0xFF);
            row[2 * x + 1] = static_cast<uint8_t>(v >> 8);
        }
    }
    for (int p = 1; p < 3; ++p) {
        for (int y = 0; y < h / 2; ++y) {
            uint8_t* row = f->data[p] + y * f->linesize[p];
            for (int x = 0; x < w / 2; ++x) {
                row[2 * x] = 0;      // 512, neutral
                row[2 * x + 1] = 2;
            }
        }
    }
    return f;
}

void scaleTests() {
    const int w = 64, h = 64;
    HdrInfo pq;
    pq.transfer = HdrInfo::Transfer::Pq;
    pq.bt2020 = true;
    pq.peak = 1000;

    // SDR: the helper's output is bit for bit the plain sws_scale call.
    {
        AVFrame* f = av_frame_alloc();
        f->format = AV_PIX_FMT_YUV420P;
        f->width = w;
        f->height = h;
        if (av_frame_get_buffer(f, 32) < 0) {
            expectTrue("the SDR frame was made", false);
            av_frame_free(&f);
        } else {
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    f->data[0][y * f->linesize[0] + x] = static_cast<uint8_t>(16 + ((x * 7 + y * 3) % 210));
            for (int p = 1; p < 3; ++p)
                for (int y = 0; y < h / 2; ++y)
                    for (int x = 0; x < w / 2; ++x)
                        f->data[p][y * f->linesize[p] + x] =
                            static_cast<uint8_t>(64 + ((x * 5 + y * 11 + p * 40) % 160));
            std::vector<uint8_t> got;
            expectTrue("SDR scale runs", scaleVideoToRgba(*f, nullptr, w, h, w, h, HdrInfo{}, 1.0f, got));
            SwsContext* sws = sws_getContext(w, h, AV_PIX_FMT_YUV420P, w, h, AV_PIX_FMT_RGBA,
                                             SWS_BILINEAR, nullptr, nullptr, nullptr);
            std::vector<uint8_t> want(static_cast<size_t>(w) * h * 4, 0);
            uint8_t* dst[4] = {want.data(), nullptr, nullptr, nullptr};
            int stride[4] = {w * 4, 0, 0, 0};
            sws_scale(sws, f->data, f->linesize, 0, h, dst, stride);
            sws_freeContext(sws);
            expectTrue("SDR scale is bit for bit the plain call", got == want);
            av_frame_free(&f);
        }
    }

    // HDR, limited and full range: byte for byte the design's steps (RGB48 with the source's
    // matrix and range, then the curves), and within 2 codes of the exact conversion.
    for (const bool full : {false, true}) {
        AVFrame* f = greyRamp10(w, h, full);
        expectTrue("the ramp frame was made", f != nullptr);
        if (!f) continue;
        std::vector<uint8_t> got;
        expectTrue("HDR scale runs", scaleVideoToRgba(*f, nullptr, w, h, w, h, pq, 1.0f, got));
        SwsContext* sws = sws_getContext(w, h, AV_PIX_FMT_YUV420P10LE, w, h, AV_PIX_FMT_RGB48LE,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
        sws_setColorspaceDetails(sws, sws_getCoefficients(SWS_CS_BT2020), full ? 1 : 0,
                                 sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
        std::vector<uint8_t> rgb48(static_cast<size_t>(w) * h * 6);
        uint8_t* dst[4] = {rgb48.data(), nullptr, nullptr, nullptr};
        int stride[4] = {w * 6, 0, 0, 0};
        sws_scale(sws, f->data, f->linesize, 0, h, dst, stride);
        sws_freeContext(sws);
        std::vector<float> curves(kHdrCurveSize * 4);
        hdrBuildCurves(curves.data(), pq, 1.0f);
        bool same = got.size() == static_cast<size_t>(w) * h * 4;
        bool grey = true, monotonic = true, near = true, rangeOk = true;
        int prev = -1;
        for (int i = 0; i < w * h; ++i) {
            float signal[3] = {
                static_cast<float>(rgb48[i * 6] | (rgb48[i * 6 + 1] << 8)) * (1.0f / 65535.0f),
                static_cast<float>(rgb48[i * 6 + 2] | (rgb48[i * 6 + 3] << 8)) * (1.0f / 65535.0f),
                static_cast<float>(rgb48[i * 6 + 4] | (rgb48[i * 6 + 5] << 8)) * (1.0f / 65535.0f),
            };
            // The range expansion itself, absolutely: column x holds the signal x / (w - 1) (both
            // ranges), and the RGB48 intermediate must carry it (sws's rounding stays under 0.01).
            const double trueSignal = static_cast<double>(i % w) / (w - 1);
            for (int c = 0; c < 3; ++c)
                if (std::fabs(signal[c] - trueSignal) > 0.01) rangeOk = false;
            float viaCurves[3] = {signal[0], signal[1], signal[2]};
            hdrToSdrCurves(viaCurves, curves.data(), pq);
            float exact[3] = {signal[0], signal[1], signal[2]};
            hdrToSdr(exact, pq, 1.0f);
            for (int c = 0; c < 3; ++c) {
                const int wantCurve = static_cast<int>(std::lround(std::clamp(viaCurves[c], 0.0f, 1.0f) * 255.0f));
                if (got[i * 4 + c] != wantCurve) same = false;
                const int wantExact = static_cast<int>(std::lround(std::clamp(exact[c], 0.0f, 1.0f) * 255.0f));
                if (std::abs(static_cast<int>(got[i * 4 + c]) - wantExact) > 2) near = false;
            }
            if (got[i * 4 + 3] != 255) same = false;
            if (std::abs(static_cast<int>(got[i * 4]) - static_cast<int>(got[i * 4 + 1])) > 1 ||
                std::abs(static_cast<int>(got[i * 4 + 1]) - static_cast<int>(got[i * 4 + 2])) > 1) grey = false;
            if (i < w) {  // the first row: the ramp never goes down
                if (prev >= 0 && got[i * 4] < prev) monotonic = false;
                prev = got[i * 4];
            }
        }
        char what[64];
        std::snprintf(what, sizeof(what), "HDR scale %s range: the design's steps byte for byte",
                      full ? "full" : "limited");
        expectTrue(what, same);
        std::snprintf(what, sizeof(what), "HDR scale %s range: within 2 codes of the exact conversion",
                      full ? "full" : "limited");
        expectTrue(what, near);
        std::snprintf(what, sizeof(what), "HDR scale %s range: grey stays grey", full ? "full" : "limited");
        expectTrue(what, grey);
        std::snprintf(what, sizeof(what), "HDR scale %s range: the ramp never goes down",
                      full ? "full" : "limited");
        expectTrue(what, monotonic);
        std::snprintf(what, sizeof(what), "HDR scale %s range: the signal reaches the curves unchanged",
                      full ? "full" : "limited");
        expectTrue(what, rangeOk);
        av_frame_free(&f);
    }

    // The curve cache: same key, same curves; another gain rebuilds them; deterministic.
    const float* c1 = hdrCurvesCached(pq, 1.0f);
    const float* c2 = hdrCurvesCached(pq, 1.0f);
    expectTrue("the curves are kept per key", c1 == c2);
    const std::vector<float> v1(c1, c1 + kHdrCurveSize * 4);
    const float* c3 = hdrCurvesCached(pq, 1.5f);
    const std::vector<float> v3(c3, c3 + kHdrCurveSize * 4);
    expectTrue("another gain changes the curves", v1 != v3);
    const float* c4 = hdrCurvesCached(pq, 1.0f);
    const std::vector<float> v4(c4, c4 + kHdrCurveSize * 4);
    expectTrue("rebuilding is deterministic", v1 == v4);
}

// ---- Generated clips -------------------------------------------------------------------------

bool run(const std::string& cmd) {
    const int rc = std::system(cmd.c_str());
    return rc == 0;
}

// The SEI 147 clip: an HEVC stream whose header says BT.2020 10-bit, with an injected
// alternative-transfer SEI saying HLG (x265 here writes no SEI 147). Annex B in, NAL inserted
// before the first slice, MP4 out (dir / outName .mp4).
bool makeHlg147(const std::string& dir, const std::string& base, const std::string& outName) {
    const std::string raw = dir + "/" + outName + ".src.h265", out = dir + "/" + outName + ".h265";
    if (!run("ffmpeg -hide_banner -loglevel error -y -i " + base + " -c copy -bsf:v hevc_mp4toannexb -f hevc " + raw))
        return false;
    FILE* f = std::fopen(raw.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> data(n);
    const bool readOk = std::fread(data.data(), 1, data.size(), f) == data.size();
    std::fclose(f);
    if (!readOk) return false;
    size_t ins = std::string::npos;
    for (size_t i = 0; i + 4 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            const int type = (data[i + 3] >> 1) & 0x3f;
            if (type < 32) { ins = i; break; }  // the first VCL NAL
        }
    }
    if (ins == std::string::npos) return false;
    const uint8_t sei[] = {0, 0, 0, 1, 0x4E, 0x01, 147, 1, 18, 0x80};
    std::vector<uint8_t> injected;
    injected.insert(injected.end(), data.begin(), data.begin() + static_cast<long>(ins));
    injected.insert(injected.end(), std::begin(sei), std::end(sei));
    injected.insert(injected.end(), data.begin() + static_cast<long>(ins), data.end());
    f = std::fopen(out.c_str(), "wb");
    if (!f) return false;
    const bool writeOk = std::fwrite(injected.data(), 1, injected.size(), f) == injected.size();
    std::fclose(f);
    return writeOk &&
           run("ffmpeg -hide_banner -loglevel error -y -fflags +genpts -f hevc -r 24 -i " + out +
               " -c copy " + dir + "/" + outName + ".mp4");
}

struct ClipExpect {
    const char* file;
    HdrInfo::Transfer streamTransfer;  // the stream's tags at open (after the SEI scan)
    int streamPeak;
    int streamBt2020 = -1;             // the stream's primaries (-1: not checked)
    HdrInfo::Transfer frameTransfer;   // the first decoded frame's tags
    int framePeak;
    bool frameBt2020;                  // BT.2020 primaries (the matrix), whatever the transfer
    int frameColorspace = -1;          // the matrix the frame is decoded with (-1: not checked)
};

void clipTests(const std::string& dir) {
    const std::string src = " -f lavfi -i testsrc2=size=320x180:rate=24:duration=2";
    const std::string pq = " -vf format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc"
                           " -c:v libx265 -x265-params 'hdr10=1:master-display=G(13250,34500)B(7500,3000)R(34000,16000)"
                           "WP(15635,16450)L(10000000,1):max-cll=1000,400' -pix_fmt yuv420p10le";
    bool ok = true;
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src + pq + " " + dir + "/hdr10.mkv");
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src + pq + " " + dir + "/hdr10.mp4");
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src +
                   " -vf format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=arib-std-b67:colorspace=bt2020nc"
                   " -c:v libx265 -x265-params hdr10=1 -pix_fmt yuv420p10le " + dir + "/hlg.mkv");
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src +
                   " -vf format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=bt2020-10:colorspace=bt2020nc"
                   " -c:v libx265 -x265-params hdr10=1 -pix_fmt yuv420p10le " + dir + "/sdr2020.mkv");
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src + " -c:v libx264 -pix_fmt yuv420p " + dir + "/sdr709.mkv");
    // A PQ clip with no matrix tag at all: untagged + PQ means BT.2020 whatever the size
    // (design section 6) — the old size-based guess said BT.709 at this size.
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src +
                   " -vf format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084"
                   " -c:v libx265 -pix_fmt yuv420p10le " + dir + "/hdr10nomatrix.mkv");
    // A "BT.2020 10-bit" clip with no primaries tag either, for the SEI 147 variant below.
    ok = ok && run("ffmpeg -hide_banner -loglevel error -y" + src +
                   " -vf format=yuv420p10le,setparams=color_trc=bt2020-10"
                   " -c:v libx265 -pix_fmt yuv420p10le " + dir + "/bt2020_10_nopri.mkv");
    ok = ok && makeHlg147(dir, dir + "/sdr2020.mkv", "hlg147");
    // SEI 147 on a header with no primaries tag: HLG wins, and the untagged primaries become
    // BT.2020 with it (before, bt2020 was computed while the transfer was still "none").
    ok = ok && makeHlg147(dir, dir + "/bt2020_10_nopri.mkv", "hlg147nopri");
    expectTrue("the clips were made", ok);
    if (!ok) return;

    // What each clip must say. The peak metadata of these x265 clips sits in the frames' side
    // data only, so the open-time SEI scan is what finds it (peak 1000 for the HDR10 clips).
    const ClipExpect kClips[] = {
        {"hdr10.mkv", HdrInfo::Transfer::Pq, 1000, -1, HdrInfo::Transfer::Pq, 1000, true, -1},
        {"hdr10.mp4", HdrInfo::Transfer::Pq, 1000, -1, HdrInfo::Transfer::Pq, 1000, true, -1},
        {"hlg.mkv", HdrInfo::Transfer::Hlg, 0, -1, HdrInfo::Transfer::Hlg, 0, true, -1},
        {"hlg147.mp4", HdrInfo::Transfer::Hlg, 0, 1, HdrInfo::Transfer::Hlg, 0, true, -1},  // SEI 147 wins over the header
        // Untagged matrix + PQ: BT.2020 whatever the size (AVCOL_SPC_BT2020_NCL = 9).
        {"hdr10nomatrix.mkv", HdrInfo::Transfer::Pq, 0, -1, HdrInfo::Transfer::Pq, 0, true,
         static_cast<int>(AVCOL_SPC_BT2020_NCL)},
        // SEI 147 with untagged primaries: the stream's primaries become BT.2020 with HLG.
        {"hlg147nopri.mp4", HdrInfo::Transfer::Hlg, 0, 1, HdrInfo::Transfer::Hlg, 0, true, -1},
        // BT.2020 10-bit SDR: BT.2020 primaries, but no HDR transfer, so never converted.
        {"sdr2020.mkv", HdrInfo::Transfer::None, 0, -1, HdrInfo::Transfer::None, 0, true, -1},
        {"sdr709.mkv", HdrInfo::Transfer::None, 0, -1, HdrInfo::Transfer::None, 0, false, -1},
    };
    for (const ClipExpect& c : kClips) {
        const std::string path = dir + "/" + c.file;
        MediaEngine e;
        if (!e.open(path)) {
            ++checks;
            ++failures;
            std::printf("FAIL %s: open: %s\n", c.file, e.lastError().c_str());
            continue;
        }
        char what[128];
        std::snprintf(what, sizeof(what), "%s: stream transfer", c.file);
        expectTransfer(what, e.hdrTags(), c.streamTransfer);
        std::snprintf(what, sizeof(what), "%s: stream peak", c.file);
        expectInt(what, e.hdrTags().peak, c.streamPeak);
        if (c.streamBt2020 >= 0) {
            std::snprintf(what, sizeof(what), "%s: stream primaries", c.file);
            expectTrue(what, e.hdrTags().bt2020 == (c.streamBt2020 == 1));
        }
        expectTrue("no Dolby Vision in these clips", !e.dolbyVisionNoBaseLayer());
        // The first decoded frame (software decode here): its own tags.
        e.setMuted(true);
        VideoFrame f;
        const auto t0 = std::chrono::steady_clock::now();
        while (f.serial == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(4)) {
            e.latestFrame(f);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        std::snprintf(what, sizeof(what), "%s: a frame arrived", c.file);
        expectTrue(what, f.serial != 0);
        if (f.serial != 0) {
            std::snprintf(what, sizeof(what), "%s: frame transfer", c.file);
            expectTransfer(what, f.hdr, c.frameTransfer);
            std::snprintf(what, sizeof(what), "%s: frame peak", c.file);
            expectInt(what, f.hdr.peak, c.framePeak);
            std::snprintf(what, sizeof(what), "%s: frame primaries", c.file);
            expectTrue(what, f.hdr.bt2020 == c.frameBt2020);
            if (c.frameColorspace >= 0) {
                std::snprintf(what, sizeof(what), "%s: frame matrix", c.file);
                expectInt(what, f.colorspace, c.frameColorspace);
            }
        }
        e.close();
    }
}

// A transport stream with B-frames: the scan of the first packets at open must go back to the very first
// keyframe (a .ts is searched by decoding time, so the start time alone lands after it). A still picture:
// the first one shown is the same as from the .mkv, and it is there at once, not at the next keyframe.
void transportStreamTests(const std::string& dir) {
    struct Clip { const char* name; const char* rate; const char* format; };
    const Clip clips[] = {
        {"ts24hdr", "24", "format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc"},
        {"ts50sdr", "50", "format=yuv420p"},  // (the scan for frame-sequential 3D, from 40 fps on)
        {"ts50hdr", "50", "format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc"},
    };
    for (const Clip& c : clips) {
        const std::string base = dir + "/" + c.name;
        const bool made =
            run(std::string("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x180:rate=1:duration=1 -vf "
                            "loop=loop=-1:size=1,fps=") + c.rate + "," + c.format +
                " -t 5 -c:v libx265 -x265-params 'keyint=100:min-keyint=100:scenecut=0:bframes=4:log-level=error' " + base + ".mkv") &&
            run("ffmpeg -hide_banner -loglevel error -y -i " + base + ".mkv -c copy " + base + ".ts") &&
            run("ffmpeg -hide_banner -loglevel error -y -i " + base + ".mkv -c copy " + base + ".m2ts");
        expectTrue((std::string(c.name) + ": the clips were made").c_str(), made);
        if (!made) continue;
        std::vector<uint8_t> want;
        for (const char* ext : {".mkv", ".ts", ".m2ts"}) {
            MediaEngine e;
            VideoFrame f;
            const bool open = e.open(base + ext);
            e.setMuted(true);
            const auto t0 = std::chrono::steady_clock::now();
            while (open && f.serial == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(6)) {
                e.latestFrame(f);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            const std::string what = std::string(c.name) + ext;
            expectTrue((what + ": a frame arrived").c_str(), f.serial != 0 && !f.y.empty());
            if (want.empty()) want.assign(f.y.begin(), f.y.end());
            double diff = 255.0;
            if (f.y.size() == want.size() && !want.empty()) {
                diff = 0.0;
                for (std::size_t i = 0; i < want.size(); ++i) diff += std::abs(static_cast<int>(f.y[i]) - want[i]);
                diff /= static_cast<double>(want.size());
            }
            expectNear((what + ": the first picture is whole").c_str(), diff, 0.0, 1.5);
            // (A .ts starts at about 1.4 s, a .m2ts too; the second keyframe is 2 s or more after the first.)
            const double start = std::string(ext) == ".mkv" ? 0.0 : 1.4;
            expectTrue((what + ": from the first keyframe on").c_str(), f.pts < start + 0.5);
            e.close();
        }
    }
}
#endif  // PIXELVR_HAVE_MEDIA

}  // namespace

int main(int argc, char** argv) {
    bool render = false;
    std::string workDir;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--render") == 0) render = true;
        else if (argv[i][0] != '-') workDir = argv[i];
    }
    valueTests();
#ifdef PIXELVR_HAVE_MEDIA
    scanUnitTests();
    frameTagUnitTests();
    dolbyUnitTests();
    matrixUnitTests();
    pictureTagUnitTests();
    scaleTests();
    if (!workDir.empty()) {
        if (std::system("command -v ffmpeg >/dev/null 2>&1") != 0) {
            std::printf("SKIP no ffmpeg, cannot make the clips\n");
            return 77;
        }
        clipTests(workDir);
        transportStreamTests(workDir);
    }
#endif
    if (render) {
        std::printf("SKIP --render not built yet\n");
        return 77;
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
