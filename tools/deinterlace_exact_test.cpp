// The deinterlacer's row loops (src/media/deinterlace.cpp) against a plain, one-sample-at-a-time
// version of the same rules: the pictures and the comb check's score must be the same, bit for bit.
//
//   deinterlace_exact_test                                    random pictures: sizes, formats, field
//                                                             orders, row alignments, canaries
//   deinterlace_exact_test <raw> <w> <h> <pix_fmt> tff|bff    every picture of a raw video file
//
// It needs only libavutil and deinterlace.cpp, so it also builds for the headset's processor and runs
// under qemu-user (which proves the result, never the speed). Both builds print the same checksum:
//   aarch64-linux-gnu-g++ -O3 -std=c++20 -Isrc tools/deinterlace_exact_test.cpp
//       src/media/deinterlace.cpp -lavutil -o /tmp/deinterlace_exact_test_arm
//   qemu-aarch64 -L /usr/aarch64-linux-gnu /tmp/deinterlace_exact_test_arm
//
// Development tool, never released. Exit code 0 = all checks passed.

#include "media/deinterlace.hpp"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace pixelvr;

namespace {

int failures = 0;
long long pictures = 0;
long long interpolated = 0;  // samples the plain version interpolated: the comparisons were not empty
uint64_t checksum = 1469598103934665603ull;

void fail(const std::string& what) {
    if (++failures <= 20) std::printf("FAIL %s\n", what.c_str());
}

void sum(uint32_t v) { checksum = (checksum ^ v) * 1099511628211ull; }

// ---- The plain version ---------------------------------------------------------------------------

template <typename T>
void plainPlane(const T* src, ptrdiff_t sStride, const T* old, ptrdiff_t oStride, T* dst, ptrdiff_t dStride,
                int w, int h, int keep, int still) {
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int value = src[y * sStride + x];
            dst[y * dStride + x] = static_cast<T>(value);
            if ((y & 1) == keep || h < 2) continue;
            const T* up1 = src + (y > 0 ? y - 1 : 1) * sStride;
            const T* dn1 = src + (y + 1 < h ? y + 1 : y - 1) * sStride;
            const T* up2 = src + (y >= 2 ? y - 2 : y) * sStride;
            const T* dn2 = src + (y + 2 < h ? y + 2 : y) * sStride;
            if (deinterlace::combScore(value, up1[x], dn1[x], up2[x], dn2[x]) <= still) continue;
            if (old != nullptr) {  // unchanged since the picture before, here and above and below: still
                bool changed = false;
                for (const int row : {y > 0 ? y - 1 : 1, y, y + 1 < h ? y + 1 : y - 1}) {
                    changed = changed || std::abs(src[row * sStride + x] - old[row * oStride + x]) > still;
                }
                if (!changed) continue;
            }
            ++interpolated;
            int best = -1, result = 0;
            for (const int d : {0, 1, -1, 2, -2}) {
                const int a = up1[std::clamp(x - d, 0, w - 1)], b = dn1[std::clamp(x + d, 0, w - 1)];
                if (best < 0 || std::abs(a - b) < best) {
                    best = std::abs(a - b);
                    result = (a + b + 1) / 2;
                }
            }
            dst[y * dStride + x] = static_cast<T>(result);
        }
    }
}

template <typename T>
double plainScore(const T* src, ptrdiff_t stride, int w, int h, int keep, int threshold, int lowThreshold,
                  int lowCount) {
    const int tilesX = (w + 63) / 64;
    std::vector<int> tiles(static_cast<size_t>(tilesX) * ((h + 63) / 64), 0);
    for (int y = keep ^ 1; y < h; y += 4) {
        if (y < 2 || y + 2 >= h) continue;
        for (int x0 = 0; x0 < w; x0 += 16) {
            int strongest = 0, low = 0;
            for (int x = x0; x < std::min(w, x0 + 16); ++x) {
                const int s = deinterlace::combScore(src[y * stride + x], src[(y - 1) * stride + x],
                                                     src[(y + 1) * stride + x], src[(y - 2) * stride + x],
                                                     src[(y + 2) * stride + x]);
                strongest = std::max(strongest, s);
                if (s > lowThreshold) ++low;
            }
            if (strongest > threshold || (lowCount > 0 && low >= lowCount)) ++tiles[(y / 64) * tilesX + x0 / 64];
        }
    }
    return static_cast<double>(*std::max_element(tiles.begin(), tiles.end())) / deinterlace::kTileBlocks;
}

