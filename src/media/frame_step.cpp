#include "media/frame_step.hpp"
#include "media/file_clock.hpp"

#include "media/deinterlace.hpp"
#include "media/keyframe_feed.hpp"
#include "media/hdr_tags.hpp"
#include "media/side_media_source.hpp"
#include "media/step_stock.hpp"
#include "media/step_window.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/common.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace pixelvr {

int64_t videoTimestamp(const AVFrame& frame) {
    return frame.best_effort_timestamp != AV_NOPTS_VALUE ? frame.best_effort_timestamp : frame.pts;
}

bool copyVideoToNv12(const AVFrame& frame, SwsContext*& sws, std::vector<uint8_t>& uvPad, VideoFrame& out) {
    const int w = frame.width, h = frame.height;
    if (w < 2 || h < 2) return false;
    out.width = w;
    out.height = h;
    out.y.resize(static_cast<size_t>(w) * h);
    out.uv.resize(static_cast<size_t>(w) * (h / 2));
    const auto copyRows = [](uint8_t* dst, const uint8_t* src, int rows, int width, int stride) {
        for (int row = 0; row < rows; ++row) {
            std::memcpy(dst + static_cast<size_t>(row) * width, src + static_cast<ptrdiff_t>(row) * stride, width);
        }
    };
    if (frame.format == AV_PIX_FMT_NV12) {
        // V4L2 can return padded NV12. Repack it directly (swscale's NV12->NV12 drops chroma here).
        copyRows(out.y.data(), frame.data[0], h, w, frame.linesize[0]);
        copyRows(out.uv.data(), frame.data[1], h / 2, w, frame.linesize[1]);
        return true;
    }
    sws = sws_getCachedContext(sws, w, h, static_cast<AVPixelFormat>(frame.format), w, h, AV_PIX_FMT_NV12,
                               SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) return false;
    // Odd dimensions need a padded chroma plane for swscale. The renderer takes tight NV12.
    const int uvWidth = (w + 1) & ~1;
    const int uvRows = (h + 1) / 2;
    const bool padded = uvWidth != w || uvRows != h / 2;
    if (padded) uvPad.resize(static_cast<size_t>(uvWidth) * uvRows);
    uint8_t* dst[4] = {out.y.data(), padded ? uvPad.data() : out.uv.data(), nullptr, nullptr};
    const int stride[4] = {w, uvWidth, 0, 0};
    if (sws_scale(sws, frame.data, frame.linesize, 0, h, dst, stride) != h) return false;
    if (padded) copyRows(out.uv.data(), uvPad.data(), h / 2, w, uvWidth);
    return true;
}

bool nv12CornerEmpty(const VideoFrame& f) {
    const int stride = f.width & ~1, rows = f.height / 2;
    if (stride < 2 || rows < 1 || f.uv.size() < static_cast<std::size_t>(f.width) * rows) return false;
    for (int row = std::max(0, rows - 8); row < rows; ++row) {
        const uint8_t* p = f.uv.data() + static_cast<std::size_t>(row) * f.width;
        for (int x = std::max(0, stride - 16); x < stride; ++x) {
            if (p[x] != 0) return false;
        }
    }
    return true;
}

long long frameSequentialIndex(double pts, double start, double fps) {
    return std::llround((pts - start) * fps);
}

void joinFrameSequentialPair(const VideoFrame& first, VideoFrame& second, bool rightFirst) {
    const int w = second.width;
    const auto join = [w, rightFirst](const std::vector<uint8_t>& a, std::vector<uint8_t>& b) {
        std::vector<uint8_t> sideBySide(b.size() * 2);
        const auto& left = rightFirst ? b : a;
        const auto& right = rightFirst ? a : b;
        for (size_t row = 0; row < b.size(); row += w) {
            std::memcpy(sideBySide.data() + 2 * row, left.data() + row, w);
            std::memcpy(sideBySide.data() + 2 * row + w, right.data() + row, w);
        }
        b = std::move(sideBySide);
    };
    join(first.y, second.y);
    join(first.uv, second.uv);
    second.width *= 2;
    second.pts = first.pts;
    second.ptsTicks = first.ptsTicks;
}

