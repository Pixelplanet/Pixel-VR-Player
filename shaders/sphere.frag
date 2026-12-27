#version 450

// Samples an immersive video from a per-pixel view ray: equirectangular 360 and front spans
// (180 and the wider / narrower spans the file's bounds give), and fisheye circles of a chosen
// angle, with mono / side-by-side / over-under stereo layouts selected per eye.
//
// Minification (a screen pixel covering more than one video texel: zoomed out,
// 8K at zoom 1, near the poles) is filtered over the pixel's footprint, which
// comes from the screen derivatives of the picture position p (taken before the
// early-out that blacks the outside):
// - with a mip chain (the CPU upload builds one): one textureGrad tap with those
//   derivatives, so the hardware's trilinear / anisotropic filter does it;
// - without mips (as video_sphere.frag): one bilinear tap up to 1 texel, above
//   that 4 (rotated grid) or 8 taps spread over the footprint parallelogram,
//   averaged in the output's linear light. Every tap stays inside this eye's
//   half (and the picture), a texel off its edge; a fisheye tap stays inside the
//   circle, 2 luma texels off its edge.

layout(binding = 0) uniform sampler2D luma;
layout(binding = 1) uniform sampler2D chroma;

layout(push_constant) uniform Push {
    mat4 viewRotation;
    vec4 fov;
    vec4 mode;  // x: projection (1=360, 2=equirect front, 3=fisheye), y: 2*stereo + source eye
                // z / w: the horizontal / vertical angle in radians (fisheye: z only)
    vec4 conversion;
    vec4 range;  // x: luma offset, y: luma scale, z: sRGB encode flag, w: this view's signed half Focus shift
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

// How one eye's picture (p in [0,1]^2) sits in the texture.
float gProjection;   // 1 = 360, 2 = equirect front, 3 = fisheye
vec2 gLo;            // the eye's half
vec2 gSize;          // its size (0.5 along the stereo split)
vec2 gMargin;        // 1 luma texel = half a chroma texel: a tap stays inside the half
vec2 gTexSize;       // the coded size (luma plane)
vec2 gEyeTexels;     // this eye's size in texels (fisheye: the circle is round across its width)
float gCircleMargin; // texels inside the circle's edge every fisheye tap is clamped to

// The 360 wrap / the front span's edges, the poles, the fisheye circle and the stereo half. The
// margin keeps every tap off the other eye's half; the circle clamp keeps a fisheye tap off the
// black outside and the passthrough masks in the corners.
vec2 toTexture(vec2 p) {
    if (gProjection > 1.5 && gProjection < 2.5) {
        p = clamp(p, vec2(0.0), vec2(1.0));  // a tap past the span's edge reads the edge
    } else if (gProjection < 1.5) {
        if (p.x < 0.0 || p.x > 1.0) {
            p.x = fract(p.x);  // shifted past the back: wrap
        }
        p.y = clamp(p.y, 0.0, 1.0);  // a tap past a pole
    }
    vec2 st = gLo + p * gSize;
    st = clamp(st, gLo + gMargin, gLo + gSize - gMargin);
    if (gProjection > 2.5) {
        vec2 centre = gLo + 0.5 * gSize;
        vec2 off = (st - centre) * gTexSize;  // texels from the eye's centre
        float len = length(off);
        float r = max(0.5 * gEyeTexels.x - gCircleMargin, 0.0);
        if (len > r) {
            st = centre + (len > 0.0 ? off * (r / len) : vec2(0.0)) / gTexSize;
        }
    }
    return st;
}

vec3 toRgb(float y, vec2 c) {
    float yv = (y - pc.range.x) * pc.range.y;
    vec2 cc = c - vec2(128.0 / 255.0);
    return clamp(vec3(yv + pc.conversion.x * cc.y,
                      yv + pc.conversion.y * cc.x + pc.conversion.z * cc.y,
                      yv + pc.conversion.w * cc.x), 0.0, 1.0);
}

// sRGB to linear light (the "encode" flag: the target encodes it again).
vec3 toLinear(vec3 c) {
    return mix(c / 12.92, pow(max((c + 0.055) / 1.055, vec3(0.0)), vec3(2.4)),
               step(vec3(0.04045), c));
}

vec3 outSpace(vec3 rgb) {
    rgb = soften(rgb);
    return encodeFlag() ? toLinear(rgb) : rgb;
}

vec3 sampleRgb(vec2 p) {
    vec2 st = toTexture(p);
    return outSpace(toRgb(textureLod(luma, st, 0.0).r, textureLod(chroma, st, 0.0).rg));
}

void main() {
    vec3 d = normalize(vDir);
    float projection = pc.mode.x;
    float stereo = floor(pc.mode.y * 0.5);
    float eye = pc.mode.y - 2.0 * stereo;  // the source eye (the swap is applied on the CPU)
    float hAngle = pc.mode.z;              // radians across
    float vAngle = pc.mode.w;              // radians up (equirect)

    // Where this eye's picture sits in the texture (the mapping below needs its shape).
    gProjection = projection;
    gLo = vec2(0.0);
    gSize = vec2(1.0);
    if (stereo > 1.5) {
        gLo.y = eye * 0.5;  // over-under: left eye = top half
        gSize.y = 0.5;
    } else if (stereo > 0.5) {
        gLo.x = eye * 0.5;  // side-by-side: left eye = left half
        gSize.x = 0.5;
    }
    gTexSize = max(vec2(textureSize(luma, 0)), vec2(64.0));
    gMargin = 1.0 / gTexSize;
    gEyeTexels = gTexSize * gSize;
    gCircleMargin = 2.0;  // luma texels: a bilinear chroma tap reaches 2 past its position

    // Focus (grip + stick): this view's signed half of the shift (range.w), a turn of the ray
    // around the vertical axis — for equirectangular the same as today's lon += s.
    float s = pc.range.w;
    float cs = cos(s), ss = sin(s);
    d = vec3(d.x * cs - d.z * ss, d.y, d.x * ss + d.z * cs);

    // The picture position of this ray. Fisheye: plain equidistant, the angle measured across the
    // eye's width; theta is the angle from the lens axis (0 .. pi, fine behind the viewer).
    vec2 p;
    float theta = 0.0;
    if (projection > 2.5) {
        float len = length(d.xy);
        theta = atan(len, -d.z);
        vec2 dir = len > 0.0 ? d.xy / len : vec2(0.0);
        float eyeAspect = gEyeTexels.x / gEyeTexels.y;
        p = vec2(0.5 + dir.x * theta / hAngle, 0.5 - dir.y * theta / hAngle * eyeAspect);
    } else {
        float lon = atan(d.x, -d.z);              // 0 = forward (-z)
        float lat = asin(clamp(d.y, -1.0, 1.0));
        p = vec2(lon / hAngle + 0.5, 0.5 - lat / vAngle);
    }

    // The pixel's footprint in picture space, while the whole 2x2 quad is still running (before
    // the early-out). p is continuous wherever something is drawn; only the 360 seam jumps, by
    // exactly 1.0 in p.x — the wrap, not a footprint.
    vec2 dx = vec2(dFdx(p.x), dFdx(p.y));
    vec2 dy = vec2(dFdy(p.x), dFdy(p.y));
    if (projection < 2.5) {
        dx.x -= round(dx.x);
        dy.x -= round(dy.x);
    }

    // Outside the picture: black. Fisheye tests theta, not the distance in p (straight behind,
    // dir is 0 and p would be the centre); rays past 90° off axis are valid for angles over 180.
    if (projection > 2.5) {
        if (theta > hAngle * 0.5 || p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0) {
            outColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
    } else if (projection > 1.5) {
        // Equirect front span (180 and the wider / narrower spans): the range check covers the
        // back and the shifted edge too.
        if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0) {
            outColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
    }

    // One screen pixel step right / down, in texels.
    vec2 texels = gEyeTexels;
    float lx = length(dx * texels);
    float ly = length(dy * texels);
    float f = max(lx, ly);

    vec3 rgb;
    if (textureQueryLevels(luma) > 1) {
        // Mipmapped: the hardware filter, fed the wrap-free derivatives. It reaches about half the
        // footprint past the tap, so the fisheye circle margin widens to that.
        if (projection > 2.5) gCircleMargin = max(2.0, 0.5 * f);
        vec2 st = toTexture(p);
        vec2 gx = dx * gSize;
        vec2 gy = dy * gSize;
        rgb = outSpace(toRgb(textureGrad(luma, st, gx, gy).r, textureGrad(chroma, st, gx, gy).rg));
    } else {
        if (!(f > 1.0)) {  // (also NaN at the exact pole)
            rgb = sampleRgb(p);
        } else {
            // Spread the taps over the part of the footprint the bilinear tap
            // does not already cover (a footprint F wide needs sqrt(F^2 - 1)
            // more), per axis: a footprint long in u only (near a pole) spreads
            // in u only.
            vec2 ax = dx * sqrt(1.0 - 1.0 / max(lx * lx, 1.0));
            vec2 ay = dy * sqrt(1.0 - 1.0 / max(ly * ly, 1.0));
            rgb = vec3(0.0);
            if (f <= 2.5) {
                for (int i = 0; i < 4; ++i) rgb += sampleRgb(p + ax * kGrid4[i].x + ay * kGrid4[i].y);
                rgb *= 0.25;
            } else {
                for (int i = 0; i < 8; ++i) rgb += sampleRgb(p + ax * kGrid8[i].x + ay * kGrid8[i].y);
                rgb *= 0.125;
            }
        }
    }
    // Fisheye: a soft edge over the last degree inside the circle.
    if (projection > 2.5) {
        rgb *= clamp((hAngle * 0.5 - theta) / (PI / 180.0), 0.0, 1.0);
    }
    outColor = vec4(rgb, 1.0);
}
