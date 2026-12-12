#pragma once
// A stall watchdog for the frame loop (docs/PICTURE_VIEWER.md section 10.5, "a hang we cannot
// reproduce here"). The owner's player once froze completely while a slideshow stepped from one .webm
// to the next: the frame loop's heartbeat stopped and the log said nothing more, because the frame
// thread was inside a call (a decoder close, a driver ioctl) no other thread can look at.
//
// So: a small thread of its own watches the frame loop's heartbeat (`beat()` once a frame). When it has
// not moved for `stallMs`, the watchdog makes the *frame thread* write its own stack to the log, once
// per stall: pthread_kill() with a signal whose handler calls backtrace() + backtrace_symbols_fd().
// Those are async-signal-safe (primed at start() so nothing is loaded lazily in the handler) and the
// stack belongs to the stalled thread itself, which no other thread could read. Only function names and
// addresses are printed: never a file name, a path or a title.
//
// When the heartbeat moves again it logs "stall over after N ms". Nothing runs while frames come: the
// frame loop's whole cost is one relaxed increment, and the thread wakes up a few times a second to look
// at a counter. Headless-tested in tools/picture_test (a blocked fake frame loop and its stack line).

#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <thread>

namespace pixelvr {

class StallWatchdog {
public:
    struct Options {
        int stallMs = 2000;  // heartbeat silence that counts as a stall
        int pollMs = 250;    // how often the heartbeat is looked at
        int fd = 2;          // where the frame thread's own stack goes (the log: stderr)
    };

    StallWatchdog() = default;
    ~StallWatchdog() { stop(); }
    StallWatchdog(const StallWatchdog&) = delete;
    StallWatchdog& operator=(const StallWatchdog&) = delete;

    // Installs the signal handler and starts the thread. Call it from the frame thread: that is the
    // thread whose stack a stall dumps (the first beat() records it). No-op when already running.
    void start() { start(Options{}); }  // (the defaults)
    void start(Options opt);
    void stop();  // stops the thread (it is only this class's; the frame loop goes on)

    // The frame loop's heartbeat: once a frame. One relaxed increment (plus, once, the thread's own id).
    void beat();
    // The frame loop is not running frames at all (no XR session: the headset is off): nothing is stalled,
    // so nothing is reported. A beat() clears it again.
    void setIdle(bool idle) { idle_.store(idle, std::memory_order_relaxed); }


    bool running() const { return running_.load(std::memory_order_relaxed); }
    // Diagnostics (tests, PERF): stalls seen since start(), and whether one is going on right now.
    uint64_t stallCount() const { return stallCount_.load(std::memory_order_relaxed); }
    bool stalledNow() const { return stalled_.load(std::memory_order_relaxed); }

private:
    void loop();

    Options opt_{};
    std::atomic<uint64_t> beats_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> idle_{false};
    std::atomic<bool> stalled_{false};
    std::atomic<uint64_t> stallCount_{0};
    std::atomic<bool> haveThread_{false};
    pthread_t frameThread_{};  // written by the frame thread before haveThread_ is set
    std::thread thread_;
};

}  // namespace pixelvr
