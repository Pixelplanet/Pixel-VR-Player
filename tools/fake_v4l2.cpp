// A stand-in for the hardware video decoder (a stateful V4L2 mem2mem decoder like qcom_iris), so the
// engine's hardware paths and the ways a driver can stop answering are tested without a headset.
// Loaded into a test tool with LD_PRELOAD: /dev/video0 then exists for that process alone. Pictures are
// real (decoded by libavcodec's software decoder), so frame_step_test --hw --checksum compares them.
//
//   LD_PRELOAD=<build>/lib/libfake_v4l2.so frame_step_test clip.mp4 8 8 --hw --checksum
//
// H.264 / HEVC, 8-bit 4:2:0, width a multiple of 64 and height a multiple of 16. MMAP and DMABUF export.
//
// FAKE_V4L2_FAULTS="<session>:<fault>[@<packets>],..." (sessions count from 1, "*" = every session,
// "%7" = every 7th; the first match counts):
//   deaf    takes the packets but never finishes one (from packet <packets> on): no event, no picture,
//           no free input buffer. A poll() without a timeout never returns.
//   silent  finishes every packet but gives no picture before the second IDR it is sent
//   once    as silent, but only until the next *different* IDR (the first one sent again stays ignored)
//   mute    finishes every packet and never gives a picture
//   nodrain a drain (V4L2_DEC_CMD_STOP) never ends
//   stall   only slow: the packet <packets> after each IDR takes 350 ms (FAKE_V4L2_STALL_MS). The input
//           queue is full meanwhile, and with the bounded wait (third_party/ffmpeg/wait-8.0.patch) avcodec_send_packet says EAGAIN
// FAKE_V4L2_LATENCY_MS=N: every picture comes out N ms after its packet, as from a real decoder (else at once), so
// the engine finds the last few still inside.
// FAKE_UDMABUF=1: /dev/udmabuf too, where the kernel has none: a "dma-buf" is then the memfd it was asked for, which
// can be mapped and is all mesa's software Vulkan (lavapipe) needs to export and import memory.
// FAKE_V4L2_LOG=1: a line per session on stderr, with the time since the last one was closed / opened.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}

