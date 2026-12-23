// Frame steps (docs/FRAME_STEP.md "The stock"): how many decoded pictures are kept around the shown one, when
// the next stretch is decoded ahead of the steps ("refill"), and how fast a held button may go meanwhile.
// The numbers and the shared memory budget only: the hardware session (media_engine.cpp serveHwStep) and the
// software step decoder (frame_step.cpp) both follow them. tools/decoder_policy_test checks them.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>

namespace pixelvr::step_stock {

inline constexpr int64_t kMiB = 1ll << 20;
inline constexpr int64_t kMaxBytes = 1200 * kMiB;      // all screens together (8192x4096 8-bit: 25 pictures)
inline constexpr int64_t kReserveBytes = 2048 * kMiB;  // left to the rest of the system
inline constexpr size_t kMaxPictures = 150;            // (each copy holds a file handle too)
inline constexpr size_t kMinRefillCapacity = 8;        // a smaller window is not refilled ahead: it gains too little
inline constexpr int64_t kPicturesInHand = 2;          // of the memory: the one being made, the one on the screen
inline constexpr int64_t kParkAfterMs = 700;           // no step for this long: the session goes back to where Play goes on
inline constexpr double kFastestStepMs = 100.0;        // FrameStepRepeat::kInterval

// The budget for all stocks: PIXELVR_STEP_STOCK_MB=n sets another one (tests; 0: no stock, no refills).
inline int64_t budgetBytes() {
    const char* v = std::getenv("PIXELVR_STEP_STOCK_MB");
    if (v == nullptr || v[0] == '\0') return kMaxBytes;
    return std::clamp<int64_t>(std::atoll(v), 0, 65536) * kMiB;
}

// MemAvailable in bytes, -1 when it cannot be read.
inline int64_t memAvailable() {
    std::FILE* f = std::fopen("/proc/meminfo", "re");
    if (f == nullptr) return -1;
    char line[128];
    long long kb = -1;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::sscanf(line, "MemAvailable: %lld kB", &kb) == 1) break;
    }
    std::fclose(f);
    return kb < 0 ? -1 : static_cast<int64_t>(kb) * 1024;
}

// What one stock may use: at most half of what is free beyond the reserve (`held`, its own memory now, is not
// free any more but counts as such). Unknown free memory: a quarter of the budget.
inline int64_t allowedBytes(int64_t available, int64_t held, int64_t budget) {
    if (available < 0) return budget / 4;
    return std::clamp<int64_t>((available + held - kReserveBytes) / 2, 0, budget);
}

// A stock's share of the budget. The shares of all screens never add up to more than it. The screen that is
// stepped has first claim: what it lacks, the paused screens stepped before it owe and give back when they see it.
class Lease {
public:
    Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease() { release(); }
    // Asks for `want` bytes instead of what it has; returns what it got.
    int64_t resize(int64_t want, int64_t budget) {
        std::lock_guard<std::mutex> lock(mutex());
        if (claim().by == this) claim().want = std::min(want, budget);
        if (budget > 0) lastBudget() = budget;
        set(budget > 0 ? std::clamp<int64_t>(want, 0, roomLocked()) : 0);
        return bytes_;
    }
    // Its screen is stepped: the next resize() may ask the others for theirs.
    void takeClaim() {
        std::lock_guard<std::mutex> lock(mutex());
        if (claim().by != this) claim() = {this, 0};
    }
    bool claims() const {
        std::lock_guard<std::mutex> lock(mutex());
        return claim().by == this;
    }
    // Too little to be of use: nothing for now. (A claim stays while others still hold some of what it asked for.)
    void drop() {
        std::lock_guard<std::mutex> lock(mutex());
        set(0);
        if (claim().by == this && total() == 0) claim().want = 0;
    }
    // The stock is gone, and so is its claim.
    void release() {
        std::lock_guard<std::mutex> lock(mutex());
        set(0);
        if (claim().by == this) claim() = {};
    }
    // What it holds of the claiming screen's share: resize() gives it back.
    int64_t owed() const {
        std::lock_guard<std::mutex> lock(mutex());
        return claim().by == nullptr ? 0 : std::clamp<int64_t>(bytes_ - roomLocked(), 0, bytes_);
    }
    // It claimed more than there was, and now there is some: resize() again.
    bool mayGrow() const {
        std::lock_guard<std::mutex> lock(mutex());
        return claim().by == this && bytes_ < std::min(claim().want, roomLocked());
    }
    int64_t bytes() const { return bytes_; }
    static int64_t leased() {
        std::lock_guard<std::mutex> lock(mutex());
        return total();
    }

private:
    struct Claim {
        const Lease* by = nullptr;
        int64_t want = 0;
    };
    static Claim& claim() {
        static Claim c;
        return c;
    }
    void set(int64_t bytes) {
        total() += bytes - bytes_;
        bytes_ = bytes;
    }
    // What it may have at most: the budget without the others' shares and without what the claim still lacks.
    int64_t roomLocked() const {
        const Claim& c = claim();
        const int64_t kept = c.by != nullptr && c.by != this ? std::max<int64_t>(0, c.want - c.by->bytes_) : 0;
        return std::max<int64_t>(0, lastBudget() - (total() - bytes_) - kept);
    }
    static int64_t& lastBudget() {
        static int64_t b = 0;
        return b;
    }
    static std::mutex& mutex() {
        static std::mutex m;
        return m;
    }
    static int64_t& total() {
        static int64_t t = 0;
        return t;
    }
    int64_t bytes_ = 0;
};

