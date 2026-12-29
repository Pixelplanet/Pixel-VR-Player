#version 450

// Zero-copy dma-buf video, equirectangular 360 / front spans and fisheye circles. Same ray mapping
// and stereo layout as sphere.frag, but the combined image sampler carries a VkSamplerYcbcrConversion
// so a single texture fetch already returns R'G'B'. (The resolved RGBA copy is drawn with this shader
// too; for immersive video neither has mip levels.)
//
// HDR variant (HDR, docs/HDR_TO_SDR.md section 4): drawn straight from the decoder's HDR frame, the
// taps are averaged as the 4th power of the signal and converted once per eye pixel through the
// curves (set 1, tone_map.glsl), then Soften Highlights and the sRGB decode as below. The flags are
// pc.conversion.zw, written on every direct draw: z = HLG (else PQ), w = BT.2020 primaries.
//
// Footprint supersampling: with no mips, one bilinear tap aliases once a screen pixel covers more
// than about one video texel (zoomed out, 8K at zoom 1, near the poles): small bright highlights
// sparkle. The pixel's footprint in texels comes from the screen derivatives of lon / lat (fisheye:
// of the picture position p), taken before the early-out that blacks the outside; up to 1 texel it
// stays one tap, above that 4 (rotated grid) or 8 taps spread over the footprint parallelogram,
// averaged in the output's linear light. See sphere.frag for the shared rules.
//
// As in sphere.frag, the equirectangular path below the fisheye branch is the pre-fisheye code,
// statement for statement: the existing 360 / 180 formats keep their pixels bit for bit.

#ifdef HDR
#extension GL_GOOGLE_include_directive : enable
#include "tone_map.glsl"
#endif

layout(binding = 0) uniform sampler2D video;

layout(push_constant) uniform Push {
    mat4 viewRotation;
    vec4 fov;
    vec4 mode;  // x: projection (1=360, 2=equirect front, 3=fisheye), y: 2*stereo + source eye
                // z / w: the horizontal / vertical angle in radians (fisheye: z only)
    vec4 conversion;  // xy: crop UV scale (visible / coded); conversion by the sampler
                      // HDR only: z = HLG (else PQ), w = BT.2020 primaries (every direct draw)
    vec4 range;       // z: sRGB encode flag, w: this view's signed half Focus shift (grip + stick)
} pc;

layout(location = 0) in vec3 vDir;
layout(location = 0) out vec4 outColor;

// Soften Highlights (setting): range.z = sRGB encode flag (1) + 2 when on. A shoulder on the
// brightest ~22% of R'G'B', by the largest channel so hue and saturation stay: clipped highlights
// (already pure white in the video) end a little below white with a soft edge instead of a hard one.
bool encodeFlag() { return mod(pc.range.z, 2.0) > 0.5; }
vec3 soften(vec3 c) {
    if (pc.range.z < 1.5) return c;
    const float k = 0.78;
    float m = max(max(c.r, c.g), c.b);
    if (m <= k) return c;
    float s = 1.0 - k;
    return c * ((k + s * (1.0 - exp(-(m - k) / s))) / m);
}

const float PI = 3.14159265359;
const float TWO_PI = 6.28318530718;

// Sample positions inside the pixel footprint, in pixel steps: the D3D 4x
// (rotated grid) and 8x MSAA patterns.
const vec2 kGrid4[4] = vec2[](vec2(-0.125, -0.375), vec2(0.375, -0.125),
                              vec2(-0.375, 0.125), vec2(0.125, 0.375));
const vec2 kGrid8[8] = vec2[](vec2(0.0625, -0.1875), vec2(-0.0625, 0.1875),
                              vec2(0.3125, 0.0625), vec2(-0.1875, -0.3125),
                              vec2(-0.3125, 0.3125), vec2(-0.4375, -0.0625),
                              vec2(0.1875, 0.4375), vec2(0.4375, -0.4375));

