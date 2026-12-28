#include "media/hdr_tone.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace pixelvr {

namespace {

// SMPTE ST 2084 / BT.2100 table 4 (PQ)
constexpr double kM1 = 2610.0 / 16384.0;
constexpr double kM2 = 2523.0 / 32.0;
constexpr double kC1 = 3424.0 / 4096.0;
constexpr double kC2 = 2413.0 / 128.0;
constexpr double kC3 = 2392.0 / 128.0;
// BT.2100 table 5 (HLG)
constexpr double kHa = 0.17883277;
constexpr double kHb = 1.0 - 4.0 * kHa;
constexpr double kHc = 0.559910729529562;  // 0.5 - a * ln(4a)
// BT.2408: the HDR reference white, what SDR white (code 255) shows.
constexpr double kWhite = 203.0;
// The largest light value (in units of kWhite) the tone scale curve covers (section 3).
constexpr double kMaxLight = 128.0;
// BT.2087 / BT.2407: BT.2020 -> BT.709, in light.
constexpr double kTo709[3][3] = {
    {1.660491, -0.587641, -0.072850},
    {-0.124550, 1.132900, -0.008349},
    {-0.018151, -0.100579, 1.118730},
};

double pqEotf(double e) {
    const double p = std::pow(std::max(e, 0.0), 1.0 / kM2);
    return 10000.0 * std::pow(std::max(p - kC1, 0.0) / (kC2 - kC3 * p), 1.0 / kM1);
}

double pqInv(double nits) {
    const double p = std::pow(std::max(nits, 0.0) / 10000.0, kM1);
    return std::pow((kC1 + kC2 * p) / (1.0 + kC3 * p), kM2);
}

// HLG inverse OETF: signal -> scene light.
double hlgToScene(double v) {
    return v <= 0.5 ? v * v / 3.0 : (std::exp((v - kHc) / kHa) + kHb) / 12.0;
}

// BT.2390 EETF: source black 0, target black 0, target peak kWhite, source peak `peak`.
double eetf(double nits, double peak) {
    const double src = pqInv(peak);
    double e1 = std::min(pqInv(nits) / src, 1.0);
    const double top = pqInv(kWhite) / src;
    const double ks = 1.5 * top - 0.5;
    if (e1 > ks) {
        const double t = (e1 - ks) / (1.0 - ks);
        const double t2 = t * t, t3 = t2 * t;
        e1 = (2.0 * t3 - 3.0 * t2 + 1.0) * ks + (t3 - 2.0 * t2 + t) * (1.0 - ks) +
             (-2.0 * t3 + 3.0 * t2) * top;
    }
    return pqEotf(e1 * src);
}

double srgbInv(double v) {
    return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
}

// Step 4: a channel far below the luminance (towards or past zero) is compressed, so it never
// goes negative. Only that channel changes; the knee d = 0.95 is ours (not a standard).
void softGamut(double (&c)[3]) {
    const double y = 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
    if (y <= 1e-6) {
        c[0] = c[1] = c[2] = 0.0;
        return;
    }
    constexpr double kKnee = 0.95;
    for (double& v : c) {
        const double d = (y - v) / y;  // 0 = grey, 1 = this channel is zero, above 1 = outside
        if (d > kKnee) {
            const double x = (d - kKnee) / (1.0 - kKnee);
            v = y * (1.0 - (kKnee + (1.0 - kKnee) * x / (1.0 + x)));
        }
    }
}

// Steps 1-2: signal R'G'B' -> display light in cd/m2, source primaries.
void toLight(double (&c)[3], HdrInfo::Transfer transfer) {
    if (transfer == HdrInfo::Transfer::Pq) {
        for (double& v : c) v = pqEotf(v);
        return;
    }
    for (double& v : c) v = hlgToScene(v);
    const double ys = 0.2627 * c[0] + 0.6780 * c[1] + 0.0593 * c[2];
    const double k = ys > 0.0 ? 1000.0 * std::pow(ys, 0.2) : 0.0;  // system gamma 1.2 at 1000 cd/m2
    for (double& v : c) v *= k;
}

// One curve fetch: linear filtering between the entries, as the GPU sampler does.
// `curves` is the interleaved texture content (entry i, channel c at i * 4 + c).
float curveTap(const float* curves, int channel, float u) {
    const float x = std::clamp(u, 0.0f, 1.0f) * (kHdrCurveSize - 1);
    const int i = std::min(static_cast<int>(x), kHdrCurveSize - 2);
    const float f = x - i;
    return curves[i * 4 + channel] * (1.0f - f) + curves[(i + 1) * 4 + channel] * f;
}

float x4(float v) { return std::sqrt(std::sqrt(std::max(v, 0.0f))); }  // spreads entries toward dark


}  // namespace