namespace {

using Clock = std::chrono::steady_clock;

// PIXELVR_SCRUB_CPU_LEGACY=1 (tools/frame_step_test --legacy only): previews as before 2026-12-21, on
// every core and decoding on towards the anchor with every request, to measure the difference.
bool legacyPreviews() {
    static const bool on = [] {
        const char* v = std::getenv("PIXELVR_SCRUB_CPU_LEGACY");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return on;
}

// The index entry a lookup found names the keyframe at or before the time only inside the part of the
// file the index covers (keyframe_feed::indexEntryTrusted: its last entry may be where reading stopped).
bool indexEntryTrusted(const AVFormatContext* fmt, const AVStream* stream, const AVIndexEntry* e) {
    if (stream == nullptr || e == nullptr) return false;
    const int n = avformat_index_get_entries_count(stream);
    const AVIndexEntry* last = n > 0 ? avformat_index_get_entry(const_cast<AVStream*>(stream), n - 1) : nullptr;
    if (last == nullptr) return false;
    const AVRational tb = stream->time_base;
    const int64_t start = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
    const int64_t length = stream->duration != AV_NOPTS_VALUE && stream->duration > 0 ? stream->duration
                           : fmt != nullptr && fmt->duration > 0 ? av_rescale_q(fmt->duration, AV_TIME_BASE_Q, tb)
                                                                 : 0;
    const int64_t slack = av_rescale_q(10, AVRational{1, 1}, tb);
    return keyframe_feed::indexEntryTrusted(e == last, last->timestamp, length > 0 ? start + length : 0, slack);
}

struct Request {
    int64_t anchor;
    int direction;
    Clock::time_point deadline;
    bool creep = false;  // live scrub at rest: decode on from the keyframe towards the anchor
    uint64_t id = 0;
    Clock::time_point askedAt{};
};

void freeFrame(AVFrame* frame) { av_frame_free(&frame); }
using FrameRef = std::unique_ptr<AVFrame, decltype(&freeFrame)>;

struct Picture {
    FrameRef first{nullptr, freeFrame};
    FrameRef second{nullptr, freeFrame};
    bool deintFirst = false;   // absorb()'s decode-time answer: the picture is shown deinterlaced
    bool deintSecond = false;
    // ...and then the picture it is compared with (usually the one before, which the stock holds too:
    // not counted in bytes()).
    FrameRef beforeFirst{nullptr, freeFrame};
    FrameRef beforeSecond{nullptr, freeFrame};

    int64_t timestamp() const { return first ? videoTimestamp(*first) : AV_NOPTS_VALUE; }
    // The decoder's buffers it holds.
    int64_t bytes() const {
        int64_t n = 0;
        for (const AVFrame* f : {first.get(), second.get()}) {
            for (int i = 0; f != nullptr && i < AV_NUM_DATA_POINTERS; ++i) n += f->buf[i] != nullptr ? static_cast<int64_t>(f->buf[i]->size) : 0;
        }
        return n;
    }
};
using PicturePtr = std::shared_ptr<Picture>;

}  // namespace

// What the engine's side and the worker thread share.
struct FrameStepWorker::State {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> current{0};  // the newest request's id; an older one is not wanted any more
    std::optional<Request> request;
    std::optional<VideoFrame> result;
    bool resultSame = false;
    Stats stats;
    std::atomic<double> holdMs{step_stock::kFastestStepMs};
};

namespace {

struct Decoder {
    SideMediaSource input;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* deintWork = av_frame_alloc();  // the CPU deinterlacer's output picture (reused)
    Deinterlacer deinterlacer;              // (this thread only)
    SwsContext* sws = nullptr;
    std::vector<uint8_t> uvPad;
    const FrameStepWorker::Source& source;
    FrameStepWorker::State& state;
    Clock::time_point deadline{};
    uint64_t serving = 0;  // the request being worked on; 0: decoding ahead, for none
    int64_t lastDecoded = AV_NOPTS_VALUE;
    bool frameDeint = false;  // absorb()'s answer for the picture currently in `frame`
    AVFrame* frameBefore = av_frame_alloc();  // ...and the picture it is compared with, or empty
    bool draining = false;
    // The stock: the pictures around the shown one (references to the decoder's own buffers).
    using Stock = StepWindow<PicturePtr>;
    Stock stock{2};
    step_stock::Lease lease;
    Clock::time_point memoryLook{};
    int64_t pictureBytes = 0;
    int64_t shown = AV_NOPTS_VALUE;
    int lastDir = 0;
    int64_t runEnd = AV_NOPTS_VALUE;     // the newest picture given out since the last seek: decoding goes on after it
    int64_t fileStart = AV_NOPTS_VALUE;  // nothing comes before this one, and after that one
    int64_t fileEnd = AV_NOPTS_VALUE;
    bool look = false;                   // something changed: decoding ahead may be worth it
    bool aheadOff = false;               // the last try came to nothing
    double scanMs = 0.0, pictureMs = 0.0;
    int logs = 0;
    // Live scrub: the index entry (byte position) of the GOP the decoder is in, and its newest picture.
    // MPEG streams have no such index (theirs only holds places FFmpeg's seeks looked at): there the anchor itself.
    int64_t previewKeyPos = -1;
    int64_t previewAnchor = AV_NOPTS_VALUE;
    int64_t previewLast = AV_NOPTS_VALUE;
    void forgetPreview() {
        previewKeyPos = -1;
        previewAnchor = previewLast = AV_NOPTS_VALUE;
    }
    // HDR tags (docs/HDR_TO_SDR.md section 6), filled on the first convert: the stream's, and the
    // peak from the first frame's side data when the container has none.
    HdrInfo streamHdr;
    bool hdrTagsReady = false;
    bool hdrPeakFixed = false;
    static constexpr auto kPreviewBudget = std::chrono::milliseconds(120);
    // A moving request on a cheap clip (its keyframe came within kCheapKey) creeps too, for kMovingBudget:
    // 1080p H.264 with long GOPs then still follows the position (19 previews per 2 s before, 6 keyframes
    // only without it); a heavy clip (4K / 8K) stays keyframes only while it moves.
    static constexpr auto kCheapKey = std::chrono::milliseconds(25);
    static constexpr auto kMovingBudget = std::chrono::milliseconds(40);
    std::chrono::nanoseconds previewKeyCost = std::chrono::hours(1);  // (the last GOP entry; unknown: heavy)
    // Threads of the open codec: a frame step is one-off and takes every core (FFmpeg auto); a live scrub
    // asks for picture after picture, so it gets four (power: SCRUB_HW_PLAN.md 2.3, "every core always busy").
    static constexpr int kStepThreads = 0;
    static constexpr int kPreviewThreads = 4;
    int codecThreads = -1;
    bool inputOk = false, inputFailed = false;

