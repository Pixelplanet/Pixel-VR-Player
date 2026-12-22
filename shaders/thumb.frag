#version 450

layout(binding = 0) uniform sampler2D thumbTex;

layout(push_constant) uniform Push {
    mat4 mvp;
    vec4 color;
    vec4 rect;  // x, y (bottom-left), w, h in panel-local units
    vec4 uv;    // u0, v0, u1, v1
    vec4 bend;  // xy: vertex stage; z: 1 = plain picture (no rounded corners, no scrims)
} pc;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

void main() {
    vec4 col = texture(thumbTex, vUV);
    if (pc.bend.z > 1.5) {
        // A music view's big cover (R5): rounded corners of radius bend.w (rect units), no scrims. vUV runs
        // over the cropped uv range, so the corner is measured on the quad (its 0..1 position).
        vec2 t = (vUV - pc.uv.xy) / max(pc.uv.zw - pc.uv.xy, vec2(1e-5));
        vec2 p = abs(t - 0.5) * pc.rect.zw;
        float r = min(pc.bend.w, 0.5 * min(pc.rect.z, pc.rect.w));
        vec2 q = max(p - (0.5 * pc.rect.zw - vec2(r)), 0.0);
        float dist = length(q) - r;
        vec2 dpx = dFdx(p);
        vec2 dpy = dFdy(p);
        float aa = max(0.70710678 * sqrt(dot(dpx, dpx) + dot(dpy, dpy)) * 1.4, 0.0005);
        float alpha = 1.0 - smoothstep(-2.0 * aa, 0.0, dist);  // (all of the ramp inside the quad)
        if (alpha <= 0.002) discard;
        outColor = vec4(pow(max(col.rgb, vec3(0.0)), vec3(2.2)) * pc.color.rgb, col.a * pc.color.a * alpha);
        return;
    }
    if (pc.bend.z > 0.5) {  // a plain picture (subtitle pictures): as it is
        outColor = vec4(pow(max(col.rgb, vec3(0.0)), vec3(2.2)) * pc.color.rgb, col.a * pc.color.a);
        return;
    }

    // Exact metric rounded rectangle SDF matching panel styling with screen-space AA
    vec2 p = abs(vUV - 0.5) * pc.rect.zw;
    vec2 b = 0.5 * pc.rect.zw - vec2(0.018);
    vec2 q = max(p - b, 0.0);
    float dist = length(q) - 0.018;
    vec2 dpx = dFdx(p);
    vec2 dpy = dFdy(p);
    float pixSize = 0.70710678 * sqrt(dot(dpx, dpx) + dot(dpy, dpy));
    float aa = max(pixSize * 1.4, 0.001);
    float alpha = 1.0 - smoothstep(-2.0 * aa, 0.0, dist);  // (all of the ramp inside the quad: no cut edge)
    if (alpha <= 0.002) {
        discard;
    }

    // Thumbnail pixels are sRGB; convert to linear for the VK_FORMAT_*_SRGB framebuffer
    vec3 linRgb = pow(max(col.rgb, vec3(0.0)), vec3(2.2));
    // Top scrim (for format badges) and bottom scrim (for duration / title pills)
    float topScrim = mix(0.68, 1.0, smoothstep(0.0, 0.26, vUV.y));
    float botScrim = mix(0.58, 1.0, smoothstep(1.0, 0.70, vUV.y));
    linRgb *= (topScrim * botScrim);
    outColor = vec4(linRgb * pc.color.rgb, col.a * pc.color.a * alpha);
}
