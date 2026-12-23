#pragma once

// The dock's frame step while a video is paused (docs/FRAME_STEP.md): the press / hold controller of the
// two frame buttons and the timecode readout's text. Pure (no engine, XR or renderer), so
// tools/frame_step_repeat_test.cpp checks it with a fake clock.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

namespace pixelvr {

// One tap is one step: taps made while a step runs wait their turn (at most kMaxTaps), a tap on the other
// button drops them and takes over from the running step at once. Holding repeats after kFirstRepeat, no
// faster than one step per kInterval (or the engine's own holdIntervalMs, when that is longer), and only once
// the engine has shown the previous one, so nothing of a hold is left queued when the trigger is let go.
class FrameStepRepeat {
public:
    using Clock = std::chrono::steady_clock;
    using TP = Clock::time_point;
    static constexpr auto kFirstRepeat = std::chrono::milliseconds(400);
    static constexpr auto kInterval = std::chrono::milliseconds(100);  // 10 steps/s at most
    static constexpr int kMaxTaps = 6;  // waiting ones; more are not counted

    // The engine as the controller sees it: Ready (idle, stepped or failed, no seek pending),
    // Busy (a step is running), Seeking (a paused seek is still running: taps wait for it), Failed (the last
    // step could not be made).
    enum class Engine { Ready, Busy, Failed, Seeking };

    // A rising edge on a frame button.
    void press(int dir, int slot, TP now) {
        const int to = dir < 0 ? -1 : 1;
        if (to != dir_ || slot != slot_) {
            turned_ = waiting_ && slot == slot_;
            waiting_ = waiting_ && slot == slot_;
            taps_ = 0;
        }
        dir_ = to;
        slot_ = slot;
        if (taps_ < kMaxTaps) ++taps_;
        holding_ = true;
        holdStart_ = now;
        failed_ = false;
    }
    // Play, a screen change, the dock hidden, the mode off: nothing more is asked for.
    void cancel() {
        dir_ = 0;
        taps_ = 0;
        holding_ = waiting_ = turned_ = false;
        failed_ = false;
    }
    // Once per frame. `held`: the trigger is still held with the laser on the same button.
    // Returns -1 / +1 when a step should be requested now, else 0. `slowest`: a hold's interval as the engine
    // wants it.
    int update(TP now, bool held, Engine engine, std::chrono::milliseconds slowest = kInterval) {
        if (dir_ == 0) return 0;
        if (!held) holding_ = false;
        if (waiting_) {
            if (engine == Engine::Busy) return turned_ ? issue(now, false) : 0;
            waiting_ = false;
            if (engine == Engine::Failed && !turned_) {  // (e.g. back at the first frame: no retry every 100 ms)
                cancel();
                failed_ = true;
                return 0;
            }
        }
        if (engine == Engine::Busy || engine == Engine::Seeking) return idleCheck();
        if (taps_ > 0) return issue(now, false);
        if (holding_ && now - holdStart_ >= kFirstRepeat && now - lastIssue_ >= std::max(kInterval, slowest)) return issue(now, true);
        return idleCheck();
    }
    // The engine refused the request update() asked for: stop (and report it like a failed step).
    void refused() {
        cancel();
        failed_ = true;
    }
    int dir() const { return dir_; }
    int slot() const { return slot_; }
    bool holding() const { return holding_; }
    // The step update() asked for last came from holding the button (a repeat), not from a tap (even a
    // tap's step that went out frames later, after a running step): only a repeat gets the light tick.
    bool lastWasRepeat() const { return lastRepeat_; }
    // The step asked for last ended in Failed or was refused; true once, then cleared.
    bool takeFailed() {
        const bool f = failed_;
        failed_ = false;
        return f;
    }

private:
    int issue(TP now, bool repeat) {
        lastRepeat_ = repeat;
        turned_ = false;
        if (taps_ > 0) --taps_;
        waiting_ = true;
        lastIssue_ = now;
        return dir_;
    }
    int idleCheck() {
        if (!holding_ && taps_ == 0 && !waiting_) dir_ = 0;
        return 0;
    }

    int dir_ = 0;
    int slot_ = -1;
    int taps_ = 0;         // not asked for yet
    bool turned_ = false;  // the running step goes the other way: the next one takes over from it
    bool holding_ = false;
    bool waiting_ = false;
    bool failed_ = false;
    bool lastRepeat_ = false;
    TP holdStart_{};
    TP lastIssue_{};
};

// Live scrub (docs/FRAME_STEP.md "Live scrub"): while the timeline is dragged or the stick scrubs, the
// screen shows the keyframe at or before the scrub position. A new preview is asked for only when the
// position has moved at least `minStep` of media time from the last one asked for, no sooner than
// `minInterval` after it, and only once the engine is no longer busy with the previous one (shown or
// failed): a heavy clip just updates less often and nothing queues up. The parameters depend on where
// the engine decodes the previews (MediaEngine::scrubUsesHardware()):
//  - hardware (the screen's own Iris session, one keyframe per preview): small steps, 40 ms apart;
//  - software (the step decoder on the CPU): 1 s steps, and after a preview that took T the next one
//    waits another idleRatio x T, so the CPU is busy at most about half the time (8K HEVC: about one
//    preview per 1.6 s instead of every core busy all the time). Once the position has rested for
//    `restAfter`, one more preview there may decode on from the keyframe to the position (restDue()).
class LiveScrubThrottle {
public:
    using Clock = std::chrono::steady_clock;
    using TP = Clock::time_point;
    struct Params {
        double minStep;                         // seconds of media time
        std::chrono::milliseconds minInterval;  // between two requests
        double idleRatio;                       // idle after a preview, as a share of what it took
        std::chrono::milliseconds restAfter;    // a resting position gets one more (0: never)
    };
    static constexpr Params kHardware{0.25, std::chrono::milliseconds(40), 0.0, std::chrono::milliseconds(0)};
    static constexpr Params kSoftware{1.0, std::chrono::milliseconds(90), 1.0, std::chrono::milliseconds(200)};
    static constexpr double kMinStep = kSoftware.minStep;
    static constexpr auto kMinInterval = kSoftware.minInterval;
    // No preview in a gesture's first kMinHold: a tap on the timeline (released a few frames later)
    // stays one plain seek instead of starting a preview decode that the release throws away.
    static constexpr auto kMinHold = std::chrono::milliseconds(130);