namespace {

using Clock = std::chrono::steady_clock;

template <typename F>
F next(const char* name) {
    return reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
}
int realOpen(const char* path, int flags, mode_t mode) {
    static const auto f = next<int (*)(const char*, int, ...)>("open");
    return f(path, flags, mode);
}
int realClose(int fd) {
    static const auto f = next<int (*)(int)>("close");
    return f(fd);
}
int realIoctl(int fd, unsigned long req, void* arg) {
    static const auto f = next<int (*)(int, unsigned long, ...)>("ioctl");
    return f(fd, req, arg);
}
int realPoll(pollfd* fds, nfds_t n, int timeout) {
    static const auto f = next<int (*)(pollfd*, nfds_t, int)>("poll");
    return f(fds, n, timeout);
}
void* realMmap(void* a, size_t len, int prot, int flags, int fd, off_t off) {
    static const auto f = next<void* (*)(void*, size_t, int, int, int, off_t)>("mmap");
    return f(a, len, prot, flags, fd, off);
}
DIR* realOpendir(const char* path) {
    static const auto f = next<DIR* (*)(const char*)>("opendir");
    return f(path);
}

constexpr unsigned kMinCapture = 4;
constexpr size_t kInputSize = 4u << 20;
constexpr size_t kReadyMax = 4;  // decoded pictures waiting for a capture buffer before input stops

enum class Fault { None, Deaf, Silent, Once, Mute, NoDrain, Stall };
struct FaultSpec {
    Fault fault = Fault::None;
    int after = 0;
};

FaultSpec faultFor(int session) {
    const char* env = std::getenv("FAKE_V4L2_FAULTS");
    std::string all = env != nullptr ? env : "";
    size_t pos = 0;
    while (pos < all.size()) {
        const size_t comma = std::min(all.find(',', pos), all.size());
        const std::string one = all.substr(pos, comma - pos);
        pos = comma + 1;
        const size_t colon = one.find(':');
        if (colon == std::string::npos) continue;
        const std::string who = one.substr(0, colon);
        std::string what = one.substr(colon + 1);
        const bool mine = who == "*" || (who[0] == '%' ? session % std::max(1, std::atoi(who.c_str() + 1)) == 0
                                                       : std::atoi(who.c_str()) == session);
        if (!mine) continue;
        FaultSpec s;
        if (const size_t at = what.find('@'); at != std::string::npos) {
            s.after = std::atoi(what.c_str() + at + 1);
            what.resize(at);
        }
        s.fault = what == "deaf" ? Fault::Deaf : what == "silent" ? Fault::Silent : what == "once" ? Fault::Once
                : what == "mute" ? Fault::Mute : what == "nodrain" ? Fault::NoDrain : what == "stall" ? Fault::Stall : Fault::None;
        return s;
    }
    return {};
}
int stallMs() {
    static const char* env = std::getenv("FAKE_V4L2_STALL_MS");
    static const int ms = env != nullptr ? std::max(1, std::atoi(env)) : 350;
    return ms;
}
std::chrono::milliseconds latency() {
    static const char* env = std::getenv("FAKE_V4L2_LATENCY_MS");
    static const int ms = env != nullptr ? std::max(0, std::atoi(env)) : 0;
    return std::chrono::milliseconds(ms);
}
bool logging() {
    static const bool on = std::getenv("FAKE_V4L2_LOG") != nullptr;
    return on;
}
std::mutex gSessionMutex;
int gSessions = 0;
Clock::time_point gLastOpen{};
int gLive = 0;

struct Buffer {
    int fd = -1;
    uint8_t* ptr = nullptr;
    size_t size = 0;
    bool queued = false;  // with the driver, finished or not
    size_t used = 0;
    timeval time{};
    uint32_t flags = 0;
};

struct Queue {
    std::vector<Buffer> buffers;
    std::deque<unsigned> pending;  // queued, not finished
    std::deque<unsigned> done;     // finished, not dequeued
    bool streaming = false;

    bool queued() const { return !pending.empty() || !done.empty(); }
    void release() {
        for (Buffer& b : buffers) {
            if (b.ptr != nullptr) munmap(b.ptr, b.size);
            if (b.fd >= 0) realClose(b.fd);
        }
        buffers.clear();
        pending.clear();
        done.clear();
    }
    bool allocate(unsigned count, size_t size) {
        release();
        for (unsigned i = 0; i < count; ++i) {
            Buffer b;
            b.fd = memfd_create("fake-v4l2", MFD_CLOEXEC);
            b.size = size;
            if (b.fd < 0 || ftruncate(b.fd, static_cast<off_t>(size)) != 0) return false;
            void* p = realMmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, b.fd, 0);
            if (p == MAP_FAILED) return false;
            b.ptr = static_cast<uint8_t*>(p);
            buffers.push_back(b);
        }
        return true;
    }
    void stop() {
        streaming = false;
        pending.clear();
        done.clear();
        for (Buffer& b : buffers) b.queued = false;
    }
};

class Device {
public:
    ~Device() {
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        for (AVFrame* f : ready_) av_frame_free(&f);
        avcodec_free_context(&dec_);
        in_.release();
        out_.release();
        if (session_ > 0) {
            std::lock_guard<std::mutex> lk(gSessionMutex);
            --gLive;
            if (logging()) std::fprintf(stderr, "fake_v4l2: session %d closed after %d packets, %d pictures\n", session_, taken_, given_);
        }
    }

    int ioctl(unsigned long req, void* arg) {
        std::lock_guard<std::mutex> lk(m_);
        const int rc = handle(static_cast<unsigned int>(req), arg);
        cv_.notify_all();
        if (rc != 0) {
            errno = rc;
            return -1;
        }
        return 0;
    }

