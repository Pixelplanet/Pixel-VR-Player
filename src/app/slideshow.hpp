#pragma once
// Headless-testable slideshow & animated-GIF timing controller for picture screens.

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace pixelvr {

// A press on Previous / Next adds up instead of being dropped: three forward presses in a row go three
// items ahead (the screen then loads the last one once), also when they arrive while a picture loads.
// The app drains it once a frame; headless-tested in tools/picture_test.
struct PictureStepQueue {
    int pending = 0;
    void push(int dir) { pending += dir; }
    bool empty() const { return pending == 0; }
    int take() {
        const int d = pending;
        pending = 0;
        return d;
    }
};

class SlideshowController {
public:
    static constexpr std::array<int, 4> kIntervalChoicesSec = {3, 5, 10, 20};

    static int normalizeIntervalSec(int sec) {
        for (int c : kIntervalChoicesSec) {
            if (c == sec) return c;
        }
        return 5;
    }

    static int intervalIndexOf(int sec) {
        for (std::size_t i = 0; i < kIntervalChoicesSec.size(); ++i) {
            if (kIntervalChoicesSec[i] == sec) return static_cast<int>(i);
        }
        return 1;  // 5 s default
    }

    static int intervalFromIndex(int idx) {
        if (idx < 0 || idx >= static_cast<int>(kIntervalChoicesSec.size())) return 5;
        return kIntervalChoicesSec[static_cast<std::size_t>(idx)];
    }

    static int cycleIntervalSec(int currentSec) {
        const int idx = intervalIndexOf(currentSec);
        return kIntervalChoicesSec[static_cast<std::size_t>((idx + 1) % static_cast<int>(kIntervalChoicesSec.size()))];
    }

    void reset() {
        items_.clear();
        index_ = -1;
        playing_ = false;
        slideElapsedSec_ = 0.0;
        frameDelaysMs_.clear();
        frameIndex_ = 0;
        frameElapsedMs_ = 0.0;
        clip_ = false;
        clipDurationSec_ = 0.0;
        consecutiveFailures_ = 0;
    }

    void setFolder(std::vector<std::string> paths, int currentIndex, bool startPlaying = false) {
        items_ = std::move(paths);
        if (items_.empty()) {
            index_ = -1;
            playing_ = false;
        } else {
            index_ = std::clamp(currentIndex, 0, static_cast<int>(items_.size()) - 1);
            playing_ = startPlaying;
        }
        resetSlideTimers();
        consecutiveFailures_ = 0;
    }

    void setSettings(int intervalSec, bool gifLoopInSlideshow) {
        intervalSec_ = static_cast<double>(normalizeIntervalSec(intervalSec));
        gifLoopInSlideshow_ = gifLoopInSlideshow;
    }

    int intervalSec() const { return static_cast<int>(intervalSec_ + 0.5); }
    bool gifLoopInSlideshow() const { return gifLoopInSlideshow_; }

    bool playing() const { return playing_; }
    void setPlaying(bool on) {
        if (playing_ == on) return;
        playing_ = on;
        // Resuming starts a fresh interval on the current slide so a picture
        // paused near the end does not vanish on the very next frame.
        if (on) slideElapsedSec_ = 0.0;
    }
    void togglePlaying() { setPlaying(!playing_); }

    int count() const { return static_cast<int>(items_.size()); }
    int index() const { return index_; }
    bool empty() const { return items_.empty() || index_ < 0; }
    const std::vector<std::string>& items() const { return items_; }

    const std::string& currentPath() const {
        static const std::string kEmpty;
        return (index_ >= 0 && index_ < static_cast<int>(items_.size()))
                   ? items_[static_cast<std::size_t>(index_)]
                   : kEmpty;
    }

    // Configures the loaded slide's animation delays (1 entry or empty for a still).
    void onSlideLoaded(std::vector<int> frameDelaysMs) {
        for (int& d : frameDelaysMs) {
            if (d <= 10) d = 100;  // browser convention for 0/1-centisecond GIF frames
        }
        frameDelaysMs_ = std::move(frameDelaysMs);
        frameIndex_ = 0;
        frameElapsedMs_ = 0.0;
        slideElapsedSec_ = 0.0;
        clip_ = false;
        clipDurationSec_ = 0.0;
        consecutiveFailures_ = 0;
    }

    // Configures the loaded slide as a .webm clip: the video engine plays it, this only decides when the
    // slideshow moves on. `durationSec` <= 0 (unknown): the interval moves it on like a still; if the
    // engine reports the clip's end first, onClipEnded() decides as usual (Play Once moves on, Loop
    // restarts it).
    void onClipLoaded(double durationSec) {
        frameDelaysMs_.clear();
        frameIndex_ = 0;
        frameElapsedMs_ = 0.0;
        slideElapsedSec_ = 0.0;
        clip_ = true;
        clipDurationSec_ = durationSec > 0.0 ? durationSec : 0.0;
        consecutiveFailures_ = 0;
    }

    int frameIndex() const { return frameIndex_; }
    int frameCount() const { return std::max(1, static_cast<int>(frameDelaysMs_.size())); }
    bool isAnimated() const { return frameDelaysMs_.size() > 1; }
    bool isClip() const { return clip_; }
    double clipDurationSec() const { return clipDurationSec_; }
    double slideElapsedSec() const { return slideElapsedSec_; }

    // How far the current slide is towards its timed move to the next one (0..1), or -1 when no timed move
    // is coming: paused, a single item, a clip (it moves on at its end), a Play Once GIF (after one play).
    // (The progress bar under a picture shows this.)
    double timedProgress() const {
        if (!playing_ || items_.size() <= 1 || index_ < 0 || clip_) return -1.0;
        const bool timerDriven = frameDelaysMs_.size() <= 1 || gifLoopInSlideshow_;
        if (!timerDriven || intervalSec_ <= 0.0) return -1.0;
        return std::clamp(slideElapsedSec_ / intervalSec_, 0.0, 1.0);
    }
    // The current slide gets a whole interval again (the headset came back on: the picture must not
    // switch the moment the user looks again).
    void restartSlideTimer() { slideElapsedSec_ = 0.0; }

    // Manual Previous (-1) / Next (+1) navigation. Wraps around the folder and
    // resets the slide timer. Returns the new index, or -1 if count() <= 1.
    int step(int delta) {
        const int n = static_cast<int>(items_.size());
        if (n <= 1 || index_ < 0 || delta == 0) return -1;
        index_ = ((index_ + (delta % n)) + n) % n;
        resetSlideTimers();
        consecutiveFailures_ = 0;
        return index_;
    }

    bool jumpTo(int targetIndex) {
        if (targetIndex < 0 || targetIndex >= static_cast<int>(items_.size())) return false;
        index_ = targetIndex;
        resetSlideTimers();
        consecutiveFailures_ = 0;
        return true;
    }

    struct TickResult {
        bool frameChanged = false;
        bool advanceSlide = false;
        int nextIndex = -1;
    };

    // Advances GIF frame animation and (when `playing()`) the slideshow timer.
    // While `slideLoaded` is false (e.g. fetching over SMB), timers pause so
    // network latency never eats into viewing time.
    TickResult tick(double dtSec, bool slideLoaded) {
        TickResult res;
        if (!slideLoaded || empty() || dtSec <= 0.0) return res;
        const double clampedDt = std::min(dtSec, 0.5);
        const int n = static_cast<int>(items_.size());

        if (clip_) {
            // A .webm clip: the video engine plays it in real time; only the slideshow's own interval
            // runs here (onClipEnded() answers when the clip reaches its end). A paused slideshow does
            // not pause the clip (it keeps playing and looping, silently, like an animated GIF); it only
            // stops the advance. An unknown length is moved on by the interval (or, before that, by the
            // clip's end under onClipEnded()).
            if (!playing_) return res;
            slideElapsedSec_ += clampedDt;
            if (clipDurationSec_ <= 0.0 && n > 1 && slideElapsedSec_ + 1e-6 >= intervalSec_) {
                index_ = (index_ + 1) % n;
                resetSlideTimers();
                res.advanceSlide = true;
                res.nextIndex = index_;
            }
            return res;
        }

        if (frameDelaysMs_.size() > 1) {
            frameElapsedMs_ += clampedDt * 1000.0;
            int guard = 0;
            while (guard++ < 16) {
                const int curDelay = std::max(20, frameDelaysMs_[static_cast<std::size_t>(frameIndex_)]);
                if (frameElapsedMs_ < static_cast<double>(curDelay)) break;
                frameElapsedMs_ -= static_cast<double>(curDelay);
                if (frameIndex_ + 1 < static_cast<int>(frameDelaysMs_.size())) {
                    ++frameIndex_;
                    res.frameChanged = true;
                } else {
                    if (playing_ && !gifLoopInSlideshow_ && n > 1) {
                        // "Play Once, Then Next": hold the final frame until the next slide loads.
                        index_ = (index_ + 1) % n;
                        resetSlideTimers();
                        res.advanceSlide = true;
                        res.nextIndex = index_;
                        return res;
                    }
                    frameIndex_ = 0;
                    res.frameChanged = true;
                }
            }
        }

        if (playing_ && n > 1) {
            slideElapsedSec_ += clampedDt;
            const bool timerDriven = (frameDelaysMs_.size() <= 1) || gifLoopInSlideshow_;
            if (timerDriven && slideElapsedSec_ >= intervalSec_) {
                index_ = (index_ + 1) % n;
                resetSlideTimers();
                res.advanceSlide = true;
                res.nextIndex = index_;
            }
        }
        return res;
    }

    struct FailAction {
        bool skipToNext = false;
        int nextIndex = -1;
        bool pausedAllFailed = false;
    };

    struct ClipEndAction {
        bool advanceSlide = false;
        int nextIndex = -1;
        bool restart = false;  // play it again from the start (loop; not when it advances)
    };

    // The current slide's .webm clip reached its end (the engine reported eof). Mirrors the GIF rules:
    //  - Play Once (default), running slideshow: move on to the next item straight away.
    //  - Loop, running slideshow: loop it; move on at the first clip end at which the interval has
    //    passed (so the clip has always played through at least once, however long it is).
    //  - Paused slideshow: never advance (the clip keeps playing and looping, silently, like a GIF).
    // A single-item list always loops.
    ClipEndAction onClipEnded() {
        ClipEndAction act;
        if (!clip_ || empty()) return act;
        const int n = static_cast<int>(items_.size());
        // (The player sees the clip's first frame and its end a frame late, so the wall time here is up
        // to one frame short; the small slack keeps the selected number of full plays exact.)
        constexpr double kEndFrameSlackSec = 0.1;
        if (playing_ && n > 1 &&
            (!gifLoopInSlideshow_ || slideElapsedSec_ + kEndFrameSlackSec >= intervalSec_)) {
            index_ = (index_ + 1) % n;
            resetSlideTimers();
            act.advanceSlide = true;
            act.nextIndex = index_;
            return act;
        }
        act.restart = true;
        return act;
    }

    // Called when decoding the current slide fails. Network drops pause the
    // slideshow immediately instead of rapid-failing every item on the share;
    // corrupt local/remote files during a running slideshow are skipped once.
    FailAction onSlideLoadFailed(bool isNetworkError) {
        FailAction act;
        if (isNetworkError) {
            playing_ = false;
            return act;
        }
        const int n = static_cast<int>(items_.size());
        if (playing_ && n > 1) {
            ++consecutiveFailures_;
            if (consecutiveFailures_ >= n) {
                playing_ = false;
                act.pausedAllFailed = true;
                return act;
            }
            index_ = (index_ + 1) % n;
            resetSlideTimers();
            act.skipToNext = true;
            act.nextIndex = index_;
        }
        return act;
    }

private:
    void resetSlideTimers() {
        slideElapsedSec_ = 0.0;
        frameDelaysMs_.clear();
        frameIndex_ = 0;
        frameElapsedMs_ = 0.0;
        clip_ = false;
        clipDurationSec_ = 0.0;
    }

    std::vector<std::string> items_;
    int index_ = -1;
    bool playing_ = false;
    double intervalSec_ = 5.0;
    bool gifLoopInSlideshow_ = false;
    double slideElapsedSec_ = 0.0;
    std::vector<int> frameDelaysMs_;
    int frameIndex_ = 0;
    double frameElapsedMs_ = 0.0;
    bool clip_ = false;            // the loaded slide is a .webm clip (the video engine plays it)
    double clipDurationSec_ = 0.0; // 0 = unknown
    int consecutiveFailures_ = 0;
};

}  // namespace pixelvr
