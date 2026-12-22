#version 450

// Zero-copy dma-buf video, flat screen. The combined image sampler carries a
// VkSamplerYcbcrConversion, so sampling already yields non-linear R'G'B'; we only
// re-linearise to match the sRGB swapchain (same EOTF as the CPU NV12 path).

layout(binding = 0) uniform sampler2D video;
layout(binding = 1) uniform sampler2D depth0;
layout(binding = 2) uniform sampler2D depth1;

layout(push_constant) uniform Push {
    mat4 mvp;
    vec4 conversion;  // xy: crop UV scale
    vec4 range;       // z: sRGB encode flag, w: packed (edgeGuard, nearCap)
    vec4 stereo;      // x: mode (0 mono/1 SBS/2 TB), y: eye, z: swap, w: curvature
    vec4 extra;       // x: depth parallax UV range (0=off), y: blend weight, z: zero-plane depth, w: max far per-eye UV cap
} pc;

layout(location = 0) in vec2 vUV;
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

float sampleDepth(vec2 uv) {
    float d0 = texture(depth0, uv).r;
    float d1 = texture(depth1, uv).r;
    return mix(d0, d1, pc.extra.y);
}

// BEGIN_DEPTH3D_PARALLAX
float comfortShift(float d, float range, float dZero, float maxFarCap, float maxNearCap) {
    return clamp((d - dZero) * range, -maxFarCap, maxNearCap);
}

vec2 applyDepthParallax(vec2 uv, float eye) {
    if (pc.extra.x <= 1e-6) return uv;
    float packed = max(0.0, pc.range.w);
    float hi = floor(packed * (1.0 / 4096.0));
    float lo = packed - hi * 4096.0;
    float maxNearCap = lo * 1e-5;
    float edgeGuard = clamp(hi * 1e-3, 0.0, 1.0);
    float borderFade = 0.01 + 0.02 * edgeGuard;
    float cliffThresh = (edgeGuard <= 0.01) ? 1.0 : (0.28 - 0.26 * edgeGuard);

    float edgeFade = smoothstep(0.0, borderFade, uv.x) * smoothstep(0.0, borderFade, 1.0 - uv.x);
    float effRange = pc.extra.x * edgeFade;
    float effFarCap = pc.extra.w * edgeFade;
    float effNearCap = maxNearCap * edgeFade;
    if (effRange <= 1e-6) return uv;

    float dZero = pc.extra.z;
    float eyeSign = (eye < 0.5) ? -1.0 : 1.0;

    // 6-step occlusion-aware parallax search from near (t=1) to far (t=0):
    // resolves foreground occlusion cleanly and guards against disocclusion cliffs
    // so foreground edges do not smear into background gaps.
    float tPrev = 1.0;
    float uPrev = clamp(uv.x + eyeSign * comfortShift(1.0, effRange, dZero, effFarCap, effNearCap), 0.0, 1.0);
    float dPrev = sampleDepth(vec2(uPrev, uv.y));
    if (dPrev >= 1.0) return vec2(uPrev, uv.y);

    const int kSteps = 5;
    for (int i = 1; i <= kSteps; ++i) {
        float t = 1.0 - float(i) * (1.0 / float(kSteps));
        float uCand = clamp(uv.x + eyeSign * comfortShift(t, effRange, dZero, effFarCap, effNearCap), 0.0, 1.0);
        float dCand = sampleDepth(vec2(uCand, uv.y));
        if (dPrev >= t && dCand < t) {
            float uHit = clamp(uv.x + eyeSign * comfortShift(dPrev, effRange, dZero, effFarCap, effNearCap), 0.0, 1.0);
            return vec2(uHit, uv.y);
        }
        if (dCand >= t) {
            if (dCand <= tPrev + cliffThresh) {
                float denom = max(1e-5, (tPrev - dPrev) + (dCand - t));
                float frac = clamp((tPrev - dPrev) / denom, 0.0, 1.0);
                float hitT = mix(tPrev, t, frac);
                float uHit = clamp(uv.x + eyeSign * comfortShift(hitT, effRange, dZero, effFarCap, effNearCap), 0.0, 1.0);
                return vec2(uHit, uv.y);
            }
            return vec2(uPrev, uv.y);
        }
        tPrev = t;
        uPrev = uCand;
        dPrev = dCand;
    }
    return vec2(uPrev, uv.y);
}
// END_DEPTH3D_PARALLAX

void main() {
#ifdef PICTURE
    // Built a second time as picture_quad.frag.spv: a still picture (an RGBA texture with a mip chain) in 2D to
    // 3D. The mip level comes from the unshifted position: at an outline the shift jumps, and an implicit level
    // would draw a blurred line there. Tone and transparency as thumb.frag shows the picture in 2D.
    vec4 col = textureGrad(video, applyDepthParallax(vUV, pc.stereo.z > 0.5 ? 1.0 - pc.stereo.y : pc.stereo.y),
                           dFdx(vUV), dFdy(vUV));
    outColor = vec4(pow(max(col.rgb, vec3(0.0)), vec3(2.2)), col.a);
    return;
#endif
    vec2 uv = vUV;
    float eye = pc.stereo.y;
    if (pc.stereo.z > 0.5) eye = 1.0 - eye;
    if (pc.stereo.x > 1.5) uv.y = uv.y * 0.5 + eye * 0.5;       // top/bottom
    else if (pc.stereo.x > 0.5) uv.x = uv.x * 0.5 + eye * 0.5;  // side-by-side
    else uv = applyDepthParallax(uv, eye);                       // optional 2D-to-3D parallax
    vec3 rgb = texture(video, uv * pc.conversion.xy).rgb;
    rgb = soften(rgb);
    if (encodeFlag()) {
        rgb = mix(rgb / 12.92, pow((rgb + 0.055) / 1.055, vec3(2.4)),
                  step(vec3(0.04045), rgb));
    }
    outColor = vec4(rgb, 1.0);
}
