// Which decoder a video gets, and when a hardware session is given up: the decisions of
// MediaEngine::open() / the decode thread, kept free of FFmpeg and of the clock so a headless test
// (tools/decoder_policy_test) can drive them.
#pragma once

#include <atomic>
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
    // Check and note in one step (two openers cannot both go ahead), once the gap has elapsed: a cancelled
    // request never books a future open. overdue: it has waited long enough for another screen's reopens at its
    // seeks (which do not wait here: a short looping clip notes one every second); only reserved opens still count.
    bool tryReserve(int64_t nowMs, bool overdue = false) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool any = overdue ? anyReserved_ : any_;
        if (any && (overdue ? reserved_ : last_) + kMinHardwareOpenGapMs > nowMs) return false;
        any_ = anyReserved_ = true;
        last_ = reserved_ = nowMs;
        return true;
    }
    void noteOpen(int64_t nowMs) {
        std::lock_guard<std::mutex> lock(mutex_);
        any_ = true;
        last_ = nowMs;
    }

private:
    mutable std::mutex mutex_;
    bool any_ = false, anyReserved_ = false;
    int64_t last_ = 0, reserved_ = 0;
};

// Whether an open that is still running may be dropped for another file. Up to the moment it is about to open a
// hardware session it only reads the file: dropped then, no session was opened, so the next file's is no quick
// reopen. From claimDecoder() on it has to finish. Exactly one of claimDecoder() and withdraw() wins.
class OpenClaim {
public:
    void begin() { state_.store(kReading); }  // (before the open starts)
    bool claimDecoder() {
        int s = kReading;
        return state_.compare_exchange_strong(s, kDecoder) || s == kDecoder;
    }
    bool withdraw() {
        int s = kReading;
        return state_.compare_exchange_strong(s, kWithdrawn) || s == kWithdrawn;
    }

private:
    static constexpr int kReading = 0, kDecoder = 1, kWithdrawn = 2;
    std::atomic<int> state_{kDecoder};  // (an open nobody announced with begin() is never dropped)
};

// ---- 5. Live scrub previews on the screen's own hardware session ------------------------------------
//
// docs/FRAME_STEP.md "Live scrub", docs/concepts/SCRUB_HW_PLAN.md (b4). While a scrub is held, playback
// is paused and the screen's Iris session sits idle, so the previews are decoded on it: one keyframe
// packet per preview, no flush, no reopen. No hardware session is opened for the previews at all, so
// no capacity a visible screen needs is taken (three screens on hardware each keep theirs) and the
// open/close rate stays one reopen per gesture, at the release seek. The software step decoder serves
// what the session cannot: a software-decoded file, FS3D pairs, a session drained at the end, one that
// is failing, a network stream, and every file whose hardware previews went wrong once in this run.

enum class ScrubPath { Undecided = 0, Hardware = 1, Software = 2 };

struct ScrubHwConditions {
    bool forcedSoftware = false;   // setScrubPathMode (tests)
    bool hardwareSession = false;  // the screen decodes on a V4L2 session that is open
    bool frameSequential = false;  // FS3D: pairs are joined on the CPU
    bool drainedAtEnd = false;     // the session was drained at the end of the file (takes nothing more)
    bool failing = false;          // a software fallback or a decoder trip is pending, or it was given up
    bool resumePending = false;    // a frame-step resume is still running on the session
    bool bannedForFile = false;    // hardware previews failed for this file earlier in this run
    bool httpStream = false;       // http(s): every preview would be a new request
    bool indexed = true;           // the demuxer has a keyframe index (else every preview reads a GOP)
    bool primed = true;            // a picture is on the screen
    bool seekPending = false;      // a seek is queued or its first picture is not up yet (the session is
                                   // reopened by it, and its picture would never be decoded on this path)
};

