// Pause and Play must not move the video: what plays after a pause goes on where it stopped, however long the
// pause was. (30 Dec 2026: the decode thread, waiting for room in the full frame queue, did not see a pause, so
// the clock ran on through it. After a pause of up to about a second as many pictures were skipped as the pause
// was long; Watch Together, which pauses for a moment to let the others catch up, gained nothing by it and did it
// again and again.) The real MediaEngine, software decoding, sound into a test sink. Needs the ffmpeg CLI.
// Development tool, never released.
//
//   pause_clock_test <scratch dir> [--hardware]
//
// --hardware: one file through the hardware path (LD_PRELOAD tools/fake_v4l2.cpp, see tools/fake_v4l2_test.sh).

#include "media/media_engine.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <unistd.h>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using pixelvr::MediaEngine;

namespace {

int gChecks = 0, gFailed = 0;
std::mutex gPrint;
bool gHardware = false;

void check(bool ok, const std::string& what, const std::string& detail = {}) {
    std::lock_guard<std::mutex> lk(gPrint);
    ++gChecks;
    if (!ok) ++gFailed;
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : " - ", detail.c_str());
}

double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

std::string num(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    return b;
}

// The player's frame loop: takes the picture that is due, 72 times a second or so.
struct Loop {
    MediaEngine& media;
    int shown = 0;
    bool zeroCopy = false;
    void run(double seconds, const std::function<bool()>& until = {}) {
        const auto t0 = Clock::now();
        pixelvr::VideoFrame f;
        while (since(t0) < seconds) {
            if (media.needsFrameRelease()) media.confirmFrameRelease();
            if (media.drmActive()) {
                pixelvr::DrmVideoFrame g;
                if (media.latestDrmFrame(g)) {
                    ++shown;
                    zeroCopy = true;
                    if (g.fd >= 0) ::close(g.fd);
                }
            } else if (media.latestFrame(f)) {
                ++shown;
            }
            if (until && until()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(7));
        }
    }
};

bool make(const std::string& args, const fs::path& out) {
    const std::string cmd = "ffmpeg -v error -y " + args + " '" + out.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

void pausesOf(const fs::path& file, const std::string& name, bool video) {
    MediaEngine media;
    media.setAudioSinkForTest([](const int16_t*, size_t) {});
    if (!media.open(file.string())) {
        check(false, name + ": opens");
        return;
    }
    Loop loop{media};
    media.setPaused(false);
    loop.run(10, [&] { return media.position() > 1.0; });
    check(media.position() > 1.0 && (!gHardware || media.decoderOpenCount() > 0), name + ": plays",
          !gHardware ? "" : loop.zeroCopy ? "hardware decoder, zero-copy" : "hardware decoder, copied pictures");
    for (const double length : {0.05, 0.2, 0.35, 0.5, 0.7, 0.9, 1.1, 1.5, 2.2}) {
        const std::string tag = name + ": a pause of " + num(length) + " s";
        const uint64_t late = media.lateFrames(), waits = media.clockWaits();
        const double before = media.position();
        media.setPaused(true);
        const double at = media.position();
        loop.run(length);
        const double still = media.position();
        media.setPaused(false);
        const auto t0 = Clock::now();
        loop.run(1.2);
        const double played = since(t0), after = media.position();
        // (position() is the shown picture's time: up to one picture behind the clock at either end.)
        const double gained = (after - at) - played;
        check(std::fabs(gained) < 0.15, tag + " moves nothing", num(gained) + " s off");
        check(std::fabs(still - before) < 0.15, tag + ": the position stands still", num(still - before) + " s");
        if (video) {
            check(media.lateFrames() - late <= 2 && media.clockWaits() == waits, tag + " skips no picture",
                  std::to_string(media.lateFrames() - late) + " skipped, clock set back " + std::to_string(media.clockWaits() - waits) + " times");
        }
    }
    // Pause and Play in quick succession, the last one wins.
    {
        const double at = media.position();
        const auto t0 = Clock::now();
        double paused = 0;
        for (int i = 0; i < 25; ++i) {
            media.setPaused(true);
            const auto p0 = Clock::now();
            loop.run(0.02 + 0.003 * (i % 5));
            media.setPaused(false);
            paused += since(p0);
            loop.run(0.03);
        }
        loop.run(1.0);
        const double off = (media.position() - at) - (since(t0) - paused);
        check(std::fabs(off) < 0.4, name + ": 25 quick pauses add up to nothing", num(off) + " s off");
        media.setPaused(true);
        media.setPaused(false);
        media.setPaused(true);
        const double stop = media.position();
        loop.run(0.8);
        check(std::fabs(media.position() - stop) < 0.15, name + ": pause, play, pause at once stands still");
    }
    // A skip while paused, then Play.
    media.seek(12.0);
    loop.run(3, [&] { return !media.seekPending(); });
    loop.run(0.6);
    check(std::fabs(media.position() - 12.0) < 0.3, name + ": a skip while paused lands and stays", num(media.position()));
    media.setPaused(false);
    const auto t0 = Clock::now();
    loop.run(1.5);
    const double off = media.position() - 12.0 - since(t0);
    check(off < 0.15 && off > -0.6, name + ": and plays on from there", num(off) + " s off");
    media.close();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: pause_clock_test <scratch dir> [--hardware]\n");
        return 2;
    }
    const fs::path dir = argv[1];
    gHardware = argc > 2 && std::string(argv[2]) == "--hardware";
    if (gHardware) {
        // (The preload is for this process, not for the CLI.)
        const char* preload = std::getenv("LD_PRELOAD");
        const std::string lib = preload != nullptr ? preload : "";
        ::unsetenv("LD_PRELOAD");
        const bool made = make("-f lavfi -i testsrc2=size=640x352:rate=24:duration=40 -f lavfi -i sine=frequency=440:sample_rate=48000:duration=40 "
                               "-c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 48 -bf 2 -c:a aac", dir / "hw.mp4");
        if (!lib.empty()) ::setenv("LD_PRELOAD", lib.c_str(), 1);
        check(made, "test file");
        if (made) pausesOf(dir / "hw.mp4", "hardware", true);
        std::printf("%d checks, %d failed\n", gChecks, gFailed);
        return gFailed == 0 ? 0 : 1;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string sound = " -f lavfi -i sine=frequency=440:sample_rate=48000:duration=40 ";
    const auto video = [&](int fps) {
        return "-f lavfi -i testsrc2=size=320x180:rate=" + std::to_string(fps) + ":duration=40";
    };
    const std::string x264 = " -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 24 ";
    const bool made = make(video(24) + sound + x264 + "-c:a aac", dir / "24.mp4") &&
                      make(video(10) + sound + x264 + "-c:a aac", dir / "10.mp4") &&
                      make(video(24) + x264, dir / "silent.mp4") && make(sound + "-c:a flac", dir / "sound.flac");
    check(made, "test files");
    if (made) {
        // (All at once: each mostly waits.)
        std::thread a([&] { pausesOf(dir / "24.mp4", "24 fps", true); });
        std::thread b([&] { pausesOf(dir / "10.mp4", "10 fps", true); });
        std::thread c([&] { pausesOf(dir / "silent.mp4", "no sound", true); });
        std::thread d([&] { pausesOf(dir / "sound.flac", "music", false); });
        a.join();
        b.join();
        c.join();
        d.join();
    }
    std::printf("%d checks, %d failed\n", gChecks, gFailed);
    return gFailed == 0 ? 0 : 1;
}