// ---- Pictures in memory of our own -----------------------------------------------------------------

constexpr uint8_t kCanary = 0xA5;

// A frame whose planes start `offset` samples into their memory, rows `w + pad` samples apart, and end
// with the last row's last sample (a read past it is one past the memory). Around the samples: kCanary.
struct Canvas {
    AVFrame* frame = av_frame_alloc();
    std::vector<uint8_t> memory[3];
    int width[3] = {}, height[3] = {}, step = 1;

    Canvas(AVPixelFormat format, int w, int h, int offset, int pad, bool tff) {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
        step = desc->comp[0].step;
        frame->format = format;
        frame->width = w;
        frame->height = h;
        frame->flags = AV_FRAME_FLAG_INTERLACED | (tff ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0);
        for (int p = 0; p < 3; ++p) {
            width[p] = p == 0 ? w : -((-w) >> desc->log2_chroma_w);
            height[p] = p == 0 ? h : -((-h) >> desc->log2_chroma_h);
            frame->linesize[p] = (width[p] + pad) * step;
            memory[p].assign(static_cast<size_t>(offset) * step +
                                 static_cast<size_t>(height[p] - 1) * frame->linesize[p] +
                                 static_cast<size_t>(width[p]) * step,
                             kCanary);
            frame->data[p] = memory[p].data() + static_cast<size_t>(offset) * step;
        }
    }
    ~Canvas() { av_frame_free(&frame); }
    Canvas(const Canvas&) = delete;

    int get(int p, int x, int y) const {
        const uint8_t* at = frame->data[p] + static_cast<ptrdiff_t>(y) * frame->linesize[p] + x * step;
        if (step == 1) return *at;
        uint16_t v = 0;
        std::memcpy(&v, at, 2);
        return v;
    }

    void set(int p, int x, int y, int value) {
        uint8_t* at = frame->data[p] + static_cast<ptrdiff_t>(y) * frame->linesize[p] + x * step;
        if (step == 1) {
            *at = static_cast<uint8_t>(value);
        } else {
            const uint16_t v = static_cast<uint16_t>(value);
            std::memcpy(at, &v, 2);
        }
    }
};

// Deinterlaces `in` with the real code into `out` and with the plain version (`old`: the picture
// before, or nullptr), and compares all of both outputs' memory (so anything written outside the
// picture shows too), and the comb scores.
void compare(const Canvas& in, Canvas& out, const std::string& what, const Canvas* old = nullptr) {
    ++pictures;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(in.frame->format));
    const int depth = desc->comp[0].depth;
    const int scale = depth > 8 ? 1 << (depth - 8) : 1;
    const int keep = (in.frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0 ? 0 : 1;
    const std::vector<uint8_t> before[3] = {in.memory[0], in.memory[1], in.memory[2]};

    Deinterlacer deinterlacer;
    if (deinterlacer.deinterlaceNow(in.frame, out.frame, old != nullptr ? old->frame : nullptr) != out.frame) {
        fail(what + ": not deinterlaced");
        return;
    }
    for (int p = 0; p < 3; ++p) {
        std::vector<uint8_t> want(out.memory[p].size(), kCanary);
        uint8_t* first = want.data() + (out.frame->data[p] - out.memory[p].data());
        const int still = deinterlace::kStillBlockScore * scale;
        const uint8_t* was = old != nullptr ? old->frame->data[p] : nullptr;
        const int wasLine = old != nullptr ? old->frame->linesize[p] : 0;
        if (in.step == 1) {
            plainPlane<uint8_t>(in.frame->data[p], in.frame->linesize[p], was, wasLine, first,
                                out.frame->linesize[p], in.width[p], in.height[p], keep, still);
        } else {
            plainPlane<uint16_t>(reinterpret_cast<const uint16_t*>(in.frame->data[p]), in.frame->linesize[p] / 2,
                                 reinterpret_cast<const uint16_t*>(was), wasLine / 2,
                                 reinterpret_cast<uint16_t*>(first), out.frame->linesize[p] / 2, in.width[p],
                                 in.height[p], keep, still);
        }
        if (want != out.memory[p]) fail(what + ": plane " + std::to_string(p) + " differs");
        if (before[p] != in.memory[p]) fail(what + ": input plane " + std::to_string(p) + " was written");
        for (const uint8_t byte : out.memory[p]) sum(byte);
    }

    struct Bars { int threshold, low, count; };
    for (const Bars bars : {Bars{deinterlace::kCombSampleScore, deinterlace::kCombSampleScoreLow,
                                 deinterlace::kCombBlockLowSamples},
                            Bars{10, 0, 0}, Bars{0, 0, 16}, Bars{255, 3, 1}, Bars{70000, 70000, 4}}) {
        if (depth > 8 && bars.threshold > 1000) continue;  // (scaled by the depth, it would leave an int)
        const double got = deinterlace::combShare(*in.frame, bars.threshold, bars.low, bars.count);
        const double want =
            in.step == 1
                ? plainScore<uint8_t>(in.frame->data[0], in.frame->linesize[0], in.width[0], in.height[0], keep,
                                      bars.threshold * scale, bars.low * scale, bars.count)
                : plainScore<uint16_t>(reinterpret_cast<const uint16_t*>(in.frame->data[0]),
                                       in.frame->linesize[0] / 2, in.width[0], in.height[0], keep,
                                       bars.threshold * scale, bars.low * scale, bars.count);
        const bool checkable = in.width[0] >= 2 && in.height[0] >= 2;
        if (got != (checkable ? want : 0.0)) {
            fail(what + ": comb score " + std::to_string(got) + ", plain " + std::to_string(want) + " at " +
                 std::to_string(bars.threshold));
        }
        sum(static_cast<uint32_t>(got * 4096.0));
    }
}