float hdrPeakCdM2(const HdrInfo& hdr, float gain) {
    if (hdr.transfer == HdrInfo::Transfer::Hlg) return 1000.0f * gain;
    const float peak = hdr.peak > 0 ? static_cast<float>(hdr.peak) : 1000.0f;
    return std::clamp(peak, 400.0f, 4000.0f) * gain;
}

int hdrCombinePeak(int maxCll, int masteringMax) {
    const auto believed = [](int v) { return v >= 100 && v <= 10000 ? v : 0; };
    const int a = believed(maxCll), b = believed(masteringMax);
    if (a > 0 && b > 0) return std::min(a, b);
    return a > 0 ? a : b;
}

void hdrToSdr(float rgb[3], const HdrInfo& hdr, float gain) {
    double c[3] = {std::clamp(rgb[0], 0.0f, 1.0f), std::clamp(rgb[1], 0.0f, 1.0f),
                   std::clamp(rgb[2], 0.0f, 1.0f)};
    toLight(c, hdr.transfer);
    if (hdr.bt2020) {
        const double r = c[0], g = c[1], b = c[2];
        for (int i = 0; i < 3; ++i) c[i] = kTo709[i][0] * r + kTo709[i][1] * g + kTo709[i][2] * b;
    }
    softGamut(c);
    for (double& v : c) v = std::max(v * gain, 0.0);
    const double m = std::max({c[0], c[1], c[2]});
    if (m <= 0.0) {
        rgb[0] = rgb[1] = rgb[2] = 0.0f;
        return;
    }
    const double scale = eetf(m, hdrPeakCdM2(hdr, gain)) / m;
    for (int i = 0; i < 3; ++i) {
        rgb[i] = static_cast<float>(srgbInv(std::min(c[i] * scale / kWhite, 1.0)));
    }
}

namespace {
// The value the GPU will see: rounded to the texture's half precision.
float halfValue(float v) { return hdrHalfToFloat(hdrFloatToHalf(v)); }
}  // namespace

void hdrBuildCurves(float* out, const HdrInfo& hdr, float gain) {
    const bool hlg = hdr.transfer == HdrInfo::Transfer::Hlg;
    const double peak = hdrPeakCdM2(hdr, gain);
    float scale[kHdrCurveSize];
    for (int i = 0; i < kHdrCurveSize; ++i) {
        const double u = static_cast<double>(i) / (kHdrCurveSize - 1);
        const double u4 = u * u * u * u;
        // R: to light. PQ: gain * L / 203; HLG: scene light (the gain is in the A curve).
        out[i * 4 + 0] = halfValue(static_cast<float>(
            hlg ? hlgToScene(u) : gain * pqEotf(u) / kWhite));
        // G: tone scale T(m)/m, indexed by x4(m / 128); 1 at index 0 (the limit for m -> 0).
        const double m = u4 * kMaxLight * kWhite;
        scale[i] = halfValue(static_cast<float>(m > 0.0 ? eetf(m, peak) / m : 1.0));
        // B: encode, indexed by x4(C): the inverse sRGB curve of C.
        out[i * 4 + 2] = halfValue(static_cast<float>(srgbInv(u4)));
        // A: HLG system gamma, indexed by x4(Ys).
        out[i * 4 + 3] = halfValue(static_cast<float>(gain * (1000.0 / kWhite) * std::pow(u4, 0.2)));
    }
    scale[0] = scale[1];
    for (int i = 0; i < kHdrCurveSize; ++i) out[i * 4 + 1] = scale[i];
}

