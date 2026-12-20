// Exercise the real pause / presentation APIs without OpenXR, against a separate straight decode.
#include "app/frame_step_repeat.hpp"
#include "media/media_engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {
using pixelvr::MediaEngine;
using Status = MediaEngine::FrameStepStatus;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Reference {
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<int64_t> stamps;
    size_t repeatedStamps = 0;
    double tick = 0.0;

    ~Reference() {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
    }

    bool decode(const char* path, int streamIndex, bool pairs) {
        if (!packet || !frame || avformat_open_input(&format, path, nullptr, nullptr) < 0 ||
            avformat_find_stream_info(format, nullptr) < 0 || streamIndex < 0 ||
            streamIndex >= static_cast<int>(format->nb_streams)) return false;
        const AVStream* stream = format->streams[streamIndex];
        const AVCodec* dec = pixelvr::softwareDecoderFor(stream->codecpar->codec_id);
        if (!dec) return false;
        codec = avcodec_alloc_context3(dec);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0) return false;
        codec->pkt_timebase = stream->time_base;
        codec->thread_count = 0;
        if (avcodec_open2(codec, dec, nullptr) < 0) return false;
        tick = av_q2d(stream->time_base);

        std::vector<int64_t> raw;
        const auto drain = [&] {
            int rc = 0;
            while ((rc = avcodec_receive_frame(codec, frame)) == 0) {
                const int64_t pts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                    ? frame->best_effort_timestamp : frame->pts;
                if (pts == AV_NOPTS_VALUE || (!raw.empty() && pts < raw.back())) return false;
                raw.push_back(pts);
                av_frame_unref(frame);
            }
            return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF;
        };
        int rc = 0;
        while ((rc = av_read_frame(format, packet)) >= 0) {
            if (packet->stream_index == streamIndex && (avcodec_send_packet(codec, packet) < 0 || !drain())) {
                return false;
            }
            av_packet_unref(packet);
        }
        if (rc != AVERROR_EOF || avcodec_send_packet(codec, nullptr) < 0 || !drain()) return false;
        if (!pairs) stamps = std::move(raw);
        else for (size_t i = 0; i + 1 < raw.size(); i += 2) stamps.push_back(raw[i]);
        const auto end = std::unique(stamps.begin(), stamps.end());
        repeatedStamps = std::distance(end, stamps.end());
        stamps.erase(end, stamps.end());
        return !stamps.empty();
    }
};

struct Consumer {
    pixelvr::VideoFrame cpu;
    pixelvr::DrmVideoFrame gpu;
    int64_t stamp = AV_NOPTS_VALUE;
    int width = 0;
    uint64_t serial = 0;

    bool poll(MediaEngine& media) {
        if (media.needsFrameRelease()) media.confirmFrameRelease();
        if (media.drmActive()) {
            if (!media.latestDrmFrame(gpu)) return false;
            ::close(std::exchange(gpu.fd, -1));
            gpu.keepAlive.reset();
            stamp = gpu.ptsTicks;
            width = gpu.width - gpu.crop[0] - gpu.crop[2];
            serial = gpu.serial;
        } else {
            if (!media.latestFrame(cpu)) return false;
            stamp = cpu.ptsTicks;
            width = cpu.width;
            serial = cpu.serial;
        }
        return true;
    }

