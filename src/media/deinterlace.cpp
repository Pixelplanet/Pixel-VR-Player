#include "media/deinterlace.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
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
// row's ends; fillRow below does the same for the samples that need no clamping.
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

// The row loops keep every value in the sample's own type, so one vector register holds 16 samples
// of 8 bits (8 samples of 10 / 16 bits). These are the steps of deinterlace::combScore, written so
// that no in-between value needs a wider type. The compiler vectorises the loops that use them (NEON
// on the headset, SSE here); CMakeLists.txt builds this file with -O3 so that it does.
template <typename T>
inline T absDiff(T a, T b) {
    return static_cast<T>((a > b ? a : b) - (a > b ? b : a));
}

template <typename T>
inline T narrowCombScore(T center, T up1, T down1, T up2, T down2) {
    const T a = absDiff(center, up1), b = absDiff(center, down1);
    const T c = absDiff(center, up2), d = absDiff(center, down2);
    const T own = static_cast<T>((c & d) + ((c ^ d) >> 1));  // (c + d) / 2
    const T nearest = a < b ? a : b;
    return static_cast<T>((nearest > own ? nearest : own) - own);
}

// One filled row. A sample that does not comb (its score is at most `still`), or that has not
// changed since the picture before (it and the samples above and below are within `still`), keeps its
// woven value, bit for bit; the others are interpolated. Every sample gets both values worked out and
// the tests pick one, with no branches. The two samples at each end of the row need clamping and are
// done one by one. HasBefore: was / wasUp / wasDn are the same three rows of the picture before.
template <bool HasBefore, typename T>
void fillRow(const T* __restrict row, const T* __restrict up1, const T* __restrict dn1,
             const T* __restrict up2, const T* __restrict dn2, const T* __restrict was,
             const T* __restrict wasUp, const T* __restrict wasDn, T* __restrict out, int w, int still) {
    const auto changed = [&](int x) {
        if constexpr (HasBefore) {
            const T a = absDiff(row[x], was[x]), b = absDiff(up1[x], wasUp[x]), c = absDiff(dn1[x], wasDn[x]);
            const T most = a > b ? a : b;
            return static_cast<T>(most > c ? most : c);
        } else {
            return std::numeric_limits<T>::max();
        }
    };
    const auto atEnd = [&](int x) {
        const bool combed = deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]) > still;
        return combed && changed(x) > still ? interpolateSample(up1, dn1, x, w) : row[x];
    };
    const T stillScore = static_cast<T>(still);
    int x = 0;
    for (; x < std::min(2, w); ++x) out[x] = atEnd(x);
    for (; x < w - 2; ++x) {
        T best = absDiff(up1[x], dn1[x]);
        T value = static_cast<T>((up1[x] + dn1[x] + 1) >> 1);
        // The other directions in kDirs' order; only a strictly smaller difference wins.
        const auto consider = [&](T a, T b) {
            const T diff = absDiff(a, b);
            const T mean = static_cast<T>((a + b + 1) >> 1);
            value = diff < best ? mean : value;
            best = diff < best ? diff : best;
        };
        consider(up1[x - 1], dn1[x + 1]);
        consider(up1[x + 1], dn1[x - 1]);
        consider(up1[x - 2], dn1[x + 2]);
        consider(up1[x + 2], dn1[x - 2]);
        const bool moving = (narrowCombScore(row[x], up1[x], dn1[x], up2[x], dn2[x]) > stillScore) &
                            (changed(x) > stillScore);
        out[x] = moving ? value : row[x];
    }
    for (; x < w; ++x) out[x] = atEnd(x);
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
    // (No score is above the type's maximum, so clamping the bar there changes no answer.)
    const T lowBar = static_cast<T>(std::clamp(lowThreshold, 0, static_cast<int>(std::numeric_limits<T>::max())));
    int* tiles = tileCombed + static_cast<ptrdiff_t>(y / 64) * tilesX;
    const auto count = [&](int x0, int strongest, int low) {
        if (strongest > threshold || (lowCount > 0 && low >= lowCount)) ++tiles[x0 / 64];
    };
    int x0 = 0;
    for (; x0 + 16 <= w; x0 += 16) {  // a whole block: a fixed count, which the compiler vectorises
        T strongest = 0, low = 0;
        for (int i = 0; i < 16; ++i) {
            const int x = x0 + i;
            const T s = narrowCombScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
            strongest = s > strongest ? s : strongest;
            low = static_cast<T>(low + (s > lowBar ? 1 : 0));
        }
        count(x0, strongest, low);
    }
    if (x0 < w) {  // the narrower last block
        int strongest = 0, low = 0;
        for (int x = x0; x < w; ++x) {
            const int s = deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
            strongest = std::max(strongest, s);
            if (s > lowBar) ++low;
        }
        count(x0, strongest, low);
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

// Deinterlaces one plane into dst (same geometry as src): the kept field's rows are copied verbatim,
// so they keep their full detail; the other field's rows go through fillRow. A plane of one row has
// nothing to interpolate from and is copied. `old`: the same plane of the picture before, or nullptr.
template <typename T>
void deinterlacePlane(const T* src, ptrdiff_t sStride, const T* old, ptrdiff_t oStride, T* dst,
                      ptrdiff_t dStride, int w, int h, int keepParity, int stillThreshold) {
    for (int y = 0; y < h; ++y) {
        const T* row = src + static_cast<ptrdiff_t>(y) * sStride;
        T* out = dst + static_cast<ptrdiff_t>(y) * dStride;
        if ((y & 1) == keepParity || h < 2) {
            std::memcpy(out, row, static_cast<size_t>(w) * sizeof(T));
            continue;
        }
        const ptrdiff_t above = y > 0 ? y - 1 : 1, below = y + 1 < h ? y + 1 : y - 1;
        const T* up1 = src + above * sStride;
        const T* dn1 = src + below * sStride;
        const T* up2 = src + static_cast<ptrdiff_t>(y >= 2 ? y - 2 : y) * sStride;
        const T* dn2 = src + static_cast<ptrdiff_t>(y + 2 < h ? y + 2 : y) * sStride;
        if (old != nullptr) {
            fillRow<true>(row, up1, dn1, up2, dn2, old + static_cast<ptrdiff_t>(y) * oStride,
                          old + above * oStride, old + below * oStride, out, w, stillThreshold);
        } else {
            fillRow<false, T>(row, up1, dn1, up2, dn2, nullptr, nullptr, nullptr, out, w, stillThreshold);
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

// Whether `before` can be compared with `in` sample for sample.
bool sameShape(const AVFrame* before, const AVFrame& in) {
    return before != nullptr && before->data[0] != nullptr && before->format == in.format &&
           before->width == in.width && before->height == in.height;
}

// The picture is more than a repeat of `last` (deinterlace.hpp: kRepeatShare). Every third row, so both
// fields are looked at; a moving picture is told apart within the first rows that move.
template <typename T>
bool differs(const AVFrame& in, const AVFrame& last, int w, int h, int still) {
    const long long allowed = static_cast<long long>(w) * ((h + 2) / 3) / deinterlace::kRepeatShare;
    const T bar = static_cast<T>(still);
    long long count = 0;
    for (int y = 0; y < h; y += 3) {
        const T* a = reinterpret_cast<const T*>(in.data[0] + static_cast<ptrdiff_t>(y) * in.linesize[0]);
        const T* b = reinterpret_cast<const T*>(last.data[0] + static_cast<ptrdiff_t>(y) * last.linesize[0]);
        int inRow = 0;
        for (int x = 0; x < w; ++x) inRow += absDiff(a[x], b[x]) > bar ? 1 : 0;
        count += inRow;
        if (count > allowed) return true;
    }
    return false;
}

}  // namespace

struct Deinterlacer::Impl {
    deinterlace::CombGate gate;
    Stats stats;
    std::vector<int> tileCombed;  // the check's per-tile combed-block counts (reused across pictures)
    int tilesX = 0, tilesY = 0;
    // References to the last picture that differed from the one before it, and to the one before
    // that: after remember(), `before` is the last picture that differs from the current one.
    AVFrame* last = av_frame_alloc();
    AVFrame* before = av_frame_alloc();

    ~Impl() {
        av_frame_free(&last);
        av_frame_free(&before);
    }

    void forget() {
        if (last != nullptr) av_frame_unref(last);
        if (before != nullptr) av_frame_unref(before);
    }

    void remember(const AVFrame& in, const PicInfo& info) {
        if (last == nullptr || before == nullptr) return;
        if (!sameShape(last, in)) forget();
        const int still = deinterlace::kStillBlockScore * info.scale;
        if (last->data[0] != nullptr &&
            !(info.step == 1 ? differs<uint8_t>(in, *last, info.w, info.h, still)
                             : differs<uint16_t>(in, *last, info.w, info.h, still))) {
            return;  // a repeat: keep comparing with what came before the first of them
        }
        av_frame_unref(before);
        av_frame_move_ref(before, last);
        if (av_frame_ref(last, &in) < 0) av_frame_unref(last);
    }

    // The comb check of one picture and the memory's decision, with process()'s guards in their
    // order: unmarked pictures reset the memory, hardware / unsupported / too-small pictures leave it
    // untouched. Returns the gate's answer; `info` receives the picture's facts when it was checked.
    bool decide(const AVFrame& in, PicInfo& info) {
        if (in.data[0] == nullptr) return false;
        if (in.format == AV_PIX_FMT_DRM_PRIME) return false;
        if ((in.flags & AV_FRAME_FLAG_INTERLACED) == 0) {
            gate.reset();  // progressive: no cost, and the comb memory starts over
            forget();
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
        remember(in, info);
        return active;
    }

    // The deinterlacing work itself, shared by process() and deinterlaceNow(): `in` is a supported
    // interlaced picture (picInfo filled as `info`) that is shown deinterlaced. Fills `work` and
    // returns it (or `in` when the work frame cannot be allocated).
    const AVFrame* render(const AVFrame& in, AVFrame* work, const PicInfo& info, const AVFrame* old) {
        if (!sameShape(old, in)) old = nullptr;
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
            const uint8_t* oldPlane = old != nullptr ? old->data[p] : nullptr;
            const int oldLine = old != nullptr ? old->linesize[p] : 0;
            if (info.step == 1) {
                deinterlacePlane<uint8_t>(in.data[p], in.linesize[p], oldPlane, oldLine, work->data[p],
                                          work->linesize[p], pw, ph, info.keepParity, stillThreshold);
            } else {
                deinterlacePlane<uint16_t>(reinterpret_cast<const uint16_t*>(in.data[p]), in.linesize[p] / 2,
                                           reinterpret_cast<const uint16_t*>(oldPlane), oldLine / 2,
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

void Deinterlacer::reset() {
    impl_->gate.reset();
    impl_->forget();
}

void Deinterlacer::jump() {
    impl_->gate.jump();
    impl_->forget();  // (the pictures before the jump are of another place)
}

Deinterlacer::Stats Deinterlacer::stats() const { return impl_->stats; }

const AVFrame* Deinterlacer::process(const AVFrame* in, AVFrame* work) {
    Impl& im = *impl_;
    ++im.stats.seen;
    if (in == nullptr || work == nullptr) return in;
    PicInfo info;
    if (!im.decide(*in, info)) return in;  // not marked, not checkable, or really progressive
    return im.render(*in, work, info, im.before);
}

bool Deinterlacer::absorb(const AVFrame* in, AVFrame* before) {
    Impl& im = *impl_;
    if (before != nullptr) av_frame_unref(before);
    if (in == nullptr) return false;
    ++im.stats.seen;
    PicInfo info;
    if (!im.decide(*in, info)) return false;  // the comb memory is fed; no deinterlacing work
    if (before != nullptr && sameShape(im.before, *in) && av_frame_ref(before, im.before) < 0) {
        av_frame_unref(before);
    }
    return true;
}

const AVFrame* Deinterlacer::deinterlaceNow(const AVFrame* in, AVFrame* work, const AVFrame* before) {
    Impl& im = *impl_;
    if (in == nullptr || work == nullptr) return in;
    if ((in->flags & AV_FRAME_FLAG_INTERLACED) == 0) return in;
    PicInfo info;
    if (!picInfo(*in, info)) return in;  // hardware / unsupported / too small: unchanged, memory untouched
    return im.render(*in, work, info, before);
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
