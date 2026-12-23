// Exercise the real pause / presentation APIs without OpenXR, against a separate straight decode.
#include "app/frame_step_repeat.hpp"
#include "media/dmabuf_copy.hpp"
#include "media/media_engine.hpp"
#include "media/step_stock.hpp"
#include "util/power_monitor.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
}

namespace {
using pixelvr::MediaEngine;
using Status = MediaEngine::FrameStepStatus;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// A 64-bit FNV-1a hash of a picture's visible 8-bit Y, U and V samples (in that order, row by row), the same
// for a planar 4:2:0 frame and the engine's NV12 copy, so a stepped picture is compared pixel for pixel
// with the straight software decode (--checksum).
struct PlaneHash {
    uint64_t h = 1469598103934665603ull;
    void add(const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
    }
    void add(uint8_t v) {
        h ^= v;
        h *= 1099511628211ull;
    }
};
uint64_t hashPlanar(const AVFrame& f) {
    PlaneHash ph;
    for (int y = 0; y < f.height; ++y) ph.add(f.data[0] + static_cast<ptrdiff_t>(y) * f.linesize[0], static_cast<size_t>(f.width));
    for (int plane = 1; plane <= 2; ++plane) {
        for (int y = 0; y < f.height / 2; ++y) {
            ph.add(f.data[plane] + static_cast<ptrdiff_t>(y) * f.linesize[plane], static_cast<size_t>(f.width / 2));
        }
    }
    return ph.h;
}
uint64_t hashNv12(const pixelvr::VideoFrame& f) {
    PlaneHash ph;
    ph.add(f.y.data(), f.y.size());
    for (int k = 0; k < 2; ++k) {
        for (int y = 0; y < f.height / 2; ++y) {
            const uint8_t* row = f.uv.data() + static_cast<size_t>(y) * f.width;
            for (int x = 0; x < f.width / 2; ++x) ph.add(row[2 * x + k]);
        }
    }
    return ph.h;
}

struct Reference {
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<int64_t> stamps;
    std::vector<int64_t> keys;  // keyframe timestamps (decode order = presentation order for these)
    size_t repeatedStamps = 0;
    double tick = 0.0;
    bool hashing = false;                  // --checksum: hashes of every distinct timestamp (its first picture)
    bool hashable = true;                  // 8-bit planar 4:2:0 output (else no hashes)
    std::map<int64_t, uint64_t> hashes;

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
                if (hashing) {
                    if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) hashable = false;
                    else if (hashes.find(pts) == hashes.end()) hashes[pts] = hashPlanar(*frame);
                }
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
    bool hashing = false;  // --checksum: hash every CPU picture taken
    bool hashed = false;   // the last picture was hashed (a CPU copy)
    uint64_t hash = 0;

    bool poll(MediaEngine& media) {
        if (media.needsFrameRelease()) media.confirmFrameRelease();
        if (media.drmActive()) {
            if (!media.latestDrmFrame(gpu)) return false;
            const bool mapped = hashing && hashDmabuf();
            ::close(std::exchange(gpu.fd, -1));
            gpu.keepAlive.reset();
            stamp = gpu.ptsTicks;
            width = gpu.width - gpu.crop[0] - gpu.crop[2];
            serial = gpu.serial;
            hashed = mapped;
        } else {
            if (!media.latestFrame(cpu)) return false;
            stamp = cpu.ptsTicks;
            width = cpu.width;
            serial = cpu.serial;
            hashed = hashing && !cpu.y.empty();
            if (hashed) hash = hashNv12(cpu);
        }
        return true;
    }

