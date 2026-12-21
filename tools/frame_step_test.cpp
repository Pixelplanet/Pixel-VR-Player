// Exercise the real pause / presentation APIs without OpenXR, against a separate straight decode.
#include "app/frame_step_repeat.hpp"
#include "media/media_engine.hpp"
#include "util/power_monitor.hpp"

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
    std::vector<int64_t> keys;  // keyframe timestamps (decode order = presentation order for these)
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
                if (frame->flags & AV_FRAME_FLAG_KEY) keys.push_back(pts);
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
    if (values.empty()) {
        std::cout << name << ": none\n";
        return;
    }
    auto sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const double median = (sorted[(sorted.size() - 1) / 2] + sorted[sorted.size() / 2]) * 0.5;
    const double p95 = sorted[std::min(sorted.size() - 1, static_cast<size_t>(std::ceil(0.95 * sorted.size())) - 1)];
    std::cout << name << " min/median/p95/max (ms) " << sorted.front() << " / "
              << median << " / " << p95 << " / " << sorted.back() << '\n';
}

// --scrub options: where the engine decodes the previews (--hw: the screen's own hardware session only,
// a preview it cannot make fails; --cpu: the software step decoder), a pause between the N scripted
// previews (--pace ms), the drag's length and media speed (--drag-seconds, --speed: media seconds per
// second, back and forth over the clip; default one pass in 2 s), and --power: the system's power
// (PowerMonitor, in this process, nothing written) while paused before the scrub and during the drag.
struct ScrubOptions {
    int mode = 0;
    int paceMs = 0;
    double dragSeconds = 2.0;
    double speed = 0.0;
    bool power = false;
    bool legacy = false;  // --legacy: the software previews as before 2026-12-21 (with --cpu)
    bool quick = false;  // --quick: no dropped and no paused scrub (3 decoder opens per run instead of 6)
};

// Means of PowerMonitor's one-second samples.
struct PowerAverage {
    int n = 0;
    double vph = 0, cpu = 0, gpu = 0, other = 0, cores = 0, app = 0, battery = 0;
    void add(const pixelvr::PowerMonitor::Sample& s) {
        if (!s.valid) return;
        ++n;
        vph += s.vph;
        cpu += s.cpu;
        gpu += s.gpu;
        other += s.other;
        cores += s.cpuCores;
        app += s.appCores;
        battery += s.batteryW;
    }
    void print(const char* what) const {
        if (n == 0) {
            std::cout << "Power " << what << ": no samples (no power rails?)\n";
            return;
        }
        std::cout << std::setprecision(2) << "Power " << what << " (" << n << " s): system " << vph / n << " W, cpu "
                  << cpu / n << " W, gpu " << gpu / n << " W, other (decoder, memory...) " << other / n
                  << " W, battery " << battery / n << " W, busy cores " << cores / n << " (this process " << app / n
                  << ")\n" << std::setprecision(3);
    }
};

