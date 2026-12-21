// Frame steps on the hardware session (docs/FRAME_STEP.md "Engine behavior"): the decoded pictures kept
// around the shown one, so most steps of a hold need no decoding. Each picture stays in the capture
// buffer the session decoded it into (the engine keeps a reference); there are never more of them than
// playback's own frame queue holds (`capacity` = that queue's length), so stepping takes no buffer the
// decoder would not also be without while playing.
//
// Pictures are ordered by timestamp. A step may only be answered from here when the window knows the
// answer is the direct neighbour: every entry remembers the timestamp of the picture the decoder gave out
// right before it in the same continuous run (`prev`, kNone when unknown). Two pictures with the same
// timestamp: the first one stays (what the software step decoder shows too). When the window is full the
// entry farthest from the cursor (the picture a step starts from) goes; of two as far, the later one.
//
// Pure, no FFmpeg: tools/decoder_policy_test checks it. T is the engine's picture handle (it owns the
// dma-buf fd and the decoder frame reference, released when the entry goes) or anything copyable.
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace pixelvr {

template <class T>
class StepWindow {
public:
    static constexpr int64_t kNone = std::numeric_limits<int64_t>::min();
    struct Entry {
        int64_t pts = kNone;
        int64_t prev = kNone;  // the picture decoded right before this one in the same run (kNone: unknown)
        T value{};
    };

    explicit StepWindow(size_t capacity = 1) : capacity_(capacity < 1 ? 1 : capacity) {}

    size_t capacity() const { return capacity_; }
    size_t size() const { return entries_.size(); }
    bool empty() const { return entries_.empty(); }
    const std::vector<Entry>& entries() const { return entries_; }
    void clear() { entries_.clear(); }

    // A smaller capacity evicts at once (around `cursor`).
    void setCapacity(size_t capacity, int64_t cursor) {
        capacity_ = capacity < 1 ? 1 : capacity;
        while (entries_.size() > capacity_) entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(farthest(cursor)));
    }

    const Entry* find(int64_t pts) const {
        const size_t i = lowerBound(pts);
        return i < entries_.size() && entries_[i].pts == pts ? &entries_[i] : nullptr;
    }
    // The largest timestamp below `s` / the smallest above it (whether it is the neighbour or not).
    const Entry* before(int64_t s) const {
        const size_t i = lowerBound(s);
        return i > 0 ? &entries_[i - 1] : nullptr;
    }
    const Entry* after(int64_t s) const {
        size_t i = lowerBound(s);
        if (i < entries_.size() && entries_[i].pts == s) ++i;
        return i < entries_.size() ? &entries_[i] : nullptr;
    }
    // The picture right after `s`: the next entry, decoded right after s (so nothing lies between).
    const Entry* neighbourAfter(int64_t s) const {
        const Entry* e = after(s);
        return e != nullptr && e->prev == s ? e : nullptr;
    }
    // The picture right before `s`: s is here and was decoded right after the entry before it.
    const Entry* neighbourBefore(int64_t s) const {
        const Entry* self = find(s);
        const Entry* e = before(s);
        return self != nullptr && e != nullptr && self->prev == e->pts ? e : nullptr;
    }

    // Would insert(pts, ..., cursor) keep it (not a duplicate, not the one evicted at once)?
    bool wouldKeep(int64_t pts, int64_t cursor) const {
        if (find(pts) != nullptr) return false;
        if (entries_.size() < capacity_) return true;
        const Entry& far = entries_[farthest(cursor)];
        const uint64_t mine = distance(pts, cursor), theirs = distance(far.pts, cursor);
        return mine < theirs || (mine == theirs && pts < far.pts);
    }

    // Adds a picture. False when the window keeps nothing of it: a picture with that timestamp is there
    // already (it keeps the first; a link it lacked is taken over) or it is the one evicted at once.
    bool insert(int64_t pts, int64_t prev, T value, int64_t cursor) {
        const size_t i = lowerBound(pts);
        if (i < entries_.size() && entries_[i].pts == pts) {
            if (entries_[i].prev == kNone && prev != kNone && prev < pts) entries_[i].prev = prev;
            return false;
        }
        if (!wouldKeep(pts, cursor)) return false;
        entries_.insert(entries_.begin() + static_cast<std::ptrdiff_t>(i), Entry{pts, prev, std::move(value)});
        while (entries_.size() > capacity_) entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(farthest(cursor)));
        return true;
    }

private:
    static uint64_t distance(int64_t a, int64_t b) {
        return a >= b ? static_cast<uint64_t>(a) - static_cast<uint64_t>(b) : static_cast<uint64_t>(b) - static_cast<uint64_t>(a);
    }
    size_t lowerBound(int64_t pts) const {
        size_t lo = 0, hi = entries_.size();
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            if (entries_[mid].pts < pts) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }
    // The entry to evict: farthest from the cursor; of two as far, the later one.
    size_t farthest(int64_t cursor) const {
        size_t best = 0;
        for (size_t i = 1; i < entries_.size(); ++i) {
            const uint64_t d = distance(entries_[i].pts, cursor), b = distance(entries_[best].pts, cursor);
            if (d > b || (d == b && entries_[i].pts > entries_[best].pts)) best = i;
        }
        return best;
    }

    size_t capacity_;
    std::vector<Entry> entries_;
};

}  // namespace pixelvr
