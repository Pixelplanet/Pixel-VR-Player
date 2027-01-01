#include "media/media_engine.hpp"

#include "media/vault_avio.hpp"
#include "media/cover_art.hpp"
#include "media/decoder_policy.hpp"
#include "media/file_clock.hpp"
#include "media/folder_cover.hpp"
#include "media/folder_scan.hpp"
#include "media/dmabuf_copy.hpp"
#include "media/frame_step.hpp"
#include "media/deinterlace.hpp"
#include "media/hdr_tags.hpp"
#include "media/h264_sps.hpp"
#include "media/keyframe_feed.hpp"
#include "media/lyrics.hpp"
#include "media/read_ahead.hpp"
#include "media/side_media_source.hpp"
#include "media/step_stock.hpp"
#include "media/step_window.hpp"
#include "media/subtitle_text.hpp"

#include "util/edit_fs.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"
#include "util/smb_lock.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <thread>
#include <csignal>
#include <cstdarg>
#include <unistd.h>
#ifdef __linux__
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

extern "C" {
#include <libavutil/stereo3d.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#ifdef PIXELVR_HAVE_PULSE
#include <pulse/error.h>
#include <pulse/simple.h>
#include <pulse/sample.h>
#endif

#ifdef PIXELVR_HAVE_SMB
#include <libsmbclient.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <cerrno>
#endif

#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"

namespace pixelvr {

const AVCodec* softwareDecoderFor(AVCodecID id) {
    if (id == AV_CODEC_ID_AV1) return avcodec_find_decoder_by_name("libdav1d");
    void* it = nullptr;
    while (const AVCodec* c = av_codec_iterate(&it)) {
        if (c->id != id || !av_codec_is_decoder(c)) continue;
        if ((c->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_EXPERIMENTAL)) != 0) continue;
        if (c->wrapper_name != nullptr && std::strcmp(c->wrapper_name, "v4l2m2m") == 0) continue;
        return c;
    }
    return nullptr;
}

bool decoderHasDrmPrime(const AVCodec* dec) {
    const AVClass* cls = dec != nullptr ? dec->priv_class : nullptr;
    return cls != nullptr && av_opt_find(&cls, "drm_prime", nullptr, 0, AV_OPT_SEARCH_FAKE_OBJ) != nullptr;
}

namespace {

// The longest one FFmpeg call may wait for the hardware decoder (third_party/ffmpeg/wait-8.0.patch: then it
// returns EAGAIN and the decode thread's own checks go on). Stock FFmpeg has no such option and waits without
// a limit: a driver that stops answering then keeps the decode thread, and close(), for good.
// (PIXELVR_V4L2_MAX_WAIT=ms, 0 = as stock FFmpeg: testing.)
void limitDecoderWait(AVCodecContext* ctx) {
    static const int ms = [] {
        const char* env = std::getenv("PIXELVR_V4L2_MAX_WAIT");
        return env != nullptr ? std::clamp(std::atoi(env), 0, 10000) : 100;
    }();
    if (av_opt_set_int(ctx->priv_data, "max_wait", ms, 0) >= 0) return;
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) {
        PIXELVR_LOG_INFO("MediaEngine: this FFmpeg waits for the hardware decoder without a limit (no max_wait option)");
    }
}

// Process-wide: files whose hardware session reported decode errors (they open in software from then
// on), and when the last hardware session was opened (a minimum gap between two: see decoder_policy.hpp).
decoder_policy::HwBanList& hwBanList() {
    static decoder_policy::HwBanList* b = new decoder_policy::HwBanList;
    return *b;
}
// Files whose hardware scrub previews went wrong in this run: their later gestures use the software
// step decoder (playback keeps the hardware; that is hwBanList's decision).
decoder_policy::HwBanList& scrubHwBanList() {
    static decoder_policy::HwBanList* b = new decoder_policy::HwBanList;
    return *b;
}
// Files whose hardware frame steps went wrong in this run: their later pauses step on the software step
// decoder (playback and scrub previews keep their own lists).
decoder_policy::HwBanList& stepHwBanList() {
    static decoder_policy::HwBanList* b = new decoder_policy::HwBanList;
    return *b;
}
// A picture in the hardware step window: a dma-buf, either the decoder's (its own fd and the decoder frame
// reference that keeps the capture buffer out of the decoder; the fd closes with it) or our copy of it
// (drm.ownMemory; `copied`: the fd is the copy's too), or, without drm_prime, the NV12 copy.
struct StepPic {
    bool isDrm = false;
    bool copied = false;
    DrmVideoFrame drm;
    VideoFrame cpu;
    StepPic() = default;
    StepPic(const StepPic&) = delete;
    StepPic& operator=(const StepPic&) = delete;
    ~StepPic() {
        if (drm.fd >= 0 && !copied) ::close(drm.fd);
    }
    // Memory of our own (a capture buffer is the decoder's).
    int64_t ownBytes() const { return isDrm ? (drm.ownMemory ? drm.size : 0) : static_cast<int64_t>(cpu.y.size() + cpu.uv.size()); }
};
decoder_policy::HwOpenGate& hwOpenGate() {
    static decoder_policy::HwOpenGate* g = new decoder_policy::HwOpenGate;
    return *g;
}
int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Other processes with the hardware decoder node open, as "comm (pid), ...".
// The iris driver budgets decoder sessions core-wide, so a foreign session
// (Steam's web helper after a trailer, a browser tab) can make an 8K session
// fail to open; this names the culprit for the log and the status line.
std::string decoderHolders() {
    std::string out;
    for (const MediaEngine::DecoderHolder& h : MediaEngine::decoderHolderList()) {
        if (!out.empty()) out += ", ";
        out += (h.comm.empty() ? std::string("pid") : h.comm) + " (" + std::to_string(h.pid) + ")";
    }
    return out;
}

// ---- FFmpeg's own messages ------------------------------------------------------------------------
// Without a callback FFmpeg writes every warning straight to stderr (run.log): no filter, no limit. A
// hardware decoder session the firmware refused once logged "output POLLERR" for every packet, 35,000
// lines a second. Here every line goes through our logger (and so through its filters, which hide
// vault paths and addresses), identical lines in a row are counted instead of written, and at most
// kFfLinesPerSec lines a second get through at all.
namespace fflog {

constexpr int kFfLinesPerSec = 50;
constexpr std::size_t kFfBytesPerSec = 16u << 10;

// The decode thread points this at its engine's counter: v4l2m2m runs on the thread that feeds it, so
// a refused session's POLLERR lines are counted for that engine alone (the failure breaker uses it).
thread_local std::atomic<uint32_t>* t_pollErrs = nullptr;

struct State {
    std::mutex mutex;
    int64_t windowStartMs = 0;
    int lines = 0;
    std::size_t bytes = 0;
    uint64_t dropped = 0;
    std::string lastKey;
    log::Level lastLevel = log::Level::Warn;
    uint64_t repeats = 0;
    int64_t repeatsSinceMs = 0;
};

State& state() {
    static State* s = new State;  // (never destroyed: FFmpeg threads may still log at exit)
    return *s;
}

int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

log::Level levelFor(int level) {
    if (level <= AV_LOG_ERROR) return log::Level::Error;
    if (level <= AV_LOG_WARNING) return log::Level::Warn;
    if (level <= AV_LOG_INFO) return log::Level::Info;
    return log::Level::Debug;
}

// What makes two lines "the same message": numbers and addresses left out, so "partial file" at every
// offset, or the same warning from another decoder instance, counts as one.
void keyOf(const char* line, std::string& key) {
    key.clear();
    for (const char* p = line; *p != '\0' && key.size() < 200;) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && std::isxdigit(static_cast<unsigned char>(p[2]))) {
            p += 2;
            while (std::isxdigit(static_cast<unsigned char>(*p))) ++p;
            key += '#';
        } else if (std::isdigit(static_cast<unsigned char>(*p))) {
            while (std::isdigit(static_cast<unsigned char>(*p))) ++p;
            key += '#';
        } else {
            key += *p++;
        }
    }
}

void callback(void* avcl, int levelAndTint, const char* fmt, va_list vl) {
    if (fmt == nullptr) return;
    const int level = levelAndTint & 0xff;  // (the upper bits can carry a colour)
    if (t_pollErrs != nullptr && level <= AV_LOG_WARNING && std::strstr(fmt, "POLLERR") != nullptr) {
        t_pollErrs->fetch_add(1, std::memory_order_relaxed);
    }
    if (level > av_log_get_level()) return;
    thread_local int printPrefix = 1;
    char line[1024];
    va_list copy;
    va_copy(copy, vl);
    av_log_format_line2(avcl, level, fmt, copy, line, static_cast<int>(sizeof(line)), &printPrefix);
    va_end(copy);
    std::size_t n = std::strlen(line);
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = '\0';
    if (n == 0) return;
    // Network and file contexts name hosts and URLs bare, where the log's own net misses them:
    // keep "[proto @ 0x..]" and the last ": reason" part, hide the rest.
    if (!log::detailed() && avcl != nullptr) {
        const AVClass* c = *static_cast<AVClass* const*>(avcl);
        if (c != nullptr && c->class_name != nullptr &&
            (std::strcmp(c->class_name, "URLContext") == 0 || std::strcmp(c->class_name, "AVIOContext") == 0)) {
            // (A continuation line has no prefix: a ']' in it would be part of an address.)
            const char* close = line[0] == '[' ? std::strchr(line, ']') : nullptr;
            // The last ": " (not "://" inside a URL), after the prefix.
            const char* why = nullptr;
            for (const char* p = close ? close : line; (p = std::strstr(p, ": ")) != nullptr; ++p) why = p;
            char hidden[sizeof(line)];
            std::snprintf(hidden, sizeof(hidden), "%.*s <hidden>%s", close ? int(close - line + 1) : 0, line,
                          why ? why : "");
            std::memcpy(line, hidden, sizeof(line));
        }
    }
    std::string key;
    keyOf(line, key);

    // Collected under the lock, written after it (the logger has a lock of its own).
    std::vector<std::pair<log::Level, std::string>> out;
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        const int64_t now = steadyMs();
        if (now - s.windowStartMs >= 1000) {
            if (s.dropped > 0) {
                out.emplace_back(log::Level::Warn, "FFmpeg: " + std::to_string(s.dropped) +
                                                       " more FFmpeg lines not logged (too many a second)");
                s.dropped = 0;
            }
            s.windowStartMs = now;
            s.lines = 0;
            s.bytes = 0;
        }
        auto emit = [&](log::Level lv, std::string text) {
            if (s.lines >= kFfLinesPerSec || s.bytes >= kFfBytesPerSec) {
                ++s.dropped;
                return;
            }
            ++s.lines;
            s.bytes += text.size();
            out.emplace_back(lv, std::move(text));
        };
        auto flushRepeats = [&] {
            if (s.repeats == 0) return;
            emit(s.lastLevel, "FFmpeg: last message repeated " + std::to_string(s.repeats) + " times");
            s.repeats = 0;
            s.repeatsSinceMs = 0;
        };
        if (key == s.lastKey) {
            ++s.repeats;
            if (s.repeatsSinceMs == 0) s.repeatsSinceMs = now;
            if (now - s.repeatsSinceMs >= 1000) flushRepeats();  // at most one count a second
        } else {
            flushRepeats();
            s.lastKey = key;
            s.lastLevel = levelFor(level);
            emit(s.lastLevel, std::string("FFmpeg: ") + line);
        }
    }
    for (auto& [lv, text] : out) log::write(lv, text);
}

void install() {
    static std::once_flag once;
    std::call_once(once, [] {
        // Warnings and errors; FFmpeg's info lines too when our own log is at debug or finer.
        const int lv = static_cast<int>(log::level()) <= static_cast<int>(log::Level::Debug) ? AV_LOG_INFO : AV_LOG_WARNING;
        av_log_set_level(lv);
        av_log_set_callback(&callback);
    });
}

}  // namespace fflog

// Capture (decoded picture) buffers to ask the Iris decoder for. Measured on SteamOS 0.5.10 (the
// in-tree qcom_iris driver) with stock hevc_v4l2m2m and MMAP capture: 7200x3600 8-bit starts with at
// most 18 buffers in all and is refused with 19 or more (at capture STREAMON; every packet then ends in
// POLLERR and no picture comes), 8192x4096 with at most 16, 10-bit 7200x3600 with 16 (refused at 20),
// 3840x2160 with 32. With drm_prime the dmabuf patch adds the driver's own minimum (4 or 5 now, 7 on
// the old driver) to the number asked for; without drm_prime the number is the whole count (FFmpeg's
// default 20 is then too many for 8K). `reduced`: the retry after a session that would not start.
//
// AV1 (av1_v4l2m2m, only ever with drm_prime: see the decoder choice in open()): the driver runs every
// capture format in split mode, so the references are not our capture buffers but 11 frames of its
// own (UBWC, QC10C-sized for 10-bit) next to them, and its minimum for AV1 is 4 or less. That memory
// is gone before our buffers are counted, so AV1 asks for fewer than HEVC at 8K, and 10-bit (larger
// references) for fewest. These are starting values, not measured yet: the capture-buffer sweep
// (PIXELVR_CAPTURE_BUFFERS=n with --probe) replaces them.
//
// PIXELVR_CAPTURE_BUFFERS=n (debug, the sweep): ask for n (2..64) with drm_prime instead; the retry
// after a refused session still asks for the reduced number, so the fallback order can be tested.
int captureBufferRequest(int width, int height, bool highBitDepth, bool drm, bool reduced, AVCodecID codec) {
    const int64_t px = static_cast<int64_t>(width) * height;
    // The size the decoder lays a frame out in (NV12, 128 x 32 aligned) sets the class.
    const int64_t aligned = ((static_cast<int64_t>(width) + 127) / 128 * 128) *
                            ((static_cast<int64_t>(height) + 31) / 32 * 32) * 3 / 2;
    const bool huge = aligned > (45ll << 20);  // 8192x4096 (48 MiB)
    const bool big = aligned > (32ll << 20);   // 7200x3600 (37.7 MiB)
    if (!drm) {
        // (10-bit: 16 is the measured limit at 7200x3600, so two fewer for a margin.)
        int n = huge ? (highBitDepth ? 12 : 14) : big ? (highBitDepth ? 14 : 16) : 20;
        if (reduced) n = std::min(n, 12);
        return n;
    }
    // Bound the decoded-buffer memory too: at 8K a frame is 40-80 MiB.
    const int64_t frameBytes = highBitDepth ? px * 3 : px * 3 / 2;  // P010 / NV12
    constexpr int64_t kBudget = 640ll << 20;
    int n = static_cast<int>(std::clamp<int64_t>(kBudget / std::max<int64_t>(frameBytes, 1), 4, 20));
    // In the player (dma-buf export, and often a session of Steam's web helper open too) the first
    // open was refused with 10 at 8192x4096 and with 12 at 7200x3600, and started with 8 on the retry
    // (2026-11-20): start there, plus the minimum of 4-5. The retry goes to 6.
    if (huge) n = std::min(n, highBitDepth ? 6 : 8);
    else if (big) n = std::min(n, highBitDepth ? 8 : 10);
    if (codec == AV_CODEC_ID_AV1) {  // (see above: 11 references of the driver's own)
        if (huge) n = std::min(n, highBitDepth ? 4 : 6);
        else if (big) n = std::min(n, highBitDepth ? 6 : 8);
    }
    if (reduced) n = std::min(n, codec == AV_CODEC_ID_AV1 ? 4 : 6);
    if (!reduced) {
        if (const char* e = std::getenv("PIXELVR_CAPTURE_BUFFERS")) {
            const int want = std::atoi(e);
            if (want > 0) {
                n = std::clamp(want, 2, 64);
                static std::atomic<bool> told{false};
                if (!told.exchange(true)) {
                    PIXELVR_LOG_INFO("MediaEngine: PIXELVR_CAPTURE_BUFFERS: asking for %d capture buffers", n);
                }
            }
        }
    }
    return n;
}

// How many threads a software decoder may use: all cores but two, so a software 4K / 8K decode
// never takes the CPU the compositor and SteamVR need (FFmpeg's "auto" takes every core).
int softwareDecodeThreads() {
    const unsigned cores = std::thread::hardware_concurrency();
    return cores == 0 ? 0 : static_cast<int>(std::max(1u, cores > 2 ? cores - 2 : 1u));
}

// Whether software keeps up when a hardware session stops while playing (decode, conversion to NV12
// and upload on the decode thread). FFmpeg's H.264 / HEVC / VP9: up to 4K at 60 fps, as before. dav1d
// (6 threads, decoding to null on the headset): 4K60 at 2.3x, 8K30 at 1.8x and 8K30 10-bit at 1.5x
// real time; its throughput grows with the frame size, so the capacity is interpolated between the
// two sizes, with a margin for the conversion, the upload and other screens. 10-bit AV1 stays at 4K60
// for now: its conversion to NV12 is one single-threaded swscale pass, which would not hold 8K30.
bool softwareKeepsUp(AVCodecID id, int width, int height, double fps, bool highBitDepth) {
    const double px = static_cast<double>(width) * height;
    const double rate = px * (fps > 0.0 ? fps : 30.0);
    constexpr double k4k60 = 3840.0 * 2160.0 * 60.0;
    if (id != AV_CODEC_ID_AV1 || highBitDepth) return rate <= k4k60;
    const double t = std::clamp((px - 3840.0 * 2160.0) / (8192.0 * 4096.0 - 3840.0 * 2160.0), 0.0, 1.0);
    const double capacity = 1.14e9 + t * (1.80e9 - 1.14e9);  // px/s: 4K60 x2.3 .. 8K30 x1.8
    constexpr double kMargin = 1.4;
    return rate * kMargin <= capacity;
}

// FFmpeg opens the V4L2 decoder without O_CLOEXEC, so every program the player starts (smbclient for
// a download, helpers) inherited the open session and kept it alive in the driver until it exited; the
// next 8K session was then refused. Marks our decoder file descriptors close-on-exec after each open.
void keepDecoderFdsFromChildren() {
#ifdef __linux__
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        std::error_code linkEc;
        const std::string target = std::filesystem::read_symlink(e.path(), linkEc).string();
        if (linkEc || target.rfind("/dev/video", 0) != 0) continue;
        const int fd = std::atoi(e.path().filename().string().c_str());
        const int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && (flags & FD_CLOEXEC) == 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
#endif
}

// Background work that must never compete with the headset's own threads: lowest CFS weight and
// SCHED_BATCH for the calling thread. A raised nice value cannot be lowered again without
// privileges, so only threads that do nothing else call this, once at their start.
void makeThreadBackground() {
#ifdef __linux__
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
    sched_param sp{};
    sp.sched_priority = 0;
    sched_setscheduler(0, SCHED_BATCH, &sp);
#endif
}

#ifdef PIXELVR_HAVE_SMB
void smb_auth(SMBCCTX*, const char* srv, const char* shr, char* wg, int wglen, char* un, int unlen,
              char* pw, int pwlen) {
    std::string u, p, w;
    if (srv != nullptr && SmbCredentialsManager::instance().findCredentials(srv, shr ? shr : "", u, p, w)) {
        if (un && unlen > 0) {
            std::strncpy(un, u.c_str(), unlen - 1);
            un[unlen - 1] = '\0';
        }
        if (pw && pwlen > 0) {
            std::strncpy(pw, p.c_str(), pwlen - 1);
            pw[pwlen - 1] = '\0';
        }
        if (wg && wglen > 0 && !w.empty()) {
            std::strncpy(wg, w.c_str(), wglen - 1);
            wg[wglen - 1] = '\0';
        }
        return;
    }
    if (un != nullptr && unlen > 0) un[0] = '\0';  // guest / anonymous
    if (pw != nullptr && pwlen > 0) pw[0] = '\0';
}

// An opened smb:// file. libsmbclient is not thread-safe, so every call takes
// the process-wide SMB lock (per call, so scans and downloads interleave).
class SmbFile : public RemoteFile {
public:
    SmbFile(SMBCCTX* c, SMBCFILE* f) : ctx_(c), file_(f) {
        readFn_ = smbc_getFunctionRead(ctx_);
        lseekFn_ = smbc_getFunctionLseek(ctx_);
        closeFn_ = smbc_getFunctionClose(ctx_);
        smbc_fstat_fn fstatFn = smbc_getFunctionFstat(ctx_);
        struct stat st{};
        size_ = (fstatFn != nullptr && fstatFn(ctx_, file_, &st) == 0) ? static_cast<int64_t>(st.st_size) : -1;
    }
    ~SmbFile() override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        if (file_ != nullptr && closeFn_ != nullptr) closeFn_(ctx_, file_);
        if (ctx_ != nullptr) smbc_free_context(ctx_, 1);
    }
    int64_t size() const override { return size_; }
    int64_t bytesFetched() const override { return fetched_; }
    int read(uint8_t* buf, int n) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        const int got = static_cast<int>(readFn_(ctx_, file_, buf, static_cast<size_t>(n)));
        if (got > 0) fetched_ += got;
        return got;
    }
    bool seek(int64_t pos) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        return lseekFn_(ctx_, file_, static_cast<off_t>(pos), SEEK_SET) >= 0;
    }

private:
    SMBCCTX* ctx_;
    SMBCFILE* file_;
    smbc_read_fn readFn_ = nullptr;
    smbc_lseek_fn lseekFn_ = nullptr;
    smbc_close_fn closeFn_ = nullptr;
    int64_t size_ = -1;
    int64_t fetched_ = 0;
};
#endif

}  // namespace

namespace {
// libsmbclient's wait for a connection or an answer, for background work (thumbnail opens and listings)
// that holds the SMB lock; playback keeps libsmbclient's own 20 s.
constexpr int kBackgroundSmbTimeoutMs = 5000;
// ... and while something plays from the network: less than its cushion lasts (3 s of it at least: ReadAhead).
constexpr int kBesidePlaybackSmbTimeoutMs = 1500;
int backgroundSmbTimeoutMs() { return netplay::openStreams() > 0 ? kBesidePlaybackSmbTimeoutMs : kBackgroundSmbTimeoutMs; }
#ifdef PIXELVR_HAVE_SMB
// Whether a failed background open / listing says that the server does not answer (then it is left alone for a while
// beside a playing stream): the error, or the time it took.
bool smbNoAnswer(int e, std::chrono::steady_clock::time_point since) {
    return e == ETIMEDOUT || e == ECONNREFUSED || e == EHOSTUNREACH || e == ENETUNREACH || e == EHOSTDOWN ||
           e == ECONNRESET || e == ECONNABORTED || std::chrono::steady_clock::now() - since >= std::chrono::seconds(1);
}
#endif
// What a playback (or letterbox / subtitle open) failure says when the share wants a login: the
// sign-in dialog is in the file browser, where the share is opened.
std::string loginErrorText(const std::string& path) {
    return SmbCredentialsManager::instance().loginHasPassword(path)
               ? "the user name or password for this share was not accepted (open the share in Files to sign in)"
               : "this share needs a user name and password (open the share in Files to sign in)";
}
// Access denied although the login works in that share (a file or folder permission).
const char* const kNoPermissionText = "no permission to open this file on the share";
}  // namespace

std::unique_ptr<RemoteFile> openRemoteMedia(const std::string& path, std::string& err, bool smallReads,
                                            std::function<bool()> cancelled, bool userWaits) {
    if (path.rfind("smb://", 0) != 0) {
        std::unique_ptr<RemoteFile> f = remoteOpen(path, err, smallReads, std::move(cancelled));
        if (!f && isRemoteLoginError(err)) err = loginErrorText(path);
        if (!f && isRemotePermissionError(err)) err = kNoPermissionText;
        return f;
    }
#ifdef PIXELVR_HAVE_SMB
    // A login known to be missing or refused: fail without sending it (again) to the server.
    if (SmbCredentialsManager::instance().loginBlocked(path)) {
        err = loginErrorText(path);
        return nullptr;
    }
    // libsmbclient is not thread-safe; serialize context setup against the
    // browser's scans/downloads, which share Samba's global state.
    (void)userWaits;
    std::lock_guard<std::mutex> smb(smbGlobalLock());
    const auto t0 = std::chrono::steady_clock::now();
    SMBCCTX* ctx = smbc_new_context();
    if (ctx != nullptr) {
        smbc_setFunctionAuthDataWithContext(ctx, &smb_auth);
        // Background work (thumbnails): a server that stops answering must not hold the SMB lock (and
        // with it playback and the browser) for libsmbclient's 20 s per wait.
        if (smallReads) smbc_setTimeout(ctx, userWaits ? kBackgroundSmbTimeoutMs : backgroundSmbTimeoutMs());
        if (smbc_init_context(ctx) == nullptr) {
            smbc_free_context(ctx, 1);
            ctx = nullptr;
        }
    }
    smbc_open_fn openFn = (ctx != nullptr) ? smbc_getFunctionOpen(ctx) : nullptr;
    errno = 0;
    SMBCFILE* file = (openFn != nullptr) ? openFn(ctx, smbUrl(path).c_str(), O_RDONLY, 0) : nullptr;
    if (file == nullptr) {
        const int e = errno;
        if (ctx != nullptr) smbc_free_context(ctx, 1);
        if (openFn != nullptr && SmbCredentialsManager::isLoginErrno(e)) {
            // A refused login, unless this login already worked in the share (then the file's own
            // permission is missing and the share is not blocked).
            err = SmbCredentialsManager::instance().noteLoginRefused(path) ? loginErrorText(path)
                                                                           : std::string(kNoPermissionText);
        } else if (e == ENOENT || e == ENOTDIR) {
            err = kRemoteNotFoundError;
        } else {
            err = "the file on the share could not be opened";
            if (smallReads && smbNoAnswer(e, t0)) netplay::smbServerSilent(path);
            // (No address here: a vault share's would be hidden with the rest of the line.)
            PIXELVR_LOG_WARN("MediaEngine: SMB open failed: %s (errno %d)", std::strerror(e), e);
        }
        return nullptr;
    }
    SmbCredentialsManager::instance().noteLoginWorked(path);
    netplay::smbServerAnswered(path);
    return std::make_unique<SmbFile>(ctx, file);
#else
    err = "SMB support not built";
    return nullptr;
#endif
}

// ---- writing a picture's orientation on an SMB share (app/picture_orientation_writer.cpp) ----------------
#ifdef PIXELVR_HAVE_SMB
namespace {

EditError smbEditError(int e, const std::string& uri, bool opening) {
    if (opening && SmbCredentialsManager::isLoginErrno(e)) {
        // A refused login, unless this login already worked in the share (then it is a file's or a
        // folder's own permission): the same rule as a read.
        return SmbCredentialsManager::instance().noteLoginRefused(uri) ? EditError::Login : EditError::ReadOnly;
    }
    if (e == EACCES || e == EPERM || e == EROFS) return EditError::ReadOnly;
    if (e == ENOENT || e == ENOTDIR) return EditError::Gone;
    if (e == EEXIST) return EditError::Exists;
    if (e == ENOSYS || e == EOPNOTSUPP) return EditError::Unsupported;
    if (e == ETIMEDOUT || e == ECONNRESET || e == ECONNREFUSED || e == EHOSTUNREACH || e == ENETUNREACH ||
        e == ECONNABORTED || e == EPIPE || e == EIO || e == EHOSTDOWN) {
        return EditError::Network;
    }
    return EditError::Failed;
}

// The SMB lock is taken per call, never across a job (playback and the browser use libsmbclient too).
class SmbEditFile : public EditFile {
public:
    SmbEditFile(SMBCCTX* ctx, SMBCFILE* f) : ctx_(ctx), file_(f) {}
    ~SmbEditFile() override { close(); }
    bool stat(int64_t& size, int64_t& mtime) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        struct ::stat st{};
        if (smbc_getFunctionFstat(ctx_)(ctx_, file_, &st) != 0) return false;
        size = static_cast<int64_t>(st.st_size);
        mtime = static_cast<int64_t>(st.st_mtime);
        atime = static_cast<int64_t>(st.st_atime);
        mode = st.st_mode & 0777;
        return true;
    }
    int pread(uint8_t* buf, int n, int64_t offset) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        if (smbc_getFunctionLseek(ctx_)(ctx_, file_, static_cast<off_t>(offset), SEEK_SET) < 0) return -1;
        return static_cast<int>(smbc_getFunctionRead(ctx_)(ctx_, file_, buf, static_cast<size_t>(n)));
    }
    bool pwrite(const uint8_t* buf, int n, int64_t offset) override {
        while (n > 0) {
            std::lock_guard<std::mutex> smb(smbGlobalLock());
            if (smbc_getFunctionLseek(ctx_)(ctx_, file_, static_cast<off_t>(offset), SEEK_SET) < 0) {
                err_ = EditError::Failed;
                return false;
            }
            errno = 0;
            const ssize_t put = smbc_getFunctionWrite(ctx_)(ctx_, file_, buf, static_cast<size_t>(n));
            if (put <= 0) {
                err_ = smbEditError(errno, std::string(), false);
                return false;
            }
            buf += put;
            n -= static_cast<int>(put);
            offset += put;
        }
        return true;
    }
    bool sync() override { return true; }  // (SMB has no flush call in libsmbclient: close completes the writes)
    bool close() override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        bool ok = true;
        if (file_ != nullptr) {
            ok = smbc_getFunctionClose(ctx_)(ctx_, file_) == 0;
            file_ = nullptr;
        }
        return ok;
    }
    EditError lastError() const override { return err_; }
    bool resize(int64_t length) {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        return smbc_getFunctionFtruncate(ctx_)(ctx_, file_, static_cast<off_t>(length)) == 0;
    }
    int64_t atime = 0;
    mode_t mode = 0644;

private:
    SMBCCTX* ctx_;
    SMBCFILE* file_;
    EditError err_ = EditError::Failed;
};

class SmbEditFs : public EditFs {
public:
    SmbEditFs(SMBCCTX* ctx, std::function<bool()> interrupted) : ctx_(ctx), interrupted_(std::move(interrupted)) {}
    ~SmbEditFs() override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        smbc_free_context(ctx_, 1);
    }
    std::unique_ptr<EditFile> openExisting(const std::string& name, EditError& err) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        errno = 0;
        SMBCFILE* f = smbc_getFunctionOpen(ctx_)(ctx_, smbUrl(name).c_str(), O_RDWR, 0);
        if (f == nullptr) {
            const int e = errno;
            if (SmbCredentialsManager::isLoginErrno(e)) {
                // A read-only file or share refuses O_RDWR with a valid login too (a pending turn retried
                // after a start, before the share was browsed): if it opens for reading, the login is fine
                // and the file is read-only. Never mark the share's login refused for that.
                errno = 0;
                SMBCFILE* r = smbc_getFunctionOpen(ctx_)(ctx_, smbUrl(name).c_str(), O_RDONLY, 0);
                if (r != nullptr) {
                    smbc_getFunctionClose(ctx_)(ctx_, r);
                    SmbCredentialsManager::instance().noteLoginWorked(name);
                    err = EditError::ReadOnly;
                    return nullptr;
                }
            }
            err = smbEditError(e, name, true);
            return nullptr;
        }
        return std::make_unique<SmbEditFile>(ctx_, f);
    }
    std::unique_ptr<EditFile> createNew(const std::string& name, EditFile& modeLike, EditError& err) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        errno = 0;
        const mode_t mode = static_cast<SmbEditFile&>(modeLike).mode | 0600;
        SMBCFILE* f = smbc_getFunctionOpen(ctx_)(ctx_, smbUrl(name).c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
        if (f == nullptr) {
            err = smbEditError(errno, name, false);
            return nullptr;
        }
        return std::make_unique<SmbEditFile>(ctx_, f);
    }
    std::string tempNameFor(const std::string& name) override {
        static std::atomic<unsigned> seq{0};
        const std::size_t slash = name.find_last_of('/');
        char tag[40];
        std::snprintf(tag, sizeof tag, "%x%x", static_cast<unsigned>(::getpid()), ++seq);
        return name.substr(0, slash + 1) + "." + name.substr(slash + 1) + "." + tag + ".pvtmp";
    }
    bool replace(const std::string& from, const std::string& to, EditError& err) override {
        // The old file steps aside first (ours), and goes once the new one is in. Never a rename over the
        // existing file: libsmbclient then unlinks it and renames again, two steps a dropped connection can
        // split, with the original already gone.
        if (replaceViaAside([this](const std::string& a, const std::string& b, EditError& e) { return rename(a, b, e); },
                            [this](const std::string& n) { remove(n); }, from, to, tempNameFor(to), err, stranded_)) {
            return true;
        }
        if (!stranded_.empty() || err != EditError::Gone) return false;
        return rename(from, to, err);  // (nothing at `to` any more: the new one just goes in)
    }
    std::string strandedOriginal() const override { return stranded_; }
    bool resizeExisting(const std::string&, EditFile& file, int64_t size) override {
        return static_cast<SmbEditFile&>(file).resize(size);
    }
    void remove(const std::string& name) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        smbc_getFunctionUnlink(ctx_)(ctx_, smbUrl(name).c_str());
    }
    bool setMtime(const std::string& name, int64_t mtime) override {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        struct timeval tv[2];
        tv[0].tv_sec = static_cast<time_t>(mtime);  // (the access time follows: libsmbclient sets both)
        tv[0].tv_usec = 0;
        tv[1] = tv[0];
        return smbc_getFunctionUtimes(ctx_)(ctx_, smbUrl(name).c_str(), tv) == 0;
    }
    bool interrupted() override { return interrupted_ && interrupted_(); }

private:
    bool rename(const std::string& from, const std::string& to, EditError& err) {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        errno = 0;
        if (smbc_getFunctionRename(ctx_)(ctx_, smbUrl(from).c_str(), ctx_, smbUrl(to).c_str()) == 0) return true;
        err = smbEditError(errno, to, false);
        return false;
    }
    SMBCCTX* ctx_;
    std::function<bool()> interrupted_;
    std::string stranded_;
};

}  // namespace
#endif

std::unique_ptr<EditFs> makeSmbEditFs(const std::string& uri, std::function<bool()> interrupted) {
#ifdef PIXELVR_HAVE_SMB
    if (SmbCredentialsManager::instance().loginBlocked(uri)) return nullptr;
    std::lock_guard<std::mutex> smb(smbGlobalLock());
    SMBCCTX* ctx = smbc_new_context();
    if (ctx == nullptr) return nullptr;
    smbc_setFunctionAuthDataWithContext(ctx, &smb_auth);
    // Like the other background work: a server that stops answering must not hold the lock for 20 s a wait.
    smbc_setTimeout(ctx, kBackgroundSmbTimeoutMs);
    if (smbc_init_context(ctx) == nullptr) {
        smbc_free_context(ctx, 1);
        return nullptr;
    }
    return std::make_unique<SmbEditFs>(ctx, std::move(interrupted));
#else
    (void)uri;
    (void)interrupted;
    return nullptr;
#endif
}

namespace {
#ifdef PIXELVR_HAVE_SMB
using SmbCtxPtr = SMBCCTX*;
#else
using SmbCtxPtr = void*;
#endif

// One listing. `shared` (RemoteFolderLister) is an SMB context kept between calls: the first call makes
// it, later ones reuse it (and the server connection libsmbclient keeps in it), so a run of folders on
// one share costs one connect, not one each. Without it the context lives for this call only.
bool listRemoteFolderWith(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                          const std::function<bool()>& cancelled, SmbCtxPtr* shared) {
    (void)shared;
    if (cancelled && cancelled()) {
        err = kRemoteListCancelled;
        return false;
    }
    if (uri.rfind("smb://", 0) != 0) {
        const bool ok = remoteList(uri, out, err, cancelled);
        for (RemoteEntry& e : out) e.hidden = !e.name.empty() && e.name[0] == '.';  // (as the browser lists them)
        if (!ok && isRemoteLoginError(err)) err = loginErrorText(uri);
        if (!ok && isRemotePermissionError(err)) err = kNoPermissionText;
        return ok;
    }
#ifdef PIXELVR_HAVE_SMB
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    if (creds.loginBlocked(uri)) {
        err = loginErrorText(uri);
        return false;
    }
    // The SMB lock is held per call (as SmbFile::read), not for the whole listing, so playback and the
    // browser get in between; a server that stops answering gives up after kBackgroundSmbTimeoutMs.
    SMBCCTX* ctx = shared != nullptr ? *shared : nullptr;
    SMBCFILE* dir = nullptr;
    smbc_readdirplus2_fn readFn = nullptr;
    smbc_closedir_fn closeFn = nullptr;
    {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        const auto t0 = std::chrono::steady_clock::now();
        if (ctx == nullptr) {
            ctx = smbc_new_context();
            if (ctx != nullptr) {
                smbc_setFunctionAuthDataWithContext(ctx, &smb_auth);
                // (A run of folders is the user's own Play Folder: that one waits longer.)
                smbc_setTimeout(ctx, shared != nullptr ? kBackgroundSmbTimeoutMs : backgroundSmbTimeoutMs());
                if (smbc_init_context(ctx) == nullptr) {
                    smbc_free_context(ctx, 1);
                    ctx = nullptr;
                }
            }
        }
        smbc_opendir_fn openFn = ctx != nullptr ? smbc_getFunctionOpendir(ctx) : nullptr;
        readFn = ctx != nullptr ? smbc_getFunctionReaddirPlus2(ctx) : nullptr;
        closeFn = ctx != nullptr ? smbc_getFunctionClosedir(ctx) : nullptr;
        errno = 0;
        dir = (openFn != nullptr && readFn != nullptr && closeFn != nullptr) ? openFn(ctx, smbUrl(uri).c_str()) : nullptr;
        if (dir == nullptr) {
            const int e = errno;
            // (A kept context is dropped on a failure too: its connection may be the broken one.)
            if (ctx != nullptr) smbc_free_context(ctx, 1);
            if (shared != nullptr) *shared = nullptr;
            if (openFn != nullptr && SmbCredentialsManager::isLoginErrno(e)) {
                err = creds.noteLoginRefused(uri) ? loginErrorText(uri) : std::string(kNoPermissionText);
            } else {
                err = "the folder on the share could not be read";
                if (smbNoAnswer(e, t0)) netplay::smbServerSilent(uri);
            }
            return false;
        }
    }
    creds.noteLoginWorked(uri);
    netplay::smbServerAnswered(uri);
    // One pass: names with their size, date and kind (no round trip per file).
    bool stopped = false;
    for (;;) {
        if (cancelled && cancelled()) {
            stopped = true;
            break;
        }
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        struct stat st{};
        const libsmb_file_info* fi = readFn(ctx, dir, &st);
        if (fi == nullptr) break;
        if (fi->name == nullptr) continue;
        RemoteEntry e;
        e.name = fi->name;
        if (e.name == "." || e.name == "..") continue;
        e.dir = S_ISDIR(st.st_mode);
        e.size = static_cast<uint64_t>(st.st_size);
        e.mtime = static_cast<int64_t>(st.st_mtime);
        e.hidden = (fi->attrs & 0x2) != 0;  // FILE_ATTRIBUTE_HIDDEN: the server decides (as the browser)
        out.push_back(std::move(e));
    }
    {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        closeFn(ctx, dir);
        if (shared != nullptr) *shared = ctx;  // (kept for the next folder)
        else smbc_free_context(ctx, 1);
    }
    if (stopped) {
        out.clear();
        err = kRemoteListCancelled;
        return false;
    }
    return true;
#else
    err = "SMB support not built";
    return false;
#endif
}

}  // namespace

bool listRemoteFolder(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                      const std::function<bool()>& cancelled) {
    return listRemoteFolderWith(uri, out, err, cancelled, nullptr);
}

struct RemoteFolderLister::Impl {
    SmbCtxPtr ctx = nullptr;
    int listings = 0;
};

RemoteFolderLister::RemoteFolderLister() : impl_(std::make_unique<Impl>()) {}

RemoteFolderLister::~RemoteFolderLister() {
#ifdef PIXELVR_HAVE_SMB
    if (impl_ && impl_->ctx != nullptr) {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        smbc_free_context(impl_->ctx, 1);
    }
#endif
}

bool RemoteFolderLister::list(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                              const std::function<bool()>& cancelled) {
    ++impl_->listings;
    return listRemoteFolderWith(uri, out, err, cancelled, uri.rfind("smb://", 0) == 0 ? &impl_->ctx : nullptr);
}

int RemoteFolderLister::listings() const { return impl_->listings; }

// MU1 stage 6: composes the 1280x720 NV12 "now playing" card from an RGBA cover (defined below,
// near buildAudioCard; declared here for the late-extras worker).
// R5: the cover picture the card was composed from (MediaEngine::takeCoverPicture), at most
// MediaEngine::kCoverPictureMax px on its longer side; empty: none.
struct CoverPic {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
};
static bool composeCardFrame(const std::vector<uint8_t>& cover, int cw, int ch, VideoFrame& card,
                             CoverPic* pic = nullptr);

namespace {

int remote_read(void* opaque, uint8_t* buf, int size) {
    return static_cast<ReadAhead*>(opaque)->read(buf, size);
}

int64_t remote_seek(void* opaque, int64_t offset, int whence) {
    return static_cast<ReadAhead*>(opaque)->seek(offset, whence);
}

// Gapless music: the next track of a queue, opened on the engine's worker thread while the current
// one plays (MediaEngine::prepareNext). At the current track's end the decode thread takes its
// FFmpeg objects over (they are nulled here); what it held of the old track comes back in one of
// these ("retired") and is freed on the worker once the app took the change (takeTrackChange).
struct AudioSource {
    std::string path;
    AVFormatContext* format = nullptr;
    AVIOContext* avio = nullptr;
    std::unique_ptr<ReadAhead> reader = std::make_unique<ReadAhead>();  // (stable: abort() may come any time)
    bool network = false;
    int stream = -1;
    AVCodecContext* codec = nullptr;
    AVRational tb{1, 1};
    double duration = 0.0;
    double formatStart = 0.0;
    AudioTags tags;
    VideoFrame card;
    CoverPic cover;  // R5: the picture the card was composed from
    std::string codecName;
    // MU1 stage 6: the format line, the lyrics, and whether the card already carries a cover.
    std::string audioFormatLine;
    LyricsData lyrics;
    bool cardHasCover = false;
    ChapterList chapters;
    std::vector<MediaEngine::StreamInfo> audioStreamList;
    std::string fingerprint;
    std::atomic<bool> abort{false};
    // What the format's interrupt callback reads. FFmpeg copies the callback (with this pointer) into
    // the file's own I/O context when it opens a local file, and keeps calling that copy on every read,
    // so the flag lives as long as the format does: it moves with the format to the decode thread and
    // back (MediaEngine::Impl::formatIoAbort), never with this source.
    std::shared_ptr<std::atomic<bool>> ioAbort = std::make_shared<std::atomic<bool>>(false);
    std::atomic<MediaEngine::NextState> state{MediaEngine::NextState::Preparing};
    uint32_t serial = 0;    // the track number its sound is queued under (decode thread)
    bool audible = false;   // its first sample was played (MediaEngine::Impl::mutex)
    bool consumed = false;  // takeTrackChange took it (MediaEngine::Impl::mutex)

    ~AudioSource() { release(); }
    void stop() {
        abort.store(true);
        if (ioAbort) ioAbort->store(true);  // (null once the decode thread plays this source's format)
        if (reader) reader->abort();
    }
    void release() {
        if (codec != nullptr) avcodec_free_context(&codec);
        if (format != nullptr) avformat_close_input(&format);
        if (avio != nullptr) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
        if (reader) reader->shutdown();  // (after the format context that read through it)
    }
};

int audioSourceInterrupt(void* opaque) {
    return static_cast<std::atomic<bool>*>(opaque)->load(std::memory_order_relaxed) ? 1 : 0;
}

// One thread per engine (started on first use) for opening next tracks and freeing sources. It owns
// nothing of the engine, so the engine never waits for it: a job stuck in a network library finishes
// on its own after the engine is gone.
struct NextWorker {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> jobs;
    bool quit = false;

    static void run(std::shared_ptr<NextWorker> self) {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(self->mutex);
                self->cv.wait(lk, [&] { return self->quit || !self->jobs.empty(); });
                if (self->jobs.empty()) return;  // (quit, and every job done)
                job = std::move(self->jobs.front());
                self->jobs.pop_front();
            }
            job();
        }
    }
};

// MU1 stage 6: late audio extras for the current track. A folder cover and a sidecar .lrc on a
// network share cannot be looked up inside open() (the lookup must wait for the network to be idle
// so a playing stream is never starved, and it must not delay the open itself), so they are fetched
// here, after the open, on this worker. The worker never touches the engine: results go into the
// shared AudioExtras below, which the frame thread drains (latestFrame / lyrics) while the
// generation still matches. Like NextWorker it owns nothing of the engine and is never joined.
struct AudioExtras {
    std::mutex mutex;
    uint64_t generation = 0;  // bumped on every open / close / track change (under this mutex)
    bool stop = false;        // the engine is gone
    // Published results, each stamped with the generation it belongs to:
    bool coverReady = false;
    uint64_t coverGeneration = 0;
    VideoFrame card;
    CoverPic cover;
    bool lyricsReady = false;
    uint64_t lyricsGeneration = 0;
    LyricsData lyrics;
};

// The wait rule for share lookups, the same as the music tag probe
// (musicRemoteProbeShouldWait): never while a network read is in progress or just ended, and on
// smb:// never while any stream is open (the current track's own included). Each step of a lookup
// on SMB makes a fresh context whose connect and open run inside one hold of the SMB lock, so the
// playing stream's reads and seeks, a skip and a gapless prepare would wait behind it - except while every
// open stream has its cushion (netplay::backgroundMayRead).
static bool lateExtrasShouldWait(const std::string& uri) {
    return netplay::backgroundShareLookupShouldWait(uri);
}

struct LateExtrasWorker {
    struct Job {
        std::weak_ptr<AudioExtras> extras;
        uint64_t generation = 0;
        std::string path;
        bool needCover = false;
        bool needLyrics = false;
    };
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Job> jobs;
    bool quit = false;  // the engine is gone: end once the queue is empty

    static void run(std::shared_ptr<LateExtrasWorker> self) {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lk(self->mutex);
                self->cv.wait(lk, [&] { return self->quit || !self->jobs.empty(); });
                if (self->jobs.empty()) return;  // (quit)
                job = std::move(self->jobs.front());
                self->jobs.pop_front();
            }
            process(job);
        }
    }

    static void process(const Job& job) {
        std::shared_ptr<AudioExtras> x = job.extras.lock();
        if (!x) return;
        auto stale = [&]() {
            std::lock_guard<std::mutex> lk(x->mutex);
            return x->stop || x->generation != job.generation;
        };
        if (stale()) return;
        // Waits for the network to be idle; false when the job went stale meanwhile. Called
        // before every network step (listing, cover open, .lrc open), not once: playback may
        // have started reading again after the previous step. As with the tag probe the wait has
        // no deadline: the job dies on its own when the track changes or the engine goes away
        // (stale()), and a share that stays busy gets its extras at the first idle moment, however
        // late — a one-shot wait gave up before that ever came.
        auto waitIdle = [&]() {
            while (!stale() && lateExtrasShouldWait(job.path)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            return !stale();
        };
        // Inside a step: a stream that loses its cushion (a seek, a slow link) cuts it short, and it is done again
        // later. (Remembered: the cushion may be back before the step has ended.)
        const bool onShare = isRemotePath(job.path);
        bool cut = false;
        auto cancelled = [&]() {
            if (onShare && !netplay::backgroundMayRead()) cut = true;
            return cut || stale();
        };
        do {
            cut = false;
            if (!job.needCover || !waitIdle()) break;
            const std::string coverPath = folderCoverPath(job.path, cancelled);
            if (!coverPath.empty() && waitIdle()) {
                std::vector<uint8_t> rgba;
                int w = 0, h = 0;
                if (decodeImageFile(coverPath, rgba, w, h, cancelled) && !rgba.empty() && !stale()) {
                    VideoFrame card;
                    CoverPic pic;
                    if (composeCardFrame(rgba, w, h, card, &pic)) {
                        std::lock_guard<std::mutex> lk(x->mutex);
                        if (!x->stop && x->generation == job.generation) {
                            x->card = std::move(card);
                            x->cover = std::move(pic);
                            x->coverGeneration = job.generation;
                            x->coverReady = true;
                        }
                    }
                }
            }
        } while (cut && !stale());
        do {
            cut = false;
            if (!job.needLyrics || !waitIdle()) break;
            const std::string lrc = sidecarLrcPath(job.path, cancelled);
            if (!lrc.empty() && waitIdle()) {
                std::string body;
                if (readSmallTextFile(lrc, body, 256 * 1024, cancelled) && !stale()) {
                    LyricsData d = lyricsFromText(body);
                    std::lock_guard<std::mutex> lk(x->mutex);
                    if (!x->stop && x->generation == job.generation) {
                        x->lyrics = std::move(d);
                        x->lyricsGeneration = job.generation;
                        x->lyricsReady = true;
                    }
                }
            }
        } while (cut && !stale());
    }
};

}  // namespace

// Playback clock in the VIDEO PTS timeline. It starts when the first frame is
// presented and advances with wall time, so consumer-side selection is smooth at
// any frame rate and independent of the audio PTS epoch. It freezes while paused
// and resets on seek. Frame production stays audio-paced, so the bounded frame
// queue keeps video locked to audio without assuming a shared PTS epoch.
struct PlaybackClock {
    std::atomic<double> basePts{0.0};
    std::atomic<int64_t> baseWallNs{0};  // steady_clock ns; 0 = stopped/frozen
    std::atomic<bool> running{false};

    static int64_t nowNs() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    void start(double pts) {
        basePts.store(pts);
        baseWallNs.store(nowNs());
        running.store(true);
    }
    void freeze() {
        if (!running.exchange(false)) return;
        const int64_t w = baseWallNs.exchange(0);
        if (w != 0) {
            basePts.store(basePts.load() + static_cast<double>(nowNs() - w) / 1e9);
        }
    }
    void resume() {
        if (running.exchange(true)) return;
        baseWallNs.store(nowNs());
    }
    void stopAt(double pts) {  // stands at `pts` until start() or resume()
        running.store(false);
        baseWallNs.store(0);
        basePts.store(pts);
    }
    void reset() {
        running.store(false);
        baseWallNs.store(0);
        basePts.store(0.0);
    }
    double now() const {
        const int64_t w = baseWallNs.load();
        if (w == 0) return basePts.load();
        return basePts.load() + static_cast<double>(nowNs() - w) / 1e9;
    }
};


// ---- Frame-packing SEI (H.264 / H.265 payload 45) -------------------------------------------------
// Frame-sequential 3D can be marked only inside the video stream: a "frame packing arrangement" SEI with
// type 5 (temporal interleaving). Hardware decoders don't report it, so the first packets are read here.
namespace fpsei {

struct Bits {
    const std::vector<uint8_t>& d;
    size_t pos = 0;  // in bits
    explicit Bits(const std::vector<uint8_t>& data) : d(data) {}
    bool more() const { return pos < d.size() * 8; }
    uint32_t bit() {
        if (!more()) return 0;
        const uint32_t b = (d[pos >> 3] >> (7 - (pos & 7))) & 1u;
        ++pos;
        return b;
    }
    uint32_t bits(int n) {
        uint32_t v = 0;
        while (n-- > 0) v = (v << 1) | bit();
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (more() && bit() == 0 && zeros < 31) ++zeros;
        return (1u << zeros) - 1u + bits(zeros);
    }
};

// NAL payload without emulation-prevention bytes (00 00 03 -> 00 00).
inline std::vector<uint8_t> rbsp(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        out.push_back(p[i]);
    }
    return out;
}

// One SEI NAL (header removed): 1 = frame-sequential (rightFirst set), 0 = another packing, -1 = none.
inline int scanSei(const std::vector<uint8_t>& r, bool& rightFirst) {
    size_t i = 0;
    while (i + 2 <= r.size() && r[i] != 0x80) {
        uint32_t type = 0, size = 0;
        while (i < r.size() && r[i] == 0xFF) type += 255, ++i;
        if (i >= r.size()) break;
        type += r[i++];
        while (i < r.size() && r[i] == 0xFF) size += 255, ++i;
        if (i >= r.size()) break;
        size += r[i++];
        if (i + size > r.size()) break;
        if (type == 45) {
            std::vector<uint8_t> payload(r.begin() + static_cast<long>(i), r.begin() + static_cast<long>(i + size));
            Bits b(payload);
            b.ue();                       // frame_packing_arrangement_id
            if (b.bit()) return -1;       // cancel flag
            const uint32_t arrangement = b.bits(7);
            b.bit();                      // quincunx_sampling_flag
            const uint32_t interp = b.bits(6);  // 1: frame 0 is left, 2: frame 0 is right
            if (arrangement != 5) return 0;
            rightFirst = interp == 2;
            return 1;
        }
        i += size;
    }
    return -1;
}

// A packet (length-prefixed when lenSize > 0, else Annex B start codes).
inline int scanPacket(const uint8_t* d, size_t n, int lenSize, bool hevc, bool& rightFirst) {
    auto nal = [&](const uint8_t* p, size_t len) {
        if (len < 3) return -1;
        const int hdr = hevc ? 2 : 1;
        const int t = hevc ? (p[0] >> 1) & 0x3f : p[0] & 0x1f;
        const bool sei = hevc ? (t == 39 || t == 40) : t == 6;
        if (!sei) return -1;
        return scanSei(rbsp(p + hdr, len - static_cast<size_t>(hdr)), rightFirst);
    };
    if (lenSize > 0) {
        size_t i = 0;
        while (i + static_cast<size_t>(lenSize) <= n) {
            size_t len = 0;
            for (int k = 0; k < lenSize; ++k) len = (len << 8) | d[i + static_cast<size_t>(k)];
            i += static_cast<size_t>(lenSize);
            if (len == 0 || i + len > n) break;
            const int r = nal(d + i, len);
            if (r >= 0) return r;
            i += len;
        }
        return -1;
    }
    size_t i = 0;
    auto start = [&](size_t at) { return at + 3 <= n && d[at] == 0 && d[at + 1] == 0 && d[at + 2] == 1; };
    while (i + 3 <= n && !start(i)) ++i;
    while (i + 3 <= n) {
        const size_t b = i + 3;
        size_t e = b;
        while (e + 3 <= n && !start(e)) ++e;
        size_t end = e + 3 <= n ? e : n;
        while (end > b && d[end - 1] == 0) --end;  // trailing zero of a 4-byte start code
        const int r = nal(d + b, end - b);
        if (r >= 0) return r;
        i = e;
    }
    return -1;
}

}  // namespace fpsei

// ---- Interlaced H.264 behind the decoder choice (decoder_policy.hpp section 8) ---------------------
// The sequence parameters say whether the stream is interlaced (frame_mbs_only_flag = 0). They are
// read here, before any decoder is opened: from the extradata (MP4 / MKV carry the SPS in avcC),
// else from the first packets (MPEG-TS: Annex B), then back to the start - never by opening and
// closing a hardware decoder to find out.
namespace h264scan {

// The first readable SPS of the first packets, then back to the start (by decoding time: a transport
// stream is searched by it, and it lies before the first picture's time when there are B-frames).
// Seekable sources only. False when none came up.
bool inFirstPackets(AVFormatContext* fmt, int videoStream, int lenSize, h264sps::SpsInfo& out) {
    AVStream* stream = fmt->streams[videoStream];
    if (fmt->pb == nullptr || (fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0) return false;
    AVPacket* pk = av_packet_alloc();
    if (pk == nullptr) return false;
    bool found = false;
    int videoPackets = 0;
    int64_t firstDts = AV_NOPTS_VALUE;
    for (int k = 0; k < 120 && videoPackets < 12 && !found; ++k) {
        if (av_read_frame(fmt, pk) < 0) break;
        if (pk->stream_index == videoStream) {
            ++videoPackets;
            if (pk->dts != AV_NOPTS_VALUE && (firstDts == AV_NOPTS_VALUE || pk->dts < firstDts)) firstDts = pk->dts;
            h264sps::forEachNalUnit(lenSize, pk->data, static_cast<size_t>(pk->size),
                                    [&](const uint8_t* nal, size_t n) {
                                        if (!found && (nal[0] & 0x1f) == 7) found = h264sps::parseSps(nal, n, out);
                                    });
        }
        av_packet_unref(pk);
    }
    av_packet_free(&pk);
    int64_t back = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
    if (firstDts != AV_NOPTS_VALUE) back = std::min(back, firstDts);
    av_seek_frame(fmt, videoStream, back, AVSEEK_FLAG_BACKWARD);
    return found;
}

}  // namespace h264scan

struct MediaEngine::Impl {
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    SwsContext* sws = nullptr;
    std::vector<uint8_t> uvPad;  // (decode thread) an odd-sized frame's padded NV12 chroma plane
    AVIOContext* avio = nullptr;
    std::unique_ptr<VaultAvio> vaultIo;  // encrypted vault file (decrypting reader)
    // The playing file's read-ahead (network shares). A gapless track change swaps the object (the
    // decode thread, under readerMutex), so other threads reach it only under that lock.
    std::unique_ptr<ReadAhead> remoteReader = std::make_unique<ReadAhead>();
    std::mutex readerMutex;
    void abortReader() {
        std::lock_guard<std::mutex> lk(readerMutex);
        remoteReader->abort();
    }
    std::atomic<bool> networkSource{false};  // a network file is open (netplay: playing = reading packets)
    int videoStream = -1;
    int width = 0;
    int height = 0;
    float pixelAspect = 1.0f;
    double duration = 0.0;
    double frameRate = 0.0;
    double videoStartTime = 0.0;  // the video stream's start_time in seconds (frame numbers count from it)
    // Inside the engine every time is the file's own clock (packets, clocks, seek targets, subtitle cues).
    // Outside, time counts from the first picture: the public functions translate (file_clock.hpp).
    // 0 for ordinary files. Set by open() before the threads start.
    std::atomic<double> fileStart{0.0};
    double toFileClock(double seconds) const { return seconds + fileStart.load(std::memory_order_relaxed); }
    double fromFileClock(double clock) const {
        const double start = fileStart.load(std::memory_order_relaxed);
        return start > 0.0 ? std::max(0.0, clock - start) : clock;  // (before the first picture the clock is 0)
    }
    bool httpSource = false;  // http(s): FFmpeg reconnects; read errors are retried here too
    int readRetries = 0;
    AVRational timeBase{1, 1};
    int drmDiag = 0;
    // codecName, hwBlockedBy and lastError change on the decode thread too (a hardware session that
    // stops): written and read under statusMutex once the decode thread runs.
    mutable std::mutex statusMutex;
    std::string codecName;
    std::string hwBlockedBy;  // who else held the hardware decoder when it was refused
    const AVCodec* videoDecoder = nullptr;  // retained for reopen-on-seek
    bool decoderDrm = false;                // apply drm_prime opts on reopen
    bool highBitDepth = false;              // 10-bit source (capture buffer limits)
    // The hardware decoder failure breaker (decode thread). A V4L2 session the firmware refuses
    // fails only at its first packets, after avcodec_open2 succeeded: it then takes packets and gives
    // no picture, or logs POLLERR for each one.
    std::atomic<uint32_t> pollErrs{0};           // FFmpeg "POLLERR" lines on this engine's decode thread
    std::atomic<bool> decoderFailed{false};      // given up: no picture, lastError says why
    std::atomic<uint32_t> decoderSwitches{0};    // decoder changed or given up while playing
    bool reducedBuffers = false;                 // the retry with fewer capture buffers was made
    int hwTrips = 0;                             // sessions that stopped in this file
    bool swFallbackAllowed = false;              // software can take over at this size
    // Hardware decode errors (frames the driver flagged, AVERROR_INVALIDDATA): enough of them in a
    // short time reopen the video in software, once per open (decoder_policy.hpp). Decode thread only,
    // except startOpen() in open(), before the thread runs.
    decoder_policy::HwErrorFallback errorFallback;
    std::string hwBanKey;                        // the path as opened: banned from hardware after a fallback
    // Frame-sequential 3D (FS3D): left and right views alternate frame by frame (e.g. 48 fps = 24 per
    // eye). The decode thread pairs them into one full side-by-side frame, so the rest of the player
    // sees a 2x-wide SBS video at half the frame rate.
    bool frameSeq = false;
    bool frameSeqRightFirst = false;  // Matroska block_rl / inverted side data
    int frameSeqMode = -1;            // -1 detect, 0 off, 1 on (manual choice)
    long long softwareUpTo = 0;       // setSoftwareDecodeUpTo: software for a video of at most this many pixels
    double frameSeqFps = 0.0;         // the file's frame rate (both views)
    double frameSeqStart = 0.0;       // stream start: frame parity is counted from here
    // Interlaced H.264 (decoder_policy.hpp section 8): the sequence parameters said so at open
    // (frame_mbs_only_flag = 0), with their coded size; the decoder choice reads it before any
    // decoder is opened.
    bool h264Interlaced = false;
    int h264CodedWidth = 0;
    int h264CodedHeight = 0;
    // HDR to SDR (docs/HDR_TO_SDR.md section 6): the stream's tags at open (the SEI scan may
    // correct the transfer), the peak fixed at open or at the first software frame, and Dolby
    // Vision without a base layer (not converted, whatever the other tags say).
    HdrInfo streamHdr;
    bool hdrPeakFixed = false;  // the first software frame had its chance to give the peak
    int hdrPeakSource = 0;      // 0 = default 1000, 1 = container, 2 = SEI scan, 3 = first frame
    bool dvNoBase = false;
    int captureBuffers = 0;                 // num_capture_buffers for reopen
    std::atomic<uint64_t> decodedCount{0};

    std::vector<MediaEngine::StreamInfo> videoStreamList;
    std::vector<MediaEngine::StreamInfo> audioStreamList;
    // Subtitles. Embedded text tracks are decoded on the decode thread as their packets pass by; .srt
    // files next to the video are read whole when chosen.
    struct SubCue {
        double start = 0.0, end = 0.0;
        std::string text;
        // Text cues, for libass: the same line(s) as FFmpeg's ASS events (styling kept), one per row,
        // and the end the track gives (`end` is cut to 20 s for the plain lines).
        std::string ass;
        double textEnd = 0.0;
        // A picture cue (text empty): run-length packed (count, pixel) pairs of RGBA pixels, row after
        // row. Subtitle pictures are mostly transparent, so a whole film's worth stays small.
        std::vector<uint32_t> rle;
        uint64_t picId = 0;
        int canvasW = 0, canvasH = 0, x = 0, y = 0, w = 0, h = 0;
        bool open = false;  // no end given: shown until the track's next entry (Blu-ray subtitles)
    };
    // Makes a cue from a decoded subtitle (text lines, or its picture). False: nothing to show in it.
    static bool cueFromSubtitle(const AVCodecContext* ctx, const AVSubtitle& sub, double start, double packetLen,
                                int fallbackW, int fallbackH, SubCue& cue);
    // A new entry of the track at `t` ends what was shown without an end of its own.
    static bool readSubtitleFileAv(const std::string& path, int fallbackW, int fallbackH, std::vector<SubCue>& out);
    // The same for a file that is already in memory (`fileName`: only its extension is used).
    static bool readSubtitleDataAv(const std::string& data, const std::string& fileName, int fallbackW, int fallbackH,
                                   std::vector<SubCue>& out);
    // Every entry of an opened subtitle file as a cue; closes `fmt`. `path` is only named in a warning.
    static bool readSubtitleFormat(AVFormatContext* fmt, const std::string& path, int fallbackW, int fallbackH,
                                   std::vector<SubCue>& out);
    template <typename Cues> static void closeOpenCues(Cues& cues, double t) {
        for (SubCue& c : cues) {
            // (stays "open": an earlier entry fetched later, after a seek, still shortens it)
            if (c.open && c.start + 0.001 < t) c.end = std::min(c.end, t);
        }
    }
    mutable std::shared_ptr<const MediaEngine::SubtitlePicture> subPicShown;  // the last one unpacked (subMutex)
    std::vector<MediaEngine::StreamInfo> subtitleStreamList;
    std::vector<std::string> subtitleFiles;      // sidecar file paths (index - kExternalSubtitleBase)
    // Sidecars that were handed over as bytes (addSubtitleData), by their place in subtitleFiles, which
    // then holds only a name for the extension.
    std::unordered_map<size_t, std::shared_ptr<const std::string>> subtitleData;
    std::atomic<int> subtitleStream{-1};         // container index, an external index, or -1 = off
    mutable std::mutex subMutex;
    std::deque<SubCue> subCues;                  // embedded: around the playback position
    std::vector<SubCue> subFileCues;             // external: the whole file, sorted
    AVCodecContext* subCodec = nullptr;          // decode thread only
    int subCodecStream = -1;
    void decodeSubtitle(const AVPacket* packet);
    // Text tracks drawn by libass (null: plain lines, drawn by the renderer's own font). subMutex.
    std::shared_ptr<SubtitleText> subText;
    std::atomic<int> subFrameW{1920}, subFrameH{1080};  // the visible picture's shape (setSubtitleFrame)
    static void feedSubtitleText(SubtitleText& text, const SubCue& cue);
    // Sets libass up for the chosen track when it is a text track (`text` stays null otherwise, or
    // without libass). `file`: the cues of a subtitle file read through FFmpeg.
    void prepareSubtitleText(int index, const std::vector<SubCue>& file, std::shared_ptr<SubtitleText>& text);
    // Every entry of the chosen embedded track goes through here (decode thread and catch-up reader).
    // has: the entry shows something (`cue`); else it only ends what was on. gen: the catch-up
    // reader's request (dropped when a seek or track switch came after it); 0 = the decode thread.
    void addSubtitleEntry(int stream, uint64_t gen, bool has, SubCue&& cue, double start);
    uint64_t subGen = 1;          // subMutex; counts seeks and track switches
    std::deque<double> subMarks;  // subMutex; when the track's latest entries began (each ends an open picture)
    // After a seek or a track switch the subtitles that began before the playback position are
    // missing: the decode thread only sees packets from there on. A reader of its own on the same file
    // fetches them. It reads nothing but the chosen subtitle stream, around the position, and never
    // holds playback up: its thread is not waited for (a read on a dead connection may hang).
    struct SubCatchUp {
        std::mutex mutex;
        std::condition_variable wake;
        Impl* owner = nullptr;            // null once the engine closed the file (mutex)
        std::atomic<bool> quit{false};
        std::atomic<uint64_t> newest{0};  // the latest request: work for an older one is given up
        struct Job {
            uint64_t serial = 0;
            uint64_t gen = 0;             // subGen when it was asked for
            int stream = -1;
            int codecId = 0;
            bool text = false;
            double position = 0.0;        // playback position
            double ahead = 0.0;           // also this far past it (what the decode thread already went by)
        };
        Job job;                          // mutex
        uint64_t taken = 0;               // mutex; the request the thread has picked up
        std::string path;
        bool network = false;             // fewer bytes may be spent
        int fallbackW = 0, fallbackH = 0;
    };
    std::mutex subCatchMutex;
    std::shared_ptr<SubCatchUp> subCatch;  // subCatchMutex
    std::string sourcePath;                // what open() was given
    void requestSubtitleCatchUp(double position, double ahead);
    void stopSubtitleCatchUp();
    static void subtitleCatchUpLoop(std::shared_ptr<SubCatchUp> st);
    static void subtitleCatchUpJob(SubCatchUp& st, const SubCatchUp::Job& job, AVFormatContext* f, AVPacket* pk,
                                   std::map<int, bool>& indexed);
    int preferredVideoStream = -1;  // container index to force, or -1 = auto
    int preferredAudioStream = -1;
    std::string preferredLanguage;  // ISO code to auto-pick audio, or empty

    int audioStream = -1;
    AVCodecContext* audioCodec = nullptr;
    SwrContext* swr = nullptr;
    // What swr was set up for; decoded frames can differ (DTS-HD / TrueHD after a seek).
    AVChannelLayout swrInLayout{};
    int swrInFormat = -1;
    int swrInRate = 0;
    AVRational audioTimeBase{1, 1};
    bool audioEnabled = false;
    static constexpr int kOutSampleRate = 48000;
    static constexpr int kOutChannels = 2;
    std::atomic<double> masterClock{0.0};
    // Audio files: old-track time = playClock + this while a gapless change is pending (heardPosition), and
    // the measured output latency the clock does not cover (audioThreadLoop, every 2 s).
    std::atomic<double> audioClockShift{0.0};
    std::atomic<double> audioOutputSkew{0.0};
#ifdef PIXELVR_HAVE_PULSE
    pa_simple* pa = nullptr;
    struct AudioChunk {
        std::vector<uint8_t> pcm;
        double pts = -1.0;
        double duration = 0.0;
        uint32_t track = 0;  // trackSerial when it was decoded (a gapless change starts a new number)
    };
    std::mutex audioMutex;
    std::condition_variable audioCv;
    std::deque<AudioChunk> audioQueue;
    // Audio files: set by a seek (with the queue cleared) so the first chunk
    // queued afterwards re-anchors the clock and settles the display, even when
    // the target is near where the clock restarted. Guarded by audioMutex.
    bool audioReanchor = false;
    std::thread audioThread;
#endif

    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> openAborted{false};
    std::atomic<bool> closing{false};  // close() waits for the decode thread: its read gives up (a live stream without news)
    decoder_policy::OpenClaim openClaim;
    std::atomic<bool> eof{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> muted{false};  // audio keeps its clock but plays silence
    std::atomic<double> seekTarget{-1.0};  // >= 0 requests a seek (seconds)
    // What position() reports from seek() until the first frame decoded at the
    // new position is shown (-1 = report masterClock), so the time never flicks
    // back to the old position while the seek is throttled, the decoder reopens
    // or the frames before the target are decoded and dropped. Written under
    // `mutex`, together with the two serials that tell whether the frame being
    // shown comes from the newest requested seek.
    std::atomic<double> displayPos{-1.0};
    std::atomic<int64_t> stepResumeTicks{AV_NOPTS_VALUE};  // exact anchor for Play after a step
    uint64_t seekSerial = 0;     // guarded by mutex; seek() requests so far
    uint64_t appliedSerial = 0;  // guarded by mutex; requests the decode thread applied
    std::atomic<bool> releaseReq{false};   // ask the consumer to free held frames
    std::condition_variable releaseCv;     // consumer signals release complete
    std::condition_variable queueCv;       // a queue slot freed / seek / stop

    // Decoded video frames awaiting display, ordered by PTS. The render thread
    // selects the frame matching the master clock each vsync (dropping late
    // frames, holding early ones) so presentation is phase-locked to the
    // compositor instead of the decode cadence. Audio still paces the decode
    // loop and drives masterClock; video is scheduled on the consumer side.
    std::mutex mutex;
    std::deque<VideoFrame> swQueue;      // CPU frames, guarded by mutex
    std::deque<DrmVideoFrame> drmQueue;  // dma-buf frames, guarded by mutex
    uint64_t serial = 0;                 // guarded by mutex; last frame id
    bool primed = false;                 // guarded by mutex; first frame shown?
    // The shown frame, independent of how far decode/audio ran ahead of the renderer.
    std::atomic<double> shownPts{NAN};
    int64_t shownTicks = AV_NOPTS_VALUE;  // mutex; paired video uses its first eye's timestamp
    AVCodecID stepCodec = AV_CODEC_ID_NONE;  // set at open, immutable while playing
    bool stepSupported = false;
    FrameStepStatus stepStatus = FrameStepStatus::Idle;  // remaining step state guarded by mutex
    int stepDirection = 0;
    bool stepped = false;
    bool stepNeedsSoftware = false;  // the playback queue cannot continue from the shown picture
    std::atomic<bool> stepUsesSoftware{false};  // select the CPU presentation path during a software step
    std::chrono::steady_clock::time_point stepDeadline;
    std::unique_ptr<FrameStepWorker> stepWorker;
    // Live scrub: playback is held (paused) from beginScrub() to endScrub(); paused() reports the
    // state from before. Previews run on stepWorker as a step with direction 0 (stepIsPreview).
    std::atomic<bool> scrubActive{false};
    std::atomic<bool> scrubWasPlaying{false};
    double scrubStartPos = 0.0;      // guarded by mutex
    bool stepIsPreview = false;      // guarded by mutex
    // Hardware scrub previews (decoder_policy.hpp section 5): the gesture's path (ScrubPath, chosen in
    // beginScrub, Software again after any trouble), the request the decode thread serves next, and why
    // the session cannot take previews right now (kept current by the decode thread; nullptr: it can).
    std::atomic<int> scrubPath{0};
    std::atomic<const char*> scrubHwRefusalNow{"no picture yet"};
    int scrubPathMode = 0;           // setScrubPathMode (tests)
    struct HwScrubRequest {
        int64_t anchor = 0;
        bool rest = false;
        uint64_t gesture = 0;        // scrubGesture it belongs to
        bool pending = false;        // not yet taken by the decode thread
        bool inFlight = false;       // taken, not answered yet
        bool sameReady = false;      // answered "nothing new": the screen's next poll finishes the step
        uint64_t id = 0;             // scrubPreview() counts them (hwScrubSeq): an answer is for this one only
        std::chrono::steady_clock::time_point askedAt{};
    };
    HwScrubRequest hwScrubReq;       // guarded by mutex
    uint64_t hwScrubSeq = 0;         // guarded by mutex
    uint64_t scrubGesture = 0;       // guarded by mutex; beginScrub() counts them
    MediaEngine::ScrubStats scrubStatsNow;  // guarded by mutex
    bool hwPreviewPushing = false;   // decode thread: the frame being queued is a preview (kept by pushDrm)
    uint64_t hwPreviewPushId = 0;    // decode thread: the request that preview answers
    // The screen still waits for the answer to hardware request `id` (mutex held). A request that ran
    // past the screen's deadline (failed), or one a newer request replaced, is answered by nobody: its
    // picture would otherwise answer the next request and leave that one's picture stuck in the queue.
    bool hwPreviewCurrentLocked(uint64_t id) const {
        return id != 0 && hwScrubReq.id == id && hwScrubReq.inFlight && !hwScrubReq.pending && stepIsPreview &&
               stepStatus == FrameStepStatus::Busy;
    }
    bool dropStalePreview() const { return hwPreviewPushing && !hwPreviewCurrentLocked(hwPreviewPushId); }
    // Playback frames are not queued while hardware previews own the session (their capture buffers
    // would stay out of the decoder); the release seek starts playback again from scratch.
    bool dropPlaybackFrames() const {
        return scrubActive.load() && scrubPath.load() == static_cast<int>(decoder_policy::ScrubPath::Hardware) &&
               !hwPreviewPushing;
    }
    // A preview reached the screen: the gesture's numbers.
    void notePreviewShownLocked() {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hwScrubReq.askedAt).count();
        ++scrubStatsNow.previews;
        scrubStatsNow.sumMs += ms;
        scrubStatsNow.maxMs = std::max(scrubStatsNow.maxMs, ms);
    }
    // A preview that cannot be made: failed, without switching the screen to the CPU path.
    void failPreviewLocked() {
        stepStatus = FrameStepStatus::Failed;
        hwScrubReq.inFlight = false;  // (a hardware answer still coming is dropped: hwPreviewCurrentLocked)
        hwScrubReq.sameReady = false;
        ++scrubStatsNow.failed;
    }
    // Hands the preview in flight (if any) to the software step decoder.
    void previewOnSoftwareLocked(int64_t anchor, bool rest) {
        if (!stepWorker) {
            const FrameStepWorker::Source source{sourcePath, videoStream, timeBase, stepCodec,
                                                 frameSeq ? frameSeqFps : 0.0, frameSeqStart, frameSeqRightFirst};
            stepWorker = std::make_unique<FrameStepWorker>(source);
        }
        stepUsesSoftware.store(true);
        stepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        stepWorker->request(anchor, 0, stepDeadline, rest);
    }
    // The gesture goes on with the software decoder (decode thread or beginScrub; mutex held). A request
    // the session has not answered goes there too, so no preview is lost.
    void scrubToSoftwareLocked(const char* why) {
        scrubPath.store(static_cast<int>(decoder_policy::ScrubPath::Software));
        scrubStatsNow.hardware = false;
        scrubStatsNow.why = why;
        if (hwScrubReq.pending || hwScrubReq.inFlight) {
            hwScrubReq.pending = hwScrubReq.inFlight = false;
            if (stepIsPreview && stepStatus == FrameStepStatus::Busy) {
                if (scrubPathMode == 1) {
                    failPreviewLocked();  // (hardware only: no fallback)
                } else {
                    ++scrubStatsNow.handedOver;
                    previewOnSoftwareLocked(hwScrubReq.anchor, hwScrubReq.rest);
                }
            }
        }
    }
    // Frame steps on the hardware session (decoder_policy.hpp section 6). From a pause's first step on that
    // is decided for the hardware, the decode thread owns the session ("step mode", serveHwStep) until
    // Play, a seek, a scrub or close; it answers each request with one picture in the queue (any
    // timestamp: latestFrame / latestDrmFrame take it as the answer). stepHwRefusalNow: why the session
    // cannot take steps right now (kept current by the decode thread; nullptr: it can).
    std::atomic<bool> hwStepMode{false};
    // Play was pressed in step mode: the decode thread goes on where the session stands, or seeks to the shown
    // picture (playAfterSteps; decoder_policy.hpp section 6b). Set and cleared under `mutex`, step mode is on.
    std::atomic<bool> hwStepPlay{false};
    // After that, with no picture ready yet: the clock (and so the sound) stands at the shown picture until
    // the next one is queued (the consumer lets it go, releaseClockHoldLocked).
    std::atomic<bool> clockHold{false};
    double clockHoldPts = 0.0;       // mutex
    std::atomic<const char*> stepHwRefusalNow{"no picture yet"};
    // Decode thread: refreshes stepHwRefusalNow (set by decodeLoop; called at the loop's top and before every
    // queued picture, so a decode thread waiting for room in the queue keeps it current; takes no lock).
    std::function<void()> refreshStepRefusal;
    int stepPathMode = 0;            // mutex; setStepPathMode (tests)
    std::atomic<bool> stepForceHandOver{false};  // forceStepHandOverForTest (tests): the next jump hands over
    uint64_t hwStepEpoch = 0;        // mutex; step-mode entries (the decode thread starts each one afresh)
    struct HwStepRequest {
        int direction = 0;
        int64_t from = AV_NOPTS_VALUE;  // the shown picture's timestamp when asked
        bool pending = false;           // not yet taken by the decode thread
        bool inFlight = false;          // taken, not answered yet
        uint64_t id = 0;
        std::chrono::steady_clock::time_point askedAt{};
    };
    HwStepRequest hwStepReq;         // mutex
    std::atomic<bool> hwStepWaiting{false};  // hwStepReq is pending (a scan running ahead looks between packets)
    std::atomic<double> stepHoldMs{step_stock::kFastestStepMs};  // FrameStepState::holdIntervalMs
    uint64_t hwStepSeq = 0;          // mutex
    // Playback frames decoded after the shown one when step mode began: they go into the step window
    // (mutex; the decode thread takes them; pushDrm / pushFrame put frames here while step mode runs).
    std::deque<DrmVideoFrame> stepCarryDrm;
    std::deque<VideoFrame> stepCarrySw;
    MediaEngine::StepStats stepStatsNow;  // mutex
    std::atomic<double> stepBudget{0.0};  // setStepDecodeBudget
    std::atomic<uint32_t> hwOpens{0};     // decoderOpenCount
    // Decode thread: while stepPacking, process_video's packed picture lands here instead of the queue.
    bool stepPacking = false;
    bool stepPackedDrmOk = false;
    bool stepPackedCpuOk = false;
    DrmVideoFrame stepPackedDrm;
    VideoFrame stepPackedCpu;
    // The step request `id` is still waited for (mutex held).
    bool hwStepCurrentLocked(uint64_t id) const {
        return id != 0 && hwStepReq.id == id && hwStepReq.inFlight && !hwStepReq.pending && hwStepMode.load() &&
               stepStatus == FrameStepStatus::Busy && !stepIsPreview && !stepUsesSoftware.load();
    }
    void dropStepCarryLocked() {
        for (DrmVideoFrame& f : stepCarryDrm) {
            if (f.fd >= 0) ::close(f.fd);
        }
        stepCarryDrm.clear();
        stepCarrySw.clear();
    }
    // A pause's first hardware step: the frames decoded ahead go to the step window, the picture on the
    // screen stays (the renderer holds it).
    void enterHwStepModeLocked() {
        hwStepMode.store(true);
        ++hwStepEpoch;
        hwStepReq = {};
        hwStepWaiting.store(false);
        stepHoldMs.store(step_stock::kFastestStepMs);
        stepStatsNow.hardware = true;
        stepStatsNow.why.clear();
        dropStepCarryLocked();
        for (DrmVideoFrame& f : drmQueue) stepCarryDrm.push_back(std::move(f));
        for (VideoFrame& f : swQueue) stepCarrySw.push_back(std::move(f));
        drmQueue.clear();
        swQueue.clear();
        queueCv.notify_all();  // (a decoder waiting for a slot puts its frame into the carry instead)
    }
    // Step mode ends (the decode thread releases the window before anything else).
    void endHwStepModeLocked() {
        hwStepMode.store(false);
        hwStepPlay.store(false);
        hwStepReq = {};
        hwStepWaiting.store(false);
        dropStepCarryLocked();
    }
    // The step in flight goes to the software step decoder (backward, and forward from a picture the
    // playback decoder cannot continue from), as before 2026-12-21.
    void stepOnSoftwareLocked(int64_t from, int direction) {
        if (!stepWorker) {
            const FrameStepWorker::Source source{sourcePath, videoStream, timeBase, stepCodec,
                                                 frameSeq ? frameSeqFps : 0.0, frameSeqStart, frameSeqRightFirst};
            stepWorker = std::make_unique<FrameStepWorker>(source);
        }
        stepUsesSoftware.store(true);
        stepWorker->request(from, direction, stepDeadline);
    }
    static constexpr std::size_t kMaxQueue = 6;
    std::size_t maxQueue = kMaxQueue;    // effective cap; reduced for huge frames
    std::atomic<bool> usingDrm{false};
    PlaybackClock playClock;  // video-epoch clock, anchored on the first frame
    // Audio files: no video decoder; audio anchors the clock and the screen
    // shows a still "now playing" card (cover art), delivered once.
    bool audioOnly = false;
    std::atomic<uint64_t> lateCount{0};
    std::atomic<uint64_t> clockWaitCount{0};
    FormatHint formatHint;
    ChapterList chapters;
    std::string lastError;  // set when open() fails, or the decoder gives up while playing (statusMutex)
    void setLastError(std::string text) {
        std::lock_guard<std::mutex> lock(statusMutex);
        lastError = std::move(text);
    }
    AudioTags tags;
    std::atomic<float> volume{1.0f};
    VideoFrame card;
    bool cardPending = false;  // guarded by mutex
    // R5: the cover picture of the open audio track and its serial (mutex; takeCoverPicture).
    CoverPic coverPic;
    uint64_t coverPicSerial = 0;
    void setCoverPicLocked(CoverPic pic) {
        coverPic = std::move(pic);
        ++coverPicSerial;
    }
    // MU1 stage 6 (now playing): the format line (statusMutex, like codecName), the lyrics and
    // whether the card carries a cover (mutex), and the late share lookups (folder cover, sidecar
    // .lrc) whose results the frame thread drains from `extras` while the generation matches.
    std::string audioFormatLine;      // statusMutex
    LyricsData lyrics;                // mutex
    std::atomic<uint64_t> lyricsSerial{0};
    bool cardHasCover = false;        // (open thread writes, frame thread reads after open, like tags)
    std::shared_ptr<AudioExtras> extras = std::make_shared<AudioExtras>();
    std::shared_ptr<LateExtrasWorker> extrasWorker;  // workerMutex
    // Bumped on every open / close / track change: a late lookup in flight discards its result.
    void bumpExtrasGeneration() {
        std::lock_guard<std::mutex> lk(extras->mutex);
        ++extras->generation;
        extras->coverReady = false;
        extras->lyricsReady = false;
    }
    // Posts a share lookup for the current track (folder cover / sidecar .lrc). Non-blocking;
    // remote paths only, never private ones. The worker waits for the network to be idle.
    void postLateExtras(const std::string& path, bool needCover, bool needLyrics) {
        if (path.empty() || !isRemotePath(path) || mediaPathPrivate(path)) return;
        if (!needCover && !needLyrics) return;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lk(extras->mutex);
            gen = extras->generation;
        }
        std::shared_ptr<LateExtrasWorker> w;
        {
            std::lock_guard<std::mutex> lk(workerMutex);
            if (!extrasWorker) {
                extrasWorker = std::make_shared<LateExtrasWorker>();
                std::thread(&LateExtrasWorker::run, extrasWorker).detach();
            }
            w = extrasWorker;
        }
        LateExtrasWorker::Job job;
        job.extras = extras;
        job.generation = gen;
        job.path = path;
        job.needCover = needCover;
        job.needLyrics = needLyrics;
        {
            std::lock_guard<std::mutex> lk(w->mutex);
            w->jobs.push_back(std::move(job));
        }
        w->cv.notify_one();
    }
    // Frame thread, impl_->mutex held: takes a late folder cover into the card.
    void drainLateCoverLocked() {
        std::lock_guard<std::mutex> lk(extras->mutex);
        if (!extras->coverReady) return;
        extras->coverReady = false;
        if (extras->coverGeneration != extras->generation) return;  // stale (track changed meanwhile)
        card = std::move(extras->card);
        card.serial = ++serial;
        cardPending = true;
        cardHasCover = true;
        setCoverPicLocked(std::move(extras->cover));
    }
    // Frame thread, impl_->mutex held: takes late lyrics.
    void drainLateLyricsLocked() {
        std::lock_guard<std::mutex> lk(extras->mutex);
        if (!extras->lyricsReady) return;
        extras->lyricsReady = false;
        if (extras->lyricsGeneration != extras->generation) return;
        lyrics = std::move(extras->lyrics);
        lyricsSerial.fetch_add(1);
    }

    // --- Gapless music (prepareNext) ---
    std::mutex nextMutex;
    std::shared_ptr<AudioSource> next;       // nextMutex: being prepared / ready / committed
    std::mutex workerMutex;
    std::shared_ptr<NextWorker> worker;      // workerMutex; started on first use
    void postJob(std::function<void()> job) {
        std::shared_ptr<NextWorker> w;
        {
            std::lock_guard<std::mutex> lk(workerMutex);
            if (!worker) {
                worker = std::make_shared<NextWorker>();
                std::thread(&NextWorker::run, worker).detach();
            }
            w = worker;
        }
        {
            std::lock_guard<std::mutex> lk(w->mutex);
            w->jobs.push_back(std::move(job));
        }
        w->cv.notify_one();
    }
    // Frees a source on the worker (never on the frame thread: closing a network file joins threads).
    void dispose(std::shared_ptr<AudioSource> src) {
        if (!src) return;
        src->stop();
        postJob([src = std::move(src)]() mutable { src.reset(); });
    }
    // The old track after a change, until the new one is heard (a seek before that goes back to it).
    std::shared_ptr<AudioSource> retired;    // decode thread
    // The interrupt flag a gapless source's format was opened with (AudioSource::ioAbort): kept while
    // the decode thread plays that format, freed after it (null for a format open() made).
    std::shared_ptr<std::atomic<bool>> formatIoAbort;
    std::atomic<bool> uncommitReq{false};  // cancelNext of a committed change (decode thread undoes it)
    static constexpr double kAudioAheadSec = 1.5;  // audio files: decoded sound queued ahead of playback
    std::shared_ptr<AudioSource> announced;  // the change on its way to the app (mutex)
    std::atomic<uint32_t> trackSerial{0};    // written by the decode thread
    double srcDuration = 0.0;                // the decoded file's length (decode thread; `duration` is the app's)
#ifdef PIXELVR_HAVE_PULSE
    std::function<void(const int16_t*, size_t)> testSink = newEngineSinkForTest;  // setAudioSinkForTest
#endif
    static int engineInterrupt(void* opaque) {
        const auto* im = static_cast<const MediaEngine::Impl*>(opaque);
        return im->openAborted.load(std::memory_order_relaxed) || im->closing.load(std::memory_order_relaxed) ? 1 : 0;
    }

    ~Impl() {
        teardown();
        dropGapless();
        {
            std::lock_guard<std::mutex> lk(extras->mutex);
            extras->stop = true;
            ++extras->generation;  // (a late share lookup in flight discards its result)
        }
        std::lock_guard<std::mutex> lk(workerMutex);
        if (worker) {
            {
                std::lock_guard<std::mutex> wl(worker->mutex);
                worker->quit = true;  // (it finishes the jobs it has, then ends)
            }
            worker->cv.notify_all();
        }
        if (extrasWorker) {
            {
                std::lock_guard<std::mutex> wl(extrasWorker->mutex);
                extrasWorker->quit = true;  // (a job in flight ends at its next stale() check)
            }
            extrasWorker->cv.notify_all();
        }
    }
    // Cancels and frees every gapless source (the decode thread is not running).
    void dropGapless() {
        std::shared_ptr<AudioSource> n, a;
        {
            std::lock_guard<std::mutex> lk(nextMutex);
            n = std::move(next);
        }
        {
            std::lock_guard<std::mutex> lk(mutex);
            a = std::move(announced);
        }
        if (n && n != a) dispose(std::move(n));
        if (a) dispose(std::move(a));
        if (retired) dispose(std::move(retired));
    }

    void teardown() {
#ifdef PIXELVR_HAVE_PULSE
        {
            std::lock_guard<std::mutex> lk(audioMutex);
            audioQueue.clear();
            audioReanchor = false;
        }
        audioCv.notify_all();
        if (audioThread.joinable()) {
            audioThread.join();
        }
        if (pa) {
            pa_simple_free(pa);
            pa = nullptr;
        }
#endif
        if (swr) {
            swr_free(&swr);
        }
        av_channel_layout_uninit(&swrInLayout);
        if (audioCodec) {
            avcodec_free_context(&audioCodec);
        }
        if (sws) {
            sws_freeContext(sws);
            sws = nullptr;
        }
        if (codec) {
            avcodec_free_context(&codec);
        }
        if (format) {
            avformat_close_input(&format);
        }
        formatIoAbort.reset();  // (after the format whose file I/O read it)
        if (avio != nullptr) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
        vaultIo.reset();  // after the format context that read through it
        remoteReader->shutdown();
        networkSource.store(false);
        clearQueues();
        maxQueue = kMaxQueue;
        usingDrm.store(false);
        audioEnabled = false;
        audioStream = -1;
    }

    // Drops every queued frame, closing any dma-buf handles they own. The caller
    // holds `mutex` when the decode thread is running (seek); teardown runs after
    // the thread has joined, so no lock is needed there.
    void clearQueues() {
        for (DrmVideoFrame& f : drmQueue) {
            if (f.fd >= 0) ::close(f.fd);
        }
        drmQueue.clear();
        swQueue.clear();
        dropStepCarryLocked();
        clockHold.store(false);
        primed = false;
    }
    // Pause and Play act on the clock at once, whoever presses them (setPaused). Not left to the decode thread:
    // with the frame queue full it waits in pushFrame / pushDrm until a picture is taken, so for the whole
    // pause, and the clock ran on: after a short pause as much video was skipped as the pause was long.
    void resumeClockLocked() {
        if (!paused.load() && !clockHold.load()) playClock.resume();  // (no-op while it runs)
    }
    void releaseClockHoldLocked() {
        if (!clockHold.exchange(false)) return;
        playClock.start(clockHoldPts);
#ifdef PIXELVR_HAVE_PULSE
        audioCv.notify_all();
#endif
    }

    // The newest requested seek has produced its first shown frame (or sound):
    // position() follows the playback clock again. The caller holds `mutex`.
    void settleDisplayLocked() {
        if (appliedSerial == seekSerial) {
            stepResumeTicks.store(AV_NOPTS_VALUE);
            displayPos.store(-1.0);
        }
    }

    // Playback position in seconds for consumer-side frame selection, in the
    // video PTS timeline (anchored to the first presented frame).
    double currentClock() const {
        return playClock.now();
    }

    bool takingMainStepLocked() const {
        return stepStatus == FrameStepStatus::Busy && !stepUsesSoftware.load();
    }

    bool needsPausedVideoLocked() const {
        // (Step mode: serveHwStep feeds the session, the paused loop reads nothing.)
        return !audioOnly && !hwStepMode.load() && swQueue.empty() && drmQueue.empty() &&
               (!primed || takingMainStepLocked());
    }

    void resetStepLocked() {
        endHwStepModeLocked();
        stepWorker.reset();  // interrupts the separate decoder without joining its thread
        stepUsesSoftware.store(false);
        stepStatus = FrameStepStatus::Idle;
        stepDirection = 0;
        stepIsPreview = false;
        stepped = stepNeedsSoftware = false;
    }

    // The step in flight is not wanted any more: its picture, if it is there already, is not shown.
    void dropRunningStepLocked() {
        hwStepReq = {};
        hwStepWaiting.store(false);
        for (DrmVideoFrame& f : drmQueue) {
            if (f.fd >= 0 && hwStepMode.load()) ::close(f.fd);
        }
        if (hwStepMode.load()) {  // (else these are playback's next pictures)
            drmQueue.clear();
            swQueue.clear();
        }
        if (stepWorker) stepWorker->cancel();
        stepStatus = FrameStepStatus::Idle;
    }

    void failStepLocked() {
        stepStatus = FrameStepStatus::Failed;
        stepUsesSoftware.store(stepNeedsSoftware);
    }

    void finishEmptySeekLocked() {
        if (swQueue.empty() && drmQueue.empty() && appliedSerial == seekSerial && displayPos.load() >= 0.0) {
            const double last = shownPts.load();
            if (std::isfinite(last)) masterClock.store(last);
            settleDisplayLocked();
        }
    }

    void failStepResumeLocked() {
        paused.store(true);
        eof.store(false);
        stepped = stepNeedsSoftware = true;
        stepStatus = FrameStepStatus::ResumeFailed;
        finishEmptySeekLocked();
        PIXELVR_LOG_WARN("MediaEngine: could not resume at the stepped picture");
    }

    void recordShownLocked(double pts, int64_t ticks) {
        shownPts.store(pts, std::memory_order_relaxed);
        shownTicks = ticks;
        masterClock.store(pts, std::memory_order_relaxed);
    }

    void finishStepLocked(double pts, int64_t ticks, bool software) {
        recordShownLocked(pts, ticks);
        stepStatus = FrameStepStatus::Stepped;
        stepped = true;
        stepNeedsSoftware = software;
    }

    void queueSeekLocked(double seconds, int64_t resumeTicks = AV_NOPTS_VALUE) {
        resetStepLocked();
        seekTarget.store(seconds);
        displayPos.store(seconds);  // report the target until it is shown
        stepResumeTicks.store(resumeTicks);
        ++seekSerial;
        queueCv.notify_all();  // wake a back-pressured decoder
    }

    bool stepResumePending() const {
        return stepResumeTicks.load() != AV_NOPTS_VALUE && displayPos.load() >= 0.0;
    }

    void refreshSeekSubtitles(double seconds);

    void pushFrame(VideoFrame&& f) {
        if (stepPacking) {  // (serveHwStep packs a picture for its window: not queued)
            stepPackedCpu = std::move(f);
            stepPackedCpuOk = true;
            return;
        }
        if (refreshStepRefusal) refreshStepRefusal();  // (a resume that just finished, before a wait for room)
        std::unique_lock<std::mutex> lock(mutex);
        // Back-pressure: wait for the consumer to free a slot rather than dropping
        // frames, so the decoder is paced by presentation and cannot race ahead of
        // the playback clock.
        while (swQueue.size() >= maxQueue && running.load() && !hwStepMode.load() &&
               seekTarget.load() < 0.0 && !dropPlaybackFrames() && !dropStalePreview()) {
            queueCv.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (!running.load() || seekTarget.load() >= 0.0 || dropPlaybackFrames() || dropStalePreview()) {
            return;  // a stop/seek is pending (or a hardware scrub holds the session): drop this stale frame
        }
        if (hwStepMode.load()) {  // (decoded while step mode began: the step window takes it)
            stepCarrySw.push_back(std::move(f));
            return;
        }
        f.serial = ++serial;
        swQueue.push_back(std::move(f));
    }

    void pushDrm(const DrmVideoFrame& f) {
        if (stepPacking) {  // (see pushFrame; the fd is the packed picture's now)
            if (stepPackedDrmOk && stepPackedDrm.fd >= 0) ::close(stepPackedDrm.fd);
            stepPackedDrm = f;
            stepPackedDrmOk = true;
            return;
        }
        if (refreshStepRefusal) refreshStepRefusal();  // (see pushFrame)
        std::unique_lock<std::mutex> lock(mutex);
        // Back-pressure (see pushFrame): pace the decoder to the consumer so a
        // post-seek or startup decode burst can't outrun the playback clock and
        // we never drop decoded hardware frames from the queue.
        while (drmQueue.size() >= maxQueue && running.load() && !hwStepMode.load() &&
               seekTarget.load() < 0.0 && !dropPlaybackFrames() && !dropStalePreview()) {
            queueCv.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (!running.load() || seekTarget.load() >= 0.0 || dropPlaybackFrames() || dropStalePreview()) {
            if (f.fd >= 0) ::close(f.fd);  // stop/seek pending (or a hardware scrub): drop; we own the fd
            return;
        }
        if (hwStepMode.load()) {
            stepCarryDrm.push_back(f);
            usingDrm.store(true);
            return;
        }
        DrmVideoFrame queued = f;
        queued.serial = ++serial;
        drmQueue.push_back(std::move(queued));
        usingDrm.store(true);
    }

    // Reopens the video decoder from scratch (matineevr's seek strategy): a flushed
    // V4L2 hardware decoder can wedge under rapid seeking, but a fresh one cannot.
    bool reopenDecoder() {
        if (codec != nullptr) {
            avcodec_free_context(&codec);
        }
        if (videoDecoder == nullptr || format == nullptr) return false;
        AVStream* s = format->streams[videoStream];
        codec = avcodec_alloc_context3(videoDecoder);
        if (codec == nullptr ||
            avcodec_parameters_to_context(codec, s->codecpar) < 0) {
            if (codec != nullptr) avcodec_free_context(&codec);
            return false;
        }
        codec->pkt_timebase = s->time_base;
        codec->thread_count = softwareDecodeThreads();  // software: all cores but two
        codec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        if (std::strstr(videoDecoder->name, "v4l2m2m") != nullptr) {
            av_opt_set_int(codec->priv_data, "num_output_buffers", 4, 0);
            limitDecoderWait(codec);
            if (captureBuffers > 0) av_opt_set_int(codec->priv_data, "num_capture_buffers", captureBuffers, 0);
        }
        if (decoderDrm) {
            av_opt_set_int(codec->priv_data, "drm_prime", 1, 0);
            codec->apply_cropping = 0;
        }
        // (Not waited for, so scrubbing is not stalled, but counted: the next open() keeps its distance.)
        if (std::strstr(videoDecoder->name, "v4l2m2m") != nullptr) {
            hwOpenGate().noteOpen(steadyNowMs());
            hwOpens.fetch_add(1, std::memory_order_relaxed);
        }
        if (avcodec_open2(codec, videoDecoder, nullptr) < 0) {
            avcodec_free_context(&codec);  // (null, not allocated but unopened: nothing is fed to it)
            return false;
        }
        if (std::strstr(videoDecoder->name, "v4l2m2m") != nullptr) keepDecoderFdsFromChildren();
        return true;
    }

    // Capture buffers for the chosen decoder at this file's size (see captureBufferRequest), and the
    // frame queue that leaves the decoder enough of them: the queue's dma-bufs are capture buffers.
    void chooseCaptureBuffers(const AVCodecParameters* par) {
        const bool hw = videoDecoder != nullptr && std::strstr(videoDecoder->name, "v4l2m2m") != nullptr;
        captureBuffers = hw ? captureBufferRequest(par->width, par->height, highBitDepth, decoderDrm, reducedBuffers, par->codec_id) : 0;
        // A deeper queue absorbs bursty decode output (B-frame reorder, SMB jitter) so low-framerate
        // playback doesn't underrun and judder; 5 stay with the decoder beyond its own minimum.
        std::lock_guard<std::mutex> lock(mutex);  // (pushDrm reads it)
        maxQueue = decoderDrm ? static_cast<std::size_t>(std::clamp(captureBuffers - 5, 1, 14)) : kMaxQueue;
    }

    void decodeLoop();
    void audioThreadLoop();
};

namespace {

// Dialogue text without styling: ASS override blocks {\\...}, HTML-like tags, \\N / \\n / \\h.
std::string plainSubtitleText(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (c == '{') {
            const size_t e = in.find('}', i);
            if (e != std::string::npos) {
                i = e;
                continue;
            }
        }
        if (c == '<') {
            const size_t e = in.find('>', i);
            if (e != std::string::npos && e - i <= 24) {
                i = e;
                continue;
            }
        }
        if (c == '\\' && i + 1 < in.size()) {
            const char n = in[i + 1];
            if (n == 'N' || n == 'n') {
                out += '\n';
                ++i;
                continue;
            }
            if (n == 'h') {
                out += ' ';
                ++i;
                continue;
            }
        }
        if (c == '\r') continue;
        out += c;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    size_t lead = 0;
    while (lead < out.size() && (out[lead] == '\n' || out[lead] == ' ')) ++lead;
    return out.substr(lead);
}

// "ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text" -> Text (FFmpeg's ASS event line).
std::string assEventText(const char* ass) {
    if (ass == nullptr) return {};
    const char* p = ass;
    for (int commas = 0; commas < 8 && *p; ++p) {
        if (*p == ',') ++commas;
    }
    return plainSubtitleText(p);
}

// A .srt file: blocks of "n", "hh:mm:ss,mmm --> hh:mm:ss,mmm", text lines, blank line.
bool readSrtStream(std::istream& in, std::vector<std::pair<std::pair<double, double>, std::string>>& out) {
    std::string line, text;
    double start = -1.0, end = -1.0;
    auto flush = [&] {
        const std::string t = plainSubtitleText(text);
        if (start >= 0.0 && end > start && !t.empty()) out.push_back({{start, end}, t});
        start = end = -1.0;
        text.clear();
    };
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);  // BOM (only that: many CJK marks start with EF)
        int h1, m1, s1, ms1, h2, m2, s2, ms2;
        if (std::sscanf(line.c_str(), "%d:%d:%d%*[,.]%d --> %d:%d:%d%*[,.]%d", &h1, &m1, &s1, &ms1, &h2, &m2, &s2, &ms2) == 8) {
            flush();
            start = h1 * 3600.0 + m1 * 60.0 + s1 + ms1 / 1000.0;
            end = h2 * 3600.0 + m2 * 60.0 + s2 + ms2 / 1000.0;
        } else if (line.empty()) {
            flush();
        } else if (start >= 0.0) {
            text += (text.empty() ? "" : "\n") + line;
        }  // (the block number before a time line is skipped)
    }
    flush();
    return !out.empty();
}

bool readSrtFile(const std::string& path, std::vector<std::pair<std::pair<double, double>, std::string>>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    return readSrtStream(in, out);
}

// A subtitle file held in memory, read by FFmpeg through an AVIOContext.
struct MemoryInput {
    const std::string* data = nullptr;
    size_t pos = 0;
};

int memoryInputRead(void* opaque, uint8_t* buf, int size) {
    auto* m = static_cast<MemoryInput*>(opaque);
    if (m->pos >= m->data->size()) return AVERROR_EOF;
    const size_t n = std::min(static_cast<size_t>(size), m->data->size() - m->pos);
    std::memcpy(buf, m->data->data() + m->pos, n);
    m->pos += n;
    return static_cast<int>(n);
}

int64_t memoryInputSeek(void* opaque, int64_t offset, int whence) {
    auto* m = static_cast<MemoryInput*>(opaque);
    const int64_t size = static_cast<int64_t>(m->data->size());
    if (whence & AVSEEK_SIZE) return size;
    int64_t p;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: p = offset; break;
        case SEEK_CUR: p = static_cast<int64_t>(m->pos) + offset; break;
        case SEEK_END: p = size + offset; break;
        default: return -1;
    }
    if (p < 0) return -1;
    m->pos = static_cast<size_t>(std::min(p, size));
    return p;
}

std::string lowerExtension(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    std::string ext = dot == std::string::npos ? std::string() : name.substr(dot);
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return ext;
}

}  // namespace

void MediaEngine::Impl::decodeSubtitle(const AVPacket* packet) {
    const int si = packet->stream_index;
    if (subCodecStream != si) {  // first packet of the chosen track: its decoder
        if (subCodec != nullptr) avcodec_free_context(&subCodec);
        subCodecStream = si;
        const AVCodecParameters* cp = format->streams[si]->codecpar;
        const AVCodec* dec = avcodec_find_decoder(cp->codec_id);
        if (dec != nullptr) {
            subCodec = avcodec_alloc_context3(dec);
            if (subCodec != nullptr) {
                avcodec_parameters_to_context(subCodec, cp);
                subCodec->pkt_timebase = format->streams[si]->time_base;
                if (avcodec_open2(subCodec, dec, nullptr) < 0) avcodec_free_context(&subCodec);
            }
        }
        if (subCodec == nullptr) PIXELVR_LOG_WARN("MediaEngine: no decoder for subtitle track %d", si);
    }
    if (subCodec == nullptr || packet->pts == AV_NOPTS_VALUE) return;
    AVSubtitle sub{};
    int got = 0;
    if (avcodec_decode_subtitle2(subCodec, &sub, &got, packet) < 0 || !got) return;
    const double tb = av_q2d(format->streams[si]->time_base);
    SubCue cue;
    const double start = packet->pts * tb + sub.start_display_time / 1000.0;
    const bool has = cueFromSubtitle(subCodec, sub, packet->pts * tb, packet->duration > 0 ? packet->duration * tb : 0.0,
                                     codec ? codec->width : 0, codec ? codec->height : 0, cue);
    avsubtitle_free(&sub);
    addSubtitleEntry(si, 0, has, std::move(cue), start);
}

void MediaEngine::Impl::addSubtitleEntry(int stream, uint64_t gen, bool has, SubCue&& cue, double start) {
    std::lock_guard<std::mutex> lock(subMutex);
    if (stream != subtitleStream.load() || (gen != 0 && gen != subGen)) return;  // another track's / an older request's
    subMarks.push_back(start);
    while (subMarks.size() > 64) subMarks.pop_front();
    closeOpenCues(subCues, start);  // (an entry without content clears the screen: Blu-ray subtitles end that way)
    if (!has) return;
    for (const SubCue& c : subCues) {  // read again after a seek back, or by both readers
        if (std::fabs(c.start - cue.start) < 0.01 && c.text == cue.text && c.rle == cue.rle) {
            // The same words in another layer / style / position are a line of their own for libass
            // (a true re-read is sorted out by SubtitleText::addEvent's own filter).
            if (subText && cue.picId == 0 && !cue.ass.empty()) feedSubtitleText(*subText, cue);
            return;
        }
    }
    if (cue.open) {  // fetched after later entries were seen already: the first of them ends it
        for (const double m : subMarks) {
            if (m > cue.start + 0.001 && m < cue.end) cue.end = m;
        }
    }
    if (subText && cue.picId == 0) feedSubtitleText(*subText, cue);
    subCues.push_back(std::move(cue));
    // Where a seek is heading counts as "now": the clock shows the old place until the first frame there.
    const double pending = displayPos.load();
    const double now = pending >= 0.0 ? pending : masterClock.load();
    while (subCues.size() > 200 || (!subCues.empty() && subCues.front().end < now - 30.0)) subCues.pop_front();
}

void MediaEngine::Impl::feedSubtitleText(SubtitleText& text, const SubCue& cue) {
    const double len = (cue.textEnd > cue.start ? cue.textEnd : cue.end) - cue.start;
    if (cue.ass.empty()) {
        text.addEvent(subtitleEventFromPlain(cue.text), cue.start, len);
        return;
    }
    for (size_t at = 0; at < cue.ass.size();) {
        size_t e = cue.ass.find('\n', at);
        if (e == std::string::npos) e = cue.ass.size();
        std::string line = cue.ass.substr(at, e - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\0')) line.pop_back();
        text.addEvent(line, cue.start, len);
        at = e + 1;
    }
}

void MediaEngine::Impl::prepareSubtitleText(int index, const std::vector<SubCue>& file, std::shared_ptr<SubtitleText>& text) {
    std::string language;
    for (const MediaEngine::StreamInfo& s : subtitleStreamList) {
        if (s.index == index) language = s.language;
    }
    if (index >= MediaEngine::kExternalSubtitleBase) {
        if (text == nullptr) {  // (an .ass file libass read itself is ready)
            bool lines = false;
            for (const SubCue& c : file) lines = lines || (c.picId == 0 && !c.text.empty());
            if (!lines) return;
            text = SubtitleText::create();
            if (text == nullptr) return;
            text->openTrack(std::string(), true, language);
            for (const SubCue& c : file) {
                if (c.picId == 0) feedSubtitleText(*text, c);
            }
        }
    } else {
        if (format == nullptr || index < 0 || index >= static_cast<int>(format->nb_streams)) return;
        const AVCodecParameters* cp = format->streams[index]->codecpar;
        const AVCodecDescriptor* desc = avcodec_descriptor_get(cp->codec_id);
        if (desc == nullptr || (desc->props & AV_CODEC_PROP_TEXT_SUB) == 0) return;
        text = SubtitleText::create();
        if (text == nullptr) return;
        // Fonts that come with the file (Matroska attachments): styled tracks name them.
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            const AVStream* as = format->streams[i];
            const AVCodecParameters* ap = as->codecpar;
            if (ap->codec_type != AVMEDIA_TYPE_ATTACHMENT || ap->extradata == nullptr || ap->extradata_size <= 0) continue;
            const AVDictionaryEntry* mime = av_dict_get(as->metadata, "mimetype", nullptr, 0);
            const AVDictionaryEntry* name = av_dict_get(as->metadata, "filename", nullptr, 0);
            const bool font = ap->codec_id == AV_CODEC_ID_TTF || ap->codec_id == AV_CODEC_ID_OTF ||
                              (mime != nullptr && std::strstr(mime->value, "font") != nullptr);
            if (font) text->addFont(name ? name->value : "", ap->extradata, static_cast<size_t>(ap->extradata_size));
        }
        // The track's script header (styles; FFmpeg writes one for plain formats too) comes from its decoder.
        std::string header;
        const AVCodec* dec = avcodec_find_decoder(cp->codec_id);
        AVCodecContext* cc = dec ? avcodec_alloc_context3(dec) : nullptr;
        if (cc != nullptr) {
            avcodec_parameters_to_context(cc, cp);
            cc->pkt_timebase = format->streams[index]->time_base;
            if (avcodec_open2(cc, dec, nullptr) >= 0 && cc->subtitle_header != nullptr && cc->subtitle_header_size > 0) {
                header.assign(reinterpret_cast<const char*>(cc->subtitle_header), static_cast<size_t>(cc->subtitle_header_size));
            }
            avcodec_free_context(&cc);
        }
        text->openTrack(header, cp->codec_id != AV_CODEC_ID_ASS && cp->codec_id != AV_CODEC_ID_SSA, language);
    }
    text->setVideoSize(static_cast<int>(std::lround(width * pixelAspect)), height);
}

void MediaEngine::Impl::requestSubtitleCatchUp(double position, double ahead) {
    const int si = subtitleStream.load();
    if (si < 0 || si >= MediaEngine::kExternalSubtitleBase || format == nullptr || sourcePath.empty() || !running.load()) return;
    if (si >= static_cast<int>(format->nb_streams) || duration <= 0.0) return;  // (a live stream has nothing to go back to)
    // A stream that comes in pieces from a playlist is not a file a second reader can jump around in.
    const char* container = format->iformat != nullptr ? format->iformat->name : "";
    if (std::strstr(container, "hls") != nullptr || std::strstr(container, "dash") != nullptr) return;
    const AVCodecParameters* cp = format->streams[si]->codecpar;
    const AVCodecDescriptor* desc = avcodec_descriptor_get(cp->codec_id);
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(subMutex);
        gen = subGen;
    }
    std::lock_guard<std::mutex> lock(subCatchMutex);
    if (subCatch == nullptr) {
        subCatch = std::make_shared<SubCatchUp>();
        subCatch->owner = this;
        subCatch->path = sourcePath;
        subCatch->network = httpSource || isRemotePath(sourcePath);
        subCatch->fallbackW = width;
        subCatch->fallbackH = height;
        std::thread(&Impl::subtitleCatchUpLoop, subCatch).detach();
    }
    {
        std::lock_guard<std::mutex> jobLock(subCatch->mutex);
        SubCatchUp::Job& job = subCatch->job;
        job.serial = subCatch->newest.load() + 1;
        job.gen = gen;
        job.stream = si;
        job.codecId = static_cast<int>(cp->codec_id);
        job.text = desc != nullptr && (desc->props & AV_CODEC_PROP_TEXT_SUB) != 0;
        job.position = position;
        job.ahead = ahead;
        subCatch->newest.store(job.serial);
    }
    subCatch->wake.notify_one();
}

void MediaEngine::Impl::stopSubtitleCatchUp() {
    std::shared_ptr<SubCatchUp> st;
    {
        std::lock_guard<std::mutex> lock(subCatchMutex);
        st.swap(subCatch);
    }
    if (st == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(st->mutex);  // (waits for an entry that is being handed over)
        st->owner = nullptr;
        st->quit.store(true);
    }
    st->wake.notify_all();
}

void MediaEngine::Impl::subtitleCatchUpLoop(std::shared_ptr<SubCatchUp> st) {
    makeThreadBackground();     // (its own thread: it only reads ahead for subtitles)
    SideMediaSource src;  // opened at the first request, kept for the next seeks
    int failures = 0;
    std::map<int, bool> indexed;  // per subtitle stream: the file lists where its entries are
    AVPacket* pk = av_packet_alloc();
    while (pk != nullptr) {
        SubCatchUp::Job job;
        {
            std::unique_lock<std::mutex> lock(st->mutex);
            st->wake.wait(lock, [&] { return st->quit.load() || st->job.serial != st->taken; });
            if (st->quit.load()) break;
            job = st->job;
            st->taken = job.serial;
            // While someone scrubs, seeks come many a second: only the one that stays is worked on
            // (reads on a share also slow playback's own connection down).
            const auto settle = std::chrono::milliseconds(st->network ? 200 : 60);
            if (st->wake.wait_for(lock, settle, [&] { return st->quit.load() || st->job.serial != st->taken; })) continue;
        }
        if (src.fmt == nullptr) {
            if (failures >= 3) continue;
            const bool ok = src.open(st->path, [](void* o) -> int { return static_cast<SubCatchUp*>(o)->quit.load() ? 1 : 0; },
                                     st.get());
            if (!ok) {
                ++failures;
                continue;
            }
        }
        subtitleCatchUpJob(*st, job, src.fmt, pk, indexed);
    }
    av_packet_free(&pk);
}

void MediaEngine::Impl::subtitleCatchUpJob(SubCatchUp& st, const SubCatchUp::Job& job, AVFormatContext* f, AVPacket* pk,
                                           std::map<int, bool>& indexed) {
    if (job.stream < 0 || job.stream >= static_cast<int>(f->nb_streams)) return;
    AVStream* s = f->streams[job.stream];
    // (the same stream as in playback's reader: containers without a header could number theirs differently)
    if (s->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE || static_cast<int>(s->codecpar->codec_id) != job.codecId) return;
    const AVCodec* dec = avcodec_find_decoder(s->codecpar->codec_id);
    AVCodecContext* cc = dec ? avcodec_alloc_context3(dec) : nullptr;
    if (cc == nullptr) return;
    avcodec_parameters_to_context(cc, s->codecpar);
    cc->pkt_timebase = s->time_base;
    if (avcodec_open2(cc, dec, nullptr) < 0) {
        avcodec_free_context(&cc);
        return;
    }
    // Only the subtitle stream is read; of the video just the key frames' packets, which tell how far
    // the reader has come when no subtitle turns up.
    int video = -1;
    for (unsigned i = 0; i < f->nb_streams; ++i) {
        AVStream* o = f->streams[i];
        o->discard = AVDISCARD_ALL;
        if (video < 0 && o->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(o->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            video = static_cast<int>(i);
        }
    }
    s->discard = AVDISCARD_DEFAULT;
    if (video >= 0) f->streams[video]->discard = AVDISCARD_NONKEY;
    const double tb = av_q2d(s->time_base);
    const double vtb = video >= 0 ? av_q2d(f->streams[video]->time_base) : 0.0;
    const double pos = std::max(0.0, job.position);
    auto alive = [&] { return !st.quit.load() && st.newest.load() == job.serial; };
    // (Matroska reads its list of entries at the first seek.)
    av_seek_frame(f, -1, std::llround(pos * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
    const int64_t budget = st.network ? (24ll << 20) : (64ll << 20);
    const int64_t bytes0 = f->pb != nullptr ? f->pb->bytes_read : 0;
    double last = -1.0e18;  // the latest entry of the track that was read
    int entries = 0;
    const auto began = std::chrono::steady_clock::now();
    // Reads on until the track's entry at `until` came by, or the video is past `giveUp`. False: the
    // file's end, an error, too much read, or the request is no longer wanted.
    auto readTo = [&](double until, double giveUp) {
        while (alive()) {
            if (av_read_frame(f, pk) < 0) return false;
            bool reached = false;
            if (pk->stream_index == job.stream && pk->pts != AV_NOPTS_VALUE) {
                const double pts = pk->pts * tb;
                AVSubtitle sub{};
                int got = 0;
                if (avcodec_decode_subtitle2(cc, &sub, &got, pk) >= 0 && got) {
                    SubCue cue;
                    const bool has = cueFromSubtitle(cc, sub, pts, pk->duration > 0 ? pk->duration * tb : 0.0, st.fallbackW,
                                                     st.fallbackH, cue);
                    const double start = pts + sub.start_display_time / 1000.0;
                    avsubtitle_free(&sub);
                    std::lock_guard<std::mutex> lock(st.mutex);
                    if (st.owner == nullptr) {
                        av_packet_unref(pk);
                        return false;
                    }
                    st.owner->addSubtitleEntry(job.stream, job.gen, has, std::move(cue), start);
                    ++entries;
                }
                last = pts;
                reached = pts >= until - 0.0005;
            } else if (pk->stream_index == video && pk->pts != AV_NOPTS_VALUE) {
                reached = pk->pts * vtb > giveUp;
            }
            av_packet_unref(pk);
            if (reached) return true;
            if (f->pb != nullptr && f->pb->bytes_read - bytes0 > budget) return false;
        }
        return false;
    };
    // Lines last seconds; a Blu-ray picture stays until the next entry (a minute at most, see cueFromSubtitle).
    const double from = pos - (job.text ? 30.0 : 75.0), to = pos + job.ahead;
    // Matroska's cues and MP4's sample tables list every entry of a stream. (What other containers
    // gather while they are read is no such list, and a Matroska file may leave subtitles out of its cues.)
    const char* container = f->iformat != nullptr ? f->iformat->name : "";
    const bool lists = std::strstr(container, "matroska") != nullptr || std::strstr(container, "mov") != nullptr;
    auto known = indexed.find(job.stream);
    if (known == indexed.end()) known = indexed.emplace(job.stream, lists && avformat_index_get_entries_count(s) > 0).first;
    if (known->second) {
        // The file says where each entry is (Matroska cues, MP4 sample tables): go to those only.
        struct Entry {
            double t;
            int64_t ts, at;
            bool lastOne;
        };
        std::vector<Entry> wanted;
        size_t before = 0;
        const int n = avformat_index_get_entries_count(s);
        for (int i = 0; i < n; ++i) {
            const AVIndexEntry* e = avformat_index_get_entry(s, i);
            const double t = e->timestamp * tb;
            if (t < from) continue;
            if (t > to) break;
            wanted.push_back({t, e->timestamp, e->pos, i == n - 1});
            if (t <= pos) ++before;
        }
        // (a picture track's entries build on each other within a scene: a few before the one that is on)
        const size_t keep = job.text ? 40 : 8;
        if (before > keep) wanted.erase(wanted.begin(), wanted.begin() + static_cast<long>(before - keep));
        int64_t soughtTo = -1;
        for (const Entry& e : wanted) {
            if (!alive()) break;
            if (e.t <= last + 0.0005) continue;  // came by already
            const int64_t here = f->pb != nullptr ? avio_tell(f->pb) : -1;
            const bool closeBy = e.at == soughtTo || (here >= 0 && e.at >= here && e.at - here < (1 << 20));
            if (!closeBy) {
                // (Matroska reads on to the file's end when asked for a stream's last listed entry: the
                // video's list is used for that one.)
                const int rc = e.lastOne ? av_seek_frame(f, -1, av_rescale_q(e.ts, s->time_base, AV_TIME_BASE_Q), AVSEEK_FLAG_BACKWARD)
                                         : av_seek_frame(f, job.stream, e.ts, AVSEEK_FLAG_BACKWARD);
                if (rc < 0) continue;
                soughtTo = e.at;
            }
            if (!readTo(e.t, e.t + 3.0)) break;
        }
    } else {
        // No list: from a little before the position, on to it; not further back than what may be read
        // (the file's size over its length says how much a second is).
        double back = job.text ? 12.0 : 20.0;
        const int64_t size = f->pb != nullptr ? avio_size(f->pb) : -1;
        if (size > 0 && f->duration > 0) {
            const double perSecond = static_cast<double>(size) / (static_cast<double>(f->duration) / AV_TIME_BASE);
            back = std::min(back, 0.7 * static_cast<double>(budget) / std::max(perSecond, 1.0) - job.ahead);
        }
        back = std::max(back, 2.0);
        if (av_seek_frame(f, -1, std::llround(std::max(0.0, pos - back) * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD) >= 0) {
            readTo(to, to);
        }
    }
    avcodec_free_context(&cc);
    if (alive()) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
        PIXELVR_LOG_INFO("Subtitles: %d entries around %.1f s fetched for track %d (%s, %lld KiB read, %lld ms)", entries, pos,
                         job.stream, known->second ? "by the file's list" : "read through",
                         static_cast<long long>((f->pb != nullptr ? f->pb->bytes_read - bytes0 : 0) >> 10),
                         static_cast<long long>(ms));
    }
}

bool MediaEngine::Impl::cueFromSubtitle(const AVCodecContext* ctx, const AVSubtitle& sub, double pts, double packetLen,
                                        int fallbackW, int fallbackH, SubCue& cue) {
    static std::atomic<uint64_t> nextPicId{1};
    cue.start = pts + sub.start_display_time / 1000.0;
    double len = (sub.end_display_time != 0 && sub.end_display_time != UINT32_MAX) ? sub.end_display_time / 1000.0 : 0.0;
    const bool noEnd = len <= 0.0;
    if (len <= 0.0 && packetLen > 0.0) len = packetLen;
    // The pictures' common box on the canvas.
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
    for (unsigned r = 0; r < sub.num_rects; ++r) {
        const AVSubtitleRect* rect = sub.rects[r];
        if (rect->type == SUBTITLE_BITMAP) {
            if (rect->w <= 0 || rect->h <= 0 || rect->data[0] == nullptr || rect->data[1] == nullptr) continue;
            x0 = std::min(x0, rect->x);
            y0 = std::min(y0, rect->y);
            x1 = std::max(x1, rect->x + rect->w);
            y1 = std::max(y1, rect->y + rect->h);
            continue;
        }
        std::string t;
        if (rect->type == SUBTITLE_ASS && rect->ass != nullptr) cue.ass += (cue.ass.empty() ? "" : "\n") + std::string(rect->ass);
        if (rect->type == SUBTITLE_ASS) t = assEventText(rect->ass);
        else if (rect->type == SUBTITLE_TEXT && rect->text != nullptr) t = plainSubtitleText(rect->text);
        if (!t.empty()) cue.text += (cue.text.empty() ? "" : "\n") + t;
    }
    const bool picture = x1 > x0 && y1 > y0 && x1 - x0 <= 4096 && y1 - y0 <= 2304;
    if (picture) {
        cue.text.clear();
        cue.ass.clear();
        const int w = x1 - x0, h = y1 - y0;
        std::vector<uint32_t> px(static_cast<size_t>(w) * h, 0u);  // RGBA bytes in memory order
        for (unsigned r = 0; r < sub.num_rects; ++r) {
            const AVSubtitleRect* rect = sub.rects[r];
            if (rect->type != SUBTITLE_BITMAP || rect->w <= 0 || rect->h <= 0 || !rect->data[0] || !rect->data[1]) continue;
            const uint8_t* pal = rect->data[1];  // 256 entries, each B G R A in memory (little endian ARGB)
            for (int y = 0; y < rect->h; ++y) {
                const uint8_t* src = rect->data[0] + static_cast<ptrdiff_t>(y) * rect->linesize[0];
                uint32_t* dst = px.data() + static_cast<size_t>(rect->y - y0 + y) * w + (rect->x - x0);
                for (int x = 0; x < rect->w; ++x) {
                    const uint8_t* e = pal + 4 * static_cast<int>(src[x]);
                    if (e[3] == 0) continue;
                    uint8_t out[4] = {e[2], e[1], e[0], e[3]};
                    std::memcpy(&dst[x], out, 4);
                }
            }
        }
        cue.rle.reserve(px.size() / 8);
        for (size_t i = 0; i < px.size();) {
            size_t j = i + 1;
            while (j < px.size() && px[j] == px[i]) ++j;
            cue.rle.push_back(static_cast<uint32_t>(j - i));
            cue.rle.push_back(px[i]);
            i = j;
        }
        cue.picId = nextPicId.fetch_add(1);
        cue.w = w;
        cue.h = h;
        cue.x = x0;
        cue.y = y0;
        cue.canvasW = (ctx && ctx->width > 0) ? ctx->width : fallbackW;
        cue.canvasH = (ctx && ctx->height > 0) ? ctx->height : fallbackH;
        if (cue.canvasW < x1) cue.canvasW = x1;
        if (cue.canvasH < y1) cue.canvasH = y1;
        // No end of its own (Blu-ray): until the track's next entry, a minute at most.
        cue.open = noEnd;
        cue.end = cue.start + (noEnd ? 60.0 : std::min(len, 60.0));
        return true;
    }
    if (cue.text.empty()) return false;
    if (len <= 0.0) len = 4.0;
    cue.end = pts + std::min(len, 20.0);
    cue.textEnd = pts + len;
    return true;
}

// Reads a whole subtitle file through FFmpeg (.ass .ssa .vtt .sup .idx + .sub ...): every entry as a cue.
bool MediaEngine::Impl::readSubtitleFileAv(const std::string& path, int fallbackW, int fallbackH,
                                           std::vector<SubCue>& out) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return false;
    return readSubtitleFormat(fmt, path, fallbackW, fallbackH, out);
}

bool MediaEngine::Impl::readSubtitleDataAv(const std::string& data, const std::string& fileName, int fallbackW,
                                           int fallbackH, std::vector<SubCue>& out) {
    MemoryInput mem{&data, 0};
    constexpr int kBuf = 1 << 16;
    auto* buf = static_cast<unsigned char*>(av_malloc(kBuf));
    AVIOContext* io = buf ? avio_alloc_context(buf, kBuf, 0, &mem, &memoryInputRead, nullptr, &memoryInputSeek) : nullptr;
    if (io == nullptr) {
        av_free(buf);
        return false;
    }
    bool ok = false;
    AVFormatContext* fmt = avformat_alloc_context();
    if (fmt != nullptr) {
        fmt->pb = io;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        // FFmpeg gets a made-up name with the real extension (a hint at the format), never the file's own.
        const std::string hint = "subtitle" + lowerExtension(fileName);
        if (avformat_open_input(&fmt, hint.c_str(), nullptr, nullptr) >= 0) {  // (frees fmt when it fails)
            ok = readSubtitleFormat(fmt, std::string(), fallbackW, fallbackH, out);
        }
    }
    av_freep(&io->buffer);
    avio_context_free(&io);
    return ok;
}

bool MediaEngine::Impl::readSubtitleFormat(AVFormatContext* fmt, const std::string& path, int fallbackW, int fallbackH,
                                           std::vector<SubCue>& out) {
    bool ok = false;
    AVCodecContext* cc = nullptr;
    AVPacket* pk = av_packet_alloc();
    do {
        if (avformat_find_stream_info(fmt, nullptr) < 0) break;
        const int si = av_find_best_stream(fmt, AVMEDIA_TYPE_SUBTITLE, -1, -1, nullptr, 0);
        if (si < 0) break;
        const AVCodec* dec = avcodec_find_decoder(fmt->streams[si]->codecpar->codec_id);
        cc = dec ? avcodec_alloc_context3(dec) : nullptr;
        if (cc == nullptr) break;
        avcodec_parameters_to_context(cc, fmt->streams[si]->codecpar);
        cc->pkt_timebase = fmt->streams[si]->time_base;
        // No UTF-8 check in FFmpeg: it would drop every entry with a Windows-1252 letter; addEvent converts.
        cc->sub_charenc_mode = FF_SUB_CHARENC_MODE_IGNORE;
        if (avcodec_open2(cc, dec, nullptr) < 0) break;
        const double tb = av_q2d(fmt->streams[si]->time_base);
        size_t words = 0;  // packed picture data so far
        while (pk != nullptr && av_read_frame(fmt, pk) >= 0) {
            if (pk->stream_index == si && pk->pts != AV_NOPTS_VALUE) {
                AVSubtitle sub{};
                int got = 0;
                if (avcodec_decode_subtitle2(cc, &sub, &got, pk) >= 0 && got) {
                    SubCue cue;
                    const bool has = cueFromSubtitle(cc, sub, pk->pts * tb, pk->duration > 0 ? pk->duration * tb : 0.0,
                                                     fallbackW, fallbackH, cue);
                    closeOpenCues(out, pk->pts * tb + sub.start_display_time / 1000.0);
                    avsubtitle_free(&sub);
                    if (has) {
                        words += cue.rle.size();
                        out.push_back(std::move(cue));
                    }
                }
            }
            av_packet_unref(pk);
            if (out.size() > 20000 || words > (96u << 20)) {  // (384 MB of packed pictures: not a subtitle file)
                PIXELVR_LOG_WARN("MediaEngine: subtitle file cut short (too large): %s", log::shown(path).c_str());
                break;
            }
        }
        ok = !out.empty();
    } while (false);
    av_packet_free(&pk);
    if (cc != nullptr) avcodec_free_context(&cc);
    avformat_close_input(&fmt);
    return ok;
}

void MediaEngine::Impl::decodeLoop() {
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* deintWork = av_frame_alloc();  // the CPU deinterlacer's output picture (reused)
    Deinterlacer deinterlacer;              // (decode thread only)
    if (packet == nullptr || frame == nullptr || deintWork == nullptr) {
        PIXELVR_LOG_ERROR("MediaEngine: failed to allocate FFmpeg frame/packet");
        av_packet_free(&packet);
        av_frame_free(&frame);
        av_frame_free(&deintWork);
        return;
    }

    using clock = std::chrono::steady_clock;
    clock::time_point startTime{};
    double startPts = 0.0;
    bool haveClock = false;
    bool eofFlushed = false;
    bool wasPaused = false;
    fflog::t_pollErrs = &pollErrs;  // (cleared before the thread ends)
    // Decoder progress, for the in-flight cap and the failure breaker: video packets taken since the
    // last picture came out, failed sends in a row, and when the last picture came (or the feeding
    // restarted: open, seek, resume).
    int pktsSinceFrame = 0;
    int keysSinceFrame = 0;  // key frames among them (a stream entered mid-GOP shows nothing before one)
    int hardErrors = 0;
    [[maybe_unused]] int audioErrors = 0;  // (Pulse builds)
    uint32_t pollErrsAtFrame = pollErrs.load(std::memory_order_relaxed);
    clock::time_point lastVideoOut = clock::now();
    auto progressReset = [&] {
        pktsSinceFrame = 0;
        keysSinceFrame = 0;
        hardErrors = 0;
        lastVideoOut = clock::now();
        pollErrsAtFrame = pollErrs.load(std::memory_order_relaxed);
    };
    // Read errors before the real end (a file still growing, a dropped share): retried, see below.
    int midReadErrors = 0;
    int64_t endProbeSize = -1;  // the size at the first clean end at the last byte (did it grow since?)
    double lastPacketPts = -1.0;  // the newest packet time read, in seconds from the file's start
    double formatStart = (format != nullptr && format->start_time != AV_NOPTS_VALUE)
                                   ? static_cast<double>(format->start_time) / AV_TIME_BASE
                                   : 0.0;
    bool failedIdle = false;                // given up on the decoder: read nothing until a retry
    clock::time_point nextDecoderRetry{};   // a seek may retry the hardware decoder from then on
    // Sleeps that end early for a stop or a seek.
    auto nap = [&](int ms) {
        const auto until = clock::now() + std::chrono::milliseconds(ms);
        while (running.load() && seekTarget.load() < 0.0 && clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(ms, 20)));
        }
    };
    auto lastSeekWall = clock::now() - std::chrono::seconds(1);
    auto discardSince = lastSeekWall;  // when the last seek's decoding began (finding the place does not count)
    // Frame-accurate seeking: the demuxer lands on the keyframe at or before
    // the target, so video frames and audio before the target are decoded and
    // dropped (-1 = not discarding). The caps bound the frozen wait on a very
    // long GOP at 8K, where the hardware decoder is only about real time.
    double videoDiscardUntil = -1.0;
    struct {
        int64_t anchor = AV_NOPTS_VALUE;
        int backoff = 1;  // seconds to seek before the anchor
        bool missed = false;
        uint64_t serial = 0;
        clock::time_point deadline{};
    } resume;
    constexpr int kMaxResumeBackoff = 64;
    // FS3D: the first view of the current pair, waiting for its partner (index -10 = none).
    VideoFrame fsFirst;
    long long fsIdx = -10;
    [[maybe_unused]] double audioDiscardUntil = -1.0;  // read by process_audio (Pulse builds)
    // A hardware session that starts without giving a picture (decoder_policy.hpp section 7): the seek the
    // guard queued for a fresh one (recoverStart), and the first keyframe the session was sent.
    decoder_policy::StartGuard startGuard(static_cast<long long>(width) * height);
    startGuard.started(false);
    struct {
        bool queued = false;
        uint64_t serial = 0;
        double at = -1.0;
    } startRetry;
    bool startKeySent = false;
    int64_t startKeyPts = AV_NOPTS_VALUE;
    bool startSkipped = false;  // its first picture was not of the keyframe it was started with
    int64_t videoSkipTo = AV_NOPTS_VALUE;  // Play after steps: pictures up to here were shown or queued already
    bool skipRasl = false;                 // a frame step jumped to an open-GOP keyframe (isOrphan)
    int discardCount = 0;
    constexpr int kMaxDiscardFrames = 600;
    constexpr double kMaxDiscardSec = 3.0;
    // A frame within half a frame of the target counts as the target (rounding).
    const double halfFrame = (frameRate > 0.0) ? 0.5 / frameRate : 0.02;

    int resolvedColorspace = -1;
    int resolvedFullRange = -1;
    AVStream* vStream = (format && videoStream >= 0) ? format->streams[videoStream] : nullptr;
    if (vStream && vStream->codecpar) {
        if (vStream->codecpar->color_space != AVCOL_SPC_UNSPECIFIED &&
            vStream->codecpar->color_space != AVCOL_SPC_RESERVED) {
            resolvedColorspace = static_cast<int>(vStream->codecpar->color_space);
        }
        if (vStream->codecpar->color_range != AVCOL_RANGE_UNSPECIFIED) {
            resolvedFullRange = (vStream->codecpar->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        }
    }

    bool colourLogged = false;
    auto process_video = [&](const AVFrame* pic) {
        decodedCount.fetch_add(1, std::memory_order_relaxed);
        const int w = pic->width;
        const int h = pic->height;
        const auto srcFmt = static_cast<AVPixelFormat>(pic->format);

        if (!colourLogged) {
            colourLogged = true;
            const bool csTagged = resolvedColorspace >= 0 || (pic->colorspace != AVCOL_SPC_UNSPECIFIED &&
                                                              pic->colorspace != AVCOL_SPC_RESERVED);
            const bool rangeTagged = resolvedFullRange >= 0 || pic->color_range != AVCOL_RANGE_UNSPECIFIED;
            if (resolvedColorspace < 0) {
                if (pic->colorspace != AVCOL_SPC_UNSPECIFIED && pic->colorspace != AVCOL_SPC_RESERVED) {
                    resolvedColorspace = static_cast<int>(pic->colorspace);
                } else {
                    // Untagged: an HDR (PQ / HLG) picture is BT.2020 whatever its size (design
                    // section 6); anything else keeps today's guess (10-bit UHD: BT.2020; 8-bit
                    // UHD, e.g. most camera / stitcher VR180 output, is BT.709).
                    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(
                        static_cast<AVPixelFormat>(vStream && vStream->codecpar ? vStream->codecpar->format : -1));
                    const bool tenBit = d != nullptr && d->comp[0].depth > 8;
                    const int guess = (tenBit && (pic->width >= 3840 || pic->height >= 2160))
                        ? static_cast<int>(AVCOL_SPC_BT2020_NCL)
                        : static_cast<int>(AVCOL_SPC_BT709);
                    resolvedColorspace = hdrMatrixColorspace(*pic, vStream ? vStream->codecpar : nullptr,
                                                              streamHdr, guess);
                }
            }
            if (resolvedFullRange < 0) {
                if (pic->color_range != AVCOL_RANGE_UNSPECIFIED) {
                    resolvedFullRange = (pic->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
                } else {
                    resolvedFullRange = 0;
                }
            }
            // What the picture is decoded as (no names): for checking a file that looks wrong.
            const AVCodecParameters* cp = vStream ? vStream->codecpar : nullptr;
            PIXELVR_LOG_INFO("Video colour: matrix %s (%s), %s range (%s), transfer %s, primaries %s",
                             av_color_space_name(static_cast<AVColorSpace>(resolvedColorspace)),
                             csTagged ? "tagged" : "untagged, assumed",
                             resolvedFullRange == 1 ? "full" : "limited", rangeTagged ? "tagged" : "untagged, assumed",
                             av_color_transfer_name(cp ? cp->color_trc : pic->color_trc),
                             av_color_primaries_name(cp ? cp->color_primaries : pic->color_primaries));
        }

        const int colorspace = (pic->colorspace != AVCOL_SPC_UNSPECIFIED &&
                                pic->colorspace != AVCOL_SPC_RESERVED)
            ? static_cast<int>(pic->colorspace)
            : resolvedColorspace;
        const bool fullRange = (pic->color_range != AVCOL_RANGE_UNSPECIFIED)
            ? (pic->color_range == AVCOL_RANGE_JPEG)
            : (resolvedFullRange == 1);

        const int64_t ts = videoTimestamp(*pic);
        const double pts = (ts == AV_NOPTS_VALUE) ? 0.0 : ts * av_q2d(timeBase);
        const long long pairIndex = frameSeq ? frameSequentialIndex(pts, frameSeqStart, frameSeqFps) : -10;

        // Ordinary seeks keep their existing discard cap. A resume after a step uses the
        // stepped frame's exact timestamp and runs through the whole preroll if needed.
        // A discarded picture is never shown: it only feeds the comb memory (the check, without the
        // deinterlacing work), so the first shown picture after the seek is already decided.
        if (resume.anchor != AV_NOPTS_VALUE) {
            if (resume.missed || ts == AV_NOPTS_VALUE || ts < resume.anchor ||
                pic->decode_error_flags || (pic->flags & AV_FRAME_FLAG_CORRUPT)) {
                if (!stepPacking) deinterlacer.absorb(pic);
                return;
            }
            const bool secondEye = frameSeq && fsIdx != -10 && fsFirst.ptsTicks == resume.anchor &&
                                   pairIndex == fsIdx + 1;
            if (ts > resume.anchor && !secondEye) {
                resume.missed = true;
                if (!stepPacking) deinterlacer.absorb(pic);
                return;
            }
        } else if (videoDiscardUntil >= 0.0) {
            // (MPEG streams: small pictures share a time stamp, and after a seek the first ones may have none.)
            const bool early = ts != AV_NOPTS_VALUE ? pts < videoDiscardUntil - halfFrame : isMpegStream(format);
            if (early && discardCount < kMaxDiscardFrames &&
                std::chrono::duration<double>(clock::now() - discardSince).count() < kMaxDiscardSec) {
                ++discardCount;
                if (!stepPacking) deinterlacer.absorb(pic);
                return;
            }
            PIXELVR_LOG_INFO("MediaEngine: seek target %.3f, first frame %.3f after %d dropped%s",
                             videoDiscardUntil, pts, discardCount, early ? " (cap reached)" : "");
            videoDiscardUntil = -1.0;
        }

        // Interlaced pictures on the software path are deinterlaced on the CPU
        // (src/media/deinterlace.hpp); hardware (dma-buf) pictures are returned unchanged. Only past
        // the discards above: a preroll picture is never shown, so it must not pay the deinterlacing
        // (a seek used to pay it for every dropped picture). Step scans pack their pictures as they
        // come (stepPacking) and keep today's path; the timestamps, tags and geometry process_video
        // reads below are the work picture's too (av_frame_copy_props copies them).
        if (!stepPacking) {
            const AVFrame* show = deinterlacer.process(pic, deintWork);
            if (show != pic && deinterlacer.stats().deinterlaced == 1) {
                PIXELVR_LOG_INFO("MediaEngine: interlaced pictures: deinterlacing on the CPU");
            }
            pic = show;
        }

        const bool isDrm =
            srcFmt == AV_PIX_FMT_DRM_PRIME && pic->data[0] != nullptr;
        // HDR tags (docs/HDR_TO_SDR.md section 6): per frame, so a mid-file change of transfer or
        // primaries reaches the renderer; the peak stays the one fixed at open. The first software
        // frame may still give the peak (its side data), which the hardware decoder does not deliver.
        if (!isDrm && !hdrPeakFixed) {
            hdrPeakFixed = true;
            if (streamHdr.peak == 0) {
                streamHdr.peak = hdrFramePeak(*pic);
                if (streamHdr.peak > 0) hdrPeakSource = 3;
            }
        }
        HdrInfo hdr = hdrFrameTags(*pic, vStream ? vStream->codecpar : nullptr, streamHdr, isDrm);
        if (dvNoBase) hdr = HdrInfo{};  // Dolby Vision without a base layer: never converted
        DrmVideoFrame drm;
        VideoFrame cpu;

        if (isDrm) {
            const auto* desc =
                reinterpret_cast<const AVDRMFrameDescriptor*>(pic->data[0]);
            const AVDRMLayerDescriptor& layer = desc->layers[0];
            drm.fd = ::dup(desc->objects[0].fd);
            if (drm.fd < 0) {
                return;  // could not keep the dma-buf alive across the handoff
            }
            drm.width = pic->width;
            drm.height = pic->height;
            drm.fourcc = layer.format;
            drm.modifier = desc->objects[0].format_modifier;
            drm.size = static_cast<int64_t>(desc->objects[0].size);
            drm.offset[0] = static_cast<int>(layer.planes[0].offset);
            drm.offset[1] = static_cast<int>(layer.planes[1].offset);
            drm.pitch[0] = static_cast<int>(layer.planes[0].pitch);
            drm.pitch[1] = static_cast<int>(layer.planes[1].pitch);
            drm.crop[0] = pic->crop_left;
            drm.crop[1] = pic->crop_top;
            drm.crop[2] = pic->crop_right;
            drm.crop[3] = pic->crop_bottom;
            drm.colorspace = colorspace;
            drm.fullRange = fullRange;
            drm.hdr = hdr;
            drm.pts = pts;
            drm.ptsTicks = ts;
            // Keep the decoder's frame referenced until the GPU is done with
            // this dma-buf; otherwise the V4L2 buffer is re-queued and the
            // decoder overwrites it mid-import (stale handle / GPU fault).
            if (AVFrame* hold = av_frame_clone(pic)) {
                drm.keepAlive = std::shared_ptr<void>(hold, [](void* p) {
                    AVFrame* f = static_cast<AVFrame*>(p);
                    av_frame_free(&f);
                });
            }
            if (drmDiag < 2) {
                ++drmDiag;
                PIXELVR_LOG_INFO(
                    "drm frame: %dx%d crop %d,%d,%d,%d fd=%d size=%ld mod=%#lx "
                    "fourcc=%c%c%c%c p0(%d,%d) p1(%d,%d)",
                    drm.width, drm.height, drm.crop[0], drm.crop[1], drm.crop[2],
                    drm.crop[3], drm.fd, static_cast<long>(drm.size),
                    static_cast<unsigned long>(drm.modifier),
                    static_cast<char>(drm.fourcc & 0xff),
                    static_cast<char>((drm.fourcc >> 8) & 0xff),
                    static_cast<char>((drm.fourcc >> 16) & 0xff),
                    static_cast<char>((drm.fourcc >> 24) & 0xff), drm.offset[0],
                    drm.pitch[0], drm.offset[1], drm.pitch[1]);
            }
        } else {
            if (!copyVideoToNv12(*pic, sws, uvPad, cpu)) {
                PIXELVR_LOG_ERROR("MediaEngine: NV12 conversion failed");
                return;
            }
            cpu.colorspace = colorspace;
            cpu.fullRange = fullRange;
            cpu.hdr = hdr;
            cpu.pts = pts;
            cpu.ptsTicks = ts;
            if (frameSeq) {
                // Pair adjacent views into one SBS presentation. A lone second eye after a seek is dropped.
                if (pairIndex % 2 == 0) {
                    fsFirst = std::move(cpu);
                    fsIdx = pairIndex;
                    return;
                }
                if (fsIdx != pairIndex - 1 || fsFirst.width != w || fsFirst.height != h) return;
                joinFrameSequentialPair(fsFirst, cpu, frameSeqRightFirst);
                fsIdx = -10;
            }
        }

        if (resume.anchor != AV_NOPTS_VALUE) {
            // Conversion and, for FS3D, pairing succeeded before the resume is accepted.
            resume.anchor = AV_NOPTS_VALUE;
            videoDiscardUntil = -1.0;
        }

        // With audio, the blocking audio writes pace the loop and provide the
        // master clock; without audio, pace video to its own PTS via wall clock.
        const double outPts = isDrm ? drm.pts : cpu.pts;
        if (!audioEnabled && !paused.load()) {
            if (!haveClock) {
                startTime = clock::now();
                startPts = outPts;
                haveClock = true;
            } else {
                const auto target =
                    startTime + std::chrono::duration_cast<clock::duration>(
                                    std::chrono::duration<double>(outPts - startPts));
                // (In slices: close() clears `running` without the lock, so its wake-up can be missed, and
                // after a jump in the timestamps the target can be far away.)
                const auto wanted = [&] { return paused.load() || !running.load() || seekTarget.load() >= 0.0; };
                std::unique_lock<std::mutex> lock(mutex);
                while (!wanted() && clock::now() < target) {
                    queueCv.wait_until(lock, std::min(target, clock::now() + std::chrono::milliseconds(50)));
                }
            }
            // (masterClock, so position(), is the shown picture's: this one is still to come.)
        }

        if (!running.load()) {
            if (drm.fd >= 0) {
                ::close(drm.fd);
            }
            return;
        }
        if (isDrm) {
            pushDrm(drm);
        } else {
            pushFrame(std::move(cpu));
        }
    };

#ifdef PIXELVR_HAVE_PULSE
    double lastPushedEnd = -1.0;  // where the newest queued chunk ends (its track's time)
    // AAC in MP4 / M4A: the encoder's padding after the last real sample decodes as up to a frame or
    // two of silence that FFmpeg leaves in (a gap between gapless album tracks). The stream's length
    // from its edit list says where the music ends; what lies after it is dropped, at most
    // kMaxEndTrim samples per file (a wrong length cannot cut more than that), and only when that
    // length ends within the file's last few packets (endChecked): a stream length shorter than the
    // file's real sound would otherwise cut a piece out of the middle.
    double audioEndPts = -1.0;
    int endTrimmed = 0;
    int endChecked = 0;  // 0 = not yet, 1 = the length ends in the last packets, -1 = it does not
    constexpr int kMaxEndTrim = 4096;
    constexpr int kEndTailPackets = 4;
    auto audioEndInTail = [&]() -> bool {
        if (endChecked == 0) {
            // (Asked at the first chunk past the length: the demuxer's index covers what it read by then.)
            AVStream* st = format->streams[audioStream];
            const int n = avformat_index_get_entries_count(st);
            const AVIndexEntry* e = n > kEndTailPackets ? avformat_index_get_entry(st, n - kEndTailPackets) : nullptr;
            endChecked = (e == nullptr || static_cast<double>(e->timestamp) * av_q2d(st->time_base) <= audioEndPts) ? 1 : -1;
            if (endChecked < 0) PIXELVR_LOG_INFO("MediaEngine: AAC stream length ends before the file's last packets; not trimmed");
        }
        return endChecked > 0;
    };
    auto findAudioEnd = [&] {
        audioEndPts = -1.0;
        endTrimmed = 0;
        endChecked = 0;
        if (!audioOnly || format == nullptr || audioCodec == nullptr || audioStream < 0 ||
            audioCodec->codec_id != AV_CODEC_ID_AAC || format->iformat == nullptr ||
            (std::strstr(format->iformat->name, "mp4") == nullptr && std::strstr(format->iformat->name, "mov") == nullptr)) {
            return;
        }
        const AVStream* st = format->streams[audioStream];
        if (st->duration == AV_NOPTS_VALUE || st->duration <= 0) return;
        const int64_t start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
        audioEndPts = static_cast<double>(start + st->duration) * av_q2d(st->time_base);
    };
    findAudioEnd();
    auto queueChunk = [&](std::vector<uint8_t>&& pcm, double pts, double dur) {
        if (audioOnly) {
            // No video to pace the loop: hold decoding ~1.5 s ahead of playback, by time (64 chunks
            // of FLAC's 4096-sample frames would be ~6 s, and a gapless change is committed that far
            // ahead of being heard: the window in which a queue edit can no longer undo it).
            for (;;) {
                {
                    std::lock_guard<std::mutex> lk(audioMutex);
                    double queued = 0.0;
                    for (const AudioChunk& c : audioQueue) queued += c.duration;
                    if (audioQueue.size() < 64 && queued < kAudioAheadSec) break;
                }
                if (uncommitReq.load()) break;  // (handled at the top of the loop: this chunk may go)
                if (!running.load() || seekTarget.load() >= 0.0) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (pts >= 0.0) lastPushedEnd = pts + dur;
        {
            std::lock_guard<std::mutex> lk(audioMutex);
            // Keep up to ~5s of decoded audio in RAM; never block the video decode loop.
            while (audioQueue.size() >= 250) {
                audioQueue.pop_front();
            }
            audioQueue.push_back(AudioChunk{std::move(pcm), pts, dur, trackSerial.load(std::memory_order_relaxed)});
        }
        audioCv.notify_one();
    };
    auto process_audio = [&]() {
        // The decoder's real output can differ from the stream header swr was set up from
        // (DTS-HD / TrueHD core vs. full layout after a seek, mid-stream changes). Feeding
        // swr frames with fewer planes than it expects reads past them (crash), so follow
        // the frame instead.
        if (frame->format != swrInFormat || frame->sample_rate != swrInRate ||
            av_channel_layout_compare(&frame->ch_layout, &swrInLayout) != 0) {
            AVChannelLayout outLayout;
            av_channel_layout_default(&outLayout, kOutChannels);
            SwrContext* fresh = nullptr;
            if (frame->sample_rate <= 0 || frame->ch_layout.nb_channels <= 0 ||
                swr_alloc_set_opts2(&fresh, &outLayout, AV_SAMPLE_FMT_S16, kOutSampleRate, &frame->ch_layout,
                                    static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr) != 0 ||
                swr_init(fresh) < 0) {
                swr_free(&fresh);
                return;  // drop this frame rather than convert it wrongly
            }
            PIXELVR_LOG_INFO("MediaEngine: audio input changed to %d ch, %d Hz, %s; resampler rebuilt",
                             frame->ch_layout.nb_channels, frame->sample_rate,
                             av_get_sample_fmt_name(static_cast<AVSampleFormat>(frame->format)));
            swr_free(&swr);
            swr = fresh;
            av_channel_layout_uninit(&swrInLayout);
            av_channel_layout_copy(&swrInLayout, &frame->ch_layout);
            swrInFormat = frame->format;
            swrInRate = frame->sample_rate;
        }
        // Every plane swr will read must exist (a frame without them crashed swr_convert).
        if (frame->nb_samples <= 0 || frame->extended_data == nullptr) return;
        const int planes = av_sample_fmt_is_planar(static_cast<AVSampleFormat>(frame->format)) ? frame->ch_layout.nb_channels : 1;
        for (int pl = 0; pl < planes; ++pl) {
            if (frame->extended_data[pl] == nullptr) {
                PIXELVR_LOG_WARN("MediaEngine: audio frame without plane %d of %d dropped", pl, planes);
                return;
            }
        }
        const int maxOut = swr_get_out_samples(swr, frame->nb_samples);
        if (maxOut <= 0) {
            return;
        }
        std::vector<uint8_t> pcm(static_cast<std::size_t>(maxOut) * kOutChannels * 2);
        uint8_t* out[1] = {pcm.data()};
        const int got =
            swr_convert(swr, out, maxOut,
                        const_cast<const uint8_t**>(frame->extended_data),
                        frame->nb_samples);
        if (got <= 0) {
            return;
        }
        const std::size_t bytes = static_cast<std::size_t>(got) * kOutChannels * 2;
        pcm.resize(bytes);
        // A newer seek is pending: this sound is about to be flushed, so don't
        // queue it (repeated seeks then don't blip audio from each position).
        // Sound before the current target is dropped by the trim below.
        if (seekTarget.load() >= 0.0) {
            return;
        }
        if (!pa && !testSink) {
            return;
        }

        int64_t ts = frame->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE) {
            ts = frame->pts;
        }
        double pts = (ts != AV_NOPTS_VALUE) ? (ts * av_q2d(audioTimeBase)) : -1.0;
        double dur = static_cast<double>(got) / static_cast<double>(kOutSampleRate);

        // After a seek, drop the sound before the target and trim the chunk
        // that straddles it, so audio starts exactly where the video does.
        if (audioDiscardUntil >= 0.0 && pts >= 0.0) {
            if (pts + dur <= audioDiscardUntil) {
                return;  // wholly before the target
            }
            if (pts < audioDiscardUntil) {
                const auto skipSamples =
                    static_cast<std::size_t>((audioDiscardUntil - pts) * kOutSampleRate);
                const std::size_t skip = skipSamples * kOutChannels * 2;
                if (skip > 0 && skip < pcm.size()) {
                    pcm.erase(pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(skip));
                    pts += static_cast<double>(skipSamples) / kOutSampleRate;
                    dur = static_cast<double>(pcm.size() / (kOutChannels * 2)) / kOutSampleRate;
                }
            }
            audioDiscardUntil = -1.0;
        }
        if (audioEndPts > 0.0 && pts >= 0.0 && endTrimmed < kMaxEndTrim &&
            pts + dur > audioEndPts + 0.5 / kOutSampleRate && audioEndInTail()) {
            const std::size_t frames = pcm.size() / (kOutChannels * 2);
            const auto keep = static_cast<std::size_t>(
                std::clamp(std::lround((audioEndPts - pts) * kOutSampleRate), 0L, static_cast<long>(frames)));
            endTrimmed += static_cast<int>(frames - keep);
            if (keep == 0) return;
            pcm.resize(keep * kOutChannels * 2);
            dur = static_cast<double>(keep) / kOutSampleRate;
        }

        queueChunk(std::move(pcm), pts, dur);
    };
    // The resampler's last samples (its filter delay), at a track's end: a chunk of its own.
    // Afterwards the resampler is set up again for whatever comes next.
    auto flushSwrTail = [&]() {
        if (swr == nullptr) return;
        if (seekTarget.load() < 0.0 && (pa != nullptr || testSink)) {
            const int n = swr_get_out_samples(swr, 0);
            if (n > 0) {
                std::vector<uint8_t> pcm(static_cast<std::size_t>(n) * kOutChannels * 2);
                uint8_t* out[1] = {pcm.data()};
                const int got = swr_convert(swr, out, n, nullptr, 0);
                if (got > 0) {
                    pcm.resize(static_cast<std::size_t>(got) * kOutChannels * 2);
                    queueChunk(std::move(pcm), lastPushedEnd, static_cast<double>(got) / kOutSampleRate);
                }
            }
        }
        swrInFormat = -1;  // (process_audio builds a fresh one for the next frame)
    };
#endif

    auto hwDecoder = [&] {
        return videoDecoder != nullptr && std::strstr(videoDecoder->name, "v4l2m2m") != nullptr;
    };
    const int64_t startHalfTicks = std::max<int64_t>(1, std::llround(halfFrame / std::max(1e-9, av_q2d(timeBase))));
    // Decode errors of the hardware decoder, counted from what libavcodec reports, not from its log: a
    // picture the driver flagged (V4L2_BUF_FLAG_ERROR: "capture: driver decode error") comes out with
    // FF_DECODE_ERROR_INVALID_BITSTREAM in decode_error_flags, and a call can return AVERROR_INVALIDDATA.
    // 3 within 2 s ask for a reopen in software (hwFallbackPending, acted on at the top of the loop).
    bool hwFallbackPending = false;
    auto noteHwDecodeError = [&] {
        if (errorFallback.onDecodeError(hwDecoder(), steadyNowMs())) hwFallbackPending = true;
        return hwFallbackPending;
    };

    // Takes every frame the decoder has ready; returns how many.
    auto drain = [&](AVCodecContext* ctx, bool video) -> int {
        int got = 0;
        if (ctx == nullptr) return 0;
        for (;;) {
            const int rc = avcodec_receive_frame(ctx, frame);
            if (rc != 0) {
                if (video && rc == AVERROR_INVALIDDATA) noteHwDecodeError();
                break;
            }
            if (video && (frame->decode_error_flags & FF_DECODE_ERROR_INVALID_BITSTREAM) != 0 && hwDecoder()) {
                // A picture the driver flagged is never shown (stale or garbled buffer); it counts as an
                // error, and as a sign of life for the no-picture breaker (the decoder does answer).
                const bool trip = noteHwDecodeError();
                av_frame_unref(frame);
                progressReset();
                startGuard.picture();
                if (trip || !running.load()) break;  // (tripped: the software decoder takes over)
                continue;
            }
            if (video && startGuard.watching() && hwDecoder()) {
                const int64_t ts = videoTimestamp(*frame);
                if (ts != AV_NOPTS_VALUE && startKeyPts != AV_NOPTS_VALUE &&
                    decoder_policy::startSkippedHead(ts, startKeyPts, startHalfTicks)) {
                    // Not the picture this start was for: left out, and recoverStart() decides.
                    startSkipped = true;
                    av_frame_unref(frame);
                    break;
                }
            }
            if (video && videoSkipTo != AV_NOPTS_VALUE) {
                const int64_t ts = videoTimestamp(*frame);
                if (ts != AV_NOPTS_VALUE && ts <= videoSkipTo) {
                    progressReset();
                    av_frame_unref(frame);
                    continue;
                }
                videoSkipTo = AV_NOPTS_VALUE;
            }
            ++got;
            if (video) {
                progressReset();  // (frames dropped after a seek count: the decoder works)
                startGuard.picture();
                process_video(frame);  // (the deinterlacer runs inside, past the seek discards)
                lastVideoOut = clock::now();  // (process_video may have waited for a queue slot)
            }
#ifdef PIXELVR_HAVE_PULSE
            else {
                process_audio();
            }
#endif
            if (!running.load()) {
                break;
            }
        }
        return got;
    };

    // A hardware session that does not start or stopped: packets go in, no picture comes out. Only
    // asked while packets are fed (not paused, not at the end), so waits for data never count.
    auto decoderDead = [&](const char*& why) -> bool {
        if (audioOnly || codec == nullptr || !hwDecoder()) return false;
        const double quiet = std::chrono::duration<double>(clock::now() - lastVideoOut).count();
        const uint32_t pe = pollErrs.load(std::memory_order_relaxed) - pollErrsAtFrame;
        if (pe >= 64 && pktsSinceFrame >= 16) {
            why = "the session reports POLLERR";
            return true;
        }
        if (hardErrors >= 30) {
            why = "packets refused";
            return true;
        }
        // (A working decoder holds about 4 + 16 packets before its first picture.)
        // Only once a key frame went in (a long-GOP stream entered mid-GOP gives nothing before its
        // next one), or after 15 s for a stream without key flags.
        if ((keysSinceFrame >= 1 || quiet >= 15.0) && pktsSinceFrame >= 48 && quiet >= 3.0) {
            why = "no picture";
            return true;
        }
        return false;
    };
    // Where playback stands, to start again from.
    auto resumePoint = [&] {
        const double shown = displayPos.load();
        return std::max(0.0, shown >= 0.0 ? shown : masterClock.load());
    };
    // Starts decoding again at `at` through the seek path (which reopens the decoder), unless the
    // user asked for a seek meanwhile: theirs wins. Not a user seek: position() keeps its value.
    auto internalSeek = [&](double at) {
        double none = -1.0;
        seekTarget.compare_exchange_strong(none, at);
    };
    // Asked while packets are fed and nothing came out: the start guard's one fresh session, through the seek
    // path, before the breaker (tripDecoder) gives this one up. fullMs: how long the session has refused a
    // packet as full; dead: decoderDead() said so. True when a new start is on its way.
    auto recoverStart = [&](int64_t fullMs, bool dead) -> bool {
        // (A skipped start that gets no retry goes on from the picture it gives.)
        const bool skipped = std::exchange(startSkipped, false);
        struct Accept {
            decoder_policy::StartGuard& guard;
            bool on;
            ~Accept() { if (on) guard.picture(); }
        } accept{startGuard, skipped};
        if (audioOnly || codec == nullptr || !hwDecoder() || hardErrors > 0 || hwStepMode.load() || scrubActive.load() ||
            pollErrs.load(std::memory_order_relaxed) - pollErrsAtFrame >= 16) return false;  // (a refused session: the breaker's)
        // (A paused forward step feeds this session but never restarts it; a paused seek just did.)
        if (paused.load() && !stepResumePending() && displayPos.load() < 0.0) {
            std::lock_guard<std::mutex> lock(mutex);
            if (primed) return false;
        }
        const int packets = startGuard.packets();
        if (!startGuard.ask(steadyNowMs(), fullMs, dead, skipped)) return false;
        accept.on = false;
        const double quiet = std::chrono::duration<double>(clock::now() - lastVideoOut).count();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (seekTarget.load() >= 0.0) return true;  // (a newer seek starts a session of its own)
            const double at = resumePoint();
            startRetry = {true, seekSerial, at};
            seekTarget.store(at);  // (not a user seek: the serial, the step's anchor and position() stay)
        }
        PIXELVR_LOG_WARN("MediaEngine: the hardware decoder gives no picture (%d packets, %.1f s%s): starting it again", packets, quiet,
                         skipped ? ", only later ones" : fullMs > 0 ? ", it takes no more" : "");
        return true;
    };
    constexpr int kMaxDecoderTrips = 5;  // failing sessions per file, retries included
    // Stops a dead hardware session: first once more with fewer capture buffers (the firmware
    // refuses a session that asks for too many), then software where it can keep up, else no picture
    // and a reason for the user. The session is freed at once (it holds the firmware's resources).
    auto tripDecoder = [&](const char* why) {
        const bool hw = hwDecoder();
        const std::string holders = hw ? decoderHolders() : std::string();
        const double quiet = std::chrono::duration<double>(clock::now() - lastVideoOut).count();
        // (No path here: nothing about the file is logged, so nothing about a vault file either.)
        PIXELVR_LOG_WARN("MediaEngine: %s video decoder stopped (%s): %d packets and %.1f s without a picture, "
                         "%u POLLERR, %d errors, %d capture buffers%s%s%s",
                         hw ? "hardware" : "software", why, pktsSinceFrame, quiet, pollErrs.load(std::memory_order_relaxed) - pollErrsAtFrame,
                         hardErrors, captureBuffers, holders.empty() ? "" : " (decoder also open in: ",
                         holders.c_str(), holders.empty() ? "" : ")");
        {
            // Release every held dma-buf first, as for a seek.
            std::unique_lock<std::mutex> lock(mutex);
            clearQueues();
            releaseReq.store(true);
            releaseCv.wait_for(lock, std::chrono::milliseconds(150), [&] {
                return !releaseReq.load() || !running.load();
            });
        }
        if (codec != nullptr) avcodec_free_context(&codec);
        ++hwTrips;
        // (decoderSwitches goes up last on every path below, with release order: whoever sees the
        // change also sees decoderFailed, lastError and hwBlockedBy as they are now.)
        AVStream* vs = format->streams[videoStream];
        const double at = resumePoint();
        if (hw && !reducedBuffers && captureBuffers > 0 &&
            captureBuffers > captureBufferRequest(vs->codecpar->width, vs->codecpar->height, highBitDepth, decoderDrm, true,
                                                  vs->codecpar->codec_id)) {
            reducedBuffers = true;
            chooseCaptureBuffers(vs->codecpar);
            PIXELVR_LOG_INFO("MediaEngine: trying the hardware decoder again with %d capture buffers", captureBuffers);
            internalSeek(at);
            progressReset();
            decoderSwitches.fetch_add(1, std::memory_order_release);
            return;
        }
        if (hw && swFallbackAllowed && !usingDrm.load()) {
            // (Only before any dma-buf frame was shown: the screen then takes the copied frames as
            // for any software file.)
            if (const AVCodec* sw = softwareDecoderFor(vs->codecpar->codec_id)) {
                videoDecoder = sw;
                decoderDrm = false;
                chooseCaptureBuffers(vs->codecpar);
                {
                    std::lock_guard<std::mutex> lock(statusMutex);
                    hwBlockedBy = holders;
                    codecName = std::string(sw->name) + " (sw)";
                }
                PIXELVR_LOG_WARN("MediaEngine: playing on in software (%s)", sw->name);
                internalSeek(at);
                progressReset();
                decoderSwitches.fetch_add(1, std::memory_order_release);
                return;
            }
        }
        // Given up. A later seek may try again, after a wait that grows with each failure.
        failedIdle = true;
        if (paused.load() && !stepResumePending()) {
            std::lock_guard<std::mutex> lock(mutex);
            finishEmptySeekLocked();  // (a paused seek ends on the picture that is up)
        }
        nextDecoderRetry = clock::now() + std::chrono::seconds(2 << std::min(hwTrips, 4));
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            if (hw) hwBlockedBy = holders;
            lastError = !hw              ? std::string("the video could not be decoded")
                        : holders.empty() ? std::string("the hardware video decoder would not start")
                                          : "the hardware video decoder would not start (also in use by " + holders + ")";
        }
        decoderFailed.store(true);
        decoderSwitches.fetch_add(1, std::memory_order_release);
        PIXELVR_LOG_WARN("MediaEngine: no picture: the %s video decoder gave up (retry %s)", hw ? "hardware" : "software",
                         hwTrips < kMaxDecoderTrips ? "on the next seek" : "when the file is opened again");
    };

    // Too many hardware decode errors (noteHwDecodeError): the video goes on in software, from where
    // it stands, through the seek path (a fresh decoder; audio is re-anchored there, pause is untouched).
    // Once per open, and the file is banned from the hardware for the rest of this run, so the next
    // open of it, or a playlist coming back to it, starts in software. No hardware session is opened
    // here, so the minimum gap between sessions is not at stake. Logged without a file name.
    auto fallBackToSoftware = [&] {
        hwFallbackPending = false;
        AVStream* vs = format->streams[videoStream];
        const AVCodec* sw = softwareDecoderFor(vs->codecpar->codec_id);
        if (sw == nullptr || !hwDecoder()) return;
        // (Same rule as tripDecoder: software only where it keeps up; above that it would only stutter.)
        if (!swFallbackAllowed) {
            PIXELVR_LOG_WARN("MediaEngine: hardware decoder %s reported decode errors; software cannot keep up with this video, staying on the hardware",
                             videoDecoder->name);
            return;
        }
        // (Back from a given-up decoder: the seek below starts it again.)
        if (failedIdle) {
            failedIdle = false;
            decoderFailed.store(false);
            std::lock_guard<std::mutex> lock(statusMutex);
            lastError.clear();
        }
        const std::string hwName = videoDecoder->name;
        const double at = resumePoint();
        hwBanList().ban(hwBanKey);
        videoDecoder = sw;
        decoderDrm = false;
        usingDrm.store(false);  // (the screen takes the copied frames; the dma-buf it holds goes with the seek)
        chooseCaptureBuffers(vs->codecpar);
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            codecName = std::string(sw->name) + " (sw)";
            hwBlockedBy.clear();
        }
        PIXELVR_LOG_WARN("MediaEngine: hardware decoder %s reported %d decode errors within %d ms: reopening the video in software (%s) at %.1f s, hardware off for this file",
                         hwName.c_str(), decoder_policy::kErrorsToTrip, static_cast<int>(decoder_policy::kErrorWindowMs),
                         sw->name, at);
        internalSeek(at);
        decoderSwitches.fetch_add(1, std::memory_order_release);
    };

    constexpr int kMaxPacketsInFlight = 64;
    bool ptsSeen = false;  // a packet with a time was read since the start or the last seek

#ifdef PIXELVR_HAVE_PULSE
    // What this thread plays from, moved between the engine and a gapless source (both ways).
    auto takeCurrentInto = [&](AudioSource& dst) {
        dst.format = format;
        dst.avio = avio;
        dst.codec = audioCodec;
        dst.stream = audioStream;
        dst.tb = audioTimeBase;
        dst.network = networkSource.load();
        dst.duration = srcDuration;
        dst.formatStart = formatStart;
        dst.ioAbort = std::move(formatIoAbort);  // (travels with the format)
        format = nullptr;
        avio = nullptr;
        audioCodec = nullptr;
    };
    auto installFrom = [&](AudioSource& src) {
        {
            // (abort() from other threads reaches whichever reader is current)
            std::lock_guard<std::mutex> lk(readerMutex);
            std::swap(remoteReader, src.reader);
        }
        format = src.format;
        avio = src.avio;
        audioCodec = src.codec;
        audioStream = src.stream;
        audioTimeBase = src.tb;
        srcDuration = src.duration;
        formatStart = src.formatStart;
        networkSource.store(src.network);
        formatIoAbort = std::move(src.ioAbort);  // (the file's I/O still calls it: alive with the format)
        src.format = nullptr;
        src.avio = nullptr;
        src.codec = nullptr;
        format->interrupt_callback.callback = &Impl::engineInterrupt;
        format->interrupt_callback.opaque = this;
    };
    auto resetForTrack = [&]() {
        audioDiscardUntil = -1.0;
        eofFlushed = false;
        readRetries = 0;
        midReadErrors = 0;
        audioErrors = 0;
        endProbeSize = -1;
        lastPacketPts = 0.0;
        ptsSeen = false;
        lastPushedEnd = -1.0;
        // (httpSource stays false: an http track never changes gaplessly, trySwapToNext)
    };
    // Gapless: at this track's real end, continue with the prepared next one (if it is ready) on
    // the same audio output. The sound already queued plays on; the audio thread notices the new
    // track number and moves the clock over (audioThreadLoop).
    auto trySwapToNext = [&]() -> bool {
        // (Not from an http track either: a swap back to it would lose its reconnect handling.)
        if (!audioOnly || !running.load() || seekTarget.load() >= 0.0 || vaultIo || httpSource || format == nullptr) {
            return false;
        }
        std::shared_ptr<AudioSource> src;
        {
            std::lock_guard<std::mutex> lk(nextMutex);
            if (!next || next->state.load() != MediaEngine::NextState::Ready) return false;
            next->state.store(MediaEngine::NextState::Committed);
            src = next;
        }
        const AVCodecContext* nc = src->codec;
        const bool sameFormat = swr != nullptr && nc->sample_fmt == swrInFormat && nc->sample_rate == swrInRate &&
                                av_channel_layout_compare(&nc->ch_layout, &swrInLayout) == 0;
        // The same input format keeps the resampler as it is (44.1 -> 48 kHz stays continuous);
        // another one gets the old resampler's tail first (process_audio then builds a new one).
        if (!sameFormat) flushSwrTail();
        if (retired) dispose(std::move(retired));
        auto old = std::make_shared<AudioSource>();
        old->state.store(MediaEngine::NextState::Committed);
        takeCurrentInto(*old);
        installFrom(*src);
        old->reader = std::move(src->reader);  // (the old track's read-ahead, swapped out above)
        src->reader = std::make_unique<ReadAhead>();
        retired = std::move(old);
        src->serial = trackSerial.load() + 1;
        trackSerial.store(src->serial);
        {
            std::lock_guard<std::mutex> lk(mutex);
            announced = src;
        }
        resetForTrack();
        findAudioEnd();
        subtitleStream.store(-1);  // (a track number of the old file)
        {
            std::lock_guard<std::mutex> lock(statusMutex);
            lastError.clear();
        }
        PIXELVR_LOG_INFO("MediaEngine: gapless change to the next track (%s)",
                         sameFormat ? "same format" : "new format");
        return true;
    };
    // A seek the app made before it took the change (takeTrackChange): back to the old track, heard
    // or not, since the seek is in that track's time. `back` is the change, taken out of `announced`
    // under the same lock that took the seek, so the app cannot take it in between (takeTrackChange
    // also waits while a seek is pending).
    auto swapBack = [&](std::shared_ptr<AudioSource> back) {
        if (!back || !retired) return;
        std::shared_ptr<AudioSource> old = std::move(retired);
        takeCurrentInto(*back);
        installFrom(*old);
        back->reader = std::move(old->reader);  // (the new track's read-ahead, swapped out above)
        old->reader = std::make_unique<ReadAhead>();
        {
            std::lock_guard<std::mutex> lk(nextMutex);
            if (next == back) next.reset();  // (the app prepares it again)
        }
        dispose(std::move(back));
        trackSerial.store(trackSerial.load() + 1);
        resetForTrack();
        findAudioEnd();
        swrInFormat = -1;
        PIXELVR_LOG_INFO("MediaEngine: seek before the track change was taken: back to the current one");
    };
    // cancelNext after the change was committed (a queue edit in the last seconds): while the old
    // track still has sound queued, the change is undone. The new track's queued sound is dropped and
    // the old track is back, at its end (eofFlushed); the app then prepares the right next track, or
    // the normal open follows at the end. Once only the new track's sound is left it is too late.
    auto uncommit = [&]() {
        if (!retired) return;
        const uint32_t newTrack = trackSerial.load();
        std::shared_ptr<AudioSource> back;
        double oldEnd = -1.0;
        {
            std::lock_guard<std::mutex> lk(mutex);  // (then audioMutex: the order the seek path uses)
            if (!announced || announced->audible || announced->serial != newTrack) return;
            std::lock_guard<std::mutex> alk(audioMutex);
            const bool oldQueued = std::any_of(audioQueue.begin(), audioQueue.end(),
                                               [&](const AudioChunk& c) { return c.track != newTrack; });
            if (!oldQueued) return;
            back = std::move(announced);
            while (!audioQueue.empty() && audioQueue.back().track == newTrack) audioQueue.pop_back();
            oldEnd = audioQueue.back().pts + audioQueue.back().duration;  // (an old chunk is left)
        }
        std::shared_ptr<AudioSource> old = std::move(retired);
        takeCurrentInto(*back);
        installFrom(*old);
        back->reader = std::move(old->reader);  // (the new track's read-ahead, swapped out above)
        old->reader = std::make_unique<ReadAhead>();
        {
            std::lock_guard<std::mutex> lk(nextMutex);
            if (next == back) next.reset();
        }
        dispose(std::move(back));
        trackSerial.store(newTrack - 1);  // (the old track's sound in the queue keeps its number)
        resetForTrack();
        findAudioEnd();
        lastPushedEnd = oldEnd;
        eofFlushed = true;  // (its decoder was drained when the change was made)
        swrInFormat = -1;   // (a fresh resampler for whatever comes next)
        PIXELVR_LOG_INFO("MediaEngine: committed track change undone (the queue changed)");
    };
#endif

    const char* deferredDecoderTrip = nullptr;
    auto handleDecoderTrip = [&](const char* why) {
        // A paused forward step may feed the existing decoder, but never restarts it. (A paused seek has just
        // restarted it, and waits for its picture: it goes on as while playing.)
        if (paused.load() && !stepResumePending() && displayPos.load() < 0.0) deferredDecoderTrip = why;
        else tripDecoder(why);
    };

    // ---- Live scrub previews on this session (decoder_policy.hpp section 5, SCRUB_HW_PLAN.md b4) ----
    // While a scrub holds playback, each preview is one keyframe packet fed to the open session: no
    // flush, no reopen, no new session. The demuxer seeks to the keyframe (index entry), the packet goes
    // in (H.264 / HEVC: with an end-of-sequence NAL unit after it, so the decoder outputs it at once and
    // the next keyframe starts a new sequence), and pictures come out until the one with the keyframe's
    // timestamp: older ones (decoded before the scrub, or pushed out late) are dropped, which hands their
    // capture buffers straight back. If the picture does not come, the same packet is sent again (at most
    // kScrubHwMaxPushes) to push it out of a decoder that holds it. Any error, POLLERR, or no picture
    // within kScrubHwNoFrameMs ends hardware previews for the file (scrubHwBanList); the gesture goes on
    // with the software step decoder, the session is left alone until the release seek reopens it.
    const char* demuxerName = (format != nullptr && format->iformat != nullptr) ? format->iformat->name : "";
    // (A complete keyframe index from the header: MP4 / MOV and Matroska / WebM. MPEG-TS builds its
    // index while reading, so a lookup ahead of what was played would find a keyframe far behind.)
    const bool fullIndex = std::strstr(demuxerName, "mov") != nullptr || std::strstr(demuxerName, "matroska") != nullptr;
    const keyframe_feed::Codec feedCodec = vStream == nullptr ? keyframe_feed::Codec::Other
                                           : vStream->codecpar->codec_id == AV_CODEC_ID_H264 ? keyframe_feed::Codec::H264
                                           : vStream->codecpar->codec_id == AV_CODEC_ID_HEVC ? keyframe_feed::Codec::Hevc
                                                                                            : keyframe_feed::Codec::Other;
    const int feedNalLength = vStream == nullptr ? -1
                              : keyframe_feed::nalLengthSize(feedCodec, vStream->codecpar->extradata,
                                                             static_cast<size_t>(std::max(0, vStream->codecpar->extradata_size)));
    // (PIXELVR_SCRUB_HW_EOS=0: no end-of-sequence unit; PIXELVR_SCRUB_HW_PUSHES=n: re-sends. Testing.)
    const char* eosEnv = std::getenv("PIXELVR_SCRUB_HW_EOS");
    const bool feedEos = eosEnv == nullptr || std::strcmp(eosEnv, "0") != 0;
    const char* pushEnv = std::getenv("PIXELVR_SCRUB_HW_PUSHES");
    const int feedMaxPushes = pushEnv != nullptr ? std::clamp(std::atoi(pushEnv), 0, 8) : decoder_policy::kScrubHwMaxPushes;
    const int64_t halfTicks = std::max<int64_t>(1, std::llround(halfFrame / std::max(1e-9, av_q2d(timeBase))));
    const long long videoPixels = vStream != nullptr ? static_cast<long long>(vStream->codecpar->width) * vStream->codecpar->height : 0;
    // A stream with reordering (B-frames): the Iris firmware keeps the keyframe's picture until the next
    // IRAP picture comes, end-of-sequence unit or not (measured 2026-12-21, HEVC 4K: one re-send each
    // time). So the copy that pushes it out goes in right after it instead of after the wait.
    const bool eagerPush = vStream != nullptr && feedCodec != keyframe_feed::Codec::Other && vStream->codecpar->video_delay > 0;
    AVPacket* keyPacket = av_packet_alloc();
    AVPacket* feedPacket = av_packet_alloc();
    std::vector<uint8_t> feedBytes;
    uint64_t servedGesture = 0;
    // (The index's last entry is trusted only near the stream's end: keyframe_feed::indexEntryTrusted.)
    const auto indexTrusted = [&](const AVIndexEntry* e) {
        if (vStream == nullptr || e == nullptr) return false;
        const int n = avformat_index_get_entries_count(vStream);
        const AVIndexEntry* last = n > 0 ? avformat_index_get_entry(vStream, n - 1) : nullptr;
        if (last == nullptr) return false;
        const AVRational tb = vStream->time_base;
        const int64_t start = vStream->start_time != AV_NOPTS_VALUE ? vStream->start_time : 0;
        const int64_t length = vStream->duration != AV_NOPTS_VALUE && vStream->duration > 0 ? vStream->duration
                               : format != nullptr && format->duration > 0 ? av_rescale_q(format->duration, AV_TIME_BASE_Q, tb)
                                                                           : 0;
        const int64_t slack = av_rescale_q(10, AVRational{1, 1}, tb);  // (a long GOP before the end)
        return keyframe_feed::indexEntryTrusted(e == last, last->timestamp, length > 0 ? start + length : 0, slack);
    };
    int64_t hwShownKeyPos = -1;              // index position of the keyframe whose GOP is on the screen
    int64_t hwShownTicks = AV_NOPTS_VALUE;   // and that picture's timestamp
    int hwPreviewLogs = 0;
    auto updateScrubRefusal = [&] {
        decoder_policy::ScrubHwConditions c;
        c.hardwareSession = !audioOnly && codec != nullptr && hwDecoder();
        c.frameSequential = frameSeq;
        c.drainedAtEnd = eofFlushed;
        c.failing = hwFallbackPending || deferredDecoderTrip != nullptr || failedIdle;
        c.resumePending = resume.anchor != AV_NOPTS_VALUE;
        c.httpStream = httpSource;
        c.indexed = fullIndex && vStream != nullptr && avformat_index_get_entries_count(vStream) > 0 &&
                    keyPacket != nullptr && feedPacket != nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            c.primed = primed && shownTicks != AV_NOPTS_VALUE;
        }
        // (seek() sets displayPos at once and it stays until the target's picture is up: a gesture on the
        // session then goes to the software decoder, which decodes that picture as playback does.)
        c.seekPending = seekTarget.load() >= 0.0 || displayPos.load() >= 0.0;
        scrubHwRefusalNow.store(decoder_policy::scrubHwRefusal(c));
    };
    const auto hwScrubActive = [&] {
        return scrubActive.load() && scrubPath.load() == static_cast<int>(decoder_policy::ScrubPath::Hardware);
    };
    // One request from scrubPreview(): answered here (same keyframe, or its picture queued for the screen),
    // or handed to the software decoder.
    auto serveHwScrub = [&] {
        HwScrubRequest req;
        int64_t shownNow = AV_NOPTS_VALUE;
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!hwScrubReq.pending || !hwScrubActive()) {
                queueCv.wait_for(lock, std::chrono::milliseconds(10));
                return;
            }
            hwScrubReq.pending = false;
            hwScrubReq.inFlight = true;
            req = hwScrubReq;
            shownNow = shownTicks;
        }
        const auto stillWanted = [&] {
            return running.load() && seekTarget.load() < 0.0 && hwScrubActive();
        };
        // Gives up on the hardware for this gesture (and with `ban`, for the file in this run).
        const auto toSoftware = [&](const char* why, bool ban) {
            if (ban) scrubHwBanList().ban(hwBanKey);
            std::lock_guard<std::mutex> lock(mutex);
            if (req.gesture != scrubGesture || !scrubActive.load()) return;
            if (scrubPath.load() == static_cast<int>(decoder_policy::ScrubPath::Hardware)) scrubToSoftwareLocked(why);
        };
        if (req.gesture != servedGesture) {
            // The gesture's first request: what is on the screen now (a playback picture mid-GOP).
            servedGesture = req.gesture;
            hwPreviewLogs = 0;
            hwShownTicks = shownNow;
            const AVIndexEntry* e = shownNow != AV_NOPTS_VALUE
                                        ? avformat_index_get_entry_from_timestamp(vStream, shownNow, AVSEEK_FLAG_BACKWARD)
                                        : nullptr;
            hwShownKeyPos = e != nullptr ? e->pos : -1;
        }
        const auto t0 = clock::now();
        const AVIndexEntry* key = avformat_index_get_entry_from_timestamp(vStream, req.anchor, AVSEEK_FLAG_BACKWARD);
        if (key == nullptr) key = avformat_index_get_entry_from_timestamp(vStream, req.anchor, 0);  // (before the first)
        if (key == nullptr) {
            toSoftware("no keyframe in the index", false);
            return;
        }
        // The picture on the screen is in this GOP and not after the target: nothing better without
        // decoding on (keyframes only here).
        const auto sameAsShown = [&](int64_t pos) {
            return pos >= 0 && pos == hwShownKeyPos && hwShownTicks != AV_NOPTS_VALUE && req.anchor >= hwShownTicks - halfTicks;
        };
        const auto answerSame = [&] {
            std::lock_guard<std::mutex> lock(mutex);
            if (req.gesture == scrubGesture && hwPreviewCurrentLocked(req.id)) {
                hwScrubReq.inFlight = false;
                hwScrubReq.sameReady = true;  // (as the software decoder's answer: taken by the screen's poll)
            }
        };
        // (The index is by decode time: near a GOP's start it may name the next keyframe; the seek below,
        // by presentation time, finds the right one, and the packet's position is checked again.)
        if (sameAsShown(key->pos) && indexTrusted(key)) {
            answerSame();
            return;
        }
        // The keyframe's packet: a seek to the target itself (MP4 + HEVC: the demuxer only lands on an
        // open-GOP keyframe that is not after the requested time).
        if (avformat_seek_file(format, videoStream, INT64_MIN, req.anchor, req.anchor, 0) < 0 &&
            avformat_seek_file(format, videoStream, INT64_MIN, req.anchor, INT64_MAX, 0) < 0) {
            toSoftware("the keyframe could not be read", false);
            return;
        }
        bool haveKey = false;
        while (stillWanted() && clock::now() - t0 < std::chrono::milliseconds(decoder_policy::kScrubHwReadMs)) {
            av_packet_unref(keyPacket);
            if (av_read_frame(format, keyPacket) < 0) break;
            if (keyPacket->stream_index != videoStream) continue;  // (sound, subtitles: not now)
            if ((keyPacket->flags & AV_PKT_FLAG_KEY) != 0) {
                haveKey = true;
                break;
            }
        }
        if (!stillWanted()) {
            av_packet_unref(keyPacket);
            return;  // (released or dropped meanwhile: the seek path takes over)
        }
        if (!haveKey) {
            av_packet_unref(keyPacket);
            toSoftware("the keyframe could not be read", false);
            return;
        }
        const int64_t keyPts = keyPacket->pts != AV_NOPTS_VALUE ? keyPacket->pts : keyPacket->dts;
        const int64_t keyPos = keyPacket->pos >= 0 ? keyPacket->pos : key->pos;
        if (sameAsShown(keyPos)) {
            av_packet_unref(keyPacket);
            answerSame();
            return;
        }
        AVPacket* feed = keyPacket;
        if (feedEos && keyframe_feed::withEndOfSequence(feedCodec, feedNalLength, keyPacket->data,
                                                        static_cast<size_t>(keyPacket->size), feedBytes)) {
            av_packet_unref(feedPacket);
            if (av_new_packet(feedPacket, static_cast<int>(feedBytes.size())) == 0 &&
                av_packet_copy_props(feedPacket, keyPacket) == 0) {
                std::memcpy(feedPacket->data, feedBytes.data(), feedBytes.size());
                feed = feedPacket;
            }
        }
        // Feed it and take pictures until its own comes out.
        const uint32_t pollErrs0 = pollErrs.load(std::memory_order_relaxed);
        const int64_t pushWaitMs = decoder_policy::scrubHwPushWaitMs(videoPixels);
        int errors = 0, stale = 0, pushes = 0;
        bool sent = false, shown = false, lost = false, superseded = false;
        const auto feedStart = clock::now();
        auto sentAt = feedStart;
        auto pushedAt = sentAt;
        const auto sendFeed = [&]() -> int {
            const int rc = avcodec_send_packet(codec, feed);
            if (rc != 0 && rc != AVERROR(EAGAIN)) ++errors;
            return rc;
        };
        if (sendFeed() == 0) {
            sent = true;
            sentAt = pushedAt = clock::now();
        }
        while (errors == 0 && stillWanted()) {
            const int rc = avcodec_receive_frame(codec, frame);
            if (rc == 0) {
                const int64_t ts = videoTimestamp(*frame);
                const bool flagged = frame->decode_error_flags != 0 || (frame->flags & AV_FRAME_FLAG_CORRUPT) != 0;
                if (flagged) ++errors;
                const bool match = sent && ts != AV_NOPTS_VALUE && std::llabs(ts - keyPts) <= halfTicks;
                if (match && !flagged) {
                    uint64_t before = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        before = serial;
                    }
                    videoDiscardUntil = -1.0;
                    hwPreviewPushing = true;
                    hwPreviewPushId = req.id;  // (pushDrm / pushFrame drop it if the screen gave up on it)
                    process_video(frame);  // (packs it as playback does: dma-buf or NV12 copy, queued for the screen)
                    hwPreviewPushing = false;
                    std::lock_guard<std::mutex> lock(mutex);
                    shown = serial != before;
                    superseded = !shown && !hwPreviewCurrentLocked(req.id);
                    lost = !shown && !superseded;
                }
                av_frame_unref(frame);
                if (match) break;
                ++stale;
                continue;
            }
            if (rc == AVERROR_EOF || (rc != AVERROR(EAGAIN))) {
                ++errors;  // (a drained or failing session)
                break;
            }
            const auto now = clock::now();
            if (!sent) {
                // (A session that never takes the packet: the same limit as one that never answers it.)
                if (now - feedStart > std::chrono::milliseconds(decoder_policy::kScrubHwNoFrameMs)) break;
                if (sendFeed() == 0) {
                    sent = true;
                    sentAt = pushedAt = now;
                }
            } else if (now - sentAt > std::chrono::milliseconds(decoder_policy::kScrubHwNoFrameMs)) {
                break;
            } else if (pushes < feedMaxPushes &&
                       ((eagerPush && pushes == 0) || now - pushedAt >= std::chrono::milliseconds(pushWaitMs))) {
                if (sendFeed() == 0) {
                    ++pushes;
                    pushedAt = now;
                }
            }
            if (pollErrs.load(std::memory_order_relaxed) != pollErrs0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        av_packet_unref(keyPacket);
        if (feed == feedPacket) av_packet_unref(feedPacket);
        if (!stillWanted()) return;
        decoder_policy::ScrubHwOutcome out;
        out.frame = shown || superseded;  // (the session answered; the screen had stopped waiting)
        out.errors = errors;
        out.pollErrs = pollErrs.load(std::memory_order_relaxed) - pollErrs0;
        out.waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - sentAt).count();
        const double ms = std::chrono::duration<double, std::milli>(clock::now() - req.askedAt).count();
        if (lost) {
            toSoftware("the picture could not be packed", false);
            return;
        }
        if (decoder_policy::scrubHwTrips(out)) {
            // (Codec and size only, no name.)
            PIXELVR_LOG_WARN("MediaEngine: live scrub: hardware preview %s after %lld ms (%d errors, %u POLLERR, %d stale, "
                             "%d pushes): software previews for this file",
                             out.frame ? "too slow" : "gave no picture", static_cast<long long>(out.waitMs), out.errors,
                             out.pollErrs, stale, pushes);
            {
                std::lock_guard<std::mutex> lock(mutex);
                scrubStatsNow.stale += stale;
                scrubStatsNow.pushes += pushes;
                // (A picture that came, only late, is still shown: only the next ones go to the CPU.)
                if (out.frame && hwScrubReq.id == req.id) hwScrubReq.inFlight = false;
            }
            toSoftware("hardware previews failed for this file", true);
            return;
        }
        if (superseded) {
            // Not on the screen: what is shown there stays the reference for "same keyframe".
            std::lock_guard<std::mutex> lock(mutex);
            scrubStatsNow.stale += stale;
            scrubStatsNow.pushes += pushes;
            return;
        }
        hwShownKeyPos = keyPos;
        hwShownTicks = keyPts;
        if (hwPreviewLogs < 2) {
            ++hwPreviewLogs;
            PIXELVR_LOG_INFO("MediaEngine: live scrub: hardware keyframe preview %s %lldx%lld %.0f ms (%lld ms decode, "
                             "%d stale, %d pushes%s)",
                             avcodec_get_name(vStream->codecpar->codec_id), static_cast<long long>(vStream->codecpar->width),
                             static_cast<long long>(vStream->codecpar->height), ms, static_cast<long long>(out.waitMs),
                             stale, pushes, feed == feedPacket ? ", end of sequence" : "");
        }
        std::lock_guard<std::mutex> lock(mutex);
        scrubStatsNow.stale += stale;
        scrubStatsNow.pushes += pushes;
        if (hwScrubReq.id == req.id) hwScrubReq.inFlight = false;
        // (The screen takes it through latestDrmFrame / latestFrame, which finishes the step.)
    };

    // ---- Frame steps on this session (decoder_policy.hpp section 6, FRAME_STEP_HW_PLAN.md) -------------
    // Step mode: from a pause's first hardware step until Play / seek / scrub / close, every step is served
    // here and nothing else reads or feeds. Nothing is opened, closed, flushed or drained:
    //  - the window (StepWindow) answers a step whose neighbour it holds. Its pictures are GPU copies in memory
    //    of our own, up to a budget (step_stock.hpp); where none can be made they stay in the capture buffers,
    //    at most playback's queue length;
    //  - while nothing is asked for and few steps are left in the direction of the last one, the next stretch
    //    is decoded ahead ("refill"). Steps are answered from the window meanwhile, between two packets, and
    //    Play, a seek, a scrub or a step the refill is not for ends it there;
    //  - forward otherwise feeds on from where the demuxer is (the session's output is one continuous run);
    //  - backward (and forward past what the window lost) jumps: the demuxer seeks to the keyframe before
    //    the picture, and that GOP is fed again. The session is not reset: pictures from before the jump
    //    still come out first (an IDR / BLA / AV1 key frame starts a new sequence, so they never interleave)
    //    and are dropped until the new run's first picture (the smallest timestamp fed since the jump)
    //    comes. The target of a backward step is known from packet timestamps once a packet with a decode
    //    time at or after the shown picture was read (no later one can be shown before it);
    //  - at the file's end, where nothing pushes the held pictures out, a copy of the GOP's keyframe does
    //    (with an end-of-sequence unit for H.264 / HEVC; at most kStepHwMaxPushes per step); its own
    //    picture comes out later and is dropped by its timestamp.
    // Any error, POLLERR, out-of-order picture or missed deadline hands the step to the software decoder
    // and keeps the file off hardware steps for the run (stepHwBanList); the session is left alone until
    // Play's seek reopens it. An HEVC open-GOP keyframe (CRA) is jumped to only with stepOpenGop: behind an
    // end-of-sequence unit, without its RASL pictures. H.264 keyframes without IDR never are.
    const bool stepAv1 = vStream != nullptr && vStream->codecpar->codec_id == AV_CODEC_ID_AV1;
    const bool stepCodecOk = stepAv1 || feedCodec != keyframe_feed::Codec::Other;
    const char* paceEnv = std::getenv("PIXELVR_STEP_HW_PACE");
    const bool stepPacing = paceEnv == nullptr || std::strcmp(paceEnv, "0") != 0;
    StepWindow<std::shared_ptr<StepPic>> stepWin(1);
    struct StepSession {
        bool active = false;           // a step mode is being served (its window and numbers are held)
        uint64_t epoch = 0;            // the step-mode entry being served (hwStepEpoch)
        bool continuous = false;       // the session's output is one run up to lastOut, nothing skipped
        int64_t lastOut = AV_NOPTS_VALUE;
        bool demuxEnd = false;         // the demuxer has nothing more (no drain: a keyframe copy pushes)
        std::vector<int64_t> copies;   // keyframe copies inside the session, not out yet (their timestamps)
        int64_t shown = AV_NOPTS_VALUE;      // where the steps stand, and the last one's direction
        int lastDir = 0;
        int64_t fileStart = AV_NOPTS_VALUE;  // nothing comes before this picture
        // The keyframes jumped to whose pictures have not come out yet, oldest first (more than one: scans that
        // were cut short had fed theirs before).
        std::vector<int64_t> runsInside;
        std::vector<int64_t> keysInside;  // the later keyframes fed in the run under way, likewise
        bool look = false;             // something changed: a refill may be worth it now
        clock::time_point lastStepAt{};
        bool refillOff = false;        // the last refill came to nothing: none until a step has scanned
        const char* broken = nullptr;  // a refill met trouble: the next step that needs the session is handed over
        int64_t pictureBytes = 0;
        size_t inDecoder = 1;          // how many pictures may stay in capture buffers
        bool copying = false;          // the window's pictures are copied out of them
        bool trimCopies = false;       // the copier's spare memory goes back (not under the lock)
        double scanMs = 0.0;           // the last long scan, and its time per picture
        double pictureMs = 0.0;
        int refills = 0, gpuCopies = 0;
        double gpuCopyMs = 0.0;
        int64_t peakBytes = 0;
        int64_t skipTo = AV_NOPTS_VALUE;  // what the session gives out up to here are repeats (videoSkipTo)
        bool jumped = false;           // the demuxer was moved: the sound decoded before does not join up
        bool soundLost = false;        // sound read here was not kept (kStepKeepBytes)
        size_t keptBytes = 0;
        int steps = 0, hits = 0, scans = 0, fed = 0, stale = 0, pushes = 0, logs = 0;
        double maxMs = 0.0;
    } ss;
    step_stock::Lease stepLease;    // the window's share of the memory for all screens' stocks
    std::unique_ptr<DmabufCopier> stepCopier;  // made at the first step that has a picture to keep
    // PIXELVR_STEP_COPY=0: pictures stay in the capture buffers (as before 2026-12-23); "software": also copy
    // with a software Vulkan device (tests).
    const char* copyEnv = std::getenv("PIXELVR_STEP_COPY");
    bool stepCopyOk = copyEnv == nullptr || std::strcmp(copyEnv, "0") != 0;
    clock::time_point stepMemoryLook{};
    bool stepSessionDirty = false;  // steps fed the session since it was (re)opened
    bool stepDemuxEndMain = false;  // the main loop met the file's end after step mode began (no drain)
    AVPacket* stepKey = av_packet_alloc();  // the newest keyframe fed: the copy that pushes at the end
    AVPacket* stepPkt = av_packet_alloc();
    AVPacket* stepHeld = av_packet_alloc();  // a packet read but not sent when the answer came out or Play was pressed
    bool stepHeldValid = false;
    // Sound and subtitles read while stepping, for Play on this session: decoded then as if just read. They
    // start where the demuxer last jumped to (or where playback stopped reading).
    using PacketPtr = std::unique_ptr<AVPacket, void (*)(AVPacket*)>;
    const auto freePacket = [](AVPacket* p) { av_packet_free(&p); };
    constexpr size_t kStepKeepBytes = 48u << 20;
    std::deque<PacketPtr> stepKept;
    std::deque<PacketPtr> replay;  // packets the loop below takes before it reads on (from playAfterSteps)
    const auto keepPacket = [&](std::deque<PacketPtr>& to, AVPacket* from) {
        PacketPtr p(av_packet_alloc(), freePacket);
        if (p == nullptr) return false;
        av_packet_move_ref(p.get(), from);
        to.push_back(std::move(p));
        return true;
    };
    // PIXELVR_STEP_HW_CRA=0/1, PIXELVR_STEP_RESUME=0/1 (testing).
    const auto stepSwitch = [](const char* name, bool on) {
        const char* v = std::getenv(name);
        return v == nullptr || v[0] == '\0' ? on : std::strcmp(v, "0") != 0;
    };
    const bool stepOpenGop = feedCodec == keyframe_feed::Codec::Hevc && stepSwitch("PIXELVR_STEP_HW_CRA", decoder_policy::kStepHwCra);
    const bool stepResumeOn = stepSwitch("PIXELVR_STEP_RESUME", decoder_policy::kStepResumeInPlace);
    // After a jump to an open-GOP keyframe: its RASL pictures (right after it) refer to pictures the session was
    // not given, so they are not fed. True for such a packet.
    const auto isOrphan = [&](const AVPacket* pkt) {
        if (!skipRasl) return false;
        if ((pkt->flags & AV_PKT_FLAG_KEY) != 0) {
            skipRasl = false;
            return false;
        }
        return keyframe_feed::isRasl(feedCodec, feedNalLength, pkt->data, static_cast<size_t>(pkt->size));
    };
    const char* stepCodecLabel = vStream != nullptr ? avcodec_get_name(vStream->codecpar->codec_id) : "";
    const int stepW = vStream != nullptr ? vStream->codecpar->width : 0;
    const int stepH = vStream != nullptr ? vStream->codecpar->height : 0;
    const auto logStepMode = [&] {
        if (ss.steps == 0) return;
        // (Codec and size only, no name.)
        PIXELVR_LOG_INFO("MediaEngine: frame steps on the hardware session: %d steps (%d from the window, %d scans, "
                         "slowest %.0f ms), %d refills, %d packets fed, %d stale, %d pushes, stock up to %lld MB",
                         ss.steps, ss.hits, ss.scans, ss.maxMs, ss.refills, ss.fed, ss.stale, ss.pushes,
                         static_cast<long long>(ss.peakBytes / step_stock::kMiB));
    };
    const auto stockBytes = [&] {
        int64_t n = 0;
        for (const auto& e : stepWin.entries()) n += e.value ? e.value->ownBytes() : 0;
        return n;
    };
    // The window's size: as much memory as it may have now, never fewer pictures than the capture buffers hold.
    // (A window too small for refills keeps what is nearest, on both sides.)
    const auto keepFor = [&](int direction) {
        stepWin.setKeepAhead(stepWin.capacity() >= step_stock::kMinRefillCapacity
                                 ? step_stock::keepAhead(stepWin.capacity(), direction)
                                 : StepWindow<std::shared_ptr<StepPic>>::kSymmetric);
    };
    const auto sizeStepWindow = [&] {
        const int64_t budget = decoderDrm && !stepCopyOk ? 0 : step_stock::budgetBytes();
        // (What the other screens hold counts as free for the one that claims it.)
        const int64_t held = stepLease.claims() ? std::max(stockBytes(), step_stock::Lease::leased()) : stockBytes();
        const int64_t allowed = budget > 0 ? step_stock::allowedBytes(step_stock::memAvailable(), held, budget) : 0;
        const int64_t most = (static_cast<int64_t>(step_stock::kMaxPictures) + step_stock::kPicturesInHand) * ss.pictureBytes;
        const size_t own = step_stock::capacityFor(stepLease.resize(std::min(allowed, most), budget), ss.pictureBytes);
        ss.copying = decoderDrm && own > ss.inDecoder;
        if (own <= ss.inDecoder) stepLease.drop();
        // (The policy goes by the size: the new one first with everything still in it.)
        const size_t size = std::max(own, ss.inDecoder);
        stepWin.setCapacity(std::max(size, stepWin.size()), ss.shown);
        keepFor(ss.lastDir);
        stepWin.setCapacity(size, ss.shown);
        keepFor(ss.lastDir);
    };
    // Between scans: down to `bytes`, the memory first and then the lease, as another screen may be waiting for it.
    // (Copies are never left over uncounted: a window of capture buffers' size starts again without any.)
    const auto shrinkStock = [&](int64_t bytes) {
        const size_t n = step_stock::capacityFor(bytes, ss.pictureBytes);
        if (n > ss.inDecoder) stepWin.evictTo(n, ss.shown);
        else if (decoderDrm) stepWin.clear();
        if (stepCopier) stepCopier->trim();
        sizeStepWindow();
    };
    // The picture into memory of our own: its capture buffer goes back to the decoder.
    const auto copyOut = [&](const std::shared_ptr<StepPic>& pic) {
        if (!pic || !pic->isDrm || pic->drm.ownMemory) return;
        if (pic->drm.size > ss.pictureBytes || (ss.gpuCopies == 0 && pic->drm.size != ss.pictureBytes)) {  // (not as estimated)
            ss.pictureBytes = pic->drm.size;
            sizeStepWindow();
        }
        if (!ss.copying) return;
        if (!stepCopier) {
            stepCopier = std::make_unique<DmabufCopier>();
            stepCopier->allowSoftwareDevice(copyEnv != nullptr && std::strcmp(copyEnv, "software") == 0);
        }
        const auto start = clock::now();
        DrmVideoFrame out;
        if (!stepCopier->copy(pic->drm, out)) {
            stepCopyOk = false;
            sizeStepWindow();
            return;
        }
        ::close(pic->drm.fd);
        pic->drm = std::move(out);
        pic->copied = true;
        ++ss.gpuCopies;
        ss.gpuCopyMs += std::chrono::duration<double, std::milli>(clock::now() - start).count();
    };
    // The end of a step mode: the window's pictures go back to the decoder (before any reopen or a scrub).
    auto releaseStepWindow = [&] {
        if (!ss.active) return;
        ss.active = false;
        // The session is given back idle, as playback leaves it: what it still decodes (a cancelled jump fed
        // a GOP moments ago; a forward step left pictures in it, see StepScan::stopAbove) is taken out and
        // dropped until nothing came for a while. Closed while still decoding, an Iris session made the next
        // session on the same file ignore that GOP's keyframe (paused seek after a cancelled step: no
        // picture until the next keyframe; once the resume after Play never came).
        if (codec != nullptr && !eofFlushed && stepSessionDirty) {
            const auto start = clock::now();
            auto lastOut = start;
            while (clock::now() - lastOut < std::chrono::milliseconds(40) &&
                   clock::now() - start < std::chrono::milliseconds(300)) {
                const int rc = avcodec_receive_frame(codec, frame);
                if (rc == 0) {
                    av_frame_unref(frame);
                    lastOut = clock::now();
                } else if (rc == AVERROR(EAGAIN)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                } else {
                    break;
                }
            }
        }
        stepWin.clear();
        stepLease.release();
        if (stepCopier) stepCopier->trim();
        av_packet_unref(stepKey);
        av_packet_unref(stepHeld);
        stepHeldValid = false;
        stepKept.clear();
        replay.clear();
        logStepMode();
    };
    auto updateStepRefusal = [&] {
        decoder_policy::StepHwConditions c;
        c.hardwareSession = !audioOnly && codec != nullptr && hwDecoder();
        c.frameSequential = frameSeq;
        c.codecSupported = stepCodecOk;
        c.drainedAtEnd = eofFlushed;
        c.failing = hwFallbackPending || deferredDecoderTrip != nullptr || failedIdle;
        c.resumePending = resume.anchor != AV_NOPTS_VALUE;
        c.httpStream = httpSource;
        c.indexed = fullIndex && vStream != nullptr && avformat_index_get_entries_count(vStream) > 0 &&
                    stepKey != nullptr && stepPkt != nullptr && feedPacket != nullptr;
        // (A picture and no seek pending: requestFrameStep checks those itself, under the lock.)
        c.primed = true;
        c.seekPending = false;
        stepHwRefusalNow.store(decoder_policy::stepHwRefusal(c));
    };
    refreshStepRefusal = updateStepRefusal;
    struct ClearRefresh {  // (the hook refers to this thread's locals: gone with them)
        std::function<void()>& hook;
        ~ClearRefresh() { hook = nullptr; }
    } clearRefresh{refreshStepRefusal};
    // Packs the decoder's current picture for the window, as playback packs it (dma-buf or NV12 copy).
    auto packStepPicture = [&]() -> std::shared_ptr<StepPic> {
        stepPackedDrmOk = stepPackedCpuOk = false;
        stepPacking = true;
        videoDiscardUntil = -1.0;
        process_video(frame);
        stepPacking = false;
        auto pic = std::make_shared<StepPic>();
        if (stepPackedDrmOk) {
            pic->isDrm = true;
            pic->drm = stepPackedDrm;
            stepPackedDrm = {};
        } else if (stepPackedCpuOk) {
            pic->cpu = std::move(stepPackedCpu);
            stepPackedCpu = {};
        } else {
            return nullptr;
        }
        stepPackedDrmOk = stepPackedCpuOk = false;
        return pic;
    };
    struct StepScan {
        bool jump = false;                    // a jump: pictures before the new run's first are stale
        bool started = false;                 // the new run's first picture came
        int64_t firstNew = AV_NOPTS_VALUE;    // the smallest timestamp fed since the jump
        int64_t key = AV_NOPTS_VALUE;         // its keyframe
        int64_t from = 0;                     // the shown picture
        int64_t firstAbove = AV_NOPTS_VALUE;  // the run's first picture after `from`
        int64_t lastBelow = AV_NOPTS_VALUE;   // the run's newest picture before `from`
        bool background = false;              // a refill: the window is kept around the shown picture
        // Backward: the newest picture before `from` when it was not worth keeping. It may turn out to be the
        // answer (a variable frame rate).
        int64_t spareTs = AV_NOPTS_VALUE;
        int64_t spareLink = AV_NOPTS_VALUE;
        std::shared_ptr<StepPic> spare;
        bool openGop = false;                 // that keyframe is a CRA
        bool stopAtStart = false;             // Play's own: nothing more is taken out once the new run has begun
        bool stopAbove = false;               // nothing more is taken out once `firstAbove` is out
        int64_t stopAt = AV_NOPTS_VALUE;      // backward: nor once this one, the answer, is out
        bool forward = false;
        int errors = 0, stale = 0, got = 0;
        bool outOfOrder = false;
        // (What the session decoded beyond the answer stays in it for the next step, or for Play: the run is
        // then never ahead of what the window holds.)
        bool done(int64_t lastOut) const {
            return (stopAtStart && started) || (stopAbove && firstAbove != AV_NOPTS_VALUE) ||
                   (stopAt != AV_NOPTS_VALUE && started && lastOut != AV_NOPTS_VALUE && lastOut >= stopAt);
        }
    };
    // Takes what the session gives out now and sorts it: stale (from before a jump, a keyframe copy, the
    // same timestamp again), the run's next picture (into the window), or trouble (errors, out of order).
    auto stepReceive = [&](StepScan& sc) {
        for (;;) {
            if (sc.done(ss.lastOut)) return;
            const int rc = avcodec_receive_frame(codec, frame);
            if (rc == AVERROR(EAGAIN)) return;
            if (rc != 0) {
                ++sc.errors;  // (a drained or failing session)
                ss.continuous = false;
                return;
            }
            ++sc.got;
            const int64_t ts = videoTimestamp(*frame);
            if (frame->decode_error_flags != 0 || (frame->flags & AV_FRAME_FLAG_CORRUPT) != 0 || ts == AV_NOPTS_VALUE) {
                ++sc.errors;
                ss.continuous = false;  // (a picture is missing from the run: Play must not go on from it)
                av_frame_unref(frame);
                return;
            }
            const auto copy = std::find(ss.copies.begin(), ss.copies.end(), ts);
            const bool runsWaited = !ss.runsInside.empty();
            const auto begun = std::find(ss.runsInside.begin(), ss.runsInside.end(), ts);
            if (begun != ss.runsInside.end()) ss.runsInside.erase(ss.runsInside.begin(), begun + 1);
            if (sc.jump && !sc.started) {
                if (copy != ss.copies.end()) ss.copies.erase(copy);
                // (An earlier run from this keyframe comes out first, and may lack pictures at its end. Only a CRA
                // may have thrown it away: then the first one serves, but not for Play, which takes everything that
                // comes after.)
                const bool mine = sc.stopAtStart || !sc.openGop ? ss.runsInside.empty() : std::all_of(ss.runsInside.begin(), ss.runsInside.end(), [&](int64_t key) { return key == sc.key; });
                if (ts != sc.firstNew || !mine) {
                    ++sc.stale;
                    av_frame_unref(frame);
                    continue;
                }
                // (A keyframe copy with this timestamp is the same picture: the real one is a repeat then.)
                sc.started = true;
            } else if (ss.skipTo != AV_NOPTS_VALUE && ts <= ss.skipTo) {
                ++sc.stale;  // (a repeat of what Play took from the last pause's window)
                av_frame_unref(frame);
                continue;
            } else if (ss.lastOut != AV_NOPTS_VALUE && ts <= ss.lastOut) {
                if (copy != ss.copies.end() && ts != ss.lastOut) {
                    ss.copies.erase(copy);
                    ++sc.stale;
                } else if (runsWaited && ts != ss.lastOut) {
                    // A scan cut short had fed this keyframe already: what came so far was its run (the same
                    // pictures), here the new one begins.
                    ss.lastOut = ts;
                    ++sc.stale;
                } else if (ts != ss.lastOut) {
                    sc.outOfOrder = true;
                    ss.continuous = false;
                    av_frame_unref(frame);
                    return;
                }
                av_frame_unref(frame);  // (the same timestamp again: the first one stays)
                continue;
            }
            const int64_t link = ss.continuous && ss.lastOut != AV_NOPTS_VALUE ? ss.lastOut
                                                                              : StepWindow<std::shared_ptr<StepPic>>::kNone;
            ss.lastOut = ts;
            ss.continuous = true;
            std::erase_if(ss.keysInside, [&](int64_t key) { return key <= ts; });
            if (ts > sc.from && sc.firstAbove == AV_NOPTS_VALUE) sc.firstAbove = ts;
            if (ts < sc.from) sc.lastBelow = ts;
            // (Around the shown picture in a refill; else around this one, so the answer is always kept.)
            const int64_t cursor = sc.background ? ss.shown : ts;
            const size_t behind = stepWin.runBefore(ss.shown), ahead = stepWin.runAfter(ss.shown);
            const size_t room = step_stock::roomBehind(stepWin.capacity(), behind, ahead,
                                                       step_stock::keepAhead(stepWin.capacity(), ss.lastDir));
            const bool near = ts > sc.from || step_stock::nearEnough(ts, sc.from, room, 2 * halfTicks);
            if (stepWin.find(ts) != nullptr) {
                stepWin.insert(ts, link, nullptr, cursor);  // (only the link it may lack)
            } else if (near && stepWin.wouldKeep(ts, cursor)) {
                if (auto pic = packStepPicture()) {
                    copyOut(pic);
                    stepWin.insert(ts, link, std::move(pic), cursor);
                    ss.peakBytes = std::max(ss.peakBytes, stockBytes());
                }
                if (ts < sc.from) sc.spare.reset();
            } else if (!sc.forward && ts < sc.from && (sc.stopAt == AV_NOPTS_VALUE || ts == sc.stopAt)) {
                sc.spare = packStepPicture();
                sc.spareTs = ts;
                sc.spareLink = link;
            }
            av_frame_unref(frame);
        }
    };
    // The first look at a new step mode: the session as playback left it, and the frames it had decoded ahead.
    const auto takeStepModeLocked = [&] {
        if (!ss.active || hwStepEpoch != ss.epoch) {
            // A new step mode: the session as playback left it, and the frames it had decoded ahead.
            std::deque<PacketPtr> unread = std::move(replay);  // (what Play had not taken yet is still to come)
            releaseStepWindow();
            replay = std::move(unread);
            ss = StepSession{};
            ss.active = true;
            ss.epoch = hwStepEpoch;
            const size_t frameBytes = static_cast<size_t>(std::max(1, stepW)) * static_cast<size_t>(std::max(1, stepH)) * 3 / 2;
            const size_t cap = decoderDrm ? maxQueue
                                          : std::clamp<size_t>((256u << 20) / std::max<size_t>(1, frameBytes), 1, kMaxQueue);
            // (The pictures playback had queued hold their capture buffers already: all of them stay, or
            // a forward step past the farthest would have to jump although the session ran on. Copies that Play had
            // taken from the last stock are none of the decoder's: they count as stock again.)
            const auto inBuffers = static_cast<size_t>(std::count_if(stepCarryDrm.begin(), stepCarryDrm.end(), [](const DrmVideoFrame& f) { return !f.ownMemory; }));
            ss.inDecoder = std::max(cap, inBuffers + std::min(stepCarrySw.size(), maxQueue + 1));
            ss.pictureBytes = static_cast<int64_t>(frameBytes);
            if (decoderDrm) {  // (as the decoder lays it out: captureBufferRequest)
                ss.pictureBytes = !stepCarryDrm.empty() ? stepCarryDrm.front().size
                                  : (static_cast<int64_t>(stepW) + 127) / 128 * 128 * ((static_cast<int64_t>(stepH) + 31) / 32 * 32) *
                                        3 / (highBitDepth ? 1 : 2);
            }
            ss.shown = shownTicks;
            stepWin.setCapacity(stepCarryDrm.size() + stepCarrySw.size(), shownTicks);  // (sized below, with these in it)
            stepWin.setKeepAhead(StepWindow<std::shared_ptr<StepPic>>::kSymmetric);
            ss.demuxEnd = stepDemuxEndMain;
            ss.continuous = !stepSessionDirty && shownTicks != AV_NOPTS_VALUE;
            ss.lastOut = ss.continuous ? shownTicks : AV_NOPTS_VALUE;
            ss.skipTo = std::exchange(videoSkipTo, AV_NOPTS_VALUE);  // (Play and Pause again before they came out)
            int64_t prev = ss.lastOut;
            for (DrmVideoFrame& f : stepCarryDrm) {
                auto pic = std::make_shared<StepPic>();
                pic->isDrm = true;
                pic->drm = f;
                f.fd = -1;  // (the picture owns it now)
                const int64_t ts = pic->drm.ptsTicks;
                if (!ss.continuous || ts == AV_NOPTS_VALUE || ts <= prev) continue;
                stepWin.insert(ts, prev, std::move(pic), shownTicks);
                prev = ss.lastOut = ts;
            }
            for (VideoFrame& f : stepCarrySw) {
                const int64_t ts = f.ptsTicks;
                if (!ss.continuous || ts == AV_NOPTS_VALUE || ts <= prev) continue;
                auto pic = std::make_shared<StepPic>();
                pic->cpu = std::move(f);
                stepWin.insert(ts, prev, std::move(pic), shownTicks);
                prev = ss.lastOut = ts;
            }
            stepCarryDrm.clear();
            stepCarrySw.clear();
            sizeStepWindow();
            if (decoderDrm && !ss.copying && stockBytes() > 0) {  // (no memory for them now: as in shrinkStock)
                stepWin.clear();
                ss.trimCopies = true;
            }
        } else if (!stepCarryDrm.empty() || !stepCarrySw.empty()) {
            dropStepCarryLocked();  // (nothing decodes for playback in step mode)
        }
    };
    // An older step mode's stock goes before the lock is taken for the new one: freeing it takes a while, and the
    // render thread waits for that lock.
    const auto leaveOldStepMode = [&] {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!ss.active || !hwStepMode.load() || hwStepEpoch == ss.epoch) return;
        }
        std::deque<PacketPtr> unread = std::move(replay);
        releaseStepWindow();
        replay = std::move(unread);
    };
    const int64_t stepFeedOnTicks = 2 * halfTicks * decoder_policy::kStepFeedOnPictures;
    const int64_t stepPushWaitMs = decoder_policy::scrubHwPushWaitMs(videoPixels);
    // Few steps are left in the direction of the last one (step_stock::runsLow).
    const auto stockLow = [&] {
        int64_t at = 0;
        const size_t left = ss.lastDir > 0 ? stepWin.runAfter(ss.shown, &at) : stepWin.runBefore(ss.shown, &at);
        // (Backward the scan starts at the keyframe before `at`, which may be a keyframe itself.)
        const auto keyAt = [&](int64_t t) {
            const AVIndexEntry* e = t == step_stock::kNoKey ? nullptr : avformat_index_get_entry_from_timestamp(vStream, t, AVSEEK_FLAG_BACKWARD);
            return e != nullptr ? e->timestamp : step_stock::kNoKey;
        };
        const int64_t key = keyAt(ss.lastDir > 0 ? at : at - 1);
        const int64_t keyBefore = ss.lastDir > 0 || key == step_stock::kNoKey ? step_stock::kNoKey : keyAt(key - 1);
        const double cost = step_stock::expectedScanMs(at, key, keyBefore, 2 * halfTicks, stepWin.capacity(), ss.pictureMs, ss.scanMs);
        return step_stock::runsLow(stepWin.capacity(), ss.lastDir, left, cost) && (ss.lastDir > 0 || at != ss.fileStart);
    };
    // Nothing is asked for: is a stretch worth decoding ahead now? The direction (0: no) and the picture it
    // joins on to.
    const auto planRefill = [&](int64_t& at) -> int {
        if (!std::exchange(ss.look, false) || ss.refillOff || ss.broken != nullptr || ss.lastDir == 0) return 0;
        if (stepWin.capacity() < step_stock::kMinRefillCapacity || step_stock::budgetBytes() == 0) return 0;
        int64_t oldest = 0, newest = 0;
        stepWin.runBefore(ss.shown, &oldest);
        const size_t ahead = stepWin.runAfter(ss.shown, &newest);
        const bool sessionThere = ss.continuous && ss.lastOut == newest && ss.runsInside.empty();
        at = ss.lastDir > 0 ? newest : oldest;
        const bool low = stockLow();
        // The steps rest: the session back to the newest picture held, so that Play goes on at once and in place.
        const auto park = [&]() -> int {
            if (sessionThere) return 0;
            if (clock::now() - ss.lastStepAt < std::chrono::milliseconds(step_stock::kParkAfterMs)) {
                ss.look = true;  // (asked again)
                return 0;
            }
            const auto* e = stepWin.before(newest);
            at = newest != ss.shown && e != nullptr ? e->pts : ss.shown;  // (the scan ends one after this)
            return 1;
        };
        if (ss.lastDir > 0) return low && !sessionThere ? 1 : park();  // (the session to where the steps go on)
        // (The first back step's scan stopped right before the picture it came from: that one joins up with
        // what playback had decoded ahead.)
        if (ahead == 0 && sessionThere && !ss.demuxEnd) {
            at = newest;
            return 1;
        }
        return low && stepWin.find(ss.shown) != nullptr ? -1 : park();
    };
    // `playFrom`: for Play after steps that left the session elsewhere, instead of a step: the GOP of this picture
    // is started again on the session, up to its first picture.
    auto serveHwStep = [&](int64_t playFrom = AV_NOPTS_VALUE) {
        const bool restart = playFrom != AV_NOPTS_VALUE;
        if (!restart && (stepLease.owed() > 0 || stepLease.mayGrow())) {  // (another screen is stepped now, or gave its share back)
            if (const int64_t owed = stepLease.owed(); owed > 0) shrinkStock(stepLease.bytes() - owed);
            else sizeStepWindow();
            ss.look = true;
        }
        if (!restart) leaveOldStepMode();
        if (std::exchange(ss.trimCopies, false) && stepCopier) stepCopier->trim();
        HwStepRequest req;
        bool background = false;  // nobody waits for this scan (a refill)
        if (restart) {
            req.direction = 1;
            req.from = playFrom;
            background = true;
        } else {
            std::unique_lock<std::mutex> lock(mutex);
            if (!hwStepMode.load() || hwStepPlay.load()) return;
            takeStepModeLocked();
            if (hwStepReq.pending) {
                hwStepReq.pending = false;
                hwStepReq.inFlight = true;
                hwStepWaiting.store(false);
                req = hwStepReq;
            } else {
                req.direction = planRefill(req.from);
                background = true;
                if (req.direction == 0) {
                    queueCv.wait_for(lock, std::chrono::milliseconds(10));
                    lock.unlock();
                    if (stepLease.bytes() > 0 && clock::now() - stepMemoryLook > std::chrono::seconds(2)) {
                        // The memory is needed elsewhere: give some back.
                        stepMemoryLook = clock::now();
                        const int64_t budget = step_stock::budgetBytes();
                        const int64_t allowed = step_stock::allowedBytes(step_stock::memAvailable(), stockBytes(), budget);
                        if (allowed < stepLease.bytes()) shrinkStock(allowed);
                    }
                    return;
                }
            }
        }
        const auto t0 = clock::now();
        const int64_t from = req.from;
        const int dir = req.direction < 0 ? -1 : 1;
        const uint32_t pollErrs0 = pollErrs.load(std::memory_order_relaxed);
        const auto keepAheadFor = [&](int direction) {
            ss.lastDir = direction;
            keepFor(direction);
        };
        if (!background) {
            ss.shown = from;
            ss.lastStepAt = t0;
            keepAheadFor(dir);
        }
        const int copiesBefore = ss.gpuCopies;
        const double copyMsBefore = ss.gpuCopyMs;
        StepScan sc;
        sc.from = from;
        sc.background = background;
        sc.forward = dir > 0;
        int fed = 0, pushes = 0;
        int64_t pacingMs = 0;
        bool scanned = false;
        // Hands a picture of the window to the screen as the answer to request `id`: a second handle on the same
        // memory. 1: done, 0: nobody waits for it any more, -1: no handle.
        const auto show = [&](const StepPic& p, uint64_t id) -> int {
            std::lock_guard<std::mutex> lock(mutex);
            if (!hwStepCurrentLocked(id)) return 0;
            if (p.isDrm) {
                DrmVideoFrame out = p.drm;
                out.fd = ::fcntl(p.drm.fd, F_DUPFD_CLOEXEC, 0);
                if (out.fd < 0) return -1;
                for (DrmVideoFrame& old : drmQueue) {
                    if (old.fd >= 0) ::close(old.fd);
                }
                drmQueue.clear();
                out.serial = ++serial;
                drmQueue.push_back(std::move(out));
                usingDrm.store(true);
            } else {
                VideoFrame out = p.cpu;
                swQueue.clear();
                out.serial = ++serial;
                swQueue.push_back(std::move(out));
            }
            hwStepReq.inFlight = false;
            return 1;
        };
        const auto alive = [&] {
            return running.load() && seekTarget.load() < 0.0 && hwStepMode.load() && (restart || !hwStepPlay.load());
        };
        bool superseded = false;
        // Asked between packets: false ends the scan. A step asked for during a refill is answered here from the
        // window; the one the refill is for makes it that step's scan.
        const auto stillWanted = [&] {
            if (superseded || !alive()) return false;
            if (!hwStepWaiting.load()) {
                if (!background || restart || stepLease.owed() == 0) return true;
                superseded = true;  // (another screen is stepped now: its share goes back first)
                return false;
            }
            HwStepRequest next;
            const StepPic* hit = nullptr;
            int64_t hitPts = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!hwStepReq.pending) return true;
                next = hwStepReq;
                const auto* e = next.direction < 0 ? stepWin.neighbourBefore(next.from) : stepWin.neighbourAfter(next.from);
                if (e != nullptr && e->value) {
                    hit = e->value.get();
                    hitPts = e->pts;
                }
                const bool mine = hit == nullptr && next.from == from && (next.direction < 0) == (dir < 0);
                if (!background || (hit == nullptr && !mine)) {
                    superseded = true;  // (the other direction, or a picture from elsewhere: served right after)
                    return false;
                }
                if (restart && hit == nullptr) return true;  // (Pause and a step meanwhile: served from the run this starts)
                hwStepReq.pending = false;
                hwStepReq.inFlight = true;
                hwStepWaiting.store(false);
            }
            ss.shown = next.from;
            ss.lastStepAt = clock::now();
            keepAheadFor(next.direction < 0 ? -1 : 1);
            if (hit == nullptr) {
                req = next;
                sc.background = background = false;
                return true;
            }
            if (show(*hit, next.id) == 1) {
                ss.shown = hitPts;
                ++ss.steps;
                ++ss.hits;
                std::lock_guard<std::mutex> lock(mutex);
                ++stepStatsNow.steps;
                ++stepStatsNow.windowHits;
            }
            // The steps turned round, and what they need now is running out: that comes first.
            if (ss.lastDir != dir && stockLow()) {
                ss.look = superseded = true;
                return false;
            }
            return true;
        };
        // A refill that comes to nothing. `trouble`: the session cannot be trusted any more (the next step that
        // needs it is handed over); the window goes on answering.
        const auto endRefill = [&](const char* why, bool trouble) {
            ss.refillOff = true;
            if (trouble) {
                ss.continuous = false;
                ss.broken = why;
            }
            ss.fed += fed;
            ss.stale += sc.stale;
            stepHoldMs.store(step_stock::kFastestStepMs);
            PIXELVR_LOG_INFO("MediaEngine: frame step: decoding ahead stopped after %d packets: %s", fed, why);
        };
        // The step goes to the software step decoder (or fails: setStepPathMode(1)); step mode ends.
        const auto handOver = [&](const char* why, bool ban) {
            if (background) {
                endRefill(why, ban);
                return;
            }
            if (ban) stepHwBanList().ban(hwBanKey);
            ss.continuous = false;
            std::lock_guard<std::mutex> lock(mutex);
            if (!hwStepCurrentLocked(req.id)) return;
            ++stepStatsNow.handedOver;
            stepStatsNow.hardware = false;
            stepStatsNow.why = why;
            stepStatsNow.fed += fed;
            stepStatsNow.stale += sc.stale;
            stepStatsNow.pushes += pushes;
            endHwStepModeLocked();
            stepNeedsSoftware = true;
            // The session and the demuxer have moved (a jump may have read the keyframe, the feed may have
            // fed and dropped pictures): Play must seek back to the shown picture even when this step is
            // still running in software or fails, so it counts as stepped (setPaused).
            stepped = true;
            if (stepPathMode == 1) failStepLocked();
            else stepOnSoftwareLocked(req.from, req.direction);
            // (Codec and size only, no name.)
            PIXELVR_LOG_WARN("MediaEngine: frame step on the hardware session %s after %lld ms (%d fed, %d stale, %d pushes, "
                             "%d errors): %s%s",
                             dir < 0 ? "back" : "forward",
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count()),
                             fed, sc.stale, pushes, sc.errors, why,
                             ban ? "; software steps for this file" : "");
        };
        const auto finishNumbers = [&](bool hit, bool edge) {
            const double ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count();
            // (What the user waited: not all of the scan when the step was asked for in the middle of a refill.)
            const double waited = background ? 0.0 : std::chrono::duration<double, std::milli>(clock::now() - req.askedAt).count();
            ss.fed += fed;
            ss.stale += sc.stale;
            ss.pushes += pushes;
            if (!edge && !background) ++ss.steps;
            if (hit) ++ss.hits;
            if (scanned && background) ++ss.refills;
            else if (scanned) ++ss.scans;
            if (!hit) ss.maxMs = std::max(ss.maxMs, waited);
            if (!hit) stepHoldMs.store(step_stock::kFastestStepMs);
            if (scanned && !edge) {
                ss.refillOff = false;
                ss.scanMs = ms;
                if (sc.got > 0) ss.pictureMs = ms / sc.got;
            }
            ss.look = true;
            const size_t behind = stepWin.runBefore(ss.shown), ahead = stepWin.runAfter(ss.shown);
            const int64_t bytes = stockBytes();
            std::lock_guard<std::mutex> lock(mutex);
            stepStatsNow.stock = static_cast<int>(stepWin.size());
            stepStatsNow.stockPeak = std::max(stepStatsNow.stockPeak, stepStatsNow.stock);
            stepStatsNow.stockPeakBytes = std::max(stepStatsNow.stockPeakBytes, ss.peakBytes);
            if (scanned && background) ++stepStatsNow.refills;
            else if (scanned) ++stepStatsNow.scans;
            if (!edge && !background) ++stepStatsNow.steps;
            if (hit) ++stepStatsNow.windowHits;
            if (edge) ++stepStatsNow.edges;
            stepStatsNow.fed += fed;
            stepStatsNow.stale += sc.stale;
            stepStatsNow.pushes += pushes;
            if (!hit) stepStatsNow.maxScanMs = std::max(stepStatsNow.maxScanMs, waited);
            if (scanned && ss.logs < 60) {
                ++ss.logs;
                // (Codec, size and numbers only, no name.)
                PIXELVR_LOG_INFO("MediaEngine: frame step: %s %s %s %dx%d %.0f ms, waited %.0f ms (%d fed, %d stale, %d pushes), "
                                 "stock %zu back, %zu forward of %zu, %lld MB, %d copies %.0f ms",
                                 background ? "decoded ahead" : "scan", dir < 0 ? "back" : "forward", stepCodecLabel, stepW, stepH,
                                 ms, waited, fed, sc.stale, pushes, behind, ahead, stepWin.capacity(),
                                 static_cast<long long>(bytes / step_stock::kMiB), ss.gpuCopies - copiesBefore,
                                 ss.gpuCopyMs - copyMsBefore);
            }
        };
        // The answer, queued for the screen; a refill just ends.
        const auto answer = [&](int64_t pts, bool hit) {
            if (background) {
                finishNumbers(false, false);
                return;
            }
            const auto* e = stepWin.find(pts);
            if (e == nullptr || !e->value) {
                handOver("the picture was not kept", true);
                return;
            }
            const int shown = show(*e->value, req.id);
            if (shown < 0) handOver("the picture could not be handed on", false);
            if (shown <= 0) return;
            ss.shown = pts;
            finishNumbers(hit, false);
            // (The screen takes it through latestDrmFrame / latestFrame, which finishes the step.)
        };
        const auto edge = [&] {
            if (dir < 0) ss.fileStart = from;
            if (background) {
                finishNumbers(false, true);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!hwStepCurrentLocked(req.id)) return;
                hwStepReq.inFlight = false;
                failStepLocked();  // ("can't step": the first or last picture is shown)
            }
            finishNumbers(false, true);
        };
        // Trouble that is no fault of the file: software for this step, no ban.
        if (codec == nullptr || eofFlushed || hwFallbackPending || deferredDecoderTrip != nullptr || failedIdle) {
            handOver("the hardware session cannot go on", false);
            return;
        }
        // 1. The window. (Not for a refill: the session's way back ends on a picture that is in it.)
        if (const auto* e = background ? nullptr : dir < 0 ? stepWin.neighbourBefore(from) : stepWin.neighbourAfter(from)) {
            answer(e->pts, true);
            return;
        }
        if (ss.broken != nullptr) {
            handOver(ss.broken, true);
            return;
        }
        // This screen's steps need the memory now.
        if (!background) {
            stepLease.takeClaim();
            sizeStepWindow();
        }
        // A held button goes no faster than the scan under way can follow.
        const auto pace = [&] {
            const bool started = sc.started || !sc.jump;
            const int64_t at = started && ss.lastOut != AV_NOPTS_VALUE ? ss.lastOut : sc.firstNew;
            if (at == AV_NOPTS_VALUE || ss.pictureMs <= 0.0) return;
            const double left = static_cast<double>(std::max<int64_t>(0, from - at)) / static_cast<double>(2 * halfTicks) * ss.pictureMs;
            stepHoldMs.store(step_stock::holdIntervalMs(left, dir < 0 ? stepWin.runBefore(ss.shown) : stepWin.runAfter(ss.shown)));
        };
        // Sends one packet (paced while other screens play); while the session is full, takes its pictures
        // out first. False: refused, or the session stuck past the deadline (the packet is lost, and with it the
        // run); or `deferred`: the packet was not sent and nothing is wrong, the caller keeps it (stepHeld).
        const int64_t paceUs = stepPacing ? decoder_policy::stepHwSendIntervalUs(videoPixels, stepBudget.load()) : 0;
        auto lastSend = clock::now() - std::chrono::seconds(1);
        const auto deadlineAt = [&] {
            return t0 + std::chrono::milliseconds(decoder_policy::stepHwDeadlineMs(videoPixels, fed + pushes, pacingMs));
        };
        bool deferred = false;  // the answer came out first, or the step is no longer wanted (Play, a seek)
        const auto send = [&](AVPacket* pkt) -> bool {
            deferred = false;
            if (paceUs > 0) {
                const auto due = lastSend + std::chrono::microseconds(paceUs);
                if (clock::now() < due) {
                    pacingMs += std::chrono::duration_cast<std::chrono::milliseconds>(due - clock::now()).count() + 1;
                    while (clock::now() < due && stillWanted()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            int spins = 0;
            for (;;) {
                const int rc = avcodec_send_packet(codec, pkt);
                if (rc == 0) {
                    lastSend = clock::now();
                    return true;
                }
                if (rc != AVERROR(EAGAIN)) {
                    ++sc.errors;
                    ss.continuous = false;
                    return false;
                }
                const int before = sc.got;
                stepReceive(sc);
                if (sc.done(ss.lastOut)) {
                    deferred = true;  // (the answer is out; the packet waits for the next step)
                    return false;
                }
                if (sc.errors > 0 || sc.outOfOrder || clock::now() > deadlineAt()) {
                    ss.continuous = false;
                    return false;
                }
                if (!stillWanted()) {
                    deferred = true;  // (Play goes on with this session: the packet comes first then)
                    return false;
                }
                if (sc.got == before) std::this_thread::sleep_for(std::chrono::milliseconds(++spins < 10 ? 1 : 2));
            }
        };
        // Reads the next video packet into stepPkt. 1: one; 0: the end; -1: a read error.
        const auto readVideo = [&]() -> int {
            for (;;) {
                av_packet_unref(stepPkt);
                if (!replay.empty()) {
                    av_packet_move_ref(stepPkt, replay.front().get());
                    replay.pop_front();
                } else {
                    const int rc = av_read_frame(format, stepPkt);
                    if (rc == AVERROR_EOF) return 0;
                    if (rc < 0) {
                        if (format->pb != nullptr && avio_feof(format->pb) && format->pb->error == 0) return 0;
                        return -1;
                    }
                }
                if (stepPkt->stream_index == videoStream) {
                    if (isOrphan(stepPkt)) continue;
                    return 1;
                }
                // (Sound and subtitles: kept for Play on this session.)
                const int si = stepPkt->stream_index;
                const bool sound = audioEnabled && si == audioStream;
                if (!sound && (si < 0 || si >= static_cast<int>(format->nb_streams) ||
                               format->streams[si]->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)) continue;
                const auto size = static_cast<size_t>(std::max(0, stepPkt->size));
                if (ss.soundLost || ss.keptBytes + size > kStepKeepBytes || !keepPacket(stepKept, stepPkt)) {
                    ss.soundLost = true;
                    stepKept.clear();
                    continue;
                }
                ss.keptBytes += size;
            }
        };
        // (A keyframe packet that was sent: its picture is inside until it comes out.)
        const auto keyFed = [&](const AVPacket* pkt) {
            const int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            if ((pkt->flags & AV_PKT_FLAG_KEY) != 0 && pts != AV_NOPTS_VALUE) ss.keysInside.push_back(pts);
        };
        const auto noteKey = [&](const AVPacket* pkt) {
            if ((pkt->flags & AV_PKT_FLAG_KEY) == 0) return;
            av_packet_unref(stepKey);
            if (av_packet_ref(stepKey, pkt) < 0) av_packet_unref(stepKey);
        };
        // The demuxer was moved: what was read before does not join up with what is read next.
        const auto demuxerMoved = [&] {
            replay.clear();
            stepKept.clear();
            ss.keptBytes = 0;
            ss.soundLost = false;
            ss.jumped = true;
            skipRasl = false;
        };
        // An open-GOP keyframe (CRA) goes in behind an end-of-sequence unit: it then starts a new sequence.
        const auto isOpenGop = [&](const AVPacket* pkt) {
            return stepOpenGop && keyframe_feed::keyframeKind(feedCodec, feedNalLength, pkt->data, static_cast<size_t>(pkt->size)) ==
                                      keyframe_feed::KeyframeKind::Cra;
        };
        std::vector<uint8_t> openGopBytes;
        // `bytes` in a packet with `from`'s times and flags.
        const auto asPacket = [&](const std::vector<uint8_t>& bytes, const AVPacket* from) -> bool {
            av_packet_unref(feedPacket);
            if (av_new_packet(feedPacket, static_cast<int>(bytes.size())) < 0 || av_packet_copy_props(feedPacket, from) < 0) return false;
            std::memcpy(feedPacket->data, bytes.data(), bytes.size());
            return true;
        };
        // A copy of the GOP's keyframe (H.264 / HEVC: with an end-of-sequence unit after it): pushes what the
        // session holds at the file's end. Its own picture comes out later and is dropped by its timestamp.
        bool pushRefused = false;  // (the GOP's keyframe is no IDR / BLA / AV1 key frame: no copy pushes)
        const auto pushCopy = [&]() -> bool {
            if (stepKey->size <= 0) {
                // (Step mode began at the end, with no keyframe fed since: read the one before the last picture.)
                const int64_t at = ss.lastOut != AV_NOPTS_VALUE ? ss.lastOut : from;
                demuxerMoved();
                if (avformat_seek_file(format, videoStream, INT64_MIN, at, at, 0) < 0 || readVideo() != 1 ||
                    (stepPkt->flags & AV_PKT_FLAG_KEY) == 0) {
                    return false;
                }
                noteKey(stepPkt);
                ss.demuxEnd = true;  // (the demuxer moved: nothing more is read in this GOP)
            }
            if (isOpenGop(stepKey)) {
                // A CRA cannot push: starting a new sequence it discards what was not given out yet (H.265
                // C.5.2.2). An IDR can, and such files begin with one: that is sent instead.
                const AVIndexEntry* head = avformat_index_get_entry(vStream, 0);
                demuxerMoved();
                if (head == nullptr || avformat_seek_file(format, videoStream, INT64_MIN, head->timestamp, head->timestamp, 0) < 0 ||
                    readVideo() != 1) {
                    return false;
                }
                noteKey(stepPkt);
            }
            const int64_t keyPts = stepKey->pts != AV_NOPTS_VALUE ? stepKey->pts : stepKey->dts;
            if (!stepAv1 && !keyframe_feed::hwJumpable(keyframe_feed::keyframeKind(
                                 feedCodec, feedNalLength, stepKey->data, static_cast<size_t>(stepKey->size)))) {
                // (A copy of an open-GOP CRA or an H.264 recovery-point keyframe made the Iris firmware report
                // a decode error on the second push: such GOPs end their steps in software.)
                pushRefused = true;
                return false;
            }
            AVPacket* feed = stepKey;
            if (!stepAv1 && keyframe_feed::withEndOfSequence(feedCodec, feedNalLength, stepKey->data,
                                                             static_cast<size_t>(stepKey->size), feedBytes) &&
                asPacket(feedBytes, stepKey)) {
                feed = feedPacket;
            }
            const bool ok = send(feed);
            if (feed == feedPacket) av_packet_unref(feedPacket);
            if (!ok && deferred) return true;  // (not sent: the answer came out, or the step is not wanted any more)
            if (!ok) return false;
            ++pushes;
            ss.copies.push_back(keyPts);
            return true;
        };
        const auto trouble = [&]() -> const char* {
            if (sc.errors > 0) return "decode errors";
            if (sc.outOfOrder) return "a picture out of order";
            if (pollErrs.load(std::memory_order_relaxed) != pollErrs0) return "POLLERR";
            if (clock::now() > deadlineAt()) return "too slow";
            return nullptr;
        };
        // The step is not wanted any more (Play, a seek, close): what it fed stays in the session, for Play to go on
        // from, unless something was wrong with it.
        const auto cancelled = [&] {
            if (stillWanted()) return false;
            if (trouble() != nullptr) ss.continuous = false;
            return true;
        };

        // 2. Forward from the end of the session's run: feed on.
        bool jump = true;
        if (!restart && dir > 0 && ss.continuous && ss.lastOut != AV_NOPTS_VALUE && ss.lastOut <= from) {
            jump = false;
            if (ss.lastOut < from && !ss.demuxEnd) {
                // (The run is behind the shown picture, which came from the window: feed on within its GOP, or a few
                // pictures. A later GOP whose keyframe the session has been fed already counts as its own: a jump would
                // only feed that one twice.)
                int64_t reach = ss.lastOut;
                for (const int64_t key : ss.keysInside) reach = key <= from ? std::max(reach, key) : reach;
                const AVIndexEntry* a = avformat_index_get_entry_from_timestamp(vStream, reach, AVSEEK_FLAG_BACKWARD);
                const AVIndexEntry* b = avformat_index_get_entry_from_timestamp(vStream, from, AVSEEK_FLAG_BACKWARD);
                jump = (a == nullptr || b == nullptr || a->pos != b->pos) && from - ss.lastOut > stepFeedOnTicks;
            }
        }
        if (!jump) {
            sc.stopAbove = true;
            auto progressAt = clock::now();
            int gotSeen = sc.got;
            stepReceive(sc);  // (pictures the last step left in the session)
            for (;;) {
                if (sc.firstAbove != AV_NOPTS_VALUE) {
                    answer(sc.firstAbove, false);
                    return;
                }
                if (cancelled()) return;
                if (const char* why = trouble()) {
                    handOver(why, true);
                    return;
                }
                if (stepHeldValid || !ss.demuxEnd) {
                    if (stepHeldValid) {
                        av_packet_unref(stepPkt);
                        av_packet_move_ref(stepPkt, stepHeld);
                        stepHeldValid = false;
                    } else {
                        const int r = readVideo();
                        if (r < 0) {
                            handOver("a read error", false);
                            return;
                        }
                        if (r == 0) {
                            ss.demuxEnd = true;
                            continue;
                        }
                        noteKey(stepPkt);
                    }
                    stepSessionDirty = true;
                    if (!send(stepPkt)) {
                        if (deferred) {
                            av_packet_move_ref(stepHeld, stepPkt);
                            stepHeldValid = true;
                        }
                        continue;  // (the answer, or trouble() says why)
                    }
                    keyFed(stepPkt);
                    ++fed;
                    progressAt = clock::now();
                    stepReceive(sc);
                    continue;
                }
                stepReceive(sc);
                if (sc.got != gotSeen) {
                    gotSeen = sc.got;
                    progressAt = clock::now();
                }
                if (sc.firstAbove != AV_NOPTS_VALUE) continue;
                if (clock::now() - progressAt > std::chrono::milliseconds(stepPushWaitMs)) {
                    if (background) {  // (a refill pushes nothing)
                        endRefill("the file's end", false);
                        return;
                    }
                    if (pushes >= decoder_policy::kStepHwMaxPushes) {
                        edge();  // (the last picture is shown)
                        return;
                    }
                    stepSessionDirty = true;
                    if (!pushCopy()) {
                        if (pushRefused) handOver("the file's end in an open GOP", false);
                        else handOver("the keyframe copy could not be sent", true);
                        return;
                    }
                    progressAt = clock::now();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        // 3. A jump: the keyframe at or before the target, its GOP fed again.
        scanned = true;
        ss.continuous = false;  // (the demuxer moves: the run cannot simply be fed on any more)
        ss.lastOut = AV_NOPTS_VALUE;
        av_packet_unref(stepHeld);  // (a held packet belongs to the old run)
        stepHeldValid = false;
        ss.skipTo = AV_NOPTS_VALUE;
        const int64_t bound = dir < 0 ? from - 1 : from;
        bool landed = false;
        bool seekable = false;
        for (int backoff = 0; backoff <= 64 && stillWanted(); backoff = backoff == 0 ? 1 : backoff * 2) {
            const int64_t b = backoff == 0 ? bound : av_sat_sub64(bound, av_rescale_q(backoff, AVRational{1, 1}, timeBase));
            demuxerMoved();
            if (avformat_seek_file(format, videoStream, INT64_MIN, b, b, 0) < 0) continue;
            seekable = true;
            const int r = readVideo();
            if (r < 0) {
                handOver("a read error", false);
                return;
            }
            if (r == 0) continue;
            const int64_t kpts = stepPkt->pts != AV_NOPTS_VALUE ? stepPkt->pts : stepPkt->dts;
            if ((stepPkt->flags & AV_PKT_FLAG_KEY) == 0 || kpts == AV_NOPTS_VALUE) {
                handOver("no keyframe where the demuxer landed", true);
                return;
            }
            if (kpts <= bound) {
                landed = true;
                break;
            }
            // (A decode-time index can land on a keyframe shown after the bound: earlier.)
        }
        if (!stillWanted()) return;
        ss.demuxEnd = false;
        if (!landed) {
            if (dir < 0) {
                edge();  // (nothing before the first keyframe: the first picture is shown)
            } else {
                handOver(seekable ? "no keyframe before the picture" : "the demuxer cannot seek", false);
            }
            return;
        }
        const keyframe_feed::KeyframeKind kind =
            stepAv1 ? keyframe_feed::KeyframeKind::Av1Key
                    : keyframe_feed::keyframeKind(feedCodec, feedNalLength, stepPkt->data, static_cast<size_t>(stepPkt->size));
        if (!background && stepForceHandOver.exchange(false)) {  // (tests: as an open-GOP keyframe would, after the read)
            handOver("forced by the test", false);
            return;
        }
        if (!keyframe_feed::hwJumpable(kind, stepOpenGop)) {
            if (background) {  // (the step that needs it will say so)
                endRefill("a keyframe the session cannot start from", false);
                return;
            }
            handOver(kind == keyframe_feed::KeyframeKind::Cra       ? "an open-GOP (CRA) keyframe"
                     : kind == keyframe_feed::KeyframeKind::NonIdrI ? "an H.264 keyframe without IDR"
                                                                    : "an unknown keyframe",
                     true);
            return;
        }
        // Feed the GOP. Pictures still inside from before are stale until the new run's first one comes.
        const bool openGop = kind == keyframe_feed::KeyframeKind::Cra;
        skipRasl = openGop;
        bool openGopHead = openGop;  // stepPkt is that keyframe, not fed yet
        sc.stopAbove = true;
        sc.stopAtStart = restart;
        sc.openGop = openGop;
        // (Keyframes the run before had been fed: runs of their own from here on. A CRA throws away what is not out yet.)
        if (!openGop) ss.runsInside.insert(ss.runsInside.end(), ss.keysInside.begin(), ss.keysInside.end());
        ss.keysInside.clear();
        ss.copies.clear();
        ss.continuous = false;
        ss.lastOut = AV_NOPTS_VALUE;
        stepSessionDirty = true;
        sc.jump = true;
        sc.firstNew = stepPkt->pts != AV_NOPTS_VALUE ? stepPkt->pts : stepPkt->dts;
        const int64_t keyPts = sc.key = sc.firstNew;
        bool targetKnown = false;                // backward: the picture before `from` is known
        int64_t target = AV_NOPTS_VALUE;         // its timestamp
        int64_t maxBelow = AV_NOPTS_VALUE;       // the newest packet timestamp before `from` so far
        int extra = 0;                           // packets fed after the target was known
        bool havePacket = true;                  // stepPkt holds the keyframe, not fed yet
        auto progressAt = clock::now();
        int gotSeen = sc.got;
        const auto notePacket = [&](const AVPacket* pkt) -> bool {
            const int64_t pts = pkt->pts;
            if (pts == AV_NOPTS_VALUE) return false;
            if (!sc.started && (sc.firstNew == AV_NOPTS_VALUE || pts < sc.firstNew)) sc.firstNew = pts;
            if (dir < 0 && !targetKnown) {
                if (pts < from && (maxBelow == AV_NOPTS_VALUE || pts > maxBelow)) maxBelow = pts;
                if (pkt->dts != AV_NOPTS_VALUE && pkt->dts >= from) targetKnown = true;  // (pts >= dts after it)
            }
            return true;
        };
        for (;;) {
            if (restart && sc.started) {
                ss.fed += fed;
                ss.stale += sc.stale;
                return;
            }
            if (dir < 0) {
                // (The run's first picture at or after `from` also proves its newest one before it.)
                if (!targetKnown && sc.started && sc.firstAbove != AV_NOPTS_VALUE) {
                    targetKnown = true;
                    if (sc.lastBelow != AV_NOPTS_VALUE && (maxBelow == AV_NOPTS_VALUE || sc.lastBelow > maxBelow)) {
                        maxBelow = sc.lastBelow;
                    }
                }
                if (targetKnown && target == AV_NOPTS_VALUE) {
                    target = maxBelow;
                    if (target == AV_NOPTS_VALUE) {
                        handOver("no picture before this one in its GOP", true);
                        return;
                    }
                    sc.stopAt = target;
                }
                if (target != AV_NOPTS_VALUE && sc.spare && sc.spareTs == target && stepWin.find(target) == nullptr) {
                    copyOut(sc.spare);
                    stepWin.insert(target, sc.spareLink, std::move(sc.spare), background ? ss.shown : target);
                }
                if (target != AV_NOPTS_VALUE && stepWin.find(target) != nullptr) {
                    stepWin.link(from, target);  // (nothing lies between the two)
                    answer(target, false);
                    return;
                }
                if (background && target != AV_NOPTS_VALUE && sc.started && ss.lastOut != AV_NOPTS_VALUE && ss.lastOut >= target) {
                    endRefill("no room", false);
                    return;
                }
            } else if (sc.started && sc.firstAbove != AV_NOPTS_VALUE) {
                answer(sc.firstAbove, false);
                return;
            }
            if (cancelled()) return;
            if (const char* why = trouble()) {
                handOver(why, true);
                return;
            }
            if (targetKnown && extra > decoder_policy::kStepHwMaxExtraFeed) {
                handOver("the picture did not come out", true);
                return;
            }
            if (stepHeldValid) {
                // (Play and Pause at once while it could not be sent: the scan goes on, with this packet first.)
                av_packet_unref(stepPkt);
                av_packet_move_ref(stepPkt, stepHeld);
                stepHeldValid = false;
                havePacket = true;
            }
            if (!havePacket && !ss.demuxEnd) {
                const int r = readVideo();
                if (r < 0) {
                    handOver("a read error", false);
                    return;
                }
                if (r == 0) {
                    ss.demuxEnd = true;
                    if (dir < 0) targetKnown = true;  // (every packet was read)
                    continue;
                }
                havePacket = true;
            }
            if (havePacket) {
                havePacket = false;
                if (!notePacket(stepPkt)) {
                    handOver("a packet without a timestamp", true);
                    return;
                }
                noteKey(stepPkt);
                if (std::exchange(openGopHead, false)) {
                    if (!keyframe_feed::withLeadingEndOfSequence(feedCodec, feedNalLength, stepPkt->data,
                                                                 static_cast<size_t>(stepPkt->size), openGopBytes) ||
                        !asPacket(openGopBytes, stepPkt)) {
                        handOver("the open-GOP keyframe could not be prepared", true);
                        return;
                    }
                    av_packet_unref(stepPkt);
                    av_packet_move_ref(stepPkt, feedPacket);
                }
                if (!send(stepPkt)) {
                    if (deferred) {
                        av_packet_move_ref(stepHeld, stepPkt);
                        stepHeldValid = true;
                    }
                    continue;  // (the answer, or trouble() says why)
                }
                if (fed == 0) {  // (the jump's keyframe)
                    ss.runsInside.push_back(keyPts);
                } else {
                    keyFed(stepPkt);
                }
                ++fed;
                if (fed % 4 == 0) {
                    pace();
                    if (stepLease.mayGrow()) sizeStepWindow();
                }
                if (targetKnown) ++extra;
                progressAt = clock::now();
                stepReceive(sc);
                continue;
            }
            // The end of the file: wait, then push what the session holds.
            stepReceive(sc);
            if (sc.got != gotSeen) {
                gotSeen = sc.got;
                progressAt = clock::now();
            }
            if (clock::now() - progressAt > std::chrono::milliseconds(stepPushWaitMs)) {
                if (background) {
                    endRefill("the file's end", false);
                    return;
                }
                if (pushes >= decoder_policy::kStepHwMaxPushes) {
                    if (dir > 0 && sc.started) {
                        edge();  // (nothing after the shown picture)
                        return;
                    }
                    handOver("the picture did not come out", true);
                    return;
                }
                if (!pushCopy()) {
                    if (pushRefused) handOver("the file's end in an open GOP", false);
                    else handOver("the keyframe copy could not be sent", true);
                    return;
                }
                progressAt = clock::now();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    // Play in step mode (hwStepPlay): the session goes on from where the steps left it when that joins up with
    // the shown picture (decoder_policy.hpp section 6b), without a seek or a new session. Shown next: the
    // window's pictures after it, then what the session gives. The sound: what was decoded before the pause, or
    // (after a jump) what was read since, cut to start at the shown picture. Else the seek of old.
    const auto resumeConditions = [&](int64_t shown, int64_t chainEnd, bool& far) {
        // A session far behind the shown picture goes on too when that costs no more than the seek (which
        // decodes from the keyframe as well, after opening a session). The window's pictures are not shown
        // first then: they would run out before it, and its sound, are there.
        int64_t maxBehind = stepFeedOnTicks;
        far = shown != AV_NOPTS_VALUE && ss.lastOut != AV_NOPTS_VALUE && shown - ss.lastOut > stepFeedOnTicks;
        if (far) {
            if (const AVIndexEntry* key = avformat_index_get_entry_from_timestamp(vStream, shown, AVSEEK_FLAG_BACKWARD)) {
                maxBehind += std::max<int64_t>(0, shown - key->timestamp);
            }
        }
        decoder_policy::StepResumeConditions c;
        c.enabled = stepResumeOn;
        c.sessionUsable = codec != nullptr && hwDecoder() && !eofFlushed && !hwFallbackPending && deferredDecoderTrip == nullptr &&
                          !failedIdle && resume.anchor == AV_NOPTS_VALUE && seekTarget.load() < 0.0 && shown != AV_NOPTS_VALUE;
        c.continuous = ss.continuous && ss.lastOut != AV_NOPTS_VALUE && ss.runsInside.empty();
        c.demuxAtEnd = ss.demuxEnd || !ss.copies.empty();
        c.soundKept = !ss.soundLost;
        c.shown = shown;
        c.lastOut = ss.lastOut;
        c.chainEnd = far ? shown : chainEnd;
        c.maxBehind = maxBehind;
        return c;
    };
    auto playAfterSteps = [&] {
        // A refill, or a scan that Play ended, left the session in another place: the shown picture's GOP again,
        // on the same session.
        int64_t restartAt = AV_NOPTS_VALUE;
        leaveOldStepMode();
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!hwStepPlay.load() || !hwStepMode.load()) return;
            takeStepModeLocked();
            int64_t chainEnd = shownTicks;
            stepWin.runAfter(shownTicks, &chainEnd);
            bool far = false;
            if (ss.broken == nullptr && decoder_policy::stepResumeRestarts(resumeConditions(shownTicks, chainEnd, far))) restartAt = shownTicks;
        }
        if (restartAt != AV_NOPTS_VALUE) serveHwStep(restartAt);
        double at = 0.0;
        const char* why = nullptr;
        bool jumped = false;
        size_t pictures = 0;
        StepWindow<std::shared_ptr<StepPic>> gone;  // (the stock: freed below, without the lock the render thread waits for)
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!hwStepPlay.load() || !hwStepMode.load()) return;
            takeStepModeLocked();
            const int64_t shown = shownTicks;
            at = std::max(0.0, shownPts.load());
            jumped = ss.jumped;
            std::vector<std::shared_ptr<StepPic>> chain;
            int64_t chainEnd = shown;
            bool far = false;
            resumeConditions(shown, shown, far);
            for (const auto* e = far ? nullptr : stepWin.neighbourAfter(shown); e != nullptr && e->value; e = stepWin.neighbourAfter(chainEnd)) {
                if (e->value->copied) {  // (the copy keeps its handle)
                    const int fd = ::fcntl(e->value->drm.fd, F_DUPFD_CLOEXEC, 0);
                    if (fd < 0) break;
                    e->value->drm.fd = fd;
                    e->value->copied = false;
                }
                chain.push_back(e->value);
                chainEnd = e->pts;
            }
            pictures = chain.size();
            why = decoder_policy::stepResumeRefusal(resumeConditions(shown, chainEnd, far));
            if (why != nullptr) {
                ++stepStatsNow.playsBySeek;
                stepStatsNow.playWhy = why;
                queueSeekLocked(at, shown);
                eof.store(false);
            } else {
                ++stepStatsNow.playsInPlace;
                stepStatsNow.playWhy.clear();
                for (const std::shared_ptr<StepPic>& p : chain) {
                    if (p->isDrm) {
                        DrmVideoFrame f = std::move(p->drm);
                        p->drm.fd = -1;  // (the queue owns it now)
                        f.serial = ++serial;
                        drmQueue.push_back(std::move(f));
                        usingDrm.store(true);
                    } else {
                        p->cpu.serial = ++serial;
                        swQueue.push_back(std::move(p->cpu));
                    }
                }
                gone = std::move(stepWin);
                stepWin.clear();
                chain.clear();
                // What was read and not used comes first again: sound and subtitles, the packet a step held back.
                std::deque<PacketPtr> later = std::move(replay);
                replay.clear();
                const double tb = av_q2d(audioTimeBase);
                for (PacketPtr& p : stepKept) {
                    // (After a jump only from a second before the picture on: the audio decoder's run-in.)
                    if (jumped && p->stream_index == audioStream && p->pts != AV_NOPTS_VALUE && p->pts * tb < at - 1.0) continue;
                    replay.push_back(std::move(p));
                }
                stepKept.clear();
                if (stepHeldValid) keepPacket(replay, stepHeld);
                stepHeldValid = false;
                for (PacketPtr& p : later) replay.push_back(std::move(p));
                av_packet_unref(stepKey);
                logStepMode();
                videoSkipTo = ss.skipTo != AV_NOPTS_VALUE ? std::max(ss.skipTo, chainEnd) : chainEnd;
                ss = StepSession{};
                stepSessionDirty = false;
                videoDiscardUntil = -1.0;
                audioDiscardUntil = at;
#ifdef PIXELVR_HAVE_PULSE
                if (audioEnabled) {
                    if (jumped) avcodec_flush_buffers(audioCodec);
                    std::lock_guard<std::mutex> alk(audioMutex);
                    if (jumped) audioQueue.clear();
                    while (!audioQueue.empty() && audioQueue.front().pts >= 0.0 &&
                           audioQueue.front().pts + audioQueue.front().duration <= at) {
                        audioQueue.pop_front();
                    }
                    if (!audioQueue.empty() && audioQueue.front().pts >= 0.0 && audioQueue.front().pts < at) {
                        AudioChunk& head = audioQueue.front();
                        const auto frames = static_cast<size_t>((at - head.pts) * kOutSampleRate);
                        const size_t cut = std::min(frames * kOutChannels * 2, head.pcm.size());
                        head.pcm.erase(head.pcm.begin(), head.pcm.begin() + static_cast<std::ptrdiff_t>(cut));
                        head.pts += static_cast<double>(frames) / kOutSampleRate;
                        head.duration = static_cast<double>(head.pcm.size() / (kOutChannels * 2)) / kOutSampleRate;
                    }
                }
#endif
                endHwStepModeLocked();
                stepStatus = FrameStepStatus::Idle;
                stepDirection = 0;
                stepped = stepNeedsSoftware = false;
                masterClock.store(at);
                eof.store(false);
                if (pictures > 0) {
                    clockHold.store(false);
                    playClock.start(at);
                } else {
                    playClock.stopAt(at);
                    clockHoldPts = at;
                    clockHold.store(true);
                }
            }
        }
        if (why != nullptr) {
            PIXELVR_LOG_INFO("MediaEngine: Play after frame steps seeks to the shown picture (%s)", why);
            refreshSeekSubtitles(at);
            return;
        }
        gone.clear();
        if (stepCopier) stepCopier->trim();
        stepLease.release();
        PIXELVR_LOG_INFO("MediaEngine: Play after frame steps goes on with the same decoder session (%zu pictures ready, %zu packets kept%s)",
                         pictures, replay.size(), jumped ? ", after a jump" : "");
        // (What began before the place the demuxer jumped to and is still on; what is known already is not added twice.)
        if (jumped) requestSubtitleCatchUp(at, 0.0);
        wasPaused = false;
        haveClock = false;
        readRetries = 0;
        midReadErrors = 0;
        endProbeSize = -1;
        lastPacketPts = at;
        ptsSeen = false;
        audioErrors = 0;
        progressReset();
        queueCv.notify_all();
#ifdef PIXELVR_HAVE_PULSE
        audioCv.notify_all();
#endif
    };

    while (running.load()) {
        updateScrubRefusal();
        if (hwStepPlay.load()) playAfterSteps();
        updateStepRefusal();
        if (!hwStepMode.load()) releaseStepWindow();  // (step mode ended: its pictures go back first)
        if (hwScrubActive() && scrubHwRefusalNow.load() != nullptr) {
            std::lock_guard<std::mutex> lock(mutex);
            if (hwScrubActive()) scrubToSoftwareLocked(scrubHwRefusalNow.load());
        }
#ifdef PIXELVR_HAVE_PULSE
        if (uncommitReq.exchange(false)) uncommit();
        if (retired) {
            // The app took the change: the old track is not coming back (a seek before that goes to it).
            bool taken;
            {
                std::lock_guard<std::mutex> lk(mutex);
                taken = !announced;
            }
            if (taken) dispose(std::move(retired));
        }
#endif
        // Given up on the decoder (tripDecoder): nothing is read or fed, so a session the firmware
        // refuses is not started again and again. A seek tries once more, when the back-off has
        // passed (it waits until then); after kMaxDecoderTrips seeks only move the position.
        if (!paused.load() || seekTarget.load() >= 0.0) {
            if (hwFallbackPending) fallBackToSoftware();  // (also from a given-up decoder: it is the rescue)
            if (deferredDecoderTrip && seekTarget.load() < 0.0) tripDecoder(deferredDecoderTrip);
            deferredDecoderTrip = nullptr;
        }
        if (resume.anchor != AV_NOPTS_VALUE && seekTarget.load() < 0.0) {
            const bool expired = clock::now() >= resume.deadline;
            if (resume.missed || eofFlushed || expired || failedIdle) {
                std::lock_guard<std::mutex> lock(mutex);
                if (resume.serial == seekSerial && seekTarget.load() < 0.0) {
                    if (!expired && !failedIdle && resume.backoff < kMaxResumeBackoff) {
                        resume.backoff *= 2;
                        PIXELVR_LOG_INFO("MediaEngine: retrying frame-step resume with %d seconds of preroll", resume.backoff);
                        seekTarget.store(displayPos.load());
                    } else {
                        failStepResumeLocked();
                        resume.anchor = AV_NOPTS_VALUE;
                        eofFlushed = true;
                    }
                }
            }
        }
        if (failedIdle) {
            if (seekTarget.load() >= 0.0) {
                if (hwTrips < kMaxDecoderTrips && clock::now() >= nextDecoderRetry) {
                    failedIdle = false;
                    decoderFailed.store(false);
                    {
                        std::lock_guard<std::mutex> lock(statusMutex);
                        lastError.clear();
                        if (hwDecoder()) hwBlockedBy.clear();  // (set again if it fails again)
                    }
                    decoderSwitches.fetch_add(1, std::memory_order_release);
                    PIXELVR_LOG_INFO("MediaEngine: trying the video decoder again");
                } else if (hwTrips >= kMaxDecoderTrips) {
                    std::lock_guard<std::mutex> lock(mutex);
                    masterClock.store(seekTarget.exchange(-1.0));
                    appliedSerial = seekSerial;
                    resume = {};
                    if (stepResumePending()) failStepResumeLocked();
                    else if (paused.load()) finishEmptySeekLocked();
                }
            }
            if (failedIdle) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
        }
        // Throttle seek handling to ~8/s. Rapid scrubbing otherwise flushes the
        // hardware decoder faster than it can emit a frame, wedging it so the
        // picture freezes; a deferred seek stays in seekTarget, so the latest
        // still wins.
        double seekTo = -1.0;
        int64_t resumeTicks = AV_NOPTS_VALUE;
        bool startAgain = false;  // the start guard's own seek
#ifdef PIXELVR_HAVE_PULSE
        std::shared_ptr<AudioSource> seekBack;  // a change the app had not taken when it asked for this seek
#endif
        if (seekTarget.load() >= 0.0 &&
            std::chrono::duration<double>(clock::now() - lastSeekWall).count() >= 0.12) {
            lastSeekWall = clock::now();
            releaseStepWindow();  // (a step mode's pictures go back before the decoder is reopened)
            // Release every held dma-buf (queued frames + the renderer's live
            // frame) before flushing; the V4L2 decoder cannot reclaim its capture
            // buffers otherwise and wedges ("can't request capture buffers").
            {
                std::unique_lock<std::mutex> lock(mutex);
                resumeTicks = stepResumeTicks.load();
                // Taken under the lock with the request's serial, so a frame shown
                // later is known to belong to this seek (see settleDisplayLocked).
                seekTo = seekTarget.exchange(-1.0);
                appliedSerial = seekSerial;
                startAgain = startRetry.queued && startRetry.serial == seekSerial && startRetry.at == seekTo;
                startRetry = {};
                if (resumeTicks == AV_NOPTS_VALUE || resume.serial != seekSerial) {
                    resume = {};
                    resume.serial = seekSerial;
                    resume.deadline = clock::now() + kFrameStepTimeout;
                }
#ifdef PIXELVR_HAVE_PULSE
                if (retired && announced) seekBack = std::move(announced);
#endif
                clearQueues();  // drop stale pre-seek frames
                releaseReq.store(true);
                releaseCv.wait_for(lock, std::chrono::milliseconds(150), [&] {
                    return !releaseReq.load() || !running.load();
                });
            }
#ifdef PIXELVR_HAVE_PULSE
            swapBack(std::move(seekBack));
#endif
            resume.anchor = resumeTicks;
            resume.missed = false;
            bool moved = true;
            if (resumeTicks == AV_NOPTS_VALUE) {
                int64_t ts = static_cast<int64_t>(seekTo * AV_TIME_BASE);
                // (FFmpeg refuses a place in the last hundredths of a second of an HLS list. The pictures before
                // the target are dropped below as always.)
                if (srcDuration > 0.0 && format->iformat != nullptr && std::strcmp(format->iformat->name, "hls") == 0) {
                    ts = std::min(ts, static_cast<int64_t>(toFileClock(std::max(0.0, srcDuration - 1.0)) * AV_TIME_BASE));
                }
                const auto wanted = [&] { return running.load() && seekTarget.load() < 0.0; };
                if ((audioOnly || !seekMpegKeyframe(format, videoStream, av_rescale_q(ts, AV_TIME_BASE_Q, timeBase), wanted)) &&
                    avformat_seek_file(format, -1, INT64_MIN, ts, ts, 0) < 0) {
                    moved = avformat_seek_file(format, -1, INT64_MIN, ts, INT64_MAX, 0) >= 0;
                }
                if (!running.load()) break;  // (close() broke the seek off)
                // A live stream cannot be moved: it goes on where it is, and nothing is dropped on the way to a
                // place it may never reach (the sound stayed off). A music file of known length reads on to it.
                if (audioOnly && srcDuration > 0.0) moved = true;
                if (!moved) PIXELVR_LOG_INFO("MediaEngine: this stream cannot be moved to another place: it goes on");
            } else {
                // DTS-based indexes can land past the anchor in presentation order.
                if (clock::now() >= resume.deadline) continue;
                const int64_t preroll = av_rescale_q(resume.backoff, AVRational{1, 1}, timeBase);
                const int64_t bound = av_sat_sub64(resumeTicks, preroll);
                if (avformat_seek_file(format, videoStream, INT64_MIN, bound, resumeTicks, 0) < 0) {
                    resume.missed = true;
                    continue;
                }
            }
            replay.clear();
            videoSkipTo = AV_NOPTS_VALUE;
            skipRasl = false;
            startKeySent = false;
            startKeyPts = AV_NOPTS_VALUE;
            startSkipped = false;
            if (startAgain && resumeTicks == AV_NOPTS_VALUE) {
                // (An ordinary seek's reopen does not wait for the gap; this one follows it closely, so it does.)
                const auto until = clock::now() + std::chrono::seconds(5);
                while (running.load() && seekTarget.load() < 0.0 && clock::now() < until && !hwOpenGate().tryReserve(steadyNowMs())) {
                    std::unique_lock<std::mutex> lock(mutex);
                    queueCv.wait_for(lock, std::chrono::milliseconds(20));
                }
                if (!running.load() || seekTarget.load() >= 0.0) continue;
            }
            if (resumeTicks != AV_NOPTS_VALUE) {
                if (hwDecoder()) {
                    // Reserve just before reopening, after any slow I/O. The renderer holds
                    // the stepped picture while this thread waits for the Iris open gap.
                    while (running.load() && seekTarget.load() < 0.0 && clock::now() < resume.deadline &&
                           !hwOpenGate().tryReserve(steadyNowMs())) {
                        std::unique_lock<std::mutex> lock(mutex);
                        queueCv.wait_for(lock, std::chrono::milliseconds(20));
                    }
                }
                if (!running.load() || seekTarget.load() >= 0.0 || clock::now() >= resume.deadline) continue;
            }
            const bool reopened = audioOnly || reopenDecoder();  // fresh decoder avoids HW wedge
            startGuard.started(startAgain);
            stepSessionDirty = false;
            stepDemuxEndMain = false;
            if (!reopened) {
                PIXELVR_LOG_ERROR("MediaEngine: video decoder reopen failed on seek");
            }
            PIXELVR_LOG_INFO("MediaEngine: seek %.2fs reopen=%d", seekTo, reopened);
            errorFallback.resetWindow();  // (errors before a seek belong to another stretch of the stream)
            deinterlacer.jump();          // (a paused seek shows one picture: it decides for itself if it combs)
            drmDiag = 0;  // re-log the first frames so seek recovery is visible
            if (audioCodec != nullptr) {
                avcodec_flush_buffers(audioCodec);
            }
#ifdef PIXELVR_HAVE_PULSE
            {
                std::lock_guard<std::mutex> lk(audioMutex);
                audioQueue.clear();
                audioReanchor = true;  // the next queued chunk is post-seek
            }
            if (pa) {
                int pErr = 0;
                pa_simple_flush(pa, &pErr);
            }
            audioCv.notify_all();
#endif
            haveClock = false;
            masterClock.store(seekTo);
            playClock.reset();  // the next presented frame re-anchors the clock
            videoDiscardUntil = audioOnly || !moved ? -1.0 : seekTo;
            fsIdx = -10;  // FS3D: a pair never spans a seek
            audioDiscardUntil = moved ? seekTo : -1.0;
#ifdef PIXELVR_HAVE_PULSE
            endTrimmed = 0;
#endif
            discardCount = 0;
            discardSince = clock::now();
            eofFlushed = false;
            readRetries = 0;
            midReadErrors = 0;
            endProbeSize = -1;
            lastPacketPts = seekTo;
            ptsSeen = false;
            audioErrors = 0;
            eof.store(false);
            progressReset();
            if (!reopened) {
                tripDecoder("it could not be opened again");
                continue;
            }
        }
        if (seekTarget.load() >= 0.0 && (stepResumePending() || resume.anchor != AV_NOPTS_VALUE)) {
            std::unique_lock<std::mutex> lock(mutex);
            queueCv.wait_for(lock, std::chrono::milliseconds(10));
            continue;  // the stepped picture stays up through the ordinary seek throttle
        }
        if (seekTarget.load() < 0.0 && hwScrubActive()) {
            serveHwScrub();  // (nothing else is read or fed while the scrub owns the session)
            continue;
        }
        if (seekTarget.load() < 0.0 && hwStepMode.load()) {
            serveHwStep();  // (nothing else is read or fed while the steps own the session)
            continue;
        }
        const bool pausedNow = paused.load();
        if (pausedNow) {
            if (!wasPaused) {
#ifdef PIXELVR_HAVE_PULSE
                if (pa) {
                    int pErr = 0;
                    pa_simple_flush(pa, &pErr);
                }
                audioCv.notify_all();
#endif
                wasPaused = true;
            }
            haveClock = false;  // re-establish the wall clock on resume
            std::unique_lock<std::mutex> lock(mutex);
            if (paused.load()) playClock.freeze();  // hold the clock so video doesn't advance (setPaused did already)
            const bool canDecode = !eofFlushed && !hwFallbackPending && !deferredDecoderTrip;
            if (!canDecode) {
                if (!stepResumePending()) finishEmptySeekLocked();
                if (takingMainStepLocked() && !hwStepMode.load() && swQueue.empty() && drmQueue.empty()) failStepLocked();
            }
            if (seekTarget.load() >= 0.0 || !canDecode || !needsPausedVideoLocked()) {
                queueCv.wait_for(lock, std::chrono::milliseconds(10));
                lastVideoOut = clock::now();  // (a pause is no time without a picture; decoding for one is)
                continue;
            }
        }
        if (!pausedNow && wasPaused) {
            wasPaused = false;
#ifdef PIXELVR_HAVE_PULSE
            audioCv.notify_all();
#endif
        }
        if (!pausedNow && !playClock.running.load()) {
            std::lock_guard<std::mutex> lock(mutex);
            resumeClockLocked();
        }
        if (eofFlushed) {
            // The end: the decoders are drained, so nothing more would be taken. Wait for a seek.
#ifdef PIXELVR_HAVE_PULSE
            // (A next track that became ready only after this one's end, while its sound still plays.)
            if (audioOnly && !eof.load() && trySwapToNext()) continue;
            if (audioOnly && !eof.load()) {
                // Audio files end once the queued sound has played.
                std::lock_guard<std::mutex> lk(audioMutex);
                if (audioQueue.empty()) eof.store(true);
            }
#else
            eof.store(true);
#endif
            lastVideoOut = clock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(audioOnly && !eof.load() ? 15 : 50));
            continue;
        }
        if (!audioOnly) {
            if (codec == nullptr) {
                // (A restart is on its way through the seek path, which opens one.)
                if (seekTarget.load() >= 0.0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                } else {
                    handleDecoderTrip("there is no decoder");
                }
                continue;
            }
            // Packets in, no picture out: let the decoder give out what it has, then feed it slowly (a
            // refused session took them at disk speed, 8,750 a second, each logging POLLERR). Not a full
            // stop: a decoder skipping to the next key frame (a stream entered mid-GOP, a damaged run)
            // needs more packets before its next picture, and decoderDead() is only asked of hardware.
            if (pktsSinceFrame >= kMaxPacketsInFlight) {
                drain(codec, true);
                if (pktsSinceFrame >= kMaxPacketsInFlight) {
                    const char* why = nullptr;
                    const bool dead = decoderDead(why);
                    if (recoverStart(0, dead)) continue;
                    if (dead) {
                        handleDecoderTrip(why);
                        continue;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(hwDecoder() ? 10 : 2));
                }
            }
        }
        // Playing a network file: background network work waits (paused or at the end nothing reads).
        if (networkSource.load(std::memory_order_relaxed)) netplay::noteRead();
        int readResult = 0;
        if (!replay.empty()) {
            av_packet_move_ref(packet, replay.front().get());
            replay.pop_front();
        } else {
            readResult = av_read_frame(format, packet);
        }
        if (!running.load()) {  // (close() broke the read off: neither an error nor the end)
            av_packet_unref(packet);
            break;
        }
        if (readResult >= 0 && packet->stream_index == videoStream && isOrphan(packet)) {
            av_packet_unref(packet);
            continue;
        }
        // The I/O position at the file's known size is its real end, whatever error came with it.
        const int64_t ioSize = (format->pb != nullptr) ? avio_size(format->pb) : -1;
        const bool atFileEnd = ioSize > 0 && avio_tell(format->pb) >= ioSize;
        if (readResult >= 0) {
            readRetries = 0;
            midReadErrors = 0;
            endProbeSize = -1;
            const int64_t pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            if (pts != AV_NOPTS_VALUE && packet->stream_index >= 0 &&
                packet->stream_index < static_cast<int>(format->nb_streams)) {
                const double t = static_cast<double>(pts) * av_q2d(format->streams[packet->stream_index]->time_base) -
                                 formatStart;
                if (!ptsSeen || t > lastPacketPts) lastPacketPts = t;
                ptsSeen = true;
            }
        } else if (httpSource && !eofFlushed && readRetries < 6 && !atFileEnd &&
                   (readResult != AVERROR_EOF || srcDuration <= 0.0 || fromFileClock(masterClock.load()) < srcDuration - 15.0)) {
            // A dropped connection far from the end is not the end of the file:
            // re-seek the I/O layer to where it stopped (this clears its sticky
            // EOF/error flag and makes the HTTP layer open a fresh request).
            ++readRetries;
            PIXELVR_LOG_WARN("MediaEngine: network read error (%d), retry %d", readResult, readRetries);
            nap(300 * readRetries);
            if (format->pb != nullptr) avio_seek(format->pb, avio_tell(format->pb), SEEK_SET | AVSEEK_FORCE);
            continue;
        }
        if (readResult < 0 && !httpSource && readResult != AVERROR_EXIT && running.load()) {
            // Only the real end ends playback. A read error, a short read or an "end" well before the
            // file's length (a file still being written, a share that dropped, a damaged packet the
            // demuxer skipped) is waited out and read again, about 11 s in all; then the file counts
            // as ending early, with a reason.
            const bool nearEnd = srcDuration <= 0.0 || !ptsSeen ||
                                 lastPacketPts >= srcDuration - std::max(2.0, 0.01 * srcDuration);
            // (Near the end, at the file's last byte, any error is the end: a damaged tail.) An end the
            // demuxer decided while the I/O is fine and not at its end is final as well; so is a clean
            // end at the last byte once the file stopped growing (a length estimated too long).
            const bool demuxerEnd = readResult == AVERROR_EOF && format->pb != nullptr && format->pb->error == 0 &&
                                    !avio_feof(format->pb) && !atFileEnd;
            bool realEnd = demuxerEnd || (nearEnd && (readResult == AVERROR_EOF || atFileEnd));
            if (!realEnd && atFileEnd && readResult == AVERROR_EOF) {
                if (endProbeSize >= 0 && ioSize == endProbeSize) realEnd = true;
                else endProbeSize = ioSize;
            }
            // At the last byte of a file whose length promises more (a download still being written,
            // or a length estimated too long): a short wait for it to grow, not 11 s at every such end.
            // A share's read-ahead already retried each failing read for about 6 s: twice more is enough.
            const int maxTries = atFileEnd ? 3 : (avio != nullptr && avio == format->pb) ? 2 : 8;
            if (!realEnd && midReadErrors < maxTries) {
                ++midReadErrors;
                if (midReadErrors <= 2) {
                    char why[96] = "";
                    av_strerror(readResult, why, sizeof(why));
                    // (No path: the filter would hide a vault file's, but nothing names it here at all.)
                    PIXELVR_LOG_WARN("MediaEngine: read error before the end at %.1f s (%s), retry %d", lastPacketPts,
                                     why, midReadErrors);
                }
                nap(std::min(100 << midReadErrors, 2000));
                if (format->pb != nullptr) {
                    // Read the same place again: clears the I/O layer's sticky end / error, and a share's
                    // read-ahead reads from where it stopped.
                    if (avio == format->pb) remoteReader->retry();
                    format->pb->error = 0;
                    avio_seek(format->pb, avio_tell(format->pb), SEEK_SET);
                }
                lastVideoOut = clock::now();
                continue;
            }
            if (!realEnd || (endProbeSize >= 0 && srcDuration > 0.0 && lastPacketPts < 0.9 * srcDuration)) {
                // (A clean end that stopped growing well short of the length is still reported.)
                PIXELVR_LOG_WARN("MediaEngine: the file ends early at %.1f s of %.1f s (it may be incomplete)",
                                 lastPacketPts, srcDuration);
                std::lock_guard<std::mutex> lock(statusMutex);
                lastError = "the file ends early (it may be incomplete or still downloading)";
            }
        }
        if (readResult < 0 && hwStepMode.load() && !audioOnly) {
            // Step mode began while this read was under way: no drain (the steps push with keyframe copies).
            stepDemuxEndMain = true;
            continue;
        }
        if (readResult < 0) {
            // Delayed B-frames may include the target of a paused seek. Apply the
            // discard rule through the drain so an earlier tail frame cannot prime it.
            if (!paused.load()) videoDiscardUntil = -1.0;
            audioDiscardUntil = -1.0;
            if (codec != nullptr) {
                avcodec_send_packet(codec, nullptr);  // flush video
                drain(codec, true);
                // (The rest of the file went in from a keyframe on and not one picture came out.)
                if (!audioOnly && startGuard.watching() && startKeySent && recoverStart(0, true)) continue;
            }
#ifdef PIXELVR_HAVE_PULSE
            if (audioEnabled) {
                avcodec_send_packet(audioCodec, nullptr);
                drain(audioCodec, false);
                // Gapless: the next track continues right after this one's last sample.
                if (audioOnly && trySwapToNext()) continue;
                flushSwrTail();
            }
#endif
            {
                // (Play after steps on the last picture: the sound that is left plays on.)
                std::lock_guard<std::mutex> lock(mutex);
                if (swQueue.empty() && drmQueue.empty()) releaseClockHoldLocked();
            }
            eofFlushed = true;
            if (!audioOnly && resume.anchor == AV_NOPTS_VALUE) eof.store(true);
            // Stay alive so a seek can resume instead of ending the thread.
            continue;
        }

        if (packet->stream_index == videoStream && !audioOnly) {
            int rc = avcodec_send_packet(codec, packet);
            const char* why = nullptr;
            bool dead = false;
            bool recovering = false;
            int spins = 0;
            auto fullSince = clock::now();  // (by the clock: each call may wait for the driver, limitDecoderWait)
            int64_t fullMs = 0;
            while (rc == AVERROR(EAGAIN) && running.load() && seekTarget.load() < 0.0 && !hwFallbackPending) {
                // Full: take its pictures out, then hand in the same packet again (dropping it broke
                // the picture until the next key frame).
                const int got = drain(codec, true);
                rc = avcodec_send_packet(codec, packet);
                if (rc != AVERROR(EAGAIN) || got > 0) {
                    fullSince = clock::now();
                    continue;
                }
                fullMs = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - fullSince).count();
                dead = decoderDead(why);
                recovering = recoverStart(fullMs, dead);
                if (recovering || dead || fullMs > decoder_policy::kPlayStuckMs) break;
                ++spins;
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(2 * spins, 20)));
            }
            if (!dead && !recovering && rc == AVERROR(EAGAIN) && fullMs > decoder_policy::kPlayStuckMs && hwDecoder()) {
                dead = true;  // 4 s full with nothing coming out: the session is stuck
                why = "it takes no more packets";
            }
            if (recovering) {
                dead = false;
            } else if (!dead) {
                if (rc == 0) {
                    ++pktsSinceFrame;
                    const bool key = (packet->flags & AV_PKT_FLAG_KEY) != 0;
                    if (key) {
                        ++keysSinceFrame;
                        if (!startKeySent) startKeyPts = packet->pts;
                        startKeySent = true;
                    }
                    startGuard.packet(steadyNowMs(), key);
                    hardErrors = 0;
                    drain(codec, true);
                } else if (rc != AVERROR(EAGAIN)) {
                    ++pktsSinceFrame;
                    ++hardErrors;
                    if (hardErrors <= 3) {
                        char e[96] = "";
                        av_strerror(rc, e, sizeof(e));
                        PIXELVR_LOG_WARN("MediaEngine: the video decoder refused a packet (%s)", e);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(5 * hardErrors, 100)));
                }
                dead = decoderDead(why);
                if (recoverStart(0, dead)) dead = false;
            }
            if (dead) handleDecoderTrip(why);
        }
#ifdef PIXELVR_HAVE_PULSE
        else if (audioEnabled && packet->stream_index == audioStream) {
            int rc = avcodec_send_packet(audioCodec, packet);
            if (rc == AVERROR(EAGAIN)) {
                drain(audioCodec, false);
                rc = avcodec_send_packet(audioCodec, packet);
            }
            if (rc == 0) {
                audioErrors = 0;
                drain(audioCodec, false);
            } else if (rc != AVERROR(EAGAIN)) {
                ++audioErrors;
                if (audioErrors <= 3) {
                    char e[96] = "";
                    av_strerror(rc, e, sizeof(e));
                    PIXELVR_LOG_WARN("MediaEngine: the audio decoder refused a packet (%s)", e);
                }
                // (Nothing else paces an audio file: no busy loop on a track that cannot be decoded.)
                if (audioOnly) std::this_thread::sleep_for(std::chrono::milliseconds(std::min(2 * audioErrors, 50)));
            }
        }
#endif
        if (packet->stream_index == subtitleStream.load(std::memory_order_relaxed)) decodeSubtitle(packet);
        av_packet_unref(packet);
    }

    fflog::t_pollErrs = nullptr;
    releaseStepWindow();
    av_packet_free(&stepKey);
    av_packet_free(&stepPkt);
    av_packet_free(&stepHeld);
    av_packet_free(&keyPacket);
    av_packet_free(&feedPacket);
    av_packet_free(&packet);
    av_frame_free(&frame);
    av_frame_free(&deintWork);
}

void MediaEngine::Impl::audioThreadLoop() {
#ifdef PIXELVR_HAVE_PULSE
    // Pre-write lead time (~45ms) matching the PulseAudio buffer so samples
    // written now emerge from the speakers when playClock reaches chunk.pts.
    constexpr double kAudioLeadSec = 0.045;
    // Gapless track changes (audio files): the sound of the next track follows in the same queue
    // under a new track number. When its first chunk comes up, the clock moves into the new track's
    // time with nothing dropped or re-anchored; until that chunk is heard, position() still reports
    // the old track's time (`shift`), then the change is published for the app (takeTrackChange).
    uint32_t writtenTrack = trackSerial.load();
    double lastWrittenEnd = -1.0;  // where the last written chunk ends (its track's time)
    bool boundaryPending = false;
    double boundaryPts = 0.0;
    uint32_t boundaryTrack = 0;
    double shift = 0.0;  // old-track time = clock + shift, while boundaryPending
    auto publishBoundary = [&] {
        boundaryPending = false;
        shift = 0.0;
        // (Audible first, then the clock moves: an app frame in between sees trackChangeAudible() and
        // holds its lyrics instead of showing the old track's lyrics at the new track's time.)
        {
            std::lock_guard<std::mutex> lk(mutex);
            if (announced && announced->serial == boundaryTrack) announced->audible = true;
            settleDisplayLocked();
        }
        audioClockShift.store(0.0, std::memory_order_relaxed);
        masterClock.store(playClock.now(), std::memory_order_relaxed);
    };
    // Output latency (synced lyrics): what pa_simple_get_latency says is still to be played, against what
    // playClock assumes (kAudioLeadSec). The median of the last 5 readings, clamped.
    double skewReadings[5] = {0, 0, 0, 0, 0};
    int skewCount = 0;
    bool skewLogged = false;
    std::chrono::steady_clock::time_point nextSkewProbe = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    audioOutputSkew.store(0.0, std::memory_order_relaxed);
    audioClockShift.store(0.0, std::memory_order_relaxed);

    while (running.load()) {
        if (audioOnly && !paused.load()) {
            if (boundaryPending && playClock.running.load() && playClock.now() >= boundaryPts) publishBoundary();
            // No video frame anchors the clock: the first queued sound does
            // (again after a seek, when the clock restarts from zero).
            double anchored = -1.0;
            {
                std::lock_guard<std::mutex> lk(audioMutex);
                if (!audioQueue.empty()) {
                    const AudioChunk& f = audioQueue.front();
                    if (audioReanchor) {
                        // A seek: whatever track it is in, the clock starts again from its sound.
                        writtenTrack = f.track;
                        boundaryPending = false;
                        shift = 0.0;
                        audioClockShift.store(0.0, std::memory_order_relaxed);
                    } else if (f.track != writtenTrack) {
                        const double fp = std::max(f.pts, 0.0);
                        writtenTrack = f.track;
                        boundaryTrack = f.track;
                        boundaryPts = fp;
                        boundaryPending = true;
                        if (lastWrittenEnd >= 0.0 && playClock.running.load()) {
                            // The first new sample is due where the last old one ends, or now if
                            // that is past already (the new track's sound came late: a gap, but
                            // nothing of its start is dropped as late below).
                            shift = std::max(lastWrittenEnd, playClock.now()) - fp;
                            audioClockShift.store(shift, std::memory_order_relaxed);
                            playClock.start(playClock.now() - shift);
                        } else {
                            shift = 0.0;  // (nothing of the old track written: anchored below)
                            audioClockShift.store(0.0, std::memory_order_relaxed);
                        }
                    }
                }
                if (!audioQueue.empty() && audioQueue.front().pts >= 0.0) {
                    const double first = audioQueue.front().pts;
                    if (audioReanchor || !playClock.running.load() ||
                        std::abs(playClock.now() - first) > 0.5) {
                        playClock.start(first);
                        anchored = first;
                        audioReanchor = false;
                    }
                }
            }
            if (anchored >= 0.0 && boundaryPending) {
                publishBoundary();  // (the new track's first sound anchors the clock: heard now)
                anchored = -1.0;
            }
            if (anchored >= 0.0) {
                // The sound after the seek is due: report its time from now on.
                masterClock.store(anchored, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(mutex);
                settleDisplayLocked();
            }
        }
        if (paused.load() || stepResumePending() || !playClock.running.load(std::memory_order_relaxed)) {
            std::unique_lock<std::mutex> lk(audioMutex);
            audioCv.wait_for(lk, std::chrono::milliseconds(10));
            continue;
        }

        AudioChunk chunk;
        bool haveChunk = false;
        double waitSec = 0.0;
        {
            std::unique_lock<std::mutex> lk(audioMutex);
            if (audioQueue.empty()) {
                audioCv.wait_for(lk, std::chrono::milliseconds(10));
                continue;
            }

            const double vClock = playClock.now();
            // Drop any chunks that are already late (> 80ms behind current video clock)
            // so post-startup or post-seek audio snaps into sync with video immediately.
            // (Never past a gapless track change: the next track's time starts again.)
            while (!audioQueue.empty() && audioQueue.front().pts >= 0.0 &&
                   (!audioOnly || audioQueue.front().track == writtenTrack) &&
                   (audioQueue.front().pts + audioQueue.front().duration) < (vClock - 0.080)) {
                audioQueue.pop_front();
            }
            if (audioQueue.empty() || (audioOnly && audioQueue.front().track != writtenTrack)) {
                continue;  // (a change comes up: the clock moves over at the top of the loop)
            }

            const double targetPlayTime = vClock + kAudioLeadSec;
            if (audioQueue.front().pts >= 0.0 &&
                audioQueue.front().pts > targetPlayTime + 0.015) {
                // Audio is ahead of the video presentation clock (because video frames
                // are buffered in the V4L2 decoder + drmQueue). Hold until due.
                waitSec = std::min(0.015, audioQueue.front().pts - targetPlayTime);
            } else {
                chunk = std::move(audioQueue.front());
                audioQueue.pop_front();
                haveChunk = true;
            }
        }

        if (waitSec > 0.0) {
            std::this_thread::sleep_for(std::chrono::duration<double>(waitSec));
            continue;
        }

        if (haveChunk && (pa != nullptr || testSink) && !chunk.pcm.empty()) {
            int err = 0;
            if (muted.load(std::memory_order_relaxed)) {
                // Write silence of the same length so pacing / A-V sync is unchanged.
                std::fill(chunk.pcm.begin(), chunk.pcm.end(), 0);
            } else if (const float vol = volume.load(std::memory_order_relaxed); vol < 0.999f) {
                auto* s16 = reinterpret_cast<int16_t*>(chunk.pcm.data());
                const size_t n = chunk.pcm.size() / 2;
                const float g = vol * vol;  // roughly even loudness steps
                for (size_t i = 0; i < n; ++i) s16[i] = static_cast<int16_t>(static_cast<float>(s16[i]) * g);
            }
            if (pa != nullptr) {
                pa_simple_write(pa, chunk.pcm.data(), chunk.pcm.size(), &err);
            } else {
                testSink(reinterpret_cast<const int16_t*>(chunk.pcm.data()), chunk.pcm.size() / (kOutChannels * 2));
            }
            if (chunk.pts >= 0.0) lastWrittenEnd = chunk.pts + chunk.duration;
            if (audioOnly) {
                masterClock.store(playClock.now() + (boundaryPending ? shift : 0.0), std::memory_order_relaxed);
            }
            // Every 2 s (audio files, the real sink): how far behind the clock the sound really is.
            if (audioOnly && pa != nullptr && !boundaryPending && chunk.pts >= 0.0) {
                const auto nowT = std::chrono::steady_clock::now();
                if (nowT >= nextSkewProbe) {
                    nextSkewProbe = nowT + std::chrono::seconds(2);
                    int lerr = 0;
                    const pa_usec_t lat = pa_simple_get_latency(pa, &lerr);
                    if (lat != static_cast<pa_usec_t>(-1) && lerr == 0 && lat < 5000000) {
                        // The sample heard now is the last written one less the latency still queued.
                        const double heard = lastWrittenEnd - static_cast<double>(lat) / 1e6;
                        const double reading = playClock.now() - heard;
                        skewReadings[skewCount % 5] = reading;
                        ++skewCount;
                        const int n = std::min(skewCount, 5);
                        double sorted[5];
                        std::copy(skewReadings, skewReadings + n, sorted);
                        std::sort(sorted, sorted + n);
                        const double med = std::clamp(sorted[n / 2], -0.1, 0.6);
                        if (n >= 3) audioOutputSkew.store(med, std::memory_order_relaxed);
                        if (n >= 3 && !skewLogged) {
                            skewLogged = true;
                            PIXELVR_LOG_INFO("Audio: output latency ~%d ms (lyrics offset %+d ms)",
                                             static_cast<int>(lat / 1000), static_cast<int>(std::lround(med * 1000.0)));
                        }
                    }
                }
            }
        }
    }
#endif
}

MediaEngine::MediaEngine() : impl_(std::make_unique<Impl>()) {
    fflog::install();  // (once: before this engine's first FFmpeg call)
    avformat_network_init();
}

void MediaEngine::installFfmpegLog() { fflog::install(); }

MediaEngine::~MediaEngine() {
    close();
}

std::string MediaEngine::lastError() const {
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->lastError;
}

bool MediaEngine::decoderFailed() const { return impl_ && impl_->decoderFailed.load(); }

uint32_t MediaEngine::decoderChanges() const {
    return impl_ ? impl_->decoderSwitches.load(std::memory_order_acquire) : 0u;
}

void MediaEngine::resetAbort() {
    if (!impl_) return;
    impl_->openAborted.store(false, std::memory_order_release);
    impl_->openClaim.begin();
}

bool MediaEngine::withdrawOpen() {
    if (!impl_ || !impl_->openClaim.withdraw()) return false;
    abortOpen();
    return true;
}

void MediaEngine::abortOpen() {
    if (!impl_) return;
    impl_->openAborted.store(true, std::memory_order_release);
    impl_->abortReader();
    impl_->stopSubtitleCatchUp();  // (its reads are broken off too)
}

// Composes the 1280x720 NV12 "now playing" card from an RGBA cover (empty: the placeholder).
// True when a cover was drawn. (open(), the gapless worker, the late-extras worker.)
static bool composeCardFrame(const std::vector<uint8_t>& cover, int cw, int ch, VideoFrame& card, CoverPic* pic) {
    constexpr int kCardW = 1280, kCardH = 720;
    if (pic) {
        *pic = {};
        scaleCoverPicture(cover, cw, ch, MediaEngine::kCoverPictureMax, pic->rgba, pic->w, pic->h);
    }
    std::vector<uint8_t> rgba;
    composeAudioCard(cover, cw, ch, kCardW, kCardH, rgba, true);
    card.width = kCardW;
    card.height = kCardH;
    card.y.assign(static_cast<size_t>(kCardW) * kCardH, 0);
    card.uv.assign(static_cast<size_t>(kCardW) * kCardH / 2, 128);
    if (SwsContext* sws = sws_getContext(kCardW, kCardH, AV_PIX_FMT_RGBA, kCardW, kCardH, AV_PIX_FMT_NV12,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr)) {
        const uint8_t* src[4] = {rgba.data(), nullptr, nullptr, nullptr};
        const int srcStride[4] = {kCardW * 4, 0, 0, 0};
        uint8_t* dst[4] = {card.y.data(), card.uv.data(), nullptr, nullptr};
        const int dstStride[4] = {kCardW, kCardW, 0, 0};
        sws_scale(sws, src, srcStride, 0, kCardH, dst, dstStride);
        sws_freeContext(sws);
    }
    card.colorspace = AVCOL_SPC_BT709;
    card.fullRange = false;
    card.pts = 0.0;
    return !cover.empty();
}

// An audio file's "now playing" card (cover art, or a placeholder) as one 1280x720 NV12 frame, and
// its tags. True when the file has cover art. When the file has no embedded cover, the folder
// fallback (cover.jpg & friends, MU1 stage 6) is used: always for local folders, for shares only
// when allowRemoteFallback (open() and the gapless worker pass false and leave the share lookup to
// the late-extras worker, which waits for the network to be idle). Never for private / vault paths.
static bool buildAudioCard(AVFormatContext* format, VideoFrame& card, AudioTags& tags,
                           const std::string& path, bool allowRemoteFallback,
                           const std::function<bool()>& cancelled = {}, CoverPic* pic = nullptr) {
    std::vector<uint8_t> cover;
    int cw = 0, ch = 0;
    bool hasCover = decodeCoverArt(format, cover, cw, ch);
    if (!hasCover && !path.empty() && !mediaPathPrivate(path)) {
        const bool remote = isRemotePath(path);
        if (!remote || allowRemoteFallback) {
            const std::string coverPath = folderCoverPath(path, cancelled);
            if (!coverPath.empty()) {
                std::vector<uint8_t> rgba;
                int w = 0, h = 0;
                if (decodeImageFile(coverPath, rgba, w, h, cancelled) && !rgba.empty()) {
                    cover = std::move(rgba);
                    cw = w;
                    ch = h;
                    hasCover = true;
                }
            }
        }
    }
    const bool composed = composeCardFrame(cover, cw, ch, card, pic);
    readAudioTags(format, tags);
    return composed && hasCover;
}

// Lyrics of a track being opened (MU1 stage 6): embedded tag text first, then a sidecar .lrc next
// to the track. Local sidecars are read right here (worker thread); share sidecars only when
// remoteAllowed (open() and the gapless worker pass false and leave the share lookup to the
// late-extras worker). Never for private / vault paths.
static LyricsData loadTrackLyrics(AVFormatContext* format, const std::string& path, bool remoteAllowed,
                                  const std::function<bool()>& cancelled = {}) {
    LyricsData d;
    std::string text;
    if (readEmbeddedLyrics(format, text)) d = lyricsFromText(text);
    if (!d.available && !path.empty() && !mediaPathPrivate(path)) {
        const bool remote = isRemotePath(path);
        if (!remote || remoteAllowed) {
            const std::string lrc = sidecarLrcPath(path, cancelled);
            if (!lrc.empty()) {
                std::string body;
                if (readSmallTextFile(lrc, body, 256 * 1024, cancelled)) d = lyricsFromText(body);
            }
        }
    }
    return d;
}

// Gapless: a path prepareNext never opens ahead (it keeps the normal open, with its own rules).
static bool refusedForGapless(const std::string& path) {
    if (path.empty()) return true;
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) return true;  // Plex, web: cold path
    if (vaultcrypto::hasExtension(path) || log::is_private_path(path)) return true;
    if (isRemotePath(path)) return SmbCredentialsManager::isVaultShareUri(path);
    return path[0] != '/';
}

// The gapless worker's job: opens `s.path` up to a ready audio decoder, its card, tags and the rest.
// Never logs names. Ends with s.state Ready, Failed or Declined.
static void prepareAudioSource(AudioSource& s, const NextTrackOptions& opts) {
    using NS = MediaEngine::NextState;
    const auto t0 = std::chrono::steady_clock::now();
    auto finish = [&](NS st, const char* why) {
        if (st != NS::Ready || s.abort.load()) {
            if (st == NS::Ready) st = NS::Failed;
            PIXELVR_LOG_INFO("MediaEngine: next track not prepared (%s)", s.abort.load() ? "cancelled" : why);
        }
        s.state.store(st);
    };
    if (s.abort.load()) return finish(NS::Failed, "cancelled");
    if (vaultcrypto::isEncrypted(s.path)) return finish(NS::Declined, "private");
    s.format = avformat_alloc_context();
    if (s.format == nullptr) return finish(NS::Failed, "no memory");
    s.format->interrupt_callback.callback = &audioSourceInterrupt;
    s.format->interrupt_callback.opaque = s.ioAbort.get();
    if (isRemotePath(s.path)) {
        // Counted for netplay from before the open, as open() does, so tag probes and thumbnails give way.
        netplay::streamOpened();
        std::string err;
        std::unique_ptr<RemoteFile> remote;
        {
            netplay::Waiting w;
            remote = openRemoteMedia(s.path, err, false, [&s] { return s.abort.load(); });
        }
        if (!remote) {
            netplay::streamClosed();
            return finish(NS::Failed, "the share could not be opened");
        }
        s.reader->start(std::move(remote), /*alreadyCounted=*/true);
        s.network = true;
        if (s.abort.load()) s.reader->abort();  // (a cancel before start() was undone by it)
        constexpr int kBuf = 1 << 16;
        auto* buffer = static_cast<unsigned char*>(av_malloc(kBuf));
        s.avio = buffer != nullptr
                     ? avio_alloc_context(buffer, kBuf, 0, s.reader.get(), &remote_read, nullptr, &remote_seek)
                     : nullptr;
        if (s.avio == nullptr) {
            av_free(buffer);
            return finish(NS::Failed, "no memory");
        }
        s.format->pb = s.avio;
        s.format->flags |= AVFMT_FLAG_CUSTOM_IO;
    }
    if (avformat_open_input(&s.format, s.path.c_str(), nullptr, nullptr) < 0) {
        return finish(NS::Failed, "cannot open");  // (avformat_open_input freed the context)
    }
    s.format->flags |= AVFMT_FLAG_DISCARD_CORRUPT;
    if (s.abort.load() || avformat_find_stream_info(s.format, nullptr) < 0) return finish(NS::Failed, "no stream info");
    if (findVideoStream(s.format) >= 0) return finish(NS::Declined, "a video");
    const AVCodec* dec = nullptr;
    s.stream = av_find_best_stream(s.format, AVMEDIA_TYPE_AUDIO, -1, -1, &dec, 0);
    if (s.stream < 0 || dec == nullptr) return finish(NS::Failed, "no audio");
    AVStream* as = s.format->streams[s.stream];
    s.codec = avcodec_alloc_context3(dec);
    if (s.codec == nullptr || avcodec_parameters_to_context(s.codec, as->codecpar) < 0 ||
        avcodec_open2(s.codec, dec, nullptr) < 0) {
        return finish(NS::Failed, "no decoder");
    }
    if (s.codec->sample_rate <= 0 || s.codec->ch_layout.nb_channels <= 0) return finish(NS::Failed, "no format");
    s.tb = as->time_base;
    s.duration = s.format->duration > 0 ? s.format->duration / static_cast<double>(AV_TIME_BASE) : 0.0;
    if (s.network) s.reader->setLength(s.duration);
    s.formatStart = s.format->start_time != AV_NOPTS_VALUE ? static_cast<double>(s.format->start_time) / AV_TIME_BASE : 0.0;
    if (opts.maxDurationSec > 0.0 && (s.duration <= 0.0 || s.duration >= opts.maxDurationSec)) {
        return finish(NS::Declined, "long or of unknown length");
    }
    // (A track with a clock of its own would need it translated in the middle of a change: opened plainly.)
    if (fileClockStart(s.format) > 0.0) return finish(NS::Declined, "a clock of its own");
    if (s.abort.load()) return finish(NS::Failed, "cancelled");
    s.cardHasCover = buildAudioCard(s.format, s.card, s.tags, s.path, /*allowRemoteFallback=*/false, {}, &s.cover);
    s.audioFormatLine = formatAudioStreamLine(audioStreamFormatFromCodecpar(as->codecpar));
    s.lyrics = loadTrackLyrics(s.format, s.path, /*remoteAllowed=*/false);
    s.codecName = std::string(dec->name) + " (audio)";
    for (unsigned ci = 0; ci < s.format->nb_chapters; ++ci) {
        const AVChapter* chp = s.format->chapters[ci];
        Chapter c;
        c.start = std::max(0.0, static_cast<double>(chp->start) * av_q2d(chp->time_base));
        if (const AVDictionaryEntry* t = av_dict_get(chp->metadata, "title", nullptr, 0)) c.title = t->value;
        if (c.title.empty()) c.title = "Chapter " + std::to_string(ci + 1);
        s.chapters.push_back(std::move(c));
    }
    std::sort(s.chapters.begin(), s.chapters.end(), [](const Chapter& a, const Chapter& b) { return a.start < b.start; });
    for (unsigned si = 0; si < s.format->nb_streams; ++si) {
        const AVCodecParameters* cp = s.format->streams[si]->codecpar;
        if (cp->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        std::string lang;
        if (AVDictionaryEntry* e = av_dict_get(s.format->streams[si]->metadata, "language", nullptr, 0)) lang = e->value;
        const AVCodec* dc = avcodec_find_decoder(cp->codec_id);
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s %dch%s%s", dc ? dc->name : "?", cp->ch_layout.nb_channels,
                      lang.empty() ? "" : " ", lang.c_str());
        s.audioStreamList.push_back({static_cast<int>(si), buf, lang});
    }
    if (opts.fingerprint) s.fingerprint = opts.fingerprint(s.path);
    PIXELVR_LOG_INFO("MediaEngine: next track ready in %d ms (%.1f s%s)",
                     static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - t0).count()),
                     s.duration, s.network ? ", share" : "");
    finish(NS::Ready, "");
}

bool MediaEngine::open(const std::string& path, bool startPaused) {
    close();
    if (impl_->openAborted.load(std::memory_order_acquire)) {
        impl_->setLastError("cancelled");
        return false;
    }
    impl_->setLastError("the file could not be opened");
    impl_->httpSource = false;
    impl_->readRetries = 0;
    impl_->decoderFailed.store(false);
    impl_->reducedBuffers = false;
    impl_->hwTrips = 0;
    impl_->swFallbackAllowed = false;
    impl_->errorFallback.startOpen();
    impl_->hwBanKey = path;
    impl_->highBitDepth = false;

    const bool encrypted = vaultcrypto::isEncrypted(path);
    // What the log calls this file: nothing for a file in the vault (encrypted, or a plain download
    // still in its folder) or on a vault share. (The log filter hides those paths as well.)
    // Any other path only with detailed logs.
    const std::string shownPath = log::shown(
        (encrypted || log::is_private_path(path) || (isRemotePath(path) && SmbCredentialsManager::isVaultShareUri(path)))
            ? std::string("(private)")
            : path);
    const char* const shown = shownPath.c_str();

    if (encrypted) {
        // Encrypted vault file: decrypted while reading (needs the vault unlocked).
        if (!openVaultFormat(path, impl_->format, impl_->vaultIo)) {
            impl_->setLastError(vaultcrypto::hasKey() ? "the vault file could not be read" : "the vault is locked");
            close();
            return false;
        }
    } else if (isRemotePath(path)) {
        std::string err;
        // The stream counts for netplay from before the open (a connect, a login, the first reads), so a
        // thumbnail being made gives way at its next read instead of taking turns with this open for the
        // SMB lock and the link. Handed over to the read-ahead below (counted once), or closed on failure.
        netplay::streamOpened();
        std::unique_ptr<RemoteFile> remote;
        {
            netplay::Waiting w;
            remote = openRemoteMedia(path, err);
        }
        if (!remote) {
            netplay::streamClosed();
            impl_->setLastError(err);
            // (The reason first: for a vault share the rest of the line after the address is hidden.)
            // (The error text can name the server bare, which the log's net does not catch.)
            PIXELVR_LOG_ERROR("MediaEngine: cannot open (%s): %s", log::shown(err).c_str(), shown);
            return false;
        }
        if (impl_->openAborted.load(std::memory_order_acquire)) {
            netplay::streamClosed();
            impl_->setLastError("cancelled");
            return false;
        }
        impl_->remoteReader->start(std::move(remote), /*alreadyCounted=*/true, /*video=*/!isAudioFile(path));
        impl_->networkSource.store(true);
        if (impl_->openAborted.load(std::memory_order_acquire)) {
            impl_->abortReader();
            close();
            impl_->setLastError("cancelled");
            return false;
        }

        constexpr int kBuf = 1 << 16;  // 64 KiB AVIO buffer (ring is separate)
        auto* buffer = static_cast<unsigned char*>(av_malloc(kBuf));
        impl_->avio = (buffer != nullptr)
                          ? avio_alloc_context(buffer, kBuf, 0, impl_->remoteReader.get(),
                                               &remote_read, nullptr, &remote_seek)
                          : nullptr;
        if (impl_->avio == nullptr) {
            av_free(buffer);
            close();
            PIXELVR_LOG_ERROR("MediaEngine: network AVIO alloc failed");
            return false;
        }
        impl_->format = avformat_alloc_context();
        if (impl_->format == nullptr) {
            close();
            return false;
        }
        impl_->format->interrupt_callback.callback = &Impl::engineInterrupt;
        impl_->format->interrupt_callback.opaque = impl_.get();
        impl_->format->pb = impl_->avio;
        impl_->format->flags |= AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&impl_->format, path.c_str(), nullptr, nullptr) < 0) {
            if (impl_->openAborted.load(std::memory_order_acquire)) impl_->setLastError("cancelled");
            PIXELVR_LOG_ERROR("MediaEngine: cannot open network stream %s", shown);
            close();
            return false;
        }
    } else {
    AVDictionary* httpOpts = nullptr;
    impl_->httpSource = path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0;
    if (impl_->httpSource) {
        // Servers and NATs drop long transfers (Plex: every 10-60 s); resume
        // from the current offset instead of ending the stream.
        // (Not reconnect_at_eof: at the file's real end it reconnected twice with 0+1+3 s waits, so an
        // episode "ended" ~15 s late. A drop mid-file is "stream ends prematurely" (EIO) and is
        // covered by reconnect while the offset is below the known file size.)
        av_dict_set(&httpOpts, "reconnect", "1", 0);
        av_dict_set(&httpOpts, "reconnect_streamed", "1", 0);
        av_dict_set(&httpOpts, "reconnect_on_network_error", "1", 0);
        av_dict_set(&httpOpts, "reconnect_on_http_error", "4xx,5xx", 0);
        av_dict_set(&httpOpts, "reconnect_delay_max", "5", 0);
        av_dict_set(&httpOpts, "multiple_requests", "1", 0);
    }
    impl_->format = avformat_alloc_context();
    if (impl_->format == nullptr) {
        av_dict_free(&httpOpts);
        return false;
    }
    impl_->format->interrupt_callback.callback = &Impl::engineInterrupt;
    impl_->format->interrupt_callback.opaque = impl_.get();
    const int openRc = avformat_open_input(&impl_->format, path.c_str(), nullptr, &httpOpts);
    av_dict_free(&httpOpts);
    if (openRc < 0) {
        if (impl_->openAborted.load(std::memory_order_acquire)) impl_->setLastError("cancelled");
        char why[128] = "";
        av_strerror(openRc, why, sizeof(why));
        PIXELVR_LOG_ERROR("MediaEngine: cannot open (%s): %s", why, shown);
        return false;
    }
    }
    // Packets the demuxer knows are damaged (a cut-off file, a broken transport stream) never reach
    // the decoder: the hardware decoder's firmware does not take them well.
    impl_->format->flags |= AVFMT_FLAG_DISCARD_CORRUPT;
    if (impl_->openAborted.load(std::memory_order_acquire) ||
        avformat_find_stream_info(impl_->format, nullptr) < 0) {
        impl_->setLastError(impl_->openAborted.load(std::memory_order_acquire)
                               ? "cancelled"
                               : "unknown or damaged file format");
        PIXELVR_LOG_ERROR("MediaEngine: no stream info in %s", shown);
        close();
        return false;
    }

    impl_->fileStart.store(fileClockStart(impl_->format));
    if (impl_->fileStart.load() > 0.0) {
        PIXELVR_LOG_INFO("MediaEngine: the file's own clock starts at %.3f s: times count from its first picture", impl_->fileStart.load());
    }
    impl_->chapters.clear();
    for (unsigned ci = 0; ci < impl_->format->nb_chapters; ++ci) {
        const AVChapter* ch = impl_->format->chapters[ci];
        Chapter c;
        c.start = std::max(0.0, impl_->fromFileClock(static_cast<double>(ch->start) * av_q2d(ch->time_base)));
        if (const AVDictionaryEntry* t = av_dict_get(ch->metadata, "title", nullptr, 0)) c.title = t->value;
        // Many rips carry chapter marks without real names: empty, or the
        // chapter's own timecode ("00:33:20.415"), or just digits. Number those.
        const bool placeholder = std::all_of(c.title.begin(), c.title.end(), [](unsigned char ch2) {
            return std::isdigit(ch2) || ch2 == ':' || ch2 == '.' || ch2 == ',' || ch2 == ' ';
        });
        if (placeholder) c.title = "Chapter " + std::to_string(ci + 1);
        impl_->chapters.push_back(std::move(c));
    }
    std::sort(impl_->chapters.begin(), impl_->chapters.end(),
              [](const Chapter& a, const Chapter& b) { return a.start < b.start; });

    // Enumerate selectable video/audio tracks (with language metadata) so the UI
    // can offer track + language selection.
    impl_->videoStreamList.clear();
    impl_->audioStreamList.clear();
    impl_->subtitleStreamList.clear();
    impl_->subtitleFiles.clear();
    impl_->subtitleData.clear();
    impl_->subtitleStream.store(-1);
    impl_->sourcePath = path;
    {
        std::lock_guard<std::mutex> lock(impl_->subMutex);
        impl_->subCues.clear();
        impl_->subFileCues.clear();
    }
    for (unsigned si = 0; si < impl_->format->nb_streams; ++si) {
        AVStream* s = impl_->format->streams[si];
        const AVCodecParameters* cp = s->codecpar;
        std::string lang;
        if (AVDictionaryEntry* e =
                av_dict_get(s->metadata, "language", nullptr, 0)) {
            lang = e->value;
        }
        const AVCodec* dc = avcodec_find_decoder(cp->codec_id);
        char buf[160];
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO && (impl_->format->streams[si]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            continue;  // embedded cover art: not a track to choose
        }
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO) {
            std::snprintf(buf, sizeof(buf), "%s %dx%d%s%s", dc ? dc->name : "?",
                          cp->width, cp->height, lang.empty() ? "" : " ",
                          lang.c_str());
            impl_->videoStreamList.push_back({static_cast<int>(si), buf, lang});
        } else if (cp->codec_type == AVMEDIA_TYPE_AUDIO) {
            std::snprintf(buf, sizeof(buf), "%s %dch%s%s", dc ? dc->name : "?",
                          cp->ch_layout.nb_channels, lang.empty() ? "" : " ",
                          lang.c_str());
            impl_->audioStreamList.push_back({static_cast<int>(si), buf, lang});
        } else if (cp->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            const AVCodecDescriptor* desc = avcodec_descriptor_get(cp->codec_id);
            // Text and picture formats alike, as long as FFmpeg can decode them.
            const bool text = desc != nullptr && dc != nullptr &&
                              (desc->props & (AV_CODEC_PROP_TEXT_SUB | AV_CODEC_PROP_BITMAP_SUB)) != 0;
            std::string title;
            if (AVDictionaryEntry* e = av_dict_get(s->metadata, "title", nullptr, 0)) title = e->value;
            std::string label = title.empty() ? std::string(desc ? desc->name : "subtitle") : title;
            if (s->disposition & AV_DISPOSITION_FORCED) label += " (forced: foreign-language parts only)";
            if (!text) label += " (format not supported)";
            // What it is for: the container's flags first; many files only say it in the track's name.
            std::string lowTitle = title;
            for (char& ch : lowTitle) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            auto named = [&](const char* word) { return lowTitle.find(word) != std::string::npos; };
            int flags = 0;
            if ((s->disposition & AV_DISPOSITION_FORCED) || named("forced") || named("erzwungen")) flags |= StreamInfo::kForced;
            if ((s->disposition & AV_DISPOSITION_HEARING_IMPAIRED) || named("sdh") || named("hearing") || named("geh\xC3\xB6rlos")) {
                flags |= StreamInfo::kHearingImpaired;
            }
            if ((s->disposition & AV_DISPOSITION_COMMENT) || named("comment") || named("kommentar")) flags |= StreamInfo::kCommentary;
            // Matroska files usually say how many lines a track has. Fewer than one a minute is a
            // track for the foreign-language parts only, even when nothing marks it as "forced".
            int entries = -1;
            for (const char* key : {"NUMBER_OF_FRAMES", "NUMBER_OF_FRAMES-eng"}) {
                if (AVDictionaryEntry* e = av_dict_get(s->metadata, key, nullptr, 0)) entries = std::atoi(e->value);
                if (entries >= 0) break;
            }
            const double minutes = impl_->format->duration > 0 ? impl_->format->duration / (60.0 * AV_TIME_BASE) : 0.0;
            if (entries >= 0 && minutes > 10.0 && entries < minutes) flags |= StreamInfo::kForced;
            impl_->subtitleStreamList.push_back({static_cast<int>(si), label, lang, text, flags, title, entries});
        }
    }
    // Subtitle files next to a local, unencrypted video: "Movie.srt", "Movie.en.ass", "Movie.forced.de.sup",
    // "Movie.idx" (+ its .sub).
    if (!path.empty() && path[0] == '/' && !encrypted) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path video(path);
        const std::string base = video.stem().string();
        std::vector<std::string> found;
        for (const auto& e : fs::directory_iterator(video.parent_path(), ec)) {
            std::error_code e2;
            if (!e.is_regular_file(e2)) continue;
            const std::string name = e.path().filename().string();
            std::string ext = e.path().extension().string();
            for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            const bool subExt = ext == ".srt" || ext == ".ass" || ext == ".ssa" || ext == ".vtt" || ext == ".sup" ||
                                ext == ".idx";
            if (!subExt || name.size() <= base.size() + 3 || name.compare(0, base.size(), base) != 0 ||
                name[base.size()] != '.') {
                continue;
            }
            found.push_back(e.path().string());
        }
        std::sort(found.begin(), found.end());
        for (const std::string& f : found) {
            if (impl_->subtitleFiles.size() >= 8) break;
            // What stands between the video's name and ".srt" ("en", "forced.de"), else just "file".
            const std::string name = fs::path(f).filename().string();
            std::string tag = name.substr(base.size(), name.size() - base.size() - fs::path(f).extension().string().size());
            if (!tag.empty() && tag[0] == '.') tag = tag.substr(1);
            const std::string lang = (tag.size() == 2 || tag.size() == 3) ? tag : std::string();
            std::string lowTag = tag;
            for (char& ch : lowTag) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            int flags = StreamInfo::kFromFile;
            if (lowTag.find("forced") != std::string::npos) flags |= StreamInfo::kForced;
            // "hi" alone is Hindi; it means hearing-impaired only after a language ("en.hi", "en.hi.forced").
            const bool hiPart = lowTag.find(".hi.") != std::string::npos ||
                                (lowTag.size() > 3 && lowTag.compare(lowTag.size() - 3, 3, ".hi") == 0);
            if (lowTag.find("sdh") != std::string::npos || hiPart) flags |= StreamInfo::kHearingImpaired;
            impl_->subtitleStreamList.push_back({kExternalSubtitleBase + static_cast<int>(impl_->subtitleFiles.size()),
                                                 tag.empty() || !lang.empty() ? "File next to the video" : "File: " + tag, lang, true,
                                                 flags, name});
            impl_->subtitleFiles.push_back(f);
        }
    }

    const int wantVideo =
        (impl_->preferredVideoStream >= 0) ? impl_->preferredVideoStream : -1;
    if (wantVideo >= 0 && wantVideo < static_cast<int>(impl_->format->nb_streams) &&
        impl_->format->streams[wantVideo]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        impl_->videoStream = wantVideo;
    } else {
        impl_->videoStream = findVideoStream(impl_->format);  // cover art is not video
    }
    impl_->audioOnly = false;
    if (impl_->videoStream < 0) {
        if (av_find_best_stream(impl_->format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) < 0) {
            impl_->setLastError("no video or audio in the file");
            PIXELVR_LOG_ERROR("MediaEngine: no video or audio stream in %s", shown);
            close();
            return false;
        }
        // Audio file: the screen shows its cover art (or a placeholder) as a
        // single NV12 frame; playback runs on the audio clock.
        impl_->audioOnly = true;
        VideoFrame& card = impl_->card;
        // Owner 2026-12-20: on a share, the folder cover and the sidecar .lrc load right here, just
        // before the track starts (a short delay is fine). Nothing plays on this engine yet and its own
        // stream is idle; only when no OTHER network stream is open (an SMB connect would make that
        // stream's reads wait for the SMB lock), and bounded to ~2.5 s (checked between steps). What is
        // still missing then goes to the late-extras worker as before. Never for private / vault paths.
        const bool shareNow = isRemotePath(path) && !mediaPathPrivate(path) && netplay::openStreams() <= 1;
        Impl* const im = impl_.get();
        const auto extrasDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
        const std::function<bool()> extrasCancelled = [im, extrasDeadline] {
            return im->openAborted.load(std::memory_order_acquire) ||
                   std::chrono::steady_clock::now() > extrasDeadline;
        };
        CoverPic coverPic;
        const bool hasCover = buildAudioCard(impl_->format, card, impl_->tags, path,
                                             /*allowRemoteFallback=*/shareNow, extrasCancelled, &coverPic);
        impl_->cardHasCover = hasCover;
        // MU1 stage 6: lyrics of the opened track (embedded tags, a sidecar .lrc; on a share see above).
        LyricsData trackLyrics = loadTrackLyrics(impl_->format, path, /*remoteAllowed=*/shareNow, extrasCancelled);
        const bool hasLyrics = trackLyrics.available;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->lyrics = std::move(trackLyrics);
            impl_->lyricsSerial.fetch_add(1);
        }
        if (isRemotePath(path) && !mediaPathPrivate(path)) {
            impl_->postLateExtras(path, /*needCover=*/!hasCover, /*needLyrics=*/!hasLyrics);
        }
        const int kCardW = card.width, kCardH = card.height;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            card.serial = ++impl_->serial;
            impl_->cardPending = true;
            impl_->setCoverPicLocked(std::move(coverPic));
        }
        impl_->width = kCardW;
        impl_->height = kCardH;
        impl_->frameRate = 0.0;
        impl_->videoStartTime = 0.0;
        impl_->duration = (impl_->format->duration > 0)
                              ? impl_->format->duration / static_cast<double>(AV_TIME_BASE)
                              : 0.0;
        if (impl_->networkSource.load()) impl_->remoteReader->setLength(impl_->duration);
        impl_->decodedCount.store(0);
        PIXELVR_LOG_INFO("MediaEngine: %s  audio only  %.1fs  cover=%s", shown, impl_->duration,
                         hasCover ? "yes" : "none");
    }

    if (!impl_->audioOnly) {
        AVStream* stream = impl_->format->streams[impl_->videoStream];
        impl_->formatHint = formatFromMetadata(stream);
        impl_->timeBase = stream->time_base;
        impl_->frameRate = av_q2d(av_guess_frame_rate(impl_->format, stream, nullptr));
        impl_->videoStartTime = stream->start_time != AV_NOPTS_VALUE ? stream->start_time * av_q2d(stream->time_base) : 0.0;
        PIXELVR_LOG_INFO("MediaEngine: source frame rate %.3f fps", impl_->frameRate);
        // The scans below read the first packets, then go back to the start. A transport stream (.ts, .m2ts)
        // is searched by decoding time, which lies before the first picture's time when there are B-frames:
        // going back to the start time alone would land after the first keyframe, and the picture would be
        // broken until the next one.
        const auto noteDts = [](const AVPacket& pk, int64_t& first) {
            if (pk.dts != AV_NOPTS_VALUE && (first == AV_NOPTS_VALUE || pk.dts < first)) first = pk.dts;
        };
        const auto backToStart = [&](int64_t firstDts) {
            int64_t back = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
            if (firstDts != AV_NOPTS_VALUE) back = std::min(back, firstDts);
            av_seek_frame(impl_->format, impl_->videoStream, back, AVSEEK_FLAG_BACKWARD);
        };
        {
            // FS3D: the Matroska StereoMode (block_lr / block_rl), FFmpeg's stereo side data, or the name.
            bool fs = false, rightFirst = false;
            if (const AVDictionaryEntry* sm = av_dict_get(stream->metadata, "stereo_mode", nullptr, 0)) {
                fs = std::strcmp(sm->value, "block_lr") == 0 || std::strcmp(sm->value, "block_rl") == 0;
                rightFirst = std::strcmp(sm->value, "block_rl") == 0;
            }
            for (int k = 0; k < stream->codecpar->nb_coded_side_data; ++k) {
                const AVPacketSideData& sd = stream->codecpar->coded_side_data[k];
                if (sd.type == AV_PKT_DATA_STEREO3D && sd.size >= static_cast<int>(sizeof(AVStereo3D))) {
                    const AVStereo3D* st = reinterpret_cast<const AVStereo3D*>(sd.data);
                    if (st->type == AV_STEREO3D_FRAMESEQUENCE) {
                        fs = true;
                        rightFirst = rightFirst || (st->flags & AV_STEREO3D_FLAG_INVERT) != 0;
                    }
                }
            }
            std::string lname = path;
            for (char& ch : lname) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (lname.find("fs3d") != std::string::npos || lname.find("frame sequential") != std::string::npos ||
                lname.find("frame-sequential") != std::string::npos || lname.find("framesequential") != std::string::npos) {
                fs = true;
            }
            // Only plausible with a doubled frame rate (both views: 47.952 / 48 / 50 / 59.94 / 60 ...).
            // Marked only inside the H.264 / H.265 stream (SEI 45, temporal interleaving): read the first
            // video packets, then go back to the start. Seekable sources only (local files, shares).
            const AVCodecID cid = stream->codecpar->codec_id;
            if (!fs && impl_->frameSeqMode != 0 && impl_->frameRate >= 40.0 &&
                (cid == AV_CODEC_ID_H264 || cid == AV_CODEC_ID_HEVC) && impl_->format->pb &&
                (impl_->format->pb->seekable & AVIO_SEEKABLE_NORMAL)) {
                const bool hevc = cid == AV_CODEC_ID_HEVC;
                const uint8_t* ex = stream->codecpar->extradata;
                const int exn = stream->codecpar->extradata_size;
                int lenSize = 0;  // avcC / hvcC: length-prefixed NALs; else Annex B
                if (ex && exn > 22 && ex[0] == 1) lenSize = hevc ? (ex[21] & 3) + 1 : (ex[4] & 3) + 1;
                else if (ex && exn > 5 && !hevc && ex[0] == 1) lenSize = (ex[4] & 3) + 1;
                AVPacket* pk = av_packet_alloc();
                int videoPackets = 0, found = -1;
                int64_t firstDts = AV_NOPTS_VALUE;
                bool rf = false;
                for (int k = 0; k < 120 && videoPackets < 12 && found < 0 && pk; ++k) {
                    if (av_read_frame(impl_->format, pk) < 0) break;
                    if (pk->stream_index == impl_->videoStream) {
                        ++videoPackets;
                        noteDts(*pk, firstDts);
                        found = fpsei::scanPacket(pk->data, static_cast<size_t>(pk->size), lenSize, hevc, rf);
                    }
                    av_packet_unref(pk);
                }
                av_packet_free(&pk);
                backToStart(firstDts);
                if (found == 1) {
                    fs = true;
                    rightFirst = rf;
                    PIXELVR_LOG_INFO("MediaEngine: frame-sequential 3D marked in the %s stream (SEI)", hevc ? "H.265" : "H.264");
                }
            }
            if (impl_->frameSeqMode == 0) fs = false;
            if (impl_->frameSeqMode == 1) fs = true;  // chosen by hand
            impl_->frameSeq = fs && impl_->frameRate >= 40.0;
            impl_->frameSeqRightFirst = rightFirst;
            impl_->frameSeqFps = impl_->frameRate;
            impl_->frameSeqStart = stream->start_time != AV_NOPTS_VALUE ? stream->start_time * av_q2d(stream->time_base) : 0.0;
            if (fs) {
                PIXELVR_LOG_INFO("MediaEngine: frame-sequential 3D%s (%s first, %.3f fps -> %.3f per eye)",
                                 impl_->frameSeq ? "" : " tagged, but the frame rate is too low: played as 2D",
                                 rightFirst ? "right" : "left", impl_->frameRate, impl_->frameRate / 2.0);
            }
        }
        // HDR to SDR (docs/HDR_TO_SDR.md section 6): the stream's tags at open. The peak metadata
        // of an x265 file sits in the frames' side data only, which the hardware decoder does not
        // deliver, so seekable HEVC that looks HDR-ish is scanned for the SEI messages (137 / 144:
        // the peak; 147: alternative transfer = HLG, which wins over a "BT.2020 10-bit" header).
        // SDR files tagged BT.709 never scan: they open as fast as today.
        impl_->streamHdr = hdrStreamTags(stream->codecpar, stream);
        impl_->hdrPeakFixed = false;
        impl_->hdrPeakSource = impl_->streamHdr.peak > 0 ? 1 : 0;
        impl_->dvNoBase = hdrDolbyVisionNoBase(stream);
        {
            const AVCodecParameters* hp = stream->codecpar;
            const AVPixFmtDescriptor* hd = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(hp->format));
            const bool tenBit = hd != nullptr && hd->comp[0].depth > 8;
            const AVColorTransferCharacteristic htrc = hp->color_trc;
            const bool untagged = htrc == AVCOL_TRC_UNSPECIFIED || htrc == AVCOL_TRC_RESERVED ||
                                  htrc == AVCOL_TRC_RESERVED0;
            const bool hdrish = htrc == AVCOL_TRC_SMPTE2084 || htrc == AVCOL_TRC_ARIB_STD_B67 ||
                                htrc == AVCOL_TRC_BT2020_10 || htrc == AVCOL_TRC_BT2020_12 ||
                                (untagged && tenBit);
            if (hp->codec_id == AV_CODEC_ID_HEVC && hdrish && impl_->format->pb &&
                (impl_->format->pb->seekable & AVIO_SEEKABLE_NORMAL)) {
                const uint8_t* ex = hp->extradata;
                const int exn = hp->extradata_size;
                int lenSize = 0;  // hvcC: length-prefixed NALs; else Annex B
                if (ex && exn > 22 && ex[0] == 1) lenSize = (ex[21] & 3) + 1;
                AVPacket* pk = av_packet_alloc();
                HdrSeiScan scan;
                int videoPackets = 0;
                int64_t firstDts = AV_NOPTS_VALUE;
                for (int k = 0; k < 120 && videoPackets < 12 && pk; ++k) {
                    if (av_read_frame(impl_->format, pk) < 0) break;
                    if (pk->stream_index == impl_->videoStream) {
                        ++videoPackets;
                        noteDts(*pk, firstDts);
                        hdrScanPacket(pk->data, static_cast<size_t>(pk->size), lenSize, scan);
                    }
                    av_packet_unref(pk);
                }
                av_packet_free(&pk);
                backToStart(firstDts);
                if (scan.hlg) hdrApplyHlgSei(impl_->streamHdr, hp);  // SEI 147 wins over the header
                if (impl_->streamHdr.peak == 0 && scan.peak() > 0) {
                    impl_->streamHdr.peak = scan.peak();
                    impl_->hdrPeakSource = 2;
                }
            }
        }
        if (impl_->dvNoBase) {
            impl_->streamHdr = HdrInfo{};  // not converted, whatever the other tags say
            impl_->hdrPeakSource = 0;
        }
        if (impl_->streamHdr.active() || impl_->dvNoBase) {
            // No names: for checking a file that looks wrong.
            PIXELVR_LOG_INFO("MediaEngine: video HDR: transfer %s, primaries %s, peak %d cd/m2 (%s)%s",
                             impl_->streamHdr.transfer == HdrInfo::Transfer::Pq ? "PQ"
                             : impl_->streamHdr.transfer == HdrInfo::Transfer::Hlg ? "HLG" : "none",
                             impl_->streamHdr.bt2020 ? "BT.2020" : "BT.709", impl_->streamHdr.peak,
                             impl_->hdrPeakSource == 1 ? "container"
                             : impl_->hdrPeakSource == 2 ? "SEI" : "default 1000",
                             impl_->dvNoBase ? ", Dolby Vision without a base layer: not converted" : "");
        }
        const AVCodecID codecId = stream->codecpar->codec_id;

        // Interlaced H.264 goes to the software decoder up to 1920x1088 (decoder_policy.hpp section 8):
        // read the sequence parameters now, before any decoder is opened.
        if (codecId == AV_CODEC_ID_H264) {
            h264sps::SpsInfo sps;
            bool found = h264sps::firstSpsInExtradata(stream->codecpar->extradata,
                                                      static_cast<size_t>(stream->codecpar->extradata_size), sps);
            if (!found) {
                const int lenSize = keyframe_feed::nalLengthSize(keyframe_feed::Codec::H264,
                                                                 stream->codecpar->extradata,
                                                                 static_cast<size_t>(stream->codecpar->extradata_size));
                if (lenSize >= 0) found = h264scan::inFirstPackets(impl_->format, impl_->videoStream, lenSize, sps);
            }
            if (found) {
                impl_->h264Interlaced = sps.interlace == h264sps::Interlace::Interlaced;
                impl_->h264CodedWidth = sps.codedWidth;
                impl_->h264CodedHeight = sps.codedHeight;
                if (impl_->h264Interlaced) {
                    PIXELVR_LOG_INFO("MediaEngine: H.264 sequence parameters: interlaced (%s), coded %dx%d",
                                     sps.mbAdaptiveFrameField ? "MBAFF" : "PAFF", sps.codedWidth, sps.codedHeight);
                }
            }
        }

        // The Iris V4L2-M2M hardware decoder takes H.264, HEVC, VP9 and AV1 in 4:2:0, 96..8192 pixels
        // each way. 8-bit goes to it for every codec; 10-bit (HEVC Main10, AV1 Main) only through the
        // zero-copy path (drm_prime: the dmabuf patch exports Q10C as P010 + UBWC, which the CPU copy
        // path cannot read). AV1 takes the hardware only through the bundled, patched FFmpeg with
        // drm_prime (its av1_v4l2m2m gives the driver's empty buffers for frames not shown back; a stock
        // build would show them) and not for frame-sequential 3D (paired on the CPU): dav1d otherwise.
        // The dmabuf patch picks the capture format from the stream's pixel format, so an unknown one,
        // 4:4:4 / 4:2:2, 12-bit and H.264 High 10 never try the hardware (they would only be refused).
        // Everything else is decoded in software, so the same build also runs on a desktop.
        // PIXELVR_FORCE_SW=1: software for everything; PIXELVR_AV1_SW=1: AV1 in dav1d;
        // PIXELVR_AV1_10BIT_SW=1: 10-bit AV1 in dav1d (8-bit AV1 stays on the hardware).
        const AVCodecParameters* par = stream->codecpar;
        const bool forceSoftware = std::getenv("PIXELVR_FORCE_SW") != nullptr;
        const bool drmPrime = std::getenv("PIXELVR_DRM_PRIME") != nullptr;
        const AVPixFmtDescriptor* srcDesc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(par->format));
        const int depth = srcDesc != nullptr ? srcDesc->comp[0].depth : 8;
        const bool highBitDepth = depth > 8;
        const bool yuv420 = srcDesc != nullptr && srcDesc->nb_components == 3 && srcDesc->log2_chroma_w == 1 &&
                            srcDesc->log2_chroma_h == 1 && (srcDesc->flags & AV_PIX_FMT_FLAG_RGB) == 0;
        // (VP9 profile 2, 10-bit, stays in software until it was tried on the hardware.)
        const bool profileOk =
            codecId == AV_CODEC_ID_AV1 ? (par->profile == AV_PROFILE_UNKNOWN || par->profile == AV_PROFILE_AV1_MAIN)
            : codecId == AV_CODEC_ID_VP9 ? (par->profile == AV_PROFILE_UNKNOWN || par->profile == AV_PROFILE_VP9_0)
                                         : true;
        const bool sizeOk = par->width >= 96 && par->width <= 8192 && par->height >= 96 && par->height <= 8192;
        const char* hwName = codecId == AV_CODEC_ID_H264   ? "h264_v4l2m2m"
                             : codecId == AV_CODEC_ID_HEVC ? "hevc_v4l2m2m"
                             : codecId == AV_CODEC_ID_VP9  ? "vp9_v4l2m2m"
                             : codecId == AV_CODEC_ID_AV1  ? "av1_v4l2m2m"
                                                           : nullptr;
        const bool av1Software = codecId == AV_CODEC_ID_AV1 && std::getenv("PIXELVR_AV1_SW") != nullptr;
        const AVCodec* hwDec =
            (hwName != nullptr && !forceSoftware && !av1Software) ? avcodec_find_decoder_by_name(hwName) : nullptr;
        const bool hwZeroCopy = drmPrime && !impl_->frameSeq && decoderHasDrmPrime(hwDec);
        const bool tenBitHw = codecId == AV_CODEC_ID_HEVC ||
                              (codecId == AV_CODEC_ID_AV1 && std::getenv("PIXELVR_AV1_10BIT_SW") == nullptr);
        const bool softwareBySize = impl_->softwareUpTo > 0 &&
                                    static_cast<long long>(par->width) * par->height <= impl_->softwareUpTo;
        // VP9 up to 1080p in software (the Iris VP9 session flags decode errors and jumps back); a file
        // whose hardware session already failed in this run stays in software.
        // PIXELVR_VP9_SW=1 / PIXELVR_VP9_HW=1 force it either way (decoder_policy.hpp).
        const decoder_policy::Vp9Switch vp9Switch = decoder_policy::vp9SwitchFromEnv();
        const bool vp9Software = codecId == AV_CODEC_ID_VP9 && decoder_policy::vp9InSoftware(par->width, par->height, vp9Switch);
        // Interlaced H.264 up to 1920x1088 in software (decoder_policy.hpp section 8): the sequence
        // parameters said so at open; the size is the stream's, else the coded size they gave.
        const int h264W = par->width > 0 ? par->width : impl_->h264CodedWidth;
        const int h264H = par->height > 0 ? par->height : impl_->h264CodedHeight;
        const bool h264InterlacedSw = codecId == AV_CODEC_ID_H264 &&
                                      decoder_policy::h264InterlacedInSoftware(impl_->h264Interlaced, h264W, h264H);
        const bool hwBanned = hwDec != nullptr && hwBanList().banned(path);
        const char* notHw = hwDec == nullptr                                  ? nullptr
                            : softwareBySize                                  ? "a slideshow clip"
                            : hwBanned                                        ? "it gave decode errors earlier in this session"
                            : vp9Software                                     ? (vp9Switch == decoder_policy::Vp9Switch::ForceSoftware
                                                                                     ? "VP9 in software (PIXELVR_VP9_SW)"
                                                                                     : "VP9 up to 1080p is decoded in software")
                            : h264InterlacedSw                                ? "interlaced: the hardware decoder is not made for it"
                            : !yuv420                                         ? "not 4:2:0"
                            : !profileOk                                      ? "profile"
                            : depth > 10                                      ? "more than 10 bits"
                            : !sizeOk                                         ? "size"
                            : codecId == AV_CODEC_ID_AV1 && !hwZeroCopy       ? "AV1 only with zero-copy output"
                            : highBitDepth && !hwZeroCopy                     ? "10-bit only with zero-copy output"
                            : highBitDepth && !tenBitHw                       ? "10-bit not for this codec"
                                                                              : nullptr;
        const bool hwEligible = hwDec != nullptr && notHw == nullptr;
        if (hwDec != nullptr && !hwEligible) {
            PIXELVR_LOG_INFO("MediaEngine: %s %d-bit %dx%d: software decoder (hardware: %s)", avcodec_get_name(codecId),
                             depth, par->width, par->height, notHw);
        } else if (av1Software && !forceSoftware) {
            PIXELVR_LOG_INFO("MediaEngine: AV1 in software (PIXELVR_AV1_SW)");
        }
        const AVCodec* decoder = hwEligible ? hwDec : nullptr;
        bool hardware = decoder != nullptr;
        if (decoder == nullptr) decoder = softwareDecoderFor(codecId);
        if (decoder == nullptr) {
            impl_->setLastError(std::string("no decoder for ") + avcodec_get_name(codecId) + " video");
            PIXELVR_LOG_ERROR("MediaEngine: no decoder for %s", shown);
            close();
            return false;
        }

        impl_->highBitDepth = highBitDepth;
        auto open_with = [&](const AVCodec* dec) -> bool {
            if (impl_->codec != nullptr) {
                avcodec_free_context(&impl_->codec);
            }
            impl_->codec = avcodec_alloc_context3(dec);
            if (impl_->codec == nullptr ||
                avcodec_parameters_to_context(impl_->codec, stream->codecpar) < 0) {
                return false;
            }
            impl_->codec->pkt_timebase = stream->time_base;
            impl_->codec->thread_count = softwareDecodeThreads();  // software: all cores but two
            impl_->codec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
            impl_->videoDecoder = dec;  // retained so the decode thread can reopen on seek
            const bool v4l2 = std::strstr(dec->name, "v4l2m2m") != nullptr;
            // (FS3D pairs two frames into one on the CPU, so it takes the NV12 copy path.)
            impl_->decoderDrm = drmPrime && v4l2 && !impl_->frameSeq;
            // Export decoder output as DMA-BUF (AV_PIX_FMT_DRM_PRIME) for zero-copy Vulkan import
            // (requires the dmabuf-patched libavcodec), with no more capture buffers than the Iris
            // firmware starts a session with (captureBufferRequest).
            impl_->chooseCaptureBuffers(stream->codecpar);
            if (v4l2) {
                av_opt_set_int(impl_->codec->priv_data, "num_output_buffers", 4, 0);
                limitDecoderWait(impl_->codec);
                if (impl_->captureBuffers > 0) {
                    av_opt_set_int(impl_->codec->priv_data, "num_capture_buffers", impl_->captureBuffers, 0);
                }
            }
            if (impl_->decoderDrm) {
                av_opt_set_int(impl_->codec->priv_data, "drm_prime", 1, 0);
                impl_->codec->apply_cropping = 0;
            }
            if (v4l2) {
                hwOpenGate().noteOpen(steadyNowMs());
                impl_->hwOpens.fetch_add(1, std::memory_order_relaxed);
            }
            if (avcodec_open2(impl_->codec, dec, nullptr) < 0) return false;
            if (v4l2) keepDecoderFdsFromChildren();
            return true;
        };

        {
            std::lock_guard<std::mutex> lock(impl_->statusMutex);
            impl_->hwBlockedBy.clear();
        }
        if (hardware) {
            // A minimum time between two hardware sessions (the driver has crashed the kernel when they
            // were opened and closed in quick succession). open() runs on a worker thread.
            // (Checked and noted in one step, once the time is up: an open cancelled while it waits books nothing.)
            if (const int64_t wait = hwOpenGate().waitMs(steadyNowMs()); wait > 0) {
                PIXELVR_LOG_INFO("MediaEngine: waiting %lld ms since the last hardware decoder session", static_cast<long long>(wait));
            }
            const int64_t overdueAt = steadyNowMs() + 2 * decoder_policy::kMinHardwareOpenGapMs;
            while (!impl_->openAborted.load(std::memory_order_acquire) &&
                   !hwOpenGate().tryReserve(steadyNowMs(), steadyNowMs() >= overdueAt)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (impl_->openAborted.load(std::memory_order_acquire) || !impl_->openClaim.claimDecoder()) {
                // Cancelled while waiting: no hardware session is opened just to be closed again.
                close();
                impl_->setLastError("cancelled");
                return false;
            }
        }
        bool opened = open_with(decoder);
        if (!opened && hardware && !impl_->openAborted.load(std::memory_order_acquire)) {
            // The previous session (ours or a just-closed browser page's) may
            // still be winding down in the driver; give it a moment before
            // settling for software, which can't keep up with 8K. The last two
            // tries ask for fewer capture buffers.
            for (int attempt = 0; attempt < 4 && !opened && !impl_->openAborted.load(std::memory_order_acquire); ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                if (impl_->openAborted.load(std::memory_order_acquire)) break;
                if (attempt >= 2) impl_->reducedBuffers = true;
                opened = open_with(decoder);
            }
            if (opened) PIXELVR_LOG_INFO("MediaEngine: hardware decoder opened on retry");
        }
        if (!opened) {
            if (hardware) {
                // Name whoever else has the decoder open: the driver refuses a
                // big session while another process (Steam's own web helper
                // after a store trailer, say) holds one.
                const std::string holders = decoderHolders();
                {
                    std::lock_guard<std::mutex> lock(impl_->statusMutex);
                    impl_->hwBlockedBy = holders;
                }
                PIXELVR_LOG_WARN("MediaEngine: hardware decoder failed, trying software%s%s",
                                 holders.empty() ? "" : " (decoder also open in: ",
                                 holders.empty() ? "" : (holders + ")").c_str());
                hardware = false;
                decoder = softwareDecoderFor(codecId);
                if (decoder == nullptr || !open_with(decoder)) {
                    impl_->setLastError(std::string("cannot decode ") + avcodec_get_name(codecId) + " video");
                    PIXELVR_LOG_ERROR("MediaEngine: failed to open decoder for %s",
                                      shown);
                    close();
                    return false;
                }
            } else {
                impl_->setLastError(std::string("cannot decode ") + avcodec_get_name(codecId) + " video");
                PIXELVR_LOG_ERROR("MediaEngine: failed to open decoder for %s",
                                  shown);
                close();
                return false;
            }
        }

        impl_->width = impl_->codec->width * (impl_->frameSeq ? 2 : 1);  // FS3D: delivered as full SBS
        impl_->height = impl_->codec->height;
        {
            // Non-square pixels (anamorphic DVDs, 1920x720 flagged as 16:9, ...): container value
            // first, else the codec's. Nonsense values (and 1 % off square) count as square.
            const AVRational sar =
                av_guess_sample_aspect_ratio(impl_->format, impl_->format->streams[impl_->videoStream], nullptr);
            impl_->pixelAspect = 1.0f;
            if (sar.num > 0 && sar.den > 0) {
                const float a = static_cast<float>(sar.num) / static_cast<float>(sar.den);
                if (a >= 0.25f && a <= 4.0f && std::fabs(a - 1.0f) > 0.01f) impl_->pixelAspect = a;
            }
            if (impl_->pixelAspect != 1.0f) {
                PIXELVR_LOG_INFO("MediaEngine: pixel aspect %d:%d, shown as %.3f:1", sar.num, sar.den,
                                 impl_->pixelAspect * static_cast<float>(impl_->width) /
                                     static_cast<float>(std::max(impl_->height, 1)));
            }
        }
        impl_->duration = (impl_->format->duration > 0)
                              ? impl_->format->duration / static_cast<double>(AV_TIME_BASE)
                              : 0.0;
        if (impl_->networkSource.load()) impl_->remoteReader->setLength(impl_->duration);

        PIXELVR_LOG_INFO("MediaEngine: %s  %dx%d  %.1fs  codec=%s (%s)", shown,
                         impl_->width, impl_->height, impl_->duration, decoder->name,
                         hardware ? "hardware" : "software");
        {
            std::lock_guard<std::mutex> lock(impl_->statusMutex);
            impl_->codecName = std::string(decoder->name) + (hardware ? " (hw)" : " (sw)");
        }
        // A hardware session that stops while playing may hand over to software where software keeps
        // up (up to 4K at 60 fps; 8-bit AV1 through dav1d up to about 8K30: softwareKeepsUp); above that
        // it would only stutter and take every core.
        impl_->swFallbackAllowed = hardware && softwareDecoderFor(codecId) != nullptr &&
                                   softwareKeepsUp(codecId, stream->codecpar->width, stream->codecpar->height,
                                                   impl_->frameRate, highBitDepth);
        impl_->decodedCount.store(0);
    }

#ifdef PIXELVR_HAVE_PULSE
    const AVCodec* adec = nullptr;
    int wantAudio = impl_->preferredAudioStream;
    if (wantAudio < 0 && !impl_->preferredLanguage.empty()) {
        for (const auto& si : impl_->audioStreamList) {
            if (si.language == impl_->preferredLanguage) {
                wantAudio = si.index;
                break;
            }
        }
    }
    if (wantAudio >= 0 && wantAudio < static_cast<int>(impl_->format->nb_streams) &&
        impl_->format->streams[wantAudio]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        impl_->audioStream = wantAudio;
        adec = avcodec_find_decoder(impl_->format->streams[wantAudio]->codecpar->codec_id);
    } else {
        impl_->audioStream = av_find_best_stream(impl_->format, AVMEDIA_TYPE_AUDIO,
                                                 wantAudio, -1, &adec, 0);
    }
    if (impl_->audioStream >= 0 && adec != nullptr) {
        AVStream* as = impl_->format->streams[impl_->audioStream];
        impl_->audioTimeBase = as->time_base;
        impl_->audioCodec = avcodec_alloc_context3(adec);
        if (impl_->audioCodec != nullptr &&
            avcodec_parameters_to_context(impl_->audioCodec, as->codecpar) >= 0 &&
            avcodec_open2(impl_->audioCodec, adec, nullptr) >= 0) {
            AVChannelLayout outLayout;
            av_channel_layout_default(&outLayout, MediaEngine::Impl::kOutChannels);
            if (swr_alloc_set_opts2(&impl_->swr, &outLayout, AV_SAMPLE_FMT_S16,
                                    MediaEngine::Impl::kOutSampleRate,
                                    &impl_->audioCodec->ch_layout,
                                    impl_->audioCodec->sample_fmt,
                                    impl_->audioCodec->sample_rate, 0, nullptr) == 0 &&
                swr_init(impl_->swr) >= 0) {
                av_channel_layout_copy(&impl_->swrInLayout, &impl_->audioCodec->ch_layout);
                impl_->swrInFormat = impl_->audioCodec->sample_fmt;
                impl_->swrInRate = impl_->audioCodec->sample_rate;
                pa_sample_spec spec;
                spec.format = PA_SAMPLE_S16LE;
                spec.rate = MediaEngine::Impl::kOutSampleRate;
                spec.channels = MediaEngine::Impl::kOutChannels;
                pa_buffer_attr ba;
                std::memset(&ba, 0xff, sizeof(ba));
                ba.tlength = static_cast<uint32_t>(pa_usec_to_bytes(60000, &spec));
                ba.minreq = static_cast<uint32_t>(pa_usec_to_bytes(20000, &spec));
                ba.prebuf = static_cast<uint32_t>(-1);
                ba.maxlength = static_cast<uint32_t>(-1);
                if (impl_->testSink) {
                    impl_->audioEnabled = true;  // (tests: the sound goes to the sink)
                } else {
                    impl_->pa =
                        pa_simple_new(nullptr, "PixelVRPlayer", PA_STREAM_PLAYBACK,
                                      nullptr, "video", &spec, nullptr, &ba, nullptr);
                    impl_->audioEnabled = (impl_->pa != nullptr);
                }
            }
            av_channel_layout_uninit(&outLayout);
        }
        if (impl_->audioOnly) {
            std::lock_guard<std::mutex> lock(impl_->statusMutex);
            impl_->codecName = std::string(adec->name) + " (audio)";
            // MU1 stage 6: the format line from the opened stream's codec parameters.
            impl_->audioFormatLine = formatAudioStreamLine(audioStreamFormatFromCodecpar(as->codecpar));
        }
        if (impl_->audioEnabled) {
            PIXELVR_LOG_INFO("MediaEngine: audio %d Hz stereo",
                             MediaEngine::Impl::kOutSampleRate);
        } else {
            PIXELVR_LOG_WARN("MediaEngine: audio unavailable, video-only playback");
        }
    }
#endif
    if (impl_->audioOnly && !impl_->audioEnabled) {
        // Nothing would pace playback: it would end at once (and a music queue
        // would race through the folder).
        impl_->setLastError("no audio output available");
        PIXELVR_LOG_ERROR("MediaEngine: audio file without audio output: %s", shown);
        close();
        return false;
    }

    if (impl_->openAborted.load(std::memory_order_acquire)) {
        close();
        impl_->setLastError("cancelled");
        return false;
    }

    impl_->setLastError(std::string());
    impl_->eof.store(false);
    impl_->paused.store(startPaused);
    impl_->scrubActive.store(false);
    impl_->shownPts.store(NAN);
    impl_->shownTicks = AV_NOPTS_VALUE;
    impl_->stepResumeTicks = AV_NOPTS_VALUE;
    impl_->hwStepMode.store(false);
    impl_->stepHwRefusalNow.store("no picture yet");
    impl_->stepStatsNow = {};
    impl_->stepCodec = impl_->videoStream >= 0 ? impl_->format->streams[impl_->videoStream]->codecpar->codec_id
                                              : AV_CODEC_ID_NONE;
    const char* demuxer = impl_->format->iformat->name;
    impl_->stepSupported = impl_->videoStream >= 0 && !impl_->audioOnly && impl_->format->pb &&
                           (impl_->format->pb->seekable & AVIO_SEEKABLE_NORMAL) &&
                           !std::strstr(demuxer, "hls") && !std::strstr(demuxer, "dash");
    // A fresh file starts at its beginning, with no seek carried over.
    impl_->seekTarget.store(-1.0);
    impl_->displayPos.store(-1.0);
    impl_->masterClock.store(0.0);
    impl_->seekSerial = 0;
    impl_->appliedSerial = 0;
    impl_->uncommitReq.store(false);
    impl_->srcDuration = impl_->duration;
    impl_->running.store(true);
    impl_->thread = std::thread([this] { impl_->decodeLoop(); });
#ifdef PIXELVR_HAVE_PULSE
    if (impl_->audioEnabled) {
        impl_->audioThread = std::thread([this] { impl_->audioThreadLoop(); });
    }
#endif
    return true;
}

void MediaEngine::close() {
    if (!impl_) {
        return;
    }
    impl_->running.store(false);
    impl_->closing.store(true);
    impl_->stopSubtitleCatchUp();
    {
        std::shared_ptr<SubtitleText> text;  // (let go of outside the lock: its worker is waited for)
        std::lock_guard<std::mutex> lock(impl_->subMutex);
        text.swap(impl_->subText);
        impl_->subMarks.clear();
        ++impl_->subGen;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->resetStepLocked();
        impl_->stepSupported = false;
        impl_->scrubActive.store(false);
        impl_->scrubPath.store(static_cast<int>(decoder_policy::ScrubPath::Undecided));
        impl_->scrubHwRefusalNow.store("no picture yet");
        impl_->hwScrubReq = {};
        impl_->stepHwRefusalNow.store("no picture yet");
        impl_->releaseReq.store(false);  // wake a decode thread in the seek handshake
        impl_->releaseCv.notify_all();
        impl_->queueCv.notify_all();     // wake a back-pressured decoder to exit
    }
#ifdef PIXELVR_HAVE_PULSE
    impl_->audioCv.notify_all();
    if (impl_->audioThread.joinable()) {
        impl_->audioThread.join();
    }
#endif
    impl_->abortReader();  // unblock a decode thread stalled in remote_read
    if (impl_->thread.joinable()) {
        impl_->thread.join();
    }
    impl_->teardown();
    impl_->closing.store(false);
    impl_->dropGapless();  // (a next track being prepared, or the old one after a change: freed on the worker)
    if (impl_->subCodec != nullptr) avcodec_free_context(&impl_->subCodec);  // (the decode thread is gone)
    impl_->subCodecStream = -1;
    impl_->subtitleData.clear();  // (a vault file's subtitles do not stay in memory)
    impl_->audioOnly = false;
    impl_->formatHint = {};
    impl_->chapters.clear();
    impl_->tags = {};
    impl_->streamHdr = {};
    impl_->hdrPeakFixed = false;
    impl_->hdrPeakSource = 0;
    impl_->dvNoBase = false;
    impl_->bumpExtrasGeneration();  // (a late share lookup in flight discards its result)
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->lyrics = {};
        impl_->lyricsSerial.fetch_add(1);
    }
    impl_->cardHasCover = false;
    {
        std::lock_guard<std::mutex> lock(impl_->statusMutex);
        impl_->audioFormatLine.clear();
    }
    impl_->cardPending = false;
    impl_->card = {};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->setCoverPicLocked({});
    }
    impl_->videoStream = -1;
    impl_->width = impl_->height = 0;
    impl_->pixelAspect = 1.0f;
    impl_->duration = 0.0;
    impl_->fileStart.store(0.0);
    impl_->eof.store(false);
    impl_->paused.store(false);
    impl_->decoderFailed.store(false);
}

bool MediaEngine::prepareNext(const std::string& path, const NextTrackOptions& opts) {
#ifdef PIXELVR_HAVE_PULSE
    if (!impl_ || !impl_->audioOnly || !impl_->audioEnabled || !impl_->running.load() || impl_->vaultIo ||
        impl_->httpSource || impl_->fileStart.load() > 0.0) {
        return false;  // (an http track ends with the normal open: trySwapToNext; so does one with a clock of its own)
    }
    if (refusedForGapless(path)) return false;
    auto src = std::make_shared<AudioSource>();
    src->path = path;
    std::shared_ptr<AudioSource> old;
    {
        std::lock_guard<std::mutex> lk(impl_->nextMutex);
        if (impl_->next && impl_->next->state.load() == NextState::Committed) return false;
        old = std::move(impl_->next);
        impl_->next = src;
    }
    impl_->dispose(std::move(old));  // (queued before the new job: the worker takes them in order)
    impl_->postJob([src, opts] { prepareAudioSource(*src, opts); });
    return true;
#else
    (void)path;
    (void)opts;
    return false;
#endif
}

void MediaEngine::cancelNext() {
    if (!impl_) return;
    std::shared_ptr<AudioSource> old;
    {
        std::lock_guard<std::mutex> lk(impl_->nextMutex);
        if (!impl_->next) return;
        if (impl_->next->state.load() == NextState::Committed) {
            // The decode thread undoes the change if none of it was played yet (uncommit), else
            // nothing changes and takeTrackChange follows.
            impl_->uncommitReq.store(true);
            impl_->queueCv.notify_all();
            return;
        }
        old = std::move(impl_->next);
    }
    impl_->dispose(std::move(old));
}

MediaEngine::NextState MediaEngine::nextState(std::string* path) const {
    if (!impl_) return NextState::None;
    std::lock_guard<std::mutex> lk(impl_->nextMutex);
    if (!impl_->next) {
        if (path != nullptr) path->clear();
        return NextState::None;
    }
    if (path != nullptr) *path = impl_->next->path;
    return impl_->next->state.load();
}

bool MediaEngine::takeTrackChange(TrackChange& out) {
    if (!impl_) return false;
    std::shared_ptr<AudioSource> src;
    bool hasLyrics = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        if (!impl_->announced || !impl_->announced->audible || impl_->announced->consumed) return false;
        // A seek asked for in the old track's time and not handled yet: the decode thread goes back
        // to the old track for it (swapBack), so the change is not taken now.
        if (impl_->seekTarget.load() >= 0.0) return false;
        src = std::move(impl_->announced);
        src->consumed = true;
        impl_->card = std::move(src->card);
        impl_->card.serial = ++impl_->serial;
        impl_->cardPending = true;
        impl_->cardHasCover = src->cardHasCover;
        impl_->setCoverPicLocked(std::move(src->cover));
        impl_->lyrics = std::move(src->lyrics);
        impl_->lyricsSerial.fetch_add(1);
        hasLyrics = impl_->lyrics.available;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->nextMutex);
        if (impl_->next == src) impl_->next.reset();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->statusMutex);
        impl_->codecName = std::move(src->codecName);
        impl_->audioFormatLine = std::move(src->audioFormatLine);
    }
    // (Only the app thread reads these, as after open().)
    impl_->tags = std::move(src->tags);
    impl_->duration = src->duration;
    impl_->chapters = std::move(src->chapters);
    impl_->audioStreamList = std::move(src->audioStreamList);
    // MU1 stage 6: the new current track invalidates late lookups of the old one; a share track
    // without a cover or lyrics gets its own late lookup once the network is idle.
    impl_->bumpExtrasGeneration();
    const bool needCover = !src->cardHasCover;
    const bool needLyrics = !hasLyrics;
    const bool remote = src->network;
    out.path = std::move(src->path);
    out.fingerprint = std::move(src->fingerprint);
    if (remote) impl_->postLateExtras(out.path, needCover, needLyrics);
    return true;  // (src holds no FFmpeg objects any more: the decode thread took them)
}

#ifdef PIXELVR_HAVE_PULSE
void MediaEngine::setAudioSinkForTest(std::function<void(const int16_t*, size_t)> sink) {
    if (impl_) impl_->testSink = std::move(sink);
}
#endif

int MediaEngine::width() const { return impl_->width; }
int MediaEngine::height() const { return impl_->height; }
float MediaEngine::pixelAspect() const { return impl_->pixelAspect; }
std::string MediaEngine::codecName() const {
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->codecName;
}
std::string MediaEngine::hardwareBlockedBy() const {
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->hwBlockedBy;
}

std::vector<MediaEngine::DecoderHolder> MediaEngine::decoderHolderList() {
    std::vector<DecoderHolder> out;
    std::error_code ec;
    const std::filesystem::path node = std::filesystem::canonical("/dev/video-dec0", ec);
    if (ec) return out;
    const pid_t self = getpid();
    for (const auto& proc : std::filesystem::directory_iterator("/proc", ec)) {
        const std::string name = proc.path().filename().string();
        if (name.empty() || !std::isdigit(static_cast<unsigned char>(name[0]))) continue;
        const pid_t pid = static_cast<pid_t>(std::atoi(name.c_str()));
        if (pid == self) continue;
        std::error_code fdEc;
        for (const auto& fd : std::filesystem::directory_iterator(proc.path() / "fd", fdEc)) {
            std::error_code linkEc;
            if (std::filesystem::read_symlink(fd.path(), linkEc) != node) continue;
            DecoderHolder h;
            h.pid = static_cast<int>(pid);
            if (std::ifstream in(proc.path() / "comm"); in) std::getline(in, h.comm);
            // A child of Steam's web helper (--type=gpu-process / zygote / utility), never the
            // main helper process itself (that one is Steam's whole window).
            if (h.comm == "steamwebhelper") {
                std::string cmd;
                if (std::ifstream in(proc.path() / "cmdline", std::ios::binary); in) {
                    std::getline(in, cmd, '\0');  // the program
                    std::string arg;
                    while (std::getline(in, arg, '\0')) {
                        if (arg.rfind("--type=", 0) == 0) {
                            h.steamHelper = true;
                            break;
                        }
                    }
                }
            }
            out.push_back(h);
            break;
        }
    }
    return out;
}

bool MediaEngine::freeDecoderFromSteam(int timeoutMs) {
    auto steamHolders = [] {
        std::vector<int> pids;
        for (const DecoderHolder& h : decoderHolderList()) {
            if (h.steamHelper) pids.push_back(h.pid);
        }
        return pids;
    };
    std::vector<int> pids = steamHolders();
    if (pids.empty()) return true;
    for (int pid : pids) {
        PIXELVR_LOG_INFO("Freeing the video decoder: ending Steam web helper process %d", pid);
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
    const auto start = std::chrono::steady_clock::now();
    bool killed = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        pids = steamHolders();
        if (pids.empty()) return true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (!killed && ms >= 1000) {
            for (int pid : pids) ::kill(static_cast<pid_t>(pid), SIGKILL);
            killed = true;
        }
        if (ms >= timeoutMs) break;
    }
    PIXELVR_LOG_WARN("Freeing the video decoder: a Steam web helper still holds it");
    return false;
}
uint64_t MediaEngine::decodedFrames() const {
    return impl_->decodedCount.load(std::memory_order_relaxed);
}
uint64_t MediaEngine::lateFrames() const { return impl_->lateCount.load(std::memory_order_relaxed); }
uint64_t MediaEngine::clockWaits() const { return impl_->clockWaitCount.load(std::memory_order_relaxed); }
double MediaEngine::duration() const { return impl_->duration; }
void MediaEngine::setFrameSequentialMode(int mode) { impl_->frameSeqMode = mode; }
void MediaEngine::setSoftwareDecodeUpTo(long long pixels) { impl_->softwareUpTo = pixels < 0 ? 0 : pixels; }
bool MediaEngine::frameSequential() const { return impl_ && impl_->frameSeq; }

double MediaEngine::frameRate() const {
    return impl_ ? (impl_->frameSeq ? impl_->frameRate / 2.0 : impl_->frameRate) : 0.0;  // FS3D: per eye
}
double MediaEngine::ownClockStart() const { return impl_ ? impl_->fileStart.load() : 0.0; }

double MediaEngine::videoStartTime() const { return impl_ ? impl_->fromFileClock(impl_->videoStartTime) : 0.0; }
bool MediaEngine::eof() const { return impl_->eof.load() && !impl_->stepResumePending(); }

void MediaEngine::setPaused(bool paused) {
    if (!impl_) return;
    double resumeAt = -1.0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->scrubActive.load()) {  // (held for the scrub: applied by endScrub)
            impl_->scrubWasPlaying.store(!paused);
            return;
        }
        if (impl_->paused.load() == paused) return;
        if (paused) {
            // (Play and Pause before the decode thread got to it: step mode goes on as if neither was pressed.)
            impl_->hwStepPlay.store(false);
        } else {
            if (impl_->hwStepMode.load()) {
                // The decode thread goes on from the shown picture on this session, or seeks to it (as after any
                // step) when the session stands elsewhere. A step still running, or answered and not shown yet,
                // is dropped.
                impl_->hwStepReq = {};
                impl_->hwStepWaiting.store(false);
                for (DrmVideoFrame& f : impl_->drmQueue) {
                    if (f.fd >= 0) ::close(f.fd);
                }
                impl_->drmQueue.clear();
                impl_->swQueue.clear();
                impl_->stepStatus = FrameStepStatus::Idle;
                impl_->stepDirection = 0;
                impl_->playClock.stopAt(std::max(0.0, impl_->shownPts.load()));
                impl_->eof.store(false);
                impl_->hwStepPlay.store(true);
            } else if (impl_->stepped) {
                resumeAt = std::max(0.0, impl_->shownPts.load());
                impl_->queueSeekLocked(resumeAt, impl_->shownTicks);
                impl_->eof.store(false);  // the old demux position no longer applies
            } else {
                impl_->resetStepLocked();
            }
        }
        impl_->paused.store(paused);
        if (paused) {
            impl_->playClock.freeze();
        } else if (resumeAt < 0.0 && !impl_->hwStepPlay.load() && impl_->seekTarget.load() < 0.0 &&
                   impl_->displayPos.load() < 0.0 && (impl_->primed || impl_->audioOnly)) {
            impl_->resumeClockLocked();  // (after a seek or a step its first picture starts the clock)
        }
    }
    impl_->queueCv.notify_all();
    if (resumeAt >= 0.0) impl_->refreshSeekSubtitles(resumeAt);
}

void MediaEngine::togglePause() {
    setPaused(!paused());
}

bool MediaEngine::stepForward() { return requestFrameStep(1); }
bool MediaEngine::stepBackward() { return requestFrameStep(-1); }

bool MediaEngine::requestFrameStep(int direction) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->running.load() || !impl_->paused.load() || !impl_->stepSupported || impl_->scrubActive.load() ||
        impl_->displayPos.load() >= 0.0) return false;
    if (impl_->stepStatus == FrameStepStatus::Busy) {
        // The other direction takes over from a step still running; more of the same waits for it.
        if (impl_->stepIsPreview || direction == impl_->stepDirection) return false;
        impl_->dropRunningStepLocked();
    }
    impl_->stepDirection = direction;
    if (impl_->shownTicks == AV_NOPTS_VALUE) {
        impl_->failStepLocked();
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    impl_->stepStatus = FrameStepStatus::Busy;
    impl_->stepDeadline = now + kFrameStepTimeout;
    if (!impl_->hwStepMode.load()) {
        // A pause's first step: where this pause steps (decoder_policy::stepHwRefusal; the decode thread keeps
        // stepHwRefusalNow current for what only it knows).
        const char* why = impl_->stepPathMode == 2                       ? "software forced"
                          : impl_->frameSeq                              ? "frame-sequential 3D"
                          : impl_->stepNeedsSoftware                     ? "this pause steps in software"
                          : stepHwBanList().banned(impl_->hwBanKey)      ? "hardware steps failed for this file"
                          : !impl_->primed                               ? "no picture yet"
                          : impl_->seekTarget.load() >= 0.0              ? "a seek is pending"
                                                                         : impl_->stepHwRefusalNow.load();
        if (why == nullptr) {
            impl_->enterHwStepModeLocked();
        } else {
            impl_->stepStatsNow.hardware = false;
            impl_->stepStatsNow.why = why;
        }
    }
    if (impl_->hwStepMode.load()) {
        // The decode thread serves it on the session (serveHwStep); the answer comes through the queue.
        impl_->stepUsesSoftware.store(false);
        impl_->hwStepReq.direction = direction;
        impl_->hwStepReq.from = impl_->shownTicks;
        impl_->hwStepReq.pending = true;
        impl_->hwStepReq.inFlight = false;
        impl_->hwStepReq.id = ++impl_->hwStepSeq;
        impl_->hwStepReq.askedAt = now;
        impl_->hwStepWaiting.store(true);
        impl_->queueCv.notify_all();
        return true;
    }
    if (impl_->stepPathMode == 1) {  // (tests: hardware only)
        impl_->failStepLocked();
        return false;
    }
    const bool software = direction < 0 || impl_->stepNeedsSoftware;
    if (software) {
        if (!impl_->stepWorker) {
            const FrameStepWorker::Source source{impl_->sourcePath, impl_->videoStream, impl_->timeBase,
                impl_->stepCodec, impl_->frameSeq ? impl_->frameSeqFps : 0.0,
                impl_->frameSeqStart, impl_->frameSeqRightFirst};
            impl_->stepWorker = std::make_unique<FrameStepWorker>(source);
        }
        impl_->stepUsesSoftware.store(true);
        impl_->stepWorker->request(impl_->shownTicks, direction, impl_->stepDeadline);
    } else {
        impl_->stepUsesSoftware.store(false);
        impl_->queueCv.notify_all();
    }
    return true;
}

MediaEngine::FrameStepState MediaEngine::frameStepState() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // (A scrub preview is no step: the dock shows neither a busy step nor "can't step" for it.)
    return {impl_->running.load() && paused() && impl_->stepSupported,
            impl_->stepIsPreview ? FrameStepStatus::Idle : impl_->stepStatus, position(),
            impl_->stepIsPreview ? 0 : impl_->stepDirection,
            impl_->hwStepMode.load() ? impl_->stepHoldMs.load()
            : impl_->stepWorker      ? impl_->stepWorker->holdIntervalMs()
                                     : step_stock::kFastestStepMs};
}

bool MediaEngine::beginScrub() {
    if (!impl_) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->running.load() || !impl_->stepSupported || impl_->audioOnly) return false;
        if (impl_->scrubActive.load()) return true;
        if (impl_->stepStatus == FrameStepStatus::Busy && !impl_->stepIsPreview) impl_->resetStepLocked();
        impl_->endHwStepModeLocked();  // (the scrub owns the session now; its release seek reopens it)
        impl_->scrubStartPos = position();
        impl_->scrubWasPlaying.store(!impl_->paused.load());
        impl_->paused.store(true);  // (paused() still reports the state from before)
        impl_->scrubActive.store(true);
        ++impl_->scrubGesture;
        impl_->hwScrubReq = {};
        impl_->scrubStatsNow = {};
        // Where this gesture's previews are decoded (decoder_policy::scrubHwRefusal; the decode thread
        // keeps scrubHwRefusalNow current for what only it knows).
        const char* why = impl_->scrubPathMode == 2                       ? "software forced"
                          : impl_->frameSeq                               ? "frame-sequential 3D"
                          : scrubHwBanList().banned(impl_->hwBanKey)      ? "hardware previews failed for this file"
                          : !impl_->primed || impl_->shownTicks == AV_NOPTS_VALUE ? "no picture yet"
                          : impl_->seekTarget.load() >= 0.0 || impl_->displayPos.load() >= 0.0 ? "a seek is pending"
                                                                          : impl_->scrubHwRefusalNow.load();
        if (why == nullptr) {
            impl_->scrubPath.store(static_cast<int>(decoder_policy::ScrubPath::Hardware));
            impl_->scrubStatsNow.hardware = true;
            // The frames decoded ahead go back to the decoder now (their capture buffers); the picture
            // on the screen stays (the renderer holds it).
            impl_->clearQueues();
            impl_->primed = true;
            impl_->stepNeedsSoftware = false;
        } else {
            impl_->scrubPath.store(static_cast<int>(decoder_policy::ScrubPath::Software));
            impl_->scrubStatsNow.why = why;
        }
    }
    impl_->queueCv.notify_all();
    return true;
}

bool MediaEngine::scrubUsesHardware() const {
    return impl_ && impl_->scrubActive.load() &&
           impl_->scrubPath.load() == static_cast<int>(decoder_policy::ScrubPath::Hardware);
}

void MediaEngine::setScrubPathMode(int mode) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->scrubPathMode = std::clamp(mode, 0, 2);
}

bool MediaEngine::stepUsesHardware() const { return impl_ && impl_->hwStepMode.load(); }

void MediaEngine::setStepPathMode(int mode) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stepPathMode = std::clamp(mode, 0, 2);
}

void MediaEngine::forceStepHandOverForTest(bool on) {
    if (impl_) impl_->stepForceHandOver.store(on);
}

MediaEngine::StepStats MediaEngine::stepStats() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    StepStats out = impl_->stepStatsNow;
    if (impl_->stepWorker) {
        const FrameStepWorker::Stats s = impl_->stepWorker->stats();
        out.software = {s.hits, s.scans, s.refills, s.stock, s.stockPeak, s.stockPeakBytes};
    }
    return out;
}

void MediaEngine::setStepDecodeBudget(double pxPerSec) {
    if (impl_) impl_->stepBudget.store(std::isfinite(pxPerSec) && pxPerSec > 0.0 ? pxPerSec : 0.0);
}

uint32_t MediaEngine::decoderOpenCount() const { return impl_ ? impl_->hwOpens.load() : 0; }

MediaEngine::ScrubStats MediaEngine::scrubStats() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->scrubStatsNow;
}

bool MediaEngine::scrubbing() const { return impl_ && impl_->scrubActive.load(); }

bool MediaEngine::scrubPreview(double seconds, bool rest) {
    if (!impl_ || !std::isfinite(seconds)) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->scrubActive.load() || !impl_->running.load() || impl_->stepStatus == FrameStepStatus::Busy ||
        impl_->displayPos.load() >= 0.0) return false;
    if (impl_->duration > 0.0) seconds = std::min(seconds, impl_->duration);
    seconds = impl_->toFileClock(std::max(seconds, 0.0));
    const double tb = av_q2d(impl_->timeBase);
    if (!(tb > 0.0)) return false;
    const int64_t anchor = static_cast<int64_t>(std::llround(seconds / tb));
    const auto now = std::chrono::steady_clock::now();
    impl_->stepDirection = 0;
    impl_->stepIsPreview = true;
    impl_->stepStatus = FrameStepStatus::Busy;
    impl_->hwScrubReq.askedAt = now;
    impl_->hwScrubReq.anchor = anchor;
    impl_->hwScrubReq.rest = rest;
    if (impl_->scrubPath.load() == static_cast<int>(decoder_policy::ScrubPath::Hardware)) {
        // The decode thread feeds the keyframe to the session (serveHwScrub); its picture comes through the
        // dma-buf path like playback, and only that one: nothing else is left in the queue.
        impl_->stepUsesSoftware.store(false);
        impl_->stepDeadline = now + std::chrono::milliseconds(decoder_policy::kScrubHwReadMs + 1000);
        const bool wasPrimed = impl_->primed;
        impl_->clearQueues();
        impl_->primed = wasPrimed;
        impl_->hwScrubReq.gesture = impl_->scrubGesture;
        impl_->hwScrubReq.id = ++impl_->hwScrubSeq;
        impl_->hwScrubReq.pending = true;
        impl_->hwScrubReq.inFlight = false;
        impl_->hwScrubReq.sameReady = false;
        impl_->queueCv.notify_all();
        return true;
    }
    impl_->previewOnSoftwareLocked(anchor, rest);
    return true;
}

bool MediaEngine::scrubPreviewBusy() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stepIsPreview && impl_->stepStatus == FrameStepStatus::Busy;
}

bool MediaEngine::scrubPreviewFailed() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stepIsPreview && impl_->stepStatus == FrameStepStatus::Failed;
}

void MediaEngine::endScrub(double seconds) {
    if (!impl_) return;
    bool play = false;
    ScrubStats stats;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->scrubActive.load()) {
            impl_->scrubActive.store(false);
            play = impl_->scrubWasPlaying.load();
            if (seconds < 0.0) seconds = impl_->scrubStartPos;
            impl_->scrubPath.store(static_cast<int>(decoder_policy::ScrubPath::Undecided));
            impl_->hwScrubReq.pending = impl_->hwScrubReq.inFlight = false;
            stats = impl_->scrubStatsNow;
        } else if (seconds < 0.0) {
            return;  // (no scrub to undo)
        }
    }
    if (stats.previews + stats.same + stats.failed > 0) {
        // One line per gesture (codec-free: nothing about the file).
        PIXELVR_LOG_INFO("MediaEngine: live scrub on the %s: %d previews (%d same, %d failed), mean %.0f ms, max %.0f ms; "
                         "%d stale, %d pushes, %d handed to software%s%s",
                         stats.why.empty() ? "hardware session" : "software decoder", stats.previews, stats.same,
                         stats.failed, stats.previews > 0 ? stats.sumMs / stats.previews : 0.0, stats.maxMs, stats.stale,
                         stats.pushes, stats.handedOver, stats.why.empty() ? "" : " (", stats.why.empty() ? "" : (stats.why + ")").c_str());
    }
    seek(seconds);  // exact; drops a running preview and keeps the shown picture until the target is up
    if (play) setPaused(false);
}

void MediaEngine::setMuted(bool muted) {
    impl_->muted.store(muted);
}

void MediaEngine::setVolume(float volume) {
    if (impl_) impl_->volume.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
}

bool MediaEngine::audioOnly() const { return impl_ && impl_->audioOnly; }
FormatHint MediaEngine::formatHint() const { return impl_->formatHint; }
bool MediaEngine::dolbyVisionNoBaseLayer() const { return impl_->dvNoBase; }
HdrInfo MediaEngine::hdrTags() const { return impl_->streamHdr; }
const ChapterList& MediaEngine::chapters() const { return impl_->chapters; }
const AudioTags& MediaEngine::audioTags() const { return impl_->tags; }

std::string MediaEngine::audioFormatLine() const {
    std::lock_guard<std::mutex> lock(impl_->statusMutex);
    return impl_->audioFormatLine;
}

bool MediaEngine::takeLyrics(uint64_t& seen, LyricsData& out) {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->drainLateLyricsLocked();
    const uint64_t s = impl_->lyricsSerial.load(std::memory_order_acquire);
    if (s == seen) return false;
    seen = s;
    out = impl_->lyrics;
    return true;
}

bool MediaEngine::takeCoverPicture(uint64_t& seen, std::vector<uint8_t>& rgba, int& width, int& height) {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->drainLateCoverLocked();
    if (impl_->coverPicSerial == seen) return false;
    seen = impl_->coverPicSerial;
    rgba = impl_->coverPic.rgba;
    width = impl_->coverPic.w;
    height = impl_->coverPic.h;
    return true;
}

bool MediaEngine::muted() const {
    return impl_->muted.load();
}

bool MediaEngine::paused() const {
    if (!impl_) return false;
    if (impl_->scrubActive.load()) return !impl_->scrubWasPlaying.load();  // (held for a scrub)
    return impl_->paused.load();
}

void MediaEngine::seek(double seconds) {
    if (!impl_) return;
    if (impl_->duration > 0.0 && seconds > impl_->duration) {
        seconds = impl_->duration;
    }
    if (seconds < 0.0) seconds = 0.0;
    seconds = impl_->toFileClock(seconds);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->queueSeekLocked(seconds);
    }
    impl_->refreshSeekSubtitles(seconds);
}

void MediaEngine::Impl::refreshSeekSubtitles(double seconds) {
    {
        std::lock_guard<std::mutex> lock(subMutex);
        subCues.clear();
        subMarks.clear();
        ++subGen;
    }
    requestSubtitleCatchUp(seconds, 0.0);  // what began before the target and is still on
}

void MediaEngine::seekRelative(double delta) {
    seek(position() + delta);  // a pending target, so quick repeats add up
}

double MediaEngine::position() const {
    if (!impl_) return 0.0;
    const double pending = impl_->displayPos.load();
    if (pending >= 0.0) return impl_->fromFileClock(pending);
    if (impl_->paused.load()) {
        const double shown = impl_->shownPts.load();
        if (std::isfinite(shown)) return impl_->fromFileClock(shown);
    }
    return impl_->fromFileClock(impl_->masterClock.load());
}

bool MediaEngine::seekPending() const {
    return impl_ && impl_->displayPos.load() >= 0.0;
}

double MediaEngine::audioOutputSkew() const {
    return impl_ && impl_->audioOnly ? impl_->audioOutputSkew.load(std::memory_order_relaxed) : 0.0;
}

double MediaEngine::heardPosition() const {
    const double pos = position();
    if (!impl_ || !impl_->audioOnly) return pos;
    const double skew = impl_->audioOutputSkew.load(std::memory_order_relaxed);
    if (impl_->paused.load() || impl_->displayPos.load() >= 0.0 || !impl_->playClock.running.load()) {
        return pos - skew;
    }
    // Continuous between the chunks: the clock itself, kept within a chunk of what the audio thread last
    // reported (up to ~0.2 s: a FLAC block at 32 kHz is 128 ms; a moment of a gapless change or a stall
    // falls back to that).
    const double master = impl_->masterClock.load();
    const double clock = impl_->playClock.now() + impl_->audioClockShift.load(std::memory_order_relaxed);
    const double base = std::fabs(clock - master) < 0.5 ? std::clamp(clock, master, master + 0.25) : master;
    return impl_->fromFileClock(base) - skew;
}

bool MediaEngine::trackChangeAudible() const {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lk(impl_->mutex);
    return impl_->announced && impl_->announced->audible && !impl_->announced->consumed;
}

std::vector<MediaEngine::StreamInfo> MediaEngine::videoStreams() const {
    return impl_ ? impl_->videoStreamList : std::vector<StreamInfo>{};
}

std::vector<MediaEngine::StreamInfo> MediaEngine::audioStreams() const {
    return impl_ ? impl_->audioStreamList : std::vector<StreamInfo>{};
}

std::vector<MediaEngine::StreamInfo> MediaEngine::subtitleStreams() const {
    return impl_ ? impl_->subtitleStreamList : std::vector<StreamInfo>{};
}

int MediaEngine::subtitleStream() const { return impl_ ? impl_->subtitleStream.load() : -1; }

int MediaEngine::addSubtitleData(const StreamInfo& info, const std::string& fileName,
                                 std::shared_ptr<const std::string> data) {
    if (!impl_ || !impl_->format || !data || data->empty()) return -1;
    const std::string ext = lowerExtension(fileName);
    // (.idx is left out: FFmpeg opens its .sub by file name, which a file in memory does not have.)
    if (ext != ".srt" && ext != ".ass" && ext != ".ssa" && ext != ".vtt" && ext != ".sup") return -1;
    if (impl_->subtitleFiles.size() >= 24) return -1;
    const size_t fi = impl_->subtitleFiles.size();
    StreamInfo s = info;
    s.index = kExternalSubtitleBase + static_cast<int>(fi);
    s.usable = true;
    impl_->subtitleFiles.push_back("subtitle" + ext);  // setSubtitleStream only looks at the extension
    impl_->subtitleData[fi] = std::move(data);
    impl_->subtitleStreamList.push_back(std::move(s));
    return impl_->subtitleStreamList.back().index;
}

void MediaEngine::setSubtitleStream(int index) {
    if (!impl_) return;
    bool known = index < 0;
    for (const StreamInfo& s : impl_->subtitleStreamList) known = known || (s.index == index && s.usable);
    if (!known) index = -1;
    std::vector<Impl::SubCue> file;
    std::shared_ptr<SubtitleText> text;  // libass, when this is a text track and libass is built in
    if (index >= kExternalSubtitleBase) {
        const size_t fi = static_cast<size_t>(index - kExternalSubtitleBase);
        std::vector<std::pair<std::pair<double, double>, std::string>> cues;
        const std::string path = fi < impl_->subtitleFiles.size() ? impl_->subtitleFiles[fi] : std::string();
        std::string ext = std::filesystem::path(path).extension().string();
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        bool read = false;
        // A file handed over as bytes (addSubtitleData) is read from memory by the same readers.
        const auto mem = impl_->subtitleData.find(fi);
        const std::string* data = mem != impl_->subtitleData.end() ? mem->second.get() : nullptr;
        // With libass: an .ass / .ssa file on disk is read by libass itself (its styles and fonts), and an
        // .srt file through FFmpeg first, which keeps italics and colours (it wants UTF-8; else the plain reader).
        std::shared_ptr<SubtitleText> drawn = path.empty() ? nullptr : SubtitleText::create();
        if (drawn != nullptr && (ext == ".ass" || ext == ".ssa") &&
            (data != nullptr ? drawn->openData(*data) : drawn->openFile(path))) {
            text = drawn;
            read = true;
        } else if (drawn != nullptr && ext == ".srt") {
            read = data != nullptr ? Impl::readSubtitleDataAv(*data, path, impl_->width, impl_->height, file)
                                   : Impl::readSubtitleFileAv(path, impl_->width, impl_->height, file);
            if (!read) file.clear();
        }
        drawn.reset();
        if (read) {
            // (done above)
        } else if (ext == ".srt") {
            if (data != nullptr) {
                std::istringstream in(*data);
                read = readSrtStream(in, cues);
            } else {
                read = readSrtFile(path, cues);
            }
            for (auto& c : cues) {
                Impl::SubCue cue;
                cue.start = c.first.first;
                cue.end = c.first.second;
                cue.text = std::move(c.second);
                file.push_back(std::move(cue));
            }
        } else if (data != nullptr) {
            read = Impl::readSubtitleDataAv(*data, path, impl_->codec ? impl_->codec->width : 0,
                                            impl_->codec ? impl_->codec->height : 0, file);
        } else if (!path.empty()) {  // every other format through FFmpeg (text or pictures)
            read = Impl::readSubtitleFileAv(path, impl_->codec ? impl_->codec->width : 0, impl_->codec ? impl_->codec->height : 0,
                                      file);
        }
        if (read) {
            std::stable_sort(file.begin(), file.end(), [](const Impl::SubCue& a, const Impl::SubCue& b) { return a.start < b.start; });
        } else {
            index = -1;
        }
    }
    if (index >= 0) impl_->prepareSubtitleText(index, file, text);
    {
        std::shared_ptr<SubtitleText> old;  // (let go of outside the lock)
        std::lock_guard<std::mutex> lock(impl_->subMutex);
        old.swap(impl_->subText);
        impl_->subText = text;
        impl_->subMarks.clear();
        ++impl_->subGen;
        impl_->subCues.clear();
        impl_->subFileCues = std::move(file);
        impl_->subtitleStream.store(index);
    }
    // What is on right now began before the switch, and the decode thread is a little ahead of the picture.
    impl_->requestSubtitleCatchUp(impl_->toFileClock(position()), 2.0);
}

void MediaEngine::setSubtitleFrame(int width, int height) {
    if (!impl_ || width <= 0 || height <= 0) return;
    impl_->subFrameW.store(width);
    impl_->subFrameH.store(height);
}

bool MediaEngine::subtitleAt(double seconds, std::string& out, bool evenIfDrawn) const {
    out.clear();
    if (!impl_) return false;
    const int index = impl_->subtitleStream.load();
    if (index < 0) return false;
    seconds = impl_->toFileClock(seconds);
    std::lock_guard<std::mutex> lock(impl_->subMutex);
    if (impl_->subText && !evenIfDrawn) return true;  // libass draws this track (subtitlePictureAt)
    auto add = [&](const Impl::SubCue& c) {
        if (seconds >= c.start && seconds < c.end && !c.text.empty()) out += (out.empty() ? "" : "\n") + c.text;
    };
    if (index >= kExternalSubtitleBase) {
        // A file's times count from the first frame; the clock is the container's (.ts starts above 0).
        if (impl_->format && impl_->format->start_time != AV_NOPTS_VALUE && impl_->format->start_time > 0) {
            seconds -= impl_->format->start_time / static_cast<double>(AV_TIME_BASE);
        }
        for (const Impl::SubCue& c : impl_->subFileCues) {
            if (c.start > seconds) break;
            add(c);
        }
    } else {
        for (const Impl::SubCue& c : impl_->subCues) add(c);
    }
    return true;
}

std::shared_ptr<const MediaEngine::SubtitlePicture> MediaEngine::subtitlePictureAt(double seconds, bool wait) const {
    if (!impl_) return nullptr;
    const int index = impl_->subtitleStream.load();
    if (index < 0) return nullptr;
    seconds = impl_->toFileClock(seconds);
    std::shared_ptr<SubtitleText> text;
    {
        std::lock_guard<std::mutex> lock(impl_->subMutex);
        text = impl_->subText;
    }
    if (text) {  // a text track: what libass drew for this moment
        if (index >= kExternalSubtitleBase && impl_->format && impl_->format->start_time != AV_NOPTS_VALUE &&
            impl_->format->start_time > 0) {
            seconds -= impl_->format->start_time / static_cast<double>(AV_TIME_BASE);  // (see subtitleAt)
        }
        text->setFrame(impl_->subFrameW.load(), impl_->subFrameH.load());
        return text->pictureAt(seconds, wait);
    }
    std::lock_guard<std::mutex> lock(impl_->subMutex);
    const Impl::SubCue* best = nullptr;  // the latest one that is on
    auto look = [&](const Impl::SubCue& c) {
        if (c.picId != 0 && seconds >= c.start && seconds < c.end && (best == nullptr || c.start >= best->start)) best = &c;
    };
    if (index >= kExternalSubtitleBase) {
        if (impl_->format && impl_->format->start_time != AV_NOPTS_VALUE && impl_->format->start_time > 0) {
            seconds -= impl_->format->start_time / static_cast<double>(AV_TIME_BASE);
        }
        for (const Impl::SubCue& c : impl_->subFileCues) {
            if (c.start > seconds) break;
            look(c);
        }
    } else {
        for (const Impl::SubCue& c : impl_->subCues) look(c);
    }
    if (best == nullptr) return nullptr;
    if (impl_->subPicShown && impl_->subPicShown->id == best->picId) return impl_->subPicShown;
    auto pic = std::make_shared<SubtitlePicture>();
    pic->id = best->picId;
    pic->canvasW = best->canvasW;
    pic->canvasH = best->canvasH;
    pic->x = best->x;
    pic->y = best->y;
    pic->w = best->w;
    pic->h = best->h;
    pic->rgba.resize(static_cast<size_t>(best->w) * best->h * 4);
    size_t at = 0;
    const size_t total = static_cast<size_t>(best->w) * best->h;
    for (size_t i = 0; i + 1 < best->rle.size() && at < total; i += 2) {
        const size_t n = std::min<size_t>(best->rle[i], total - at);
        const uint32_t v = best->rle[i + 1];
        for (size_t k = 0; k < n; ++k) std::memcpy(&pic->rgba[(at + k) * 4], &v, 4);
        at += n;
    }
    impl_->subPicShown = pic;
    return pic;
}

int MediaEngine::currentVideoStream() const {
    return impl_ ? impl_->videoStream : -1;
}

int MediaEngine::currentAudioStream() const {
    return impl_ ? impl_->audioStream : -1;
}

void MediaEngine::setPreferredVideoStream(int containerIndex) {
    if (impl_) impl_->preferredVideoStream = containerIndex;
}

void MediaEngine::setPreferredAudioStream(int containerIndex) {
    if (impl_) impl_->preferredAudioStream = containerIndex;
}

void MediaEngine::setPreferredAudioLanguage(const std::string& isoLang) {
    if (impl_) impl_->preferredLanguage = isoLang;
}

bool MediaEngine::needsFrameRelease() const {
    return impl_ && impl_->releaseReq.load();
}

void MediaEngine::confirmFrameRelease() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->releaseReq.store(false);
    impl_->releaseCv.notify_all();
}

// Chooses the queued frame to display this vsync: the newest whose PTS is due
// against the master clock. Earlier (late) frames are dropped; later (early)
// frames are held for a future vsync. Returns the index to serve, or npos when
// every frame is still in the future and the screen has already been primed.
static std::size_t selectDueIndex(double clock, bool primed,
                                  const std::function<double(std::size_t)>& ptsAt,
                                  std::size_t count) {
    std::size_t due = 0;
    bool haveDue = false;
    for (std::size_t i = 0; i < count; ++i) {
        if (ptsAt(i) <= clock) {
            due = i;
            haveDue = true;
        } else {
            break;
        }
    }
    if (!haveDue) {
        return primed ? static_cast<std::size_t>(-1) : 0;  // hold, or prime
    }
    return due;
}

void MediaEngine::requestAudioCard() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->audioOnly) impl_->cardPending = true;
}

bool MediaEngine::latestFrame(VideoFrame& out) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->audioOnly) {  // audio file: the still card, once (or again when a late folder cover arrived)
        impl_->drainLateCoverLocked();
        if (!impl_->cardPending) return false;
        impl_->cardPending = false;
        out = impl_->card;
        return true;
    }
    if (impl_->appliedSerial != impl_->seekSerial) return false;
    const bool paused = impl_->paused.load();
    if (paused && impl_->stepUsesSoftware.load()) {
        if (impl_->stepStatus != FrameStepStatus::Busy) return false;
        if (std::chrono::steady_clock::now() >= impl_->stepDeadline) {
            impl_->stepWorker.reset();
            impl_->failStepLocked();
            if (impl_->stepIsPreview) ++impl_->scrubStatsNow.failed;
            return false;
        }
        VideoFrame candidate;
        bool same = false;
        if (!impl_->stepWorker || !impl_->stepWorker->take(candidate, &same)) return false;
        if (same && impl_->stepIsPreview) {
            impl_->stepStatus = FrameStepStatus::Stepped;  // (the keyframe already on the screen)
            ++impl_->scrubStatsNow.same;
            return false;
        }
        if (candidate.width == 0) {
            impl_->failStepLocked();
            if (impl_->stepIsPreview) ++impl_->scrubStatsNow.failed;
            return false;
        }
        candidate.serial = ++impl_->serial;
        out = std::move(candidate);
        impl_->finishStepLocked(out.pts, out.ptsTicks, true);
        if (impl_->stepIsPreview) impl_->notePreviewShownLocked();
        return true;
    }

    const bool step = paused && impl_->takingMainStepLocked();
    // (A hardware scrub preview, or a step served on the hardware session: the queue holds only its
    // picture, wherever it lies.)
    const bool preview = step && impl_->stepIsPreview;
    const bool answer = preview || (step && impl_->hwStepMode.load());
    if (paused && impl_->primed && !step) return false;
    auto& q = impl_->swQueue;
    if (!paused && !q.empty()) impl_->releaseClockHoldLocked();
    while (step && !answer && !q.empty() && q.front().ptsTicks == impl_->shownTicks) {
        q.pop_front();
        impl_->queueCv.notify_one();
    }
    if (q.empty()) {
        if (preview && impl_->hwScrubReq.sameReady) {
            impl_->hwScrubReq.sameReady = false;
            impl_->stepStatus = FrameStepStatus::Stepped;  // (the keyframe already on the screen)
            ++impl_->scrubStatsNow.same;
        } else if (step && ((impl_->eof.load() && !impl_->hwStepMode.load()) || impl_->decoderFailed.load() ||
                            std::chrono::steady_clock::now() >= impl_->stepDeadline)) {
            if (preview) impl_->failPreviewLocked();
            else impl_->failStepLocked();
        }
        return false;
    }
    if (step && !answer && (q.front().ptsTicks == AV_NOPTS_VALUE || q.front().ptsTicks < impl_->shownTicks)) {
        impl_->failStepLocked();
        return false;
    }
    double clock = impl_->currentClock();
    // Safety net: re-anchor if the clock has fallen behind the queued frames,
    // so the picture can never freeze "early forever" while decoding continues.
    if (!paused && impl_->primed && q.front().pts > clock + 0.25) {
        impl_->playClock.start(q.front().pts);
        clock = q.front().pts;
    }
    // Decoding slower than real time: let the clock wait for the video (a
    // hitch) instead of running away from it. Audio is read in the same loop,
    // so it would fall behind too and be dropped as late, for good.
    if (!paused && impl_->primed && q.back().pts < clock - 0.5) {
        impl_->playClock.start(q.front().pts);
        clock = q.front().pts;
        impl_->clockWaitCount.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t due = paused || (!impl_->primed && impl_->stepResumePending()) ? 0 : selectDueIndex(
        clock, impl_->primed,
        [&](std::size_t i) { return q[i].pts; }, q.size());
    if (due == static_cast<std::size_t>(-1)) {
        return false;  // all queued frames are still in the future
    }
    impl_->lateCount.fetch_add(due, std::memory_order_relaxed);
    for (std::size_t i = 0; i < due; ++i) {
        q.pop_front();  // drop superseded (late) frames
    }
    const bool firstFrame = !impl_->primed;
    out = std::move(q.front());
    q.pop_front();
    impl_->primed = true;
    if (step) impl_->finishStepLocked(out.pts, out.ptsTicks, false);
    else impl_->recordShownLocked(out.pts, out.ptsTicks);
    if (preview) impl_->notePreviewShownLocked();
    if (firstFrame) {
        impl_->playClock.start(out.pts);  // anchor to the first frame
        if (paused) impl_->playClock.freeze();
        impl_->settleDisplayLocked();     // the seek's frame is up: report its time
#ifdef PIXELVR_HAVE_PULSE
        impl_->audioCv.notify_all();
#endif
    }
    impl_->queueCv.notify_one();  // slot freed: wake a back-pressured decoder
    return true;
}

bool MediaEngine::drmActive() const {
    return impl_->usingDrm.load() && !impl_->stepUsesSoftware.load();
}

bool MediaEngine::latestDrmFrame(DrmVideoFrame& out) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->appliedSerial != impl_->seekSerial || impl_->stepUsesSoftware.load()) return false;
    const bool paused = impl_->paused.load();
    const bool step = paused && impl_->takingMainStepLocked();
    const bool preview = step && impl_->stepIsPreview;  // (see latestFrame)
    const bool answer = preview || (step && impl_->hwStepMode.load());
    if (paused && impl_->primed && !step) return false;
    auto& q = impl_->drmQueue;
    if (!paused && !q.empty()) impl_->releaseClockHoldLocked();
    while (step && !answer && !q.empty() && q.front().ptsTicks == impl_->shownTicks) {
        if (q.front().fd >= 0) ::close(q.front().fd);
        q.pop_front();
        impl_->queueCv.notify_one();
    }
    if (q.empty()) {
        if (preview && impl_->hwScrubReq.sameReady) {
            impl_->hwScrubReq.sameReady = false;
            impl_->stepStatus = FrameStepStatus::Stepped;  // (the keyframe already on the screen)
            ++impl_->scrubStatsNow.same;
        } else if (step && ((impl_->eof.load() && !impl_->hwStepMode.load()) || impl_->decoderFailed.load() ||
                            std::chrono::steady_clock::now() >= impl_->stepDeadline)) {
            if (preview) impl_->failPreviewLocked();
            else impl_->failStepLocked();
        }
        return false;
    }
    if (step && !answer && (q.front().ptsTicks == AV_NOPTS_VALUE || q.front().ptsTicks < impl_->shownTicks)) {
        impl_->failStepLocked();
        return false;
    }
    double clock = impl_->currentClock();
    // Safety net: re-anchor if the clock has fallen behind the queued frames,
    // so the picture can never freeze "early forever" while decoding continues.
    if (!paused && impl_->primed && q.front().pts > clock + 0.25) {
        PIXELVR_LOG_INFO("MediaEngine: clock resync %.2f -> %.2f", clock,
                         q.front().pts);
        impl_->playClock.start(q.front().pts);
        clock = q.front().pts;
    }
    // Decoding slower than real time: the clock waits for the video (see
    // latestFrame) so audio is not dropped as late for good.
    if (!paused && impl_->primed && q.back().pts < clock - 0.5) {
        impl_->playClock.start(q.front().pts);
        clock = q.front().pts;
        impl_->clockWaitCount.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t due = paused || (!impl_->primed && impl_->stepResumePending()) ? 0 : selectDueIndex(
        clock, impl_->primed,
        [&](std::size_t i) { return q[i].pts; }, q.size());
    if (due == static_cast<std::size_t>(-1)) {
        return false;  // all queued frames are still in the future
    }
    impl_->lateCount.fetch_add(due, std::memory_order_relaxed);
    for (std::size_t i = 0; i < due; ++i) {
        if (q.front().fd >= 0) ::close(q.front().fd);  // release dropped dma-buf
        q.pop_front();
    }
    if (out.fd >= 0) {
        ::close(out.fd);  // release the caller's previous unconsumed handle
    }
    const bool firstFrame = !impl_->primed;
    out = std::move(q.front());  // transfers fd + keepAlive ownership to caller
    q.pop_front();
    impl_->primed = true;
    if (step) impl_->finishStepLocked(out.pts, out.ptsTicks, false);
    else impl_->recordShownLocked(out.pts, out.ptsTicks);
    if (preview) impl_->notePreviewShownLocked();
    if (firstFrame) {
        impl_->playClock.start(out.pts);  // anchor to the first frame
        if (paused) impl_->playClock.freeze();
        impl_->settleDisplayLocked();     // the seek's frame is up: report its time
#ifdef PIXELVR_HAVE_PULSE
        impl_->audioCv.notify_all();
#endif
        PIXELVR_LOG_INFO("MediaEngine: prime pts=%.2f clock=%.2f", out.pts, clock);
    }
    impl_->queueCv.notify_one();  // slot freed: wake a back-pressured decoder
    return true;
}

} // namespace pixelvr
