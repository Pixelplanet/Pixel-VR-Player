#pragma once
// The thumbnail filmstrip's window model (docs/PICTURE_VIEWER.md section 10). Pure logic, no UI and no
// I/O: the app hands it the folder size and the item on the screen, the renderer draws
// `visibleCount()` cells from `offset()`. Headless-tested in tools/picture_test.
//
// Layout rules:
//  - `capacity` cells fit on the strip (VulkanRenderer::kFilmstripCells).
//  - The item on the screen (current) is centred in the window, clamped at the folder's ends.
//  - Scrolling (stick / laser drag) moves the window without changing what the screen shows; the app
//    re-centres when the current item changes (a step, a selection, an automatic advance).
//  - Only the visible items are ever touched: 600 items cost the same as 9.

#include <algorithm>

namespace pixelvr {

class FilmstripModel {
public:
    static constexpr int kDefaultCapacity = 9;

    void reset() { *this = FilmstripModel(); }

    void setCapacity(int capacity) {
        capacity_ = std::max(1, capacity);
        clampOffset();
    }
    int capacity() const { return capacity_; }
    int count() const { return count_; }
    int offset() const { return offset_; }  // item index of the first cell
    int current() const { return current_; }
    int maxOffset() const { return std::max(0, count_ - capacity_); }
    int visibleCount() const { return std::max(0, std::min(capacity_, count_ - offset_)); }

    // A new folder / a new number of items: the current item is centred.
    void setState(int count, int current) {
        count_ = std::max(0, count);
        current_ = count_ > 0 ? std::clamp(current, 0, count_ - 1) : -1;
        if (current_ >= 0) centreOn(current_);
        else offset_ = 0;
    }

    // The item on the screen changed: re-centre it.
    void setCurrent(int current) {
        if (count_ <= 0) {
            current_ = -1;
            offset_ = 0;
            return;
        }
        centreOn(std::clamp(current, 0, count_ - 1));
    }

    void centreOn(int item) {
        if (count_ <= 0) return;
        current_ = std::clamp(item, 0, count_ - 1);
        offset_ = std::clamp(current_ - capacity_ / 2, 0, maxOffset());
    }

    // Sliding the strip (stick / laser drag): whole cells, clamped to the folder.
    void scrollBy(int deltaCells) {
        if (count_ <= 0 || deltaCells == 0) return;
        offset_ = std::clamp(offset_ + deltaCells, 0, maxOffset());
    }

    int cellOf(int item) const {
        if (item < offset_ || item >= offset_ + visibleCount()) return -1;
        return item - offset_;
    }
    int itemAt(int cell) const {
        if (cell < 0 || cell >= visibleCount()) return -1;
        return offset_ + cell;
    }

private:
    int count_ = 0;
    int capacity_ = kDefaultCapacity;
    int offset_ = 0;
    int current_ = -1;
    void clampOffset() { offset_ = std::clamp(offset_, 0, maxOffset()); }
};

}  // namespace pixelvr