// Why the previews of this gesture go to the software decoder, or nullptr: on the hardware session.
inline const char* scrubHwRefusal(const ScrubHwConditions& c) {
    if (c.forcedSoftware) return "software forced";
    if (!c.hardwareSession) return "the screen decodes in software";
    if (c.frameSequential) return "frame-sequential 3D";
    if (c.bannedForFile) return "hardware previews failed for this file";
    if (c.drainedAtEnd) return "the hardware session is at the end";
    if (c.failing) return "the hardware session is failing";
    if (c.resumePending) return "a resume is still running";
    if (c.httpStream) return "a network stream";
    if (!c.indexed) return "no keyframe index";
    if (!c.primed) return "no picture yet";
    if (c.seekPending) return "a seek is pending";
    return nullptr;
}

// One gesture's hardware previews: any sign of trouble ends them (the rest of the gesture, and every
// later gesture on this file, go to the software decoder; HwBanList keyed like the playback ban, but its
// own list: a preview failure never takes the hardware away from playback). Never a reopen: the release
// seek's reopen is the recovery.
inline constexpr int64_t kScrubHwNoFrameMs = 600;   // a keyframe not out by then: the session holds it
inline constexpr int64_t kScrubHwReadMs = 2000;     // reading the keyframe packet (a slow share)
inline constexpr int kScrubHwMaxPushes = 3;         // re-sends of the keyframe that push it out

struct ScrubHwOutcome {
    bool frame = false;        // the keyframe's picture came out
    int errors = 0;            // flagged pictures, refused packets, decode errors
    uint32_t pollErrs = 0;     // POLLERR lines logged during the preview
    int64_t waitMs = 0;        // from the send to the picture (or to giving up)
};

// True when this preview ends hardware previews for the file.
inline bool scrubHwTrips(const ScrubHwOutcome& o) {
    return !o.frame || o.errors > 0 || o.pollErrs > 0 || o.waitMs > kScrubHwNoFrameMs;
}

// How long to wait for the keyframe's picture before the keyframe is sent again to push it out of a
// decoder that holds pictures for reordering: about twice an Iris I-frame decode at that size.
inline int64_t scrubHwPushWaitMs(long long pixels) {
    return pixels > 3840ll * 2160ll ? 90 : pixels > 1920ll * 1088ll ? 50 : 30;
}

// ---- 6. Frame steps on the screen's own hardware session --------------------------------------------
//
// docs/FRAME_STEP.md "Engine behavior", docs/concepts/FRAME_STEP_HW_PLAN.md. From a pause's first step on,
// the decode thread serves every step of that pause on the screen's Iris session ("step mode"): forward
// by feeding on, backward by jumping the demuxer back to the keyframe and feeding that GOP up to the
// wanted picture. Nothing is opened, closed, flushed or drained while stepping; old pictures still inside
// the session are told apart by timestamp. A window of decoded pictures (StepWindow, at most playback's
// own queue length) answers most steps of a hold without decoding. The software step decoder serves what
// the session cannot, and every step after any trouble (for that file, for the rest of the run).

struct StepHwConditions {
    bool forcedSoftware = false;   // setStepPathMode (tests)
    bool hardwareSession = false;  // the screen decodes on a V4L2 session that is open
    bool frameSequential = false;  // FS3D: pairs are joined on the CPU
    bool codecSupported = true;    // H.264, HEVC, AV1 (VP9 stays in software: Iris VP9 flags errors)
    bool needsSoftware = false;    // this pause's steps already went to the software decoder
    bool bannedForFile = false;    // hardware steps failed for this file earlier in this run
    bool drainedAtEnd = false;     // the session was drained at the end of the file (takes nothing more)
    bool failing = false;          // a software fallback or a decoder trip is pending, or it was given up
    bool resumePending = false;    // a frame-step resume is still running on the session
    bool httpStream = false;       // http(s): every jump would be a new request
    bool indexed = true;           // the demuxer has a full keyframe index (MP4 / MKV; MPEG-TS has not)
    bool primed = true;            // a picture is on the screen
    bool seekPending = false;      // a seek is queued or its first picture is not up yet
};

