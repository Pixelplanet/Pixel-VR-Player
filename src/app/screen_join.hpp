#pragma once

// How a new screen joins the screens on show. Pure (no App / renderer types): App::joinArrangement applies
// the plan and the "Play on which screen?" picker previews the very same plan, so the dashed "new screen"
// tile always sits where the screen will open (owner 2026-12-21). Checked headlessly by ui_color_test.

#include <algorithm>
#include <string>
#include <vector>

namespace pixelvr::screen_join {

// Layout presets, numbered as App::ArrangePreset.
constexpr int kSideBySide = 0;
constexpr int kTwoBelowOneAbove = 1;
constexpr int kStacked = 2;
constexpr int kCinema = 3;

struct JoinInput {
    std::vector<int> order;            // the layout in use: position -> screen slot
    int preset = kSideBySide;
    bool layoutActive = false;         // a layout is in place
    bool layoutBroken = false;         // a screen was moved out of it: free placement until all close
    bool rowOfThreeChosen = false;     // the user applied "side by side" with three screens
    std::vector<int> busyLeftToRight;  // screens playing / loading, left to right as they sit
    int slot = -1;                     // the screen being added
};

struct JoinPlan {
    bool layout = false;     // false: free placement (beside the others)
    std::vector<int> order;  // the layout after the add
    int preset = kSideBySide;
    std::vector<int> pruned;  // stale layout entries left out (a slot with nothing on it any more)
};

inline bool has(const std::vector<int>& v, int x) { return std::find(v.begin(), v.end(), x) != v.end(); }

inline JoinPlan planJoin(const JoinInput& in) {
    JoinPlan p;
    p.preset = in.preset;
    if (!in.layoutActive && in.layoutBroken) return p;  // free placement until all screens close
    if (!in.layoutActive) {
        // No layout yet: one starts (side by side unless another was chosen) with the screens already on
        // show, left to right as they sit.
        for (int s : in.busyLeftToRight) {
            if (s != in.slot && !has(p.order, s)) p.order.push_back(s);
        }
    } else if (has(in.order, in.slot)) {
        // A screen that already has its place (a reopen: Play Folder's next file, a Replace, an audio-track
        // or FS3D reopen, or a new screen in a minimized music screen's old place): the layout stays as it
        // is, gaps included, so no other screen moves and a minimized music screen keeps its place.
        p.order = in.order;
    } else {
        // A screen joins: the layout in use, without entries whose screen has nothing on it any more (a
        // music screen minimized to the side panel kept its place in the order).
        for (int s : in.order) {
            if (has(in.busyLeftToRight, s)) p.order.push_back(s);
            else p.pruned.push_back(s);
        }
    }
    p.layout = true;
    if (in.slot < 0 || has(p.order, in.slot)) return p;  // (already placed: it keeps its position)
    // A third screen: two below, one above is the standard (three in a row is wide and small), the new
    // one on top (position 0) so the two playing screens stay side by side.
    if (p.order.size() == 2 && p.preset == kSideBySide && !in.rowOfThreeChosen) p.preset = kTwoBelowOneAbove;
    if (p.preset == kTwoBelowOneAbove && p.order.size() == 2) {
        p.order.insert(p.order.begin(), in.slot);
    } else {
        p.order.push_back(in.slot);
    }
    return p;
}

// How big a screen is in its layout, whatever the video's resolution: as wide as fits `w`, but no higher than
// `h` (metres at the usual 3 m; measured from screens the owner sized by hand, 2026-12-25). Wide films and 16:9
// videos fill the same width, and two or three of them stay in view.
struct ScreenFit {
    float w = 3.2f, h = 1.8f;
};
constexpr ScreenFit kFitAlone{4.4f, 2.475f};  // about 80 degrees
constexpr ScreenFit kFitTwoBeside{2.9f, 1.62f};
constexpr ScreenFit kFitThreeBeside{2.32f, 1.296f};
constexpr ScreenFit kFitTwoStacked{3.3f, 1.35f};
constexpr ScreenFit kFitThreeStacked{2.5f, 1.044f};
constexpr ScreenFit kFitTwoBelowOneAbove{2.9f, 1.25f};
constexpr ScreenFit kFitCinemaMain{3.6f, 1.8f};
constexpr ScreenFit kFitCinemaSide{2.0f, 1.116f};
// The scale of a screen (1 = 1.8 m high, as wide as its picture's shape makes it).
inline float fitScale(const ScreenFit& f, float aspect) {
    return std::min(f.w / (1.8f * std::max(aspect, 0.1f)), f.h / 1.8f);
}

// Rows of layout positions (top row first, each left to right) for `n` screens, as
// App::computeArrangement lays them out.
inline std::vector<std::vector<int>> rowsFor(int preset, int n) {
    std::vector<std::vector<int>> rows;
    if (n <= 0) return rows;
    if (preset == kTwoBelowOneAbove && n != 3) preset = kSideBySide;
    switch (preset) {
        case kStacked:
            for (int i = 0; i < n; ++i) rows.push_back({i});
            break;
        case kTwoBelowOneAbove:
            rows = {{0}, {1, 2}};
            break;
        case kCinema:
            if (n >= 3) rows = {{1, 0, 2}};
            else if (n == 2) rows = {{1, 0}};
            else rows = {{0}};
            break;
        default:
            rows.emplace_back();
            for (int i = 0; i < n; ++i) rows.back().push_back(i);
            break;
    }
    return rows;
}

// "screen 2", "screens 1 and 2", "screens 1, 2 and 3" (slots are 0-based, names 1-based).
inline std::string screensText(const std::vector<int>& slots) {
    std::string s = slots.size() == 1 ? "screen " : "screens ";
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (i > 0) s += (i + 1 == slots.size()) ? " and " : ", ";
        s += std::to_string(slots[i] + 1);
    }
    return s;
}

