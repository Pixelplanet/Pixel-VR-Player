#pragma once

// Streams a network file (SMB, SFTP, WebDAV) behind an FFmpeg AVIOContext. A background thread reads the file ahead
// into a ring, so the demuxer's reads come from memory and network jitter does not stall decoding. Only that thread
// touches the remote file (read / seek); the AVIO callbacks touch the ring and move within it.
//
// The ring is a window of the file [low, high) around the reader: what comes next, and a part of what was just
// played, so a short skip either way is served from memory. A seek out of the window opens a small side window at the
// new place and keeps the ring: a demuxer that only fetches the file's index (Matroska reads its cues at the first
// skip) comes back to an untouched buffer. A reader that stays there is a real jump: the side window becomes the ring.
//
// Tested headless: tools/read_ahead_test.cpp.

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#include "net/remote_fs.hpp"

namespace pixelvr {

struct ReadAhead {
    static constexpr std::size_t kSmallRing = 64u << 20;   // music, and any stream while memory is short
    static constexpr std::size_t kVideoRing = 256u << 20;  // a video on its own
    static constexpr std::size_t kAllRings = 384u << 20;   // together, before a further video gets the small one
    static constexpr std::size_t kSideRing = 4u << 20;
    static constexpr std::size_t kChunk = 256u << 10;      // network reads
    static constexpr std::size_t kKeepBehind = 32u << 20;  // played part kept (at most an eighth of the ring)
    static constexpr std::size_t kFastFill = 64u << 20;    // read as fast as it comes; beyond that with short breaks
    static constexpr std::size_t kCushion = 64u << 20;     // (netplay) from here a stream can spare the link; three quarters: no more
    static constexpr int kCushionSec = 4;                  // ... or this much playing time, once its data rate is known
    static constexpr std::size_t kMinCushion = 12u << 20;  // (at least)
    static constexpr std::size_t kStayBytes = 1u << 20;    // read at the new place: a jump, no index lookup
    static constexpr int kStayMs = 500;

    // The ring for a stream: the file's size at most, 256 MiB for a video, less when others have theirs already or
    // the system is short of memory. fileSize < 0: not known. availableMb < 0: not known.
    static std::size_t ringSize(int64_t fileSize, bool video, std::size_t inUse, int64_t availableMb) {
        std::size_t cap = kSmallRing;
        if (video && (availableMb < 0 || availableMb >= 3072)) {
            const std::size_t left = inUse < kAllRings ? kAllRings - inUse : 0;
            cap = std::clamp(left, kSmallRing, kVideoRing);
        }
        // (A whole file and the read that finds its end.)
        if (fileSize >= 0 && static_cast<uint64_t>(fileSize) + kChunk < cap) cap = static_cast<std::size_t>(fileSize) + kChunk;
        return std::max(cap, 4 * kChunk);
    }
    static int64_t availableMb() {
        int64_t kb = -1;
        if (std::FILE* f = std::fopen("/proc/meminfo", "r")) {
            char line[128];
            long long v = 0;
            while (std::fgets(line, sizeof(line), f)) {
                if (std::sscanf(line, "MemAvailable: %lld", &v) == 1) {
                    kb = v;
                    break;
                }
            }
            std::fclose(f);
        }
        return kb < 0 ? -1 : kb / 1024;
    }
    static std::atomic<std::size_t>& ringsInUse() {
        static std::atomic<std::size_t> n{0};
        return n;
    }

    ReadAhead() = default;
    ~ReadAhead() { shutdown(); }
    ReadAhead(const ReadAhead&) = delete;
    ReadAhead& operator=(const ReadAhead&) = delete;

    // `alreadyCounted`: the caller reported the stream to netplay before opening it (it is closed there by
    // shutdown()). `ringBytes` / `sideBytes`: tests only.
    bool start(std::unique_ptr<RemoteFile> src, bool alreadyCounted = false, bool video = false, std::size_t ringBytes = 0,
               std::size_t sideBytes = kSideRing) {
        std::lock_guard<std::mutex> lk(mutex_);
        source_ = std::move(src);
        fileSize_ = source_->size();
        ringsInUse().fetch_sub(counted_);
        const std::size_t cap = ringBytes ? ringBytes : ringSize(fileSize_, video, ringsInUse().load(), availableMb());
        counted_ = cap;
        ringsInUse().fetch_add(counted_);
        main_.make(cap);
        side_.data.reset();
        side_.cap = sideBytes > 0 && cap >= 4 * sideBytes ? sideBytes : 0;
        side_.reset(0);
        act_ = &main_;
        rate_ = 0.0;
        chunk_ = std::min(kChunk, std::max<std::size_t>(1, (side_.cap ? side_.cap : cap) / 4));
        consumePos_ = 0;
        ++gen_;
        needSeek_ = stop_ = failing_ = false;
        updateCushion();
        if (reported_ && alreadyCounted) netplay::streamClosed();  // (never counted twice)
        if (!reported_) {
            reported_ = true;
            if (!alreadyCounted) netplay::streamOpened();  // (background work gives way until there is a cushion)
        }
        thread_ = std::thread([this] { run(); });
        return true;
    }

