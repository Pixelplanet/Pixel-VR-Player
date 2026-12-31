#include "media/deinterlace.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

extern "C" {
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

namespace pixelvr {

namespace {

// The five direction candidates of the search, in tie-break order (straight first, then the near
// diagonals): the first minimum wins.
constexpr int kDirs[5] = {0, 1, -1, 2, -2};

// One sample of a filled row, interpolated between the kept field's rows above and below, along the
// direction in which those two rows agree most (against stair steps on moving edges). Clamped at the
// row's ends.
template <typename T>
inline T interpolateSample(const T* up1, const T* dn1, int x, int w) {
    int bestA = 0, bestB = 0, bestDiff = 0;
    for (int k = 0; k < 5; ++k) {
        const int d = kDirs[k];
        const int xa = std::clamp(x - d, 0, w - 1);
        const int xb = std::clamp(x + d, 0, w - 1);
        const int a = up1[xa], b = dn1[xb];
        const int diff = a > b ? a - b : b - a;
        if (k == 0 || diff < bestDiff) {
            bestDiff = diff;
            bestA = a;
            bestB = b;
        }
    }
    return static_cast<T>((bestA + bestB + 1) >> 1);
}

// The same for a run inside the row (no clamping needed there). The five candidates are written out
// and the whole loop is branchless, so the compiler vectorises it across samples (NEON on the headset,
// SSE/AVX here); the tie-break order is the same as interpolateSample's, so both give the same picture.
template <typename T>
void interpolateBlock(const T* up1, const T* dn1, T* out, int x0, int bw, int w) {
    const int end = x0 + bw;
    int x = x0;
    for (; x < end && x < 2; ++x) out[x] = interpolateSample(up1, dn1, x, w);
    const int midEnd = std::min(end, w - 2);
    for (; x < midEnd; ++x) {
        const int a0 = up1[x],     b0 = dn1[x];
        const int a1 = up1[x - 1], b1 = dn1[x + 1];
        const int a2 = up1[x + 1], b2 = dn1[x - 1];
        const int a3 = up1[x - 2], b3 = dn1[x + 2];
        const int a4 = up1[x + 2], b4 = dn1[x - 2];
        const int d0 = a0 > b0 ? a0 - b0 : b0 - a0;
        const int d1 = a1 > b1 ? a1 - b1 : b1 - a1;
        const int d2 = a2 > b2 ? a2 - b2 : b2 - a2;
        const int d3 = a3 > b3 ? a3 - b3 : b3 - a3;
        const int d4 = a4 > b4 ? a4 - b4 : b4 - a4;
        int bestA = a0, bestB = b0, bestD = d0;
        if (d1 < bestD) { bestD = d1; bestA = a1; bestB = b1; }
        if (d2 < bestD) { bestD = d2; bestA = a2; bestB = b2; }
        if (d3 < bestD) { bestD = d3; bestA = a3; bestB = b3; }
        if (d4 < bestD) { bestD = d4; bestA = a4; bestB = b4; }
        out[x] = static_cast<T>((bestA + bestB + 1) >> 1);
    }
    for (; x < end; ++x) out[x] = interpolateSample(up1, dn1, x, w);
}

// Each sample of a filled row decides for itself: a sample whose own comb score is at most the
// threshold keeps its woven value (still detail stays bit for bit, even inside a moving block - a
// still line that crosses a moving edge survives except at the crossing itself); the runs of samples
// that really comb are interpolated with the vectorised block search. The scores go into a plain
// array first: a counted loop over contiguous samples is what the compiler vectorises, the run walk
// below is at most 16 steps.
template <typename T>
void interpolateBlockAdaptive(const T* row, const T* up1, const T* dn1, const T* up2, const T* dn2,
                              T* out, int x0, int bw, int w, int stillThreshold) {
    int score[16];
    for (int i = 0; i < bw; ++i) {
        const int x = x0 + i;
        score[i] = deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
    }
    int i = 0;
    while (i < bw) {
        while (i < bw && score[i] <= stillThreshold) ++i;
        const int runStart = i;
        while (i < bw && score[i] > stillThreshold) ++i;
        if (i > runStart) interpolateBlock(up1, dn1, out, x0 + runStart, i - runStart, w);
    }
}

// One sampled row of the comb check: every column, in 16-sample blocks; a block counts as combed
// when its strongest sample's comb score exceeds `threshold`, or when at least `lowCount` of its
// samples exceed `lowThreshold` (a wide comb on a low-contrast edge: no single sample reaches the
// high bar, but the comb zone covers many neighbouring samples; diffuse noise scores independently
// per sample and rarely puts several over the low bar in one block). Combed blocks are counted per
// 64x64-pixel tile into `tileCombed` (tilesX * tilesY entries, zeroed by the caller).
template <typename T>
void combedBlocksOfRow(const T* row, const T* up1, const T* dn1, const T* up2, const T* dn2, int w, int y,
                       int threshold, int lowThreshold, int lowCount, int* tileCombed, int tilesX) {
    for (int x0 = 0; x0 < w; x0 += 16) {
        const int bw = std::min(16, w - x0);
        int strongest = 0, low = 0;
        for (int i = 0; i < bw; ++i) {
            const int s =
                deinterlace::combScore(row[x0 + i], up1[x0 + i], dn1[x0 + i], up2[x0 + i], dn2[x0 + i]);
            if (s > strongest) strongest = s;
            if (s > lowThreshold) ++low;
        }
        if (strongest > threshold || (lowCount > 0 && low >= lowCount)) {
            ++tileCombed[(y / 64) * tilesX + x0 / 64];
        }
    }
}

// The comb check of one plane (deinterlace.hpp: the gate's score). Every second filled row - rows
// without real two-apart neighbours are left out, their clamped neighbours would score on any
// content - and every column, so a comb is hit wherever it sits. Returns the hottest 64x64 tile's
// share of combed blocks (0..1): a full tile holds deinterlace::kTileBlocks sampled blocks, edge
// tiles hold fewer and score proportionally lower.
template <typename T>
double planeScore(const T* src, ptrdiff_t stride, int w, int h, int keepParity, int threshold,
                  int lowThreshold, int lowCount, int* tileCombed, int tilesX, int tilesY) {
    const int fillParity = keepParity ^ 1;
    std::fill(tileCombed, tileCombed + static_cast<size_t>(tilesX) * tilesY, 0);
    for (int y = fillParity; y < h; y += 4) {
        if (y < 2 || y + 2 >= h) continue;
        combedBlocksOfRow(src + static_cast<ptrdiff_t>(y) * stride,
                          src + static_cast<ptrdiff_t>(y - 1) * stride,
                          src + static_cast<ptrdiff_t>(y + 1) * stride,
                          src + static_cast<ptrdiff_t>(y - 2) * stride,
                          src + static_cast<ptrdiff_t>(y + 2) * stride, w, y, threshold, lowThreshold,
                          lowCount, tileCombed, tilesX);
    }
    double best = 0.0;
    for (int t = 0; t < tilesX * tilesY; ++t) {
        best = std::max(best, static_cast<double>(tileCombed[t]) / deinterlace::kTileBlocks);
    }
    return best;
}

// Deinterlaces one plane into dst (same geometry as src): the whole plane is copied first, so kept
// rows and still samples stay verbatim (full detail); only the runs of filled-row samples that really
// comb are overwritten with the directional interpolation. Every block is scored per sample - a
// pre-filter on a few fixed samples would leave narrow combs between them woven.
template <typename T>
void deinterlacePlane(const T* src, ptrdiff_t sStride, T* dst, ptrdiff_t dStride, int w, int h,
                      int keepParity, int stillThreshold) {
    for (int y = 0; y < h; ++y) {
        std::memcpy(dst + static_cast<ptrdiff_t>(y) * dStride, src + static_cast<ptrdiff_t>(y) * sStride,
                    static_cast<size_t>(w) * sizeof(T));
    }
    const int fillParity = keepParity ^ 1;
    for (int y = fillParity; y < h; y += 2) {
        const T* row = src + static_cast<ptrdiff_t>(y) * sStride;
        const T* up1 = src + static_cast<ptrdiff_t>(y > 0 ? y - 1 : 1) * sStride;
        const T* dn1 = src + static_cast<ptrdiff_t>(y + 1 < h ? y + 1 : y - 1) * sStride;
        const T* up2 = src + static_cast<ptrdiff_t>(y >= 2 ? y - 2 : y) * sStride;
        const T* dn2 = src + static_cast<ptrdiff_t>(y + 2 < h ? y + 2 : y) * sStride;
        T* out = dst + static_cast<ptrdiff_t>(y) * dStride;
        for (int x0 = 0; x0 < w; x0 += 16) {
            const int bw = std::min(16, w - x0);
            interpolateBlockAdaptive(row, up1, dn1, up2, dn2, out, x0, bw, w, stillThreshold);
        }
    }
}

// A supported picture: planar YUV, three planes of the same 8- or 16-bit-sample depth, little endian,
// no alpha / palette / RGB. Everything else is returned unchanged (as before this existed).
bool planarYuvOk(const AVPixFmtDescriptor* desc, const AVFrame* in) {
    if (desc == nullptr) return false;
    if ((desc->flags & AV_PIX_FMT_FLAG_PLANAR) == 0) return false;
    if ((desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_PAL |
                        AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BE)) != 0) {
        return false;
    }
    if (desc->nb_components != 3) return false;
    const int step = desc->comp[0].step;
    if (step != 1 && step != 2) return false;
    if (desc->comp[0].depth < 8 || desc->comp[0].depth > step * 8) return false;
    for (int p = 0; p < 3; ++p) {
        if (in->data[p] == nullptr || desc->comp[p].step != step || desc->comp[p].depth != desc->comp[0].depth) {
            return false;
        }
        if (in->linesize[p] % step != 0) return false;
    }
    return true;
}

inline int ceilShift(int v, int log2) { return log2 > 0 ? (v + (1 << log2) - 1) >> log2 : v; }

// The format and geometry facts of one picture that the check and the deinterlacing need. Fills
// `info` and returns true for a checkable picture; false for hardware, unsupported or too-small ones
// (the caller passes those through untouched).
struct PicInfo {
    const AVPixFmtDescriptor* desc = nullptr;
    int w = 0, h = 0;
    int depth = 0, step = 0, scale = 1;
    int keepParity = 0;
    int tilesX = 0, tilesY = 0;
};

bool picInfo(const AVFrame& in, PicInfo& info) {
    if (in.data[0] == nullptr) return false;
    if (in.format == AV_PIX_FMT_DRM_PRIME) return false;  // hardware pictures are never touched
    const int w = in.width, h = in.height;
    if (w < 2 || h < 2) return false;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(in.format));
    if (!planarYuvOk(desc, &in)) return false;
    info.desc = desc;
    info.w = w;
    info.h = h;
    info.depth = desc->comp[0].depth;
    info.step = desc->comp[0].step;
    info.scale = info.depth > 8 ? 1 << (info.depth - 8) : 1;
    info.keepParity = (in.flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0 ? 0 : 1;
    info.tilesX = (w + 63) / 64;
    info.tilesY = (h + 63) / 64;
    return true;
}

}  // namespace

struct Deinterlacer::Impl {
    deinterlace::CombGate gate;
    Stats stats;
    std::vector<int> tileCombed;  // the check's per-tile combed-block counts (reused across pictures)
    int tilesX = 0, tilesY = 0;

    // The comb check of one picture and the memory's decision, with process()'s guards in their
    // order: unmarked pictures reset the memory, hardware / unsupported / too-small pictures leave it
    // untouched. Returns the gate's answer; `info` receives the picture's facts when it was checked.
    bool decide(const AVFrame& in, PicInfo& info) {
        if (in.data[0] == nullptr) return false;
        if (in.format == AV_PIX_FMT_DRM_PRIME) return false;
        if ((in.flags & AV_FRAME_FLAG_INTERLACED) == 0) {
            gate.reset();  // progressive: no cost, and the comb memory starts over
            return false;
        }
        ++stats.marked;
        if (!picInfo(in, info)) return false;
        if (tilesX != info.tilesX || tilesY != info.tilesY) {
            tilesX = info.tilesX;
            tilesY = info.tilesY;
            tileCombed.assign(static_cast<size_t>(tilesX) * tilesY, 0);
        }
        const int threshold = deinterlace::kCombSampleScore * info.scale;
        const int lowThreshold = deinterlace::kCombSampleScoreLow * info.scale;
        const int lowCount = deinterlace::kCombBlockLowSamples;
        double score = 0.0;
        if (info.step == 1) {
            score = planeScore<uint8_t>(in.data[0], in.linesize[0], info.w, info.h, info.keepParity,
                                        threshold, lowThreshold, lowCount, tileCombed.data(), tilesX, tilesY);
        } else {
            score = planeScore<uint16_t>(reinterpret_cast<const uint16_t*>(in.data[0]), in.linesize[0] / 2,
                                         info.w, info.h, info.keepParity, threshold, lowThreshold, lowCount,
                                         tileCombed.data(), tilesX, tilesY);
        }
        stats.lastScore = score;
        const bool active = gate.accept(static_cast<float>(score));
        stats.active = active;
        return active;
    }

    // The deinterlacing work itself, shared by process() and deinterlaceNow(): `in` is a supported
    // interlaced picture (picInfo filled as `info`) that is shown deinterlaced. Fills `work` and
    // returns it (or `in` when the work frame cannot be allocated).
    const AVFrame* render(const AVFrame& in, AVFrame* work, const PicInfo& info) {
        if (work->data[0] == nullptr || work->format != in.format || work->width != info.w ||
            work->height != info.h) {
            av_frame_unref(work);
            work->format = in.format;
            work->width = info.w;
            work->height = info.h;
            if (av_frame_get_buffer(work, 0) < 0) return &in;
        }
        // av_frame_copy_props APPENDS side data and keeps metadata keys the source lacks; the work frame
        // is reused across pictures, so clear the previous picture's first - a decoder that attaches side
        // data to every picture (MPEG-2 pan-scan, TV captions / timecode) would otherwise pile it up for
        // the whole playback, and readers would get the first, stale entry.
        while (work->nb_side_data > 0) av_frame_remove_side_data(work, work->side_data[0]->type);
        av_dict_free(&work->metadata);
        av_frame_copy_props(work, &in);
        work->flags &= ~(AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST);

        const int stillThreshold = deinterlace::kStillBlockScore * info.scale;
        for (int p = 0; p < 3; ++p) {
            const int pw = p == 0 ? info.w : ceilShift(info.w, info.desc->log2_chroma_w);
            const int ph = p == 0 ? info.h : ceilShift(info.h, info.desc->log2_chroma_h);
            if (pw < 1 || ph < 1) continue;
            if (info.step == 1) {
                deinterlacePlane<uint8_t>(in.data[p], in.linesize[p], work->data[p], work->linesize[p], pw,
                                          ph, info.keepParity, stillThreshold);
            } else {
                deinterlacePlane<uint16_t>(reinterpret_cast<const uint16_t*>(in.data[p]), in.linesize[p] / 2,
                                           reinterpret_cast<uint16_t*>(work->data[p]), work->linesize[p] / 2,
                                           pw, ph, info.keepParity, stillThreshold);
            }
        }
        ++stats.deinterlaced;
        return work;
    }
};

Deinterlacer::Deinterlacer() : impl_(new Impl) {}
Deinterlacer::~Deinterlacer() { delete impl_; }

void Deinterlacer::reset() { impl_->gate.reset(); }

Deinterlacer::Stats Deinterlacer::stats() const { return impl_->stats; }

const AVFrame* Deinterlacer::process(const AVFrame* in, AVFrame* work) {
    Impl& im = *impl_;
    ++im.stats.seen;
    if (in == nullptr || work == nullptr) return in;
    PicInfo info;
    if (!im.decide(*in, info)) return in;  // not marked, not checkable, or really progressive
    return im.render(*in, work, info);
}

bool Deinterlacer::absorb(const AVFrame* in) {
    Impl& im = *impl_;
    if (in == nullptr) return false;
    ++im.stats.seen;
    PicInfo info;
    return im.decide(*in, info);  // the comb memory is fed; no deinterlacing work
}

const AVFrame* Deinterlacer::deinterlaceNow(const AVFrame* in, AVFrame* work) {
    Impl& im = *impl_;
    if (in == nullptr || work == nullptr) return in;
    if ((in->flags & AV_FRAME_FLAG_INTERLACED) == 0) return in;
    PicInfo info;
    if (!picInfo(*in, info)) return in;  // hardware / unsupported / too small: unchanged, memory untouched
    return im.render(*in, work, info);
}

namespace deinterlace {

double combShare(const AVFrame& frame, int sampleThreshold, int lowThreshold, int lowCount) {
    PicInfo info;
    if (!picInfo(frame, info)) return 0.0;
    std::vector<int> tileCombed(static_cast<size_t>(info.tilesX) * info.tilesY, 0);
    const int threshold = sampleThreshold * info.scale;
    const int lowT = lowThreshold * info.scale;
    if (info.step == 1) {
        return planeScore<uint8_t>(frame.data[0], frame.linesize[0], info.w, info.h, info.keepParity,
                                   threshold, lowT, lowCount, tileCombed.data(), info.tilesX, info.tilesY);
    }
    return planeScore<uint16_t>(reinterpret_cast<const uint16_t*>(frame.data[0]), frame.linesize[0] / 2,
                                info.w, info.h, info.keepParity, threshold, lowT, lowCount,
                                tileCombed.data(), info.tilesX, info.tilesY);
}

}  // namespace deinterlace

}  // namespace pixelvr
