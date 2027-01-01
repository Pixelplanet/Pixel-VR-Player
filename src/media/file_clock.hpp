// Where a file's own clock starts. A recording cut out of a broadcast (.ts, .m2ts, .mts, .vob) keeps the
// station's times: its first picture may be at 10 minutes or at 14 hours. The player counts from the first
// picture, so whoever seeks by a place in the file adds this, and whoever reports a place takes it off.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
}

namespace pixelvr {

// Ordinary files start a few hundredths of a second in (the encoder's delay, reordered pictures). That is
// no clock of its own: they are left exactly as they are.
inline constexpr double kFileClockMinStart = 0.2;

// An MPEG transport or program stream (.ts, .m2ts, .mts, .vob, .mpg): no list of its keyframes in the file.
inline bool isMpegStream(const AVFormatContext* fmt) {
    return fmt != nullptr && fmt->iformat != nullptr && fmt->iformat->name != nullptr &&
           (std::strcmp(fmt->iformat->name, "mpegts") == 0 || std::strcmp(fmt->iformat->name, "mpeg") == 0);
}

// Seconds; 0 for an ordinary file. Only MPEG transport / program streams and HLS, where the length FFmpeg
// gives is last minus first. MKV and MP4 write a length that can contain the start: shifted, such a file
// would end long before its own length.
inline double fileClockStart(const AVFormatContext* fmt) {
    if (fmt == nullptr || fmt->iformat == nullptr || fmt->iformat->name == nullptr || fmt->start_time == AV_NOPTS_VALUE) return 0.0;
    if (!isMpegStream(fmt) && std::strcmp(fmt->iformat->name, "hls") != 0) return 0.0;
    const double start = static_cast<double>(fmt->start_time) / AV_TIME_BASE;
    return start >= kFileClockMinStart ? start : 0.0;
}

// FFmpeg's seek in such a stream lands on any packet near the target, mostly between two keyframes, and the
// first picture that can be decoded is the next keyframe's: up to a GOP late. This one reads the packets before
// `target` (the stream's own clock), remembers the last keyframe at or before it and goes back to its place.
// False: none found in the time it may take, or `wanted` said no; the file then stands anywhere (seek as usual).
template <class Wanted>
bool seekMpegKeyframe(AVFormatContext* fmt, int stream, int64_t target, const Wanted& wanted) {
    if (!isMpegStream(fmt) || stream < 0 || stream >= static_cast<int>(fmt->nb_streams) || fmt->pb == nullptr ||
        !(fmt->pb->seekable & AVIO_SEEKABLE_NORMAL)) return false;
    const AVStream* st = fmt->streams[stream];
    const int64_t second = av_rescale_q(1, AVRational{1, 1}, st->time_base);
    const int64_t first = st->start_time != AV_NOPTS_VALUE ? st->start_time : INT64_MIN;
    if (second <= 0) return false;
    if (first != INT64_MIN && target < first) target = first;
    AVPacket* pk = av_packet_alloc();
    if (pk == nullptr) return false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    int64_t found = -1;    // the last keyframe with a time stamp of its own
    int64_t untimed = -1;  // and without (small pictures share one): read from there, its time is not known
    bool stop = false;
    for (const int64_t back : {second, 3 * second, 8 * second, 20 * second}) {  // (TV: half a second to two from key to key; some capture boxes: 10 and more)
        const int64_t from = av_sat_sub64(target, back);
        const bool fromStart = first != INT64_MIN && from <= first;
        if (fromStart ? avformat_seek_file(fmt, -1, 0, 0, INT64_MAX, AVSEEK_FLAG_BYTE) < 0
                      : avformat_seek_file(fmt, stream, INT64_MIN, from, from, 0) < 0) continue;
        while (!stop) {
            stop = !wanted() || std::chrono::steady_clock::now() > until;
            if (stop || av_read_frame(fmt, pk) < 0) break;
            bool past = false;
            if (pk->stream_index == stream) {
                const int64_t dts = pk->dts != AV_NOPTS_VALUE ? pk->dts : pk->pts;
                if ((pk->flags & AV_PKT_FLAG_KEY) != 0 && pk->pos >= 0) {
                    if (pk->pts != AV_NOPTS_VALUE) {
                        if (pk->pts <= target) found = pk->pos;
                    } else if (dts != AV_NOPTS_VALUE && dts <= target) {
                        untimed = pk->pos;
                    }
                }
                past = dts != AV_NOPTS_VALUE && dts > target;  // (no later packet is shown before the target)
            }
            av_packet_unref(pk);
            if (past) break;
        }
        if (found >= 0 || stop || fromStart) break;
    }
    av_packet_free(&pk);
    if (found < 0) found = untimed;
    return found >= 0 && wanted() && avformat_seek_file(fmt, -1, found, found, found, AVSEEK_FLAG_BYTE) >= 0;
}

}  // namespace pixelvr