// Pictures for `bytes` of memory, less those in hand.
inline size_t capacityFor(int64_t bytes, int64_t pictureBytes) {
    if (bytes <= 0 || pictureBytes <= 0) return 0;
    return static_cast<size_t>(std::clamp<int64_t>(bytes / pictureBytes - kPicturesInHand, 0, static_cast<int64_t>(kMaxPictures)));
}

// How many pictures after the shown one stay when the stock is full: a few while stepping back (turning round is
// then instant too; an eighth of a big stock), half of it while stepping forward.
inline size_t keepAhead(size_t capacity, int direction) {
    if (capacity <= 1) return 0;
    return direction > 0 ? capacity / 2 : std::max(capacity / 8, std::min<size_t>(3, (capacity - 1) / 4));
}

inline constexpr int64_t kNoKey = std::numeric_limits<int64_t>::max();

// What the next scan, to `at`, will take: it decodes from the keyframe (`key`) on, `pictureMs` each. Close to
// that keyframe it brings little and the one after it, over the whole GOP before (from `keyBefore`), follows at
// once: both then. The last scan's time (`lastMs`) when the keyframe is unknown (kNoKey).
inline double expectedScanMs(int64_t at, int64_t key, int64_t keyBefore, int64_t frameTicks, size_t capacity, double pictureMs,
                             double lastMs) {
    if (key > at || frameTicks <= 0 || pictureMs <= 0.0) return lastMs;
    int64_t pictures = (at - key) / frameTicks + 1;
    if (pictures <= static_cast<int64_t>(capacity) && keyBefore < key) pictures += (key - keyBefore) / frameTicks;
    return static_cast<double>(pictures) * pictureMs;
}

// The next stretch is decoded once this many steps or fewer are left: so many that a held button (10 a second)
// takes 1.5 times that scan (`scanMs`) to use them up, but at most two thirds of the stock (a refill costs a whole scan,
// so it should bring in at least a third). 0: never.
inline size_t refillBelow(size_t capacity, double scanMs) {
    if (capacity < kMinRefillCapacity) return 0;
    const double need = 4.0 + 1.5 * std::max(0.0, scanMs) / kFastestStepMs;
    return static_cast<size_t>(std::min(need, static_cast<double>(capacity * 2 / 3)));
}

// Few steps are left in the direction of the last one (`left`, towards its end).
inline bool runsLow(size_t capacity, int direction, size_t left, double scanMs) {
    if (left > refillBelow(capacity, scanMs)) return false;
    return capacity >= kMinRefillCapacity && (direction < 0 || left < keepAhead(capacity, direction));
}

// Room for pictures before the run that is held: `behind` + the shown one + what is kept after it are there.
inline size_t roomBehind(size_t capacity, size_t behind, size_t ahead, size_t keptAhead) {
    const size_t used = behind + 1 + std::min(ahead, keptAhead);
    return capacity > used ? capacity - used : 0;
}

// A scan passes hundreds of pictures on its way to `end`; only the last `room` before it are worth a copy (an
// estimate from the frame rate; the window itself decides).
inline bool nearEnough(int64_t pts, int64_t end, size_t room, int64_t frameTicks) {
    if (frameTicks <= 0) return true;
    return pts >= end - static_cast<int64_t>(room) * frameTicks - frameTicks / 2;
}

// A held button while a refill runs: spread the steps that are left over the time it still needs, so the picture
// keeps moving evenly instead of running and then standing still.
inline double holdIntervalMs(double refillLeftMs, size_t stepsLeft) {
    if (refillLeftMs <= 0.0) return kFastestStepMs;
    return std::clamp(refillLeftMs / static_cast<double>(stepsLeft + 1), kFastestStepMs, 1000.0);
}

}  // namespace pixelvr::step_stock
