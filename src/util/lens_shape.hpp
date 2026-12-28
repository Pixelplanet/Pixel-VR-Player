#pragma once
// The lens of an immersive video (projection 2, the 180 family): plain
// equirectangular by default, or a fisheye circle. Meaningful only with
// projection 2; projection 1 (360) and 0 (flat) ignore it. Kept in its own
// header so the playback memory, the name rules and the renderer share one
// small type without pulling in each other.
//
// Angles are whole degrees across the eye's picture (the plan in
// docs/VR_FISHEYE.md measures the fisheye angle across the circle, which fills
// the eye's width); 0 means the default 180.

namespace pixelvr {

struct LensShape {
    bool fisheye = false;  // false = equirectangular
    int hAngle = 0;        // degrees across (fisheye: across the circle); 0 = 180
    int vAngle = 0;        // degrees up, equirect only; 0 = 180

    int hAngleOr180() const { return hAngle > 0 ? hAngle : 180; }
    int vAngleOr180() const { return vAngle > 0 ? vAngle : 180; }

    bool operator==(const LensShape& o) const {
        return fisheye == o.fisheye && hAngleOr180() == o.hAngleOr180() &&
               (fisheye || vAngleOr180() == o.vAngleOr180());
    }
    bool operator!=(const LensShape& o) const { return !(*this == o); }
};

}  // namespace pixelvr
