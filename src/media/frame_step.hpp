#pragma once

#include "media/media_engine.hpp"

#include <chrono>

extern "C" {
#include <libavutil/rational.h>
}

struct AVFrame;
struct SwsContext;

namespace pixelvr {

int64_t videoTimestamp(const AVFrame& frame);
bool copyVideoToNv12(const AVFrame& frame, SwsContext*& sws, std::vector<uint8_t>& uvPad, VideoFrame& out);
// The bottom right corner's colour is all zero: nothing was decoded there (it would show green; black and grey
// are 128, and real colours never have both at zero).
bool nv12CornerEmpty(const VideoFrame& f);
long long frameSequentialIndex(double pts, double start, double fps);
void joinFrameSequentialPair(const VideoFrame& first, VideoFrame& second, bool rightFirst);

inline constexpr auto kFrameStepTimeout = std::chrono::seconds(20);

// Owns a separate demuxer and software decoder. All their operations, including cleanup,
// run on a worker that owns its own state and never calls into the engine.
class FrameStepWorker {
public:
    struct Source {
        std::string path;
        int stream;
        AVRational timeBase;
        AVCodecID codec;
        double pairFps;  // 0 for ordinary video
        double pairStart;
        bool rightFirst;
    };

    explicit FrameStepWorker(Source source);
    ~FrameStepWorker();
    FrameStepWorker(const FrameStepWorker&) = delete;
    FrameStepWorker& operator=(const FrameStepWorker&) = delete;

    // Only one request in flight. A completed request with width == 0 could not find a frame.
    // direction 0 (live scrub): a picture at or before `anchor`: its keyframe's first picture; with
    // `creep` (the position rests) decoded on towards the anchor for up to 120 ms (a later request in
    // the same GOP continues without a seek). Nothing new to show: the result is empty with `*same` set.
    // Previews decode on four threads, frame steps on every core.
    // A step's picture comes from the stock around the shown one where it can (step_stock.hpp); between requests
    // the next stretch is decoded ahead. The stock goes with the worker, and with a preview.
    void request(int64_t anchor, int direction, std::chrono::steady_clock::time_point deadline, bool creep = false);
    bool take(VideoFrame& out, bool* same = nullptr);
    // The request in flight is not wanted any more (its result is dropped).
    void cancel();
    double holdIntervalMs() const;  // MediaEngine::FrameStepState::holdIntervalMs
    struct Stats {
        int hits = 0, scans = 0, refills = 0, stock = 0, stockPeak = 0;
        int64_t stockPeakBytes = 0;
        int deinterlaced = 0;  // pictures actually deinterlaced: the shown ones, not the decoded-ahead ones
    };
    Stats stats() const;

    struct State;

private:
    std::shared_ptr<State> state_;
};

} // namespace pixelvr
