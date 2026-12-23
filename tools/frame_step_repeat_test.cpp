// The dock's frame-step press / hold controller and timecode text (app/frame_step_repeat.hpp), with a
// fake clock and a fake engine: no media, no XR. Exit code 0 = all checks passed.
#include "app/frame_step_repeat.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace {
using pixelvr::FrameStepRepeat;
using Engine = FrameStepRepeat::Engine;
using namespace std::chrono_literals;

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

// A fake engine: a step takes `cost` from its request; Failed when `failAt` steps have been made.
struct Sim {
    FrameStepRepeat r;
    FrameStepRepeat::TP now{};
    std::chrono::milliseconds cost{50};
    FrameStepRepeat::TP busyUntil{};
    bool busy = false;
    bool failNext = false;
    bool lastFailed = false;
    int steps = 0;
    int back = 0;
    int fwd = 0;
    int repeats = 0;  // steps the controller reported as a held repeat (the tick / dip)

    Engine engine() {
        if (busy && now >= busyUntil) busy = false;
        return busy ? Engine::Busy : lastFailed ? Engine::Failed : Engine::Ready;
    }
    // One frame of `dt` with the trigger held (or not) on the button.
    void frame(bool held, std::chrono::milliseconds dt = 11ms) {
        const int d = r.update(now, held, engine());
        if (d != 0) {
            if (r.lastWasRepeat()) ++repeats;
            busy = true;
            busyUntil = now + cost;
            lastFailed = failNext;
            if (!failNext) {
                ++steps;
                (d < 0 ? back : fwd)++;
            }
        }
        now += dt;
    }
    void run(bool held, std::chrono::milliseconds total) {
        const auto end = now + total;
        while (now < end) frame(held);
    }
};
}  // namespace

