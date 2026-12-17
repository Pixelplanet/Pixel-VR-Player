// Which decoder a video gets, and when a hardware session is given up: the decisions of
// MediaEngine::open() / the decode thread, kept free of FFmpeg and of the clock so a headless test
// (tools/decoder_policy_test) can drive them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_set>

namespace pixelvr::decoder_policy {

// ---- 1. VP9: software up to 1080p ------------------------------------------------------------------
//
// Owner log 2026-12-15, VP9 1280x720 / 782x720 on vp9_v4l2m2m (Steam Frame, qcom_iris): right after
// the open `capture: driver decode error`, repeated every ~1.5 s for the whole clip, late and dropped
// frames, shown as jumps back on the timeline; H.264 in the same session was fine and VP8 in
// software too. So VP9 goes to FFmpeg's native vp9 decoder by default, up to the size
// below, and only bigger VP9 (where software could not keep up) stays on the hardware.
//
// The cut-off: softwareKeepsUp() (media_engine.cpp) already counts FFmpeg's H.264 / HEVC / VP9 as
// keeping up to 4K at 60 fps on the Frame's CPU (cores - 2 threads), a rate of 498 Mpx/s. 1920x1088
// at 60 fps is 125 Mpx/s: a quarter of that, and the slideshow clips (docs/PICTURE_VIEWER.md 6.4)
// already decode VP8 / VP9 / AV1 web clips in software at any size. 1080p is also what the owner
// asked for as the first step; a clip above it (1440p, 4K, VR video at 5K+) keeps the hardware
// decoder, where the CPU would be the bottleneck. The size is the coded size, in pixels, so a
// portrait 1080x1920 clip counts the same as 1920x1080 (1088 = the 16-aligned height of 1080p).
inline constexpr long long kVp9SoftwareUpToPixels = 1920ll * 1088ll;

enum class Vp9Switch { Auto, ForceHardware, ForceSoftware };

// PIXELVR_VP9_SW=1 / PIXELVR_VP9_HW=1 (testing): VP9 in software / hardware whatever its size. Both
// set: software wins (the safe one). A value of "" or "0" counts as not set.
inline Vp9Switch vp9SwitchFromEnv(const char* sw, const char* hw) {
    const auto on = [](const char* v) { return v != nullptr && v[0] != '\0' && !(v[0] == '0' && v[1] == '\0'); };
    if (on(sw)) return Vp9Switch::ForceSoftware;
    if (on(hw)) return Vp9Switch::ForceHardware;
    return Vp9Switch::Auto;
}

inline Vp9Switch vp9SwitchFromEnv() {
    return vp9SwitchFromEnv(std::getenv("PIXELVR_VP9_SW"), std::getenv("PIXELVR_VP9_HW"));
}

// True when a VP9 video of this size is decoded in software (by default, or because it is forced).
inline bool vp9InSoftware(int width, int height, Vp9Switch sw = Vp9Switch::Auto) {
    if (sw == Vp9Switch::ForceSoftware) return true;
    if (sw == Vp9Switch::ForceHardware) return false;
    return static_cast<long long>(width) * height <= kVp9SoftwareUpToPixels;
}

// ---- 2. Hardware decode errors -> software ----------------------------------------------------------
//
// libavcodec's v4l2m2m flags every picture the driver marked V4L2_BUF_FLAG_ERROR (the log line
// "capture: driver decode error") with FF_DECODE_ERROR_INVALID_BITSTREAM in AVFrame::decode_error_flags
// (and the call can also return AVERROR_INVALIDDATA): the decode thread counts those, no log text is
// read. This is the counter: kErrorsToTrip errors within kErrorWindowMs.
inline constexpr int kErrorsToTrip = 3;
inline constexpr int64_t kErrorWindowMs = 2000;

class DecodeErrorWindow {
public:
    // One decode error at `nowMs` (any steady clock, milliseconds). True when this one makes
    // kErrorsToTrip within the last kErrorWindowMs.
    bool record(int64_t nowMs) {
        times_[next_] = nowMs;
        next_ = (next_ + 1) % kErrorsToTrip;
        if (count_ < kErrorsToTrip) ++count_;
        if (count_ < kErrorsToTrip) return false;
        // times_[next_] is now the oldest of the last kErrorsToTrip.
        return nowMs - times_[next_] <= kErrorWindowMs;
    }
    void reset() {
        count_ = 0;
        next_ = 0;
    }

private:
    int64_t times_[kErrorsToTrip] = {};
    int next_ = 0;
    int count_ = 0;
};

// ---- 3. One fallback per open, never hardware again for that file ----------------------------------

// The state of one open() (the decode thread's). The engine asks it for every error; it answers true
// exactly once per open, and only while the decoder is a hardware one.
class HwErrorFallback {
public:
    void startOpen() {
        window_.reset();
        done_ = false;
    }
    // A hardware decode error at `nowMs`: true = reopen in software now (once).
    bool onDecodeError(bool hardwareDecoder, int64_t nowMs) {
        if (!hardwareDecoder || done_) return false;
        if (!window_.record(nowMs)) return false;
        done_ = true;
        return true;
    }
    // A seek or restart: errors counted before it belong to another stretch of the stream.
    void resetWindow() { window_.reset(); }
    bool done() const { return done_; }

private:
    DecodeErrorWindow window_;
    bool done_ = false;
};

// Files whose hardware session failed in this run of the player: they open in software from then on
// (the next open of the same file, a playlist coming back to it). Memory only, by a hash of the path,
// so nothing about the file is kept or logged. Thread-safe.
class HwBanList {
public:
    void ban(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        set_.insert(key(path));
    }
    bool banned(const std::string& path) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return set_.count(key(path)) != 0;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        set_.clear();
    }

private:
    static uint64_t key(const std::string& path) {  // FNV-1a
        uint64_t h = 1469598103934665603ull;
        for (const unsigned char c : path) {
            h ^= c;
            h *= 1099511628211ull;
        }
        return h;
    }
    mutable std::mutex mutex_;
    std::unordered_set<uint64_t> set_;
};

