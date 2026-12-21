#pragma once

// "Play on which screen?" (action menu page ScreenPicker) geometry in panel metres (y grows upward, origin =
// the dialog's centre). Pure: the renderer draws and hit-tests with it and the headless check
// (tools/ui_color_test.cpp) proves the caption under the screens never reaches the Cancel button at any
// Text Size (owner 2026-12-21: "Add as screen 3" sat on Cancel), that the fitted screens stay inside the
// preview at a usable size, and that the controller walks them in reading order.

#include "gfx/ui_tokens.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace pixelvr::screen_picker {

struct Rect {
    float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    float top() const { return cy + hh; }
    float bottom() const { return cy - hh; }
    float left() const { return cx - hw; }
    float right() const { return cx + hw; }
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
// Spatial picker: the screens as they sit (or will sit once the new one is added), the new screen among
// them as a dashed "ghost" tile where it opens. (The old "Add a screen" card beside the preview is gone:
// owner 2026-12-21, the new screen shows where it will be opened.)
inline Rect preview() { return {0.0f, 0.0f, 0.62f, 0.165f}; }

// The screens' outlines seen from the view (any units, y up) fitted into `box`: one scale for all
// (92 % of the box at most, as the renderer draws them), centred. Returns the scale (0: nothing to fit).
inline float fitScale(float w, float h, const Rect& box) {
    if (!(w > 0.0f) || !(h > 0.0f)) return 0.0f;
    return std::min(1.84f * box.hw / w, 1.84f * box.hh / h);
}
inline float fitTiles(const Rect* view, int n, const Rect& box, Rect* out) {
    float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
    for (int i = 0; i < n; ++i) {
        minX = std::min(minX, view[i].left());
        maxX = std::max(maxX, view[i].right());
        minY = std::min(minY, view[i].bottom());
        maxY = std::max(maxY, view[i].top());
    }
    const float k = n > 0 ? fitScale(maxX - minX, maxY - minY, box) : 0.0f;
    const float mx = 0.5f * (minX + maxX), my = 0.5f * (minY + maxY);
    for (int i = 0; i < n; ++i) {
        out[i] = {box.cx + (view[i].cx - mx) * k, box.cy + (view[i].cy - my) * k, view[i].hw * k, view[i].hh * k};
    }
    return k;
}

// Controller order of the fitted tiles: rows (a tile joins the row whose first tile its centre lies beside),
// top row first, each left to right. `ids[i]` names rects[i].
inline std::vector<std::vector<int>> readingRows(const std::vector<int>& ids, const std::vector<Rect>& rects) {
    std::vector<std::size_t> byY(ids.size());
    for (std::size_t i = 0; i < byY.size(); ++i) byY[i] = i;
    std::stable_sort(byY.begin(), byY.end(), [&](std::size_t a, std::size_t b) { return rects[a].cy > rects[b].cy; });
    std::vector<std::vector<std::size_t>> rows;
    for (std::size_t i : byY) {
        if (!rows.empty()) {
            const Rect& head = rects[rows.back().front()];
            if (rects[i].cy >= head.bottom() && rects[i].cy <= head.top()) {
                rows.back().push_back(i);
                continue;
            }
        }
        rows.push_back({i});
    }
    std::vector<std::vector<int>> out;
    for (auto& row : rows) {
        std::stable_sort(row.begin(), row.end(), [&](std::size_t a, std::size_t b) { return rects[a].cx < rects[b].cx; });
        out.emplace_back();
        for (std::size_t i : row) out.back().push_back(ids[i]);
    }
    return out;
}
// Up (dy < 0) / Down (dy > 0) from tile `id`: the nearest tile (by centre x) in the row above / below,
// kNone at the top, kBelow past the bottom row (the Cancel button), kNone when `id` is not a tile.
constexpr int kNone = -1;
constexpr int kBelow = -2;
inline int verticalStep(const std::vector<int>& ids, const std::vector<Rect>& rects, int id, int dy) {
    const std::vector<std::vector<int>> rows = readingRows(ids, rects);
    auto rectOf = [&](int x) -> const Rect& {
        return rects[static_cast<std::size_t>(std::find(ids.begin(), ids.end(), x) - ids.begin())];
    };
    for (std::size_t r = 0; r < rows.size(); ++r) {
        if (std::find(rows[r].begin(), rows[r].end(), id) == rows[r].end()) continue;
        if (dy > 0 && r + 1 >= rows.size()) return kBelow;
        if (dy < 0 && r == 0) return kNone;
        const std::vector<int>& to = rows[dy > 0 ? r + 1 : r - 1];
        const float x = rectOf(id).cx;
        int best = to.front();
        for (int c : to) {
            if (std::fabs(rectOf(c).cx - x) < std::fabs(rectOf(best).cx - x)) best = c;
        }
        return best;
    }
    return kNone;
}

// The new screen's dashed tile: its "+" is raised by kGhostPlusLift with "New screen" (Caption text) under
// it when the tile is tall enough for both (else the "+" alone, centred).
constexpr float kGhostPlusLift = 0.012f;
inline float ghostLabelH(float uiTextScale) { return uitok::kTextCaption * textScale(uiTextScale); }
inline bool ghostLabelFits(float tileH, float uiTextScale) {
    return tileH >= 0.10f && 0.5f * tileH >= 0.020f + ghostLabelH(uiTextScale) + 0.006f;
}
inline float ghostLabelDy(float uiTextScale) { return -0.020f - 0.5f * ghostLabelH(uiTextScale); }

// The caption line's height (Secondary text at this Text Size) and its centre: under the preview (spatial)
// or under each tile (row of tiles).
inline float captionH(float uiTextScale) { return uitok::kTextSecondary * textScale(uiTextScale); }
constexpr float kCaptionGap = 0.010f;  // preview / tile frame -> caption
constexpr float kCancelGap = 0.012f;   // caption -> Cancel
inline float captionY(bool spatial, float uiTextScale) {
    const float under = spatial ? preview().bottom() : tileFrame(0).bottom();
    return under - kCaptionGap - 0.5f * captionH(uiTextScale);
}

// Cancel (option 3): centred, below the lowest caption (moves down a little at the big Text Sizes; never
// above its old place).
inline Rect cancel(float uiTextScale) {
    float lowest = std::min(captionY(true, uiTextScale), captionY(false, uiTextScale));
    lowest -= 0.5f * captionH(uiTextScale);
    const float cy = std::min(-0.235f, lowest - kCancelGap - uitok::kCtlM);
    return {0.0f, cy, 0.105f, uitok::kCtlM};
}

}  // namespace pixelvr::screen_picker
