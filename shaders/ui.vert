#version 450

// Procedural vector/SDF quad. The element's centre and half-size (rect) are in
// panel-local metres and `mvp` maps panel space to clip space, so the quad can
// be bent onto a vertical cylinder for the curved main panel. vCoord (-1..1) is
// passed to the fragment shader as before.

layout(push_constant) uniform Push {
    mat4 mvp;
    vec4 color;
    vec4 params;       // x: shapeType + packed viewport (below), y: radius, z: borderWidth, w: bend radius (0 = flat)
    vec4 borderColor;
    vec4 rect;         // centre x, y and half-size w, h (zero size = unit quad)
} pc;

layout(location = 0) out vec2 vCoord;

// Must match kUiBendSegments in vulkan_renderer.cpp (vertex count = 6 * segments).
const int kBendSegments = 24;

// Room for the outer half of the edge's anti-aliasing, in pixels: the quad reaches this far past the
// element. Without it the edge is cut where it is half covered (stair steps on every slanted rim), and a
// line thinner than a pixel misses the pixel centres (it breaks into dashes that crawl with the head).
// params.x carries the viewport for it: shape + 128 * (width / 32) + 32768 * (height / 32), both 0..255
// (uiShapeParam in vulkan_renderer.cpp); a plain shape number (viewport 0) keeps the exact quad.
const float kEdgeRoomPx = 1.25;

vec4 clipAt(vec2 p, float bendR) {
    vec3 pos = vec3(p, 0.0);
    if (bendR > 0.0) {
        // Arc length along the panel maps to an angle around a vertical axis
        // on the viewer's side (+z), so the panel wraps toward the viewer.
        float a = p.x / bendR;
        pos = vec3(bendR * sin(a), p.y, bendR * (1.0 - cos(a)));
    }
    return pc.mvp * vec4(pos, 1.0);
}

void main() {
    vec2 corners[6] = vec2[](
        vec2(-1.0, -1.0), vec2(-1.0, 1.0), vec2(1.0, 1.0),
        vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(1.0, -1.0));
    float bendR = pc.params.w;
    int segments = (bendR > 0.0) ? kBendSegments : 1;
    int seg = gl_VertexIndex / 6;
    vec2 c = corners[gl_VertexIndex % 6];
    // Split the quad into vertical strips so the curve stays smooth.
    float x0 = -1.0 + 2.0 * float(seg) / float(segments);
    float x1 = -1.0 + 2.0 * float(seg + 1) / float(segments);
    vCoord = vec2(c.x < 0.0 ? x0 : x1, c.y);

    bool unit = (pc.rect.z == 0.0 && pc.rect.w == 0.0);
    vec2 centre = unit ? vec2(0.0) : pc.rect.xy;
    vec2 halfSize = unit ? vec2(1.0) : pc.rect.zw;
    vec2 p = centre + vCoord * halfSize;
    vec4 clip = clipAt(p, bendR);

    int packedShape = int(pc.params.x + 0.5);
    vec2 viewportPx = 32.0 * vec2(float((packedShape >> 7) & 255), float((packedShape >> 15) & 255));
    vec2 absHalf = abs(halfSize);
    if (viewportPx.x > 0.0 && clip.w > 1e-3 && min(absHalf.x, absHalf.y) > 1e-7) {
        // Pixels per unit along the surface's x and y at this corner.
        float ang = (bendR > 0.0) ? p.x / bendR : 0.0;
        vec4 dx = pc.mvp * vec4(cos(ang), 0.0, sin(ang), 0.0);
        vec4 dy = pc.mvp * vec4(0.0, 1.0, 0.0, 0.0);
        float w2 = clip.w * clip.w;
        float lx = length((dx.xy * clip.w - clip.xy * dx.w) / w2 * 0.5 * viewportPx);
        float ly = length((dy.xy * clip.w - clip.xy * dy.w) / w2 * 0.5 * viewportPx);
        float lmax = max(lx, ly);
        if (lmax > 0.0) {
            vec2 room = kEdgeRoomPx / max(vec2(lx, ly), vec2(0.125 * lmax));  // (bounded when seen edge-on)
            // Outward only: the seams between a bent quad's strips stay where they are.
            vec2 outward = vec2((c.x < 0.0) ? (seg == 0 ? -1.0 : 0.0) : (seg == segments - 1 ? 1.0 : 0.0), c.y);
            vCoord += outward * room / absHalf;
            clip = clipAt(centre + vCoord * halfSize, bendR);
        }
    }
    gl_Position = clip;
}
