#pragma once
// The thumbnail filmstrip's row model (docs/PICTURE_VIEWER.md section 10). Pure logic, no UI and no
// I/O: the app hands it the folder size, each item's width once its thumbnail's shape is known, and the
// item on the screen; it says where every item is and which ones the strip shows. Headless-tested in
// tools/picture_test.
//
// Layout rules:
//  - The items sit side by side in one row, each as wide as its picture's shape (a portrait is narrow),
//    with the same gap between any two: no 16:9 slot around a portrait.
//  - The strip is a fixed window onto the row (`stripWidth`, or the whole row when it is shorter, which
//    is then centred). `scroll()` is the row position at the strip's centre, in metres.
//  - Following (the start, and after "back to the current one"): the current item glides to the centre
//    whenever it changes (clamped at the folder's ends).
//  - The user moving the strip (a laser drag, the stick) stops following: the strip stays where it was
//    put, also when the slideshow moves on, until returnToCurrent().
//  - An item whose width changes left of the centre moves the row under it, so what is centred stays put.
//  - Only the items in view are ever drawn: 600 items cost the same as 9 (the row is a prefix sum).

#include <algorithm>
#include <cmath>
#include <vector>

namespace pixelvr {

class FilmstripRow {
public:
    void reset(int count, float stripWidth, float gap, float defaultWidth) {
        count_ = std::max(0, count);
        stripW_ = std::max(0.01f, stripWidth);
        gap_ = std::max(0.0f, gap);
        defaultW_ = std::max(0.001f, defaultWidth);
        widths_.assign(static_cast<std::size_t>(count_), defaultW_);
        rebuild();
        current_ = -1;
        follow_ = true;
        scroll_ = target_ = clampScroll(0.0f);
        jumped_ = true;
    }

    int count() const { return count_; }
    int current() const { return current_; }
    bool following() const { return follow_; }
    float scroll() const { return scroll_; }
    float target() const { return target_; }
    float gap() const { return gap_; }

    float itemLeft(int i) const { return valid(i) ? starts_[static_cast<std::size_t>(i)] : 0.0f; }
    float itemWidth(int i) const { return valid(i) ? widths_[static_cast<std::size_t>(i)] : 0.0f; }
    float itemCentre(int i) const { return itemLeft(i) + 0.5f * itemWidth(i); }
    // The item's centre on the strip (0 = the strip's centre; panel metres).
    float itemX(int i) const { return itemCentre(i) - scroll_; }

    float total() const { return count_ > 0 ? starts_.back() - gap_ : 0.0f; }
    // Half the strip as drawn: the fixed window, or the whole (centred) row when it is shorter.
    float halfWidth() const { return 0.5f * std::min(stripW_, total()); }
    bool scrollable() const { return total() > stripW_ + 0.0005f; }

    float clampScroll(float s) const {
        const float t = total();
        if (t <= stripW_) return 0.5f * t;
        return std::clamp(s, 0.5f * stripW_, t - 0.5f * stripW_);
    }

    // A width became known (the thumbnail's shape). The view stays steady: when the item is left of the
    // centre, the row moves under the strip by as much as the item changed. True when it changed.
    bool setWidth(int i, float w) {
        if (!valid(i)) return false;
        w = std::max(0.001f, w);
        float& cur = widths_[static_cast<std::size_t>(i)];
        if (std::fabs(cur - w) < 0.0005f) return false;
        const float d = w - cur;
        // The part of the change left of the centre moves the row (all of it for an item left of the
        // centre, a share for one the centre is on).
        const float left = itemLeft(i);
        float shift = itemCentre(i) < scroll_ ? d : 0.0f;
        if (left < scroll_ && scroll_ < left + cur) shift = d * (scroll_ - left) / cur;
        cur = w;
        rebuild();
        scroll_ += shift;
        target_ += shift;
        scroll_ = clampScroll(scroll_);
        target_ = clampScroll(target_);
        return true;
    }

    // The item on the screen. Following: the strip glides to it (the first time it is simply there).
    void setCurrent(int i) {
        current_ = count_ > 0 ? std::clamp(i, 0, count_ - 1) : -1;
        if (follow_ && current_ >= 0) {
            target_ = clampScroll(itemCentre(current_));
            if (jumped_) scroll_ = target_;
        }
        jumped_ = false;
    }

    // The user moves the strip: it stays where it is put (no following until returnToCurrent()).
    void dragBy(float dx) {
        follow_ = false;
        scroll_ = clampScroll(scroll_ - dx);
        target_ = scroll_;
    }
    void nudge(float metres) {
        follow_ = false;
        target_ = clampScroll(target_ + metres);
    }
    void returnToCurrent() {
        follow_ = true;
        if (current_ >= 0) target_ = clampScroll(itemCentre(current_));
    }
    // The strip was moved so the current item is not (wholly) in view: the "back to the current one" button.
    bool awayFromCurrent() const {
        if (!scrollable() || current_ < 0 || follow_) return false;
        const float x = itemCentre(current_) - target_;
        return std::fabs(x) > halfWidth() - 0.5f * itemWidth(current_) + 0.002f;
    }

    // Advances a glide (none while the hand holds the strip). A move longer than `jumpBeyond` metres is
    // not animated through every item: it is simply there.
    void tick(float dt, bool held, float tau = 0.07f, float jumpBeyond = 3.0f) {
        if (follow_ && current_ >= 0) target_ = clampScroll(itemCentre(current_));
        target_ = clampScroll(target_);
        if (held) return;
        const float d = target_ - scroll_;
        if (std::fabs(d) > jumpBeyond) {
            scroll_ = target_;
            return;
        }
        scroll_ += d * (1.0f - std::exp(-std::max(0.0f, std::min(dt, 0.1f)) / tau));
        if (std::fabs(target_ - scroll_) < 0.0005f) scroll_ = target_;
    }