// ---- 4. Minimum time between hardware opens ---------------------------------------------------------
//
// The Iris driver has crashed the kernel when hardware sessions were opened and closed in quick
// succession (why slideshow clips are software-only and playlist steps wait kPlaylistStepGap = 1.5 s).
// The gate remembers when the last hardware session was opened; the next open waits for the rest of
// the gap. A fallback to software opens no hardware session, so it never waits and never counts.
inline constexpr int64_t kMinHardwareOpenGapMs = 1500;

class HwOpenGate {
public:
    // Milliseconds still to wait before a hardware session may be opened at `nowMs` (0 = go ahead).
    int64_t waitMs(int64_t nowMs, int64_t gapMs = kMinHardwareOpenGapMs) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!any_) return 0;
        const int64_t left = last_ + gapMs - nowMs;
        return left > 0 ? left : 0;
    }
    // Check and note in one step (two openers cannot both see 0): returns the wait, and records the
    // open as happening after it, so the next opener's gap starts from there.
    int64_t reserve(int64_t nowMs, int64_t gapMs = kMinHardwareOpenGapMs) {
        std::lock_guard<std::mutex> lock(mutex_);
        int64_t wait = 0;
        if (any_ && last_ + gapMs > nowMs) wait = last_ + gapMs - nowMs;
        any_ = true;
        last_ = nowMs + wait;
        return wait;
    }
    // Reserve only when the gap has elapsed. A cancelled request never books a future open.
    bool tryReserve(int64_t nowMs) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (any_ && last_ + kMinHardwareOpenGapMs > nowMs) return false;
        any_ = true;
        last_ = nowMs;
        return true;
    }
    void noteOpen(int64_t nowMs) {
        std::lock_guard<std::mutex> lock(mutex_);
        any_ = true;
        last_ = nowMs;
    }

private:
    mutable std::mutex mutex_;
    bool any_ = false;
    int64_t last_ = 0;
};

}  // namespace pixelvr::decoder_policy