// How one eye's picture (p in [0,1]^2 = its lon / lat range) sits in the texture.
bool gIs180;
vec2 gLo;      // the eye's half, texture uv before the crop
vec2 gSize;    // its size (0.5 along the stereo split)
vec2 gCrop;    // visible / coded
vec2 gMargin;  // 1 texel: a bilinear tap (and its half-res chroma) stays inside the half
// Fisheye only: the coded size, this eye's size in sampled texels, and the inset
// every fisheye tap keeps from the circle's edge.
vec2 gTexSize;
vec2 gEyeTexels;
float gCircleMargin;

// The 360 wrap / 180 side edge, the poles, the stereo half and the crop. The
// margin keeps every tap off the other eye's half and off the decoder padding.
vec2 toTexture(vec2 p) {
    if (gIs180) {
        p.x = clamp(p.x, 0.0, 1.0);  // a tap past the side edge reads the edge
    } else if (p.x < 0.0 || p.x > 1.0) {
        p.x = fract(p.x);  // shifted past the back: wrap
    }
    p.y = clamp(p.y, 0.0, 1.0);  // a tap past a pole
    vec2 st = (gLo + p * gSize) * gCrop;
    return clamp(st, gLo * gCrop + gMargin, (gLo + gSize) * gCrop - gMargin);
}

// Fisheye taps: the same half / crop / margin clamp, then pulled inside the
// circle, so a tap never reads the black outside or the passthrough masks.
vec2 toTextureCircle(vec2 p) {
    vec2 st = (gLo + p * gSize) * gCrop;
    st = clamp(st, gLo * gCrop + gMargin, (gLo + gSize) * gCrop - gMargin);
    vec2 centre = (gLo + 0.5 * gSize) * gCrop;
    vec2 off = (st - centre) * gTexSize;  // texels from the eye's centre
    float len = length(off);
    float r = max(0.5 * gEyeTexels.x - gCircleMargin, 0.0);
    if (len > r) {
        st = centre + (len > 0.0 ? off * (r / len) : vec2(0.0)) / gTexSize;
    }
    return st;
}

// sRGB to linear light (the "encode" flag: the target encodes it again).
vec3 toLinear(vec3 c) {
    return mix(c / 12.92, pow(max((c + 0.055) / 1.055, vec3(0.0)), vec3(2.4)),
               step(vec3(0.04045), c));
}

#ifdef HDR
// HDR direct (design section 4): a tap gives the 4th power of its signal; the taps are averaged
// and converted ONCE per pixel (finishHdr), not per tap. No soften / toLinear here: that saves
// 3 pow per tap. With one tap this equals converting the tap.
vec3 sampleRgb(vec2 p) {
    vec3 s = clamp(textureLod(video, toTexture(p), 0.0).rgb, 0.0, 1.0);
    vec3 q = s * s;
    return q * q;
}

vec3 sampleRgbCircle(vec2 p) {
    vec3 s = clamp(textureLod(video, toTextureCircle(p), 0.0).rgb, 0.0, 1.0);
    vec3 q = s * s;
    return q * q;
}

// The averaged 4th powers -> the signal -> one conversion through the curves, then Soften
// Highlights and the sRGB decode, as the SDR path does per tap.
vec3 finishHdr(vec3 avg4) {
    vec3 s = sqrt(sqrt(max(avg4, vec3(0.0))));
    vec3 c = hdrToneMap(s, pc.conversion.z > 0.5, pc.conversion.w > 0.5);
    c = soften(c);
    return encodeFlag() ? toLinear(c) : c;
}
#else
vec3 sampleRgb(vec2 p) {
    // Clamped like the flat path (stored to UNORM) and the CPU path: the YCbCr conversion may return
    // super-whites above 1.0, which would push the averaged taps around a highlight over the top too.
    vec3 rgb = clamp(textureLod(video, toTexture(p), 0.0).rgb, 0.0, 1.0);
    rgb = soften(rgb);
    return encodeFlag() ? toLinear(rgb) : rgb;
}