    int poll(pollfd& p, int timeoutMs) {
        std::unique_lock<std::mutex> lk(m_);
        const auto until = Clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
        for (;;) {
            // (As v4l2_m2m_poll: POLLERR when neither queue could ever finish a buffer.)
            short r = 0;
            if (!events_.empty()) r |= POLLPRI;
            if (!(in_.streaming && in_.queued()) && !(out_.streaming && out_.queued())) {
                r |= POLLERR;
            } else {
                if (!in_.done.empty()) r |= POLLOUT | POLLWRNORM;
                if (!out_.done.empty()) r |= POLLIN | POLLRDNORM;
            }
            r = static_cast<short>(r & (p.events | POLLERR));
            if (r != 0 || timeoutMs == 0) {
                p.revents = r;
                return r != 0 ? 1 : 0;
            }
            if (timeoutMs < 0) {
                cv_.wait(lk);
            } else if (cv_.wait_until(lk, until) == std::cv_status::timeout) {
                p.revents = 0;
                return 0;
            }
        }
    }

    void* map(void* a, size_t len, int prot, int flags, off_t off) {
        std::lock_guard<std::mutex> lk(m_);
        const bool capture = (off & kCaptureBase) != 0;
        const size_t i = static_cast<size_t>((off & ~kCaptureBase) >> 12);
        Queue& q = capture ? out_ : in_;
        if (i >= q.buffers.size() || len > q.buffers[i].size) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        return realMmap(a, len, prot, flags, q.buffers[i].fd, 0);
    }

private:
    static constexpr off_t kCaptureBase = off_t{1} << 30;

    // in_ = the V4L2 OUTPUT queue (packets), out_ = CAPTURE (pictures).
    Queue& queue(uint32_t type) { return V4L2_TYPE_IS_OUTPUT(type) ? in_ : out_; }
    static bool typeOk(uint32_t t) { return t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || t == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; }
    size_t pictureSize() const { return static_cast<size_t>(width_) * height_ * 3 / 2; }

    void fillFormat(v4l2_format& f) const {
        v4l2_pix_format_mplane& p = f.fmt.pix_mp;
        p.num_planes = 1;
        p.field = V4L2_FIELD_NONE;
        p.width = width_;
        p.height = height_;
        if (V4L2_TYPE_IS_OUTPUT(f.type)) {
            p.pixelformat = coded_;
            p.plane_fmt[0].sizeimage = kInputSize;
            p.plane_fmt[0].bytesperline = 0;
        } else {
            p.pixelformat = V4L2_PIX_FMT_NV12;
            p.plane_fmt[0].bytesperline = width_;
            p.plane_fmt[0].sizeimage = static_cast<uint32_t>(pictureSize());
        }
    }