    bool wait(MediaEngine& media, bool seek = false) {
        const auto until = Clock::now() + 25s;
        while (Clock::now() < until) {
            if (poll(media) && (!seek || !media.seekPending())) return true;
            const auto status = media.frameStepState().status;
            if (status == Status::ResumeFailed || (!seek && status == Status::Failed)) return false;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }
};

bool check(bool test, const char* message) {
    if (!test) std::cerr << "FAIL: " << message << '\n';
    return test;
}

bool held(MediaEngine& media, Consumer& consumer, std::chrono::milliseconds duration) {
    const auto until = Clock::now() + duration;
    while (Clock::now() < until) {
        if (consumer.poll(media)) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

void reportLatencies(const char* name, const std::vector<double>& values) {
    auto sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const double median = (sorted[(sorted.size() - 1) / 2] + sorted[sorted.size() / 2]) * 0.5;
    std::cout << name << " min/median/max (ms) " << sorted.front() << " / "
              << median << " / " << sorted.back() << '\n';
}

bool run(const char* path, double at, int n, bool pairs, bool edges, int holdMs) {
    std::atomic<uint64_t> audioSamples{0};
    MediaEngine media;
#ifdef PIXELVR_HAVE_PULSE
    media.setAudioSinkForTest([&](const int16_t*, size_t frames) { audioSamples.fetch_add(frames); });
#endif
    media.setFrameSequentialMode(pairs ? 1 : 0);
    if (!check(media.open(path), "could not open video") ||
        !check(media.frameSequential() == pairs, "unexpected frame-sequential mode")) return false;
    media.setPaused(true);
    Reference reference;
    if (!check(reference.decode(path, media.currentVideoStream(), pairs), "straight decode failed")) return false;

    Consumer consumer;
    media.seek(at);
    if (!check(consumer.wait(media, true), "paused seek produced no picture") ||
        !check(held(media, consumer, 70ms), "paused seek delivered extra pictures")) return false;
    const uint64_t pausedSamples = audioSamples.load();
    const auto anchor = std::lower_bound(reference.stamps.begin(), reference.stamps.end(), consumer.stamp);
    if (!check(anchor != reference.stamps.end() && *anchor == consumer.stamp, "anchor absent from straight decode") ||
        !check(anchor - reference.stamps.begin() >= n, "fewer than N frames before the anchor")) return false;
    if (pairs && !check(consumer.width == 2 * reference.codec->width, "a single eye was presented")) return false;
    std::cout << std::fixed << std::setprecision(3) << reference.codec->width << 'x' << reference.codec->height
              << " | distinct reference timestamps " << reference.stamps.size()
              << " | repeated " << reference.repeatedStamps << " | anchor "
              << *anchor * reference.tick << " s | requested " << at << " s\n";

    const auto request = [&](int direction) { return direction < 0 ? media.stepBackward() : media.stepForward(); };
    const auto step = [&](int direction, int64_t expected, std::vector<double>& latencies) {
        const auto t0 = Clock::now();
        const int64_t before = consumer.stamp;
        const uint64_t serial = consumer.serial;
        if (!check(request(direction), "step request was refused") ||
            !check(media.frameStepState().status == Status::Busy && !request(-direction), "busy presses were not ignored") ||
            !check(consumer.wait(media), "step did not deliver a frame")) return false;
        const auto state = media.frameStepState();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        std::cout << (direction < 0 ? "back " : "forward ") << consumer.stamp * reference.tick << " s ("
                  << consumer.stamp << " ticks), expected " << expected << ", " << ms << " ms\n";
        if (!check(consumer.stamp == expected && (direction < 0 ? consumer.stamp < before : consumer.stamp > before),
                   "step skipped, repeated or reversed a reference timestamp") ||
            !check(consumer.serial > serial && state.status == Status::Stepped && state.direction == direction &&
                   media.paused() && std::abs(state.position - expected * reference.tick) <= reference.tick * 0.01,
                   "step state disagrees with presentation") ||
            !check(!pairs || consumer.width == 2 * reference.codec->width, "step presented a single eye")) return false;
        latencies.push_back(ms);
        return true;
    };

    std::vector<double> back, forward;
    auto expected = anchor;
    for (int i = 0; i < n; ++i) if (!step(-1, *--expected, back)) return false;
    for (int i = 0; i < n; ++i) if (!step(1, *++expected, forward)) return false;
    reportLatencies("Backward", back);
    reportLatencies("Forward after backward", forward);
    if (!check(held(media, consumer, 70ms) && audioSamples.load() == pausedSamples,
               "picture or audio advanced without a step")) return false;

    const auto playAt = [&](int64_t stamp) {
        media.setPaused(false);
        if (!check(media.seekPending() && consumer.wait(media) && !media.seekPending(),
                   "Play did not complete its seek on the first presented frame")) return false;
        std::cout << "Play at " << consumer.stamp << " ticks, expected " << stamp << '\n';
        media.setPaused(true);
        return check(consumer.stamp == stamp, "Play did not resume at the stepped frame");
    };

    // Play supersedes a busy request and rejoins at the last frame actually shown.
    const auto resume = std::prev(anchor);
    std::vector<double> transition;
    if (!step(-1, *resume, transition) || !check(media.stepBackward(), "could not start a step before Play")) {
        return false;
    }
    if (!playAt(*resume)) return false;
    std::vector<double> mainForward;
    expected = resume;
    for (int i = 0; i < n && std::next(expected) != reference.stamps.end(); ++i) {
        if (!step(1, *++expected, mainForward)) return false;
    }
    reportLatencies("Forward on playback decoder", mainForward);

    // An ordinary seek supersedes a busy backward step and stays paused.
    if (!check(media.stepBackward(), "could not start the cancellation check")) return false;
    media.seek(at);
    if (!check(consumer.wait(media, true) && consumer.stamp == *anchor &&
               media.frameStepState().status == Status::Idle && held(media, consumer, 70ms),
               "a cancelled step replaced the paused seek's picture")) return false;

    if (edges) {
        for (const int direction : {-1, 1}) {
            const int64_t edge = direction < 0 ? reference.stamps.front() : reference.stamps.back();
            media.seek(edge * reference.tick);
            if (!check(consumer.wait(media, true) && consumer.stamp == edge, "could not seek to boundary") ||
                !check(request(direction), "boundary step was not accepted") ||
                !check(!consumer.wait(media) && media.frameStepState().status == Status::Failed && consumer.stamp == edge,
                       "boundary step did not fail cleanly")) return false;
            if (direction < 0 && (!step(1, reference.stamps[1], transition) ||
                                  !step(-1, edge, transition) || !playAt(edge))) return false;
        }
        // When the container ends beyond the last timestamp and the seek tolerance,
        // a paused seek to that endpoint must settle while holding the old picture.
        const double end = media.duration();
        if (media.frameRate() > 0.0 && end - reference.stamps.back() * reference.tick > 0.5 / media.frameRate()) {
            const uint64_t serial = consumer.serial;
            media.seek(end);
            const auto deadline = Clock::now() + 25s;
            while (media.seekPending() && Clock::now() < deadline) {
                if (!check(!consumer.poll(media), "an earlier frame primed an empty paused seek")) return false;
                std::this_thread::sleep_for(1ms);
            }
            if (!check(!media.seekPending() && media.paused() && consumer.serial == serial,
                       "an empty paused seek did not settle on the held picture")) return false;
        }
    }
    // A held frame button (the dock's controller, app/frame_step_repeat.hpp, on the real clock): the next
    // step is asked for only once the last one is shown, never faster than 10 per second. Every picture
    // must be the exact neighbour, a busy engine must refuse a second request, and nothing may arrive
    // after the hold ends except the one step still running.
    if (holdMs > 0) {
        for (const int direction : {-1, 1}) {
            media.seek(at);
            if (!check(consumer.wait(media, true) && consumer.stamp == *anchor, "could not seek back for the hold")) {
                return false;
            }
            auto at_ = anchor;
            pixelvr::FrameStepRepeat repeat;
            const auto t0 = Clock::now();
            repeat.press(direction, 0, t0);
            int shown = 0;
            bool boundary = false;
            const auto onFrame = [&] {
                const bool past = direction < 0 ? at_ == reference.stamps.begin()
                                                : std::next(at_) == reference.stamps.end();
                if (!check(!past, "a held step went past the clip's edge")) return false;
                at_ = direction < 0 ? std::prev(at_) : std::next(at_);
                ++shown;
                return check(consumer.stamp == *at_, "a held step skipped or repeated a frame");
            };
            while (Clock::now() - t0 < std::chrono::milliseconds(holdMs)) {
                if (consumer.poll(media) && !onFrame()) return false;
                const auto status = media.frameStepState().status;
                if (status == Status::Busy && !check(!request(direction), "a busy engine accepted a held step")) {
                    return false;
                }
                const auto engine = (status == Status::Busy || media.seekPending()) ? pixelvr::FrameStepRepeat::Engine::Busy
                                  : status == Status::Failed ? pixelvr::FrameStepRepeat::Engine::Failed
                                                             : pixelvr::FrameStepRepeat::Engine::Ready;
                const int d = repeat.update(Clock::now(), true, engine);
                if (d != 0 && !check(request(d), "a held step was refused while the engine was idle")) return false;
                if (repeat.dir() == 0) {  // Failed: the clip's edge
                    boundary = repeat.takeFailed();
                    break;
                }
                std::this_thread::sleep_for(1ms);
            }
            const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
            // Released: only the step already running may still arrive.
            const auto until = Clock::now() + 25s;
            while (media.frameStepState().status == Status::Busy && Clock::now() < until) {
                if (consumer.poll(media) && !onFrame()) return false;
                std::this_thread::sleep_for(1ms);
            }
            if (consumer.poll(media) && !onFrame()) return false;
            if (!check(held(media, consumer, 150ms), "pictures kept coming after the hold ended")) return false;
            std::cout << "Hold " << (direction < 0 ? "back" : "forward") << ": " << shown << " steps in " << secs
                      << " s = " << shown / secs << " steps/s" << (boundary ? " (stopped at the clip's edge)" : "")
                      << '\n';
            if (!check(shown / secs <= 10.5 + 1.0 / secs, "a hold stepped faster than 10 per second")) return false;
        }
    }
    std::cout << "PASS: " << 2 * n << " round-trip steps matched straight decode\n";
    return true;
}
} // namespace

int main(int argc, char** argv) {
    bool pairs = false, edges = false;
    long holdMs = 0;
    for (int i = 4; i < argc; ++i) {
        const std::string_view flag(argv[i]);
        if (flag == "--fs3d") pairs = true;
        else if (flag == "--edges") edges = true;
        else if (flag == "--hold" && i + 1 < argc) {
            char* e = nullptr;
            holdMs = std::strtol(argv[++i], &e, 10);
            if (e == argv[i] || *e != '\0' || holdMs < 1 || holdMs > 600000) argc = 0;
        } else argc = 0;
    }
    if (argc < 4) {
        std::cerr << "usage: frame_step_test <video> <pause-seconds> <steps> [--fs3d] [--edges] [--hold <ms>]\n";
        return 2;
    }
    char* end = nullptr;
    const double seconds = std::strtod(argv[2], &end);
    if (end == argv[2] || *end != '\0' || !std::isfinite(seconds) || seconds < 0.0) return 2;
    const long steps = std::strtol(argv[3], &end, 10);
    if (end == argv[3] || *end != '\0' || steps < 1 || steps > 10000) return 2;
    return run(argv[1], seconds, static_cast<int>(steps), pairs, edges, static_cast<int>(holdMs)) ? 0 : 1;
}