// Where the new screen opens, for the picker's caption: "(opens above screens 1 and 2)", and a short form
// for when that does not fit ("(on top)"). Empty when there is nothing to say (no other screen).
struct Where {
    std::string full;
    std::string brief;
};
inline Where describe(const JoinPlan& plan, int slot) {
    Where w;
    const auto at = std::find(plan.order.begin(), plan.order.end(), slot);
    if (at == plan.order.end() || plan.order.size() < 2) return w;
    const int pos = static_cast<int>(at - plan.order.begin());
    const std::vector<std::vector<int>> rows = rowsFor(plan.preset, static_cast<int>(plan.order.size()));
    auto slotsOf = [&](const std::vector<int>& row) {
        std::vector<int> out;
        for (int p : row) out.push_back(plan.order[static_cast<std::size_t>(p)]);
        return out;
    };
    for (std::size_t r = 0; r < rows.size(); ++r) {
        const std::vector<int>& row = rows[r];
        const auto it = std::find(row.begin(), row.end(), pos);
        if (it == row.end()) continue;
        const std::size_t i = static_cast<std::size_t>(it - row.begin());
        if (row.size() > 1) {
            if (i > 0 && i + 1 < row.size()) {
                w.full = "(opens between " + screensText(slotsOf({row[i - 1], row[i + 1]})) + ")";
                w.brief = "(in the middle)";
            } else if (i > 0) {
                w.full = "(opens right of " + screensText(slotsOf({row[i - 1]})) + ")";
                w.brief = "(on the right)";
            } else {
                w.full = "(opens left of " + screensText(slotsOf({row[i + 1]})) + ")";
                w.brief = "(on the left)";
            }
        } else if (r > 0 && r + 1 < rows.size()) {
            w.full = "(opens between " + screensText(slotsOf({rows[r - 1].front(), rows[r + 1].front()})) + ")";
            w.brief = "(in the middle)";
        } else if (r + 1 < rows.size()) {
            w.full = "(opens above " + screensText(slotsOf(rows[r + 1])) + ")";
            w.brief = "(on top)";
        } else if (r > 0) {
            w.full = "(opens below " + screensText(slotsOf(rows[r - 1])) + ")";
            w.brief = "(at the bottom)";
        }
        return w;
    }
    return w;
}
// Free placement (no layout): screen 2 opens left of the others, screen 3 right of them, the main screen
// in front.
inline Where describeFree(int slot, const std::vector<int>& busyLeftToRight) {
    Where w;
    std::vector<int> others;
    for (int s : busyLeftToRight) {
        if (s != slot) others.push_back(s);
    }
    if (others.empty()) return w;
    if (slot == 0) {
        w.full = "(opens in front)";
        w.brief = "(in front)";
        return w;
    }
    const bool left = slot == 1;
    const std::string whom = others.size() == 1 ? screensText(others) : std::string("the others");
    w.full = std::string(left ? "(opens left of " : "(opens right of ") + whom + ")";
    w.brief = left ? "(on the left)" : "(on the right)";
    return w;
}