    int handle(unsigned int req, void* arg) {
        switch (req) {
            case VIDIOC_QUERYCAP: {
                auto& c = *static_cast<v4l2_capability*>(arg);
                std::memset(&c, 0, sizeof(c));
                std::snprintf(reinterpret_cast<char*>(c.driver), sizeof(c.driver), "fake_v4l2");
                std::snprintf(reinterpret_cast<char*>(c.card), sizeof(c.card), "fake decoder");
                c.device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
                c.capabilities = c.device_caps | V4L2_CAP_DEVICE_CAPS;
                return 0;
            }
            case VIDIOC_ENUM_FMT: {
                auto& f = *static_cast<v4l2_fmtdesc*>(arg);
                if (!typeOk(f.type)) return EINVAL;
                if (V4L2_TYPE_IS_OUTPUT(f.type)) {
                    if (f.index > 1) return EINVAL;
                    f.pixelformat = f.index == 0 ? V4L2_PIX_FMT_H264 : V4L2_PIX_FMT_HEVC;
                } else {
                    if (f.index > 0) return EINVAL;
                    f.pixelformat = V4L2_PIX_FMT_NV12;
                }
                return 0;
            }
            case VIDIOC_TRY_FMT:
            case VIDIOC_S_FMT: {
                auto& f = *static_cast<v4l2_format*>(arg);
                if (!typeOk(f.type)) return EINVAL;
                if (V4L2_TYPE_IS_OUTPUT(f.type)) {
                    const uint32_t c = f.fmt.pix_mp.pixelformat;
                    if (c != V4L2_PIX_FMT_H264 && c != V4L2_PIX_FMT_HEVC) return EINVAL;
                    coded_ = c;
                } else if (f.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12) {
                    return EINVAL;
                }
                if (f.fmt.pix_mp.width > 0 && !decodedSize_) {
                    width_ = f.fmt.pix_mp.width;
                    height_ = f.fmt.pix_mp.height;
                }
                fillFormat(f);
                return 0;
            }
            case VIDIOC_G_FMT: {
                auto& f = *static_cast<v4l2_format*>(arg);
                if (!typeOk(f.type)) return EINVAL;
                fillFormat(f);
                return 0;
            }
            case VIDIOC_G_SELECTION: {
                auto& s = *static_cast<v4l2_selection*>(arg);
                s.r = {0, 0, width_, height_};
                return 0;
            }
            case VIDIOC_SUBSCRIBE_EVENT: return 0;
            case VIDIOC_DQEVENT: {
                if (events_.empty()) return ENOENT;
                *static_cast<v4l2_event*>(arg) = events_.front();
                events_.pop_front();
                return 0;
            }
            case VIDIOC_G_CTRL: {
                auto& c = *static_cast<v4l2_control*>(arg);
                if (c.id != V4L2_CID_MIN_BUFFERS_FOR_CAPTURE) return EINVAL;
                c.value = kMinCapture;
                return 0;
            }
            case VIDIOC_REQBUFS: {
                auto& r = *static_cast<v4l2_requestbuffers*>(arg);
                if (!typeOk(r.type)) return EINVAL;
                Queue& q = queue(r.type);
                if (q.streaming) return EBUSY;
                if (r.count == 0) {
                    q.release();
                    return 0;
                }
                const bool input = V4L2_TYPE_IS_OUTPUT(r.type);
                r.count = std::clamp(r.count, input ? 1u : kMinCapture, 32u);
                if (!q.allocate(r.count, input ? kInputSize : pictureSize())) return ENOMEM;
                if (input && session_ == 0) startSession();
                return 0;
            }
            case VIDIOC_QUERYBUF: {
                auto& b = *static_cast<v4l2_buffer*>(arg);
                if (!typeOk(b.type) || b.index >= queue(b.type).buffers.size() || b.m.planes == nullptr || b.length < 1) return EINVAL;
                b.length = 1;
                b.m.planes[0].length = static_cast<uint32_t>(queue(b.type).buffers[b.index].size);
                b.m.planes[0].m.mem_offset = static_cast<uint32_t>((static_cast<off_t>(b.index) << 12) |
                                                                    (V4L2_TYPE_IS_OUTPUT(b.type) ? 0 : kCaptureBase));
                return 0;
            }
            case VIDIOC_EXPBUF: {
                auto& e = *static_cast<v4l2_exportbuffer*>(arg);
                if (!typeOk(e.type) || e.index >= queue(e.type).buffers.size()) return EINVAL;
                e.fd = fcntl(queue(e.type).buffers[e.index].fd, F_DUPFD_CLOEXEC, 0);
                return e.fd < 0 ? errno : 0;
            }
            case VIDIOC_QBUF: {
                auto& b = *static_cast<v4l2_buffer*>(arg);
                if (!typeOk(b.type) || b.index >= queue(b.type).buffers.size() || b.m.planes == nullptr) return EINVAL;
                Queue& q = queue(b.type);
                Buffer& buf = q.buffers[b.index];
                if (buf.queued) return EINVAL;
                buf.queued = true;
                buf.used = b.m.planes[0].bytesused;
                buf.time = b.timestamp;
                q.pending.push_back(b.index);
                return 0;
            }
            case VIDIOC_DQBUF: {
                auto& b = *static_cast<v4l2_buffer*>(arg);
                if (!typeOk(b.type) || b.m.planes == nullptr) return EINVAL;
                Queue& q = queue(b.type);
                if (!q.streaming) return EINVAL;
                if (q.done.empty()) return EAGAIN;
                b.index = q.done.front();
                q.done.pop_front();
                Buffer& buf = q.buffers[b.index];
                buf.queued = false;
                b.flags = buf.flags;
                b.timestamp = buf.time;
                b.length = 1;
                b.memory = V4L2_MEMORY_MMAP;
                b.m.planes[0].bytesused = static_cast<uint32_t>(buf.used);
                b.m.planes[0].length = static_cast<uint32_t>(buf.size);
                b.m.planes[0].data_offset = 0;
                return 0;
            }
            case VIDIOC_STREAMON:
            case VIDIOC_STREAMOFF: {
                const auto type = static_cast<uint32_t>(*static_cast<int*>(arg));
                if (!typeOk(type)) return EINVAL;
                if (req == VIDIOC_STREAMON) queue(type).streaming = true;
                else queue(type).stop();
                return 0;
            }
            case VIDIOC_DECODER_CMD: {
                const auto& c = *static_cast<v4l2_decoder_cmd*>(arg);
                if (c.cmd == V4L2_DEC_CMD_STOP) stopAsked_ = true;
                return 0;
            }
            default: return req == VIDIOC_S_SELECTION ? EINVAL : ENOTTY;
        }
    }

