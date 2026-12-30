// CPU deinterlacer for the software decode path (docs: the task "deinterlacing for TV and camcorder
// recordings"). Interlaced video (1080i H.264 from TV / AVCHD, MPEG-2 576i / 480i, DV) shows comb
// lines on movement when the two fields are woven together; this turns each flagged picture into one
// clean progressive picture on the CPU, automatically, with no setting.
//
// Our own small implementation (no yadif / bwdif / w3fdif or other LGPL code, no libavfilter):
//  - Only pictures the decoder marks interlaced (AV_FRAME_FLAG_INTERLACED, field order
//    AV_FRAME_FLAG_TOP_FIELD_FIRST) are touched; everything else is returned unchanged, at no cost.
//  - A picture marked interlaced is first checked for real comb lines (combScore below). Progressive
//    film wrongly marked as interlaced has none and is passed through bit for bit; the check has a
//    memory (CombGate) so it does not flip back and forth.
//  - Deinterlacing keeps the first field's lines verbatim and fills the other field's lines: still
//    parts are woven (the actual other field's lines: full detail), moving parts are interpolated
//    between the lines of the kept field, with a small direction search against stair steps.
//    One picture out per picture in, so audio sync and seeking are untouched.
//  - Planes are processed generically (any planar YUV, 8 or 10/16 bit, any chroma subsampling, odd
//    sizes): in every plane the rows alternate fields, and the same-field neighbours are two rows
//    apart - for 4:2:0 interlaced chroma that is exactly how the chroma rows sit.
//
// The owner of a decoder calls process() on its own thread for every software-decoded picture
// (playback: MediaEngine's decode loop; frame steps and live scrub: FrameStepWorker; thumbnails and
// the hover preview: their single-picture decoders). 2D-to-3D and everything else downstream get the
// clean picture through the engine's frames.
#pragma once

#include <cstdint>

struct AVFrame;

namespace pixelvr {

namespace deinterlace {

// The comb score of one sample: how much the sample disagrees with BOTH neighbouring rows (which
// belong to the other field) beyond what its own field's rows (two apart) explain. Comb lines on
// movement score high; still content, horizontal edges and diagonal edges of progressive pictures
// score zero (one of the two neighbouring rows always continues the sample).
inline int combScore(int center, int up1, int down1, int up2, int down2) {
    const int a = center > up1 ? center - up1 : up1 - center;
    const int b = center > down1 ? center - down1 : down1 - center;
    const int own = ((center > up2 ? center - up2 : up2 - center) +
                     (center > down2 ? center - down2 : down2 - center)) / 2;
    const int s = (a < b ? a : b) - own;
    return s > 0 ? s : 0;
}

// The comb memory of one stream: run counters with a hysteresis band, so a single odd picture neither
// starts nor stops the deinterlacer and it does not flip back and forth. Scores are normalized (0..1:
// the mean comb score of the sampled blocks, divided by the sample maximum).
//
// Calibrated on the material of tools/pool/deinterlace_check.sh (1080i50 H.264, MPEG-2 576i / 480i, DV,
// and progressive film marked interlaced; the Deinterlacer's own score, 40 pictures per file):
//   real interlaced:            min 0.0028, median 0.0043..0.0087
//   progressive marked interlaced (H.264 MBAFF): 0.0005
//   progressive marked interlaced (MPEG-2 field DCT, 8 Mbit/s): max 0.0013
// kGateHigh sits in the gap; kGateLow below it, so a static shot of a real interlaced film (score near
// zero) switches the deinterlacer off after a few pictures - weaving a static shot is lossless - and
// motion switches it back on. Known limit: progressive content coded with field DCT at a very low
// bitrate (1.5 Mbit/s MPEG-2 here) scores up to 0.0024, inside the interlaced range; its decoded
// pictures really do carry comb-like aliasing, which no spatial check can tell apart from real combs.
inline constexpr float kGateHigh = 0.0020f;  // above this (for kGateHighFrames pictures): deinterlace
inline constexpr float kGateLow = 0.0012f;   // below this (for kGateLowFrames pictures): pass through
inline constexpr int kGateHighFrames = 3;    // consecutive pictures above kGateHigh to switch on
inline constexpr int kGateLowFrames = 8;     // consecutive pictures below kGateLow to switch off

class CombGate {
public:
    // The picture's comb score; true when the picture is to be deinterlaced.
    bool accept(float score) {
        if (!initialized_) {
            initialized_ = true;
            active_ = score > kGateHigh;
            lowRun_ = highRun_ = 0;
            return active_;
        }
        if (active_) {
            if (score < kGateLow) {
                if (++lowRun_ >= kGateLowFrames) {
                    active_ = false;
                    lowRun_ = 0;
                }
            } else {
                lowRun_ = 0;
            }
        } else {
            if (score > kGateHigh) {
                if (++highRun_ >= kGateHighFrames) {
                    active_ = true;
                    highRun_ = 0;
                }
            } else {
                highRun_ = 0;
            }
        }
        return active_;
    }
    void reset() {
        initialized_ = false;
        active_ = false;
        lowRun_ = highRun_ = 0;
    }
    bool active() const { return active_; }

private:
    bool initialized_ = false;
    bool active_ = false;
    int lowRun_ = 0, highRun_ = 0;
};

// A block of a filled row is woven (left as the copy) when its mean comb score is at most this
// (in 8-bit sample units; scaled by the bit depth). Inside a block above it, each sample decides for
// itself by the same threshold: still samples keep their woven value, only the runs that really comb
// are interpolated.
inline constexpr int kStillBlockScore = 10;

}  // namespace deinterlace

class Deinterlacer {
public:
    Deinterlacer();
    ~Deinterlacer();
    Deinterlacer(const Deinterlacer&) = delete;
    Deinterlacer& operator=(const Deinterlacer&) = delete;

    // The picture to show for a freshly software-decoded `in`: `in` itself when it is not marked
    // interlaced, when its format is not a supported planar YUV, or when the comb check says it is
    // really progressive (bit for bit unchanged); else `work`, filled with the deinterlaced picture
    // (same format and size, progressive flags, `in`'s timestamps and tags). `work` is the caller's:
    // its buffers are written during the call and may be reused on the next call only while nothing
    // retains the returned picture. Hardware (dma-buf) pictures are always returned unchanged.
    const AVFrame* process(const AVFrame* in, AVFrame* work);

    // Forget the comb memory (a new stream).
    void reset();

    struct Stats {
        uint64_t seen = 0;         // pictures offered
        uint64_t marked = 0;       // pictures flagged interlaced
        uint64_t deinterlaced = 0; // pictures actually deinterlaced
        double lastScore = 0.0;    // the last marked picture's comb score (0..1)
        bool active = false;       // the comb memory currently deinterlaces
    };
    Stats stats() const;

private:
    struct Impl;
    Impl* impl_;
};

}  // namespace pixelvr