    Decoder(const FrameStepWorker::Source& source, FrameStepWorker::State& state) : source(source), state(state) {}
    ~Decoder() {
        av_packet_free(&packet);
        av_frame_free(&frame);
        av_frame_free(&deintWork);
        av_frame_free(&frameBefore);
        avcodec_free_context(&codec);
        sws_freeContext(sws);
    }

    bool interrupted() const {
        return state.stop.load(std::memory_order_relaxed) || Clock::now() >= deadline ||
               (serving != 0 && state.current.load(std::memory_order_relaxed) != serving);
    }
    void dropStock() {
        stock.clear();
        lease.release();
        runEnd = shown = AV_NOPTS_VALUE;
        lastDir = 0;
        look = aheadOff = false;
    }

    // The demuxer once, the codec again whenever the thread count it needs changes.
    bool open(int threads) {
        if (!inputOk) {
            if (inputFailed) return false;
            inputOk = openInput();
            if (!inputOk) {
                // (Cut short by the deadline or a stop: tried again with the next request; else for good.)
                inputFailed = !interrupted();
                input.close();
                return false;
            }
        }
        if (codec && codecThreads == threads) return true;
        avcodec_free_context(&codec);
        codecThreads = -1;
        dropStock();
        forgetPreview();
        draining = false;
        const AVStream* stream = input.fmt->streams[source.stream];
        const AVCodec* dec = softwareDecoderFor(source.codec);
        if (!dec) return false;
        codec = avcodec_alloc_context3(dec);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
            avcodec_free_context(&codec);
            return false;
        }
        codec->codec_id = source.codec;  // (MPEG-1 announced as MPEG-2, see sameCodec)
        codec->pkt_timebase = stream->time_base;
        codec->thread_count = threads;
        codec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        if (avcodec_open2(codec, dec, nullptr) >= 0) {
            codecThreads = threads;
            return true;
        }
        avcodec_free_context(&codec);
        return false;
    }

    // The container announces MPEG-1 video as MPEG-2; the player's own reader looked into the pictures.
    static bool sameCodec(AVCodecID a, AVCodecID b) {
        const auto mpeg12 = [](AVCodecID id) { return id == AV_CODEC_ID_MPEG1VIDEO || id == AV_CODEC_ID_MPEG2VIDEO; };
        return a == b || (mpeg12(a) && mpeg12(b));
    }

    bool openInput() {
        const auto interrupt = [](void* opaque) -> int { return static_cast<Decoder*>(opaque)->interrupted(); };
        // Read container headers only. Stream-info probing can pick a decoder from the global registry.
        if (!packet || !frame || !input.open(source.path, interrupt, this) || !input.fmt->pb ||
            !(input.fmt->pb->seekable & AVIO_SEEKABLE_NORMAL)) return false;
        // (A DVD's program stream has no header: its streams turn up with their first packets, in the order
        // the player's own reader met them. Every use seeks first, so nothing read here is missed.) Read up to
        // the first picture: after a seek FFmpeg would take the picture found there for the start of the file.
        const bool headerless = isMpegStream(input.fmt) && std::strcmp(input.fmt->iformat->name, "mpeg") == 0;
        const auto known = [&] {
            if (source.stream >= static_cast<int>(input.fmt->nb_streams)) return false;
            const AVStream* st = input.fmt->streams[source.stream];
            return sameCodec(st->codecpar->codec_id, source.codec) && (!headerless || st->start_time != AV_NOPTS_VALUE);
        };
        for (int k = 0; k < 2000 && isMpegStream(input.fmt) && !interrupted() && !known(); ++k) {
            const int rc = av_read_frame(input.fmt, packet);
            av_packet_unref(packet);
            if (rc < 0) break;
        }
        if (interrupted()) return false;  // (tried again)
        if (source.stream >= static_cast<int>(input.fmt->nb_streams)) return false;
        for (unsigned i = 0; i < input.fmt->nb_streams; ++i) {
            if (static_cast<int>(i) != source.stream) input.fmt->streams[i]->discard = AVDISCARD_ALL;
        }
        const AVStream* stream = input.fmt->streams[source.stream];
        return stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && sameCodec(stream->codecpar->codec_id, source.codec) &&
               av_cmp_q(stream->time_base, source.timeBase) == 0;
    }

    bool receive() {
        while (!interrupted()) {
            const int rc = avcodec_receive_frame(codec, frame);
            if (rc == 0) {
                const int64_t pts = videoTimestamp(*frame);
                if (frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT) || pts == AV_NOPTS_VALUE ||
                    (lastDecoded != AV_NOPTS_VALUE && pts < lastDecoded)) return false;
                // Interlaced pictures are deinterlaced on the CPU (src/media/deinterlace.hpp), but not
                // here: the scans and the live scrub decode ahead and throw most pictures away, so this
                // only feeds the comb memory (in decode order) and keeps the picture raw. absorb()'s
                // answer (and the picture to compare with) travels with the picture; the one that is
                // shown is deinterlaced in convertPicture, and only it pays the deinterlacing work.
                frameDeint = deinterlacer.absorb(frame, frameBefore);
                lastDecoded = pts;
                return true;
            }
            if (rc != AVERROR(EAGAIN) || draining) break;
            int read;
            do {
                av_packet_unref(packet);
                read = av_read_frame(input.fmt, packet);
            } while (read >= 0 && packet->stream_index != source.stream && !interrupted());
            draining = read == AVERROR_EOF;
            if (interrupted() || (read < 0 && !draining) ||
                avcodec_send_packet(codec, draining ? nullptr : packet) < 0) break;
        }
        return false;
    }