    void startSession() {
        {
            std::lock_guard<std::mutex> lk(gSessionMutex);
            session_ = ++gSessions;
            ++gLive;
            const auto now = Clock::now();
            fault_ = faultFor(session_);
            if (logging()) {
                std::fprintf(stderr, "fake_v4l2: session %d opened, %lld ms after the last, %d open%s\n", session_,
                             session_ > 1 ? static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now - gLastOpen).count()) : -1LL,
                             gLive, fault_.fault == Fault::None ? "" : " (with a fault)");
            }
            gLastOpen = now;
        }
        const AVCodec* c = avcodec_find_decoder_by_name(coded_ == V4L2_PIX_FMT_HEVC ? "hevc" : "h264");
        dec_ = c != nullptr ? avcodec_alloc_context3(c) : nullptr;
        if (dec_ != nullptr) {
            dec_->thread_count = 1;
            dec_->pkt_timebase = AVRational{1, 1000000};
            if (avcodec_open2(dec_, c, nullptr) < 0) avcodec_free_context(&dec_);
        }
        worker_ = std::thread([this] { work(); });
    }

    // An IDR / IRAP picture in an Annex B packet, with a number to tell two of them apart.
    bool isIdr(const uint8_t* p, size_t n, uint64_t& id) const {
        for (size_t i = 0; i + 4 < n; ++i) {
            if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) continue;
            const int type = coded_ == V4L2_PIX_FMT_HEVC ? (p[i + 3] >> 1) & 0x3f : p[i + 3] & 0x1f;
            if (coded_ == V4L2_PIX_FMT_HEVC ? (type >= 16 && type <= 21) : type == 5) {
                id = 1469598103934665603ull;
                for (size_t k = i; k < std::min(n, i + 4096); ++k) id = (id ^ p[k]) * 1099511628211ull;
                return true;
            }
        }
        return false;
    }

    // One packet through the software decoder (without the lock: it takes its time).
    void decode(const std::vector<uint8_t>* bytes, int64_t pts, std::vector<AVFrame*>& got) {
        if (dec_ == nullptr) return;
        AVPacket* pkt = nullptr;
        if (bytes != nullptr) {
            pkt = av_packet_alloc();
            if (av_new_packet(pkt, static_cast<int>(bytes->size())) < 0) return;
            std::memcpy(pkt->data, bytes->data(), bytes->size());
            pkt->pts = pts;
            // HEVC, an end-of-sequence unit first and a CRA behind it: a new sequence, and what was not given out
            // yet is discarded (H.265 C.5.2.2). libavcodec keeps the old pictures as references there and then
            // refuses the new ones with the same numbers, so it is emptied by hand.
            const uint8_t* b = bytes->data();
            if (coded_ == V4L2_PIX_FMT_HEVC && bytes->size() > 5 && b[0] == 0 && b[1] == 0 &&
                ((b[2] == 1 && (b[3] >> 1) == 36) || (b[2] == 0 && b[3] == 1 && (b[4] >> 1) == 36))) {
                avcodec_flush_buffers(dec_);
            }
        }
        avcodec_send_packet(dec_, pkt);
        av_packet_free(&pkt);
        for (;;) {
            AVFrame* f = av_frame_alloc();
            if (avcodec_receive_frame(dec_, f) != 0) {
                av_frame_free(&f);
                return;
            }
            got.push_back(f);
        }
    }

    void announceSize(const AVFrame& f) {
        if (decodedSize_) return;
        decodedSize_ = true;
        width_ = static_cast<uint32_t>(f.width);
        height_ = static_cast<uint32_t>(f.height);
        v4l2_event e{};
        e.type = V4L2_EVENT_SOURCE_CHANGE;
        e.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION;
        events_.push_back(e);
    }

    void work() {
        std::unique_lock<std::mutex> lk(m_);
        while (!stop_) {
            bool moved = false;
            const auto now = Clock::now();
            // Pictures out.
            while (!ready_.empty() && out_.streaming && !out_.pending.empty() && due_.front() <= now) {
                AVFrame* f = ready_.front();
                Buffer& b = out_.buffers[out_.pending.front()];
                const size_t w = width_, h = height_;
                if (b.size < pictureSize() || static_cast<uint32_t>(f->width) != width_ || static_cast<uint32_t>(f->height) != height_) break;
                for (size_t y = 0; y < h; ++y) std::memcpy(b.ptr + y * w, f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0], w);
                for (size_t y = 0; y < h / 2; ++y) {
                    uint8_t* d = b.ptr + (h + y) * w;
                    const uint8_t* u = f->data[1] + static_cast<ptrdiff_t>(y) * f->linesize[1];
                    const uint8_t* v = f->data[2] + static_cast<ptrdiff_t>(y) * f->linesize[2];
                    for (size_t x = 0; x < w / 2; ++x) {
                        d[2 * x] = u[x];
                        d[2 * x + 1] = v[x];
                    }
                }
                b.used = pictureSize();
                b.time.tv_sec = f->pts / 1000000;
                b.time.tv_usec = f->pts % 1000000;
                b.flags = (f->flags & AV_FRAME_FLAG_KEY) != 0 ? V4L2_BUF_FLAG_KEYFRAME : 0;
                finish(out_);
                ready_.pop_front();
                due_.pop_front();
                av_frame_free(&f);
                ++given_;
                moved = true;
            }
            // The end of a drain: an empty buffer marked as the last.
            if (stopAsked_ && in_.pending.empty() && fault_.fault != Fault::NoDrain) {
                if (!flushed_) {
                    flushed_ = true;
                    std::vector<AVFrame*> got;
                    decode(nullptr, 0, got);
                    if (!got.empty()) announceSize(*got.front());
                    ready_.insert(ready_.end(), got.begin(), got.end());
                    due_.resize(ready_.size(), Clock::now() + latency());
                    moved = true;
                } else if (ready_.empty() && !ended_ && out_.streaming && !out_.pending.empty()) {
                    Buffer& b = out_.buffers[out_.pending.front()];
                    b.used = 0;
                    b.flags = V4L2_BUF_FLAG_LAST;
                    finish(out_);
                    ended_ = true;
                    moved = true;
                }
            }
            // One packet in.
            const bool deaf = fault_.fault == Fault::Deaf && taken_ >= fault_.after;
            if (in_.streaming && !in_.pending.empty() && ready_.size() < kReadyMax && !deaf) {
                Buffer& b = in_.buffers[in_.pending.front()];
                const std::vector<uint8_t> bytes(b.ptr, b.ptr + std::min(b.used, b.size));
                const int64_t pts = static_cast<int64_t>(b.time.tv_sec) * 1000000 + b.time.tv_usec;
                ++taken_;
                uint64_t id = 0;
                if (isIdr(bytes.data(), bytes.size(), id)) {
                    ++idrs_;
                    sinceIdr_ = 0;
                    if (idrs_ == 1) firstIdr_ = id;
                    else if (id != firstIdr_) otherIdr_ = true;
                }
                const bool drop = fault_.fault == Fault::Mute || (fault_.fault == Fault::Silent && idrs_ < 2) ||
                                  (fault_.fault == Fault::Once && !otherIdr_);
                const bool stall = fault_.fault == Fault::Stall && sinceIdr_++ == fault_.after;
                std::vector<AVFrame*> got;
                if (!drop) {
                    lk.unlock();
                    if (stall) std::this_thread::sleep_for(std::chrono::milliseconds(stallMs()));
                    decode(&bytes, pts, got);
                    lk.lock();
                    if (stop_ || !in_.streaming || in_.pending.empty()) {
                        for (AVFrame* f : got) av_frame_free(&f);
                        continue;
                    }
                }
                if (!got.empty()) announceSize(*got.front());
                ready_.insert(ready_.end(), got.begin(), got.end());
                due_.resize(ready_.size(), Clock::now() + latency());
                in_.buffers[in_.pending.front()].flags = 0;
                finish(in_);
                moved = true;
            }
            if (moved) continue;
            if (!due_.empty() && due_.front() > now) cv_.wait_until(lk, due_.front());
            else cv_.wait(lk);
        }
    }

    void finish(Queue& q) {
        q.done.push_back(q.pending.front());
        q.pending.pop_front();
        cv_.notify_all();
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::thread worker_;
    Queue in_, out_;
    std::deque<v4l2_event> events_;
    std::deque<AVFrame*> ready_;
    std::deque<Clock::time_point> due_;  // when each of them may come out
    AVCodecContext* dec_ = nullptr;
    FaultSpec fault_;
    uint32_t coded_ = V4L2_PIX_FMT_H264;
    uint32_t width_ = 640, height_ = 352;
    bool decodedSize_ = false;
    bool stop_ = false, stopAsked_ = false, flushed_ = false, ended_ = false;
    int session_ = 0, taken_ = 0, given_ = 0, idrs_ = 0, sinceIdr_ = 0;
    uint64_t firstIdr_ = 0;
    bool otherIdr_ = false;
};

