#include "media/frame_step.hpp"

#include "media/keyframe_feed.hpp"
#include "media/side_media_source.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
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
};

void freeFrame(AVFrame* frame) { av_frame_free(&frame); }
using FrameRef = std::unique_ptr<AVFrame, decltype(&freeFrame)>;

struct Picture {
    FrameRef first{nullptr, freeFrame};
    FrameRef second{nullptr, freeFrame};

    int64_t timestamp() const { return first ? videoTimestamp(*first) : AV_NOPTS_VALUE; }
};

struct Decoder {
    SideMediaSource input;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    std::vector<uint8_t> uvPad;
    const FrameStepWorker::Source& source;
    const std::atomic<bool>& stop;
    Clock::time_point deadline{};
    int64_t lastDecoded = AV_NOPTS_VALUE;
    bool draining = false;
    // The scan for a predecessor also decodes the anchor. Keep that one picture so
    // a forward step can use it and then continue decoding along the same GOP.
    int64_t cursor = AV_NOPTS_VALUE;
    Picture lookahead;
    // Live scrub: the index entry (byte position) of the GOP the decoder is in, and its newest picture.
    int64_t previewKeyPos = -1;
    int64_t previewLast = AV_NOPTS_VALUE;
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

    Decoder(const FrameStepWorker::Source& source, const std::atomic<bool>& stop) : source(source), stop(stop) {}
    ~Decoder() {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&codec);
        sws_freeContext(sws);
    }

    bool interrupted() const { return stop.load(std::memory_order_relaxed) || Clock::now() >= deadline; }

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
        lookahead = {};
        cursor = AV_NOPTS_VALUE;
        previewKeyPos = -1;
        previewLast = AV_NOPTS_VALUE;
        draining = false;
        const AVStream* stream = input.fmt->streams[source.stream];
        const AVCodec* dec = softwareDecoderFor(source.codec);
        if (!dec) return false;
        codec = avcodec_alloc_context3(dec);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
            avcodec_free_context(&codec);
            return false;
        }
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

    bool openInput() {
        const auto interrupt = [](void* opaque) -> int { return static_cast<Decoder*>(opaque)->interrupted(); };
        // Read container headers only. Stream-info probing can pick a decoder from the global registry.
        if (!packet || !frame || !input.open(source.path, interrupt, this) || !input.fmt->pb ||
            !(input.fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) ||
            source.stream >= static_cast<int>(input.fmt->nb_streams)) return false;
        for (unsigned i = 0; i < input.fmt->nb_streams; ++i) {
            if (static_cast<int>(i) != source.stream) input.fmt->streams[i]->discard = AVDISCARD_ALL;
        }
        const AVStream* stream = input.fmt->streams[source.stream];
        return stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && stream->codecpar->codec_id == source.codec &&
               av_cmp_q(stream->time_base, source.timeBase) == 0;
    }

    bool receive() {
        while (!interrupted()) {
            const int rc = avcodec_receive_frame(codec, frame);
            if (rc == 0) {
                const int64_t pts = videoTimestamp(*frame);
                if (frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT) || pts == AV_NOPTS_VALUE ||
                    (lastDecoded != AV_NOPTS_VALUE && pts < lastDecoded)) return false;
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
        if (source.pairFps <= 0.0) return receive() ? Picture{clone()} : Picture{};
        const auto index = [&](int64_t ts) {
            return frameSequentialIndex(ts * av_q2d(source.timeBase), source.pairStart, source.pairFps);
        };
        FrameRef first{nullptr, freeFrame};
        while (receive()) {
            const long long i = index(lastDecoded);
            if (i % 2 == 0) {
                first = clone();
                if (!first) break;
            } else if (first && index(videoTimestamp(*first)) == i - 1 &&
                       first->width == frame->width && first->height == frame->height) {
                auto second = clone();
                if (second) return {std::move(first), std::move(second)};
                break;
            }
        }
        return {};
    }

    Picture nextAfter(int64_t anchor) {
        for (Picture picture = nextPicture(); picture.first; picture = nextPicture()) {
            if (picture.timestamp() > anchor) return picture;
        }
        return {};
    }

    // Accept a result only when the scan actually reaches the anchor as a complete picture.
    Picture scan(const Request& req) {
        Picture previous;
        while (true) {
            Picture current = nextPicture();
            const int64_t pts = current.timestamp();
            if (!current.first || pts > req.anchor) return {};
            if (pts == req.anchor) {
                if (req.direction > 0) return nextAfter(req.anchor);
                if (previous.first) lookahead = std::move(current);
                return previous;
            }
            if (req.direction < 0 && pts != previous.timestamp()) previous = std::move(current);
        }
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
        lookahead = {};
        cursor = AV_NOPTS_VALUE;
        if (!open(legacyPreviews() ? kStepThreads : kPreviewThreads)) return {};
        const bool creep = req.creep || legacyPreviews();
        const auto budget = creep ? std::chrono::nanoseconds(kPreviewBudget)
                            : previewKeyCost <= kCheapKey ? std::chrono::nanoseconds(kMovingBudget)
                                                          : std::chrono::nanoseconds(0);
        AVStream* stream = input.fmt->streams[source.stream];
        const AVIndexEntry* key = avformat_index_get_entry_from_timestamp(stream, req.anchor, AVSEEK_FLAG_BACKWARD);
        // (An entry that may only be where the index stops: seek, and look the keyframe up again after.)
        const int64_t keyPos = key != nullptr && indexEntryTrusted(input.fmt, stream, key) ? key->pos : -1;
        int64_t halfFrame = 0;
        if (stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0) {
            halfFrame = av_rescale_q(1, av_inv_q(stream->avg_frame_rate), source.timeBase) / 2;
        }
        Picture picture;
        const bool sameGop = keyPos >= 0 && keyPos == previewKeyPos && previewLast != AV_NOPTS_VALUE && !draining &&
                             req.anchor >= previewLast - halfFrame;
        if (sameGop) {
            if (req.anchor <= previewLast + halfFrame || budget.count() == 0) {
                same = true;
                return {};
            }
        } else {
            previewKeyPos = -1;
            previewLast = AV_NOPTS_VALUE;
            if (avformat_seek_file(input.fmt, source.stream, INT64_MIN, req.anchor, req.anchor, 0) < 0 &&
                avformat_seek_file(input.fmt, source.stream, INT64_MIN, req.anchor, INT64_MAX, 0) < 0) return {};
            avcodec_flush_buffers(codec);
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
            if (keyPos >= 0) {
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
        VideoFrame out = convert(*picture.first);
        if (picture.second) {
            VideoFrame second = convert(*picture.second);
            if (out.width == 0 || second.width == 0) return {};
            joinFrameSequentialPair(out, second, source.rightFirst);
            out = std::move(second);
        }
        return out;
    }

    VideoFrame decode(const Request& req) {
        deadline = req.deadline;
        previewKeyPos = -1;  // (the stream position moved: the next preview seeks again)
        previewLast = AV_NOPTS_VALUE;
        if (!open(kStepThreads)) return {};
        previewKeyPos = -1;  // (open() may have reset them with a new codec)
        previewLast = AV_NOPTS_VALUE;
        Picture picture;
        if (req.direction > 0 && cursor == req.anchor) {
            picture = lookahead.first ? std::exchange(lookahead, Picture{}) : nextAfter(req.anchor);
        } else {
            lookahead = {};
            // A keyframe can be indexed by DTS rather than PTS, so even the closed upper bound
            // can land too late. Keep widening the seek, with the last try up to 64 seconds earlier.
            for (int backoff = 0; backoff <= 64 && !interrupted(); backoff = backoff == 0 ? 1 : backoff * 2) {
                const int64_t distance = backoff ? av_rescale_q(backoff, AVRational{1, 1}, source.timeBase)
                                                 : req.direction < 0 ? 1 : 0;
                const int64_t bound = av_sat_sub64(req.anchor, distance);
                if (avformat_seek_file(input.fmt, source.stream, INT64_MIN, bound, bound, 0) < 0) continue;
                avcodec_flush_buffers(codec);
                lastDecoded = AV_NOPTS_VALUE;
                draining = false;
                picture = scan(req);
                if (picture.first) break;
            }
        }
        av_frame_unref(frame);
        av_packet_unref(packet);
        cursor = AV_NOPTS_VALUE;
        if (!picture.first || interrupted()) return {};
        VideoFrame out = convert(*picture.first);
        if (picture.second) {
            VideoFrame second = convert(*picture.second);
            if (out.width == 0 || second.width == 0) return {};
            joinFrameSequentialPair(out, second, source.rightFirst);
            out = std::move(second);
        }
        if (out.width > 0) cursor = out.ptsTicks;
        return out;
    }

    VideoFrame convert(const AVFrame& src) {
        VideoFrame out;
        if (!copyVideoToNv12(src, sws, uvPad, out)) return {};
        const auto tagged = [](AVColorSpace cs) { return cs != AVCOL_SPC_UNSPECIFIED && cs != AVCOL_SPC_RESERVED; };
        const AVCodecParameters& par = *input.fmt->streams[source.stream]->codecpar;
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(src.format));
        out.colorspace = tagged(src.colorspace) ? src.colorspace : tagged(par.color_space) ? par.color_space
            : desc && desc->comp[0].depth > 8 && (src.width >= 3840 || src.height >= 2160) ? AVCOL_SPC_BT2020_NCL
                                                                                         : AVCOL_SPC_BT709;
        out.fullRange = (src.color_range != AVCOL_RANGE_UNSPECIFIED ? src.color_range : par.color_range) == AVCOL_RANGE_JPEG;
        out.ptsTicks = videoTimestamp(src);
        out.pts = out.ptsTicks * av_q2d(source.timeBase);
        return out;
    }
};

} // namespace

struct FrameStepWorker::State {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> stop{false};
    std::optional<Request> request;
    std::optional<VideoFrame> result;
    bool resultSame = false;
};

FrameStepWorker::FrameStepWorker(Source source) : state_(std::make_shared<State>()) {
    std::thread([state = state_, source = std::move(source)] {
        Decoder decoder(source, state->stop);
        std::unique_lock<std::mutex> lock(state->mutex);
        for (;;) {
            state->cv.wait(lock, [&] { return state->stop.load() || state->request.has_value(); });
            if (state->stop.load()) break;
            const Request req = *state->request;
            state->request.reset();
            lock.unlock();
            bool same = false;
            VideoFrame result = req.direction == 0 ? decoder.preview(req, same) : decoder.decode(req);
            lock.lock();
            if (!state->stop.load()) {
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
    state_->request = Request{anchor, direction, deadline, creep};
    state_->cv.notify_one();
}

bool FrameStepWorker::take(VideoFrame& out, bool* same) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->result) return false;
    out = std::move(*state_->result);
    state_->result.reset();
    if (same) *same = state_->resultSame;
    return true;
}

} // namespace pixelvr
