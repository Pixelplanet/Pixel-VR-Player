// HDR to SDR conversion (docs/HDR_TO_SDR.md sections 2-3), the GPU half of
// src/media/hdr_tone.cpp, line for line. Four 1D curves in one 1024x1
// R16G16B16A16_SFLOAT texture (R: to light, G: tone scale, B: encode, A: HLG
// system gamma) plus arithmetic: 7 curve fetches (HLG 8), no pow / exp / log,
// 8 sqrt for x4 (HLG 10). Included only under #ifdef HDR, so the SDR shaders
// keep their SPIR-V.
//
// Formulas: SMPTE ST 2084 / BT.2100 (PQ and HLG curves), BT.2390 (the tone
// curve), BT.2087 / BT.2407 (the BT.2020 -> BT.709 matrix), BT.2408 (203 cd/m2
// reference white). No code was copied.

layout(set = 1, binding = 0) uniform sampler2D hdrCurves;

// One curve fetch, linear between the entries, as hdrToSdrCurves does on the
// CPU: entry i sits at (i + 0.5) / 1024. channel: 0 R, 1 G, 2 B, 3 A.
float hdrTap(int channel, float u) {
    float x = (clamp(u, 0.0, 1.0) * 1023.0 + 0.5) * (1.0 / 1024.0);
    return textureLod(hdrCurves, vec2(x, 0.5), 0.0)[channel];
}

// x4(v) = sqrt(sqrt(v)): spreads the curve entries toward dark values.
float hdrX4(float v) {
    return sqrt(sqrt(max(v, 0.0)));
}

// BT.2087 / BT.2407: BT.2020 -> BT.709, in light.
vec3 hdrTo709(vec3 c) {
    return vec3(1.660491 * c.r - 0.587641 * c.g - 0.072850 * c.b,
                -0.124550 * c.r + 1.132900 * c.g - 0.008349 * c.b,
                -0.018151 * c.r - 0.100579 * c.g + 1.118730 * c.b);
}

// Step 4: a channel far below the luminance (towards or past zero) is
// compressed, so it never goes negative. Only that channel changes; the knee
// d = 0.95 is ours (not a standard).
vec3 hdrSoftGamut(vec3 c) {
    float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    if (y <= 1e-6) return vec3(0.0);
    const float knee = 0.95;
    for (int i = 0; i < 3; ++i) {
        float d = (y - c[i]) / y;  // 0 = grey, 1 = this channel is zero
        if (d > knee) {
            float x = (d - knee) / (1.0 - knee);
            c[i] = y * (1.0 - (knee + (1.0 - knee) * x / (1.0 + x)));
        }
    }
    return c;
}

// The conversion (design section 2), through the curves (section 3).
// `s`: signal R'G'B' in 0..1 after the YCbCr matrix and range. `hlg`: HLG
// transfer (else PQ); `bt2020`: run the 2020 -> 709 matrix. Returns SDR R'G'B'
// with the sRGB curve (the video shaders decode it next). The brightness gain
// and the source peak are inside the curves, so only these two flags are needed.
vec3 hdrToneMap(vec3 s, bool hlg, bool bt2020) {
    vec3 c = vec3(hdrTap(0, s.r), hdrTap(0, s.g), hdrTap(0, s.b));
    if (hlg) {
        float ys = dot(c, vec3(0.2627, 0.6780, 0.0593));
        c *= hdrTap(3, hdrX4(ys));
    }
    if (bt2020) c = hdrTo709(c);
    c = hdrSoftGamut(c);
    c = max(c, vec3(0.0));
    float m = max(max(c.r, c.g), c.b);
    float k = hdrTap(1, hdrX4(m * (1.0 / 128.0)));
    return vec3(hdrTap(2, hdrX4(clamp(c.r * k, 0.0, 1.0))),
                hdrTap(2, hdrX4(clamp(c.g * k, 0.0, 1.0))),
                hdrTap(2, hdrX4(clamp(c.b * k, 0.0, 1.0))));
}

// Step 8: the fixed 4x4 ordered dither of the resolve passes, in output codes:
// (bayer - 7.5) / 16 / 255, the same in both eyes and never moving. Black and
// white stay exact (the target clamps). The direct path has none.
float hdrBayer2(int x, int y) {
    return float(2 * x + 3 * y - 4 * x * y);  // x, y in 0..1 -> 0, 2, 3, 1
}

float hdrDither(ivec2 pixel) {
    int x = pixel.x & 3;
    int y = pixel.y & 3;
    float b = 4.0 * hdrBayer2(x & 1, y & 1) + hdrBayer2(x >> 1, y >> 1);
    return (b - 7.5) * (1.0 / 16.0 / 255.0);
}