int main() {
    std::printf("frame step press / hold:\n");
    {
        Sim s;
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.run(false, 2s);
        check(s.steps == 1 && s.fwd == 1, "a tap gives exactly one step");
        check(s.r.dir() == 0, "and the controller goes idle");
    }
    {
        Sim s;
        s.cost = 300ms;
        s.r.press(-1, 0, s.now);
        s.frame(true);
        s.frame(false);
        s.r.press(-1, 0, s.now);  // second tap while the first step runs
        s.frame(true);
        s.frame(false);
        s.r.press(-1, 0, s.now);  // a third, still during the first
        s.frame(true);
        s.run(false, 3s);
        check(s.steps == 3 && s.back == 3, "every tap during a running step counts");
        check(s.repeats == 0 && s.r.dir() == 0, "none of them as a held repeat, and then it is idle");
    }
    {
        Sim s;
        s.cost = 2000ms;
        for (int i = 0; i < 20; ++i) {
            s.r.press(-1, 0, s.now);
            s.frame(true);
            s.frame(false);
        }
        s.run(false, 30s);
        check(s.steps == 1 + FrameStepRepeat::kMaxTaps, "but only so many wait");
    }
    {
        Sim s;
        s.cost = 3000ms;
        s.r.press(-1, 0, s.now);
        s.frame(true);
        s.frame(false);
        s.r.press(-1, 0, s.now);
        s.frame(true);
        s.frame(false);
        s.r.press(1, 0, s.now);  // the other way
        s.frame(true);
        check(s.fwd == 1, "the other button takes over from a running step at once");
        s.run(false, 10s);
        check(s.back == 1 && s.fwd == 1, "and drops the taps that waited");
    }
    {
        Sim s;
        s.cost = 30ms;
        s.failNext = true;
        s.r.press(-1, 0, s.now);  // at the first frame
        s.frame(true);
        s.failNext = false;
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.run(false, 1s);
        check(s.fwd == 1, "a turn is not lost when the step before it fails");
    }
    {
        FrameStepRepeat r;
        FrameStepRepeat::TP t{};
        r.press(-1, 0, t);
        r.press(-1, 0, t);
        check(r.update(t, true, Engine::Seeking) == 0, "a paused seek: taps wait");
        check(r.update(t + 2s, false, Engine::Ready) == -1, "and go out after it");
        check(r.update(t + 2s, false, Engine::Ready) == -1, "both");
        r.press(1, 0, t + 2s);
        check(r.update(t + 2s, false, Engine::Seeking) == 0, "a seek during a step: a turn waits too");
    }
    {
        FrameStepRepeat r;
        FrameStepRepeat::TP t{};
        r.press(-1, 0, t);
        r.update(t, true, Engine::Ready);
        int n = 0;
        for (int ms = 11; ms <= 2400; ms += 11) n += r.update(t + std::chrono::milliseconds(ms), true, Engine::Ready, 250ms) != 0 ? 1 : 0;
        check(n >= 7 && n <= 9, "a hold goes as slowly as the engine asks");
    }
    {
        Sim s;
        s.cost = 20ms;  // a cheap clip
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.run(true, 389ms);
        check(s.steps == 1, "holding: nothing more before 400 ms");
        s.run(true, 1000ms);
        // 400..1400 ms: one step per 100 ms at most (frames are 11 ms: the first lands at ~407 ms).
        check(s.steps >= 9 && s.steps <= 11, "holding: then at most 10 steps per second");
        std::printf("      (%d steps in 1.4 s)\n", s.steps);
        const int before = s.steps;
        s.run(false, 1s);
        check(s.steps == before && s.r.dir() == 0, "releasing stops the repeat");
    }
    {
        Sim s;
        s.cost = 1800ms;  // 8K HEVC hardware backward
        s.r.press(-1, 0, s.now);
        s.frame(true);
        s.run(true, 1790ms);
        check(s.steps == 1, "a step that takes 1.8 s is never joined by a second one");
        s.run(true, 30ms);
        check(s.steps == 2, "and the next one comes right when it is shown");
        s.run(true, 1000ms);
        s.run(false, 5s);
        check(s.steps == 2, "letting go leaves nothing queued");
    }
    {
        Sim s;
        s.cost = 200ms;
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.frame(false);
        s.r.press(1, 0, s.now);  // tapped again, released at once
        s.frame(false);
        s.run(false, 1s);
        check(s.steps == 2, "a latched tap still fires after release");
        check(s.repeats == 0, "and neither tap's step counts as a repeat (no extra tick / dip)");
    }
    {
        Sim s;
        s.busy = true;  // a paused seek still pending when the button is tapped
        s.busyUntil = s.now + 150ms;
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.run(false, 1s);
        check(s.steps == 1 && s.repeats == 0, "a tap's step sent late (engine busy) is no repeat");
    }
    {
        Sim s;
        s.cost = 20ms;
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.run(true, 1000ms);
        check(s.steps > 2 && s.repeats == s.steps - 1, "holding: every step after the first is a repeat");
    }
    {
        Sim s;
        s.cost = 20ms;
        s.r.press(1, 0, s.now);
        s.frame(true);
        s.run(true, 200ms);
        s.run(false, 50ms);  // the laser left the button (held = false) ...
        s.run(true, 1s);     // ... and came back: no repeat without a new press
        check(s.steps == 1, "pointer off the button stops the repeat");
    }
    {
        Sim s;
        s.cost = 20ms;
        s.r.press(1, 3, s.now);
        check(s.r.slot() == 3, "the controller remembers its screen");
        s.frame(true);
        s.r.cancel();
        s.run(true, 1s);
        check(s.steps == 1 && s.r.dir() == 0, "cancel() (Play, screen change, dock hidden) stops it");
    }
    {
        Sim s;
        s.cost = 30ms;
        s.failNext = true;  // at the first frame: back fails
        s.r.press(-1, 0, s.now);
        s.frame(true);
        s.run(true, 2s);
        check(s.r.dir() == 0 && s.r.takeFailed(), "a Failed step stops a hold (no retry every 100 ms)");
        check(!s.r.takeFailed(), "the failure is reported once");
        // A new press tries again (the stale Failed does not block it).
        s.failNext = false;
        s.r.press(-1, 0, s.now);
        s.frame(true);
        s.run(false, 1s);
        check(s.steps == 1, "a new press after a failure steps again");
    }
    {
        Sim s;
        s.r.press(1, 0, s.now);
        s.r.refused();
        check(s.r.dir() == 0 && s.r.takeFailed(), "a refused request stops and reports");
    }

    std::printf("live scrub throttle:\n");
    {
        using pixelvr::LiveScrubThrottle;
        using TP = LiveScrubThrottle::TP;
        LiveScrubThrottle t;
        const TP start{};
        check(!t.due(50.0, start, false), "not active: no preview");
        t.begin(10.0, start);
        check(!t.due(40.0, start, false), "gesture's first frame (a tap): none, however far");
        check(!t.due(40.0, start + 100ms, false), "100 ms into the gesture: still none");
        const TP now = start + LiveScrubThrottle::kMinHold;
        check(!t.due(10.9, now, false), "0.9 s from the start: none");
        check(t.due(11.0, now, false), "1.0 s from the start: one at once");
        check(t.due(9.0, now, false), "1.0 s back: one too");
        check(!t.due(11.0, now, true), "busy: none");
        t.requested(11.0, now);
        check(!t.due(12.5, now + 50ms, false), "50 ms later: none (interval)");
        check(t.due(12.5, now + 90ms, false), "90 ms later and 1.5 s on: one");
        check(!t.due(11.5, now + 1s, false), "0.5 s from the last asked for: none, however long");
        check(!t.due(std::nan(""), now + 1s, false), "no position: none");
        t.requested(12.5, now + 90ms);
        check(t.lastRequested() == 12.5, "remembers the last request");
        t.end();
        check(!t.due(40.0, now + 2s, false), "ended: none");

        // A drag across a 60 s clip in 2 s (11 ms frames), the engine taking `cost` per preview: the
        // number asked for follows the cost, never more than one runs, and each is >= minStep apart.
        const auto drag = [&](std::chrono::milliseconds cost, const LiveScrubThrottle::Params& p) {
            LiveScrubThrottle d;
            d.setParams(p);
            TP clk{};
            d.begin(0.0, clk);
            TP busyUntil{};
            int n = 0;
            double prev = 0.0, minGap = 1e9;
            bool overlap = false;
            std::chrono::nanoseconds busyTotal{0};
            for (int f = 0; f <= 182; ++f) {
                const double target = 60.0 * f / 182.0;
                const bool busy = clk < busyUntil;
                if (d.due(target, clk, busy)) {
                    overlap = overlap || busy;
                    minGap = std::min(minGap, std::fabs(target - prev));
                    prev = target;
                    d.requested(target, clk);
                    busyUntil = clk + cost;
                    busyTotal += std::min<std::chrono::nanoseconds>(cost, TP{} + 183 * 11ms - clk);  // (within the drag)
                    ++n;
                }
                clk += 11ms;
            }
            const double duty = std::chrono::duration<double>(busyTotal).count() / std::chrono::duration<double>(clk - TP{}).count();
            std::printf("    %s cost %3lld ms: %d previews, decoder busy %.0f %%\n", p.idleRatio > 0.0 ? "software" : "hardware",
                        static_cast<long long>(cost.count()), n, 100.0 * duty);
            check(!overlap && minGap >= p.minStep - 1e-9, "  one at a time, >= minStep apart");
            return std::make_pair(n, duty);
        };
        const auto cheap = drag(10ms, LiveScrubThrottle::kSoftware);
        const auto mid = drag(150ms, LiveScrubThrottle::kSoftware);
        const auto heavy = drag(600ms, LiveScrubThrottle::kSoftware);
        const auto huge = drag(900ms, LiveScrubThrottle::kSoftware);
        check(cheap.first >= 18 && cheap.first <= 23, "software, cheap clip: about one per 90 ms (~20 in 2 s after the 130 ms hold)");
        check(mid.first >= 5 && mid.first <= 8, "software, 150 ms clip: about one per 300 ms (busy at most half the time)");
        check(mid.second <= 0.55, "software, 150 ms clip: decoder busy at most ~half the time");
        check(heavy.first >= 2 && heavy.first <= 3, "software, 600 ms clip: about one per 1.2 s");
        check(huge.second <= 0.6, "software, 8K HEVC (900 ms): decoder busy at most ~half the time");
        const auto hwCheap = drag(25ms, LiveScrubThrottle::kHardware);
        const auto hwMid = drag(60ms, LiveScrubThrottle::kHardware);
        check(hwCheap.first >= 35, "hardware, 25 ms keyframe: one about every 44 ms (>= 35 in 2 s)");
        check(hwMid.first >= 22, "hardware, 60 ms keyframe: one about every 66 ms (>= 22 in 2 s)");
        check(hwCheap.first > 2 * cheap.first - 5, "hardware gives about twice the software rate or more");

        // A resting position (software): one more preview that may decode on to it, after restAfter,
        // once per rest; none on the hardware path; moving again re-arms it.
        {
            LiveScrubThrottle r;
            TP clk{};
            r.begin(0.0, clk);
            clk += LiveScrubThrottle::kMinHold;
            check(!r.restDue(0.0, clk, false), "rest: nothing before the first preview");
            check(r.due(5.0, clk, false), "rest: a moving preview first");
            r.requested(5.0, clk);
            clk += 50ms;
            check(!r.restDue(5.0, clk, false), "rest: not before restAfter (200 ms)");
            clk += 150ms;
            check(r.restDue(5.0, clk, false), "rest: 200 ms still: one rest preview");
            check(!r.restDue(5.0, clk, true), "rest: never while busy");
            r.requested(5.0, clk, true);
            clk += 500ms;
            check(!r.restDue(5.0, clk, false), "rest: once per rest");
            check(!r.due(5.5, clk, false), "rest: a small move is no moving preview");
            clk += 300ms;
            check(r.restDue(5.5, clk, false), "rest: but rests again after it");
            LiveScrubThrottle h;
            h.setParams(LiveScrubThrottle::kHardware);
            TP hc{};
            h.begin(0.0, hc);
            hc += LiveScrubThrottle::kMinHold;
            check(h.due(0.3, hc, false), "hardware: 0.3 s of movement is enough");
            h.requested(0.3, hc);
            hc += 1s;
            check(!h.restDue(0.3, hc, false), "hardware: no rest preview");
        }
    }

    std::printf("timecode:\n");
    using pixelvr::formatTimecode;
    using pixelvr::frameLabel;
    check(formatTimecode(0.0) == "0:00.000", "0 -> 0:00.000");
    check(formatTimecode(59.9996) == "1:00.000", "59.9996 -> 1:00.000 (rounded once)");
    check(formatTimecode(3725.0416) == "1:02:05.042", "3725.0416 -> 1:02:05.042");
    check(formatTimecode(-3.0) == "0:00.000", "negative -> 0:00.000");
    check(formatTimecode(599.5) == "9:59.500", "599.5 -> 9:59.500");
    check(formatTimecode(3599.9999) == "1:00:00.000", "3599.9999 -> 1:00:00.000");
    check(frameLabel(10.0, 24000.0 / 1001.0) == "F 240", "10 s at 23.976 -> F 240");
    check(frameLabel(1.001, 30000.0 / 1001.0) == "F 30", "1.001 s at 29.97 -> F 30");
    check(frameLabel(2.5, 60.0) == "F 150", "2.5 s at 60 -> F 150");
    check(frameLabel(0.0, 60.0) == "F 0", "0 s -> F 0 (0-based)");
    check(frameLabel(5.0, 0.0).empty(), "unknown rate -> no frame number");

    std::printf(g_failures == 0 ? "PASS\n" : "FAILED: %d\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