// Random samples: the whole range; small differences around the check's bars; or two "fields" of
// stripes shifted against each other with a little noise (combs, edges and still parts).
void fill(Canvas& canvas, int depth, int kind, std::mt19937& rng) {
    const int top = (1 << depth) - 1;
    const int scale = depth > 8 ? 1 << (depth - 8) : 1;
    const int base = static_cast<int>(rng() % (top / 2)) + top / 4;
    const int amplitude = (kind == 1 ? (rng() % 2 ? 14 : 40) : 6) * scale;
    const int shift = 1 + static_cast<int>(rng() % 9);
    for (int p = 0; p < 3; ++p) {
        for (int y = 0; y < canvas.height[p]; ++y) {
            for (int x = 0; x < canvas.width[p]; ++x) {
                int v = 0;
                if (kind == 0) {
                    v = static_cast<int>(rng() % (top + 1u));
                } else if (kind == 1) {
                    v = base + static_cast<int>(rng() % amplitude) - amplitude / 2;
                } else {
                    const bool stripe = ((x + (y & 1) * shift + y / 7) / 6) % 2 != 0;
                    v = (stripe && y % 23 < 17 ? base + 60 * scale : base) + static_cast<int>(rng() % amplitude) -
                        amplitude / 2;
                }
                canvas.set(p, x, y, std::clamp(v, 0, top));
            }
        }
    }
}

// A picture before `now`: blocks of it unchanged, changed by about the still threshold, or new.
void fillBefore(Canvas& old, const Canvas& now, int depth, std::mt19937& rng) {
    const int top = (1 << depth) - 1;
    const int still = deinterlace::kStillBlockScore * (depth > 8 ? 1 << (depth - 8) : 1);
    for (int p = 0; p < 3; ++p) {
        std::vector<int> kind(static_cast<size_t>(now.width[p] / 5 + 1) * (now.height[p] / 3 + 1));
        for (int& k : kind) k = static_cast<int>(rng() % 3);
        for (int y = 0; y < now.height[p]; ++y) {
            for (int x = 0; x < now.width[p]; ++x) {
                const int k = kind[static_cast<size_t>(y / 3) * (now.width[p] / 5 + 1) + x / 5];
                int v = now.get(p, x, y);
                if (k == 1) v += (rng() % 2 ? 1 : -1) * (still - 2 + static_cast<int>(rng() % 5));
                if (k == 2) v = static_cast<int>(rng() % (top + 1u));
                old.set(p, x, y, std::clamp(v, 0, top));
            }
        }
    }
}