    Picture nextPicture() {
        const auto clone = [&] { return FrameRef{av_frame_clone(frame), freeFrame}; };
        const auto before = [&] {
            return FrameRef{frameBefore != nullptr && frameBefore->data[0] != nullptr ? av_frame_clone(frameBefore) : nullptr,
                            freeFrame};
        };
        const auto none = [] { return FrameRef{nullptr, freeFrame}; };
        if (source.pairFps <= 0.0) {
            if (!receive()) return {};
            return Picture{clone(), none(), frameDeint, false, before(), none()};
        }
        const auto index = [&](int64_t ts) {
            return frameSequentialIndex(ts * av_q2d(source.timeBase), source.pairStart, source.pairFps);
        };
        FrameRef first{nullptr, freeFrame};
        bool firstDeint = false;
        FrameRef firstBefore = none();
        while (receive()) {
            const long long i = index(lastDecoded);
            if (i % 2 == 0) {
                first = clone();
                firstDeint = frameDeint;
                firstBefore = before();
                if (!first) break;
            } else if (first && index(videoTimestamp(*first)) == i - 1 &&
                       first->width == frame->width && first->height == frame->height) {
                auto second = clone();
                if (second) {
                    return {std::move(first), std::move(second), firstDeint, frameDeint, std::move(firstBefore), before()};
                }
                break;
            }
        }
        return {};
    }

    // ---- Frame steps ----

    int64_t stockBytes() const {
        int64_t n = 0;
        for (const auto& e : stock.entries()) n += e.value ? e.value->bytes() : 0;
        return n;
    }
    // As much memory as the stock may have now; never fewer than the shown picture and one neighbour. (What the
    // other screens hold counts as free for the one that claims it.)
    void sizeStock() {
        const int64_t budget = step_stock::budgetBytes();
        const int64_t held = lease.claims() ? std::max(stockBytes(), step_stock::Lease::leased()) : stockBytes();
        const int64_t allowed = budget > 0 ? step_stock::allowedBytes(step_stock::memAvailable(), held, budget) : 0;
        const int64_t most = (static_cast<int64_t>(step_stock::kMaxPictures) + step_stock::kPicturesInHand) * pictureBytes;
        const size_t size = std::max<size_t>(2, step_stock::capacityFor(lease.resize(std::min(allowed, most), budget), pictureBytes));
        if (size == 2) lease.drop();
        stock.setCapacity(std::max(size, stock.size()), shown);
        stock.setKeepAhead(step_stock::keepAhead(size, lastDir));
        stock.setCapacity(size, shown);
    }
    void turnTo(int64_t from, int direction) {
        shown = from;
        lastDir = direction;
        stock.setKeepAhead(step_stock::keepAhead(stock.capacity(), direction));
    }
    // The run's next picture, nullptr at its end or when interrupted (the run is over then). The same timestamp
    // again: the first one counts.
    PicturePtr runNext() {
        for (;;) {
            Picture p = nextPicture();
            if (!p.first) {
                runEnd = AV_NOPTS_VALUE;
                return nullptr;
            }
            const int64_t ts = p.timestamp();
            if (ts == runEnd) continue;
            runEnd = ts;
            const int64_t bytes = p.bytes();
            if (bytes > pictureBytes || lease.bytes() == 0 || lease.mayGrow()) {
                pictureBytes = std::max(pictureBytes, bytes);
                sizeStock();
            }
            return std::make_shared<Picture>(std::move(p));
        }
    }
    void keep(const PicturePtr& p, int64_t prev) {
        stock.insert(p->timestamp(), prev == AV_NOPTS_VALUE ? Stock::kNone : prev, p, shown);
    }