    // The items at least partly within `margin` metres of the strip: [first, last], none if first > last.
    void range(float margin, int& first, int& last) const {
        first = 0;
        last = -1;
        if (count_ <= 0) return;
        const float lo = scroll_ - halfWidth() - margin;
        const float hi = scroll_ + halfWidth() + margin;
        // starts_[i+1] - gap is item i's right edge.
        const auto itFirst = std::upper_bound(starts_.begin() + 1, starts_.end(), lo + gap_);
        first = static_cast<int>(itFirst - (starts_.begin() + 1));
        const auto itLast = std::lower_bound(starts_.begin(), starts_.end() - 1, hi);
        last = static_cast<int>(itLast - starts_.begin()) - 1;
        first = std::clamp(first, 0, count_ - 1);
        last = std::clamp(last, -1, count_ - 1);
    }

    // The item under the strip x (0 = the strip's centre), its half gap on each side included; -1 if none.
    int itemAtX(float x) const {
        if (count_ <= 0 || std::fabs(x) > halfWidth() + 0.5f * gap_) return -1;
        const float r = scroll_ + x;
        const auto it = std::upper_bound(starts_.begin(), starts_.end() - 1, r + 0.5f * gap_);
        const int i = static_cast<int>(it - starts_.begin()) - 1;
        if (!valid(i)) return -1;
        return r <= itemLeft(i) + itemWidth(i) + 0.5f * gap_ ? i : -1;
    }

private:
    int count_ = 0;
    float stripW_ = 1.0f;
    float gap_ = 0.0f;
    float defaultW_ = 0.1f;
    std::vector<float> widths_;
    std::vector<float> starts_{0.0f};  // starts_[i] = item i's left edge; starts_[count] = total + gap
    int current_ = -1;
    bool follow_ = true;
    bool jumped_ = true;  // (the first current after a reset is not glided to)
    float scroll_ = 0.0f;
    float target_ = 0.0f;

    bool valid(int i) const { return i >= 0 && i < count_; }
    void rebuild() {
        starts_.assign(static_cast<std::size_t>(count_) + 1, 0.0f);
        for (int i = 0; i < count_; ++i) {
            starts_[static_cast<std::size_t>(i) + 1] = starts_[static_cast<std::size_t>(i)] +
                                                       widths_[static_cast<std::size_t>(i)] + gap_;
        }
    }
};

// Whose the sticks are while the laser is on the strip. A push left / right there slides the strip and
// nothing else: no scrub (right stick), no 30 s skip (left stick), also when the laser leaves the strip
// before the stick is back in the middle. Up / down still moves the screen, and a scrub under way goes on
// when the laser only crosses the strip. Away from the strip nothing is touched.
class FilmstripStick {
public:
    struct Raw {  // the sticks as they are, also while something else has blanked them for the app
        float lx, ly, rx, ry;
    };
    struct Sticks {
        float& lx;
        float& ly;
        float& rx;
        float& ry;
        float& x;  // both combined: the values of the stick pushed further
        float& y;
    };

    // Every frame. Takes what is the strip's out of the sticks; returns the push for the strip (0 = none).
    float update(bool onStrip, bool scrubbing, const Raw& raw, const Sticks& s) {
        const float l = take(left_, onStrip, raw.lx, raw.ly, s.lx, s.ly, s.x, s.y);
        const float r = take(right_, onStrip && !scrubbing, raw.rx, raw.ry, s.rx, s.ry, s.x, s.y);
        return std::fabs(r) > std::fabs(l) ? r : l;
    }

private:
    enum class Axis { None, Sideways, UpDown };
    struct Stick {
        Axis axis = Axis::None;
        bool strip = false;  // its push left / right is the strip's until it is back in the middle
    };
    Stick left_, right_;

    static constexpr float kRest = 0.15f;    // in the middle, as for the scrub, the zoom and the distance
    static constexpr float kDecide = 0.25f;  // far enough to tell the direction (App::stickAxis_)
    static constexpr float kTurn = 0.6f;     // the other direction, clearly

    static float take(Stick& st, bool mine, float rawX, float rawY, float& x, float& y, float& bothX, float& bothY) {
        const float ax = std::fabs(rawX), ay = std::fabs(rawY);
        if (std::max(ax, ay) <= kRest) {
            st = {};
            return 0.0f;
        }
        if (st.axis == Axis::None && std::max(ax, ay) > kDecide) st.axis = ay > ax ? Axis::UpDown : Axis::Sideways;
        else if (st.axis == Axis::UpDown && ax >= kTurn && ax >= ay) st.axis = Axis::Sideways;
        else if (st.axis == Axis::Sideways && ay >= kTurn && ay > ax) st.axis = Axis::UpDown;
        const bool upDown = st.axis == Axis::UpDown || (st.axis == Axis::None && ay > ax);
        if (mine && !upDown) st.strip = true;
        if (!mine && !st.strip) return 0.0f;
        const float push = mine && !upDown ? x : 0.0f;
        const bool both = std::fabs(bothX - x) < 1e-4f && std::fabs(bothY - y) < 1e-4f;  // (it is the combined one)
        if (both) bothX = 0.0f;
        x = 0.0f;
        if (!upDown) {
            if (both) bothY = 0.0f;
            y = 0.0f;
        }
        return push;
    }
};

}  // namespace pixelvr
