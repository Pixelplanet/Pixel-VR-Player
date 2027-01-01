// A recording whose own clock does not start at 0 (TV recordings, camcorder files: 1.4 s, 10 minutes, 14 hours)
// plays, skips, scrubs, steps and ends like any other file. (1 Jan 2027: every skip in such a file went to its
// start, and the time line stood at its end.) The picture's brightness is its time, so a check never trusts the
// player's own clock. The real MediaEngine, software decoding, sound into a test sink. Needs the ffmpeg CLI.
// Development tool, never released.
//
//   file_clock_test <scratch dir>
//   file_clock_test --file <recording> ...    a real one: where skips land, and whether the scrub has pictures

#include "media/media_engine.hpp"
#include "media/scrub_preview.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using pixelvr::MediaEngine;

namespace {

constexpr double kLength = 12.0;
int gChecks = 0, gFailed = 0;
std::mutex gPrint;

void check(bool ok, const std::string& what, const std::string& detail = {}) {
    std::lock_guard<std::mutex> lk(gPrint);
    ++gChecks;
    if (!ok) ++gFailed;
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : " - ", detail.c_str());
}

std::string num(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    return b;
}

bool near(double a, double b, double tolerance) { return std::fabs(a - b) <= tolerance; }

// Luma 20 + 15 per second (see `picture` in main).
double timeOfLuma(double luma) { return (luma - 20.0) / 15.0; }