    enum class Scan { Found, Nothing, Cut, Lost };  // (Lost: `from` was not decoded on the way)
    // Decodes from the keyframe before `from` up to it (and, forward, one further): the pictures there is room for
    // go into the stock. It must decode `from` itself on the way, or the seek starts earlier. `poll` is asked
    // between pictures; false cuts the scan.
    template <class Poll>
    Scan scan(int64_t from, int direction, int& decoded, const Poll& poll) {
        // A keyframe can be indexed by DTS rather than PTS, so even the closed upper bound
        // can land too late. Keep widening the seek, with the last try up to 64 seconds earlier.
        for (int backoff = 0; backoff <= 64; backoff = backoff == 0 ? 1 : backoff * 2) {
            if (interrupted() || !poll()) return Scan::Cut;
            const int64_t distance = backoff ? av_rescale_q(backoff, AVRational{1, 1}, source.timeBase)
                                             : direction < 0 ? 1 : 0;
            const int64_t bound = av_sat_sub64(from, distance);
            runEnd = AV_NOPTS_VALUE;
            if (avformat_seek_file(input.fmt, source.stream, INT64_MIN, bound, bound, 0) < 0) continue;
            avcodec_flush_buffers(codec);
            deinterlacer.jump();
            lastDecoded = AV_NOPTS_VALUE;
            draining = false;
            std::deque<PicturePtr> run;  // the last ones before `from`
            PicturePtr anchor;
            while (PicturePtr p = runNext()) {
                ++decoded;
                const int64_t ts = p->timestamp();
                if (ts > from) break;
                if (ts == from) {
                    anchor = std::move(p);
                    break;
                }
                run.push_back(std::move(p));
                const size_t behind = stock.runBefore(shown), ahead = stock.runAfter(shown);
                const size_t room = step_stock::roomBehind(stock.capacity(), behind, ahead, step_stock::keepAhead(stock.capacity(), lastDir));
                while (run.size() > std::max<size_t>(1, room)) run.pop_front();
                // (Both together stay within the stock's memory: what the run will push out goes now.)
                stock.evictTo(stock.capacity() - std::min(run.size(), stock.capacity() - 1), shown);
                if (pictureMs > 0.0) {
                    const auto left = static_cast<double>(std::max<int64_t>(0, from - ts)) / static_cast<double>(frameTicks()) * pictureMs;
                    state.holdMs.store(step_stock::holdIntervalMs(left, direction < 0 ? behind : ahead));
                }
                if (!poll()) return Scan::Cut;
            }
            if (interrupted()) return Scan::Cut;
            if (anchor && direction < 0 && run.empty() && bound <= streamStart()) {
                fileStart = from;  // (decoded from the very beginning, and it came first)
                return Scan::Nothing;
            }
            if (!anchor || (direction < 0 && run.empty())) continue;
            int64_t prev = AV_NOPTS_VALUE;
            for (const PicturePtr& p : run) {
                keep(p, prev);
                prev = p->timestamp();
            }
            keep(anchor, prev);
            return direction < 0 ? Scan::Found : goOn(from, decoded, poll);
        }
        return Scan::Nothing;
    }
    // Decodes on to the picture after `from`; the run stands at or before it.
    template <class Poll>
    Scan goOn(int64_t from, int& decoded, const Poll& poll) {
        int64_t prev = runEnd;
        while (PicturePtr p = runNext()) {
            ++decoded;
            keep(p, prev);
            if (runEnd > from) return prev == from ? Scan::Found : Scan::Lost;
            prev = runEnd;
            if (!poll()) return Scan::Cut;
        }
        if (interrupted()) return Scan::Cut;
        if (!draining || prev != from) return Scan::Lost;
        fileEnd = from;
        return Scan::Nothing;
    }
    int64_t streamStart() const {
        const int64_t t = input.fmt->streams[source.stream]->start_time;
        return t != AV_NOPTS_VALUE ? t : std::numeric_limits<int64_t>::min();
    }
    int64_t frameTicks() const {
        const AVRational rate = input.fmt->streams[source.stream]->avg_frame_rate;
        const int64_t t = rate.num > 0 && rate.den > 0 ? av_rescale_q(1, av_inv_q(rate), source.timeBase) : 0;
        return std::max<int64_t>(1, source.pairFps > 0.0 ? 2 * t : t);
    }
    // Decoding on gets to `from` sooner than a seek.
    bool goesOnTo(int64_t from) const {
        if (runEnd == AV_NOPTS_VALUE || runEnd > from) return false;
        if (from - runEnd <= 24 * frameTicks()) return true;
        AVStream* stream = input.fmt->streams[source.stream];
        const AVIndexEntry* key = avformat_index_get_entry_from_timestamp(stream, from, AVSEEK_FLAG_BACKWARD);
        return key != nullptr && indexEntryTrusted(input.fmt, stream, key) && key->timestamp <= runEnd;
    }

