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

// Screens in Passthrough: how much is left of the screens while looking around (look_around.hpp), in percent.
constexpr int kScreenSteps[] = {0, 10, 20, 35, 50};
constexpr int kScreensDefault = 20;
constexpr int correctedScreens(int percent) {
    int best = kScreenSteps[0];
    for (int s : kScreenSteps) {
        const int d = s > percent ? s - percent : percent - s, b = best > percent ? best - percent : percent - best;
        if (d < b) best = s;
    }
    return best;
}

enum class Content { Flat, Sphere180, Sphere360 };

struct Input {
    bool on = false;       // the setting
    bool offered = false;  // the runtime offers ALPHA_BLEND and has not refused it in this run
    Content content = Content::Flat;
    // The main screen is opening a file: its real format is only certain once that is done, so `content`
    // may say Flat for a 180 / 360 file until then. `expectImmersive`: what is known about it says 180 / 360.
    bool opening = false;
    bool expectImmersive = false;
    int dimPercent = kDimDefault;
    float room[3] = {0.0f, 0.0f, 0.0f};  // the Room colour (used while passthrough is off)
    // Looking around: over anything that is open, 180 / 360 too, and whatever `on` says.
    bool look = false;
    int screensPercent = kScreensDefault;
    int lookDimPercent = 0;
};

struct Output {
    bool alphaBlend = false;  // submit with ALPHA_BLEND and the source-alpha flag on the eye layer
    float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};  // the eye picture's clear colour, premultiplied
    // Looking around: 0 = not at all, 1 = fully there. Above 0 every screen is drawn into the eye picture,
    // `scene` opaque, and `clear` goes behind that afterwards (see sceneOver).
    float look = 0.0f;
    float scene = 1.0f;
};

// The eye picture while looking around, per channel: `v` (alpha `a`) is what was drawn of the scene into a
// fully transparent picture, `clear` the clear colour's same channel. The renderer does it in two draws over
// the whole picture: everything times `scene`, then the clear colour under it.
constexpr float sceneOver(float v, float a, float scene, float clear) {
    return v * scene + (1.0f - a * scene) * clear;
}

// How long the room takes to appear and to go.
constexpr float kFadeSec = 0.25f;

// One per app; update() once a frame. While the setting has been off since the start (or the fade out is
// over) the result is exactly the Room colour with alpha 1 and no alpha blending.
class Blend {
public:
    Output update(const Input& in, float dt) {
        // While a file opens, a "Flat" is not believed after 180 / 360 (the next clip of a VR folder would
        // flash the bright room), nor when the file is known to be 180 / 360 already.
        if (!in.opening || in.content != Content::Flat) {
            content_ = in.content;
        } else if (in.expectImmersive && content_ == Content::Flat) {
            content_ = Content::Sphere360;
        }
        const bool active = in.on && in.offered;
        const float roomTarget = active ? 0.0f : 1.0f;
        const float cameraTarget = active && content_ == Content::Flat ? 1.0f : 0.0f;
        if (!in.offered) {  // nothing to fade with: the runtime would not show it
            roomColour_ = 1.0f;
            camera_ = 0.0f;
            look_ = 0.0f;
        } else {
            const float step = std::clamp(dt, 0.0f, kFadeSec) / kFadeSec;
            roomColour_ = toward(roomColour_, roomTarget, step);
            camera_ = toward(camera_, cameraTarget, step);
            look_ = toward(look_, in.look ? 1.0f : 0.0f, step);
        }
        Output out;
        for (int k = 0; k < 3; ++k) out.clear[k] = roomColour_ >= 1.0f ? in.room[k] : in.room[k] * roomColour_;
        if (camera_ > 0.0f) {
            out.alphaBlend = true;
            out.clear[3] = 1.0f - camera_ * (1.0f - 0.01f * static_cast<float>(correctedDim(in.dimPercent)));
            // (Premultiplied: a colour is never brighter than its alpha.)
            for (int k = 0; k < 3; ++k) out.clear[k] = std::min(out.clear[k], out.clear[3]);
        }
        if (look_ > 0.0f) {
            out.alphaBlend = true;
            out.look = look_;
            out.scene = 1.0f - look_ * (1.0f - 0.01f * static_cast<float>(correctedScreens(in.screensPercent)));
            for (int k = 0; k < 3; ++k) out.clear[k] *= 1.0f - look_;
            out.clear[3] += look_ * (0.01f * static_cast<float>(correctedDim(in.lookDimPercent)) - out.clear[3]);
        }
        return out;
    }

private:
    static float toward(float v, float target, float step) {
        return v < target ? std::min(v + step, target) : std::max(v - step, target);
    }
    Content content_ = Content::Flat;  // what the room was last decided by
    float roomColour_ = 1.0f;  // 1 = the Room colour, 0 = black
    float camera_ = 0.0f;      // 1 = the camera picture shows (at its dimming), 0 = solid
    float look_ = 0.0f;        // 1 = looking around
};

// Whether the runtime's xrEndFrame errors mean that it refuses ALPHA_BLEND although it lists it. Only the
// blend mode's own error, or the same frame going through as OPAQUE, says so: any other error is an
// ordinary failed frame, and the next one tries ALPHA_BLEND again.
enum class EndFrame { Ok, BlendUnsupported, SessionGone, OtherError };
class Refusal {
public:
    // After this many frames that failed both ways in a row, one goes out as OPAQUE only. (A runtime
    // that counts a failed frame as ended fails the second try whatever the reason was: without this
    // the picture would stay away for good.)
    static constexpr int kProbeAfter = 10;

    bool refused() const { return refused_; }
    bool probeDue() const { return !refused_ && doubtful_ >= kProbeAfter; }
    // A frame with ALPHA_BLEND ended. True: submit it again as OPAQUE and report that to opaqueEnded().
    bool alphaEnded(EndFrame result) {
        if (result == EndFrame::Ok) {
            accepted_ = true;
            doubtful_ = 0;
        }
        if (result == EndFrame::BlendUnsupported) refused_ = true;
        return refused_ || (result == EndFrame::OtherError && !accepted_);
    }
    // That second try, or the OPAQUE frame that probeDue() asked for, ended.
    void opaqueEnded(bool ok) {
        if (ok) refused_ = true;
        else doubtful_ = probeDue() ? 0 : doubtful_ + 1;
    }

private:
    bool refused_ = false;   // for the rest of this run
    bool accepted_ = false;  // a frame with ALPHA_BLEND went through
    int doubtful_ = 0;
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