// Free placement, a slot that still has a place of its own (a music screen minimized to the side panel
// after it was moved): the new screen opens there, so the caption says where that is from the others.
// x grows to the right, y upwards (angles seen from the view, any common origin).
struct Spot {
    int slot = -1;
    float x = 0.0f;
    float y = 0.0f;
};
inline Where describeFreeAt(const Spot& self, const std::vector<Spot>& others) {
    Where w;
    if (others.empty()) return w;
    float minX = others.front().x, maxX = minX, minY = others.front().y, maxY = minY;
    for (const Spot& o : others) {
        minX = std::min(minX, o.x);
        maxX = std::max(maxX, o.x);
        minY = std::min(minY, o.y);
        maxY = std::max(maxY, o.y);
    }
    const auto whom = [&](const std::vector<Spot>& v) {
        if (v.size() != 1) return std::string("the others");
        return screensText({v.front().slot});
    };
    // (Beyond the others by more than ~9 degrees: screens sit far further apart than that.)
    constexpr float kNear = 0.15f;
    const float outX = std::max({minX - self.x - kNear, self.x - maxX - kNear, 0.0f});
    const float outY = std::max({minY - self.y - kNear, self.y - maxY - kNear, 0.0f});
    if (outX > 0.0f && outX >= outY) {
        const bool left = self.x < 0.5f * (minX + maxX);
        w.full = std::string(left ? "(opens left of " : "(opens right of ") + whom(others) + ")";
        w.brief = left ? "(on the left)" : "(on the right)";
    } else if (outY > 0.0f) {
        const bool above = self.y > 0.5f * (minY + maxY);
        w.full = std::string(above ? "(opens above " : "(opens below ") + whom(others) + ")";
        w.brief = above ? "(on top)" : "(at the bottom)";
    } else {
        // Among the others: between the nearest one on each side (left / right, else below / above).
        const Spot* a = nullptr;
        const Spot* b = nullptr;
        const bool across = maxX - minX >= maxY - minY;
        for (const Spot& o : others) {
            const float d = across ? o.x - self.x : o.y - self.y;
            if (d <= 0.0f && (a == nullptr || d > (across ? a->x - self.x : a->y - self.y))) a = &o;
            if (d > 0.0f && (b == nullptr || d < (across ? b->x - self.x : b->y - self.y))) b = &o;
        }
        if (a != nullptr && b != nullptr) {
            std::vector<int> pair = {a->slot, b->slot};
            std::sort(pair.begin(), pair.end());
            w.full = "(opens between " + screensText(pair) + ")";
        } else {
            w.full = "(opens among the others)";
        }
        w.brief = "(in the middle)";
    }
    return w;
}

}  // namespace pixelvr::screen_join