    void note(const char* what, int direction, double ms, double waited, int decoded, bool ahead) {
        const size_t behind = stock.runBefore(shown), after = stock.runAfter(shown);
        const int64_t bytes = stockBytes();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            ++(ahead ? state.stats.refills : state.stats.scans);
        }
        noteStock();
        if (++logs > 60) return;
        // (Numbers only, no name.)
        PIXELVR_LOG_INFO("Frame step in software: %s %s %.0f ms, waited %.0f ms (%d pictures), stock %zu back, %zu forward of %zu, %lld MB",
                         what, direction < 0 ? "back" : "forward", ms, waited, decoded, behind, after, stock.capacity(),
                         static_cast<long long>(bytes / step_stock::kMiB));
    }
    void noteStock() {
        const int64_t bytes = stockBytes();
        std::lock_guard<std::mutex> lock(state.mutex);
        state.stats.stock = static_cast<int>(stock.size());
        state.stats.stockPeak = std::max(state.stats.stockPeak, state.stats.stock);
        state.stats.stockPeakBytes = std::max(state.stats.stockPeakBytes, bytes);
    }

    // The picture `req` asks for, out of the stock; false: it is not there.
    bool fromStock(const Request& req, VideoFrame& out) {
        const auto* e = req.direction < 0 ? stock.neighbourBefore(req.anchor) : stock.neighbourAfter(req.anchor);
        if (e == nullptr) return false;
        const PicturePtr p = e->value;
        out = convertPicture(*p);
        if (out.width > 0) turnTo(e->pts, req.direction);
        look = true;
        return true;
    }

    VideoFrame decode(const Request& req) {
        deadline = req.deadline;
        serving = req.id;
        forgetPreview();  // (the stream position moved: the next preview seeks again)
        if (!open(kStepThreads)) return {};
        VideoFrame out;
        if (fromStock(req, out)) {
            std::lock_guard<std::mutex> lock(state.mutex);
            ++state.stats.hits;
            return out;
        }
        turnTo(req.anchor, req.direction);
        if (req.anchor == (req.direction > 0 ? fileEnd : fileStart)) return {};
        lease.takeClaim();
        if (pictureBytes > 0) sizeStock();
        const auto t0 = Clock::now();
        const auto always = [] { return true; };
        int decoded = 0;
        Scan rc = req.direction > 0 && goesOnTo(req.anchor) ? goOn(req.anchor, decoded, always) : Scan::Lost;
        const bool scanned = rc == Scan::Lost;
        if (scanned) rc = scan(req.anchor, req.direction, decoded, always);
        const bool found = rc == Scan::Found;
        finish(req, t0, decoded, scanned, found);
        if (!found || interrupted() || !fromStock(req, out)) return {};
        return out;
    }
    void finish(const Request& req, Clock::time_point t0, int decoded, bool scanned, bool found) {
        av_frame_unref(frame);
        av_packet_unref(packet);
        state.holdMs.store(step_stock::kFastestStepMs);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        look = true;
        if (!scanned) {
            noteStock();
            return;
        }
        if (!found) return;
        if (decoded > 0) pictureMs = ms / decoded;
        scanMs = ms;
        aheadOff = false;
        note("scan", req.direction, ms, std::chrono::duration<double, std::milli>(Clock::now() - req.askedAt).count(), decoded, false);
    }

    // Nothing is asked for: decodes the next stretch when few steps are left in the last one's direction. False:
    // nothing to do.
    bool workAhead() {
        if (lease.owed() > 0 || lease.mayGrow()) {  // (another screen is stepped now, or gave its share back)
            // (The memory first, then the lease.)
            if (const int64_t owed = lease.owed(); owed > 0) stock.evictTo(std::max<size_t>(2, step_stock::capacityFor(lease.bytes() - owed, pictureBytes)), shown);
            sizeStock();
            look = true;
        }
        if (!std::exchange(look, false) || aheadOff || !codec || lastDir == 0 || stock.capacity() < step_stock::kMinRefillCapacity) return false;
        const int direction = lastDir;
        int64_t from = shown;
        if (!low(&from) || stock.find(from) == nullptr) return false;
        serving = 0;
        deadline = Clock::now() + kFrameStepTimeout;
        const auto t0 = Clock::now();
        std::optional<Request> mine;  // a step that waits for exactly this
        int decoded = 0;
        const auto poll = [&] { return serveMeanwhile(from, direction, mine); };
        Scan rc = direction > 0 && goesOnTo(from) ? goOn(from, decoded, poll) : Scan::Lost;
        if (rc == Scan::Lost) rc = scan(from, direction, decoded, poll);
        const bool found = rc == Scan::Found;
        if (mine) {  // (it became that step's scan)
            finish(*mine, t0, decoded, true, found);
            VideoFrame out;
            if (found && !interrupted()) fromStock(*mine, out);
            publish(*mine, std::move(out), false);
            return true;
        }
        av_frame_unref(frame);
        av_packet_unref(packet);
        state.holdMs.store(step_stock::kFastestStepMs);
        if (rc == Scan::Cut) {
            aheadOff = Clock::now() >= deadline;
            return true;
        }
        if (!found) {
            aheadOff = true;
            return true;
        }
        scanMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (decoded > 0) pictureMs = scanMs / decoded;
        look = true;
        note("decoded ahead", direction, scanMs, 0.0, decoded, true);
        return true;
    }
    // Few steps are left in the direction of the last one, which ends at `end`.
    bool low(int64_t* end) const {
        int64_t from = shown;
        const size_t left = lastDir > 0 ? stock.runAfter(shown, &from) : stock.runBefore(shown, &from);
        if (end != nullptr) *end = from;
        // (Backward the scan starts at the keyframe before `from`, which may be a keyframe itself.)
        AVStream* stream = input.fmt->streams[source.stream];
        const auto keyAt = [&](int64_t t) {
            const AVIndexEntry* e = avformat_index_get_entry_from_timestamp(stream, t, AVSEEK_FLAG_BACKWARD);
            return e != nullptr && indexEntryTrusted(input.fmt, stream, e) ? e->timestamp : step_stock::kNoKey;
        };
        const int64_t key = keyAt(lastDir > 0 ? from : from - 1);
        const int64_t keyBefore = lastDir > 0 || key == step_stock::kNoKey ? step_stock::kNoKey : keyAt(key - 1);
        const double cost = step_stock::expectedScanMs(from, key, keyBefore, frameTicks(), stock.capacity(), pictureMs, scanMs);
        return step_stock::runsLow(stock.capacity(), lastDir, left, cost) &&
               (lastDir > 0 ? from != runEnd && from != fileEnd : from != fileStart);
    }
    // Between two pictures of workAhead: a step asked for meanwhile is answered from the stock. False: it needs
    // something else, the work ahead ends.
    bool serveMeanwhile(int64_t from, int direction, std::optional<Request>& mine) {
        if (interrupted()) return false;
        if (mine) return true;
        if (lease.owed() > 0) return false;  // (workAhead gives it back first)
        Request req;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (!state.request) return true;
            req = *state.request;
            if (req.direction == 0) return false;
            const bool here = (req.direction < 0 ? stock.neighbourBefore(req.anchor) : stock.neighbourAfter(req.anchor)) != nullptr;
            const bool same = req.anchor == from && (req.direction < 0) == (direction < 0);
            if (!here && !same) return false;
            state.request.reset();
        }
        VideoFrame out;
        if (fromStock(req, out)) {
            publish(req, std::move(out), true);
            // The steps turned round, and what they need now is running out: that comes first.
            return lastDir == direction || !low(nullptr);
        }
        mine = req;
        serving = req.id;
        deadline = req.deadline;
        turnTo(req.anchor, req.direction);
        return true;
    }
    void publish(const Request& req, VideoFrame&& out, bool hit) {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (hit) ++state.stats.hits;
        if (state.stop.load() || state.current.load() != req.id) return;
        state.result = std::move(out);
        state.resultSame = false;
    }
    // Idle with a stock: the memory may be needed elsewhere. (How long to wait before the next look: another
    // screen's claim is answered soon.)
    std::chrono::milliseconds idleWait() const { return std::chrono::milliseconds(lease.bytes() > 0 || lease.claims() ? 50 : 2000); }
    void checkMemory() {
        if (Clock::now() - memoryLook < std::chrono::seconds(2)) return;
        memoryLook = Clock::now();
        if (lease.bytes() > 0 && step_stock::allowedBytes(step_stock::memAvailable(), stockBytes(), step_stock::budgetBytes()) < lease.bytes()) sizeStock();
    }

    // The picture as it is shown: deinterlaced now when its decode-time answer (absorb() in
    // receive()) says so. The scans and the preview kept the raw pictures, so only the shown one
    // pays the deinterlacing work; the comb memory is not fed again (deinterlaceNow).
    const AVFrame* shownFrame(const FrameRef& pic, bool deint, const FrameRef& before) {
        if (!deint) return pic.get();
        return deinterlacer.deinterlaceNow(pic.get(), deintWork, before.get());
    }

    VideoFrame convertPicture(const Picture& picture) {
        VideoFrame out = convert(*shownFrame(picture.first, picture.deintFirst, picture.beforeFirst));
        if (picture.second) {
            VideoFrame second = convert(*shownFrame(picture.second, picture.deintSecond, picture.beforeSecond));
            if (out.width == 0 || second.width == 0) return {};
            joinFrameSequentialPair(out, second, source.rightFirst);
            out = std::move(second);
        }
        return out;
    }

    // Publishes how many pictures the deinterlacer actually worked on (the shown ones) into the
    // shared stats, for the tests.
    void publishDeint() {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.stats.deinterlaced = static_cast<int>(deinterlacer.stats().deinterlaced);
    }

    // Live scrub (direction 0): a picture at or before the anchor, cheaply. A new GOP is entered by a
    // seek to its keyframe, whose first picture is always taken. While the position moves that is all
    // (the CPU only decodes keyframes); a request at rest (`creep`) goes on decoding towards the anchor
    // while kPreviewBudget lasts (a moving one on a cheap clip: kMovingBudget), and a later one in the same GOP further on continues from there without
    // a seek. Nothing new to show (the anchor is the picture already shown, or a moving request in the
    // GOP already shown): an empty result with `same` set.
    VideoFrame preview(const Request& req, bool& same) {
        const auto t0 = Clock::now();
        deadline = req.deadline;
        serving = req.id;
        dropStock();
        if (!open(legacyPreviews() ? kStepThreads : kPreviewThreads)) return {};
        const bool creep = req.creep || legacyPreviews();
        const auto budget = creep ? std::chrono::nanoseconds(kPreviewBudget)
                            : previewKeyCost <= kCheapKey ? std::chrono::nanoseconds(kMovingBudget)
                                                          : std::chrono::nanoseconds(0);
        AVStream* stream = input.fmt->streams[source.stream];
        const AVIndexEntry* key = avformat_index_get_entry_from_timestamp(stream, req.anchor, AVSEEK_FLAG_BACKWARD);
        // (An entry that may only be where the index stops: seek, and look the keyframe up again after.)
        const bool mpeg = isMpegStream(input.fmt);
        const int64_t keyPos = !mpeg && key != nullptr && indexEntryTrusted(input.fmt, stream, key) ? key->pos : -1;
        int64_t halfFrame = 0;
        if (stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0) {
            halfFrame = av_rescale_q(1, av_inv_q(stream->avg_frame_rate), source.timeBase) / 2;
        }
        Picture picture;
        const bool sameGop = (mpeg ? req.anchor == previewAnchor : keyPos >= 0 && keyPos == previewKeyPos) && previewLast != AV_NOPTS_VALUE && !draining &&
                             req.anchor >= previewLast - halfFrame;
        if (sameGop) {
            if (req.anchor <= previewLast + halfFrame || budget.count() == 0) {
                same = true;
                return {};
            }
        } else {
            forgetPreview();
            if (!seekMpegKeyframe(input.fmt, source.stream, req.anchor, [&] { return !interrupted(); }) &&
                avformat_seek_file(input.fmt, source.stream, INT64_MIN, req.anchor, req.anchor, 0) < 0 &&
                avformat_seek_file(input.fmt, source.stream, INT64_MIN, req.anchor, INT64_MAX, 0) < 0) return {};
            avcodec_flush_buffers(codec);
            deinterlacer.jump();
            draining = false;
            // (A damaged or undecodable leading picture, e.g. after an open-GOP keyframe: take the next one.)
            for (int tries = 0; tries < 8 && !picture.first && !interrupted(); ++tries) {
                lastDecoded = AV_NOPTS_VALUE;
                picture = nextPicture();
                if (draining) break;
            }
            if (!picture.first || interrupted()) {
                av_frame_unref(frame);
                return {};
            }
            if (mpeg) {
                previewAnchor = req.anchor;
            } else if (keyPos >= 0) {
                previewKeyPos = keyPos;  // (-1 without an index: every request seeks)
            } else {
                // The seek read this part of the file: the index may cover it now.
                const AVIndexEntry* read = avformat_index_get_entry_from_timestamp(stream, req.anchor, AVSEEK_FLAG_BACKWARD);
                previewKeyPos = read != nullptr && indexEntryTrusted(input.fmt, stream, read) ? read->pos : -1;
            }
            previewLast = picture.timestamp();
            previewKeyCost = Clock::now() - t0;
        }
        while (previewLast < req.anchor - halfFrame && Clock::now() - t0 < budget && !interrupted()) {
            Picture next = nextPicture();
            if (!next.first) {
                previewKeyPos = -1;  // (the end, or a damaged picture: seek again next time)
                previewAnchor = AV_NOPTS_VALUE;
                break;
            }
            previewLast = next.timestamp();
            picture = std::move(next);
        }
        av_frame_unref(frame);
        if (!picture.first) {
            same = !interrupted();  // (no time left for one more picture: the shown one stays)
            return {};
        }
        if (interrupted()) return {};
        return convertPicture(picture);
    }

    VideoFrame convert(const AVFrame& src) {
        VideoFrame out;
        if (!copyVideoToNv12(src, sws, uvPad, out)) return {};
        const AVCodecParameters& par = *input.fmt->streams[source.stream]->codecpar;
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(src.format));
        // HDR tags (docs/HDR_TO_SDR.md section 6): software decode, so the frame's own tag wins.
        AVStream* stream = input.fmt->streams[source.stream];
        const bool dvNoBase = hdrDolbyVisionNoBase(stream);
        if (!hdrTagsReady) {
            hdrTagsReady = true;
            streamHdr = hdrStreamTags(stream->codecpar, stream);
            if (dvNoBase) streamHdr = HdrInfo{};  // not converted, whatever the other tags say
        }
        if (!hdrPeakFixed) {
            hdrPeakFixed = true;
            if (streamHdr.peak == 0) streamHdr.peak = hdrFramePeak(src);
        }
        out.hdr = hdrFrameTags(src, stream->codecpar, streamHdr, false);
        if (dvNoBase) out.hdr = HdrInfo{};  // Dolby Vision without a base layer: never converted
        // The matrix: the frame's tag, else the stream's; untagged, an HDR picture is BT.2020
        // whatever its size (design section 6), else today's guess (10-bit UHD: BT.2020).
        const int guess = desc && desc->comp[0].depth > 8 && (src.width >= 3840 || src.height >= 2160)
            ? static_cast<int>(AVCOL_SPC_BT2020_NCL)
            : static_cast<int>(AVCOL_SPC_BT709);
        out.colorspace = hdrMatrixColorspace(src, &par, streamHdr, guess);
        out.fullRange = (src.color_range != AVCOL_RANGE_UNSPECIFIED ? src.color_range : par.color_range) == AVCOL_RANGE_JPEG;
        out.ptsTicks = videoTimestamp(src);
        out.pts = out.ptsTicks * av_q2d(source.timeBase);
        return out;
    }
};

} // namespace

