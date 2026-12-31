// CPU deinterlacer for the software decode path (docs: the task "deinterlacing for TV and camcorder
// recordings"). Interlaced video (1080i H.264 from TV / AVCHD, MPEG-2 576i / 480i, DV) shows comb
// lines on movement when the two fields are woven together; this turns each flagged picture into one
// clean progressive picture on the CPU, automatically, with no setting.
//
// Our own small implementation (no yadif / bwdif / w3fdif or other LGPL code, no libavfilter):
//  - Only pictures the decoder marks interlaced (AV_FRAME_FLAG_INTERLACED, field order
//    AV_FRAME_FLAG_TOP_FIELD_FIRST) are touched; everything else is returned unchanged, at no cost.
//  - A picture marked interlaced is first checked for real comb lines (combScore below, combShare).
//    Progressive film wrongly marked as interlaced has none and is passed through bit for bit; the
//    check has a memory (CombGate) so it does not flip back and forth.
//  - Deinterlacing keeps the first field's lines verbatim and fills the other field's lines: still
//    parts are woven (the actual other field's lines: full detail), moving parts are interpolated
//    between the lines of the kept field, with a small direction search against stair steps.
//    One picture out per picture in, so audio sync and seeking are untouched.
//  - A sample counts as moving when it combs AND it changed since the picture before. Without the
//    second test a thin still line (the bars of "=" or "e" in a subtitle or a station logo) looks
//    like a comb and is wiped out. The picture before is the last one that differs, so a repeated
//    or frozen picture stays clean. Where there is none (the first picture, after a seek, a single
//    preview or thumbnail) the comb test decides alone.
//  - Planes are processed generically (any planar YUV, 8 or 10/16 bit, any chroma subsampling, odd
//    sizes): in every plane the rows alternate fields, and the same-field neighbours are two rows
//    apart - for 4:2:0 interlaced chroma that is exactly how the chroma rows sit.
//
// The owner of a decoder calls process() on its own thread for every software-decoded picture
// (playback: MediaEngine's decode loop; thumbnails and the hover preview: their single-picture
// decoders). Callers that decode ahead and throw most pictures away (seek / resume preroll, frame
// steps, live scrub: FrameStepWorker) feed the memory with absorb() in decode order, keep the raw
// pictures, and deinterlace only the one they show, with deinterlaceNow(). 2D-to-3D and everything
// else downstream get the clean picture through the engine's frames.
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
// starts nor stops the deinterlacer and it does not flip back and forth. The score is combShare's
// (0..1: the hottest 64x64 tile's share of combed blocks).
//
// The check samples the luma plane's filled rows every fourth row (every second filled row; rows
// without real two-apart neighbours are left out), EVERY column, in 16-sample blocks. A block counts
// as combed when its strongest sample's comb score exceeds kCombSampleScore, OR when at least
// kCombBlockLowSamples of its samples exceed kCombSampleScoreLow: a comb's score is about the edge's
// luma step, so on low-contrast material (night scenes, dim camcorder footage) no single sample
// reaches the high bar however wide the comb is, while the comb zone still covers many neighbouring
// samples. Diffuse coding noise scores per sample independently, so it rarely puts several samples
// over the low bar in one block. The picture's score is the largest combed-block share of any
// 64x64-pixel tile, so a small moving object scores by its own area instead of being diluted by the
// still rest, and diffuse coding noise - which never concentrates in one tile - stays under the bar.
// Sampling every column is what catches narrow combs (a comb is only as wide as the motion between
// the fields); the tile maximum is what catches small moving areas.
//
// Calibrated on the material of tools/pool/deinterlace_check.sh (40-60 pictures per file), the
// Deinterlacer's own score (the block rule above), mean / max per file:
//   real interlaced (all formats, both field orders, 10 bit):          mean 0.30..1.0
//   real interlaced, slow pans / small object (the hard cases):       mean 0.13..0.47
//     (the slow natural pan h264_pan100_mandel: mean 0.13, max 0.22, 36 of 40 pictures deinterlaced)
//   low-contrast interlaced (luma step 40 box, quarter-contrast pan): mean 0.38..0.40
//   progressive marked interlaced (H.264, MPEG-2, grain, low contrast,
//     heavy full-contrast noise):                                     max 0.08
// kGateHigh sits in the gap - above every picture the false material ever scores, below the runs the
// real material opens on; kGateLow below what the real material sustains, so a static shot of a real
// interlaced film (score near zero) switches the deinterlacer off after a few pictures - weaving a
// static shot is lossless - and motion switches it back on. Known limits: progressive content coded
// as interlaced with fast intra-frame motion (the decoder's own field reconstruction then carries
// comb-like aliasing, which no spatial check can tell apart from real combs) scores up to 0.08 on
// this material - under kGateHigh, so neither playback nor a single-picture caller deinterlaces it,
// but a different encoder could push it over; very dark soft pans (contrast x0.3, luma under ~110)
// score 0.03..0.09, under the gate - their comb scores overlap coding noise, which no spatial rule
// separates cleanly; very slow motion (about 1 px per field, e.g. a 75 px/s natural pan) opens the
// gate only after a few pictures and what is deinterlaced keeps a subtle remainder (most samples
// score below the still threshold and stay woven by design); and slow VERTICAL motion - a comb only
// one or two rows tall dilutes under a tile's share - can be missed below roughly 400 px/s.
inline constexpr int kCombSampleScore = 64;  // a block's strongest sample above this (8-bit units, scaled by depth) combs
inline constexpr int kCombSampleScoreLow = 24;  // ...or at least kCombBlockLowSamples samples above this (scaled by depth)
inline constexpr int kCombBlockLowSamples = 4;   // samples of one 16-sample block over the low bar that make it combed
inline constexpr int kTileBlocks = 64;       // sampled blocks of a full 64x64 tile (4 block columns x 16 sampled rows)
inline constexpr float kGateHigh = 0.10f;    // share above this (for kGateHighFrames pictures): deinterlace
inline constexpr float kGateLow = 0.04f;     // below this (for kGateLowFrames pictures): pass through
inline constexpr int kGateHighFrames = 3;    // consecutive pictures above kGateHigh to switch on
inline constexpr int kGateLowFrames = 8;     // consecutive pictures below kGateLow to switch off