std::mutex gDevMutex;
std::map<int, std::shared_ptr<Device>>& devices() {
    static auto* d = new std::map<int, std::shared_ptr<Device>>;  // (never destroyed: used until exit)
    return *d;
}
std::shared_ptr<Device> deviceOf(int fd) {
    std::lock_guard<std::mutex> lk(gDevMutex);
    const auto it = devices().find(fd);
    return it != devices().end() ? it->second : nullptr;
}
// (FAKE_UDMABUF: the handles of /dev/udmabuf, under gDevMutex.)
std::set<int>& udmabufs() {
    static auto* s = new std::set<int>;
    return *s;
}

int openAny(const char* path, int flags, mode_t mode) {
    if (path != nullptr && std::strcmp(path, "/dev/udmabuf") == 0 && std::getenv("FAKE_UDMABUF") != nullptr) {
        const int fd = realOpen("/dev/null", O_RDWR | O_CLOEXEC, 0);
        std::lock_guard<std::mutex> lk(gDevMutex);
        if (fd >= 0) udmabufs().insert(fd);
        return fd;
    }
    if (path == nullptr || std::strcmp(path, "/dev/video0") != 0) return realOpen(path, flags, mode);
    const int fd = realOpen("/dev/null", O_RDWR | O_CLOEXEC, 0);
    if (fd >= 0) {
        std::lock_guard<std::mutex> lk(gDevMutex);
        devices()[fd] = std::make_shared<Device>();
    }
    return fd;
}
bool needsMode(int flags) { return (flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE; }

}  // namespace