FrameStepWorker::FrameStepWorker(Source source) : state_(std::make_shared<State>()) {
    std::thread([state = state_, source = std::move(source)] {
        Decoder decoder(source, *state);
        std::unique_lock<std::mutex> lock(state->mutex);
        const auto wanted = [&] { return state->stop.load() || state->request.has_value(); };
        for (;;) {
            if (!wanted()) {
                lock.unlock();
                const bool worked = decoder.workAhead();
                decoder.publishDeint();
                lock.lock();
                if (worked) continue;
                if (!state->cv.wait_for(lock, decoder.idleWait(), wanted)) {
                    lock.unlock();
                    decoder.checkMemory();
                    lock.lock();
                    continue;
                }
            }
            if (state->stop.load()) break;
            const Request req = *state->request;
            state->request.reset();
            lock.unlock();
            bool same = false;
            VideoFrame result = req.direction == 0 ? decoder.preview(req, same) : decoder.decode(req);
            decoder.publishDeint();
            lock.lock();
            if (!state->stop.load() && state->current.load() == req.id) {
                state->result = std::move(result);
                state->resultSame = same;
            }
        }
    }).detach();
}

FrameStepWorker::~FrameStepWorker() {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stop.store(true);
    }
    state_->cv.notify_one();
}

void FrameStepWorker::request(int64_t anchor, int direction, Clock::time_point deadline, bool creep) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->result.reset();
    state_->request = Request{anchor, direction, deadline, creep, state_->current.fetch_add(1) + 1, Clock::now()};
    state_->cv.notify_one();
}

void FrameStepWorker::cancel() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->request.reset();
    state_->result.reset();
    state_->current.fetch_add(1);
}

bool FrameStepWorker::take(VideoFrame& out, bool* same) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->result) return false;
    out = std::move(*state_->result);
    state_->result.reset();
    if (same) *same = state_->resultSame;
    return true;
}

double FrameStepWorker::holdIntervalMs() const { return state_->holdMs.load(); }

FrameStepWorker::Stats FrameStepWorker::stats() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->stats;
}

} // namespace pixelvr