// Why this pause's steps go to the software decoder (or the playback decoder's old forward path), or
// nullptr: on the hardware session.
inline const char* stepHwRefusal(const StepHwConditions& c) {
    if (c.forcedSoftware) return "software forced";
    if (!c.hardwareSession) return "the screen decodes in software";
    if (c.frameSequential) return "frame-sequential 3D";
    if (!c.codecSupported) return "codec";
    if (c.needsSoftware) return "this pause steps in software";
    if (c.bannedForFile) return "hardware steps failed for this file";
    if (c.drainedAtEnd) return "the hardware session is at the end";
    if (c.failing) return "the hardware session is failing";
    if (c.resumePending) return "a resume is still running";
    if (c.httpStream) return "a network stream";
    if (!c.indexed) return "no keyframe index";
    if (!c.primed) return "no picture yet";
    if (c.seekPending) return "a seek is pending";
    return nullptr;
}

// Per step: any sign of trouble hands that step to the software decoder and keeps the file off hardware
// steps for the run (its own ban list: playback keeps the hardware). Never a reopen, flush or drain: the
// seek that Play makes is the recovery, as before.
inline constexpr int kStepHwMaxPushes = 2;       // keyframe copies sent at the file's end per step
inline constexpr int kStepHwMaxExtraFeed = 32;   // packets fed after the target is known, waiting for it
// Jumps to open-GOP HEVC keyframes (CRA), behind an end-of-sequence unit and without their RASL pictures.
// Off: Iris answered both tries (4K, 2026-12-22) with a decode error on the first packet; docs/FRAME_STEP.md.
inline constexpr bool kStepHwCra = false;
inline constexpr int kStepHwMaxKeyframesBack = 8;  // keyframes tried further back for one backward step

struct StepHwOutcome {
    bool answered = false;   // the wanted picture came out (or was in the window)
    bool edge = false;       // there is no such picture: the first / last one is shown ("can't step")
    int errors = 0;          // flagged pictures, refused packets, decode errors
    uint32_t pollErrs = 0;   // POLLERR lines logged during the step
    bool outOfOrder = false; // a picture came out of order (not a stale one, not a keyframe copy)
    int64_t elapsedMs = 0;
    int64_t deadlineMs = 0;  // stepHwDeadlineMs for what was fed
};

// True when this step goes to the software decoder and the file off hardware steps.
inline bool stepHwTrips(const StepHwOutcome& o) {
    return o.errors > 0 || o.pollErrs > 0 || o.outOfOrder || (!o.answered && !o.edge) || o.elapsedMs > o.deadlineMs;
}

// How long a step may take on the session: a base for the reads and the output delay, plus time per packet
// fed (an Iris decode takes about 2 ms at 1080p, 7 ms at 4K; 8K estimated 25-35 ms), plus any pacing
// (stepHwSendIntervalUs). Capped at the software step's own 20 s.
inline int64_t stepHwDeadlineMs(long long pixels, int packetsFed, int64_t pacingMs = 0) {
    const int64_t perPacket = pixels > 3840ll * 2160ll ? 50 : pixels > 1920ll * 1088ll ? 16 : 6;
    const int64_t ms = 600 + perPacket * (packetsFed > 0 ? packetsFed : 0) + (pacingMs > 0 ? pacingMs : 0);
    return ms < 20000 ? ms : 20000;
}

// Multi-screen pacing: while other screens play on the hardware, a scan spaces its packets so it takes at
// most what is left of the decode budget (the app's, about 1 Gpx/s), never less than kStepHwMinBudget.
// budgetPxPerSec <= 0: this screen is the only one decoding, no pacing.
inline constexpr double kStepHwMinBudget = 0.25e9;
inline int64_t stepHwSendIntervalUs(long long pixels, double budgetPxPerSec) {
    if (budgetPxPerSec <= 0.0 || pixels <= 0) return 0;
    const double budget = budgetPxPerSec > kStepHwMinBudget ? budgetPxPerSec : kStepHwMinBudget;
    return static_cast<int64_t>(static_cast<double>(pixels) * 1e6 / budget);
}