// The libc functions this library stands in for, under names of its own (the headers declare the real ones
// with attributes a second definition would have to repeat).
#define FAKE_LIBC(name) __asm__(name) __attribute__((visibility("default")))
extern "C" {
int fakeOpen(const char*, int, ...) FAKE_LIBC("open");
int fakeOpen64(const char*, int, ...) FAKE_LIBC("open64");
int fakeOpen2(const char*, int) FAKE_LIBC("__open_2");
int fakeOpen642(const char*, int) FAKE_LIBC("__open64_2");
int fakeClose(int) FAKE_LIBC("close");
int fakeIoctl(int, unsigned long, ...) FAKE_LIBC("ioctl");
int fakePoll(pollfd*, nfds_t, int) FAKE_LIBC("poll");
int fakePollChk(pollfd*, nfds_t, int, size_t) FAKE_LIBC("__poll_chk");
void* fakeMmap(void*, size_t, int, int, int, off_t) FAKE_LIBC("mmap");
void* fakeMmap64(void*, size_t, int, int, int, off_t) FAKE_LIBC("mmap64");
DIR* fakeOpendir(const char*) FAKE_LIBC("opendir");

int fakeOpen(const char* path, int flags, ...) {
    mode_t mode = 0;
    if (needsMode(flags)) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    return openAny(path, flags, mode);
}
int fakeOpen64(const char* path, int flags, ...) {
    mode_t mode = 0;
    if (needsMode(flags)) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    return openAny(path, flags | O_LARGEFILE, mode);
}
int fakeOpen2(const char* path, int flags) { return openAny(path, flags, 0); }
int fakeOpen642(const char* path, int flags) { return openAny(path, flags | O_LARGEFILE, 0); }

int fakeClose(int fd) {
    std::shared_ptr<Device> gone;
    {
        std::lock_guard<std::mutex> lk(gDevMutex);
        udmabufs().erase(fd);
        const auto it = devices().find(fd);
        if (it != devices().end()) {
            gone = std::move(it->second);
            devices().erase(it);
        }
    }
    gone.reset();  // (joins its worker)
    return realClose(fd);
}

int fakeIoctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (const auto d = deviceOf(fd)) return d->ioctl(req, arg);
    if (req == UDMABUF_CREATE) {
        std::lock_guard<std::mutex> lk(gDevMutex);
        if (udmabufs().count(fd) != 0) return fcntl(static_cast<int>(static_cast<udmabuf_create*>(arg)->memfd), F_DUPFD_CLOEXEC, 0);
    }
    return realIoctl(fd, req, arg);
}

