#pragma once
// The sphere mapping of shaders/sphere.frag and shaders/video_sphere.frag as plain functions, so the
// tests can check the rendered picture against the same formula (docs/VR_FISHEYE.md section 10) and
// round-trip it. Angles in radians. A view direction is world-space, forward = -z, up = +y.
//
// p is the position in one eye's picture: p.x across the eye's width, p.y across its width (fisheye:
// the circle is round across the width) or height (equirect). Inside [0, 1] both ways = drawn,
// outside = black. The focus shift (a turn of the ray around the vertical axis) is applied to the
// direction before these functions, as the shaders do.

#include <algorithm>
#include <cmath>

namespace pixelvr {

// Equirectangular: lon = atan(d.x, -d.z), lat = asin(d.y);
// p = (lon / hAngle + 0.5, 0.5 - lat / vAngle). hAngle 2π and vAngle π are a full 360 x 180.
// False when p is outside [0, 1] (a cropped span; a 360 wraps in u instead, which the shader does).
inline bool equirectP(const double d[3], double hAngle, double vAngle, double out[2]) {
    const double lon = std::atan2(d[0], -d[2]);
    const double lat = std::asin(std::clamp(d[1], -1.0, 1.0));
    out[0] = lon / hAngle + 0.5;
    out[1] = 0.5 - lat / vAngle;
    return out[0] >= 0.0 && out[0] <= 1.0 && out[1] >= 0.0 && out[1] <= 1.0;
}

// The direction of an equirect picture position (the inverse of equirectP).
inline void equirectDir(double px, double py, double hAngle, double vAngle, double out[3]) {
    const double lon = (px - 0.5) * hAngle;
    const double lat = (0.5 - py) * vAngle;
    out[0] = std::sin(lon) * std::cos(lat);
    out[1] = std::sin(lat);
    out[2] = -std::cos(lon) * std::cos(lat);
}

// Fisheye, plain equidistant: theta = the angle from the lens axis = atan(length(d.xy), -d.z)
// (0 .. π, so rays past 90° off axis are valid for angles over 180); dir = d.xy / length(d.xy);
// p = (0.5 + dir.x * theta / angle, 0.5 - dir.y * theta / angle * eyeAspect), eyeAspect = the eye's
// width / height. False when theta > angle / 2 (outside the circle: straight behind, dir is 0 and p
// would be the centre, so theta is tested, not p) or p outside [0, 1].
inline bool fisheyeP(const double d[3], double angle, double eyeAspect, double out[2], double* thetaOut = nullptr) {
    const double len = std::hypot(d[0], d[1]);
    const double theta = std::atan2(len, -d[2]);
    if (thetaOut) *thetaOut = theta;
    const double dx = len > 0.0 ? d[0] / len : 0.0;
    const double dy = len > 0.0 ? d[1] / len : 0.0;
    out[0] = 0.5 + dx * theta / angle;
    out[1] = 0.5 - dy * theta / angle * eyeAspect;
    return theta <= angle * 0.5 && out[0] >= 0.0 && out[0] <= 1.0 && out[1] >= 0.0 && out[1] <= 1.0;
}

// The direction of a fisheye picture position (the inverse of fisheyeP, inside the circle).
inline void fisheyeDir(double px, double py, double angle, double eyeAspect, double out[3]) {
    const double u = px - 0.5;
    const double v = -(py - 0.5) / eyeAspect;
    const double r = std::hypot(u, v);  // theta / angle
    const double theta = r * angle;
    const double dx = r > 0.0 ? u / r : 0.0;
    const double dy = r > 0.0 ? v / r : 0.0;
    out[0] = dx * std::sin(theta);
    out[1] = dy * std::sin(theta);
    out[2] = -std::cos(theta);
}

}  // namespace pixelvr