    // (--map: the dma-buf read by the CPU, NV12 only.)
    bool hashDmabuf() {
        if (gpu.fourcc != 0x3231564e || gpu.size <= 0) return false;
        void* p = ::mmap(nullptr, static_cast<size_t>(gpu.size), PROT_READ, MAP_SHARED, gpu.fd, 0);
        if (p == MAP_FAILED) return false;
        const int w = gpu.width - gpu.crop[0] - gpu.crop[2], h = gpu.height - gpu.crop[1] - gpu.crop[3];
        pixelvr::VideoFrame f;
        f.width = w;
        f.height = h;
        for (int y = 0; y < h; ++y) {
            const auto* row = static_cast<const uint8_t*>(p) + gpu.offset[0] + static_cast<ptrdiff_t>(y) * gpu.pitch[0];
            f.y.insert(f.y.end(), row, row + w);
        }
        for (int y = 0; y < h / 2; ++y) {
            const auto* row = static_cast<const uint8_t*>(p) + gpu.offset[1] + static_cast<ptrdiff_t>(y) * gpu.pitch[1];
            f.uv.insert(f.uv.end(), row, row + w);
        }
        ::munmap(p, static_cast<size_t>(gpu.size));
        hash = hashNv12(f);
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

// Step mode options (FRAME_STEP_HW_PLAN.md section 10.2): where the engine steps (--hw: the screen's own
// hardware session only, a step it cannot make fails; --cpu: the software step decoder as before), pixel
// checks against the straight decode (--checksum: the engine copies 8-bit pictures to the CPU instead of
// handing dma-bufs, so they can be hashed), --mixed <seed> (200 random steps, each checked), --probe (one
// back and one forward step with the session's numbers, nothing else), --power (rail power while holding).
struct StepOptions {
    int mode = 0;
    bool checksum = false;
    long mixedSeed = -1;
    bool probe = false;
    bool power = false;
    bool copies = false;   // --copies: the stock must be zero-copy pictures copied on the GPU (DmabufCopier)
    bool map = false;      // --map: zero-copy pictures are checked too, through a CPU mapping of the dma-buf
};

void printStepStats(const char* when, const MediaEngine& media) {
    const auto st = media.stepStats();
    std::cout << "Step stats " << when << ": " << (st.hardware ? "hardware session" : "software") << ", " << st.steps
              << " hw steps (" << st.windowHits << " from the window, " << st.scans << " scans, slowest " << st.maxScanMs
              << " ms), fed " << st.fed << ", stale " << st.stale << ", pushes " << st.pushes << ", edges " << st.edges
              << ", handed to software " << st.handedOver << ", Play in place " << st.playsInPlace << " / by seek "
              << st.playsBySeek << (st.playWhy.empty() ? "" : " (" + st.playWhy + ")") << ", hw opens " << media.decoderOpenCount()
              << (st.why.empty() ? "" : " (" + st.why + ")") << "; refills " << st.refills << ", stock " << st.stock << " (at most "
              << st.stockPeak << ", " << st.stockPeakBytes / pixelvr::step_stock::kMiB << " MB); software " << st.software.hits
              << " from the stock, " << st.software.scans << " scans, " << st.software.refills << " refills, stock "
              << st.software.stock << " (at most " << st.software.stockPeak << ", "
              << st.software.stockPeakBytes / pixelvr::step_stock::kMiB << " MB)\n";
}

// Play, and what it did (docs/FRAME_STEP.md "Play after hardware steps"). Plain: no step came before it.
enum class PlayKind { Plain, InPlace, Seek };
PlayKind pressPlay(MediaEngine& media) {
    const bool hw = media.stepUsesHardware();
    const auto before = media.stepStats();
    media.setPaused(false);
    if (!hw) return media.seekPending() ? PlayKind::Seek : PlayKind::Plain;
    // (The decode thread decides, within a packet's time.)
    const auto until = Clock::now() + 5s;
    while (Clock::now() < until) {
        const auto st = media.stepStats();
        if (st.playsInPlace > before.playsInPlace) return PlayKind::InPlace;
        if (st.playsBySeek > before.playsBySeek) return PlayKind::Seek;
        std::this_thread::sleep_for(200us);
    }
    std::cout << "(Play after hardware steps: no decision)\n";
    return PlayKind::Plain;
}

bool run(const char* path, double at, int n, bool pairs, bool edges, int holdMs, const StepOptions& opt) {
    std::atomic<uint64_t> audioSamples{0};
    if (opt.checksum) unsetenv("PIXELVR_DRM_PRIME");  // (8-bit hardware pictures come as NV12 copies)
    MediaEngine media;
    media.setStepPathMode(opt.mode);
    pixelvr::PowerMonitor power;
    if (opt.power) power.start(std::string(), std::string());
#ifdef PIXELVR_HAVE_PULSE
    media.setAudioSinkForTest([&](const int16_t*, size_t frames) { audioSamples.fetch_add(frames); });
#endif
    media.setFrameSequentialMode(pairs ? 1 : 0);
    if (!check(media.open(path), "could not open video") ||
        !check(media.frameSequential() == pairs, "unexpected frame-sequential mode")) return false;
    media.setPaused(true);
    Reference reference;
    reference.hashing = opt.checksum && !pairs;
    if (!check(reference.decode(path, media.currentVideoStream(), pairs), "straight decode failed")) return false;
    if (opt.checksum) {
        if (!check(reference.hashable && !reference.hashes.empty(), "--checksum: the straight decode is not 8-bit 4:2:0")) return false;
        size_t distinct = 0;
        uint64_t prev = 0;
        for (size_t i = 0; i < reference.stamps.size(); ++i) {
            const uint64_t h = reference.hashes[reference.stamps[i]];
            if (i == 0 || h != prev) ++distinct;
            prev = h;
        }
        std::cout << "Checksums: " << distinct << " of " << reference.stamps.size()
                  << " neighbouring pictures differ (the hash tells them apart)\n";
        if (!check(distinct * 10 >= reference.stamps.size() * 9, "--checksum: too many neighbours look alike for the hash to tell")) {
            return false;
        }
    }

    Consumer consumer;
    consumer.hashing = opt.checksum;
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
              << " | repeated " << reference.repeatedStamps << " | keyframes " << reference.keys.size() << " | anchor "
              << *anchor * reference.tick << " s | requested " << at << " s\n";
    std::cout << "Decoder: " << media.codecName() << (media.drmActive() ? " (zero-copy)" : "") << '\n';
    if (opt.checksum && !check(media.codecName().find("(hw)") != std::string::npos || opt.mode == 2,
                               "--checksum: the engine does not decode on the hardware")) return false;
    // The hardware session is opened once for the file and once per seek; stepping opens nothing.
    uint32_t opens = media.decoderOpenCount();
    const auto noNewOpens = [&](const char* what) {
        if (opt.mode != 1) return true;
        const auto st = media.stepStats();
        return check(media.decoderOpenCount() == opens && st.handedOver == 0, what);
    };

    const auto request = [&](int direction) { return direction < 0 ? media.stepBackward() : media.stepForward(); };
    const auto pictureMatches = [&](int64_t expected) {
        if (!opt.checksum) return true;
        if (!check(consumer.hashed, "--checksum: a stepped picture came as a dma-buf (no CPU copy to compare)")) return false;
        const auto it = reference.hashes.find(expected);
        return check(it != reference.hashes.end() && it->second == consumer.hash,
                     "a stepped picture differs from the straight decode's picture at its timestamp");
    };
    bool quiet = false;  // (--mixed: one line per 20 steps)
    const auto step = [&](int direction, int64_t expected, std::vector<double>& latencies) {
        const auto t0 = Clock::now();
        const int64_t before = consumer.stamp;
        const uint64_t serial = consumer.serial;
        if (!request(direction)) printStepStats("at the refusal", media);
        else if (!check(media.frameStepState().status == Status::Busy, "a step request did not start")) return false;
        if (!check(media.frameStepState().status == Status::Busy, "step request was refused") ||
            !check(media.frameStepState().status == Status::Busy && !request(direction), "a second step was accepted while one runs") ||
            !check(consumer.wait(media), "step did not deliver a frame")) return false;
        const auto state = media.frameStepState();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (!quiet) {
            std::cout << (direction < 0 ? "back " : "forward ") << consumer.stamp * reference.tick << " s ("
                      << consumer.stamp << " ticks), expected " << expected << ", " << ms << " ms"
                      << (media.stepUsesHardware() ? " [hw]" : media.drmActive() ? "" : " [cpu]") << '\n';
        }
        if (!check(consumer.stamp == expected && (direction < 0 ? consumer.stamp < before : consumer.stamp > before),
                   "step skipped, repeated or reversed a reference timestamp") ||
            !check(consumer.serial > serial && state.status == Status::Stepped && state.direction == direction &&
                   media.paused() && std::abs(state.position - expected * reference.tick) <= reference.tick * 0.01,
                   "step state disagrees with presentation") ||
            !check(!pairs || consumer.width == 2 * reference.codec->width, "step presented a single eye") ||
            !pictureMatches(expected)) return false;
        latencies.push_back(ms);
        return true;
    };

    std::vector<double> back, forward;
    auto expected = anchor;
    if (opt.probe) {
        // Stage 0 (FRAME_STEP_HW_PLAN.md section 11): one jump back and one step forward, with the numbers.
        printStepStats("before", media);
        if (!step(-1, *--expected, back)) return false;
        printStepStats("after one back step", media);
        if (!step(1, *++expected, forward)) return false;
        printStepStats("after one forward step", media);
        if (!noNewOpens("--probe: the steps opened a decoder or went to software")) return false;
        std::cout << "PASS: probe\n";
        return true;
    }
    for (int i = 0; i < n; ++i) if (!step(-1, *--expected, back)) return false;
    for (int i = 0; i < n; ++i) if (!step(1, *++expected, forward)) return false;
    reportLatencies("Backward", back);
    reportLatencies("Forward after backward", forward);
    printStepStats("after the round trip", media);
    if (opt.mode == 1 && !check(media.stepUsesHardware(), "--hw: the pause did not step on the hardware session")) return false;
    if (opt.mode == 2 && !check(!media.stepUsesHardware() && media.stepStats().steps == 0, "--cpu: a step went to the hardware")) {
        return false;
    }
    if (!noNewOpens("--hw: the steps opened a decoder or went to software")) return false;
    if (!check(held(media, consumer, 70ms) && audioSamples.load() == pausedSamples,
               "picture or audio advanced without a step")) return false;

    if (opt.mixedSeed >= 0) {
        // 200 random steps (60 % back), every one checked; the clip's edges turn the step around.
        std::mt19937 rng(static_cast<uint32_t>(opt.mixedSeed));
        std::vector<double> mixBack, mixForward;
        quiet = true;
        for (int i = 0; i < 200; ++i) {
            int d = static_cast<int>(rng() % 100) < 60 ? -1 : 1;
            if (d < 0 && expected == reference.stamps.begin()) d = 1;
            if (d > 0 && std::next(expected) == reference.stamps.end()) d = -1;
            const int64_t want = d < 0 ? *std::prev(expected) : *std::next(expected);
            if (!step(d, want, d < 0 ? mixBack : mixForward)) {
                std::cout << "(mixed step " << i << " " << (d < 0 ? "back" : "forward") << " from " << consumer.stamp << ")\n";
                return false;
            }
            expected = d < 0 ? std::prev(expected) : std::next(expected);
            if (i % 20 == 19) std::cout << "mixed: " << (i + 1) << " steps, at " << consumer.stamp * reference.tick << " s\n";
        }
        quiet = false;
        reportLatencies("Mixed back", mixBack);
        reportLatencies("Mixed forward", mixForward);
        printStepStats("after the mixed steps", media);
        if (!noNewOpens("--mixed: the steps opened a decoder or went to software")) return false;
    }

    // Play from the shown picture `stamp`: on the same session the next picture comes first and nothing is
    // opened; after a seek `stamp` itself. Paused again on that picture.
    const auto playAt = [&](int64_t stamp) {
        const uint32_t opensBefore = media.decoderOpenCount();
        const auto t0 = Clock::now();
        const PlayKind kind = pressPlay(media);
        if (kind == PlayKind::InPlace) {
            const auto next = std::upper_bound(reference.stamps.begin(), reference.stamps.end(), stamp);
            if (!check(next != reference.stamps.end(), "Play went on in place from the last picture") ||
                !check(!media.seekPending() && consumer.wait(media), "Play in place showed no picture")) return false;
            media.setPaused(true);
            std::cout << "Play in place at " << stamp << " ticks: next " << consumer.stamp << ", expected " << *next << ", "
                      << std::chrono::duration<double, std::milli>(Clock::now() - t0).count() << " ms\n";
            return check(consumer.stamp == *next, "Play in place did not go on with the next picture") && pictureMatches(*next) &&
                   check(media.decoderOpenCount() == opensBefore, "Play in place opened a decoder session");
        }
        if (opt.mode == 1) std::cout << "(Play seeks: " << media.stepStats().playWhy << ")\n";
        if (!check(media.seekPending() && consumer.wait(media) && !media.seekPending(),
                   "Play did not complete its seek on the first presented frame")) return false;
        std::cout << "Play at " << consumer.stamp << " ticks, expected " << stamp << '\n';
        media.setPaused(true);
        const bool ok = check(consumer.stamp == stamp, "Play did not resume at the stepped frame") &&
                        pictureMatches(stamp);
        opens = media.decoderOpenCount();  // (Play's seek reopens the session)
        return ok;
    };

    // Play supersedes a busy request and rejoins at the last frame actually shown.
    expected = std::lower_bound(reference.stamps.begin(), reference.stamps.end(), consumer.stamp);
    const auto resume = std::prev(expected);
    std::vector<double> transition;
    if (!step(-1, *resume, transition) || !check(media.stepBackward(), "could not start a step before Play")) {
        return false;
    }
    if (!playAt(*resume)) return false;
    std::vector<double> mainForward;
    expected = std::lower_bound(reference.stamps.begin(), reference.stamps.end(), consumer.stamp);
    for (int i = 0; i < n && std::next(expected) != reference.stamps.end(); ++i) {
        if (!step(1, *++expected, mainForward)) return false;
    }
    reportLatencies("Forward after Play (a new pause)", mainForward);
    if (!noNewOpens("--hw: forward steps after Play opened a decoder or went to software")) return false;

    // An ordinary seek supersedes a busy backward step and stays paused.
    if (!check(media.stepBackward(), "could not start the cancellation check")) return false;
    media.seek(at);
    {
        const bool got = consumer.wait(media, true);
        const auto st = media.frameStepState().status;
        const bool still = held(media, consumer, 70ms);
        if (!got || consumer.stamp != *anchor || st != Status::Idle || !still) {
            std::cout << "(cancel check: picture " << got << " at " << consumer.stamp << ", anchor " << *anchor
                      << ", status " << static_cast<int>(st) << ", held " << still << ")\n";
            printStepStats("at the cancel check", media);
        }
        if (!check(got && consumer.stamp == *anchor && st == Status::Idle && still,
                   "a cancelled step replaced the paused seek's picture")) return false;
    }
    opens = media.decoderOpenCount();

    if (edges) {
        // The first picture: back fails cleanly ("can't step"), forward and back again, Play from it.
        {
            const int64_t edge = reference.stamps.front();
            media.seek(edge * reference.tick);
            if (!check(consumer.wait(media, true) && consumer.stamp == edge, "could not seek to boundary") ||
                !check(request(-1), "boundary step was not accepted") ||
                !check(!consumer.wait(media) && media.frameStepState().status == Status::Failed && consumer.stamp == edge,
                       "boundary step did not fail cleanly")) return false;
            opens = media.decoderOpenCount();
            if (!step(1, reference.stamps[1], transition) || !step(-1, edge, transition)) return false;
            if (!noNewOpens("--hw: steps at the first picture opened a decoder or went to software")) return false;
            if (!playAt(edge)) return false;
        }
        // The last picture, reached by stepping (so the session is not drained at the end): forward fails
        // cleanly, back works on the same session, forward again to the last.
        {
            const size_t count = reference.stamps.size();
            const size_t k = std::min<size_t>(count - 1, 8);
            const int64_t near = reference.stamps[count - 1 - k];
            media.seek(near * reference.tick);
            if (!check(consumer.wait(media, true) && consumer.stamp == near, "could not seek near the end")) return false;
            opens = media.decoderOpenCount();
            auto it = std::lower_bound(reference.stamps.begin(), reference.stamps.end(), near);
            for (size_t i = 0; i < k; ++i) if (!step(1, *++it, transition)) return false;
            const auto before = media.stepStats();
            if (!check(request(1), "the last picture's forward step was not accepted") ||
                !check(!consumer.wait(media) && media.frameStepState().status == Status::Failed &&
                           consumer.stamp == reference.stamps.back(),
                       "the forward step at the last picture did not fail cleanly")) return false;
            const auto after = media.stepStats();
            std::cout << "Last picture: forward failed cleanly (" << (after.pushes - before.pushes) << " keyframe copies pushed)\n";
            if (!step(-1, reference.stamps[count - 2], transition) || !step(1, reference.stamps.back(), transition)) return false;
            if (!noNewOpens("--hw: steps at the last picture opened a decoder or went to software")) return false;
            printStepStats("at the end", media);
            if (!playAt(reference.stamps.back())) return false;
        }
        if (opt.mode != 1) {
            // A paused seek to the last picture drains the session at the end: forward fails cleanly.
            const int64_t edge = reference.stamps.back();
            media.seek(edge * reference.tick);
            if (!check(consumer.wait(media, true) && consumer.stamp == edge, "could not seek to boundary") ||
                !check(request(1), "boundary step was not accepted") ||
                !check(!consumer.wait(media) && media.frameStepState().status == Status::Failed && consumer.stamp == edge,
                       "boundary step did not fail cleanly")) return false;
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
        PowerAverage pausedPower;
        if (opt.power) {
            media.seek(at);
            if (!check(consumer.wait(media, true), "could not seek for the power baseline")) return false;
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
            pausedPower.print("paused (baseline)");
        }
        for (const int direction : {-1, 1}) {
            media.seek(at);
            if (!check(consumer.wait(media, true) && consumer.stamp == *anchor, "could not seek back for the hold")) {
                return false;
            }
            opens = media.decoderOpenCount();
            const auto statsBefore = media.stepStats();
            auto at_ = anchor;
            pixelvr::FrameStepRepeat repeat;
            const auto t0 = Clock::now();
            repeat.press(direction, 0, t0);
            int shown = 0;
            bool boundary = false;
            std::vector<double> gaps;
            auto lastShown = t0;
            PowerAverage holdPower;
            int sec = 1;
            const auto onFrame = [&] {
                const bool past = direction < 0 ? at_ == reference.stamps.begin()
                                                : std::next(at_) == reference.stamps.end();
                if (!check(!past, "a held step went past the clip's edge")) return false;
                at_ = direction < 0 ? std::prev(at_) : std::next(at_);
                ++shown;
                const auto now = Clock::now();
                gaps.push_back(std::chrono::duration<double, std::milli>(now - lastShown).count());
                lastShown = now;
                return check(consumer.stamp == *at_, "a held step skipped or repeated a frame") && pictureMatches(*at_);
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
                if (opt.power && Clock::now() - t0 >= std::chrono::seconds(sec)) {
                    holdPower.add(power.latest());
                    ++sec;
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
            const auto statsAfter = media.stepStats();
            std::cout << "Hold " << (direction < 0 ? "back" : "forward") << ": " << shown << " steps in " << secs
                      << " s = " << shown / secs << " steps/s" << (boundary ? " (stopped at the clip's edge)" : "")
                      << "; " << (statsAfter.windowHits - statsBefore.windowHits) << " from the window, "
                      << (statsAfter.scans - statsBefore.scans) << " scans\n";
            if (gaps.size() > 1) {
                gaps.erase(gaps.begin());  // (the first waits for the repeat delay)
                reportLatencies(direction < 0 ? "Hold back, picture to picture" : "Hold forward, picture to picture", gaps);
            }
            if (opt.power) holdPower.print(direction < 0 ? "while holding back" : "while holding forward");
            if (!check(shown / secs <= 10.5 + 1.0 / secs, "a hold stepped faster than 10 per second")) return false;
            if (!noNewOpens("--hw: the hold opened a decoder or went to software")) return false;
        }
    }
    // A pause's first hardware step handed over after its jump read the keyframe (as an open-GOP keyframe
    // or trouble on the session would): Play while that step still runs in software, or after it failed,
    // resumes at the shown picture, not where the jump left the demuxer. (Last: it counts as handed over.)
    if (opt.mode != 2 && !pairs) {
        for (const bool failing : {false, true}) {
            if (!failing && opt.mode == 1) continue;  // (--hw: a handed-over step always fails)
            media.seek(at);
            if (!check(consumer.wait(media, true) && consumer.stamp == *anchor, "could not seek for the handover check")) {
                return false;
            }
            if (failing) media.setStepPathMode(1);  // (the handed-over step fails instead of going to software)
            media.forceStepHandOverForTest(true);
            const int before = media.stepStats().handedOver;
            if (!check(request(-1), "the handover check's step was not accepted")) return false;
            const bool hw = media.stepUsesHardware();
            const auto until = Clock::now() + 25s;
            while (hw && media.stepStats().handedOver == before && media.frameStepState().status == Status::Busy &&
                   Clock::now() < until) {
                std::this_thread::sleep_for(1ms);
            }
            media.forceStepHandOverForTest(false);
            media.setStepPathMode(opt.mode);
            const auto status = media.frameStepState().status;
            const bool handed = media.stepStats().handedOver > before;
            if (!hw || !handed) {
                std::cout << "Handover check skipped: the step " << (hw ? "did not jump on the session" : "went to software at once")
                          << '\n';
                consumer.wait(media);
                break;
            }
            int64_t shown = *anchor;
            if (status == Status::Stepped) {  // (the software step was already done: its picture is the shown one)
                if (!check(consumer.wait(media), "the handed-over step did not deliver its picture")) return false;
                shown = consumer.stamp;
            } else if (!check(status == (failing ? Status::Failed : Status::Busy), "the handed-over step is in an unexpected state")) {
                return false;
            }
            std::cout << "Handover check (" << (failing ? "the step failed" : status == Status::Busy ? "the software step still runs"
                                                                                                    : "the software step was done")
                      << "): Play\n";
            if (!playAt(shown)) return false;
        }
    }
    printStepStats("at the end of the run", media);
    std::cout << "PASS: " << 2 * n << " round-trip steps matched straight decode\n";
    return true;
}

// Playback from a known picture: every one that comes is the straight decode's (its pixels too with --checksum),
// in order, and none is missing but those the engine itself dropped as late (lateFrames).
struct PlaybackCheck {
    const Reference& reference;
    MediaEngine& media;
    const Consumer& consumer;
    bool checksum;
    size_t last;          // the picture on the screen (index into reference.stamps)
    uint64_t late;        // lateFrames() before Play
    size_t skipped = 0;
    int pictures = 0;

    bool took() {  // after a poll() that gave a picture
        const auto it = std::lower_bound(reference.stamps.begin(), reference.stamps.end(), consumer.stamp);
        if (!check(it != reference.stamps.end() && *it == consumer.stamp, "playback showed a picture the file does not have")) return false;
        const auto got = static_cast<size_t>(it - reference.stamps.begin());
        if (!check(got > last, "playback repeated a picture or went backward")) return false;
        skipped += got - last - 1;
        last = got;
        ++pictures;
        if (checksum) {
            const auto h = reference.hashes.find(consumer.stamp);
            if (!check(consumer.hashed && h != reference.hashes.end() && h->second == consumer.hash,
                       "a picture during playback differs from the straight decode's")) return false;
        }
        const uint64_t dropped = media.lateFrames() - late;
        if (!check(skipped <= dropped, "playback left out a picture the engine did not drop as late")) {
            std::cout << "(at " << consumer.stamp * reference.tick << " s: " << skipped << " skipped, " << dropped << " late)\n";
            return false;
        }
        return true;
    }
};

// --stock <seed>: the pictures kept around the shown one and decoded ahead (docs/FRAME_STEP.md "The stock"). N back
// steps at the dock's pace of a held button, each checked: after the first few none may wait for a decode. Then
// around and forward again; a turn over a running step; 400 random steps, with the memory watched; and Play, which
// gives all of it back.
long residentKb() {
    long pages = 0, resident = 0;
    if (std::FILE* f = std::fopen("/proc/self/statm", "re")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return resident * (::sysconf(_SC_PAGESIZE) / 1024);
}
bool runStock(const char* path, double at, int n, long seed, bool pairs, double maxWait, const StepOptions& opt) {
    using pixelvr::step_stock::kMiB;
    if (opt.checksum && !opt.map) unsetenv("PIXELVR_DRM_PRIME");
    MediaEngine media;
    media.setStepPathMode(opt.mode);
    media.setFrameSequentialMode(pairs ? 1 : 0);
    if (!check(media.open(path), "could not open video")) return false;
    media.setPaused(true);
    Reference reference;
    reference.hashing = opt.checksum && !pairs;
    if (!check(reference.decode(path, media.currentVideoStream(), pairs), "straight decode failed")) return false;
    Consumer consumer;
    consumer.hashing = opt.checksum;
    const auto indexOf = [&](int64_t stamp) {
        return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
    };
    const auto matches = [&] {
        if (!opt.checksum) return true;
        const auto it = reference.hashes.find(consumer.stamp);
        return check(consumer.hashed && it != reference.hashes.end() && it->second == consumer.hash, "a picture differs from the straight decode's");
    };
    const auto ask = [&](int d) { return d < 0 ? media.stepBackward() : media.stepForward(); };
    // One step, every picture the exact neighbour; `ms`: until the screen has it.
    const auto step = [&](int d, double& ms) {
        const size_t k = indexOf(consumer.stamp);
        const auto t0 = Clock::now();
        if (!check(ask(d), "a step was refused") || !check(consumer.wait(media), "a step gave no picture")) return false;
        ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        return check(consumer.stamp == reference.stamps[d < 0 ? k - 1 : k + 1], "a step showed another picture than the neighbour") && matches();
    };
    const auto pace = [&](Clock::time_point from) {
        const auto wait = std::chrono::duration<double, std::milli>(std::max(100.0, media.frameStepState().holdIntervalMs));
        while (Clock::now() - from < wait) std::this_thread::sleep_for(1ms);
    };
    const auto walk = [&](const char* what, int d, int count, size_t settle) {
        std::vector<double> ms;
        const auto t0 = Clock::now();
        for (int i = 0; i < count; ++i) {
            const auto from = Clock::now();
            double t = 0.0;
            if (!step(d, t)) return false;
            ms.push_back(t);
            if (i + 1 < count) pace(from);
        }
        const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
        std::cout << what << ": the first " << ms.front() << " ms; " << count << " steps in " << secs << " s, " << count / secs << " a second\n";
        std::vector<double> rest(ms.begin() + static_cast<std::ptrdiff_t>(std::min(settle, ms.size())), ms.end());
        reportLatencies(what, rest);
        return check(rest.empty() || *std::max_element(rest.begin(), rest.end()) <= maxWait, "a step waited for a decode in the middle of a hold");
    };
    media.seek(at);
    if (!check(consumer.wait(media, true), "paused seek produced no picture")) return false;
    const size_t start = indexOf(consumer.stamp);
    if (!check(start >= static_cast<size_t>(n) + 2 && reference.stamps.size() > start + 40, "the clip is too short around the start")) return false;
    std::cout << std::fixed << std::setprecision(1) << media.codecName() << (media.drmActive() ? " (zero-copy)" : "") << ", "
              << reference.stamps.size() << " pictures, " << reference.keys.size() << " keyframes\n";
    const uint32_t opens = media.decoderOpenCount();
    if (!walk("Back", -1, n, 1) || !walk("Around and forward", 1, std::min(n, 8), 0)) return false;
    if (!walk("Forward on", 1, std::min(n, 40), 40)) return false;
    printStepStats("after the walks", media);

    // The other direction over a running step: from the picture still shown, at once.
    for (int i = 0; i < 6; ++i) {
        media.seek(at);
        if (!check(consumer.wait(media, true), "paused seek produced no picture")) return false;
        const size_t k = indexOf(consumer.stamp);
        const int d = i % 2 ? 1 : -1;
        if (!check(ask(d), "a step was refused")) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(3 * i));
        // (Taken by the screen already: then it is an ordinary step back to where it was.)
        const bool ran = media.frameStepState().status == Status::Busy;
        if (!check(ran && ask(-d), "a turn over a running step was refused")) return false;
        if (!check(consumer.wait(media) && consumer.stamp == reference.stamps[d < 0 ? k + 1 : k - 1], "a turn showed another picture")) return false;
        if (!matches() || !check(held(media, consumer, 60ms), "the dropped step came after all")) return false;
    }

    // Many steps, this way and that.
    std::mt19937 rng(static_cast<uint32_t>(seed));
    media.seek(at);
    if (!check(consumer.wait(media, true), "paused seek produced no picture")) return false;
    // (Without the stock: its size changes from step to step.)
    const auto ownKb = [&] {
        const auto st = media.stepStats();
        const int64_t picture = opt.mode == 1 ? st.stockPeakBytes / std::max(1, st.stockPeak) : st.software.stockPeakBytes / std::max(1, st.software.stockPeak);
        return residentKb() - static_cast<long>(picture * (opt.mode == 1 ? st.stock : st.software.stock) / 1024);
    };
    long before = 0;
    // (Not up to the file's end: Play comes after this.)
    const size_t lo = start > 200 ? start - 200 : 1, hi = std::min(reference.stamps.size() - 30, start + 200);
    std::vector<double> all;
    for (int i = 0, left = 0, d = -1; i < 400; ++i, --left) {
        const size_t k = indexOf(consumer.stamp);
        if (left <= 0) {
            d = rng() % 2 ? 1 : -1;
            left = 1 + static_cast<int>(rng() % 30);
        }
        if (k <= lo) d = 1;
        if (k >= hi) d = -1;
        double t = 0.0;
        if (!step(d, t)) return false;
        all.push_back(t);
        if (i == 100) before = ownKb();
        if (rng() % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(rng() % 40));
    }
    const long after = ownKb();
    reportLatencies("Random steps, as fast as they go", all);
    printStepStats("after 400 random steps", media);
    const auto st = media.stepStats();
    const int64_t budget = pixelvr::step_stock::budgetBytes();
    std::cout << "Memory: " << before / 1024 << " MB after 100 steps, " << after / 1024 << " MB after 400 without the stock; " << pixelvr::step_stock::Lease::leased() / kMiB
              << " MB lent, " << pixelvr::DmabufCopier::allocatedBytes() / kMiB << " MB in copies\n";
    if (!check((budget == 0 || std::max(st.stockPeakBytes, st.software.stockPeakBytes) <= budget) && pixelvr::step_stock::Lease::leased() <= budget &&
                   pixelvr::DmabufCopier::allocatedBytes() <= budget, "more memory than the budget") ||
        !check(after - before < 128 * 1024, "the memory grows from step to step")) return false;
    if (opt.copies && !check(media.drmActive() && pixelvr::DmabufCopier::allocatedBytes() > 0, "--copies: the stock is not made of GPU copies")) return false;
    if (opt.mode == 1 && !check(media.decoderOpenCount() == opens + 7 && st.handedOver == 0, "--hw: steps opened a session or went to software")) return false;

    // Play: the next pictures, on the same session, and the stock is gone.
    const uint32_t opensBefore = media.decoderOpenCount();
    const size_t from = indexOf(consumer.stamp);
    media.setPaused(false);
    const auto until = Clock::now() + 10s;
    size_t last = from;
    while (Clock::now() < until && last < from + 12) {
        if (consumer.poll(media)) {
            const size_t k = indexOf(consumer.stamp);
            if (!check(k >= last && (last > from || k <= from + 3), "Play after the steps showed another picture") || !matches()) return false;
            last = k;
        }
        std::this_thread::sleep_for(1ms);
    }
    if (!check(last >= from + 12, "Play after the steps did not go on") ||
        !check(opt.mode != 1 || media.decoderOpenCount() == opensBefore, "Play after the steps opened a session")) return false;
    const auto freed = Clock::now() + 2s;
    while (Clock::now() < freed && (pixelvr::step_stock::Lease::leased() > 0 || pixelvr::DmabufCopier::allocatedBytes() > 0)) {
        consumer.poll(media);
        std::this_thread::sleep_for(1ms);
    }
    if (!check(pixelvr::step_stock::Lease::leased() == 0 && pixelvr::DmabufCopier::allocatedBytes() == 0, "the stock outlived Play")) return false;
    std::cout << "PASS: the stock\n";
    return true;
}

// --two: two paused screens on the same clip, with a budget that is too small for both. The one that is stepped has the
// stock: one of its first steps waits (it may still hold a picture or two), then none, whichever was stepped before. Never more than the budget together.
bool runTwo(const char* path, double at, int n, double maxWait, const StepOptions& opt) {
    using pixelvr::step_stock::kMiB;
    using pixelvr::step_stock::Lease;
    if (opt.checksum && !opt.map) unsetenv("PIXELVR_DRM_PRIME");
    MediaEngine media[2];
    Consumer consumer[2];
    Reference reference;
    reference.hashing = opt.checksum;
    const int64_t budget = pixelvr::step_stock::budgetBytes();
    for (int i = 0; i < 2; ++i) {
        media[i].setStepPathMode(opt.mode);
        if (!check(media[i].open(path), "could not open video")) return false;
        media[i].setPaused(true);
        if (i == 0 && !check(reference.decode(path, media[0].currentVideoStream(), false), "straight decode failed")) return false;
        consumer[i].hashing = opt.checksum;
        media[i].seek(at);
        if (!check(consumer[i].wait(media[i], true), "paused seek produced no picture")) return false;
    }
    std::cout << std::fixed << std::setprecision(1) << media[0].codecName() << (media[0].drmActive() ? " (zero-copy)" : "") << "\n";
    for (int round = 0; round < 4; ++round) {
        const int i = round % 2;
        std::vector<double> ms;
        for (int k = 0; k < n; ++k) {
            const auto t0 = Clock::now();
            const auto it = std::lower_bound(reference.stamps.begin(), reference.stamps.end(), consumer[i].stamp);
            if (!check(it != reference.stamps.begin(), "the clip is too short before the start")) return false;
            if (!check(media[i].stepBackward() && consumer[i].wait(media[i]), "a step gave no picture")) return false;
            ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
            if (!check(consumer[i].stamp == *(it - 1), "a step showed another picture than the neighbour")) return false;
            if (opt.checksum && !check(consumer[i].hashed && reference.hashes[consumer[i].stamp] == consumer[i].hash, "a picture differs from the straight decode's")) return false;
            if (!check(Lease::leased() <= budget && pixelvr::DmabufCopier::allocatedBytes() <= budget, "more memory than the budget")) return false;
            const auto wait = std::chrono::duration<double, std::milli>(std::max(100.0, media[i].frameStepState().holdIntervalMs));
            while (Clock::now() - t0 < wait) std::this_thread::sleep_for(1ms);
        }
        const auto st = media[i].stepStats();
        const auto settled = ms.begin() + std::min<std::ptrdiff_t>(6, std::ssize(ms) - 1);
        const auto waits = std::count_if(ms.begin(), settled, [&](double t) { return t > maxWait; });
        std::cout << "Screen " << i + 1 << ": at first " << *std::max_element(ms.begin(), settled) << " ms, then at most " << *std::max_element(settled, ms.end())
                  << " ms; stock " << (opt.mode == 1 ? st.stock : st.software.stock) << " pictures, " << Lease::leased() / kMiB << " of " << budget / kMiB << " MB lent\n";
        if (!check(waits <= 1 && *std::max_element(settled, ms.end()) <= maxWait, "a step waited in the middle of a hold")) return false;
    }
    if (opt.copies && !check(pixelvr::DmabufCopier::allocatedBytes() > 0, "--copies: the stock is not made of GPU copies")) return false;
    // Play on both: the next picture each, and nothing is held any more.
    for (int i = 0; i < 2; ++i) {
        const int64_t from = consumer[i].stamp;
        media[i].setPaused(false);
        const auto until = Clock::now() + 10s;
        while (Clock::now() < until && consumer[i].stamp <= from) {
            consumer[i].poll(media[i]);
            std::this_thread::sleep_for(1ms);
        }
        if (!check(consumer[i].stamp > from && consumer[i].stamp <= *std::min(std::upper_bound(reference.stamps.begin(), reference.stamps.end(), from) + 5, reference.stamps.end() - 1),
                   "Play after the steps did not go on from the shown picture")) return false;
    }
    const auto freed = Clock::now() + 2s;
    while (Clock::now() < freed && (Lease::leased() > 0 || pixelvr::DmabufCopier::allocatedBytes() > 0)) {
        for (int i = 0; i < 2; ++i) consumer[i].poll(media[i]);
        std::this_thread::sleep_for(1ms);
    }
    if (!check(Lease::leased() == 0 && pixelvr::DmabufCopier::allocatedBytes() == 0, "the stocks outlived Play")) return false;
    std::cout << "PASS: two screens\n";
    return true;
}

// --dock <seed>: the dock's other buttons over a running back step or refill, at any moment of it: Play, a seek, the
// other direction, the timeline, close. The call may not hold up the caller (the frame loop), and what the
// button does comes as if nothing had been running.
bool runDock(const char* path, long seed, int rounds, const StepOptions& opt) {
    if (opt.checksum) unsetenv("PIXELVR_DRM_PRIME");
    Reference reference;
    reference.hashing = opt.checksum;
    std::mt19937 rng(static_cast<uint32_t>(seed));
    const auto roll = [&](size_t n) { return static_cast<size_t>(rng() % static_cast<uint32_t>(n)); };
    Consumer consumer;
    consumer.hashing = opt.checksum;
    auto media = std::make_unique<MediaEngine>();
    const auto open = [&] {
        media->setStepPathMode(opt.mode);
        const bool ok = media->open(path);
        media->setPaused(true);
        return check(ok, "could not open video");
    };
    if (!open() || !check(reference.decode(path, media->currentVideoStream(), false), "straight decode failed")) return false;
    const auto indexOf = [&](int64_t stamp) {
        return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
    };
    const auto matches = [&] {
        if (!opt.checksum) return true;
        const auto it = reference.hashes.find(consumer.stamp);
        return check(consumer.hashed && it != reference.hashes.end() && it->second == consumer.hash, "a picture differs from the straight decode's");
    };
    // The last keyframe with a long stretch after it: the positions a back step scans long from.
    const size_t key = reference.keys.size() > 1 ? indexOf(reference.keys[reference.keys.size() / 2]) : 0;
    if (!check(reference.stamps.size() > key + 160, "the clip is too short")) return false;
    const char* const names[] = {"Play", "Seek", "Other direction", "Timeline", "Close"};
    std::vector<double> calls[5], shows[5];
    int busy[5]{}, ahead = 0;
    const auto timed = [&](int what, const auto& call) {
        const auto t0 = Clock::now();
        call();
        calls[what].push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    };
    for (int r = 0; r < rounds; ++r) {
        const int what = r % 5;
        media->seek(reference.stamps[key + 100 + roll(60)] * reference.tick);
        if (!check(consumer.wait(*media, true), "paused seek produced no picture")) return false;
        // Sometimes some steps first: what runs then is a refill.
        for (size_t i = r % 2 ? 12 + roll(12) : 0; i > 0; --i) {
            if (!check(media->stepBackward() && consumer.wait(*media), "a step gave no picture")) return false;
        }
        if (r % 2) ++ahead;
        else if (!check(media->stepBackward(), "a step was refused")) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(roll(40000)));
        while (media->frameStepState().status != Status::Busy && consumer.poll(*media)) {}
        const size_t shown = indexOf(consumer.stamp);
        busy[what] += media->frameStepState().status == Status::Busy ? 1 : 0;
        const auto t0 = Clock::now();
        const size_t to = 30 + roll(60);
        size_t want = shown;
        if (what == 0) {
            timed(what, [&] { media->setPaused(false); });
        } else if (what == 1) {
            want = to;
            timed(what, [&] { media->seek(reference.stamps[to] * reference.tick); });
        } else if (what == 2) {
            want = shown + 1;
            timed(what, [&] { check(media->stepForward(), "the other direction was refused"); });
        } else if (what == 3) {
            want = to;
            bool scrub = false;
            timed(what, [&] { scrub = media->beginScrub(); });
            if (!check(scrub, "the timeline was refused")) return false;
            timed(what, [&] { media->scrubPreview(reference.stamps[to] * reference.tick); });
            std::this_thread::sleep_for(20ms);
            timed(what, [&] { media->endScrub(reference.stamps[to] * reference.tick); });
        } else {
            timed(what, [&] { media->close(); });
            media = std::make_unique<MediaEngine>();
            // (The software step decoder ends on its own thread, a moment later.)
            const auto gone = Clock::now() + 500ms;
            while (pixelvr::step_stock::Lease::leased() > 0 && Clock::now() < gone) std::this_thread::sleep_for(1ms);
            if (!check(pixelvr::step_stock::Lease::leased() == 0, "the stock outlived close") || !open()) return false;
            continue;
        }
        const auto until = Clock::now() + 10s;
        bool there = false;
        while (!there && Clock::now() < until) {
            if (consumer.poll(*media)) {
                const size_t k = indexOf(consumer.stamp);
                // (Play: the shown picture again after a seek, or one of the next. The timeline shows previews first.)
                there = what == 0 ? k >= shown && k <= shown + 6 : k == want;
                if (what == 0 && !check(there, "Play over a step showed another picture")) return false;
                if (what == 2 && !check(there, "a turn over a step showed another picture")) return false;
                if (there && !matches()) return false;
            }
            std::this_thread::sleep_for(500us);
        }
        if (!check(there, "the button did nothing")) {
            std::cout << "(" << names[what] << ", round " << r << ")\n";
            return false;
        }
        shows[what].push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        media->setPaused(true);
        while (consumer.poll(*media)) {}
    }
    std::cout << "Decoder: " << media->codecName() << ", " << rounds << " rounds, " << ahead << " of them after steps that decode ahead\n";
    double worst = 0.0;
    for (int i = 0; i < 5; ++i) {
        std::cout << names[i] << ", " << busy[i] << " over a running step:\n";
        reportLatencies("  the call itself", calls[i]);
        reportLatencies("  to its picture", shows[i]);
        for (const double ms : calls[i]) worst = i == 4 ? worst : std::max(worst, ms);
    }
    if (!check(worst < 50.0, "a button held up the caller") ||
        !check(*std::max_element(calls[4].begin(), calls[4].end()) < 1000.0, "close waited for a scan")) return false;
    std::cout << "PASS: the dock over running steps\n";
    return true;
}

// --cancel: random steps cut short by Play or a seek, for the ways the decode thread could stop answering.
// Every Play must show the picture that was up, every paused seek an exact picture, each within `limitMs`,
// and close() must return. In software, or with tools/fake_v4l2.cpp in the decoder's place, it may run for as
// long as wanted; on a real hardware decoder the rounds are few and 5 s apart (each opens a session or two).
// (--loose-seek: an ordinary seek may land on another picture, as in a stream without a keyframe index or with
// keyframes more than 600 pictures apart; Play must still resume at the shown one.)
// --play-over: Play at any moment of a backward scan that starts late in a GOP, then 1.2 s of playback, each picture
// checked; now and then Play and Pause at once and a step before that. (In --cancel most Plays over a running step seek: the scan is seldom near enough to go on in place.)
bool runCancel(const char* path, long seed, int rounds, int limitMs, bool looseSeek, bool over, const StepOptions& opt) {
    if (opt.checksum) unsetenv("PIXELVR_DRM_PRIME");
    auto media = std::make_unique<MediaEngine>();
    std::atomic<uint64_t> audioSamples{0};
#ifdef PIXELVR_HAVE_PULSE
    media->setAudioSinkForTest([&](const int16_t*, size_t frames) { audioSamples.fetch_add(frames); });
#endif
    media->setStepPathMode(opt.mode);
    if (!check(media->open(path), "could not open video")) return false;
    media->setPaused(true);
    Reference reference;
    reference.hashing = opt.checksum;
    if (!check(reference.decode(path, media->currentVideoStream(), false), "straight decode failed")) return false;
    const char* preload = std::getenv("LD_PRELOAD");
    const bool realHw = media->codecName().find("(hw)") != std::string::npos &&
                        (preload == nullptr || std::string_view(preload).find("fake_v4l2") == std::string_view::npos);
    if (realHw) rounds = std::min(rounds, 8);
    const auto space = [&] { if (realHw) std::this_thread::sleep_for(5s); };
    std::cout << "Decoder: " << media->codecName() << (media->drmActive() ? " (zero-copy)" : "") << ", " << rounds << " rounds\n";

    std::mt19937 rng(static_cast<uint32_t>(seed));
    const auto roll = [&](int n) { return static_cast<int>(rng() % static_cast<uint32_t>(n)); };
    Consumer consumer;
    consumer.hashing = opt.checksum;
    // Until the first picture of the seek or Play that is pending.
    const auto settle = [&](std::vector<double>& times, const char* what) {
        const auto t0 = Clock::now();
        for (;;) {
            if (consumer.poll(*media) && !media->seekPending()) break;
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            if (ms > limitMs || media->frameStepState().status == Status::ResumeFailed) {
                std::cout << "(" << what << ": no picture after " << ms << " ms)\n";
                return check(false, "no picture in time");
            }
            std::this_thread::sleep_for(1ms);
        }
        times.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        if (!opt.checksum) return true;
        const auto it = reference.hashes.find(consumer.stamp);
        return check(consumer.hashed && it != reference.hashes.end() && it->second == consumer.hash,
                     "a picture differs from the straight decode's");
    };
    const auto body = [&] {
        std::vector<double> seeks, plays, placed;
        int cancelled = 0;
        long played = 0;
        const auto indexOf = [&](int64_t stamp) {
            return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
        };
        for (int r = 0; r < rounds; ++r) {
            const int64_t target = reference.stamps[static_cast<size_t>(roll(static_cast<int>(reference.stamps.size())))];
            uint64_t lateBefore = media->lateFrames();
            if (r % 3 == 0) {
                space();
                media->seek(target * reference.tick);
                if (!settle(seeks, "paused seek")) return false;
                if (!check(looseSeek || consumer.stamp == target, "a paused seek showed another picture")) return false;
            }
            const int steps = 1 + roll(3);
            for (int s = 0; s < steps; ++s) {
                (void)(roll(10) < 7 ? media->stepBackward() : media->stepForward());  // (refused while busy: fine)
                const auto until = Clock::now() + std::chrono::microseconds(roll(3) == 0 ? 0 : roll(60000));
                while (Clock::now() < until) {
                    consumer.poll(*media);
                    std::this_thread::sleep_for(500us);
                }
            }
            if (media->frameStepState().status == Status::Busy) ++cancelled;
            space();
            if (roll(5) == 0) {  // a seek in the middle, then Play
                media->seek(target * reference.tick);
                if (roll(2) == 0) {
                    if (!settle(seeks, "paused seek over a step")) return false;
                    if (!check(looseSeek || consumer.stamp == target, "a seek over a step showed another picture")) return false;
                }
                space();
                media->setPaused(false);
                if (media->seekPending() && !settle(plays, "Play during a seek")) return false;
            } else {
                const int64_t shown = consumer.stamp;
                const uint32_t opens = media->decoderOpenCount();
                lateBefore = media->lateFrames();
                const PlayKind kind = pressPlay(*media);
                const auto next = std::upper_bound(reference.stamps.begin(), reference.stamps.end(), shown);
                if (kind == PlayKind::InPlace && next != reference.stamps.end()) {
                    if (!settle(placed, "Play in place")) return false;
                    if (!check(consumer.stamp == *next, "Play in place did not go on with the next picture") ||
                        !check(media->decoderOpenCount() == opens, "Play in place opened a decoder session")) {
                        std::cout << "(round " << r << ": at " << consumer.stamp << ", shown before " << shown << ")\n";
                        return false;
                    }
                } else if (media->seekPending()) {  // (no step had begun: nothing to seek for)
                    if (!settle(plays, "Play")) return false;
                    if (!check(consumer.stamp == shown, "Play did not resume at the shown picture")) {
                        std::cout << "(round " << r << ": at " << consumer.stamp << ", shown before " << shown << ")\n";
                        return false;
                    }
                }
            }
            // (One round in four plays on long enough for damage that shows only some pictures later.)
            const auto until = Clock::now() + std::chrono::milliseconds(roll(4) == 0 ? 700 : roll(150));
            PlaybackCheck playback{reference, *media, consumer, opt.checksum, indexOf(consumer.stamp), lateBefore};
            while (Clock::now() < until) {
                if (consumer.poll(*media) && !playback.took()) {
                    std::cout << "(round " << r << ")\n";
                    return false;
                }
                std::this_thread::sleep_for(1ms);
            }
            played += playback.pictures;
            media->setPaused(true);
            if (media->eof()) media->seek(0.0);
            if (media->seekPending() && !settle(seeks, "back to the start")) return false;
        }
        reportLatencies("Paused seek to picture", seeks);
        reportLatencies("Play to picture", plays);
        reportLatencies("Play in place to the next picture", placed);
        printStepStats("at the end", *media);
        std::cout << cancelled << " steps were still busy when they were cut short; " << played << " pictures of playback checked\n";
        return true;
    };
    // --play-over: a backward step from late in a GOP, and Play at some moment of its scan. When the session goes
    // on in place, what the scan had read but not sent yet must not be lost: the pictures after Play are followed
    // for a while (damage from a missing packet lasts until the next keyframe).
    const auto playOver = [&] {
        std::vector<double> plays, placed;
        std::vector<size_t> starts;  // pictures 20 to 1 before the end of a GOP of at least 24
        const auto indexOf = [&](int64_t stamp) {
            return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
        };
        for (size_t g = 0; g < reference.keys.size(); ++g) {
            const size_t from = indexOf(reference.keys[g]);
            const size_t to = g + 1 < reference.keys.size() ? indexOf(reference.keys[g + 1]) : reference.stamps.size();
            if (to < from + 24 || to + 45 > reference.stamps.size()) continue;
            for (size_t k = to - 20; k < to; ++k) starts.push_back(k);
        }
        if (!check(!starts.empty(), "--play-over needs GOPs of 24 pictures or more and 1.5 s after them")) return false;
        double scanMs = 0.0;
        int busy = 0, busyPlaced = 0, twice = 0;
        long played = 0;
        for (int r = 0; r < rounds; ++r) {
            space();
            media->seek(reference.stamps[starts[static_cast<size_t>(roll(static_cast<int>(starts.size())))]] * reference.tick);
            std::vector<double> ignored;
            if (!settle(ignored, "paused seek")) return false;
            int64_t shown = consumer.stamp;
            if (!check(media->stepBackward(), "the step was refused")) return false;
            const auto t0 = Clock::now();
            if (r == 0) {  // (uncut: how long a scan takes)
                if (!check(consumer.wait(*media), "the step showed no picture")) return false;
                scanMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                std::cout << "One scan: " << scanMs << " ms\n";
                if (!check(media->stepUsesHardware(), "--play-over: the step did not run on the hardware session")) return false;
                continue;
            }
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(scanMs * roll(1000) / 1000.0));
            const bool wasBusy = media->frameStepState().status == Status::Busy;
            if (roll(4) == 0) {
                // Play and Pause at once: the scan may just go on, or stop where it was. The next step on, and Play after it.
                media->setPaused(false);
                std::this_thread::sleep_for(std::chrono::microseconds(roll(2) == 0 ? 0 : roll(3000)));
                media->setPaused(true);
                if (media->seekPending() && (!settle(ignored, "Play and Pause") || !check(consumer.stamp == shown, "Play and Pause changed the picture"))) return false;
                if (!check(media->stepForward(), "the step after Play and Pause was refused") ||
                    !check(consumer.wait(*media), "the step after Play and Pause showed no picture")) return false;
                PlaybackCheck step{reference, *media, consumer, opt.checksum, indexOf(shown), media->lateFrames()};
                if (!step.took()) {
                    std::cout << "(round " << r << ", a step after Play and Pause)\n";
                    return false;
                }
                shown = consumer.stamp;
                ++twice;
            }
            const uint32_t opens = media->decoderOpenCount();
            const uint64_t late = media->lateFrames();
            const PlayKind kind = pressPlay(*media);
            if (!check(kind != PlayKind::Plain, "Play over a hardware step was not decided")) return false;
            busy += wasBusy;
            busyPlaced += wasBusy && kind == PlayKind::InPlace;
            PlaybackCheck playback{reference, *media, consumer, opt.checksum, indexOf(shown), late};
            if (kind == PlayKind::Seek) {
                if (!settle(plays, "Play") || !check(consumer.stamp == shown, "Play did not resume at the shown picture")) return false;
            }
            const auto start = Clock::now();
            while (Clock::now() - start < 1200ms) {
                if (consumer.poll(*media)) {
                    if (!playback.took()) {
                        std::cout << "(round " << r << ", " << (kind == PlayKind::InPlace ? "in place" : "by seek") << ")\n";
                        return false;
                    }
                    if (playback.pictures == 1 && kind == PlayKind::InPlace) {
                        placed.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            if (!check(playback.pictures >= 10, "playback after Play did not go on")) return false;
            if (!check(kind == PlayKind::Seek || media->decoderOpenCount() == opens, "Play in place opened a decoder session")) return false;
            played += playback.pictures;
            media->setPaused(true);
            while (consumer.poll(*media)) {}
        }
        reportLatencies("Play by seek to picture", plays);
        reportLatencies("Play in place to the next picture", placed);
        printStepStats("at the end", *media);
        std::cout << busy << " Plays over a running step, " << busyPlaced << " of them in place; " << twice << " with Play and Pause and a step first; " << played << " pictures of playback checked\n";
        return check(media->stepStats().handedOver == 0, "a step cut short by Play was handed to software") &&
               check(busyPlaced > 0 || realHw, "no Play over a running step went on in place: nothing was tested");
    };
    const bool ok = over ? playOver() : body();
    // (close() joins the decode thread: a thread that never comes back shows here.)
    std::atomic<bool> closed{false};
    std::thread watch([&] {
        for (int i = 0; i < 1000 && !closed.load(); ++i) std::this_thread::sleep_for(10ms);
        if (!closed.load()) {
            std::cerr << "FAIL: close() did not return within 10 s\n";
            std::_Exit(3);
        }
    });
    const auto t0 = Clock::now();
    media->close();
    closed.store(true);
    watch.join();
    std::cout << "close(): " << std::chrono::duration<double, std::milli>(Clock::now() - t0).count() << " ms\n";
    if (ok) std::cout << "PASS: " << rounds << " rounds of cancelled steps\n";
    return ok;
}

// The file's first audio track, decoded straight through as the engine converts it (48 kHz, 16 bit): left channel.
struct SoundReference {
    std::vector<int16_t> pcm;
    double start = 0.0;  // the time of pcm[0]

    bool decode(const char* path, int streamIndex) {
        AVFormatContext* format = nullptr;
        AVCodecContext* codec = nullptr;
        SwrContext* swr = nullptr;
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        bool ok = false;
        do {
            if (avformat_open_input(&format, path, nullptr, nullptr) < 0 || avformat_find_stream_info(format, nullptr) < 0) break;
            if (streamIndex < 0 || streamIndex >= static_cast<int>(format->nb_streams)) break;
            const AVStream* s = format->streams[streamIndex];
            const AVCodec* dec = avcodec_find_decoder(s->codecpar->codec_id);
            codec = dec ? avcodec_alloc_context3(dec) : nullptr;
            if (!codec || avcodec_parameters_to_context(codec, s->codecpar) < 0) break;
            codec->pkt_timebase = s->time_base;
            if (avcodec_open2(codec, dec, nullptr) < 0) break;
            AVChannelLayout stereo;
            av_channel_layout_default(&stereo, 2);
            bool first = true;
            const auto take = [&] {
                while (avcodec_receive_frame(codec, frame) == 0) {
                    if (swr == nullptr && (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, 48000, &frame->ch_layout,
                                                               static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr) != 0 ||
                                           swr_init(swr) < 0)) return;
                    if (first && frame->pts != AV_NOPTS_VALUE) start = frame->pts * av_q2d(s->time_base);
                    first = false;
                    std::vector<int16_t> out(static_cast<size_t>(std::max(0, swr_get_out_samples(swr, frame->nb_samples))) * 2);
                    uint8_t* planes[1] = {reinterpret_cast<uint8_t*>(out.data())};
                    const int got = swr_convert(swr, planes, static_cast<int>(out.size() / 2),
                                                const_cast<const uint8_t**>(frame->extended_data), frame->nb_samples);
                    for (int i = 0; i < got; ++i) pcm.push_back(out[static_cast<size_t>(i) * 2]);
                }
            };
            while (av_read_frame(format, packet) >= 0) {
                if (packet->stream_index == streamIndex && avcodec_send_packet(codec, packet) >= 0) take();
                av_packet_unref(packet);
            }
            avcodec_send_packet(codec, nullptr);
            take();
            ok = !pcm.empty();
        } while (false);
        swr_free(&swr);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
        return ok;
    }
    // Where in the file `n` samples of sound are from, looked for between t0 and t1 (normalised correlation; NAN
    // when nothing there is alike enough).
    double find(const int16_t* x, size_t n, double t0, double t1, double& match) const {
        double xx = 0.0;
        for (size_t i = 0; i < n; ++i) xx += static_cast<double>(x[i]) * x[i];
        match = 0.0;
        double at = NAN;
        const long lo = std::max(0L, std::lround((t0 - start) * 48000.0));
        const long hi = std::min(static_cast<long>(pcm.size()) - static_cast<long>(n), std::lround((t1 - start) * 48000.0));
        for (long k = lo; k <= hi; ++k) {
            double xy = 0.0, yy = 0.0;
            const int16_t* y = pcm.data() + k;
            for (size_t i = 0; i < n; ++i) {
                xy += static_cast<double>(x[i]) * y[i];
                yy += static_cast<double>(y[i]) * y[i];
            }
            const double c = xx > 0.0 && yy > 0.0 ? xy / std::sqrt(xx * yy) : 0.0;
            if (c > match) {
                match = c;
                at = start + k / 48000.0;
            }
        }
        return match >= 0.8 ? at : NAN;
    }
};

// --resume: Play after frame steps on the hardware session goes on with that session. Each case steps, presses
// Play and checks: the first new picture is exactly the next one (pixels too with --checksum), playback goes on
// without a gap, no decoder is opened, the sound begins at the shown picture and stays in step with the
// pictures (needs a file with a noise-like sound track: the tool finds the samples it hears in the file), the
// subtitles are the ones of the moment (a track with one line per second, "line <second>"). Then the ways out
// of it: steps, Play and Pause in quick succession, Play over a running step, a scrub right after Play, the
// file's end and a loop to the start. --expect-seek: with PIXELVR_STEP_RESUME=0, the same through the seek (for
// comparison; one decoder open per Play).
bool runResume(const char* path, double at, int n, bool expectSeek, const StepOptions& opt) {
    if (opt.checksum) unsetenv("PIXELVR_DRM_PRIME");
    struct Heard {
        Clock::time_point when;
        size_t at;  // index into `sound`
    };
    std::mutex soundMutex;
    std::vector<int16_t> sound;  // left channel
    std::vector<Heard> chunks;
    MediaEngine media;
    media.setStepPathMode(opt.mode);
#ifdef PIXELVR_HAVE_PULSE
    media.setAudioSinkForTest([&](const int16_t* s, size_t frames) {
        std::lock_guard<std::mutex> lock(soundMutex);
        chunks.push_back({Clock::now(), sound.size()});
        for (size_t i = 0; i < frames; ++i) sound.push_back(s[2 * i]);
    });
#endif
    if (!check(media.open(path), "could not open video")) return false;
    media.setPaused(true);
    Reference reference;
    reference.hashing = opt.checksum;
    if (!check(reference.decode(path, media.currentVideoStream(), false), "straight decode failed")) return false;
    if (opt.checksum && !check(reference.hashable, "--checksum: the straight decode is not 8-bit 4:2:0")) return false;
    SoundReference file;
    const bool haveSound = !media.audioStreams().empty() && file.decode(path, media.currentAudioStream());
    const bool haveLines = !media.subtitleStreams().empty();
    if (haveLines) media.setSubtitleStream(media.subtitleStreams().front().index);
    const double frameDur = 1.0 / std::max(1.0, media.frameRate());
    std::cout << std::fixed << std::setprecision(3) << "Decoder: " << media.codecName() << (media.drmActive() ? " (zero-copy)" : "")
              << " | " << reference.stamps.size() << " pictures | sound " << (haveSound ? "yes" : "no") << " | subtitles "
              << (haveLines ? "yes" : "no") << '\n';
    Consumer consumer;
    consumer.hashing = opt.checksum;
    const auto indexOf = [&](int64_t stamp) {
        return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
    };
    const auto pictureMatches = [&] {
        if (!opt.checksum) return true;
        const auto it = reference.hashes.find(consumer.stamp);
        return check(consumer.hashed && it != reference.hashes.end() && it->second == consumer.hash,
                     "a picture differs from the straight decode's");
    };
    auto lastOpen = Clock::now();
    uint32_t opensSeen = media.decoderOpenCount();
    // (Every seek opens a session: on the hardware never sooner than 1.6 s after the last one.)
    const auto openGap = [&] {
        if (media.decoderOpenCount() != opensSeen) {
            opensSeen = media.decoderOpenCount();
            lastOpen = Clock::now();
        }
        while (Clock::now() - lastOpen < 1600ms) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
    };
    const auto seekTo = [&](double t) {
        media.setPaused(true);
        openGap();
        media.seek(t);
        const bool ok = consumer.wait(media, true);
        openGap();
        return check(ok, "a paused seek showed no picture") && pictureMatches();
    };
    const auto steps = [&](int direction, int count) {
        for (int i = 0; i < count; ++i) {
            const size_t k = indexOf(consumer.stamp);
            if (!check(direction < 0 ? media.stepBackward() : media.stepForward(), "a step was refused") ||
                !check(consumer.wait(media), "a step showed no picture") ||
                !check(consumer.stamp == reference.stamps[direction < 0 ? k - 1 : k + 1], "a step showed another picture") ||
                !pictureMatches()) return false;
        }
        return true;
    };
    // The picture on the screen is reference.stamps[k]: Play, then `watch` seconds of playback.
    std::vector<double> firstMs, firstSound, avOffsets;
    const auto playFrom = [&](const char* what, double watch) {
        const size_t k = indexOf(consumer.stamp);
        const double shown = consumer.stamp * reference.tick;
        const uint32_t opens = media.decoderOpenCount();
        const uint64_t late = media.lateFrames();
        size_t soundFrom = 0, chunksFrom = 0;
        {
            std::lock_guard<std::mutex> lock(soundMutex);
            soundFrom = sound.size();
            chunksFrom = chunks.size();
        }
        if (expectSeek) openGap();
        const auto t0 = Clock::now();
        const PlayKind kind = pressPlay(media);
        if (!check(kind == (expectSeek ? PlayKind::Seek : PlayKind::InPlace), expectSeek ? "Play did not seek" : "Play did not go on in place")) {
            std::cout << "(" << what << ": " << media.stepStats().playWhy << ")\n";
            return false;
        }
        size_t want = expectSeek ? k : k + 1;
        size_t skipped = 0;
        int pictures = 0;
        double ms = 0.0;
        Clock::time_point firstAt{};
        double firstPts = 0.0;
        int wrongLines = 0, lines = 0;
        const auto limit = t0 + 10s;
        for (;;) {
            const auto now = Clock::now();
            if (consumer.poll(media)) {
                const size_t got = indexOf(consumer.stamp);
                if (pictures == 0) {
                    ms = std::chrono::duration<double, std::milli>(now - t0).count();
                    firstAt = now;
                    firstPts = consumer.stamp * reference.tick;
                    if (!check(got == want && reference.stamps[got] == consumer.stamp, "the first picture after Play is not the expected one")) {
                        std::cout << "(" << what << ": shown " << shown << ", then " << firstPts << ")\n";
                        return false;
                    }
                } else {
                    if (!check(got >= want, "playback repeated a picture or went back")) return false;
                    skipped += got - want;
                }
                want = got + 1;
                ++pictures;
                if (!pictureMatches()) return false;
                if (haveLines && consumer.stamp * reference.tick < media.duration() - 1.0) {
                    // (A moment for the reader that fetches what began before.)
                    const double t = consumer.stamp * reference.tick;
                    if (std::chrono::duration<double>(now - firstAt).count() > 0.35 && std::fmod(t, 1.0) > 0.1 && std::fmod(t, 1.0) < 0.9) {
                        std::string line;
                        media.subtitleAt(t, line, true);
                        ++lines;
                        if (line != "line " + std::to_string(static_cast<int>(t))) ++wrongLines;
                    }
                }
            }
            if (pictures > 0 && std::chrono::duration<double>(now - firstAt).count() >= watch) break;
            if (media.eof() || now > limit) break;
            std::this_thread::sleep_for(500us);
        }
        if (!check(pictures > 0, "no picture after Play")) return false;
        opensSeen = expectSeek ? opensSeen : opens;
        if (!check(media.decoderOpenCount() == opens + (expectSeek ? 1 : 0), "Play opened a decoder session")) return false;
        firstMs.push_back(ms);
        std::cout << what << ": shown " << shown << ", first picture " << firstPts << " after " << ms << " ms, " << pictures
                  << " pictures, " << skipped << " skipped (" << (media.lateFrames() - late) << " late)";
        bool ok = check(skipped <= static_cast<size_t>(std::max(1.0, 0.04 * pictures)), "playback after Play skipped pictures");
        if (haveSound && watch >= 0.4) {
            std::lock_guard<std::mutex> lock(soundMutex);
            const size_t have = sound.size() - soundFrom;
            if (!check(have >= 9600 && chunks.size() > chunksFrom, "no sound after Play")) return false;
            // The first sound heard, and one about 60 % on: where in the file they are from, against the picture clock
            // (the engine writes a sample 45 ms before it is due).
            double match = 0.0;
            const double begins = file.find(sound.data() + soundFrom + 480, 2048, shown - 0.7, shown + 1.0, match) - 480 / 48000.0;
            firstSound.push_back((begins - shown) * 1000.0);
            const Heard& c = chunks[chunksFrom + (chunks.size() - chunksFrom) * 6 / 10];
            const double clockThere = firstPts + std::chrono::duration<double>(c.when - firstAt).count() + 0.045;
            double match2 = 0.0;
            const double heard = sound.size() - c.at >= 2048 ? file.find(sound.data() + c.at, 2048, clockThere - 0.7, clockThere + 0.7, match2) : NAN;
            avOffsets.push_back((heard - clockThere) * 1000.0);
            std::cout << "; sound begins " << firstSound.back() << " ms from the shown picture (match " << match << "), later "
                      << avOffsets.back() << " ms ahead of the pictures (match " << match2 << ")";
            ok = check(std::abs(begins - shown) <= frameDur, "the sound does not begin at the shown picture") && ok;
            ok = check(std::abs(heard - clockThere) <= frameDur + 0.015, "sound and pictures are apart") && ok;
        }
        if (haveLines) {
            std::cout << "; " << lines << " subtitle checks, " << wrongLines << " wrong";
            ok = check(wrongLines == 0, "the wrong subtitle was shown after Play") && ok;
        }
        std::cout << '\n';
        return ok;
    };
    const auto pause = [&] {
        media.setPaused(true);
        while (consumer.poll(media)) {}
    };

    // 1. Steps on, back, back and on, and back over a keyframe; Play each time, on the one session.
    if (!seekTo(at)) return false;
    if (!steps(1, n) || !playFrom("Forward steps", 1.0)) return false;
    pause();
    if (!steps(-1, n) || !playFrom("Back steps", 1.0)) return false;
    pause();
    if (!steps(-1, n) || !steps(1, std::max(1, n / 2)) || !playFrom("Back and forward", 1.0)) return false;
    pause();
    if (!expectSeek) {
        // (The session goes back to the shown picture when the steps rest: Play is as quick as after a plain pause.)
        if (!steps(-1, n)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(pixelvr::step_stock::kParkAfterMs) + 900ms);
        if (!playFrom("Back steps, then a rest", 1.0) || !check(firstMs.back() < 60.0, "Play waited for the session after a rest")) return false;
        pause();
    }
    {
        // (To the picture two before the keyframe at or before here, and Play over it.)
        const auto key = std::upper_bound(reference.keys.begin(), reference.keys.end(), consumer.stamp);
        if (key != reference.keys.begin()) {
            const size_t to = indexOf(*std::prev(key));
            const size_t from = indexOf(consumer.stamp);
            if (to >= 3 && from > to) {
                if (from - to > 60) {
                    if (!seekTo(reference.stamps[to + 3] * reference.tick)) return false;
                }
                if (!steps(-1, static_cast<int>(indexOf(consumer.stamp) - (to - 2))) || !playFrom("Back over a keyframe", 1.0)) return false;
                pause();
            }
        }
    }
    // 2. Play, Pause and a step in quick succession: never another picture than the neighbour.
    if (!expectSeek) {
        const uint32_t opens = media.decoderOpenCount();
        std::mt19937 rng(7);
        for (int i = 0; i < 40; ++i) {
            const size_t k = indexOf(consumer.stamp);
            const int d = rng() % 2 ? 1 : -1;
            if (k < 2 || k + 40 > reference.stamps.size()) break;
            if (media.decoderOpenCount() - opens >= 3) {  // (Plays that had to seek; the engine keeps 1.5 s between them)
                std::cout << "(stopped after " << i << " rounds: 3 sessions opened)\n";
                break;
            }
            if (!check(d < 0 ? media.stepBackward() : media.stepForward(), "a step after Play and Pause was refused")) return false;
            if (rng() % 3 != 0) {  // (else Play over the running step)
                if (!check(consumer.wait(media) && consumer.stamp == reference.stamps[d < 0 ? k - 1 : k + 1], "a step after Play and Pause showed another picture")) {
                    std::cout << "(round " << i << ", " << (d < 0 ? "back" : "forward") << " from " << reference.stamps[k] << " to " << consumer.stamp << ")\n";
                    printStepStats("there", media);
                    return false;
                }
                if (!pictureMatches()) return false;
            }
            PlaybackCheck playback{reference, media, consumer, opt.checksum, indexOf(consumer.stamp), media.lateFrames()};
            media.setPaused(false);
            const auto until = Clock::now() + std::chrono::milliseconds(rng() % 4 == 0 ? 0 : rng() % 90);
            const size_t before = playback.last;
            bool again = false;  // (a Play that seeks first shows the picture that was up)
            while (Clock::now() < until) {
                if (consumer.poll(media)) {
                    if (!again && playback.pictures == 0 && indexOf(consumer.stamp) == before) {
                        again = true;
                        if (!pictureMatches()) return false;
                    } else if (!playback.took()) {
                        std::cout << "(round " << i << ": " << reference.stamps[before] << " was shown, now " << consumer.stamp << ")\n";
                        return false;
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            media.setPaused(true);
            // (A seek of Play's own, over a cancelled scan, first shows the picture that was up.)
            const auto settle = Clock::now() + 5s;
            std::this_thread::sleep_for(5ms);
            while (media.seekPending() && Clock::now() < settle) {
                if (consumer.poll(media) && !pictureMatches()) return false;
                std::this_thread::sleep_for(1ms);
            }
        }
        std::cout << "Quick Play / Pause / step: " << (media.decoderOpenCount() - opens) << " sessions opened (Plays that had to seek)\n";
        printStepStats("after the quick succession", media);
        if (!steps(-1, 2) || !playFrom("After the quick succession", 1.0)) return false;
        pause();
    }
    // 3. A scrub right after Play.
    if (!steps(-1, 2)) return false;
    media.setPaused(false);
    if (!check(media.beginScrub() && !media.paused(), "beginScrub right after Play was refused")) return false;
    if (media.scrubPreview(at * 0.5)) {
        const auto until = Clock::now() + 5s;
        while (media.scrubPreviewBusy() && Clock::now() < until) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
    }
    while (consumer.poll(media)) {}
    openGap();
    {
        const double release = reference.stamps[indexOf(static_cast<int64_t>(at / reference.tick))] * reference.tick;
        media.endScrub(release);
        if (!check(consumer.wait(media, true) && std::abs(consumer.stamp * reference.tick - release) < 0.5 * frameDur && !media.paused(),
                   "the scrub's release after Play is not exact")) return false;
        std::cout << "Scrub right after Play: released at " << consumer.stamp * reference.tick << '\n';
    }
    // 4. On to the end of the file, and from the start again.
    {
        const size_t count = reference.stamps.size();
        if (!seekTo(reference.stamps[count - 1 - static_cast<size_t>(1.2 / frameDur)] * reference.tick)) return false;
        if (!steps(-1, 3)) return false;
        const uint32_t opens = media.decoderOpenCount();
        if (expectSeek) openGap();
        const PlayKind kind = pressPlay(media);
        if (!check(kind == (expectSeek ? PlayKind::Seek : PlayKind::InPlace), "Play near the end")) return false;
        const auto until = Clock::now() + 12s;
        while (Clock::now() < until && !(media.eof() && consumer.stamp == reference.stamps.back())) {
            consumer.poll(media);
            std::this_thread::sleep_for(1ms);
        }
        if (!check(media.eof() && consumer.stamp == reference.stamps.back(), "playback in place did not reach the last picture and the end")) return false;
        if (!check(expectSeek || media.decoderOpenCount() == opens, "a session was opened on the way to the end")) return false;
        openGap();
        media.seek(0.0);  // (as the loop does)
        if (!check(consumer.wait(media, true) && consumer.stamp == reference.stamps.front() && !media.eof(), "the loop did not start at the first picture")) return false;
        std::cout << "To the end and around: fine\n";
        pause();
    }
    reportLatencies("Play to the first picture", firstMs);
    printStepStats("at the end of the run", media);
    std::cout << "PASS: Play after frame steps\n";
    return true;
}
} // namespace

// --park: short GOPs, where the session often holds the next keyframe already. Back over a keyframe, a rest (the session goes
// back to where Play goes on), a step, and Play: nothing may be handed to software or opened. Then Play and Pause
// at once with a stock ahead, and less memory than before: the copies Play had taken count again. (--copies: GPU copies.)
bool runPark(const char* path, const StepOptions& opt) {
    using pixelvr::step_stock::Lease;
    if (opt.checksum && !opt.map) unsetenv("PIXELVR_DRM_PRIME");
    MediaEngine media;
    media.setStepPathMode(opt.mode);
    if (!check(media.open(path), "could not open video")) return false;
    media.setPaused(true);
    Reference reference;
    reference.hashing = opt.checksum;
    if (!check(reference.decode(path, media.currentVideoStream(), false), "straight decode failed")) return false;
    if (!check(reference.keys.size() >= 5, "the clip has too few keyframes")) return false;
    Consumer consumer;
    consumer.hashing = opt.checksum;
    const auto indexOf = [&](int64_t stamp) {
        return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
    };
    const auto matches = [&] {
        return !opt.checksum || check(consumer.hashed && reference.hashes[consumer.stamp] == consumer.hash, "a picture differs from the straight decode's");
    };
    const auto walk = [&](int d, int count, int ms) {
        for (int i = 0; i < count; ++i) {
            const size_t k = indexOf(consumer.stamp);
            if (!check((d < 0 ? media.stepBackward() : media.stepForward()) && consumer.wait(media), "a step gave no picture")) return false;
            if (!check(consumer.stamp == reference.stamps[d < 0 ? k - 1 : k + 1], "a step showed another picture than the neighbour") || !matches()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
        return true;
    };
    const auto play = [&](size_t pictures) {
        size_t last = indexOf(consumer.stamp);
        const size_t end = last + pictures;
        if (!check(pressPlay(media) == PlayKind::InPlace, "Play after the steps had to seek")) return false;
        const auto until = Clock::now() + 5s;
        while (last < end && Clock::now() < until) {
            if (consumer.poll(media)) {
                const size_t k = indexOf(consumer.stamp);
                if (!check(k > last && k <= last + 6, "Play after the steps showed another picture") || !matches()) return false;
                last = k;
            }
            std::this_thread::sleep_for(500us);
        }
        return check(last >= end, "Play after the steps did not go on");
    };
    std::cout << media.codecName() << (media.drmActive() ? " (zero-copy)" : "") << ", " << reference.keys.size() << " keyframes\n";
    int round = 0;
    for (const int into : {30, 33, 35, 41, 50}) {
        const size_t key = indexOf(reference.keys[2 + static_cast<size_t>(round++) % (reference.keys.size() - 4)]);
        media.seek(reference.stamps[key + static_cast<size_t>(into)] * reference.tick);
        if (!check(consumer.wait(media, true), "paused seek produced no picture")) return false;
        const uint32_t opens = media.decoderOpenCount();
        // (Decoding ahead and the way back are over within a moment: then a pause costs next to nothing.)
        const auto rest = [&] {
            std::this_thread::sleep_for(1300ms);
            const auto cpu = std::clock();
            std::this_thread::sleep_for(500ms);
            const double ms = 1000.0 * static_cast<double>(std::clock() - cpu) / CLOCKS_PER_SEC;
            std::cout << "Rest: " << ms << " ms of CPU in 500 ms\n";
            return check(ms < 150.0, "a paused video keeps the CPU busy");
        };
        if (!walk(-1, into + 6, 4) || !rest() || !walk(1, 2, 4) || !walk(-1, 30, 4) || !rest()) return false;
        if (!walk(1, 1, 4) || !play(12)) return false;
        media.setPaused(true);
        while (consumer.poll(media)) {}
        const auto st = media.stepStats();
        if (!check(st.handedOver == 0 && media.decoderOpenCount() == opens, "the steps went to software or opened a session")) {
            printStepStats("after the round", media);
            return false;
        }
    }
    printStepStats("after the rests", media);

    // (Budgets that keep some 30 pictures ahead, then too few for as many.)
    const int64_t picture = std::max<int64_t>(1, media.stepStats().stockPeakBytes / std::max(1, media.stepStats().stockPeak));
    const auto budget = [&](int64_t pictures) { setenv("PIXELVR_STEP_STOCK_MB", std::to_string(pictures * picture / pixelvr::step_stock::kMiB + 1).c_str(), 1); };
    const size_t key = indexOf(reference.keys[2]);
    budget(64);
    media.seek(reference.stamps[key + 20] * reference.tick);
    if (!check(consumer.wait(media, true), "paused seek produced no picture") || !walk(1, 34, 4) || !walk(-1, 30, 4)) return false;
    std::this_thread::sleep_for(100ms);
    const uint32_t opens = media.decoderOpenCount();
    if (!play(1)) return false;
    media.setPaused(true);
    while (consumer.poll(media)) {}
    budget(26);
    if (!walk(-1, 1, 200)) return false;
    std::cout << "After Play, Pause and less memory: " << media.stepStats().stock << " pictures, " << Lease::leased() / picture << " lent, "
              << pixelvr::DmabufCopier::allocatedBytes() / picture << " copies, room for " << pixelvr::step_stock::budgetBytes() / picture << '\n';
    if (!check(Lease::leased() > 0 && Lease::leased() <= pixelvr::step_stock::budgetBytes(), "the pictures Play had taken are not counted")) return false;
    if (opt.copies && !check(pixelvr::DmabufCopier::allocatedBytes() > 0, "--copies: the stock is not made of GPU copies")) return false;
    if (!walk(-1, 60, 4) || !walk(1, 40, 4) || !check(pixelvr::DmabufCopier::allocatedBytes() <= pixelvr::step_stock::budgetBytes(), "more memory than the budget")) return false;
    if (!check(media.stepStats().handedOver == 0 && media.decoderOpenCount() == opens, "the steps went to software or opened a session")) return false;
    std::cout << "PASS: rests and memory\n";
    return true;
}

// --pause-over: Play over a back step that has not found its keyframe yet, then Pause and frame forward while Play is still starting
// that GOP again. The step must be answered. (With a decoder that stalls right after each keyframe, so there is time for it.)
bool runPauseOver(const char* path, const StepOptions& opt) {
    if (opt.checksum) unsetenv("PIXELVR_DRM_PRIME");
    MediaEngine media;
    media.setStepPathMode(opt.mode);
    if (!check(media.open(path), "could not open video")) return false;
    media.setPaused(true);
    Reference reference;
    if (!check(reference.decode(path, media.currentVideoStream(), false) && reference.keys.size() >= 4, "straight decode failed")) return false;
    Consumer consumer;
    const auto indexOf = [&](int64_t stamp) {
        return static_cast<size_t>(std::lower_bound(reference.stamps.begin(), reference.stamps.end(), stamp) - reference.stamps.begin());
    };
    std::vector<double> waits;
    const size_t key = indexOf(reference.keys[2]);
    for (size_t at = key - 6; at <= key + 1; ++at) {
        media.seek(reference.stamps[at] * reference.tick);
        if (!check(consumer.wait(media, true) && consumer.stamp == reference.stamps[at], "paused seek produced no picture")) return false;
        if (!check(media.stepBackward(), "a step was refused")) return false;
        std::this_thread::sleep_for(30ms);
        media.setPaused(false);
        std::this_thread::sleep_for(30ms);
        media.setPaused(true);
        while (consumer.poll(media)) {}
        const size_t shown = indexOf(consumer.stamp);
        const auto t0 = Clock::now();
        if (!check(media.stepForward() && consumer.wait(media), "a step over a starting Play gave no picture")) return false;
        waits.push_back(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        if (!check(consumer.stamp == reference.stamps[shown + 1], "a step showed another picture than the neighbour") ||
            !check(waits.back() < 4000.0, "a step over a starting Play was not answered")) return false;
    }
    reportLatencies("Frame forward over a starting Play", waits);
    printStepStats("at the end", media);
    if (!check(media.stepStats().handedOver == 0, "a step went to software")) return false;
    std::cout << "PASS: Pause and a step over a starting Play\n";
    return true;
}

int main(int argc, char** argv) {
    bool pairs = false, edges = false, scrub = false;
    long holdMs = 0;
    ScrubOptions scrubOpt;
    StepOptions stepOpt;
    long cancelSeed = -1, stockSeed = -1, dockSeed = -1;
    double maxWait = 80.0;
    int limitMs = 5000;
    bool looseSeek = false, playOver = false;
    bool resume = false, expectSeek = false, two = false, park = false, pauseOver = false;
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
        else if (flag == "--hw") scrubOpt.mode = stepOpt.mode = 1;
        else if (flag == "--cpu") scrubOpt.mode = stepOpt.mode = 2;
        else if (flag == "--power") scrubOpt.power = stepOpt.power = true;
        else if (flag == "--checksum") stepOpt.checksum = true;
        else if (flag == "--probe") stepOpt.probe = true;
        else if (flag == "--mixed" && i + 1 < argc) {
            char* e = nullptr;
            stepOpt.mixedSeed = std::strtol(argv[++i], &e, 10);
            if (e == argv[i] || *e != '\0' || stepOpt.mixedSeed < 0) argc = 0;
        }
        else if (flag == "--map") stepOpt.map = true;
        else if (flag == "--copies") stepOpt.copies = true;
        else if (flag == "--two") two = true;
        else if (flag == "--park") park = true;
        else if (flag == "--pause-over") pauseOver = true;
        else if (flag == "--stock") {
            if (number(i, 0.0, 2e9, v)) stockSeed = static_cast<long>(v);
            else argc = 0;
        } else if (flag == "--dock") {
            if (number(i, 0.0, 2e9, v)) dockSeed = static_cast<long>(v);
            else argc = 0;
        } else if (flag == "--max-wait") {
            if (number(i, 1.0, 60000.0, v)) maxWait = v;
            else argc = 0;
        }
        else if (flag == "--loose-seek") looseSeek = true;
        else if (flag == "--resume") resume = true;
        else if (flag == "--expect-seek") expectSeek = true;
        else if (flag == "--cancel") {
            if (number(i, 0.0, 2e9, v)) cancelSeed = static_cast<long>(v);
            else argc = 0;
        } else if (flag == "--play-over") {
            if (number(i, 0.0, 2e9, v)) cancelSeed = static_cast<long>(v);
            else argc = 0;
            playOver = true;
        } else if (flag == "--limit") {
            if (number(i, 100.0, 60000.0, v)) limitMs = static_cast<int>(v);
            else argc = 0;
        }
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
                     "                       [--hw | --cpu] [--checksum] [--mixed <seed>] [--probe] [--power]\n"
                     "       frame_step_test <video> <pause-seconds> <steps> --resume [--expect-seek] [--hw] [--checksum]\n"
                     "       frame_step_test <video> <pause-seconds> <steps> --stock <seed> [--max-wait <ms>] [--fs3d]\n"
                     "       frame_step_test <video> <pause-seconds> <steps> --two [--max-wait <ms>]\n"
                     "       frame_step_test <video> 0 1 --park\n"
                     "                       [--hw | --cpu] [--checksum [--map]] [--copies]\n"
                     "       frame_step_test <video> 0 1 --pause-over [--hw]\n"
                     "       frame_step_test <video> 0 <rounds> --dock <seed> [--hw | --cpu] [--checksum]\n"
                     "       frame_step_test <video> 0 <rounds> --cancel <seed> [--limit <ms>] [--loose-seek]\n"
                     "                       [--hw | --cpu] [--checksum]\n"
                     "       frame_step_test <video> 0 <rounds> --play-over <seed> [--limit <ms>] [--hw] [--checksum]\n"
                     "       frame_step_test <video> <release-seconds> <previews> --scrub [--fs3d] [--hw | --cpu]\n"
                     "                       [--pace <ms>] [--drag-seconds <s>] [--speed <media s per s>] [--power] [--quick] [--legacy]\n";
        return 2;
    }
    char* end = nullptr;
    const double seconds = std::strtod(argv[2], &end);
    if (end == argv[2] || *end != '\0' || !std::isfinite(seconds) || seconds < 0.0) return 2;
    const long steps = std::strtol(argv[3], &end, 10);
    if (end == argv[3] || *end != '\0' || steps < 1 || steps > 10000) return 2;
    if (cancelSeed >= 0) return runCancel(argv[1], cancelSeed, static_cast<int>(steps), limitMs, looseSeek, playOver, stepOpt) ? 0 : 1;
    if (dockSeed >= 0) return runDock(argv[1], dockSeed, std::max(5, static_cast<int>(steps)), stepOpt) ? 0 : 1;
    if (stockSeed >= 0) return runStock(argv[1], seconds, static_cast<int>(steps), stockSeed, pairs, maxWait, stepOpt) ? 0 : 1;
    if (park) return runPark(argv[1], stepOpt) ? 0 : 1;
    if (pauseOver) return runPauseOver(argv[1], stepOpt) ? 0 : 1;
    if (two) return runTwo(argv[1], seconds, static_cast<int>(steps), maxWait, stepOpt) ? 0 : 1;
    if (resume) return runResume(argv[1], seconds, static_cast<int>(steps), expectSeek, stepOpt) ? 0 : 1;
    if (scrub) return runScrub(argv[1], seconds, static_cast<int>(steps), pairs, scrubOpt) ? 0 : 1;
    return run(argv[1], seconds, static_cast<int>(steps), pairs, edges, static_cast<int>(holdMs), stepOpt) ? 0 : 1;
}