int fakePoll(pollfd* fds, nfds_t n, int timeout) {
    if (n == 1 && fds != nullptr) {
        if (const auto d = deviceOf(fds[0].fd)) return d->poll(fds[0], timeout);
    }
    return realPoll(fds, n, timeout);
}
int fakePollChk(pollfd* fds, nfds_t n, int timeout, size_t) { return fakePoll(fds, n, timeout); }

void* fakeMmap(void* a, size_t len, int prot, int flags, int fd, off_t off) {
    if (fd >= 0) {
        if (const auto d = deviceOf(fd)) return d->map(a, len, prot, flags, off);
    }
    return realMmap(a, len, prot, flags, fd, off);
}
void* fakeMmap64(void* a, size_t len, int prot, int flags, int fd, off_t off) {
    return fakeMmap(a, len, prot, flags, fd, off);
}

// FFmpeg looks for "video*" in /dev: a directory of our own with just that name in it.
DIR* fakeOpendir(const char* path) {
    if (path == nullptr || std::strcmp(path, "/dev") != 0) return realOpendir(path);
    struct Dir {
        std::string path;
        Dir() {
            char tmpl[] = "/tmp/fake_v4l2.XXXXXX";
            const char* d = mkdtemp(tmpl);
            if (d == nullptr) return;
            path = d;
            const int fd = realOpen((path + "/video0").c_str(), O_CREAT | O_WRONLY, 0600);
            if (fd >= 0) realClose(fd);
        }
        ~Dir() {
            if (path.empty()) return;
            unlink((path + "/video0").c_str());
            rmdir(path.c_str());
        }
    };
    static const Dir dir;
    return dir.path.empty() ? realOpendir(path) : realOpendir(dir.path.c_str());
}
}  // extern "C"
