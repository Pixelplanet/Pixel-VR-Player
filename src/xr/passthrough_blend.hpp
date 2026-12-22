// Passthrough: the real room, seen through the headset's cameras, around the flat screens. The camera
// picture never reaches the app: the runtime puts it behind the eye picture wherever that is transparent
// (OpenXR ALPHA_BLEND). Here is everything that decides how transparent it is, without any OpenXR or
// Vulkan, so tools/passthrough_test.cpp can check every combination.
//
// Alpha convention: the eye picture is PREMULTIPLIED. Its pipelines blend straight-alpha colours "over"
// the target with alpha accumulating as coverage, so a premultiplied clear colour stays premultiplied.
#pragma once

#include <algorithm>

namespace pixelvr::passthrough {

// Passthrough Dimming: how much of the camera picture is taken away, in percent.
constexpr int kDimStep = 10;
constexpr int kDimMax = 90;  // (100 % would be the black room)
constexpr int kDimDefault = 30;
constexpr int kDimSteps = kDimMax / kDimStep + 1;

// Any number (a hand-edited settings file, a bench script) to the nearest step in range.
constexpr int correctedDim(int percent) {
    const int p = percent < 0 ? 0 : (percent > kDimMax ? kDimMax : percent);
    return (p + kDimStep / 2) / kDimStep * kDimStep;
}

enum class Content { Flat, Sphere180, Sphere360 };

struct Input {
    bool on = false;       // the setting
    bool offered = false;  // the runtime offers ALPHA_BLEND and has not refused it in this run
    Content content = Content::Flat;
    int dimPercent = kDimDefault;
    float room[3] = {0.0f, 0.0f, 0.0f};  // the Room colour (used while passthrough is off)
};

struct Output {
    bool alphaBlend = false;  // submit with ALPHA_BLEND and the source-alpha flag on the eye layer
    float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};  // the eye picture's clear colour, premultiplied
};

// How long the room takes to appear and to go.
constexpr float kFadeSec = 0.25f;

// One per app; update() once a frame. While the setting has been off since the start (or the fade out is
// over) the result is exactly the Room colour with alpha 1 and no alpha blending.
class Blend {
public:
    Output update(const Input& in, float dt) {
        const bool active = in.on && in.offered;
        const float roomTarget = active ? 0.0f : 1.0f;
        const float cameraTarget = active && in.content == Content::Flat ? 1.0f : 0.0f;
        if (!in.offered) {  // nothing to fade with: the runtime would not show it
            roomColour_ = 1.0f;
            camera_ = 0.0f;
        } else {
            const float step = std::clamp(dt, 0.0f, kFadeSec) / kFadeSec;
            roomColour_ = toward(roomColour_, roomTarget, step);
            camera_ = toward(camera_, cameraTarget, step);
        }
        Output out;
        for (int k = 0; k < 3; ++k) out.clear[k] = roomColour_ >= 1.0f ? in.room[k] : in.room[k] * roomColour_;
        if (camera_ > 0.0f) {
            out.alphaBlend = true;
            out.clear[3] = 1.0f - camera_ * (1.0f - 0.01f * static_cast<float>(correctedDim(in.dimPercent)));
            // (Premultiplied: a colour is never brighter than its alpha.)
            for (int k = 0; k < 3; ++k) out.clear[k] = std::min(out.clear[k], out.clear[3]);
        }
        return out;
    }

private:
    static float toward(float v, float target, float step) {
        return v < target ? std::min(v + step, target) : std::max(v - step, target);
    }
    float roomColour_ = 1.0f;  // 1 = the Room colour, 0 = black
    float camera_ = 0.0f;      // 1 = the camera picture shows (at its dimming), 0 = solid
};

// The darker backing under a see-through menu (Frosted / Glass), as the alpha of a black sheet: with it at
// most this share of a white wall's light comes through, so white text keeps a contrast of 4.5 : 1.
// `clearAlpha` = Output::clear[3], `glassAlpha` = the slab's own alpha. 0 while passthrough is not visible.
constexpr float kFrostedLight = 0.10f;
constexpr float kGlassLight = 0.12f;
inline float menuBacking(int panelStyle, float glassAlpha, float clearAlpha) {
    if (panelStyle <= 0 || clearAlpha >= 1.0f) return 0.0f;  // Solid menus are opaque already
    const float light = (1.0f - clearAlpha) * (1.0f - std::clamp(glassAlpha, 0.0f, 1.0f));
    const float limit = panelStyle == 1 ? kFrostedLight : kGlassLight;
    return light <= limit ? 0.0f : 1.0f - limit / light;
}

}  // namespace pixelvr::passthrough