void hdrToSdrCurves(float rgb[3], const float* curves, const HdrInfo& hdr) {
    const bool hlg = hdr.transfer == HdrInfo::Transfer::Hlg;
    float c[3] = {curveTap(curves, 0, std::clamp(rgb[0], 0.0f, 1.0f)),
                  curveTap(curves, 0, std::clamp(rgb[1], 0.0f, 1.0f)),
                  curveTap(curves, 0, std::clamp(rgb[2], 0.0f, 1.0f))};
    if (hlg) {
        const float ys = 0.2627f * c[0] + 0.6780f * c[1] + 0.0593f * c[2];
        const float k = curveTap(curves, 3, x4(ys));
        for (float& v : c) v *= k;
    }
    if (hdr.bt2020) {
        const float r = c[0], g = c[1], b = c[2];
        for (int i = 0; i < 3; ++i) {
            c[i] = static_cast<float>(kTo709[i][0] * r + kTo709[i][1] * g + kTo709[i][2] * b);
        }
    }
    {
        const float y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        if (y <= 1e-6f) {
            c[0] = c[1] = c[2] = 0.0f;
        } else {
            constexpr float kKnee = 0.95f;
            for (float& v : c) {
                const float d = (y - v) / y;
                if (d > kKnee) {
                    const float x = (d - kKnee) / (1.0f - kKnee);
                    v = y * (1.0f - (kKnee + (1.0f - kKnee) * x / (1.0f + x)));
                }
            }
        }
    }
    for (float& v : c) v = std::max(v, 0.0f);
    const float m = std::max({c[0], c[1], c[2]});
    const float k = curveTap(curves, 1, x4(m / static_cast<float>(kMaxLight)));
    for (int i = 0; i < 3; ++i) {
        rgb[i] = curveTap(curves, 2, x4(std::clamp(c[i] * k, 0.0f, 1.0f)));
    }
}

uint16_t hdrFloatToHalf(float value) {
    const uint32_t x = std::bit_cast<uint32_t>(value);
    const uint16_t sign = static_cast<uint16_t>((x >> 16) & 0x8000u);
    const int exp = static_cast<int>((x >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = x & 0x7fffffu;
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7c00u | (mant ? 0x200u : 0u));  // inf / NaN
    if (exp <= 0) {  // subnormal or zero
        if (exp < -10) return sign;
        mant |= 0x800000u;
        const int shift = 14 - exp;
        const uint32_t half = mant >> shift;
        const uint32_t rem = mant & ((1u << shift) - 1u);
        const uint32_t halfway = 1u << (shift - 1);
        const uint32_t rounded = half + (rem > halfway || (rem == halfway && (half & 1u)) ? 1u : 0u);
        return static_cast<uint16_t>(sign | rounded);
    }
    uint32_t rounded = mant >> 13;
    const uint32_t rem = mant & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (rounded & 1u))) ++rounded;
    if (rounded == 0x400u) {
        rounded = 0;
        if (exp + 1 >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
        return static_cast<uint16_t>(sign | ((exp + 1) << 10));
    }
    return static_cast<uint16_t>(sign | (exp << 10) | rounded);
}

const float* hdrCurvesCached(const HdrInfo& hdr, float gain) {
    struct Cache {
        HdrInfo key;
        float gain = -1.0f;
        float values[kHdrCurveSize * 4] = {};
    };
    static thread_local Cache cache;
    if (cache.gain != gain || !(cache.key == hdr)) {
        hdrBuildCurves(cache.values, hdr, gain);
        cache.key = hdr;
        cache.gain = gain;
    }
    return cache.values;
}

float hdrHalfToFloat(uint16_t half) {
    const uint32_t sign = (static_cast<uint32_t>(half) & 0x8000u) << 16;
    const uint32_t exp = (half >> 10) & 0x1fu;
    const uint32_t mant = half & 0x3ffu;
    uint32_t x = 0;
    if (exp == 0) {
        if (mant == 0) {
            x = sign;
        } else {  // subnormal: normalize
            int e = -14;
            uint32_t m = mant;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                --e;
            }
            x = sign | (static_cast<uint32_t>(e + 127) << 23) | ((m & 0x3ffu) << 13);
        }
    } else if (exp == 31) {
        x = sign | 0x7f800000u | (mant << 13);
    } else {
        x = sign | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    return std::bit_cast<float>(x);
}

}  // namespace pixelvr