// A sample of a filled row keeps its woven value when its own comb score is at most this (8-bit
// sample units, scaled by the bit depth), or when it and the samples above and below it are within
// this of the picture before; else it is interpolated.
inline constexpr int kStillBlockScore = 10;

// A picture repeats the last one (a freeze frame, a frame rate conversion) when at most one sample
// in this many of every third luma row is further than kStillBlockScore from it.
inline constexpr int kRepeatShare = 256;

// The comb check of one picture, exactly as the Deinterlacer's gate sees it (for tests and
// calibration, e.g. tools/deinterlace_test.cpp --blocks): the hottest 64x64 tile's share of combed
// blocks (0..1). `sampleThreshold` / `lowThreshold` are in 8-bit sample units and are scaled by the
// picture's depth; `lowCount` <= 0 switches the low rule off (a pure single-threshold share, for
// calibration probes). Pictures that are not supported planar YUV (hardware, semi-planar, RGB) score
// 0; the field order is read from the flags, as process() reads it.
double combShare(const AVFrame& frame, int sampleThreshold = kCombSampleScore,
                 int lowThreshold = kCombSampleScoreLow, int lowCount = kCombBlockLowSamples);

class CombGate {
public:
    // The picture's comb score; true when the picture is to be deinterlaced.
    bool accept(float score) {
        if (!initialized_) {
            initialized_ = true;
            active_ = score > kGateHigh;
            jumped_ = false;
            lowRun_ = highRun_ = 0;
            return active_;
        }
        if (jumped_) {
            jumped_ = false;
            if (score > kGateHigh) active_ = true;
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
        jumped_ = false;
        lowRun_ = highRun_ = 0;
    }
    // The pictures go on from somewhere else (a seek): a next picture with clear combs switches on by
    // itself, not only after kGateHighFrames of them - a paused seek shows that one picture alone.
    // Anything else keeps the state it had.
    void jump() {
        jumped_ = true;
        lowRun_ = highRun_ = 0;
    }
    bool active() const { return active_; }

private:
    bool initialized_ = false;
    bool active_ = false;
    bool jumped_ = false;
    int lowRun_ = 0, highRun_ = 0;
};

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
    // Marked pictures are compared with the ones before them: references to up to two of them are
    // held (so write into `in`'s buffers again only when av_frame_is_writable says so).
    const AVFrame* process(const AVFrame* in, AVFrame* work);

    // Feeds the comb memory with a picture, without the deinterlacing work: the same comb check and
    // gate decision as process(), so the memory stays in decode order. Returns the gate's answer for
    // this picture (true: it is shown deinterlaced). For pictures that are decoded ahead and mostly
    // thrown away (seek / resume preroll, frame steps, live scrub): they only feed the memory, and
    // the one that is shown is deinterlaced later with deinterlaceNow() and this answer. Hardware
    // and unmarked pictures cost nothing and answer false. `before`, when given, is emptied and,
    // for an answer of true, made a reference to the picture to compare with (if there is one):
    // keep it with the raw picture and hand it to deinterlaceNow().
    bool absorb(const AVFrame* in, AVFrame* before = nullptr);

    // Deinterlaces `in` into `work` and returns `work`; returns `in` unchanged when it is not a
    // supported interlaced picture. Does not touch the comb memory: for a picture that was fed with
    // absorb() at decode time and whose answer says it is shown deinterlaced (frame steps and live
    // scrub keep the raw pictures and deinterlace only the one they show). `before`: absorb()'s, or
    // nullptr to let the comb test decide alone.
    const AVFrame* deinterlaceNow(const AVFrame* in, AVFrame* work, const AVFrame* before = nullptr);

    // Forget the comb memory (a new stream).
    void reset();

    // The next picture comes from somewhere else in the stream (a seek): CombGate::jump.
    void jump();

    struct Stats {
        uint64_t seen = 0;         // pictures offered (process() and absorb())
        uint64_t marked = 0;       // pictures flagged interlaced
        uint64_t deinterlaced = 0; // pictures actually deinterlaced
        double lastScore = 0.0;    // the last checked picture's comb score (0..1: hottest tile's share)
        bool active = false;       // the comb memory currently deinterlaces
    };
    Stats stats() const;

private:
    struct Impl;
    Impl* impl_;
};

}  // namespace pixelvr
