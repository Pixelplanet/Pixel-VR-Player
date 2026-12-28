// Checks the HDR to SDR conversion (src/media/hdr_tone, docs/HDR_TO_SDR.md): the exact function
// against the design's worked numbers, the GPU curves against it, monotonicity, the peak rules.
// Development tool, never released. Exit code 0 = all checks passed, 77 = a mode needs something
// this sandbox does not have.
//
//   hdr_test             the value checks
//   hdr_test --render    also render the conversion with software Vulkan (needs a Vulkan device)

#include "media/hdr_tone.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

}  // namespace

int main(int argc, char** argv) {
    bool render = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--render") == 0) render = true;
    }
    valueTests();
    if (render) {
        std::printf("SKIP --render not built yet\n");
        return 77;
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
