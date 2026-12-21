#pragma once

// "Play on which screen?" (action menu page ScreenPicker) geometry in panel metres (y grows upward, origin =
// the dialog's centre). Pure: the renderer draws and hit-tests with it and the headless check
// (tools/ui_color_test.cpp) proves the caption under the screens never reaches the Cancel button at any
// Text Size (owner 2026-12-21: "Add as screen 3" sat on Cancel).

#include "gfx/ui_tokens.hpp"

#include <algorithm>

namespace pixelvr::screen_picker {

struct Rect {
    float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    float top() const { return cy + hh; }
    float bottom() const { return cy - hh; }
};

constexpr float kHalfW = 0.68f;
constexpr float kHalfH = 0.31f;

inline float textScale(float uiTextScale) { return std::clamp(uiTextScale, 0.85f, 1.75f); }

// Without a layout: three 16:9 tiles in a row (index = left-to-right position).
inline Rect tile(int i) { return {-0.42f + 0.42f * static_cast<float>(i), 0.005f, 0.18f, 0.18f * 9.0f / 16.0f}; }
// The tile's frame as drawn (the control around the live preview).
inline Rect tileFrame(int i) {
    const Rect r = tile(i);
    return {r.cx, r.cy, r.hw + 0.008f, r.hh + 0.008f};
}
// While a layout is in use: the arranged screens' preview, and the "Add" card right of it.
inline Rect preview(bool withAddCard) {
    return withAddCard ? Rect{-0.12f, 0.0f, 0.50f, 0.165f} : Rect{0.0f, 0.0f, 0.62f, 0.165f};
}
inline Rect addCard() { return {0.52f, 0.0f, 0.115f, 0.115f}; }

// The caption line's height (Secondary text at this Text Size) and its centre: under the preview (layout) or
// under each tile (no layout).
inline float captionH(float uiTextScale) { return uitok::kTextSecondary * textScale(uiTextScale); }
constexpr float kCaptionGap = 0.010f;  // preview / tile frame -> caption
constexpr float kCancelGap = 0.012f;   // caption -> Cancel
inline float captionY(bool spatial, bool withAddCard, float uiTextScale) {
    const float under = spatial ? preview(withAddCard).bottom() : tileFrame(0).bottom();
    return under - kCaptionGap - 0.5f * captionH(uiTextScale);
}

// Cancel (option 3): centred, below the lowest caption (moves down a little at the big Text Sizes; never
// above its old place).
inline Rect cancel(float uiTextScale) {
    float lowest = std::min(captionY(true, true, uiTextScale), captionY(false, false, uiTextScale));
    lowest -= 0.5f * captionH(uiTextScale);
    const float cy = std::min(-0.235f, lowest - kCancelGap - uitok::kCtlM);
    return {0.0f, cy, 0.105f, uitok::kCtlM};
}

}  // namespace pixelvr::screen_picker