struct Loop {
    MediaEngine& media;
    pixelvr::VideoFrame frame;
    // The left half's brightness.
    double pictureTime() const {
        double sum = 0;
        int n = 0;
        for (int y = 0; y < frame.height; ++y)
            for (int x = 8; x < frame.width / 2 - 8; ++x, ++n) sum += frame.y[static_cast<size_t>(y) * frame.width + x];
        return n == 0 ? -1.0 : timeOfLuma(sum / n);
    }
    // The right half never changes: a checkerboard. Decoding that began between two whole pictures shows it
    // grey or smeared. 0 = as it was made, in luma steps.
    double damage() const {
        double sum = 0;
        int n = 0;
        for (int y = 0; y < frame.height; ++y)
            for (int x = frame.width / 2 + 8; x < frame.width; ++x, ++n)
                sum += std::fabs(frame.y[static_cast<size_t>(y) * frame.width + x] - ((x / 16 + y / 16) % 2 != 0 ? 200.0 : 50.0));
        return n == 0 ? 255.0 : sum / n;
    }
    bool run(double seconds, const std::function<bool()>& until = {}) {
        const auto t0 = Clock::now();
        while (std::chrono::duration<double>(Clock::now() - t0).count() < seconds) {
            if (media.needsFrameRelease()) media.confirmFrameRelease();
            media.latestFrame(frame);
            if (until && until()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
};

// `keys`: how far apart the full pictures that have a time of their own are, at most.
void wholeFile(const fs::path& file, const std::string& name, double keys) {
    MediaEngine media;
    media.setAudioSinkForTest([](const int16_t*, size_t) {});
    if (!media.open(file.string())) {
        check(false, name + ": opens");
        return;
    }
    Loop loop{media, {}};
    // (A program stream's length is an estimate to a few tenths.)
    check(near(media.duration(), kLength, 0.3), name + ": length", num(media.duration()));
    check(media.videoStartTime() < 0.2, name + ": frame numbers count from the first picture", num(media.videoStartTime()));
    check(media.position() < 0.5, name + ": starts at 0", num(media.position()));
    media.setPaused(false);
    loop.run(5, [&] { return media.position() > 1.0; });
    check(near(media.position(), 1.0, 0.3) && near(loop.pictureTime(), media.position(), 0.2), name + ": plays, the clock is the picture's",
          num(media.position()) + ", picture " + num(loop.pictureTime()));
    const auto skip = [&](double to, const std::string& what, const std::function<void()>& ask) {
        ask();
        check(near(media.position(), to, 0.1), name + ": " + what + " shows the target at once", num(media.position()));
        loop.run(5, [&] { return !media.seekPending(); });
        check(near(media.position(), to, 0.15) && near(loop.pictureTime(), to, 0.2), name + ": " + what + " lands there",
              num(media.position()) + ", picture " + num(loop.pictureTime()));
        check(loop.damage() < 8.0, name + ": " + what + " shows a whole picture", num(loop.damage()));
    };
    skip(8.0, "a skip", [&] { media.seek(8.0); });
    media.setPaused(true);
    loop.run(0.3);
    skip(3.0, "a skip back, paused,", [&] { media.seek(3.0); });
    skip(5.0, "2 seconds on", [&] { media.seekRelative(2.0); });
    skip(0.0, "back to the start", [&] { media.seek(0.0); });
    skip(6.0, "a skip", [&] { media.seek(6.0); });
    // One picture on, two back.
    const auto step = [&](bool on, double by) {
        const double from = media.position();
        loop.run(3, [&] { return media.frameStepState().available; });
        const bool asked = on ? media.stepForward() : media.stepBackward();
        loop.run(5, [&] { return media.frameStepState().status != MediaEngine::FrameStepStatus::Busy; });
        loop.run(0.05);
        check(asked && near(media.position() - from, by, 0.005) && near(loop.pictureTime(), media.position(), 0.2),
              name + (on ? ": a step on" : ": a step back"), num(media.position() - from));
    };
    step(true, 0.04);
    step(false, -0.04);
    step(false, -0.04);
    // The stick's live scrub: the keyframe at or before the place, then exactly there.
    media.beginScrub();
    bool asked = false;
    loop.run(3, [&] { return asked = media.scrubPreview(9.5, true); });
    loop.run(5, [&] { return !media.scrubPreviewBusy(); });
    loop.run(0.05);
    check(asked && !media.scrubPreviewFailed() && loop.pictureTime() > 8.0 && loop.pictureTime() < 9.8, name + ": the scrub's picture",
          num(loop.pictureTime()));
    // The stick on the move: each picture is from its own place, also back again.
    for (const double to : {1.7, 4.7, 7.7, 10.7, 5.7, 2.7, 3.7}) {
        bool taken = false;
        loop.run(3, [&] { return taken = media.scrubPreview(to, false); });
        loop.run(5, [&] { return !media.scrubPreviewBusy(); });
        loop.run(0.05);
        check(taken && !media.scrubPreviewFailed() && loop.pictureTime() > to - keys - 0.2 && loop.pictureTime() < to + 0.15 && loop.damage() < 8.0,
              name + ": scrubbing over " + num(to), num(loop.pictureTime()));
    }
    skip(9.5, "letting the stick go", [&] { media.endScrub(9.5); });
    media.beginScrub();
    skip(9.5, "a scrub taken back", [&] { media.endScrub(-1.0); });
    // A subtitle file counts from the first picture.
    {
        MediaEngine::StreamInfo info;
        const auto srt = std::make_shared<const std::string>("1\n00:00:04,000 --> 00:00:06,000\nhello\n\n");
        media.setSubtitleStream(media.addSubtitleData(info, "x.srt", srt));
        std::string at3, at5, at7;
        media.subtitleAt(3.0, at3, true);
        media.subtitleAt(5.0, at5, true);
        media.subtitleAt(7.0, at7, true);
        check(at3.empty() && at5.find("hello") != std::string::npos && at7.empty(), name + ": a subtitle file at its time",
              "\"" + at3 + "\" \"" + at5 + "\" \"" + at7 + "\"");
    }
    media.setPaused(false);
    const bool ended = loop.run(8, [&] { return media.eof(); });
    check(ended && near(media.position(), kLength, 0.5) && loop.pictureTime() > kLength - 0.5, name + ": plays to its end",
          num(media.position()) + ", picture " + num(loop.pictureTime()));
    media.close();

    // The little picture over the time line (asked for in steps of 2 seconds: the one at 6).
    pixelvr::ScrubPreview preview;
    preview.setSource(file.string(), 0);
    std::vector<uint8_t> rgba;
    double of = 0, shown = -1;
    const auto t0 = Clock::now();
    while (shown < 0 && std::chrono::duration<double>(Clock::now() - t0).count() < 6) {
        preview.request(7.5);
        if (preview.fetch(rgba, of) && !rgba.empty()) {
            const size_t mid = (static_cast<size_t>(pixelvr::ScrubPreview::kHeight / 2) * pixelvr::ScrubPreview::kWidth + pixelvr::ScrubPreview::kWidth / 4) * 4;
            shown = timeOfLuma(16.0 + rgba[mid + 1] * 219.0 / 255.0);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(shown > 5.5 && shown < 7.8, name + ": the time line's picture", num(shown));
}

// An HLS list: with an end it skips like a file, also to its very end; a live one stays where it is, with sound.
void stream(const fs::path& file, const std::string& name, bool live) {
    std::atomic<size_t> heard{0};  // (loud samples)
    MediaEngine media;
    media.setAudioSinkForTest([&heard](const int16_t* s, size_t n) {
        for (size_t i = 0; i < n * 2; ++i) heard += std::abs(s[i]) > 200 ? 1 : 0;
    });
    if (!media.open(file.string())) {
        check(false, name + ": opens");
        return;
    }
    Loop loop{media, {}};
    media.setPaused(false);
    loop.run(5, [&] { return media.position() > 0.3 && heard > 0; });
    check(heard > 0 && media.position() < 2.0, name + ": plays from 0", num(media.position()) + " of " + num(media.duration()));
    if (live) {
        check(media.duration() <= 0.0, name + ": has no length", num(media.duration()));
        media.seek(1200.0);
        loop.run(0.3);
        const size_t before = heard;
        loop.run(1.0);
        check(heard > before + 1000, name + ": a place that is not there: the sound goes on", std::to_string(heard - before));
        check(!media.seekPending() && media.position() < 20.0, name + ": and so does the clock", num(media.position()));
        loop.run(6.0);  // (no new parts come: the reader waits for them)
        const auto t0 = Clock::now();
        std::atomic<bool> closed{false};
        std::thread watch([&] {
            for (int i = 0; i < 1000 && !closed; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (!closed) {
                check(false, name + ": closes while it waits for new parts", "not within 10 s");
                std::fflush(stdout);
                std::_Exit(1);
            }
        });
        media.close();
        closed = true;
        watch.join();
        check(Clock::now() - t0 < std::chrono::seconds(1), name + ": closes while it waits for new parts",
              num(std::chrono::duration<double>(Clock::now() - t0).count()) + " s");
        return;
    } else {
        for (const double to : {8.0, 3.0, 10.5}) {
            media.seek(to);
            loop.run(5, [&] { return !media.seekPending(); });
            const size_t before = heard;
            loop.run(0.5);
            check(near(media.position(), to + 0.5, 0.4) && near(loop.pictureTime(), media.position(), 0.2) && heard > before + 1000,
                  name + ": a skip to " + num(to) + ", with sound", num(media.position()) + ", picture " + num(loop.pictureTime()));
        }
        media.seek(3.0);
        loop.run(5, [&] { return !media.seekPending(); });
        media.seek(media.duration());
        const bool ended = loop.run(5, [&] { return media.eof(); });
        check(ended && media.position() > kLength - 0.5, name + ": a skip to the very end ends it", num(media.position()));
    }
    media.close();
}

// A DVD file whose sound comes before its first picture is complete: two sound sectors move to second place.
bool soundFirst(const fs::path& from, const fs::path& to) {
    std::ifstream in(from, std::ios::binary);
    std::string all(std::istreambuf_iterator<char>(in), {}), sound, rest;
    constexpr size_t kSector = 2048;
    int moved = 0;
    for (size_t at = kSector; at < all.size(); at += kSector) {
        const std::string s = all.substr(at, kSector);
        const bool isSound = s.find(std::string("\x00\x00\x01\xc0", 4)) != std::string::npos && s.find(std::string("\x00\x00\x01\xe0", 4)) == std::string::npos;
        if (isSound && moved < 2) sound += s, ++moved;
        else rest += s;
    }
    std::ofstream(to, std::ios::binary) << all.substr(0, kSector) << sound << rest;
    return moved == 2;
}

void realFile(const std::string& file, const std::string& name) {
    MediaEngine media;
    media.setAudioSinkForTest([](const int16_t*, size_t) {});
    if (!media.open(file)) {
        check(false, name + ": opens");
        return;
    }
    Loop loop{media, {}};
    media.setPaused(false);
    loop.run(0.5);
    check(media.position() < 1.0, name + ": starts at 0", num(media.position()) + " of " + num(media.duration()));
    media.setPaused(true);
    for (const double part : {0.5, 0.11, 0.93, 0.34, 0.0, 0.71}) {
        // (The sound may begin before the picture: a skip to 0 shows the first picture there is.)
        const double to = std::max(part * media.duration(), media.videoStartTime());
        const auto t0 = Clock::now();
        media.seek(to);
        loop.run(6, [&] { return !media.seekPending(); });
        const double took = std::chrono::duration<double>(Clock::now() - t0).count();
        check(!media.seekPending() && near(media.position(), to, 0.1), name + ": a skip to " + num(to), num(media.position()) + " after " + num(took) + " s");
    }
    media.beginScrub();
    for (const double part : {0.2, 0.6, 0.8}) {
        bool asked = false;
        loop.run(3, [&] { return asked = media.scrubPreview(part * media.duration(), true); });
        loop.run(5, [&] { return !media.scrubPreviewBusy(); });
        check(asked && !media.scrubPreviewFailed(), name + ": the scrub's picture at " + num(part * media.duration()));
    }
    media.endScrub(-1.0);
    loop.run(3, [&] { return !media.seekPending(); });
    media.close();
}

bool make(const std::string& args, const fs::path& out) {
    const std::string cmd = "ffmpeg -nostdin -v error -y " + args + " '" + out.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: file_clock_test <scratch dir>\n");
        return 2;
    }
    if (std::string(argv[1]) == "--file") {
        for (int i = 2; i < argc; ++i) realFile(argv[i], "file " + std::to_string(i - 1));
        std::printf("%d checks, %d failed\n", gChecks, gFailed);
        return gFailed == 0 ? 0 : 1;
    }
    const fs::path dir = argv[1];
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path src = dir / "picture.mkv";
    // (Left half grey, brighter by 15 a second, right half a checkerboard; lossless, encoded once, the files below are made from it.)
    bool made = make("-f lavfi -i \"color=c=black:size=320x180:rate=25:duration=12,format=yuv420p,geq=lum='if(lt(X,160),20+15*T,50+150*mod(floor(X/16)+floor(Y/16),2))':cb=128:cr=128\" "
                     "-f lavfi -i sine=frequency=440:sample_rate=48000:duration=12 -c:v ffv1 -c:a flac", src);
    const std::string in = "-i '" + src.string() + "' ";
    const std::string h264 = in + "-c:v libx264 -preset veryfast -crf 12 -g 25 -bf 2 -c:a aac ";
    const std::string dvd = in + "-c:v mpeg2video -q:v 2 -g 12 -bf 2 -flags +ildct+ilme -c:a mp2 ";
    made = made && make(h264, dir / "plain.mp4") && make(h264, dir / "camera.mts") &&
           make(h264 + "-output_ts_offset 600 -f mpegts", dir / "ten_minutes.ts") &&
           make(h264 + "-output_ts_offset 50000 -f mpegts", dir / "fourteen_hours.ts") &&
           make(dvd + "-output_ts_offset 3000 -f vob", dir / "dvd.vob") &&
           soundFirst(dir / "dvd.vob", dir / "sound_first.vob") &&
           make(in + "-c:v mpeg1video -b:v 1150k -minrate 1150k -maxrate 1150k -bufsize 327680 -g 12 -bf 2 -c:a mp2 -f mpeg", dir / "video_cd.mpg") &&
           // (Pictures so small that many share a time stamp: most full pictures have none.)
           make(in + "-c:v mpeg1video -q:v 2 -g 12 -bf 2 -c:a mp2 -f mpeg", dir / "small_pictures.mpg") &&
           make(h264 + "-hls_time 2 -hls_playlist_type vod", dir / "stream.m3u8");
    if (made) {  // (the same list without its end: a live one)
        std::ifstream list(dir / "stream.m3u8");
        std::ofstream live(dir / "live.m3u8");
        for (std::string line; std::getline(list, line);) {
            if (line.find("ENDLIST") == std::string::npos && line.find("PLAYLIST-TYPE") == std::string::npos) live << line << "\n";
        }
    }
    check(made, "test files");
    if (made) {
        std::vector<std::thread> all;  // (each mostly waits)
        for (const char* f : {"plain.mp4", "camera.mts", "ten_minutes.ts", "fourteen_hours.ts", "dvd.vob", "sound_first.vob", "video_cd.mpg"}) {
            all.emplace_back([&dir, f] { wholeFile(dir / f, f, 1.0); });
        }
        all.emplace_back([&dir] { wholeFile(dir / "small_pictures.mpg", "small_pictures.mpg", 7.0); });
        all.emplace_back([&dir] { stream(dir / "stream.m3u8", "stream.m3u8", false); });
        all.emplace_back([&dir] { stream(dir / "live.m3u8", "live.m3u8", true); });
        for (std::thread& t : all) t.join();
    }
    std::printf("%d checks, %d failed\n", gChecks, gFailed);
    return gFailed == 0 ? 0 : 1;
}
