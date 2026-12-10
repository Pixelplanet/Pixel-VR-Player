#pragma once
// The filmstrip of a picture slideshow / a Play Folder playlist: which items of a long folder the dock
// draws (only the visible ones; a folder may hold 600+ photos), where the current item sits, and what a
// click on a thumbnail selects. Headless-testable: no UI, no I/O.
//
// Layout (see docs/PICTURE_VIEWER.md): a row under the transport dock, the dock's own width, the current
// item centred whenever the window allows it, a "12 / 48" counter at its left end.

#include <algorithm>

namespace pixelvr {

struct FilmstripWindow {
    int first = 0;         // first item drawn
    int count = 0;         // drawn items (<= maxVisible, <= itemCount)
    int currentSlot = -1;  // position of the current item within the window (-1: not drawn)
};

// Centres the current item, clamped to the folder's two ends (the first items start at slot 0, the last
// ones end at the right edge).
inline FilmstripWindow filmstripWindow(int itemCount, int current, int maxVisible = 7) {
    FilmstripWindow w;
    if (itemCount <= 0 || maxVisible <= 0) return w;
    const int drawn = std::min(maxVisible, itemCount);
    const int c = std::clamp(current, 0, itemCount - 1);
    w.count = drawn;
    w.first = std::clamp(c - drawn / 2, 0, itemCount - drawn);
    w.currentSlot = c - w.first;
    return w;
}

// A strip the user can slide (stick / laser drag) without moving the selection: the window's first item
// moves, the selection stays where it is until a thumbnail is chosen.
class FilmstripScroll {
public:
    void setItems(int count, int current, int maxVisible = 7) {
        count_ = std::max(0, count);
        maxVisible_ = std::max(1, maxVisible);
        current_ = count_ > 0 ? std::clamp(current, 0, count_ - 1) : 0;
        centre();
    }
    int count() const { return count_; }
    int current() const { return current_; }
    int visible() const { return std::min(maxVisible_, count_); }
    int first() const { return first_; }
    int slotOf(int item) const {
        const int s = item - first_;
        return (item >= 0 && item < count_ && s >= 0 && s < visible()) ? s : -1;
    }
    int itemAt(int slot) const {
        const int item = first_ + slot;
        return (slot >= 0 && slot < visible() && item < count_) ? item : -1;
    }
    // The window back around the current item (after the folder list changed, or a selection).
    void centre() {
        const FilmstripWindow w = filmstripWindow(count_, current_, maxVisible_);
        first_ = w.first;
    }
    void setCurrent(int item) {
        if (count_ <= 0) return;
        current_ = std::clamp(item, 0, count_ - 1);
        centre();
    }
    // Slides the window by `delta` items (negative = towards the start). True if it moved at all.
    bool scrollBy(int delta) {
        const int maxFirst = std::max(0, count_ - visible());
        const int before = first_;
        first_ = std::clamp(first_ + delta, 0, maxFirst);
        return first_ != before;
    }
    bool canScrollLeft() const { return first_ > 0; }
    bool canScrollRight() const { return first_ + visible() < count_; }

private:
    int count_ = 0;
    int current_ = 0;
    int first_ = 0;
    int maxVisible_ = 7;
};

}  // namespace pixelvr