void randomPictures() {
    std::mt19937 rng(20261231);
    const AVPixelFormat formats[] = {AV_PIX_FMT_YUV420P,     AV_PIX_FMT_YUV422P,     AV_PIX_FMT_YUV444P,
                                     AV_PIX_FMT_YUV411P,     AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV422P10LE,
                                     AV_PIX_FMT_YUV420P16LE};
    const auto one = [&](AVPixelFormat format, int w, int h, int kind, int offset, int pad, int outOffset,
                         int outPad, bool tff) {
        const int depth = av_pix_fmt_desc_get(format)->comp[0].depth;
        Canvas in(format, w, h, offset, pad, tff), out(format, w, h, outOffset, outPad, tff);
        fill(in, depth, kind, rng);
        const std::string what = std::string(av_get_pix_fmt_name(format)) + " " + std::to_string(w) + "x" +
                                 std::to_string(h) + (tff ? " tff" : " bff") + " kind " + std::to_string(kind) +
                                 " offset " + std::to_string(offset) + " pad " + std::to_string(pad);
        compare(in, out, what);
        // The same with a picture before, its rows starting elsewhere again.
        Canvas old(format, w, h, outOffset, pad + 1, tff), out2(format, w, h, outOffset, outPad, tff);
        fillBefore(old, in, depth, rng);
        compare(in, out2, what + " with the picture before", &old);
    };
    // Sizes around the block, tile and vector widths, odd ones and the smallest ones.
    const int widths[] = {2, 3, 4, 5, 8, 15, 16, 17, 31, 33, 63, 64, 65, 129, 321};
    const int heights[] = {2, 3, 4, 5, 8, 9, 17, 64, 66, 131};
    for (const AVPixelFormat format : formats) {
        for (const int w : widths) {
            for (const int h : heights) {
                for (int kind = 0; kind < 3; ++kind) one(format, w, h, kind, 0, 3, 0, 5, (w + h + kind) % 2 == 0);
            }
        }
    }
    // Every start of a row within a 32-byte vector, rows apart by odd numbers, in and out unalike.
    for (const AVPixelFormat format : {AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10LE}) {
        const int step = av_pix_fmt_desc_get(format)->comp[0].step;
        for (int offset = 0; offset < 32 / step; ++offset) {
            for (const int w : {19, 64, 163}) {
                for (int kind = 0; kind < 3; ++kind) {
                    one(format, w, 36, kind, offset, offset % 7, (offset * 5 + 3) % (32 / step), 1, offset % 2 == 0);
                }
            }
        }
    }
    // Full-size pictures.
    for (const AVPixelFormat format : {AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10LE}) {
        for (int kind = 0; kind < 3; ++kind) one(format, 1920, 1080, kind, 0, 64, 0, 64, kind != 1);
        one(format, 1919, 1087, 2, 1, 2, 3, 4, false);
    }
}

bool rawPictures(const char* path, int w, int h, const char* formatName, bool tff) {
    const AVPixelFormat format = av_get_pix_fmt(formatName);
    std::FILE* file = std::fopen(path, "rb");
    if (format == AV_PIX_FMT_NONE || file == nullptr || w < 2 || h < 2) {
        if (file != nullptr) std::fclose(file);
        return false;
    }
    Canvas in(format, w, h, 0, 0, tff), out(format, w, h, 0, 0, tff), old(format, w, h, 0, 0, tff);
    int n = 0;
    for (;;) {
        bool whole = true;
        for (auto& plane : in.memory) whole = whole && std::fread(plane.data(), 1, plane.size(), file) == plane.size();
        if (!whole) break;
        compare(in, out, std::string(path) + " picture " + std::to_string(n));
        if (n > 0) compare(in, out, std::string(path) + " picture " + std::to_string(n) + " with the one before", &old);
        for (int p = 0; p < 3; ++p) std::memcpy(old.memory[p].data(), in.memory[p].data(), in.memory[p].size());
        ++n;
    }
    std::fclose(file);
    return n > 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 1) {
        randomPictures();
    } else if (argc != 6 || !rawPictures(argv[1], std::atoi(argv[2]), std::atoi(argv[3]), argv[4],
                                         std::strcmp(argv[5], "bff") != 0)) {
        std::printf("usage: deinterlace_exact_test [<raw video> <w> <h> <pix_fmt> tff|bff]\n");
        return 2;
    }
    if (interpolated == 0) fail("nothing was interpolated");
    std::printf("%lld pictures against the plain version, %lld samples interpolated, checksum %016llx, %d failed\n",
                pictures, interpolated, static_cast<unsigned long long>(checksum), failures);
    std::printf(failures == 0 ? "ALL OK\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