    // A gesture starts at `position` (what the screen shows) at `now`: the first preview needs minStep of
    // movement and the gesture to have lasted kMinHold.
    void begin(double position, TP now) {
        active_ = true;
        last_ = position;
        asked_ = false;
        startedAt_ = now;
        moveTarget_ = position;
        movedAt_ = now;
        restDone_ = true;  // (nothing to refine before the first preview)
        costKnown_ = true;
        lastCost_ = Clock::duration::zero();
    }
    void end() { active_ = false; }
    bool active() const { return active_; }
    // Where the engine decodes this gesture's previews; may change in a gesture (hardware trouble).
    void setParams(const Params& p) { params_ = p; }
    const Params& params() const { return params_; }
    // Once per frame: true when a preview at `target` should be requested now. `busy`: the previous
    // preview is still running (neither shown nor failed).
    bool due(double target, TP now, bool busy) {
        track(target, now, busy);
        if (!ready(now, busy) || !std::isfinite(target)) return false;
        return std::fabs(target - last_) >= params_.minStep;
    }
    // When due() said no: true when the position has rested for restAfter since it last moved and one
    // more preview there may decode on to it (MediaEngine::scrubPreview(target, true)). Once per rest.
    bool restDue(double target, TP now, bool busy) {
        track(target, now, busy);
        if (params_.restAfter.count() <= 0 || restDone_ || !asked_ || !ready(now, busy) || !std::isfinite(target)) {
            return false;
        }
        return now - movedAt_ >= params_.restAfter;
    }
    // The engine took the request (a refused one is not noted: it is asked for again next frame).
    void requested(double target, TP now, bool rest = false) {
        last_ = target;
        lastAt_ = now;
        asked_ = true;
        costKnown_ = false;
        sawBusy_ = false;
        restDone_ = rest;  // (a moving preview showed a keyframe: a rest may still refine it)
    }
    double lastRequested() const { return last_; }
    // What the last preview took (request to shown); zero until one finished.
    Clock::duration lastCost() const { return lastCost_; }

private:
    void track(double target, TP now, bool busy) {
        if (std::isfinite(target) && std::fabs(target - moveTarget_) > 1e-6) {
            moveTarget_ = target;
            movedAt_ = now;
            if (asked_) restDone_ = false;
        }
        if (asked_ && !costKnown_) {
            if (busy) {
                sawBusy_ = true;
            } else {
                lastCost_ = sawBusy_ ? now - lastAt_ : Clock::duration::zero();
                doneAt_ = now;
                costKnown_ = true;
            }
        }
    }
    bool ready(TP now, bool busy) const {
        if (!active_ || busy) return false;
        if (now - startedAt_ < kMinHold) return false;
        if (!asked_) return true;
        if (now - lastAt_ < params_.minInterval) return false;
        if (!costKnown_) return true;  // (finished within the frame it was asked in)
        return now - doneAt_ >= std::chrono::duration_cast<Clock::duration>(lastCost_ * params_.idleRatio);
    }

    Params params_ = kSoftware;
    bool active_ = false;
    bool asked_ = false;  // a preview was asked for in this gesture (lastAt_ is set)
    double last_ = 0.0;
    TP lastAt_{};
    TP startedAt_{};
    double moveTarget_ = 0.0;  // the position as last seen, and when it last changed
    TP movedAt_{};
    bool restDone_ = true;
    bool costKnown_ = true;    // the last request finished and lastCost_ / doneAt_ say so
    bool sawBusy_ = false;
    Clock::duration lastCost_{};
    TP doneAt_{};
};

// "M:SS.mmm" under an hour, else "H:MM:SS.mmm"; rounded once to the millisecond, so 59.9996 s is
// "1:00.000" and never "0:60.000". Negative and non-finite times show 0.
inline std::string formatTimecode(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    const long long ms = std::llround(seconds * 1000.0);
    const long long s = ms / 1000;
    char buf[40];
    if (s >= 3600) {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld.%03lld", s / 3600, (s / 60) % 60, s % 60, ms % 1000);
    } else {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld.%03lld", s / 60, s % 60, ms % 1000);
    }
    return buf;
}

// The estimated frame number (0-based) at `seconds` after the video's first frame (the caller subtracts
// the stream's start time): "F 1234". An estimate on a variable frame rate
// clip; empty when the rate is unknown. FS3D: the rate is per eye, so a pair counts as one frame.
inline std::string frameLabel(double seconds, double fps) {
    if (!(fps > 0.0) || !std::isfinite(fps) || !std::isfinite(seconds)) return std::string();
    if (seconds < 0.0) seconds = 0.0;
    return "F " + std::to_string(std::llround(seconds * fps));
}

}  // namespace pixelvr
