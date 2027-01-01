#pragma once
// A stall watchdog for the frame loop (docs/PICTURE_VIEWER.md section 10.5, "a hang we cannot
// reproduce here"). The owner's player once froze completely while a slideshow stepped from one .webm
// to the next: the frame loop's heartbeat stopped and the log said nothing more, because the frame
// thread was inside a call (a decoder close, a driver ioctl) no other thread can look at.
//
// So: a small thread of its own watches the frame loop's heartbeat (`beat()` once a frame). When it has
// not moved for `stallMs`, the watchdog makes the *frame thread* write its own stack to the log, once
// per stall: pthread_kill() with a signal whose handler calls only backtrace() into a fixed buffer (no
// allocation, no formatting, no locks). The watchdog thread, in an ordinary context, then writes the
// head line and runs backtrace_symbols_fd() on those frames: that calls dladdr() and takes the dynamic
// loader's lock, so it must never run inside the handler (a signal landing while the frame thread was in
// malloc/dlopen could deadlock there, turning a slow frame into a permanent freeze). The stack belongs
// to the stalled thread itself, which no other thread could read. Only function names and addresses are
// printed: never a file name, a path or a title. backtrace() itself is primed at start(); it is the one
// call in the handler that POSIX does not list as async-signal-safe, and the alternative (symbol lookups
// inside the handler) is strictly worse.
//
// When the heartbeat moves again it logs "stall over after N ms". Nothing runs while frames come: the
// frame loop's whole cost is one relaxed increment, and the thread wakes up a few times a second to look
// at a counter. Headless-tested in tools/picture_test (a blocked fake frame loop and its stack line).

#include <pthread.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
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
    // Stops the thread (it is only this class's; the frame loop goes on). Wakes it out of its pause
    // between two looks, so this returns at once.
    void stop();

    // The frame loop's heartbeat: once a frame. One relaxed increment (plus, once, the thread's own id).
    void beat();
    // No frames are expected at all (no XR session, or the headset is off / nobody wears it): the frame
    // loop legitimately does not beat, so nothing is stalled. A beat() clears it again.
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
    std::mutex wakeMutex_;  // (only for stop() and the pause between two looks; beat() never takes it)
    std::condition_variable wake_;
    std::thread thread_;
};

}  // namespace pixelvr