// ---- 6b. Play after hardware steps, on the same session ----------------------------------------------
//
// docs/FRAME_STEP.md "Play after hardware steps". The session ran on only as far as the steps fed it, so Play
// can go on from there: the window's pictures after the shown one are shown next, the session gives the
// ones after those, and nothing is opened. Only when that joins up exactly; else Play seeks to the shown
// picture (which reopens the session), as before 2026-12-22. PIXELVR_STEP_RESUME=0 turns it off.
inline constexpr bool kStepResumeInPlace = true;
// A session that stands this many pictures before the shown one is fed on to it (no jump, no reopen): cheaper
// than decoding a GOP again, and never a jump to a keyframe the session may still hold a picture of.
inline constexpr int kStepFeedOnPictures = 24;

struct StepResumeConditions {
    bool enabled = kStepResumeInPlace;
    bool sessionUsable = false;     // a session is open, not drained, nothing is failing
    bool continuous = false;        // what it gives out next follows lastOut, nothing skipped
    bool demuxAtEnd = false;        // the file's end was read (or a keyframe copy sent to push it out)
    bool soundKept = true;          // the sound read while stepping is still there
    int64_t shown = 0;              // the picture on the screen (all three in stream ticks)
    int64_t lastOut = 0;            // the newest picture the session gave out
    int64_t chainEnd = 0;           // the window's unbroken run of pictures from `shown` on ends here (or `shown`)
    int64_t maxBehind = 0;          // kStepFeedOnPictures in ticks
};

// Why Play has to seek, or nullptr: it goes on where the session stands. Pictures the session still gives
// out up to `chainEnd` are then repeats of the window's and are left out.
inline const char* stepResumeRefusal(const StepResumeConditions& c) {
    if (!c.enabled) return "switched off";
    if (!c.sessionUsable) return "the hardware session cannot go on";
    if (!c.continuous) return "the session stands elsewhere";
    if (c.demuxAtEnd) return "the file's end was reached";
    if (!c.soundKept) return "the sound was not kept";
    if (c.lastOut > c.chainEnd) return "a picture after the shown one is gone";
    if (c.lastOut < c.shown && c.shown - c.lastOut > c.maxBehind) return "the session is too far behind";
    return nullptr;
}

// Only the session's place is wrong: Play starts the shown picture's GOP again on it, as a step back would, and
// goes on from there. (The seek would open a session and decode the same pictures.)
inline bool stepResumeRestarts(StepResumeConditions c) {
    if (stepResumeRefusal(c) == nullptr) return false;
    c.continuous = c.soundKept = true;
    c.lastOut = c.chainEnd = c.shown;
    return stepResumeRefusal(c) == nullptr;
}

// ---- 7. A hardware session that starts but gives no picture -----------------------------------------
//
// docs/FRAME_STEP.md "When the decoder stops answering". Seen on Iris right after a reopen: the new session
// takes every packet and gives no picture until some later keyframe (its first picture is then past the one
// that was asked for: "skipped"), or it takes no more packets at all ("stuck"). Both are intermittent: the same
// seek on the next session is fine. The breaker (3 s without a picture) would recover, but late, and as for a
// session the firmware refuses: with fewer capture buffers from then on.
//
// StartGuard asks for one fresh session before that, at most once per seek (or Play, or open), through the
// normal seek path; the caller waits for HwOpenGate first. Then it is the breaker's. Budgeted per file, and off
// for a file where it did not help twice. (Sending the packets again to the silent session was tried: it took
// ten of them and got stuck, so there is no such step.)
// Times are the caller's milliseconds; not thread-safe (the decode thread's own).
inline constexpr int kStartSilentPackets = 32;   // taken without a picture (a working session holds up to ~20)
inline constexpr int64_t kPlayStuckMs = 4000;    // takes no packet later on
inline constexpr int kStartMaxRetries = 12;      // per file
inline constexpr int kStartMaxUseless = 2;       // per file: seeks where the fresh session changed nothing
inline constexpr int kStartRearmPictures = 300;  // pictures after a retry until the next one without a seek

// The least time from the first keyframe sent until a session that takes packets counts as silent, and until
// one that is full counts as stuck.
inline int64_t startSilentMs(long long pixels) { return pixels > 4096ll * 2304ll ? 1200 : 600; }
inline int64_t startStuckMs(long long pixels) { return pixels > 4096ll * 2304ll ? 2400 : 1500; }