// --scrub: the live scrub (MediaEngine::beginScrub / scrubPreview / endScrub) as the dock's timeline drag
// uses it. N previews across the clip and 10 one-second steps, one at a time, each a picture between its
// target's keyframe and the target (nothing new is allowed in the same GOP); then a drag on the real clock
// through LiveScrubThrottle; release with an exact seek that must match the straight decode and play on;
// a dropped scrub that goes back; and a scrub of a paused video that stays paused.
bool runScrub(const char* path, double at, int n, bool pairs, const ScrubOptions& opt) {
    std::atomic<uint64_t> audioSamples{0};
    MediaEngine media;
    media.setScrubPathMode(opt.mode);
    pixelvr::PowerMonitor power;
    if (opt.power) power.start(std::string(), std::string());
#ifdef PIXELVR_HAVE_PULSE
    media.setAudioSinkForTest([&](const int16_t*, size_t frames) { audioSamples.fetch_add(frames); });
#endif
    media.setFrameSequentialMode(pairs ? 1 : 0);
    if (!check(media.open(path), "could not open video")) return false;
    Reference reference;
    if (!check(reference.decode(path, media.currentVideoStream(), pairs), "straight decode failed")) return false;
    const bool hasAudio = !media.audioStreams().empty();
    const double first = reference.stamps.front() * reference.tick;
    const double last = reference.stamps.back() * reference.tick;
    const double frameDur = media.frameRate() > 0.0 ? 1.0 / media.frameRate() : 0.04;
    std::cout << std::fixed << std::setprecision(3) << reference.codec->width << 'x' << reference.codec->height
              << " | " << reference.stamps.size() << " frames, " << reference.keys.size() << " keyframes | "
              << first << " - " << last << " s | audio " << (hasAudio ? "yes" : "no") << '\n';
    Consumer consumer;
    // Every seek reopens the playback decoder: on the Iris hardware decoder never sooner than 1.6 s after
    // the last one (the engine's own gap is 1.5 s; SCRUB_HW_PLAN.md section 8). The screen keeps polling.
    auto lastOpen = Clock::now();
    const auto openGap = [&] {
        while (Clock::now() - lastOpen < 1600ms) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
        lastOpen = Clock::now();
    };
    const auto exactAt = [&](double t) {
        const auto it = std::find_if(reference.stamps.begin(), reference.stamps.end(),
                                     [&](int64_t s) { return s * reference.tick >= t - 0.5 * frameDur; });
        return it == reference.stamps.end() ? reference.stamps.back() : *it;
    };
    // The keyframe a preview at t should show (at or before t; the first one before any).
    const auto keyAt = [&](double t) {
        int64_t k = reference.keys.empty() ? reference.stamps.front() : reference.keys.front();
        for (const int64_t key : reference.keys) if (key * reference.tick <= t + 1e-9) k = key;
        return k;
    };
    const auto waitPlaying = [&](const char* what) {
        const auto until = Clock::now() + 25s;
        int frames = 0;
        int64_t prev = AV_NOPTS_VALUE;
        while (Clock::now() < until && frames < 8) {
            if (consumer.poll(media)) {
                if (prev != AV_NOPTS_VALUE && consumer.stamp <= prev) return check(false, what);
                prev = consumer.stamp;
                ++frames;
            }
            std::this_thread::sleep_for(1ms);
        }
        return check(frames >= 8, what);
    };

    // Playing, then a drag.
    openGap();
    media.seek(at);
    if (!check(consumer.wait(media, true), "the start seek produced no picture")) return false;
    // A clip the playback decoder cannot preroll in time (the ordinary seek's 3 s cap, e.g. 10-bit 7200p60 on
    // the Iris decoder) lands early on every seek, the release's too: then only that is required of it.
    const bool seekCapped = consumer.stamp < exactAt(at);
    if (seekCapped) std::cout << "NOTE: an ordinary seek to " << at << " s lands early on this clip (preroll cap)\n";
    if (!waitPlaying("playback did not start")) return false;
    std::cout << "Decoder: " << media.codecName() << (media.drmActive() ? " (zero-copy)" : "") << '\n';
    PowerAverage pausedPower;
    if (opt.power) {
        // The baseline: the same picture held, paused, nothing decoded.
        media.setPaused(true);
        const auto p0 = Clock::now();
        int sec = 2;
        while (Clock::now() - p0 < 6s) {
            consumer.poll(media);
            if (Clock::now() - p0 >= std::chrono::seconds(sec)) {
                pausedPower.add(power.latest());
                ++sec;
            }
            std::this_thread::sleep_for(11ms);
        }
        pausedPower.print("paused");
        media.setPaused(false);
        if (!waitPlaying("playback did not start again after the power baseline")) return false;
    }
    if (!check(media.beginScrub() && media.scrubbing() && !media.paused(), "beginScrub refused or reported a pause") ||
        !check(!media.stepForward() && !media.stepBackward(), "a frame step was accepted during a scrub")) return false;
    {
        const auto st = media.scrubStats();
        std::cout << "Scrub previews on the " << (media.scrubUsesHardware() ? "hardware session" : "software decoder")
                  << (st.why.empty() ? "" : " (" + st.why + ")") << '\n';
        if (opt.mode == 1 && !check(media.scrubUsesHardware(), "--hw: the hardware path was not chosen")) return false;
        if (opt.mode == 2 && !check(!media.scrubUsesHardware(), "--cpu: the hardware path was chosen")) return false;
    }
    // (What was decoded before the hold may still be presented; nothing after the first preview.)
    std::vector<double> lat;
    int shown = 0, same = 0, failed = 0;
    uint64_t samplesAtFirst = 0;
    // N targets across the clip, then 1 s steps forward from its start (the throttle's smallest move).
    std::vector<double> targets;
    for (int i = 0; i < n; ++i) targets.push_back(first + (last - first) * (i + 1) / n);
    for (int i = 0; i < 10 && first + 0.5 + i <= last; ++i) targets.push_back(first + 0.5 + i);
    double lagSum = 0.0;
    for (size_t i = 0; i < targets.size(); ++i) {
        const double target = targets[i];
        while (media.scrubPreviewBusy()) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
        if (opt.paceMs > 0 && i > 0) {
            const auto until = Clock::now() + std::chrono::milliseconds(opt.paceMs);
            while (Clock::now() < until) {
                consumer.poll(media);
                std::this_thread::sleep_for(1ms);
            }
        }
        consumer.poll(media);  // (anything still due from playback)
        const uint64_t serial = consumer.serial;
        const auto t0 = Clock::now();
        if (!check(media.scrubPreview(target), "a preview was refused while idle") ||
            !check(!media.scrubPreview(target + 1.0), "a second preview was accepted while one runs") ||
            !check(media.frameStepState().status != Status::Busy, "a preview reported itself as a frame step")) {
            return false;
        }
        bool got = false;
        while (media.scrubPreviewBusy() && Clock::now() - t0 < 10s) {
            if (consumer.poll(media)) got = true;
            std::this_thread::sleep_for(1ms);
        }
        if (!got && consumer.poll(media)) got = true;
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (i == 0) samplesAtFirst = audioSamples.load();
        if (!got) {
            const bool sameKey = !media.scrubPreviewFailed();
            (sameKey ? same : failed)++;
            std::cout << "preview " << target << " s: " << (sameKey ? "nothing new" : "FAILED") << ", " << ms
                      << " ms\n";
            continue;
        }
        const int64_t key = keyAt(target);
        const bool known = std::binary_search(reference.stamps.begin(), reference.stamps.end(), consumer.stamp);
        std::cout << "preview " << target << " s -> " << consumer.stamp * reference.tick << " s (its keyframe "
                  << key * reference.tick << "), " << ms << " ms\n";
        if (!check(known && consumer.serial > serial, "a preview showed a picture absent from the straight decode") ||
            !check(consumer.stamp * reference.tick >= key * reference.tick - 0.25 &&
                       consumer.stamp * reference.tick <= target + 0.25,
                   "a preview is outside its target's GOP (keyframe .. target)") ||
            !check(!pairs || consumer.width == 2 * reference.codec->width, "a preview showed a single eye")) return false;
        ++shown;
        lat.push_back(ms);
        lagSum += target - consumer.stamp * reference.tick;
    }
    if (!check(shown >= 1 && failed == 0, "previews failed or none was shown")) return false;
    std::cout << "Previews: " << shown << " shown, " << same << " nothing new, " << failed << " failed, mean lag "
              << lagSum / shown << " s behind the target\n";
    reportLatencies("Preview", lat);

    // A drag on the real clock through the app's throttle (with the path's parameters), polled once per
    // display frame (90 Hz) as the screen does: back and forth over the clip at `speed` media seconds per
    // second, for dragSeconds. Latency is request to the picture taken by the screen.
    {
        const double span = last - first;
        const double speed = opt.speed > 0.0 ? opt.speed : span / 2.0;
        const auto dragFor = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(opt.dragSeconds));
        const auto before = media.scrubStats();
        pixelvr::LiveScrubThrottle throttle;
        int asked = 0, frames = 0, answered = 0;
        std::vector<double> dragLat;
        bool waiting = false;
        Clock::time_point askedAt{};
        PowerAverage dragPower;
        int sec = 1;
        bool hw = media.scrubUsesHardware();
        const auto t0 = Clock::now();
        throttle.begin(media.position(), t0);
        for (auto now = t0; now - t0 < dragFor; now = Clock::now()) {
            if (consumer.poll(media)) {
                ++frames;
                if (waiting) dragLat.push_back(std::chrono::duration<double, std::milli>(now - askedAt).count());
                waiting = false;
            }
            const bool busy = media.scrubPreviewBusy();
            if (waiting && !busy) {
                waiting = false;  // (nothing new, or failed)
                ++answered;
            }
            const double el = std::chrono::duration<double>(now - t0).count();
            double pos = std::fmod(el * speed, 2.0 * span);
            if (pos > span) pos = 2.0 * span - pos;
            const double target = first + pos;
            hw = media.scrubUsesHardware();
            throttle.setParams(hw ? pixelvr::LiveScrubThrottle::kHardware
                               : opt.legacy ? pixelvr::LiveScrubThrottle::Params{1.0, 90ms, 0.0, 0ms}
                                            : pixelvr::LiveScrubThrottle::kSoftware);
            if (throttle.due(target, now, busy) && media.scrubPreview(target)) {
                throttle.requested(target, now);
                ++asked;
                waiting = true;
                askedAt = now;
            }
            if (opt.power && now - t0 >= std::chrono::seconds(sec)) {
                dragPower.add(power.latest());
                ++sec;
            }
            std::this_thread::sleep_for(11ms);
        }
        while (media.scrubPreviewBusy()) {
            if (consumer.poll(media)) ++frames;
            std::this_thread::sleep_for(1ms);
        }
        if (consumer.poll(media)) ++frames;
        const auto after = media.scrubStats();
        std::cout << "Drag " << opt.dragSeconds << " s at " << speed << " s/s over " << span << " s on the "
                  << (hw ? "hardware session" : "software decoder") << ": " << asked << " previews asked, " << frames
                  << " pictures shown = " << frames * 2.0 / opt.dragSeconds << " per 2 s, " << answered
                  << " nothing new; " << (after.stale - before.stale) << " stale, " << (after.pushes - before.pushes)
                  << " pushes, " << (after.handedOver - before.handedOver) << " handed to software"
                  << (after.why.empty() ? "" : " (" + after.why + ")") << '\n';
        reportLatencies("Drag preview", dragLat);
        if (opt.power) {
            pausedPower.print("paused (baseline)");
            dragPower.print("while scrubbing");
        }
        if (!check(frames >= 1, "the drag showed no picture")) return false;
        if (opt.mode == 1 && !check(after.handedOver == 0 && hw, "--hw: previews left the hardware session")) return false;
    }
    if (hasAudio && !check(audioSamples.load() - samplesAtFirst <= 48000 / 5, "sound played during the scrub")) {
        return false;
    }

    // Release: the exact seek, then playback goes on (sound too).
    const double release = std::min(at, last);
    const int64_t want = exactAt(release);
    openGap();
    const auto r0 = Clock::now();
    media.endScrub(release);
    if (!check(!media.scrubbing() && !media.paused(), "endScrub left the engine held or paused") ||
        !check(consumer.wait(media, true), "the release seek produced no picture")) return false;
    std::cout << "Release at " << release << " s -> " << consumer.stamp * reference.tick << " s, expected "
              << want * reference.tick << " (" << std::chrono::duration<double, std::milli>(Clock::now() - r0).count()
              << " ms)\n";
    if (!check(consumer.stamp == want || (seekCapped && consumer.stamp < want && consumer.stamp >= keyAt(release)),
               "the release seek does not match the straight decode")) return false;
    const uint64_t samplesAtRelease = audioSamples.load();
    if (!waitPlaying("playback did not go on after the release")) return false;
    if (hasAudio) {
        std::this_thread::sleep_for(300ms);
        if (!check(audioSamples.load() > samplesAtRelease, "no sound after the release")) return false;
    }

    if (opt.quick) {
        std::cout << "PASS: live scrub (quick)\n";
        return true;
    }
    // A dropped scrub (a panel opened over it): back to where it began, playing.
    const double before = media.position();
    if (!check(media.beginScrub(), "second beginScrub refused")) return false;
    if (media.scrubPreview(std::fmod(before + 0.5 * (last - first), last - first) + first)) {
        while (media.scrubPreviewBusy()) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
        consumer.poll(media);
    }
    openGap();
    media.endScrub(-1.0);
    if (!check(consumer.wait(media, true) &&
                   (std::abs(consumer.stamp * reference.tick - before) <= 3 * frameDur + 0.05 ||
                    (seekCapped && consumer.stamp >= keyAt(before) && consumer.stamp * reference.tick <= before)),
               "a dropped scrub did not go back to where it began") ||
        !waitPlaying("playback did not go on after a dropped scrub")) return false;
    std::cout << "Dropped scrub: back at " << consumer.stamp * reference.tick << " s (began " << before << ")\n";

    // Paused: the scrub keeps it paused, the release is exact and still paused.
    media.setPaused(true);
    openGap();
    media.seek(at);
    if (!check(consumer.wait(media, true), "paused seek produced no picture")) return false;
    if (!check(media.beginScrub() && media.paused(), "a paused scrub did not report paused")) return false;
    for (const double f : {0.25, 0.75}) {
        if (!check(media.scrubPreview(first + (last - first) * f), "paused preview refused")) return false;
        while (media.scrubPreviewBusy()) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
        consumer.poll(media);
    }
    const double release2 = first + (last - first) * 0.5;
    openGap();
    media.endScrub(release2);
    if (!check(consumer.wait(media, true) &&
                   (consumer.stamp == exactAt(release2) || (seekCapped && consumer.stamp >= keyAt(release2))) &&
                   media.paused() &&
                   held(media, consumer, 150ms),
               "a paused scrub's release is not exact or did not stay paused")) return false;
    std::cout << "Paused release at " << release2 << " s -> " << consumer.stamp * reference.tick << " s\n";
    std::cout << "PASS: live scrub\n";
    return true;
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
    bool pairs = false, edges = false, scrub = false;
    long holdMs = 0;
    ScrubOptions scrubOpt;
    const auto number = [&](int& i, double lo, double hi, double& out) {
        if (i + 1 >= argc) return false;
        char* e = nullptr;
        out = std::strtod(argv[++i], &e);
        return e != argv[i] && *e == '\0' && std::isfinite(out) && out >= lo && out <= hi;
    };
    for (int i = 4; i < argc; ++i) {
        const std::string_view flag(argv[i]);
        double v = 0.0;
        if (flag == "--fs3d") pairs = true;
        else if (flag == "--edges") edges = true;
        else if (flag == "--scrub") scrub = true;
        else if (flag == "--hw") scrubOpt.mode = 1;
        else if (flag == "--cpu") scrubOpt.mode = 2;
        else if (flag == "--power") scrubOpt.power = true;
        else if (flag == "--quick") scrubOpt.quick = true;
        else if (flag == "--legacy") {
            scrubOpt.legacy = true;
            setenv("PIXELVR_SCRUB_CPU_LEGACY", "1", 1);
        }
        else if (flag == "--drag-seconds") {
            if (number(i, 0.5, 600.0, v)) scrubOpt.dragSeconds = v;
            else argc = 0;
        } else if (flag == "--speed") {
            if (number(i, 0.1, 1000.0, v)) scrubOpt.speed = v;
            else argc = 0;
        } else if (flag == "--pace") {
            if (number(i, 0.0, 60000.0, v)) scrubOpt.paceMs = static_cast<int>(v);
            else argc = 0;
        } else if (flag == "--hold" && i + 1 < argc) {
            char* e = nullptr;
            holdMs = std::strtol(argv[++i], &e, 10);
            if (e == argv[i] || *e != '\0' || holdMs < 1 || holdMs > 600000) argc = 0;
        } else argc = 0;
    }
    if (argc < 4) {
        std::cerr << "usage: frame_step_test <video> <pause-seconds> <steps> [--fs3d] [--edges] [--hold <ms>]\n"
                     "       frame_step_test <video> <release-seconds> <previews> --scrub [--fs3d] [--hw | --cpu]\n"
                     "                       [--pace <ms>] [--drag-seconds <s>] [--speed <media s per s>] [--power] [--quick] [--legacy]\n";
        return 2;
    }
    char* end = nullptr;
    const double seconds = std::strtod(argv[2], &end);
    if (end == argv[2] || *end != '\0' || !std::isfinite(seconds) || seconds < 0.0) return 2;
    const long steps = std::strtol(argv[3], &end, 10);
    if (end == argv[3] || *end != '\0' || steps < 1 || steps > 10000) return 2;
    if (scrub) return runScrub(argv[1], seconds, static_cast<int>(steps), pairs, scrubOpt) ? 0 : 1;
    return run(argv[1], seconds, static_cast<int>(steps), pairs, edges, static_cast<int>(holdMs)) ? 0 : 1;
}