vec3 sampleRgbCircle(vec2 p) {
    vec3 rgb = clamp(textureLod(video, toTextureCircle(p), 0.0).rgb, 0.0, 1.0);
    rgb = soften(rgb);
    return encodeFlag() ? toLinear(rgb) : rgb;
}
#endif

void main() {
    vec3 d = normalize(vDir);
    float projection = pc.mode.x;
    float stereo = floor(pc.mode.y * 0.5);
    float eye = pc.mode.y - 2.0 * stereo;  // the source eye (the swap is applied on the CPU)
    float hAngle = pc.mode.z;              // radians across
    float vAngle = pc.mode.w;              // radians up (equirect)

    if (projection > 2.5) {
        // Fisheye: plain equidistant, the angle measured across the eye's width.
        // theta is the angle from the lens axis (0 .. pi, fine behind the viewer);
        // the Focus shift turns the ray around the vertical axis.
        float s = pc.range.w;
        float cs = cos(s), ss = sin(s);
        d = vec3(d.x * cs - d.z * ss, d.y, d.x * ss + d.z * cs);

        gLo = vec2(0.0);
        gSize = vec2(1.0);
        if (stereo > 1.5) {
            gLo.y = eye * 0.5;  // over-under: left eye = top half
            gSize.y = 0.5;
        } else if (stereo > 0.5) {
            gLo.x = eye * 0.5;  // side-by-side: left eye = left half
            gSize.x = 0.5;
        }
        gCrop = pc.conversion.xy;
        gTexSize = max(vec2(textureSize(video, 0)), vec2(64.0));  // coded size (luma plane)
        gMargin = 1.0 / gTexSize;
        gEyeTexels = gTexSize * gCrop * gSize;
        gCircleMargin = 2.0;  // luma texels: a bilinear chroma tap reaches 2 past its position

        float len = length(d.xy);
        float theta = atan(len, -d.z);
        vec2 dir = len > 0.0 ? d.xy / len : vec2(0.0);
        float eyeAspect = gEyeTexels.x / gEyeTexels.y;
        vec2 p = vec2(0.5 + dir.x * theta / hAngle, 0.5 - dir.y * theta / hAngle * eyeAspect);
        // The pixel's footprint in picture space, while the whole 2x2 quad is
        // still running (before the early-out).
        vec2 dx = vec2(dFdx(p.x), dFdx(p.y));
        vec2 dy = vec2(dFdy(p.x), dFdy(p.y));

        // Outside the circle: black. The test is theta, not the distance in p
        // (straight behind, dir is 0 and p would be the centre); rays past 90°
        // off axis are valid for angles over 180.
        if (theta > hAngle * 0.5 || p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0) {
            outColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }

        vec2 texels = gEyeTexels;
        float lx = length(dx * texels);
        float ly = length(dy * texels);
        float f = max(lx, ly);

        vec3 rgb;
        if (!(f > 1.0)) {  // (also NaN at the exact centre)
            rgb = sampleRgbCircle(p);
        } else {
            // Spread the taps over the part of the footprint the bilinear tap
            // does not already cover, as in the equirect path below.
            vec2 ax = dx * sqrt(1.0 - 1.0 / max(lx * lx, 1.0));
            vec2 ay = dy * sqrt(1.0 - 1.0 / max(ly * ly, 1.0));
            rgb = vec3(0.0);
            if (f <= 2.5) {
                for (int i = 0; i < 4; ++i) rgb += sampleRgbCircle(p + ax * kGrid4[i].x + ay * kGrid4[i].y);
                rgb *= 0.25;
            } else {
                for (int i = 0; i < 8; ++i) rgb += sampleRgbCircle(p + ax * kGrid8[i].x + ay * kGrid8[i].y);
                rgb *= 0.125;
            }
        }
#ifdef HDR
        rgb = finishHdr(rgb);
#endif
        // A soft edge over the last degree inside the circle.
        rgb *= clamp((hAngle * 0.5 - theta) / (PI / 180.0), 0.0, 1.0);
        outColor = vec4(rgb, 1.0);
        return;
    }

    // ---- Equirectangular 360 / front spans: the pre-fisheye code ----
    float lon = atan(d.x, -d.z);
    float lat = asin(clamp(d.y, -1.0, 1.0));

    // The pixel's angular footprint, while the whole 2x2 quad is still running
    // (before the early-out). lon jumps by 2 pi behind the viewer: a quad
    // across it takes the short way round.
    vec2 dLon = vec2(dFdx(lon), dFdy(lon));
    dLon -= TWO_PI * round(dLon * (1.0 / TWO_PI));
    vec2 dLat = vec2(dFdx(lat), dFdy(lat));

    // Focus (grip + stick): the two eye images slide against each other, each by
    // half of the shift (radians; positive = the picture farther), by the
    // displayed eye (before the swap) — the signed half is packed in range.w.
    lon += pc.range.w;

    gIs180 = projection > 1.5;
    float span = hAngle;  // PI / TWO_PI for the existing 180 / 360, bit for bit
    vec2 p = vec2(lon / span + 0.5, 0.5 - lat / vAngle);
    // Front span (180 and the wider / narrower spans the bounds give): outside
    // is black — behind the viewer |lon| is past the span, so the range check
    // covers it. The vertical bound only bites when the bounds narrowed the span
    // below the full pi up; the plain 180 / 360 keep the old horizontal check.
    if (gIs180 && (p.x < 0.0 || p.x > 1.0 || (vAngle != PI && (p.y < 0.0 || p.y > 1.0)))) {
        outColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    gLo = vec2(0.0);
    gSize = vec2(1.0);
    if (stereo > 1.5) {
        gLo.y = eye * 0.5;  // over-under: left eye = top half
        gSize.y = 0.5;
    } else if (stereo > 0.5) {
        gLo.x = eye * 0.5;  // side-by-side: left eye = left half
        gSize.x = 0.5;
    }
    gCrop = pc.conversion.xy;
    vec2 texSize = max(vec2(textureSize(video, 0)), vec2(64.0));  // coded size (luma plane)
    gMargin = 1.0 / texSize;

    // One screen pixel step right / down, in picture space and in texels.
    vec2 px = vec2(dLon.x / span, -dLat.x / vAngle);
    vec2 py = vec2(dLon.y / span, -dLat.y / vAngle);
    vec2 texels = texSize * gCrop * gSize;
    float lx = length(px * texels);
    float ly = length(py * texels);
    float f = max(lx, ly);

    vec3 rgb;
    if (!(f > 1.0)) {  // (also NaN at the exact pole)
        rgb = sampleRgb(p);
    } else {
        // Spread the taps over the part of the footprint the bilinear tap does
        // not already cover (a footprint F wide needs sqrt(F^2 - 1) more), per
        // axis: a footprint long in u only (near a pole) spreads in u only.
        vec2 ax = px * sqrt(1.0 - 1.0 / max(lx * lx, 1.0));
        vec2 ay = py * sqrt(1.0 - 1.0 / max(ly * ly, 1.0));
        rgb = vec3(0.0);
        if (f <= 2.5) {
            for (int i = 0; i < 4; ++i) rgb += sampleRgb(p + ax * kGrid4[i].x + ay * kGrid4[i].y);
            rgb *= 0.25;
        } else {
            for (int i = 0; i < 8; ++i) rgb += sampleRgb(p + ax * kGrid8[i].x + ay * kGrid8[i].y);
            rgb *= 0.125;
        }
    }
#ifdef HDR
    rgb = finishHdr(rgb);
#endif
    outColor = vec4(rgb, 1.0);
}