// The first picture of a session is the first keyframe it was sent, or one shown before it; a later one means
// the session ignored that keyframe and what followed (all in stream ticks).
inline bool startSkippedHead(int64_t firstPicture, int64_t firstKey, int64_t halfFrame) {
    return firstPicture > firstKey + halfFrame;
}

class StartGuard {
public:
    explicit StartGuard(long long pixels = 0) : silentMs_(startSilentMs(pixels)), stuckMs_(startStuckMs(pixels)) {}

    // Feeding begins on a fresh session: `retry` when it is the one this guard asked for.
    void started(bool retry) {
        watching_ = true;
        packets_ = 0;
        firstKeyMs_ = -1;
        pictures_ = 0;
        if (!retry) used_ = exhausted_ = false;
    }
    void packet(int64_t nowMs, bool key) {
        ++packets_;
        if (key && firstKeyMs_ < 0) firstKeyMs_ = nowMs;
    }
    void picture() {
        watching_ = false;
        exhausted_ = false;
        if (used_ && ++pictures_ >= kStartRearmPictures) used_ = false;
    }
    // True: start a fresh session.
    // fullMs: how long the session has refused the next packet as full, with no picture taken out (0: it takes
    // them). dead: the caller's breaker is about to give the session up (no picture for 3 s).
    // skipped: its first picture came, but from after the first keyframe it was sent (startSkippedHead).
    bool ask(int64_t nowMs, int64_t fullMs, bool dead, bool skipped = false) {
        const int64_t since = firstKeyMs_ >= 0 ? nowMs - firstKeyMs_ : 0;
        const bool silent = watching_ && (skipped || (packets_ >= kStartSilentPackets && since >= silentMs_));
        const bool stuck = watching_ && since > 0 ? fullMs > 0 && since >= stuckMs_ : fullMs >= kPlayStuckMs;
        if (!silent && !stuck && !dead) return false;
        if (retries_ >= kStartMaxRetries || useless_ >= kStartMaxUseless) return false;
        if (!used_) {
            used_ = true;
            ++retries_;
            return true;
        }
        if (!exhausted_ && watching_) {
            exhausted_ = true;
            ++useless_;
        }
        return false;
    }
    int packets() const { return packets_; }
    bool watching() const { return watching_; }

private:
    int64_t silentMs_;
    int64_t stuckMs_;
    bool watching_ = false;
    int packets_ = 0;
    int64_t firstKeyMs_ = -1;
    int pictures_ = 0;
    bool used_ = false, exhausted_ = false;
    int retries_ = 0;
    int useless_ = 0;
};

// ---- 8. Interlaced H.264 goes to the software decoder -----------------------------------------------
//
// The V4L2 / Iris hardware decoder is not made for interlaced pictures: 1080i from TV or AVCHD
// camcorders shows comb lines on movement on it (and can flag decode errors). The stream's sequence
// parameters say whether it is interlaced (frame_mbs_only_flag = 0, read from the stream before any
// decoder is opened: src/media/h264_sps.hpp, MediaEngine::open), and up to 1920x1088 software keeps
// up: softwareKeepsUp() counts FFmpeg's H.264 to 4K60, 1080i50 is an eighth of that rate, and the CPU
// deinterlacer's cost per picture is measured in tools/deinterlace_test. Bigger interlaced H.264 and
// everything else keeps its decoder. The deinterlacing itself runs on the software path per picture
// (src/media/deinterlace.hpp), whatever the codec (MPEG-2 and DV are software already).
inline constexpr long long kInterlacedH264SoftwareUpToPixels = 1920ll * 1088ll;

// True when an H.264 stream the sequence parameters call interlaced, of this size, is decoded in
// software. width / height: the stream's size (the coded size from the sequence parameters when the
// container has none).
inline bool h264InterlacedInSoftware(bool spsInterlaced, int width, int height) {
    return spsInterlaced && width > 0 && height > 0 &&
           static_cast<long long>(width) * height <= kInterlacedH264SoftwareUpToPixels;
}

}  // namespace pixelvr::decoder_policy
