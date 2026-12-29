#pragma once

#include <cstdint>

// HDR to SDR conversion (docs/HDR_TO_SDR.md). The formulas are from the published standards:
// SMPTE ST 2084 / BT.2100 (PQ and HLG curves), BT.2390 (the tone curve), BT.2087 / BT.2407
// (the BT.2020 -> BT.709 matrix), BT.2408 (203 cd/m2 reference white). No code was copied.

namespace pixelvr {

// The HDR tags of a video stream or frame (design section 6). Default: none, and a file without
// a PQ or HLG tag is never converted.
struct HdrInfo {
    enum class Transfer : uint8_t { None = 0, Pq, Hlg };
    Transfer transfer = Transfer::None;
    bool bt2020 = false;  // primaries BT.2020: the 2020 -> 709 matrix runs (else BT.709)
    int peak = 0;         // source peak in cd/m2 (MaxCLL / mastering display); 0 = unknown
    bool active() const { return transfer != Transfer::None; }
    bool operator==(const HdrInfo&) const = default;
};

// The peak the conversion uses (section 2 step 2): HLG 1000; PQ the metadata peak believed only
// in 100..10000, clamped to 400..4000, unknown 1000. `gain` scales it (step 5).
float hdrPeakCdM2(const HdrInfo& hdr, float gain);
// Combines the two peak metadata values: each believed only in 100..10000, both -> the smaller,
// one -> that one, none -> 0 (unknown).
int hdrCombinePeak(int maxCll, int masteringMax);

// The conversion (section 2), exact formulas; the CPU picture paths and the tests use it.
// `rgb`: signal R'G'B' in 0..1 after the YCbCr matrix and range, in/out (SDR R'G'B', sRGB curve).
// `gain`: the brightness setting, 0.75 / 1 / 1.5.
void hdrToSdr(float rgb[3], const HdrInfo& hdr, float gain);

// Section 3: the four 1D curves as the GPU holds them, one 1024x1 R16G16B16A16_SFLOAT texture.
// Entry i, channel c is `out[i * 4 + c]` (R = to light, G = tone scale, B = encode,
// A = HLG system gamma). Values are rounded to half precision, as the texture stores them.
inline constexpr int kHdrCurveSize = 1024;
void hdrBuildCurves(float* out, const HdrInfo& hdr, float gain);

// The curves for `hdr` at `gain` (kHdrCurveSize * 4 floats, as hdrBuildCurves makes them), built on
// first use on this thread and kept until the key changes. The CPU picture paths run per frame or
// per model pixel; rebuilding the curves every time would cost thousands of pow calls.
const float* hdrCurvesCached(const HdrInfo& hdr, float gain);

// The same conversion evaluated through the curves, as the GPU shaders do it (linear filtering
// between entries). Used by the CPU picture paths so a thumbnail matches the screen, and by the
// tests to compare the curves against the exact function. `curves`: what hdrBuildCurves made.
void hdrToSdrCurves(float rgb[3], const float* curves, const HdrInfo& hdr);

// Half float <-> float (the curve texture is R16G16B16A16_SFLOAT), round to nearest even.
uint16_t hdrFloatToHalf(float value);
float hdrHalfToFloat(uint16_t half);

}  // namespace pixelvr
