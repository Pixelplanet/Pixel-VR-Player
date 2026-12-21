#pragma once

// The dock's frame-step timecode plate (docs/FRAME_STEP.md): a glass pill centred under Play while a
// paused video is in frame-step mode, with "M:SS.mmm  ·  F 1234" in the heading font. Its sizes live
// here so the renderer and the headless check (tools/ui_color_test.cpp) agree on what fits.

#include "gfx/ui_tokens.hpp"

#include <algorithm>
#include <string>

namespace pixelvr::frame_step_plate {

// Centre kBarY - kBelowBar: top kBarY-0.147 (the transport well ends at -0.143, Play at -0.121), bottom
// kBarY-0.201 (the multi-screen row starts at -0.204; static_asserts in vulkan_renderer.cpp).
constexpr float kBelowBar = 0.174f;
constexpr float kHalfH = 0.027f;
constexpr float kMinHalfW = 0.16f;
constexpr float kMaxHalfW = 0.36f;   // the flank pills' inner edges are at |x| 0.375 (dock_layout.hpp)
constexpr float kPadX = 0.040f;      // each side; the right one holds the busy dot
constexpr float kMaxTextSize = 0.058f;  // line height: the digits stay inside the plate at any Text Size

// Line height of the readout at a Text Size: 1.25x the dock's time (kTextTitle), capped by the plate.
inline float nominalTextSize(float textScale) {
    return std::min(1.25f * uitok::kTextTitle * std::clamp(textScale, 0.85f, 1.75f), kMaxTextSize);
}
// The widest the readout may be.
constexpr float maxTextWidth() { return 2.0f * (kMaxHalfW - kPadX); }
// Shrinks `size` so a readout `width` wide (at `size`) fits.
inline float fittedTextSize(float size, float width) {
    return width > maxTextWidth() ? size * maxTextWidth() / width : size;
}
inline float halfWidth(float textWidth) { return std::clamp(0.5f * textWidth + kPadX, kMinHalfW, kMaxHalfW); }

// Width of `s` with tabular digits: every ASCII digit takes `digitW` (the widest digit's advance), so
// the readout does not shimmer while held steps change it 10 times a second. `measure` gives the width
// of the runs between digits.
template <class Measure>
float tabularWidth(const std::string& s, float digitW, Measure&& measure) {
    float w = 0.0f;
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] >= '0' && s[i] <= '9') {
            w += digitW;
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < s.size() && !(s[j] >= '0' && s[j] <= '9')) ++j;
        w += measure(s.substr(i, j - i));
        i = j;
    }
    return w;
}

}  // namespace pixelvr::frame_step_plate