    int read(uint8_t* buf, int size) {
        if (size <= 0) return 0;
        std::unique_lock<std::mutex> lk(mutex_);
        if (!stop_ && fill() == 0 && !act_->eof) {
            // An underrun: the video waits for the network (between read-ahead reads too, while a failed read is
            // retried), so it is buffering until data comes.
            netplay::Waiting w;
            dataCv_.wait(lk, [this] { return stop_ || fill() > 0 || act_->eof; });
        }
        if (stop_) return AVERROR_EXIT;
        if (fill() == 0) return AVERROR_EOF;
        netplay::noteRead();
        const std::size_t n = std::min(static_cast<std::size_t>(size), fill());
        act_->copyOut(consumePos_, buf, n);
        consumePos_ += static_cast<int64_t>(n);
        updateCushion();
        spaceCv_.notify_all();
        return static_cast<int>(n);
    }

    int64_t seek(int64_t offset, int whence) {
        if ((whence & ~AVSEEK_FORCE) == AVSEEK_SIZE) return fileSize_;
        std::lock_guard<std::mutex> lk(mutex_);
        const int w = whence & ~AVSEEK_FORCE;
        int64_t target;
        if (w == SEEK_SET) target = offset;
        else if (w == SEEK_CUR) target = consumePos_ + offset;
        else if (w == SEEK_END) target = (fileSize_ >= 0) ? fileSize_ + offset : -1;
        else return -1;
        if (target < 0) return -1;
        if (act_->holds(target)) {
            giveAnotherTry();
        } else if (act_ == &side_ && main_.holds(target)) {
            act_ = &main_;  // back from the index
            ++gen_;
            needSeek_ = true;
            giveAnotherTry();
        } else {
            // Somewhere else. The ring is kept while it is not known whether the reader stays there.
            if (side_.cap > 0 && (act_ == &side_ || main_.high > main_.low)) act_ = &side_;
            if (act_ == &side_ && !side_.data) side_.make(side_.cap);
            act_->reset(target);
            answered_ = false;
            jumpedTo_ = target;
            ++gen_;
            needSeek_ = true;
        }
        consumePos_ = target;
        updateCushion();
        spaceCv_.notify_all();
        dataCv_.notify_all();
        return target;
    }

    // After the read-ahead gave up on a failing read (its end is sticky until a seek): reads again from where the
    // consumer stands.
    void retry() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!act_->eof || fill() > 0 || stop_ || source_ == nullptr) return;
        act_->eof = act_->atEnd = false;
        ++gen_;
        needSeek_ = true;
        updateCushion();
        spaceCv_.notify_all();
    }

    // How long the file plays, once that is known (0: it is not): with its size, its data rate. A cushion is then a
    // playing time instead of a fixed size, so a stream spares the link soon after a jump.
    void setLength(double seconds) {
        std::lock_guard<std::mutex> lk(mutex_);
        rate_ = seconds > 0.0 && fileSize_ > 0 ? std::min(static_cast<double>(fileSize_) / seconds, 1e9) : 0.0;
        updateCushion();
    }

    // Unblocks a consumer stalled in read() so the decode thread can exit; the read-ahead thread is joined later in
    // shutdown().
    void abort() {
        std::lock_guard<std::mutex> lk(mutex_);
        stop_ = true;
        updateCushion();
        dataCv_.notify_all();
        spaceCv_.notify_all();
    }

    void shutdown() {
        abort();
        if (thread_.joinable()) thread_.join();
        source_.reset();
        main_.data.reset();
        side_.data.reset();
        main_.cap = side_.cap = 0;
        main_.reset(0);
        side_.reset(0);
        act_ = &main_;
        consumePos_ = 0;
        ringsInUse().fetch_sub(counted_);
        counted_ = 0;
        if (reported_) {
            reported_ = false;
            netplay::streamClosed();
        }
    }

