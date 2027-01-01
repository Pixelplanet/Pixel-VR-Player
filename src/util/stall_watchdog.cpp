#include "util/stall_watchdog.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <execinfo.h>
#include <unistd.h>

namespace pixelvr {

namespace {

// A real-time signal nobody else in the player uses (glibc keeps the first two for its own threads).
int stallSignal() {
    static const int sig = SIGRTMIN + 6;
    return sig;
}

// What the handler writes to: the log's own descriptor (stderr; `Options::fd` for tests).
std::atomic<int> g_stallFd{-1};
std::atomic<bool> g_handlerOn{false};

// The signalled thread's frames. The handler only fills this fixed buffer with backtrace() (no
// allocation of its own, no formatting, no locks); the watchdog thread, in an ordinary context, reads
// it and writes the head line + backtrace_symbols_fd(). backtrace_symbols_fd() calls dladdr() and takes
// the dynamic loader's lock, so it must never run inside the handler: a SIGRT landing while the frame
// thread was inside malloc/dlopen could then deadlock, turning a slow frame into a permanent freeze.
void* g_stallFrames[56];
std::atomic<int> g_stallFrameCount{0};  // 0 = not filled; n+1 = the handler put n frames in the buffer

// Only backtrace() runs here (primed at start()). It is not on the POSIX async-signal-safe list (the
// unwinder may allocate on first use in a thread), but it takes no loader lock; the symbol lookup that
// does is done by the watchdog thread. The stack is the signalled thread's own; frames carry function
// names and addresses, never a file name or a path.
void stallSignalHandler(int, siginfo_t*, void*) {
    if (g_stallFd.load(std::memory_order_relaxed) < 0) return;
    const int n = ::backtrace(g_stallFrames, 56);
    g_stallFrameCount.store(n + 1, std::memory_order_release);
}

}  // namespace

void StallWatchdog::start(Options opt) {
    if (running_.load(std::memory_order_relaxed)) return;
    opt_ = opt;
    // One backtrace before the handler can run: glibc loads what backtrace() needs on first use, and
    // the handler must not (it would allocate).
    void* prime[2];
    (void)::backtrace(prime, 2);

    if (!g_handlerOn.load(std::memory_order_relaxed)) {
        g_stallFd.store(opt_.fd, std::memory_order_relaxed);
        struct sigaction sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = &stallSignalHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;  // (a syscall the frame thread is in goes on)
        sigemptyset(&sa.sa_mask);
        sigaction(stallSignal(), &sa, nullptr);
        g_handlerOn.store(true, std::memory_order_relaxed);
    }
    running_.store(true, std::memory_order_relaxed);
    thread_ = std::thread([this] { loop(); });
}

void StallWatchdog::stop() {
    {
        std::lock_guard<std::mutex> lk(wakeMutex_);  // (or the thread could miss the call between its check and its pause)
        if (!running_.exchange(false, std::memory_order_relaxed)) return;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    stalled_.store(false, std::memory_order_relaxed);
}

void StallWatchdog::beat() {
    idle_.store(false, std::memory_order_relaxed);
    beats_.fetch_add(1, std::memory_order_relaxed);
    if (!haveThread_.load(std::memory_order_relaxed)) {
        frameThread_ = pthread_self();  // (only the frame loop calls beat(): a plain write)
        haveThread_.store(true, std::memory_order_release);
    }
}

void StallWatchdog::loop() {
    using Clock = std::chrono::steady_clock;
    const auto poll = std::chrono::milliseconds(opt_.pollMs > 0 ? opt_.pollMs : 250);
    const auto limitMs = std::max(1, opt_.stallMs);
    uint64_t lastBeats = beats_.load(std::memory_order_relaxed);
    auto lastBeat = Clock::now();
    bool stalled = false;
    while (running_.load(std::memory_order_relaxed)) {
        {
            std::unique_lock<std::mutex> lk(wakeMutex_);
            if (wake_.wait_for(lk, poll, [this] { return !running_.load(std::memory_order_relaxed); })) break;
        }
        const uint64_t b = beats_.load(std::memory_order_relaxed);
        const auto now = Clock::now();
        if (idle_.load(std::memory_order_relaxed)) {  // (no frames are expected: nothing is stalled)
            lastBeats = b;
            lastBeat = now;
            if (stalled) {
                stalled = false;
                stalled_.store(false, std::memory_order_relaxed);
            }
            continue;
        }
        if (b != lastBeats) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastBeat).count();
            lastBeats = b;
            lastBeat = now;
            if (stalled) {
                stalled = false;
                stalled_.store(false, std::memory_order_relaxed);
                PIXELVR_LOG_INFO("Watchdog: frame loop running again: stall over after %lld ms", static_cast<long long>(ms));
            }
            continue;
        }
        const auto silentMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastBeat).count();
        if (stalled || silentMs < static_cast<long long>(limitMs)) continue;
        if (!haveThread_.load(std::memory_order_acquire)) continue;  // the frame loop never ran: nothing to dump
        stalled = true;
        stalled_.store(true, std::memory_order_relaxed);
        stallCount_.fetch_add(1, std::memory_order_relaxed);
        PIXELVR_LOG_WARN("Watchdog: frame loop stalled for %lld ms (no heartbeat): the frame thread's own stack follows",
                         static_cast<long long>(silentMs));
        g_stallFrameCount.store(0, std::memory_order_relaxed);
        pthread_kill(frameThread_, stallSignal());
        // The handler only copies the frames; the symbol lookup (dladdr's loader lock) and the write run
        // here, in this ordinary thread. If the signalled thread cannot run at all (an uninterruptible
        // driver call) the wait times out and the log says so, which is itself the useful fact.
        int framesReady = 0;
        for (int i = 0; i < 250 && framesReady <= 0; ++i) {  // up to ~250 ms
            framesReady = g_stallFrameCount.load(std::memory_order_acquire);
            if (framesReady <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const int fd = opt_.fd;
        if (framesReady > 0) {
            static const char kHead[] = "Watchdog: frame-thread stack (stalled; symbols and addresses only)\n";
            const ssize_t ignored = ::write(fd, kHead, sizeof(kHead) - 1);
            (void)ignored;
            ::backtrace_symbols_fd(g_stallFrames, framesReady - 1, fd);
        } else {
            PIXELVR_LOG_WARN(
                "Watchdog: the stalled thread did not run its stack dump (a call that cannot be interrupted)");
        }
        // (One dump per stall: the next line comes when the heartbeat moves again.)
    }
}

}  // namespace pixelvr
