#version 450

// Samples the imported YCbCr frame (the sampler carries a VkSamplerYcbcrConversion,
// so a single fetch yields non-linear R'G'B') and writes it verbatim into the RGBA
// resolve target. The sRGB EOTF stays in the video shaders that read this target.
//
// HDR variant (HDR, docs/HDR_TO_SDR.md sections 2-3): the fetch is converted to
// SDR once per video frame, here, through the four 1D curves (set 1) plus
// arithmetic, and dithered (step 8). Everything that reads the resolved picture
// then gets SDR. The flags are a push constant: x = HLG (else PQ), y = BT.2020
// primaries (the 2020 -> 709 matrix); the brightness gain and the source peak
// are inside the curves.
//
// HDR_NV12 variant (section 5): the software path. No YCbCr sampler conversion is
// involved; the luma and chroma textures are read directly and converted with the
// same coefficients and range as quad.frag, then tone mapped as above. One macro
// per variant, so HDR_NV12 implies HDR.

#ifdef HDR_NV12
#define HDR
#endif

#ifdef HDR
#extension GL_GOOGLE_include_directive : enable
#include "tone_map.glsl"
#endif

#if defined(HDR_NV12)
layout(binding = 0) uniform sampler2D luma;
layout(binding = 1) uniform sampler2D chroma;
#else
layout(binding = 0) uniform sampler2D ycbcr;
#endif

#ifdef HDR_NV12
layout(push_constant) uniform Push {
    vec4 flags;      // x: HLG (else PQ), y: BT.2020 matrix
    vec4 conversion; // the YCbCr coefficients, as quad.frag
    vec4 range;      // x: luma offset, y: luma scale
} pc;
#elif defined(HDR)
layout(push_constant) uniform Push {
    vec4 flags;  // x: HLG (else PQ), y: BT.2020 matrix
} pc;
#endif

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

void main() {
#if defined(HDR_NV12)
    float y = (textureLod(luma, vUV, 0.0).r - pc.range.x) * pc.range.y;
    vec2 c = textureLod(chroma, vUV, 0.0).rg - vec2(128.0 / 255.0);
    vec3 rgb = clamp(vec3(y + pc.conversion.x * c.y,
                          y + pc.conversion.y * c.x + pc.conversion.z * c.y,
                          y + pc.conversion.w * c.x), 0.0, 1.0);
    rgb = hdrToneMap(rgb, pc.flags.x > 0.5, pc.flags.y > 0.5);
    rgb += vec3(hdrDither(ivec2(gl_FragCoord.xy)));
    outColor = vec4(rgb, 1.0);
#elif defined(HDR)
    vec3 rgb = hdrToneMap(clamp(texture(ycbcr, vUV).rgb, vec3(0.0), vec3(1.0)), pc.flags.x > 0.5,
                          pc.flags.y > 0.5);
    rgb += vec3(hdrDither(ivec2(gl_FragCoord.xy)));
    outColor = vec4(rgb, 1.0);
#else
    outColor = vec4(texture(ycbcr, vUV).rgb, 1.0);
#endif
}