private:
    // A piece of the file in memory: [low, high), each byte at its offset modulo the size.
    struct Window {
        std::unique_ptr<uint8_t[]> data;
        std::size_t cap = 0;
        int64_t low = 0, high = 0;
        bool eof = false;    // nothing more is read (the file's end, or reading failed for good)
        bool atEnd = false;  // ... because the file ends there

        void make(std::size_t bytes) {
            data.reset(new uint8_t[bytes]);  // (not cleared: its memory is taken as it fills)
            cap = bytes;
            reset(0);
        }
        void reset(int64_t at) {
            low = high = at;
            eof = atEnd = false;
        }
        bool holds(int64_t at) const { return cap > 0 && high > low && at >= low && at <= high; }
        template <class F>
        void parts(int64_t at, std::size_t n, F&& f) const {
            const std::size_t i = static_cast<std::size_t>(at % static_cast<int64_t>(cap)), first = std::min(n, cap - i);
            f(i, std::size_t{0}, first);
            if (n > first) f(std::size_t{0}, first, n - first);
        }
        void copyOut(int64_t at, uint8_t* to, std::size_t n) const {
            parts(at, n, [&](std::size_t i, std::size_t o, std::size_t k) { std::memcpy(to + o, data.get() + i, k); });
        }
        void copyIn(int64_t at, const uint8_t* from, std::size_t n) {
            parts(at, n, [&](std::size_t i, std::size_t o, std::size_t k) { std::memcpy(data.get() + i, from + o, k); });
        }
    };

    std::size_t fill() const { return static_cast<std::size_t>(act_->high - consumePos_); }
    // How much may be read into the window now: the part behind the reader is given up down to what is kept.
    std::size_t room() const {
        const int64_t keep = static_cast<int64_t>(std::min(kKeepBehind, act_->cap / 8));
        const int64_t from = std::max(act_->low, consumePos_ - keep);
        return act_->cap - static_cast<std::size_t>(std::min<int64_t>(act_->high - from, static_cast<int64_t>(act_->cap)));
    }
    // (mutex held) The new place has sent something: only from here on does time say that the reader stays there (a
    // slow link may take seconds for the first piece of an index).
    void answered(const Window* w) {
        if (w != &side_ || answered_) return;
        answered_ = true;
        jumpedAt_ = std::chrono::steady_clock::now();
    }
    // (mutex held) A seek asks again where reading had ended, at the file's end too: the file may have grown.
    void giveAnotherTry() {
        if (!act_->eof) return;
        act_->eof = act_->atEnd = false;
        ++gen_;
        needSeek_ = true;
    }

    // (mutex held) What a full cushion is for this stream.
    std::size_t enough() const {
        std::size_t n = std::min(kCushion, main_.cap / 8 * 5);
        if (rate_ > 0.0) n = std::min(n, std::max(kMinCushion, static_cast<std::size_t>(rate_ * kCushionSec)));
        return n;
    }
    // (mutex held) Tells netplay whether this stream can spare the network for a moment: enough read ahead, or the
    // rest of the file; kept until a quarter of that is gone. Never at a place it may only be looking something up.
    void updateCushion() {
        const std::size_t full = enough();
        const bool on = reported_ && !stop_ && !failing_ && act_ == &main_ &&
                        ((act_->eof && act_->atEnd) || (!act_->eof && fill() >= (cushioned_ ? full / 4 * 3 : full)));
        setCushion(on);
    }
    void setCushion(bool on) {
        if (on == cushioned_) return;
        cushioned_ = on;
        if (on) netplay::cushionOn();
        else netplay::cushionOff();
    }

    // (read-ahead thread, mutex held) The reader stayed at the new place: that part becomes the ring.
    void settle() {
        main_.reset(side_.low);
        side_.parts(side_.low, static_cast<std::size_t>(side_.high - side_.low), [&](std::size_t i, std::size_t o, std::size_t k) {
            main_.copyIn(side_.low + static_cast<int64_t>(o), side_.data.get() + i, k);
        });
        main_.high = side_.high;
        main_.eof = side_.eof;
        main_.atEnd = side_.atEnd;
        act_ = &main_;
        side_.reset(0);
        updateCushion();
    }

    void run() {
        std::unique_ptr<uint8_t[]> chunk(new uint8_t[chunk_]);
        int readErrors = 0;  // failed reads in a row at one place
        uint64_t errorGen = 0;
        std::unique_lock<std::mutex> lk(mutex_);
        for (;;) {
            if (stop_) return;
            if (act_ == &side_) {
                const auto stays = jumpedAt_ + std::chrono::milliseconds(kStayMs);
                if (consumePos_ - jumpedTo_ >= static_cast<int64_t>(std::min(kStayBytes, side_.cap / 4)) ||
                    (answered_ && std::chrono::steady_clock::now() >= stays)) {
                    settle();
                } else if (side_.eof || room() < chunk_) {
                    spaceCv_.wait_until(lk, stays);
                    continue;
                }
            }
            if (act_->eof || room() < chunk_) {
                spaceCv_.wait(lk);
                continue;
            }
            if (act_ == &main_ && fill() >= std::min(kFastFill, enough()) && !paced_) {
                // Enough for the moment: the rest comes with short breaks, for the link, the server and the SMB lock (a
                // thumbnail waiting for it gets no turn from a reader that takes it again at once).
                paced_ = true;
                spaceCv_.wait_for(lk, std::chrono::milliseconds(4));
                continue;
            }
            paced_ = false;
            Window* const w = act_;
            const uint64_t gen = gen_;
            const int64_t pos = w->high;
            const bool doSeek = needSeek_;
            const int64_t most = static_cast<int64_t>(enough() / 4);  // (one request never takes long next to the cushion)
            needSeek_ = false;
            if (errorGen != gen) readErrors = 0;
            lk.unlock();
            int n;
            {
                netplay::Waiting busy;  // until it is back, however long it takes (or waits for the SMB lock)
                if (doSeek) source_->seek(pos);  // (a WebDAV / SFTP seek may go to the server)
                source_->limitRequest(most);
                n = source_->read(chunk.get(), static_cast<int>(chunk_));
            }
            lk.lock();
            if (stop_) return;
            if (gen != gen_) {  // a seek superseded this read
                needSeek_ = true;
                continue;
            }
            if (n <= 0) {
                // A failed or short read before the file's known end (a dropped connection, a busy server) is not
                // its end: wait and read the same place again a few times (about 6 s in all) before the reader is
                // told the file ends here.
                const bool midFile = fileSize_ < 0 ? n < 0 : pos < fileSize_;
                needSeek_ = true;  // (a failed read left the file's position unknown)
                if (midFile && readErrors < 5) {
                    errorGen = gen;
                    ++readErrors;
                    failing_ = true;  // (the server is in trouble: nothing more on its plate)
                    updateCushion();
                    spaceCv_.wait_for(lk, std::chrono::milliseconds(100 << readErrors), [&] { return stop_ || gen != gen_; });
                    continue;
                }
                w->eof = true;
                w->atEnd = !midFile;
                answered(w);
                updateCushion();
                dataCv_.notify_all();
                continue;
            }
            readErrors = 0;
            failing_ = false;
            if (w->high + n - std::min(consumePos_, w->high) > static_cast<int64_t>(w->cap)) {
                needSeek_ = true;  // the reader went back meanwhile: this would write over what it reads next
                continue;
            }
            w->copyIn(pos, chunk.get(), static_cast<std::size_t>(n));
            w->high += n;
            answered(w);
            w->low = std::max(w->low, w->high - static_cast<int64_t>(w->cap));
            updateCushion();
            dataCv_.notify_all();
        }
    }

    std::unique_ptr<RemoteFile> source_;
    int64_t fileSize_ = -1;
    std::mutex mutex_;
    std::condition_variable dataCv_;   // data available / end / stop
    std::condition_variable spaceCv_;  // room / seek / stop
    std::thread thread_;
    Window main_, side_;
    Window* act_ = &main_;       // where the reader is
    int64_t consumePos_ = 0;     // the reader's next byte (within act_, or at its end)
    uint64_t gen_ = 0;           // counts every change of where the next network read goes
    bool needSeek_ = false;      // the remote file does not stand at act_->high
    bool stop_ = false;
    bool paced_ = false;
    bool reported_ = false;      // counted in netplay (start .. shutdown)
    bool cushioned_ = false;     // told netplay so
    bool failing_ = false;       // the last network read failed
    double rate_ = 0.0;          // bytes a second it plays at (0: not known)
    std::size_t chunk_ = kChunk;
    std::size_t counted_ = 0;    // of ringsInUse()
    int64_t jumpedTo_ = 0;
    bool answered_ = false;      // the side window has got something (or its end) since the jump: at jumpedAt_
    std::chrono::steady_clock::time_point jumpedAt_;
};

}  // namespace pixelvr
