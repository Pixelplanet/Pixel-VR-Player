// Checks the CPU deinterlacer (src/media/deinterlace.hpp) and the interlaced-H.264 decoder choice
// (src/media/h264_sps.hpp, src/media/decoder_policy.hpp section 8).
//
//   deinterlace_test                      pure logic + synthetic pictures (no files, no network)
//   deinterlace_test <material dir> [dump dir]
//                                         also: the real material in <material dir> (made by
//                                         tools/pool/deinterlace_check.sh): comb lines before / after,
//                                         still-part sharpness, progressive pictures bit for bit, the
//                                         decoder choice and playback through the MediaEngine. With a
//                                         dump dir, one before/after picture pair per file is written
//                                         there as PPM (look at them).
//   deinterlace_test --bench [w h]        the cost per picture, single-threaded (write the numbers down)
//   deinterlace_test --blocks <file> [n]   the check's own score (hottest tile's combed-block share)
//                                         of the first n marked pictures, at several thresholds
//   deinterlace_test --benchfile <file>    the cost on the really decoded pictures of a file
//
// Development tool, never released. Exit code 0 = all checks passed.

#include "media/deinterlace.hpp"
#include "media/decoder_policy.hpp"
#include "media/h264_sps.hpp"

#ifdef PIXELVR_HAVE_MEDIA
#include "media/frame_step.hpp"
#include "media/media_engine.hpp"
#include "media/scrub_preview.hpp"
#include "ui/thumbnail_cache.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/pixdesc.h>
}
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace pixelvr;

namespace {

int failures = 0;
int checks = 0;

void expect(const char* what, bool got, bool want) {
    ++checks;
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: got %d, want %d\n", what, got ? 1 : 0, want ? 1 : 0);
}

void expectInt(const char* what, long long got, long long want) {
    ++checks;
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: got %lld, want %lld\n", what, got, want);
}

void expectNear(const char* what, double got, double want, double tol) {
    ++checks;
    if (std::fabs(got - want) <= tol) return;
    ++failures;
    std::printf("FAIL %s: got %.4f, want %.4f +/- %.4f\n", what, got, want, tol);
}

// ---- A bit writer for hand-built SPS units (H.264 7.3.1, most significant bit first) ----------------

struct BitWriter {
    std::vector<uint8_t> bytes;
    int pos = 0;  // bits used in the last byte
    void bit(uint32_t b) {
        if (pos == 0) bytes.push_back(0);
        if (b & 1u) bytes.back() |= static_cast<uint8_t>(1u << (7 - pos));
        pos = (pos + 1) & 7;
    }
    void bits(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i) bit((v >> i) & 1u);
    }
    void ue(uint32_t v) {
        const uint32_t codeNum = v + 1;
        int leadingZeros = 0;
        for (uint32_t t = codeNum; t > 1; t >>= 1) ++leadingZeros;
        for (int i = 0; i < leadingZeros; ++i) bit(0);
        bits(codeNum, leadingZeros + 1);
    }
    void se(int32_t v) { ue(v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1)); }
};

// Builds an SPS NAL unit (header 0x67) with the fields the parser reads. highProfile adds the
// chroma_format_idc / bit depth / scaling matrix section; scaling adds a seq_scaling_matrix with one
// list; pocType 1 adds the pic_order_cnt cycle. levelIdc 0 forces zero bytes, so the emulation
// prevention insertion is exercised.
std::vector<uint8_t> buildSps(uint32_t profileIdc, uint32_t levelIdc, bool highProfile, bool scaling,
                              uint32_t pocType, uint32_t widthMbs, uint32_t heightMapUnits,
                              bool frameMbsOnly, bool mbAdaptive) {
    BitWriter w;
    w.bits(profileIdc, 8);
    w.bits(0, 8);  // constraint flags
    w.bits(levelIdc, 8);
    w.ue(0);       // seq_parameter_set_id
    if (highProfile) {
        w.ue(1);   // chroma_format_idc = 4:2:0
        w.ue(0);   // bit_depth_luma_minus8
        w.ue(0);   // bit_depth_chroma_minus8
        w.bit(0);  // qpprime_y_zero_transform_bypass_flag
        w.bit(scaling ? 1 : 0);
        if (scaling) {
            for (int i = 0; i < 8; ++i) {
                w.bit(i == 0 ? 1 : 0);  // seq_scaling_list_present_flag[i]
                if (i == 0) {
                    for (int j = 0; j < 16; ++j) w.se(0);  // one 16-entry list, all deltas 0
                }
            }
        }
    }
    w.ue(0);  // log2_max_frame_num_minus4
    w.ue(pocType);
    if (pocType == 0) {
        w.ue(0);  // log2_max_pic_order_cnt_lsb_minus4
    } else if (pocType == 1) {
        w.bit(0);   // delta_pic_order_always_zero_flag
        w.se(0);    // offset_for_non_ref_pic
        w.se(0);    // offset_for_top_to_bottom_field
        w.ue(2);    // num_ref_frames_in_pic_order_cnt_cycle
        w.se(0);
        w.se(0);
    }
    w.ue(1);  // max_num_ref_frames
    w.bit(0);  // gaps_in_frame_num_value_allowed_flag
    w.ue(widthMbs - 1);
    w.ue(heightMapUnits - 1);
    w.bit(frameMbsOnly ? 1 : 0);
    if (!frameMbsOnly) w.bit(mbAdaptive ? 1 : 0);
    w.bit(1);  // direct_8x8_inference_flag
    w.bit(0);  // frame_cropping_flag
    w.bit(0);  // vui_parameters_present_flag
    // NAL header + RBSP with emulation prevention inserted (00 00 0x -> 00 00 03 0x).
    std::vector<uint8_t> nal;
    nal.push_back(0x67);
    int zeros = 0;
    for (uint8_t b : w.bytes) {
        if (zeros >= 2 && b <= 3) {
            nal.push_back(3);
            zeros = 0;
        }
        nal.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
    return nal;
}

#ifdef PIXELVR_HAVE_MEDIA

// ---- Synthetic pictures ------------------------------------------------------------------------------

AVFrame* makeFrame(int w, int h, AVPixelFormat fmt, bool interlaced, bool tff) {
    AVFrame* f = av_frame_alloc();
    f->format = fmt;
    f->width = w;
    f->height = h;
    if (av_frame_get_buffer(f, 0) < 0) {
        av_frame_free(&f);
        return nullptr;
    }
    if (interlaced) f->flags |= AV_FRAME_FLAG_INTERLACED | (tff ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0);
    return f;
}

// Fills the luma plane: the rows of one field from fieldA, the other field's rows from fieldB (TFF:
// even rows are field A). Chroma stays flat mid-gray.
template <class FA, class FB>
void fillInterlaced(AVFrame* f, FA fieldA, FB fieldB, bool tff) {
    if (av_frame_make_writable(f) < 0) return;  // (the deinterlacer holds the pictures before)
    const int w = f->width, h = f->height;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0];
        const bool firstField = (y % 2 == 0) == tff;
        for (int x = 0; x < w; ++x) row[x] = static_cast<uint8_t>(firstField ? fieldA(x, y) : fieldB(x, y));
    }
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
    for (int p = 1; p < 3; ++p) {
        const int cw = (w + (1 << desc->log2_chroma_w) - 1) >> desc->log2_chroma_w;
        const int ch = (h + (1 << desc->log2_chroma_h) - 1) >> desc->log2_chroma_h;
        for (int y = 0; y < ch; ++y) {
            std::memset(f->data[p] + static_cast<ptrdiff_t>(y) * f->linesize[p], 128,
                        static_cast<size_t>(cw) * desc->comp[p].step);
        }
    }
}

// The mean comb score of a frame's luma over all rows (every second sample), normalized 0..1.
// Independent of the implementation's own sampling.
double combScoreOf(const AVFrame* f) {
    const int w = f->width, h = f->height;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
    const int depth = desc->comp[0].depth;
    const double maxV = static_cast<double>((1u << depth) - 1u);
    const bool wide = desc->comp[0].step > 1;
    double sum = 0.0;
    long n = 0;
    for (int y = 2; y + 2 < h; ++y) {
        const uint8_t* row = f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0];
        const uint8_t* up1 = f->data[0] + static_cast<ptrdiff_t>(y - 1) * f->linesize[0];
        const uint8_t* dn1 = f->data[0] + static_cast<ptrdiff_t>(y + 1) * f->linesize[0];
        const uint8_t* up2 = f->data[0] + static_cast<ptrdiff_t>(y - 2) * f->linesize[0];
        const uint8_t* dn2 = f->data[0] + static_cast<ptrdiff_t>(y + 2) * f->linesize[0];
        for (int x = 0; x < w; x += 2) {
            int c, u1, d1, u2, d2;
            if (!wide) {
                c = row[x]; u1 = up1[x]; d1 = dn1[x]; u2 = up2[x]; d2 = dn2[x];
            } else {
                c = reinterpret_cast<const uint16_t*>(row)[x];
                u1 = reinterpret_cast<const uint16_t*>(up1)[x];
                d1 = reinterpret_cast<const uint16_t*>(dn1)[x];
                u2 = reinterpret_cast<const uint16_t*>(up2)[x];
                d2 = reinterpret_cast<const uint16_t*>(dn2)[x];
            }
            sum += deinterlace::combScore(c, u1, d1, u2, d2);
            ++n;
        }
    }
    return n > 0 ? sum / n / maxV : 0.0;
}

// The same for an NV12 VideoFrame's luma plane (the engine's output).
double combScoreOfNv12(const VideoFrame& f) {
    const int w = f.width, h = f.height;
    if (w < 4 || h < 6 || f.y.size() < static_cast<size_t>(w) * h) return 0.0;
    double sum = 0.0;
    long n = 0;
    for (int y = 2; y + 2 < h; ++y) {
        const uint8_t* row = f.y.data() + static_cast<size_t>(y) * w;
        const uint8_t* up1 = row - w;
        const uint8_t* dn1 = row + w;
        const uint8_t* up2 = row - 2 * w;
        const uint8_t* dn2 = row + 2 * w;
        for (int x = 0; x < w; x += 2) {
            sum += deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
            ++n;
        }
    }
    return n > 0 ? sum / n / 255.0 : 0.0;
}

// The mean absolute horizontal gradient of the luma (sharpness) in a window.
double sharpnessOf(const AVFrame* f, int x0, int x1, int y0, int y1) {
    double sum = 0.0;
    long n = 0;
    for (int y = y0; y < y1 && y < f->height; ++y) {
        const uint8_t* row = f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0];
        for (int x = x0; x + 1 < x1 && x + 1 < f->width; ++x) {
            sum += std::abs(static_cast<int>(row[x]) - static_cast<int>(row[x + 1]));
            ++n;
        }
    }
    return n > 0 ? sum / n : 0.0;
}

bool planesEqual(const AVFrame* a, const AVFrame* b) {
    if (a->width != b->width || a->height != b->height || a->format != b->format) return false;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(a->format));
    for (int p = 0; p < 3; ++p) {
        const int pw = p == 0 ? a->width : (a->width + (1 << desc->log2_chroma_w) - 1) >> desc->log2_chroma_w;
        const int ph = p == 0 ? a->height : (a->height + (1 << desc->log2_chroma_h) - 1) >> desc->log2_chroma_h;
        for (int y = 0; y < ph; ++y) {
            if (std::memcmp(a->data[p] + static_cast<ptrdiff_t>(y) * a->linesize[p],
                            b->data[p] + static_cast<ptrdiff_t>(y) * b->linesize[p],
                            static_cast<size_t>(pw) * desc->comp[p].step) != 0) {
                return false;
            }
        }
    }
    return true;
}

bool rowEqual(const AVFrame* a, const AVFrame* b, int y) {
    return std::memcmp(a->data[0] + static_cast<ptrdiff_t>(y) * a->linesize[0],
                       b->data[0] + static_cast<ptrdiff_t>(y) * b->linesize[0],
                       static_cast<size_t>(a->width)) == 0;
}

void writePpm(const char* path, const AVFrame* f) {
    FILE* fp = std::fopen(path, "wb");
    if (fp == nullptr) return;
    std::fprintf(fp, "P6\n%d %d\n255\n", f->width, f->height);
    for (int y = 0; y < f->height; ++y) {
        const uint8_t* row = f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0];
        for (int x = 0; x < f->width; ++x) {
            const uint8_t v = row[x];
            std::fwrite(&v, 1, 1, fp);
            std::fwrite(&v, 1, 1, fp);
            std::fwrite(&v, 1, 1, fp);
        }
    }
    std::fclose(fp);
}

// ---- Real material ------------------------------------------------------------------------------------

struct FileReport {
    int frames = 0;
    int marked = 0;
    int deinterlaced = 0;
    double sumIn = 0.0;   // comb score of the marked input pictures (this file's own metric)
    double sumOut = 0.0;  // comb score of what was shown for them
    double maxIn = 0.0;
    double sumGate = 0.0;  // the Deinterlacer's own comb score (what the gate sees)
    double maxGate = 0.0;
    int firstDeint = -1;  // the first picture deinterlaced
};

// Decodes up to maxFrames pictures of the first video stream in software and runs each through the
// Deinterlacer. `dumpDir` (optional): writes one before/after PPM pair of the first deinterlaced
// picture, named after the file.
FileReport runFile(const std::string& path, int maxFrames, const std::string& dumpDir) {
    FileReport rep;
    std::string base = path;
    const size_t slash = base.find_last_of('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return rep;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return rep;
    }
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&fmt);
        return rep;
    }
    AVStream* st = fmt->streams[vIdx];
    const AVCodec* dec = softwareDecoderFor(st->codecpar->codec_id);
    AVCodecContext* ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
    if (ctx != nullptr) ctx->thread_count = 2;
    if (ctx == nullptr || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
        avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return rep;
    }
    AVPacket* pk = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* work = av_frame_alloc();
    Deinterlacer d;
    bool dumped = false;
    bool draining = false;
    while (rep.frames < maxFrames) {
        int rc = avcodec_receive_frame(ctx, frame);
        if (rc == AVERROR(EAGAIN) && !draining) {
            if (av_read_frame(fmt, pk) < 0) {
                draining = true;
                avcodec_send_packet(ctx, nullptr);
                continue;
            }
            if (pk->stream_index == vIdx) avcodec_send_packet(ctx, pk);
            av_packet_unref(pk);
            continue;
        }
        if (rc != 0) break;
        ++rep.frames;
        const bool marked = (frame->flags & AV_FRAME_FLAG_INTERLACED) != 0;
        const double in = combScoreOf(frame);
        const AVFrame* out = d.process(frame, work);
        if (marked) {
            ++rep.marked;
            rep.sumIn += in;
            rep.maxIn = std::max(rep.maxIn, in);
            rep.sumOut += combScoreOf(out);
            const Deinterlacer::Stats st = d.stats();
            rep.sumGate += st.lastScore;
            rep.maxGate = std::max(rep.maxGate, st.lastScore);
            if (out != frame) {
                ++rep.deinterlaced;
                if (rep.firstDeint < 0) rep.firstDeint = rep.frames;
                if (!dumpDir.empty() && !dumped && rep.frames >= 10) {
                    dumped = true;
                    const std::string base2 = dumpDir + "/" + base;
                    writePpm((base2 + ".before.ppm").c_str(), frame);
                    writePpm((base2 + ".after.ppm").c_str(), out);
                }
            }
        }
        av_frame_unref(frame);
    }
    const Deinterlacer::Stats st2 = d.stats();
    std::printf("      %s: %d pictures, %d marked, %d deinterlaced (first at %d), comb in %.4f (max %.4f) -> out %.4f"
                ", gate score mean %.4f max %.4f\n",
                path.c_str(), rep.frames, rep.marked, rep.deinterlaced, rep.firstDeint,
                rep.marked > 0 ? rep.sumIn / rep.marked : 0.0, rep.maxIn,
                rep.deinterlaced > 0 ? rep.sumOut / rep.marked : 0.0,
                rep.marked > 0 ? rep.sumGate / rep.marked : 0.0, rep.maxGate);
    (void)st2;
    av_packet_free(&pk);
    av_frame_free(&frame);
    av_frame_free(&work);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return rep;
}

// Opens the file through the MediaEngine as a screen does: the decoder it got, pictures played,
// a seek, and the comb score of what the screen would show.
void engineCheck(const std::string& path, bool expectSoftwareNoHwOpen) {
    MediaEngine e;
    if (!e.open(path)) {
        std::printf("      engine: open failed: %s\n", e.lastError().c_str());
        expect("engine: opens", false, true);
        return;
    }
    const std::string codec = e.codecName();
    const uint32_t hwOpens = e.decoderOpenCount();
    std::printf("      engine: %dx%d %s, hardware opens %u\n", e.width(), e.height(), codec.c_str(), hwOpens);
    if (expectSoftwareNoHwOpen) {
        expect("engine: interlaced H.264 gets the software decoder", codec.find("(sw)") != std::string::npos, true);
        expectInt("engine: no hardware session was opened to find out", hwOpens, 0);
    }
    // A raw elementary stream carries no timestamps: it plays, but there is no position to check.
    const bool timed = e.duration() > 0.0;
    e.setMuted(true);
    e.setPaused(false);
    VideoFrame f;
    double sumComb = 0.0;
    int shown = 0;
    uint64_t lastSerial = 0;
    double lastPts = 0.0;
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2500)) {
        if (e.latestFrame(f) && f.serial != lastSerial) {
            lastSerial = f.serial;
            sumComb += combScoreOfNv12(f);
            lastPts = f.pts - e.ownClockStart();  // (a picture keeps the file's own clock, the position counts from the first)
            ++shown;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    std::printf("      engine: %d pictures shown, mean comb %.4f, position %.2f s, last picture pts %.2f s\n", shown,
                shown > 0 ? sumComb / shown : 0.0, e.position(), lastPts);
    // Audio sync: one picture out per picture in keeps the timestamps, so the picture's own pts must
    // track the playback position (the audio plays to the same clock).
    if (timed) {
        expect("engine: it plays", shown > 10 && e.position() > 0.5, true);
        expect("engine: picture pts tracks the position (audio sync)", shown > 10 && std::fabs(lastPts - e.position()) < 0.5,
               true);
    } else {
        expect("engine: it plays (untimed stream)", shown > 10, true);
    }
    if (!timed) {
        if (expectSoftwareNoHwOpen) {
            expect("engine: shown pictures are clean", shown > 0 && sumComb / shown < 0.006, true);
        }
        e.close();
        return;
    }
    // A seek: the picture at the target is clean too, and playback goes on from there.
    e.seek(e.duration() > 4.0 ? e.duration() / 2 : 1.0);
    double sumComb2 = 0.0;
    int shown2 = 0;
    lastSerial = 0;
    const auto t1 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(1500)) {
        if (e.latestFrame(f) && f.serial != lastSerial) {
            lastSerial = f.serial;
            sumComb2 += combScoreOfNv12(f);
            ++shown2;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    std::printf("      engine: after the seek %d pictures, mean comb %.4f, position %.2f s\n", shown2,
                shown2 > 0 ? sumComb2 / shown2 : 0.0, e.position());
    expect("engine: plays on after the seek", shown2 > 5, true);
    if (expectSoftwareNoHwOpen) {
        expect("engine: shown pictures are clean", shown > 0 && sumComb / shown < 0.006, true);
        expect("engine: clean after the seek too", shown2 > 0 && sumComb2 / shown2 < 0.006, true);
    }
    // Frame stepping (docs/FRAME_STEP.md): paused, every stepped picture is clean too - forward steps
    // come off the playback decoder, backward steps off the software step decoder; both are hooked.
    if (timed && expectSoftwareNoHwOpen) {
        e.setPaused(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        int stepped = 0;
        double stepComb = 0.0;
        uint64_t serial = lastSerial;
        for (int i = 0; i < 4; ++i) {
            const bool forward = i < 2;
            if (forward ? !e.stepForward() : !e.stepBackward()) break;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            bool got = false;
            while (std::chrono::steady_clock::now() < until) {
                if (e.latestFrame(f) && f.serial != serial) {
                    serial = f.serial;
                    stepComb += combScoreOfNv12(f);
                    ++stepped;
                    got = true;
                    break;
                }
                if (e.frameStepState().status == MediaEngine::FrameStepStatus::Failed) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (!got) break;
        }
        std::printf("      engine: %d stepped pictures, mean comb %.4f\n", stepped,
                    stepped > 0 ? stepComb / stepped : 0.0);
        expect("engine: frame steps deliver clean pictures", stepped >= 3 && stepComb / stepped < 0.006, true);
        e.setPaused(false);
    }
    e.close();
}

// The two thin still lines of the material are still there (luma rows 101 and 103 white, the row
// between them not).
bool thinLinesShown(const VideoFrame& f) {
    if (f.width != 384 || f.y.size() < static_cast<size_t>(384) * 216) return false;
    const auto mean = [&](int y) {
        long sum = 0;
        for (int x = 210; x < 290; ++x) sum += f.y[static_cast<size_t>(y) * 384 + x];
        return sum / 80;
    };
    return mean(101) > 180 && mean(103) > 180 && mean(102) < 130;
}

// Thin still lines next to something moving: kept while playing, after a seek and on frame steps.
void thinLinesCheck(const std::string& path) {
    MediaEngine e;
    if (!e.open(path)) {
        expect("engine: thin lines: opens", false, true);
        return;
    }
    e.setMuted(true);
    VideoFrame f;
    uint64_t serial = 0;
    int shown = 0, kept = 0;
    double comb = 0.0;
    const auto watch = [&](int ms) {
        shown = kept = 0;
        comb = 0.0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) {
            if (e.latestFrame(f) && f.serial != serial) {
                serial = f.serial;
                if (++shown > 2) kept += thinLinesShown(f) ? 1 : 0;  // (the first has no picture before)
                comb += combScoreOfNv12(f);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    };
    watch(2000);
    std::printf("      engine: thin lines kept on %d of %d pictures, mean comb %.4f\n", kept, shown - 2,
                shown > 0 ? comb / shown : 0.0);
    expect("engine: thin still lines stay while playing", shown > 10 && kept == shown - 2, true);
    expect("engine: ...and the moving box is clean", shown > 0 && comb / shown < 0.006, true);
    e.seek(4.5);
    watch(1500);
    std::printf("      engine: after the seek thin lines kept on %d of %d pictures\n", kept, shown - 2);
    expect("engine: thin still lines stay after a seek", shown > 10 && kept == shown - 2, true);
    e.setPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    int stepped = 0, stepKept = 0;
    for (int i = 0; i < 4; ++i) {
        const bool forward = i < 2;
        if (forward ? !e.stepForward() : !e.stepBackward()) break;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool got = false;
        while (!got && std::chrono::steady_clock::now() < until) {
            if (e.latestFrame(f) && f.serial != serial) {
                serial = f.serial;
                got = true;
                ++stepped;
                stepKept += thinLinesShown(f) ? 1 : 0;
            } else {
                if (e.frameStepState().status == MediaEngine::FrameStepStatus::Failed) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        if (!got) break;
    }
    std::printf("      engine: thin lines kept on %d of %d stepped pictures\n", stepKept, stepped);
    expect("engine: thin still lines stay on frame steps", stepped >= 3 && stepKept == stepped, true);
    e.close();
}

// A paused jump from a still part straight onto a moving keyframe: the comb memory says "nothing to
// do", no pictures are decoded ahead of the target to change its mind, and the one picture shown
// stays on the screen. It must be clean.
void pausedSeekCheck(const std::string& path) {
    MediaEngine e;
    if (!e.open(path, true)) {
        expect("engine: paused seek: opens", false, true);
        return;
    }
    e.setMuted(true);
    VideoFrame f;
    uint64_t serial = 0;
    // The first new picture at `at` seconds, within 5 s.
    const auto shownAt = [&](double at) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < until) {
            if (e.latestFrame(f) && f.serial != serial) {
                serial = f.serial;
                if (std::fabs(f.pts - at) < 0.03) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        return false;
    };
    expect("engine: paused seek: the still first picture is shown", shownAt(0.0), true);
    e.seek(5.0);
    const bool got = shownAt(5.0);
    const double comb = got ? combScoreOfNv12(f) : 1.0;
    std::printf("      engine: paused seek from still to moving: comb %.4f\n", comb);
    expect("engine: paused seek: the picture at the target is shown", got, true);
    expect("engine: paused seek: the picture at the target is clean", comb < 0.006, true);
    e.close();
}

// The comb score of an RGBA picture (what the scrub preview and the thumbnail card show), on the
// luma approximation. Same metric as combScoreOfNv12.
double combScoreOfRgba(const std::vector<uint8_t>& rgba, int w, int h) {
    if (w < 4 || h < 6 || rgba.size() < static_cast<size_t>(w) * h * 4) return 0.0;
    std::vector<uint8_t> gray(static_cast<size_t>(w) * h);
    for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i) {
        const uint8_t* p = rgba.data() + i * 4;
        gray[i] = static_cast<uint8_t>((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
    }
    double sum = 0.0;
    long n = 0;
    for (int y = 2; y + 2 < h; ++y) {
        const uint8_t* row = gray.data() + static_cast<size_t>(y) * w;
        const uint8_t* up1 = row - w;
        const uint8_t* dn1 = row + w;
        const uint8_t* up2 = row - 2 * w;
        const uint8_t* dn2 = row + 2 * w;
        for (int x = 0; x < w; x += 2) {
            sum += deinterlace::combScore(row[x], up1[x], dn1[x], up2[x], dn2[x]);
            ++n;
        }
    }
    return n > 0 ? sum / n / 255.0 : 0.0;
}

// The scrub preview (timeline hover) shows the clean picture: ask for a few timestamps of the small
// interlaced file (its size is the preview's own, so no scaling blurs the comb lines away) and check
// the pictures that come back.
void scrubCheck(const std::string& path) {
    ScrubPreview preview;
    preview.setSource(path, 0);
    preview.setHdrConversion(false, 1.0f);
    int got = 0;
    double sum = 0.0;
    for (double t = 0.5; t <= 3.5 && got < 3; t += 1.0) {
        preview.request(t);
        std::vector<uint8_t> rgba;
        double seconds = 0.0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < until) {
            if (preview.fetch(rgba, seconds)) {
                const double c = combScoreOfRgba(rgba, ScrubPreview::kWidth, ScrubPreview::kHeight);
                std::printf("      scrub preview at %.2f s: comb %.4f\n", seconds, c);
                sum += c;
                ++got;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    expect("scrub preview: pictures come", got >= 2, true);
    expect("scrub preview: pictures are clean", got > 0 && sum / got < 0.02, true);
}

// The thumbnail card shows the clean picture too (the small file is the card's own size, so no
// scaling blurs the comb lines away). The card cache lives in $HOME/.cache/pixelvr/thumbs, so the
// check runs with a fresh HOME of its own: it must see this run's decode, not a picture an earlier
// run cached.
void thumbCheck(const std::string& path) {
    char dirTemplate[] = "/tmp/deint-thumb.XXXXXX";
    const char* dir = mkdtemp(dirTemplate);
    const char* oldHome = std::getenv("HOME");
    const std::string savedHome = oldHome != nullptr ? oldHome : "";
    if (dir != nullptr) setenv("HOME", dir, 1);
    bool got = false;
    double c = 0.0;
    {
        ThumbnailCache cache;
        cache.request(path, true, true);
        std::vector<uint8_t> rgba;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < until) {
            if (cache.get(path, rgba)) {
                got = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (got) c = combScoreOfRgba(rgba, ThumbnailCache::kWidth, ThumbnailCache::kHeight);
    }
    if (dir != nullptr) {
        setenv("HOME", savedHome.c_str(), 1);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    if (got) {
        std::printf("      thumbnail card: comb %.4f\n", c);
        expect("thumbnail card: picture is clean", c < 0.02, true);
    }
    expect("thumbnail card: a picture comes", got, true);
}

// Frame steps and the live scrub over an interlaced file, through the real FrameStepWorker
// (src/media/frame_step.cpp): the shown picture is deinterlaced, and only it pays for it. A step to
// a picture decodes the whole run-up from the keyframe and throws most of it away; those pictures
// must only feed the comb memory (absorb in receive()), not be deinterlaced and copied - the worker
// keeps the raw pictures and deinterlaces the shown one in convertPicture (deinterlaceNow).
void frameStepCheck(const std::string& path) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return;
    }
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    AVStream* st = vIdx >= 0 ? fmt->streams[vIdx] : nullptr;
    const AVCodec* dec = st != nullptr ? softwareDecoderFor(st->codecpar->codec_id) : nullptr;
    AVCodecContext* ctx = dec != nullptr ? avcodec_alloc_context3(dec) : nullptr;
    if (ctx != nullptr) ctx->thread_count = 2;
    // The anchor: the 20th picture's timestamp, so a step to it scans the run-up from the keyframe
    // (21 pictures decoded) and shows one.
    int64_t anchor = AV_NOPTS_VALUE;
    if (ctx == nullptr || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
        avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        expect("frame step: the file decodes for the anchor", false, true);
        return;
    }
    {
        AVPacket* pk = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        bool draining = false;
        for (int n = 0; n <= 20;) {
            const int rc = avcodec_receive_frame(ctx, frame);
            if (rc == AVERROR(EAGAIN) && !draining) {
                if (av_read_frame(fmt, pk) < 0) {
                    draining = true;
                    avcodec_send_packet(ctx, nullptr);
                    continue;
                }
                if (pk->stream_index == vIdx) avcodec_send_packet(ctx, pk);
                av_packet_unref(pk);
                continue;
            }
            if (rc != 0) break;
            if (n == 20) anchor = videoTimestamp(*frame);
            ++n;
            av_frame_unref(frame);
        }
        av_packet_free(&pk);
        av_frame_free(&frame);
    }
    avcodec_free_context(&ctx);
    const AVRational timeBase = st->time_base;
    const AVCodecID codec = st->codecpar->codec_id;
    avformat_close_input(&fmt);
    if (anchor == AV_NOPTS_VALUE) {
        expect("frame step: the file decodes for the anchor", false, true);
        return;
    }
    FrameStepWorker worker(FrameStepWorker::Source{path, vIdx, timeBase, codec, 0.0, 0.0, false});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const auto take = [&](VideoFrame& out, bool* same) {
        for (int i = 0; i < 500; ++i) {
            if (worker.take(out, same)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    // A step forward to the anchor: the scan decodes the 21-picture run-up, shows one picture.
    worker.request(anchor, 1, deadline);
    VideoFrame out;
    const bool got = take(out, nullptr);
    expect("frame step: a picture comes", got && out.width > 0, true);
    if (got && out.width > 0) {
        const double c = combScoreOfNv12(out);
        std::printf("      frame step: shown picture comb %.4f\n", c);
        expect("frame step: the shown picture is deinterlaced (clean)", c < 0.02, true);
    }
    const int deintStep = worker.stats().deinterlaced;
    std::printf("      frame step: %d pictures deinterlaced for a step that decoded 21\n", deintStep);
    expect("frame step: only the shown picture paid the deinterlacing", deintStep >= 1 && deintStep <= 3, true);
    // The live scrub at rest (creep): decodes on towards the anchor within its budget, shows the
    // last picture - again only that one may be deinterlaced.
    worker.request(anchor, 0, deadline, true);
    VideoFrame prev;
    bool same = false;
    const bool gotPrev = take(prev, &same);
    if (gotPrev && prev.width > 0) {
        const double c = combScoreOfNv12(prev);
        std::printf("      frame step: preview picture comb %.4f\n", c);
        expect("frame step: the preview picture is deinterlaced (clean)", c < 0.02, true);
    }
    const int deintPreview = worker.stats().deinterlaced - deintStep;
    std::printf("      frame step: %d more pictures deinterlaced for the preview\n", deintPreview);
    expect("frame step: the preview deinterlaces only what it shows", deintPreview >= 0 && deintPreview <= 3, true);
    (void)gotPrev;
    (void)same;
}

// The same jump on the step decoder's own comb memory: the live scrub (and a step) from a still
// keyframe straight to a moving one, each the first picture of its group.
void scrubJumpCheck(const std::string& path) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return;
    const int vIdx = avformat_find_stream_info(fmt, nullptr) < 0
                         ? -1
                         : av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&fmt);
        return;
    }
    const AVStream* st = fmt->streams[vIdx];
    const AVRational timeBase = st->time_base;
    const AVCodecID codec = st->codecpar->codec_id;
    const int64_t start = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    avformat_close_input(&fmt);
    FrameStepWorker worker(FrameStepWorker::Source{path, vIdx, timeBase, codec, 0.0, 0.0, false});
    const auto previewAt = [&](int seconds, VideoFrame& out) {
        worker.request(start + av_rescale_q(seconds, AVRational{1, 1}, timeBase), 0,
                       std::chrono::steady_clock::now() + std::chrono::seconds(20));
        for (int i = 0; i < 500; ++i) {
            if (worker.take(out, nullptr)) return out.width > 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    VideoFrame still, moving;
    expect("scrub jump: the still picture comes", previewAt(1, still), true);
    const bool got = previewAt(5, moving);
    const double comb = got ? combScoreOfNv12(moving) : 1.0;
    std::printf("      scrub jump from still to moving: comb %.4f\n", comb);
    expect("scrub jump: the moving picture comes", got, true);
    expect("scrub jump: the moving picture is clean", comb < 0.02, true);
    // A forward step from a moving keyframe: the scan starts there, two pictures, not yet the run
    // of three that would switch on. (The preview of the still part comes first, on a worker of its own.)
    FrameStepWorker stepper(FrameStepWorker::Source{path, vIdx, timeBase, codec, 0.0, 0.0, false});
    const auto ask = [&](int seconds, int direction, VideoFrame& out) {
        stepper.request(start + av_rescale_q(seconds, AVRational{1, 1}, timeBase), direction,
                        std::chrono::steady_clock::now() + std::chrono::seconds(20));
        for (int i = 0; i < 500; ++i) {
            if (stepper.take(out, nullptr)) return out.width > 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    VideoFrame stepped;
    expect("step jump: the still picture comes", ask(1, 0, still), true);
    const bool gotStep = ask(5, 1, stepped);
    const double stepComb = gotStep ? combScoreOfNv12(stepped) : 1.0;
    std::printf("      step jump from still to moving: comb %.4f\n", stepComb);
    expect("step jump: the stepped picture comes", gotStep, true);
    expect("step jump: the stepped picture is clean", stepComb < 0.02, true);
}

// Prints the comb evidence of the first marked pictures of a file: the Deinterlacer's own score
// (deinterlace::combShare - the hottest 64x64 tile's share of combed blocks) with the check's own
// rule ("gate"), plus pure single-threshold shares at several sample thresholds for calibrating
// the gate. Every column is sampled, as the check does.
int blockProbe(const std::string& path, int maxFrames) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return 2;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return 2;
    }
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&fmt);
        return 2;
    }
    AVStream* st = fmt->streams[vIdx];
    const AVCodec* dec = softwareDecoderFor(st->codecpar->codec_id);
    AVCodecContext* ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
    if (ctx != nullptr) ctx->thread_count = 2;
    if (ctx == nullptr || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
        avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return 2;
    }
    constexpr int kThresholds[6] = {16, 24, 32, 48, 64, 96};
    AVPacket* pk = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    int shown = 0;
    bool draining = false;
    std::printf("-- block probe %s (tile share of combed blocks, hottest 64x64 tile)\n", path.c_str());
    std::printf("   frame  gate    >16    >24    >32    >48    >64    >96   (gate: the check's own rule; >n: pure single-threshold shares)\n");
    while (shown < maxFrames) {
        int rc = avcodec_receive_frame(ctx, frame);
        if (rc == AVERROR(EAGAIN) && !draining) {
            if (av_read_frame(fmt, pk) < 0) {
                draining = true;
                avcodec_send_packet(ctx, nullptr);
                continue;
            }
            if (pk->stream_index == vIdx) avcodec_send_packet(ctx, pk);
            av_packet_unref(pk);
            continue;
        }
        if (rc != 0) break;
        if ((frame->flags & AV_FRAME_FLAG_INTERLACED) == 0) {
            av_frame_unref(frame);
            continue;
        }
        std::printf("   %5d ", shown);
        std::printf("  %.4f", deinterlace::combShare(*frame));
        for (int t = 0; t < 6; ++t) {
            std::printf("  %.4f", deinterlace::combShare(*frame, kThresholds[t], 0, 0));
        }
        std::printf("\n");
        ++shown;
        av_frame_unref(frame);
    }
    av_packet_free(&pk);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return 0;
}

// Times the Deinterlacer on the really decoded pictures of a file (software decoder, one thread):
// mean / median / min / max ms per marked picture. The honest 1080i50 number.
int benchFile(const std::string& path) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return 2;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return 2;
    }
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&fmt);
        return 2;
    }
    AVStream* st = fmt->streams[vIdx];
    const AVCodec* dec = softwareDecoderFor(st->codecpar->codec_id);
    AVCodecContext* ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
    if (ctx != nullptr) ctx->thread_count = 1;
    if (ctx == nullptr || avcodec_parameters_to_context(ctx, st->codecpar) < 0 ||
        avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return 2;
    }
    AVPacket* pk = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* work = av_frame_alloc();
    Deinterlacer d;
    std::vector<double> ms;
    bool draining = false;
    while (true) {
        int rc = avcodec_receive_frame(ctx, frame);
        if (rc == AVERROR(EAGAIN) && !draining) {
            if (av_read_frame(fmt, pk) < 0) {
                draining = true;
                avcodec_send_packet(ctx, nullptr);
                continue;
            }
            if (pk->stream_index == vIdx) avcodec_send_packet(ctx, pk);
            av_packet_unref(pk);
            continue;
        }
        if (rc != 0) break;
        if ((frame->flags & AV_FRAME_FLAG_INTERLACED) != 0) {
            const auto t0 = std::chrono::steady_clock::now();
            d.process(frame, work);
            const auto t1 = std::chrono::steady_clock::now();
            ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        av_frame_unref(frame);
    }
    if (!ms.empty()) {
        std::sort(ms.begin(), ms.end());
        double sum = 0.0;
        for (double v : ms) sum += v;
        std::printf("benchfile %s: %d marked pictures, mean %.2f ms  median %.2f  min %.2f  max %.2f\n",
                    path.c_str(), static_cast<int>(ms.size()), sum / ms.size(), ms[ms.size() / 2],
                    ms.front(), ms.back());
    } else {
        std::printf("benchfile %s: no marked pictures\n", path.c_str());
    }
    av_packet_free(&pk);
    av_frame_free(&frame);
    av_frame_free(&work);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return 0;
}

// Prints what the SPS parser finds in a real file (extradata first, then the first packets, like the
// engine's open does), for cross-checking against ffmpeg's trace_headers bitstream filter.
int spsProbe(const std::string& path) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return 2;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return 2;
    }
    const int vIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        avformat_close_input(&fmt);
        return 2;
    }
    AVStream* st = fmt->streams[vIdx];
    AVCodecParameters* cp = st->codecpar;
    h264sps::SpsInfo info;
    bool found = false;
    const char* where = "none";
    if (cp->extradata != nullptr && cp->extradata_size > 0) {
        found = h264sps::firstSpsInExtradata(cp->extradata, static_cast<size_t>(cp->extradata_size), info);
        if (found) where = "extradata";
    }
    if (!found) {
        AVPacket* pk = av_packet_alloc();
        int packets = 0;
        while (!found && packets < 32 && av_read_frame(fmt, pk) >= 0) {
            if (pk->stream_index == vIdx) {
                ++packets;
                const int nalLen = 4;  // length-prefixed in MP4; Annex B in TS (0)
                found = h264sps::forEachNalUnit(cp->codec_id == AV_CODEC_ID_H264 && cp->extradata_size > 0 ? nalLen : 0,
                                                pk->data, static_cast<size_t>(pk->size),
                                                [&](const uint8_t* nal, size_t n) {
                                                    if (!found && (nal[0] & 0x1f) == 7) found = h264sps::parseSps(nal, n, info);
                                                });
                if (found) where = "first packets";
            }
            av_packet_unref(pk);
        }
        av_packet_free(&pk);
    }
    std::printf("sps %s: %s, %s, coded %dx%d, %s\n", path.c_str(), found ? where : "no SPS found",
                info.interlace == h264sps::Interlace::Interlaced ? "interlaced"
                : info.interlace == h264sps::Interlace::Progressive ? "progressive" : "unknown",
                info.codedWidth, info.codedHeight,
                info.interlace != h264sps::Interlace::Interlaced ? "frame-mbs-only"
                : info.mbAdaptiveFrameField ? "MBAFF" : "PAFF");
    avformat_close_input(&fmt);
    return found ? 0 : 1;
}

// ---- Bench ---------------------------------------------------------------------------------------------
int bench(int w, int h) {
    std::printf("bench %dx%d, one thread:\n", w, h);
    AVFrame* f = makeFrame(w, h, AV_PIX_FMT_YUV420P, true, true);
    AVFrame* work = av_frame_alloc();
    if (f == nullptr || work == nullptr) {
        std::printf("bench: out of memory\n");
        return 1;
    }
    // Moving bars plus fine (realistic) detail: several edges across the picture.
    const auto fieldA = [w, h](int x, int y) {
        int v = ((x / 16) % 2) ? 190 : 70;
        if ((x / 64) % 3 == 0) v = 255 - v;  // more edges
        if (y > h / 2) v = 255 - v;
        return v;
    };
    const auto fieldB = [w, h](int x, int y) {
        int v = (((x + 7) / 16) % 2) ? 190 : 70;
        if (((x + 7) / 64) % 3 == 0) v = 255 - v;
        if (y > h / 2) v = 255 - v;
        return v;
    };
    // `moves`: each picture is shifted against the one before, so every sample that combs has also
    // changed (the path that does the most work).
    const auto runFields = [&](const char* what, bool marked, int n, const auto& fa, const auto& fb,
                               bool moves = true) {
        Deinterlacer d;
        std::vector<double> ms;
        for (int i = 0; i < n + 5; ++i) {
            const int shift = moves ? i * 5 : 0;
            fillInterlaced(f, [&](int x, int y) { return fa(x + shift, y); },
                           [&](int x, int y) { return fb(x + shift, y); }, true);
            if (!marked) f->flags &= ~AV_FRAME_FLAG_INTERLACED;
            else f->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
            const auto t0 = std::chrono::steady_clock::now();
            d.process(f, work);
            const auto t1 = std::chrono::steady_clock::now();
            if (i >= 5) ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        std::sort(ms.begin(), ms.end());
        double sum = 0.0;
        for (double v : ms) sum += v;
        std::printf("  %-46s mean %.2f ms  median %.2f ms  min %.2f  max %.2f  (%d pictures)\n", what,
                    sum / ms.size(), ms[ms.size() / 2], ms.front(), ms.back(), static_cast<int>(ms.size()));
        return sum / ms.size();
    };
    const auto run = [&](const char* what, bool marked, int n, bool still = false) {
        // progressive content, marked: check only
        return still ? runFields(what, marked, n, fieldA, fieldA, false)
                     : runFields(what, marked, n, fieldA, fieldB);
    };
    // Fine textures, the expensive shapes for the interpolator: a 1px checker whose fields are
    // shifted by 8 (an even shift - an odd one would cancel the fields' row parity and not comb at
    // all; every sample combs), and stronger noise whose scores vary per sample (fragmented runs).
    const auto checkerA = [](int x, int y) { return ((x + y) % 2) ? 200 : 60; };
    const auto checkerB = [](int x, int y) { return ((x + 8 + y) % 2) ? 200 : 60; };
    const auto noiseA = [](int x, int y) { return 60 + ((x * 73856093 ^ y * 19349663) >> 8) % 160; };
    const auto noiseB = [&](int x, int y) { return noiseA(x + 7, y); };
    const double moving = run("interlaced, moving (deinterlaced)", true, 200);
    const double still = run("interlaced, still (check only)", true, 200, true);
    const double checker = runFields("interlaced, fine checker (every sample combs)", true, 100, checkerA, checkerB);
    const double noise = runFields("interlaced, low-contrast noise (fragmented)", true, 100, noiseA, noiseB);
    const double prog = run("progressive (not marked)", false, 200);
    std::printf("  progressive cost: %.3f ms per picture\n", prog);
    expect("bench: progressive costs nothing", prog < 0.5, true);
    expect("bench: 1080i picture clearly under 6 ms here", w * h <= 1920 * 1088 ? moving < 6.0 : true, true);
    // The fine-texture worst cases sit near the bar on this machine (SSE2-only build); they are the
    // shape a phone-class ARM core feels most, so they stay visible here instead of hidden in the mean.
    expect("bench: 1080i fine texture under 6 ms here",
           w * h <= 1920 * 1088 ? checker < 6.0 && noise < 6.0 : true, true);
    expect("bench: marked still (the check alone) clearly under 6 ms here",
           w * h <= 1920 * 1088 ? still < 6.0 : true, true);
    av_frame_free(&f);
    av_frame_free(&work);
    return 0;
}

#endif  // PIXELVR_HAVE_MEDIA

}  // namespace

int main(int argc, char** argv) {
    // ---- combScore ----------------------------------------------------------------------------------
    expect("comb: still content scores 0", deinterlace::combScore(100, 100, 100, 100, 100) == 0, true);
    expect("comb: moving edge scores high", deinterlace::combScore(255, 0, 0, 255, 255) > 200, true);
    expect("comb: progressive horizontal edge scores 0 (below)", deinterlace::combScore(255, 0, 255, 0, 255) == 0, true);
    expect("comb: progressive horizontal edge scores 0 (above)", deinterlace::combScore(0, 0, 255, 0, 255) == 0, true);
    expect("comb: progressive vertical edge scores 0", deinterlace::combScore(255, 255, 255, 255, 255) == 0, true);
    expect("comb: diagonal edge scores 0", deinterlace::combScore(255, 255, 0, 255, 0) == 0, true);
    expect("comb: own-field variation lowers the score", deinterlace::combScore(200, 0, 0, 100, 100) <
                                                             deinterlace::combScore(200, 0, 0, 200, 200),
           true);

    // ---- CombGate ------------------------------------------------------------------------------------
    {
        deinterlace::CombGate g;
        expect("gate: first picture above high: on at once", g.accept(0.5f), true);
        expect("gate: stays on", g.accept(0.5f) && g.accept(0.5f), true);
        for (int i = 0; i < deinterlace::kGateLowFrames - 1; ++i) g.accept(0.0f);
        expect("gate: still on before the low run ends", g.active(), true);
        g.accept(0.0f);
        expect("gate: off after the low run", g.active(), false);
        expect("gate: stays off on low scores", g.accept(0.0f) == false, true);
        g.accept(0.5f);
        g.accept(0.5f);
        expect("gate: not on after two high pictures", g.active(), false);
        g.accept(0.5f);
        expect("gate: on after three high pictures", g.active(), true);
        for (int i = 0; i < 20; ++i) g.accept(0.07f);  // inside the band (kGateLow..kGateHigh)
        expect("gate: the band between holds the state (on)", g.active(), true);
        g.reset();
        expect("gate: reset forgets", g.accept(0.0f) == false && g.active() == false, true);
        deinterlace::CombGate h;
        expect("gate: first picture below high: off at once", h.accept(0.01f), false);
        for (int i = 0; i < 20; ++i) h.accept(0.07f);
        expect("gate: the band holds the state (off)", h.active(), false);
        // Alternating extremes never flip it (no flip-flopping).
        deinterlace::CombGate a;
        a.accept(0.5f);
        for (int i = 0; i < 30; ++i) {
            a.accept(0.5f);
            a.accept(0.0f);
        }
        expect("gate: alternating pictures do not flip it off", a.active(), true);
    }

    // A jump (seek): one picture with clear combs is enough to switch on; nothing else changes.
    {
        deinterlace::CombGate g;
        g.accept(0.0f);
        g.jump();
        expect("gate: after a jump a combed picture switches on at once", g.accept(0.5f), true);
        deinterlace::CombGate h;
        h.accept(0.0f);
        h.jump();
        expect("gate: after a jump a clean picture stays off", h.accept(0.0f), false);
        expect("gate: only the first picture after the jump counts alone", h.accept(0.5f), false);
        deinterlace::CombGate i;
        i.accept(0.5f);
        i.jump();
        expect("gate: a jump keeps an active gate on", i.accept(0.07f), true);
        i.reset();
        expect("gate: reset forgets a jump too", i.accept(0.0f), false);
    }

    // ---- the SPS parser --------------------------------------------------------------------------------
    {
        h264sps::SpsInfo info;
        auto sps = buildSps(66, 40, false, false, 0, 120, 68, true, false);
        expect("sps: progressive parsed", h264sps::parseSps(sps.data(), sps.size(), info), true);
        expect("sps: progressive flag", info.interlace == h264sps::Interlace::Progressive, true);
        expectInt("sps: progressive coded width", info.codedWidth, 1920);
        expectInt("sps: progressive coded height", info.codedHeight, 1088);
        sps = buildSps(100, 40, true, false, 0, 120, 34, false, true);
        expect("sps: interlaced parsed", h264sps::parseSps(sps.data(), sps.size(), info), true);
        expect("sps: interlaced flag", info.interlace == h264sps::Interlace::Interlaced, true);
        expect("sps: MBAFF flag", info.mbAdaptiveFrameField, true);
        expectInt("sps: interlaced coded height", info.codedHeight, 1088);
        sps = buildSps(100, 40, true, false, 0, 120, 34, false, false);
        expect("sps: PAFF parsed", h264sps::parseSps(sps.data(), sps.size(), info) &&
                                       info.interlace == h264sps::Interlace::Interlaced &&
                                       !info.mbAdaptiveFrameField,
               true);
        sps = buildSps(100, 40, true, true, 1, 45, 17, false, true);
        expect("sps: scaling matrix + poc type 1 parsed", h264sps::parseSps(sps.data(), sps.size(), info), true);
        expect("sps: scaling matrix: interlaced", info.interlace == h264sps::Interlace::Interlaced, true);
        expectInt("sps: scaling matrix: coded width", info.codedWidth, 720);
        expectInt("sps: scaling matrix: coded height", info.codedHeight, 544);
        sps = buildSps(100, 40, true, false, 0, 45, 18, false, true);
        expect("sps: 576i parsed", h264sps::parseSps(sps.data(), sps.size(), info) &&
                                       info.codedWidth == 720 && info.codedHeight == 576,
               true);
        const uint8_t notSps[] = {0x68, 0xee, 0x3c, 0x80};
        expect("sps: a PPS is not an SPS", h264sps::parseSps(notSps, sizeof(notSps), info), false);
        expect("sps: truncated is refused", h264sps::parseSps(sps.data(), 3, info), false);
        const uint8_t garbage[] = {0x67, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        h264sps::SpsInfo g2;
        expect("sps: garbage does not crash", h264sps::parseSps(garbage, sizeof(garbage), g2) || true, true);
        // Emulation prevention: profileIdc 0 and levelIdc 0 make the RBSP start with 00 00 00, which the
        // NAL must escape as 00 00 03 00.
        sps = buildSps(0, 0, false, false, 0, 120, 68, true, false);
        bool hasEpb = false;
        for (size_t i = 2; i < sps.size(); ++i) {
            if (sps[i - 2] == 0 && sps[i - 1] == 0 && sps[i] == 3) hasEpb = true;
        }
        expect("sps: the built unit carries emulation prevention bytes", hasEpb, true);
        h264sps::SpsInfo info2;
        expect("sps: with emulation prevention bytes parsed", h264sps::parseSps(sps.data(), sps.size(), info2) &&
                                                                  info2.interlace == h264sps::Interlace::Progressive &&
                                                                  info2.codedWidth == 1920,
               true);
    }

    // ---- extradata and NAL iteration -------------------------------------------------------------------
    {
        h264sps::SpsInfo info;
        const auto sps = buildSps(100, 40, true, false, 0, 120, 34, false, true);
        std::vector<uint8_t> avcc = {1, 100, 0, 40, 0xff, 0xe1};
        avcc.push_back(static_cast<uint8_t>(sps.size() >> 8));
        avcc.push_back(static_cast<uint8_t>(sps.size() & 0xff));
        avcc.insert(avcc.end(), sps.begin(), sps.end());
        expect("extradata: avcC SPS found", h264sps::firstSpsInExtradata(avcc.data(), avcc.size(), info), true);
        expect("extradata: avcC says interlaced", info.interlace == h264sps::Interlace::Interlaced, true);
        std::vector<uint8_t> annexb = {0, 0, 0, 1};
        annexb.insert(annexb.end(), sps.begin(), sps.end());
        expect("extradata: Annex B SPS found", h264sps::firstSpsInExtradata(annexb.data(), annexb.size(), info), true);
        expect("extradata: empty is none", h264sps::firstSpsInExtradata(nullptr, 0, info), false);
        const uint8_t noSps[] = {1, 100, 0, 40, 0xff, 0xe0};
        expect("extradata: avcC without SPS is none", h264sps::firstSpsInExtradata(noSps, sizeof(noSps), info), false);
        const uint8_t idr[] = {0x65, 0x88, 0x84};
        std::vector<uint8_t> packet = {0, 0, 0, static_cast<uint8_t>(sps.size())};
        packet.insert(packet.end(), sps.begin(), sps.end());
        packet.insert(packet.end(), {0, 0, 0, 3});
        packet.insert(packet.end(), idr, idr + 3);
        int units = 0;
        bool firstIsSps = false;
        expect("nals: length-prefixed iterates", h264sps::forEachNalUnit(4, packet.data(), packet.size(),
                                                                         [&](const uint8_t* nal, size_t) {
                                                                             if (units == 0) firstIsSps = (nal[0] & 0x1f) == 7;
                                                                             ++units;
                                                                         }),
               true);
        expectInt("nals: two units", units, 2);
        expect("nals: the first is the SPS", firstIsSps, true);
        std::vector<uint8_t> ab = {0, 0, 0, 1};
        ab.insert(ab.end(), sps.begin(), sps.end());
        ab.insert(ab.end(), {0, 0, 1, 0x65, 0x88});
        units = 0;
        expect("nals: Annex B iterates", h264sps::forEachNalUnit(0, ab.data(), ab.size(),
                                                                [&](const uint8_t*, size_t) { ++units; }),
               true);
        expectInt("nals: Annex B two units", units, 2);
        const uint8_t broken[] = {0, 0, 0, 9, 0x65};
        expect("nals: malformed length-prefixed is false",
               h264sps::forEachNalUnit(4, broken, sizeof(broken), [](const uint8_t*, size_t) {}), false);
    }

    // ---- the decoder choice policy ----------------------------------------------------------------------
    expect("policy: 1080i goes software", decoder_policy::h264InterlacedInSoftware(true, 1920, 1080), true);
    expect("policy: 1920x1088 goes software", decoder_policy::h264InterlacedInSoftware(true, 1920, 1088), true);
    expect("policy: 576i goes software", decoder_policy::h264InterlacedInSoftware(true, 720, 576), true);
    expect("policy: portrait 1080x1920 goes software", decoder_policy::h264InterlacedInSoftware(true, 1080, 1920), true);
    expect("policy: one row over 1088 stays hardware", decoder_policy::h264InterlacedInSoftware(true, 1920, 1090), false);
    expect("policy: 4K interlaced stays hardware", decoder_policy::h264InterlacedInSoftware(true, 3840, 2160), false);
    expect("policy: progressive keeps its decoder", decoder_policy::h264InterlacedInSoftware(false, 1920, 1080), false);
    expect("policy: unknown size keeps its decoder", decoder_policy::h264InterlacedInSoftware(true, 0, 0), false);

#ifdef PIXELVR_HAVE_MEDIA
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        const int w = argc > 2 ? std::atoi(argv[2]) : 1920;
        const int h = argc > 3 ? std::atoi(argv[3]) : 1088;
        const int rc = bench(w, h);
        std::printf("%d checks, %d failed\n", checks, failures);
        std::printf(failures == 0 ? "ALL OK\n" : "FAILED\n");
        return rc != 0 ? rc : (failures == 0 ? 0 : 1);
    }

    // ---- synthetic pictures through the Deinterlacer -----------------------------------------------------
    {
        const int W = 320, H = 240;
        // A still, sharp picture with realistic vertical detail (nothing finer than 2-row periods):
        // vertical stripes, a horizontal edge, 2x2 blocks.
        const auto stillField = [](int x, int y) {
            int v = ((x / 8) % 2) ? 200 : 60;
            if (y > 120) v = 255 - v;
            if (x > 200 && y > 160) v = ((x / 2 + y / 2) % 2) ? 255 : 0;
            return v;
        };
        // Moving vertical bars: field A has them at x=100+k*64, field B shifted by `shift` (the comb).
        const auto movingFields = [](int shift) {
            return std::pair{[=](int x, int) {
                                 for (int k = 0; k < 4; ++k) {
                                     const int x0 = 40 + k * 64;
                                     if (x >= x0 && x < x0 + 24) return 255;
                                 }
                                 return 30;
                             },
                             [=](int x, int) {
                                 for (int k = 0; k < 4; ++k) {
                                     const int x0 = 40 + k * 64 + shift;
                                     if (x >= x0 && x < x0 + 24) return 255;
                                 }
                                 return 30;
                             }};
        };

        // (a) An unmarked picture is returned unchanged, at no cost.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, false, true);
            AVFrame* work = av_frame_alloc();
            fillInterlaced(f, stillField, stillField, true);
            f->flags &= ~AV_FRAME_FLAG_INTERLACED;
            const AVFrame* out = d.process(f, work);
            expect("synth: unmarked returned as-is", out == f, true);
            expectInt("synth: unmarked not counted", static_cast<long long>(d.stats().marked), 0);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (b) A still picture marked interlaced: no comb, so it passes through bit for bit.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            for (int i = 0; i < 10; ++i) {
                fillInterlaced(f, stillField, stillField, true);
                expect("synth: still marked passes through", d.process(f, work) == f, true);
            }
            expectInt("synth: still marked never deinterlaced", static_cast<long long>(d.stats().deinterlaced), 0);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (c) Moving bars, TFF: the gate opens, the comb goes, the kept rows stay verbatim, still
        //     parts keep their full detail.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            double before = 0.0, after = 0.0;
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                before += combScoreOf(f);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    after += combScoreOf(out);
                    expect("synth: TFF kept row 0 verbatim", rowEqual(f, out, 0), true);
                    expect("synth: TFF kept row 2 verbatim", rowEqual(f, out, 2), true);
                    expect("synth: TFF output is progressive", (out->flags & AV_FRAME_FLAG_INTERLACED) == 0, true);
                    expectNear("synth: still sharpness kept", sharpnessOf(out, 0, 36, 40, 80),
                               sharpnessOf(f, 0, 36, 40, 80), 0.01);
                }
            }
            std::printf("      TFF moving bars: comb %.4f -> %.4f (%d of 12 pictures deinterlaced)\n", before / 12,
                        deint > 0 ? after / deint : 0.0, deint);
            expect("synth: TFF moving picture deinterlaced", deint >= 9, true);
            expect("synth: TFF comb clearly reduced", deint > 0 && after / deint < before / 12 * 0.35, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (d) The same, BFF: the odd rows are kept.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, false);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.second, fields.first, false);  // BFF: odd rows are the first field
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    expect("synth: BFF kept row 1 verbatim", rowEqual(f, out, 1), true);
                    expect("synth: BFF kept row 3 verbatim", rowEqual(f, out, 3), true);
                }
            }
            expect("synth: BFF moving picture deinterlaced", deint >= 9, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (e) Progressive content wrongly marked interlaced (moving!): never deinterlaced, bit for bit.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            AVFrame* ref = makeFrame(W, H, AV_PIX_FMT_YUV420P, false, true);
            for (int i = 0; i < 20; ++i) {
                const int shift = i * 3;
                const auto prog = [shift](int x, int y) {
                    int v = (((x + shift) / 8) % 2) ? 200 : 60;
                    if (y > 120) v = 255 - v;
                    if (x > 200 && y > 160) v = ((x / 2 + y / 2) % 2) ? 255 : 0;
                    return v;
                };
                fillInterlaced(f, prog, prog, true);
                fillInterlaced(ref, prog, prog, true);
                const AVFrame* out = d.process(f, work);
                expect("synth: progressive marked passes through", out == f, true);
                if (out != f) expect("synth: progressive marked bit for bit", planesEqual(out, ref), true);
            }
            expectInt("synth: progressive marked never deinterlaced", static_cast<long long>(d.stats().deinterlaced), 0);
            av_frame_free(&f);
            av_frame_free(&ref);
            av_frame_free(&work);
        }
        // (f) Odd sizes.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(321, 241, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(5);
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    expectInt("synth: odd size kept (w)", out->width, 321);
                    expectInt("synth: odd size kept (h)", out->height, 241);
                }
            }
            expect("synth: odd size deinterlaced", deint >= 9, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (g) 10-bit.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P10LE, true, true);
            AVFrame* work = av_frame_alloc();
            int deint = 0;
            double before = 0.0, after = 0.0;
            for (int i = 0; i < 12; ++i) {
                if (av_frame_make_writable(f) < 0) break;
                for (int y = 0; y < H; ++y) {
                    uint16_t* row = reinterpret_cast<uint16_t*>(f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0]);
                    const bool top = (y % 2 == 0);
                    for (int x = 0; x < W; ++x) {
                        int bar = 0;
                        for (int k = 0; k < 4; ++k) {
                            const int x0 = 40 + k * 64 + (top ? 0 : 6);
                            if (x >= x0 && x < x0 + 24) bar = 1;
                        }
                        row[x] = static_cast<uint16_t>(bar ? 1020 : 120);
                    }
                }
                for (int p = 1; p < 3; ++p) {
                    for (int y = 0; y < H / 2; ++y) {
                        std::memset(f->data[p] + static_cast<ptrdiff_t>(y) * f->linesize[p], 0x80,
                                    static_cast<size_t>(W / 2) * 2);
                    }
                }
                before += combScoreOf(f);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    after += combScoreOf(out);
                }
            }
            std::printf("      10-bit moving bars: comb %.4f -> %.4f\n", before / 12, deint > 0 ? after / deint : 0.0);
            expect("synth: 10-bit deinterlaced", deint >= 9, true);
            expect("synth: 10-bit comb clearly reduced", deint > 0 && after / deint < before / 12 * 0.35, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (h) Interlaced 4:2:0 chroma: a moving colour edge (with luma motion, as real pictures have)
        //     is deinterlaced too.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                for (int y = 0; y < H / 2; ++y) {
                    uint8_t* row = f->data[1] + static_cast<ptrdiff_t>(y) * f->linesize[1];
                    const bool top = (y % 2 == 0);
                    for (int x = 0; x < W / 2; ++x) row[x] = (x >= (top ? 50 : 56)) ? 255 : 0;
                }
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    int jumps = 0;
                    for (int y = 2; y + 2 < H / 2; y += 2) {
                        const uint8_t* a = out->data[1] + static_cast<ptrdiff_t>(y) * out->linesize[1];
                        const uint8_t* b = out->data[1] + static_cast<ptrdiff_t>(y + 1) * out->linesize[1];
                        for (int x = 0; x < W / 2; ++x) {
                            jumps += std::abs(static_cast<int>(a[x]) - static_cast<int>(b[x])) > 100 ? 1 : 0;
                        }
                    }
                    expect("synth: chroma comb removed", jumps == 0, true);
                }
            }
            expect("synth: chroma picture deinterlaced", deint >= 9, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (i) A semi-planar format (NV12) is not a supported planar YUV: returned unchanged.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_NV12, true, true);
            AVFrame* work = av_frame_alloc();
            expect("synth: NV12 returned as-is", d.process(f, work) == f, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (j) A change in mid-file: interlaced moving, then progressive (unmarked), then marked still.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            int deintFirst = 0;
            for (int i = 0; i < 8; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                if (d.process(f, work) != f) ++deintFirst;
            }
            expect("synth: mid-file: first stretch deinterlaced", deintFirst >= 6, true);
            for (int i = 0; i < 4; ++i) {
                fillInterlaced(f, stillField, stillField, true);
                f->flags &= ~AV_FRAME_FLAG_INTERLACED;
                expect("synth: mid-file: progressive part passes", d.process(f, work) == f, true);
                f->flags |= AV_FRAME_FLAG_INTERLACED | AV_FRAME_FLAG_TOP_FIELD_FIRST;
            }
            int deintAfter = 0;
            for (int i = 0; i < 8; ++i) {
                fillInterlaced(f, stillField, stillField, true);
                if (d.process(f, work) != f) ++deintAfter;
            }
            expectInt("synth: mid-file: still part not deinterlaced", deintAfter, 0);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (k) The work frame is reused across calls of the same shape.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            const AVFrame* first = nullptr;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    if (first == nullptr) first = out;
                    expect("synth: work frame reused", out == first, true);
                }
            }
            expect("synth: work frame was used", first != nullptr, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (l) A comb that sits between the sample positions a coarse check reads: field A carries
        //     dark samples only at x = 2 mod 4, field B is flat, so the woven picture combs exactly
        //     at those columns - invisible to a check that samples x = 0 mod 4, and left woven by a
        //     block pre-filter that reads only a few fixed samples. The check must sample every
        //     column, and every sample of a block must be able to trigger the interpolation.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fieldA = [](int x, int) { return (x % 4 == 2) ? 50 : 200; };
            const auto fieldB = [](int, int) { return 200; };
            double before = 0.0, after = 0.0;
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fieldA, fieldB, true);
                before += combScoreOf(f);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    after += combScoreOf(out);
                }
            }
            std::printf("      narrow comb at x=2 mod 4: tile share %.3f, comb %.4f -> %.4f (%d of 12 deinterlaced)\n",
                        deinterlace::combShare(*f), before / 12, deint > 0 ? after / deint : 0.0, deint);
            expect("synth: narrow comb is seen (tile share high)", deinterlace::combShare(*f) > 0.5, true);
            expect("synth: narrow comb deinterlaced", deint >= 9, true);
            expect("synth: narrow comb clearly reduced", deint > 0 && after / deint < before / 12 * 0.35, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (m) A small moving object on a still background: the comb covers a few tiles only, so a
        //     frame mean dilutes it away - the score is the hottest tile's share, not the mean.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            // One bright box on the still picture; the second field's box is shifted by 8.
            const auto boxA = [&](int x, int y) {
                int v = stillField(x, y);
                if (x >= 128 && x < 192 && y >= 64 && y < 160) v = 255;
                return v;
            };
            const auto boxB = [&](int x, int y) {
                int v = stillField(x, y);
                if (x >= 136 && x < 200 && y >= 64 && y < 160) v = 255;
                return v;
            };
            double before = 0.0, after = 0.0;
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, boxA, boxB, true);
                before += combScoreOf(f);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    after += combScoreOf(out);
                }
            }
            std::printf("      small moving box on still background: tile share %.3f, comb %.4f -> %.4f (%d of 12 deinterlaced)\n",
                        deinterlace::combShare(*f), before / 12, deint > 0 ? after / deint : 0.0, deint);
            expect("synth: small moving object is seen (tile share above the gate)",
                   deinterlace::combShare(*f) > deinterlace::kGateHigh, true);
            expect("synth: small moving object deinterlaced", deint >= 9, true);
            expect("synth: small moving object comb clearly reduced",
                   deint > 0 && after / deint < before / 12 * 0.5, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (n) The work frame is reused, and av_frame_copy_props APPENDS side data and keeps metadata
        //     keys the source lacks: without clearing them first, a decoder that tags every picture
        //     (MPEG-2 pan-scan, TV captions / timecode) piles the entries up for the whole playback,
        //     and readers get the first, stale entry.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                // A freshly decoded picture: no leftovers, then this picture's own tags.
                while (f->nb_side_data > 0) av_frame_remove_side_data(f, f->side_data[0]->type);
                av_dict_free(&f->metadata);
                AVFrameSideData* sd = av_frame_new_side_data(f, AV_FRAME_DATA_PANSCAN, 16);
                if (sd != nullptr) std::memset(sd->data, 0x40 + i, 16);
                if (i % 2 == 0) av_dict_set(&f->metadata, "take", std::to_string(i).c_str(), 0);
                fillInterlaced(f, fields.first, fields.second, true);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    expectInt("synth: side data count stays the input's", out->nb_side_data, f->nb_side_data);
                    expectInt("synth: metadata count stays the input's", av_dict_count(out->metadata),
                              av_dict_count(f->metadata));
                    if (out->nb_side_data > 0 && f->nb_side_data > 0) {
                        expect("synth: side data is this picture's, not a stale one",
                               out->side_data[0]->size == f->side_data[0]->size &&
                                   std::memcmp(out->side_data[0]->data, f->side_data[0]->data,
                                               f->side_data[0]->size) == 0,
                               true);
                    }
                    const AVDictionaryEntry* e = av_dict_get(out->metadata, "take", nullptr, 0);
                    const AVDictionaryEntry* fe = av_dict_get(f->metadata, "take", nullptr, 0);
                    expect("synth: metadata is this picture's",
                           (e == nullptr) == (fe == nullptr) &&
                               (e == nullptr || std::strcmp(e->value, fe->value) == 0),
                           true);
                }
            }
            expect("synth: side data picture deinterlaced", deint >= 9, true);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (o) absorb() feeds the comb memory without the deinterlacing work (the seek / resume
        //     preroll path, and the frame-step / scrub decode-ahead): the gate decides on the
        //     absorbed pictures, absorb itself never deinterlaces, its answer says whether the
        //     picture is shown deinterlaced, and deinterlaceNow() works a kept raw picture without
        //     feeding the memory again.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto fields = movingFields(6);
            bool answer = false;
            for (int i = 0; i < 5; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                answer = d.absorb(f);
            }
            expectInt("synth: absorb never deinterlaces", static_cast<long long>(d.stats().deinterlaced), 0);
            expect("synth: absorb opens the gate", d.stats().active, true);
            expect("synth: absorb answers yes for a combed picture", answer, true);
            fillInterlaced(f, fields.first, fields.second, true);
            expect("synth: first shown picture after absorb is deinterlaced at once", d.process(f, work) != f, true);
            expectInt("synth: absorb counted the pictures", static_cast<long long>(d.stats().seen), 6);
            for (int i = 0; i < deinterlace::kGateLowFrames; ++i) {
                fillInterlaced(f, stillField, stillField, true);
                answer = d.absorb(f);
            }
            expect("synth: absorbed still pictures close the gate", !d.stats().active, true);
            expect("synth: absorb answers no for a still picture", answer, false);
            expectInt("synth: absorb still never deinterlaces", static_cast<long long>(d.stats().deinterlaced), 1);
            // deinterlaceNow (the frame-step / scrub show path): works the kept raw picture without
            // feeding the comb memory again, whatever the gate's current state.
            const long long seenBefore = static_cast<long long>(d.stats().seen);
            fillInterlaced(f, fields.first, fields.second, true);
            expect("synth: deinterlaceNow deinterlaces the kept raw picture", d.deinterlaceNow(f, work) != f, true);
            expectInt("synth: deinterlaceNow does not feed the memory", static_cast<long long>(d.stats().seen), seenBefore);
            expectInt("synth: deinterlaceNow counted the work", static_cast<long long>(d.stats().deinterlaced), 2);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (p) A low-contrast comb: the moving edge's luma step (40) stays under the high sample bar,
        //     so no single sample ever reaches it - the block counts because the comb zone covers
        //     several neighbouring samples over the low bar. The same bars with both fields equal
        //     (progressive content, wrongly marked) must still never be deinterlaced.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            const auto lowFields = [](int shift) {
                return std::pair{[=](int x, int) {
                                     for (int k = 0; k < 4; ++k) {
                                         const int x0 = 40 + k * 64;
                                         if (x >= x0 && x < x0 + 24) return 190;
                                     }
                                     return 150;
                                 },
                                 [=](int x, int) {
                                     for (int k = 0; k < 4; ++k) {
                                         const int x0 = 40 + k * 64 + shift;
                                         if (x >= x0 && x < x0 + 24) return 190;
                                     }
                                     return 150;
                                 }};
            };
            const auto fields = lowFields(8);
            double before = 0.0, after = 0.0;
            int deint = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.first, fields.second, true);
                before += combScoreOf(f);
                const AVFrame* out = d.process(f, work);
                if (out != f) {
                    ++deint;
                    after += combScoreOf(out);
                }
            }
            std::printf("      low-contrast comb (step 40): tile share %.3f, comb %.4f -> %.4f (%d of 12 deinterlaced)\n",
                        deinterlace::combShare(*f), before / 12, deint > 0 ? after / deint : 0.0, deint);
            expect("synth: low-contrast comb is seen (tile share above the gate)",
                   deinterlace::combShare(*f) > deinterlace::kGateHigh, true);
            expect("synth: low-contrast comb deinterlaced", deint >= 9, true);
            expect("synth: low-contrast comb clearly reduced",
                   deint > 0 && after / deint < before / 12 * 0.5, true);
            Deinterlacer d2;
            int deint2 = 0;
            for (int i = 0; i < 12; ++i) {
                fillInterlaced(f, fields.first, fields.first, true);
                if (d2.process(f, work) != f) ++deint2;
            }
            expectInt("synth: low-contrast progressive marked never deinterlaced", deint2, 0);
            av_frame_free(&f);
            av_frame_free(&work);
        }
        // (q) Thin still lines (the bars of "=" or "e" in a subtitle or a logo) look like a comb to a test
        //     of one picture; since they did not change from the picture before, they stay. A frozen or
        //     repeated picture (also with coding noise) keeps being deinterlaced.
        {
            Deinterlacer d;
            AVFrame* f = makeFrame(W, H, AV_PIX_FMT_YUV420P, true, true);
            AVFrame* work = av_frame_alloc();
            // A bar moving 6 samples per field over the left part; two one-row lines on filled rows.
            const auto field = [](int t, int noise) {
                return [=](int x, int y) {
                    const int n = noise != 0 ? (x * 7 + y * 13 + noise) % 5 - 2 : 0;
                    if (x >= 200 && x < 300 && (y == 101 || y == 103)) return 220 + n;
                    return (x >= 10 + 6 * t && x < 50 + 6 * t ? 200 : 60) + n;
                };
            };
            const auto linesKept = [&](const AVFrame* out) {
                for (const int y : {101, 103}) {
                    const uint8_t* a = f->data[0] + static_cast<ptrdiff_t>(y) * f->linesize[0];
                    const uint8_t* b = out->data[0] + static_cast<ptrdiff_t>(y) * out->linesize[0];
                    if (std::memcmp(a + 200, b + 200, 100) != 0) return false;
                }
                return true;
            };
            int kept = 0, clean = 0;
            for (int i = 0; i < 10; ++i) {
                fillInterlaced(f, field(2 * i, 0), field(2 * i + 1, 0), true);
                const AVFrame* out = d.process(f, work);
                if (i > 0 && linesKept(out)) ++kept;
                if (i > 0 && out != f && combScoreOf(out) < combScoreOf(f) * 0.35) ++clean;
            }
            expectInt("synth: still thin lines stay while something moves", kept, 9);
            expectInt("synth: ...and the moving bar is clean", clean, 9);
            for (const bool noisy : {false, true}) {
                int frozen = 0;
                for (int i = 0; i < 6; ++i) {
                    const int noise = noisy ? i + 1 : 0;
                    fillInterlaced(f, field(18, noise), field(19, noise), true);
                    const AVFrame* out = d.process(f, work);
                    if (out != f && combScoreOf(out) < combScoreOf(f) * 0.35) ++frozen;
                }
                expectInt(noisy ? "synth: a frozen picture with coding noise stays clean"
                                : "synth: a repeated picture stays clean",
                          frozen, 6);
            }
            // The same pictures, decoded ahead and shown later (frame steps): absorb() hands out the
            // picture to compare with.
            Deinterlacer later;
            AVFrame* before = av_frame_alloc();
            bool answer = false;
            for (int i = 0; i < 5; ++i) {
                fillInterlaced(f, field(2 * i, 0), field(2 * i + 1, 0), true);
                answer = later.absorb(f, before);
            }
            expect("synth: absorb hands out the picture before", answer && before->data[0] != nullptr, true);
            expect("synth: ...which keeps the thin lines", linesKept(later.deinterlaceNow(f, work, before)), true);
            later.jump();
            expect("synth: after a jump there is no picture before", later.absorb(f, before) && before->data[0] == nullptr,
                   true);
            av_frame_free(&before);
            av_frame_free(&f);
            av_frame_free(&work);
        }
    }

    // ---- real material ----------------------------------------------------------------------------------
    if (argc > 2 && std::strcmp(argv[1], "--blocks") == 0) {
        return blockProbe(argv[2], argc > 3 ? std::atoi(argv[3]) : 6);
    }
    if (argc > 2 && std::strcmp(argv[1], "--benchfile") == 0) {
        return benchFile(argv[2]);
    }
    if (argc > 2 && std::strcmp(argv[1], "--sps") == 0) {
        return spsProbe(argv[2]);
    }
    if (argc > 1 && std::strcmp(argv[1], "--bench") != 0) {
        const std::string dir = argv[1];
        const std::string dump = argc > 2 ? argv[2] : "";
        const auto file = [&](const char* name) { return dir + "/" + name; };
        std::printf("-- real material in %s\n", dir.c_str());

        // Real interlaced: combs before, clean after, kept rows verbatim.
        for (const char* name : {"h264_1080i50_tff.mp4", "h264_1080i50_bff.mp4", "h264_1080i50_tff.ts",
                                 "h264_1080i50_tff.h264", "h264_1080i50_10bit.mp4", "h264_256x144i.mp4", "h264_384x216i.mp4",
                                 "mpeg2_576i50_tff.mpg", "mpeg2_480i60_bff.mpg", "dv_pal_576i50.dv",
                                 "dv_ntsc_480i60.dv"}) {
            const FileReport rep = runFile(file(name), 40, dump);
            char what[128];
            std::snprintf(what, sizeof(what), "file: %s decodes", name);
            expect(what, rep.frames > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is marked interlaced", name);
            expect(what, rep.marked > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is deinterlaced", name);
            expect(what, rep.deinterlaced > rep.marked / 2, true);
            std::snprintf(what, sizeof(what), "file: %s comb clearly reduced", name);
            expect(what, rep.deinterlaced > 0 && rep.sumOut / rep.marked < rep.sumIn / rep.marked * 0.5, true);
        }
        // Progressive film wrongly marked interlaced: passed through bit for bit. Read 60 pictures -
        // past the stretches where fast intra-frame motion makes the decoder's own field
        // reconstruction alias (the check must stay under the gate's bar there too).
        for (const char* name : {"prog_marked_mpeg2.mpg", "h264_prog_marked.mp4"}) {
            const FileReport rep = runFile(file(name), 60, dump);
            char what[128];
            std::snprintf(what, sizeof(what), "file: %s decodes", name);
            expect(what, rep.frames > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is marked interlaced", name);
            expect(what, rep.marked > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is never deinterlaced (no comb)", name);
            expectInt(what, rep.deinterlaced, 0);
        }
        // Progressive control: nothing marked, nothing touched.
        for (const char* name : {"prog_h264.mp4", "prog_1080p50.mp4"}) {
            const FileReport rep = runFile(file(name), 40, dump);
            char what[128];
            std::snprintf(what, sizeof(what), "file: %s decodes", name);
            expect(what, rep.frames > 10, true);
            std::snprintf(what, sizeof(what), "file: %s has no marked pictures", name);
            expectInt(what, rep.marked, 0);
            std::snprintf(what, sizeof(what), "file: %s is never deinterlaced", name);
            expectInt(what, rep.deinterlaced, 0);
        }
        // The hard cases the check is calibrated on. A slow pan of sharp content (the comb is only as
        // wide as the motion between the fields - a coarse column sampling misses it) and a small
        // moving object on a still background (the comb covers a few tiles only - a frame mean
        // dilutes it away): both deinterlaced, comb clearly reduced.
        for (const char* name : {"h264_pan100_testsrc2.mp4", "h264_bar60x300_s200.mp4"}) {
            const FileReport rep = runFile(file(name), 40, dump);
            char what[128];
            std::snprintf(what, sizeof(what), "file: %s decodes", name);
            expect(what, rep.frames > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is marked interlaced", name);
            expect(what, rep.marked > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is deinterlaced", name);
            expect(what, rep.deinterlaced > rep.marked / 2, true);
            std::snprintf(what, sizeof(what), "file: %s comb clearly reduced", name);
            expect(what, rep.deinterlaced > 0 && rep.sumOut / rep.marked < rep.sumIn / rep.marked * 0.5, true);
        }
        // Low-contrast interlaced (night scenes, dim camcorder footage): the comb's luma step stays
        // under the high sample bar, so no single sample reaches it - the check must still see the
        // comb (the zone covers several neighbouring samples over the low bar) and deinterlace.
        for (const char* name : {"h264_box40_s600.mp4", "h264_pan600_q25.mp4"}) {
            const FileReport rep = runFile(file(name), 40, dump);
            char what[128];
            std::snprintf(what, sizeof(what), "file: %s decodes", name);
            expect(what, rep.frames > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is marked interlaced", name);
            expect(what, rep.marked > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is deinterlaced", name);
            expect(what, rep.deinterlaced > rep.marked / 2, true);
            std::snprintf(what, sizeof(what), "file: %s comb clearly reduced", name);
            expect(what, rep.deinterlaced > 0 && rep.sumOut / rep.marked < rep.sumIn / rep.marked * 0.5, true);
            std::snprintf(what, sizeof(what), "file: %s: the check sees the comb", name);
            expect(what, rep.maxGate > deinterlace::kGateHigh, true);
        }
        // The same low contrast as a progressive picture wrongly marked, and heavy full-contrast
        // noise wrongly marked: the low rule must not read either of them as comb lines.
        for (const char* name : {"h264_progmark_q25.mp4", "mpeg2_noise48_marked.mpg"}) {
            const FileReport rep = runFile(file(name), 60, dump);
            char what[128];
            std::snprintf(what, sizeof(what), "file: %s decodes", name);
            expect(what, rep.frames > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is marked interlaced", name);
            expect(what, rep.marked > 10, true);
            std::snprintf(what, sizeof(what), "file: %s is never deinterlaced (no comb)", name);
            expectInt(what, rep.deinterlaced, 0);
        }
        // The same slow-motion case on soft natural content (100 px/s, 2 px per field): the check
        // must see the comb (its own score above the gate's bar) and deinterlace - the comb
        // reduction is only partial here by design, because still samples stay woven and on soft
        // content at this speed most samples score below the still threshold.
        {
            const FileReport rep = runFile(file("h264_pan100_mandel.mp4"), 40, dump);
            expect("file: slow natural pan decodes", rep.frames > 10, true);
            expect("file: slow natural pan is marked interlaced", rep.marked > 10, true);
            expect("file: slow natural pan is deinterlaced", rep.deinterlaced > rep.marked / 2, true);
            expect("file: slow natural pan: the check sees the comb", rep.maxGate > deinterlace::kGateHigh, true);
            expect("file: slow natural pan: comb reduced", rep.deinterlaced > 0 && rep.sumOut < rep.sumIn, true);
        }
        // Heavy grain on a progressive picture wrongly marked interlaced: diffuse noise must not read
        // as comb lines. Read past the single-picture score spikes grain produces (they stay single:
        // the gate wants a run of pictures, so playback never deinterlaces this file).
        {
            const FileReport rep = runFile(file("mpeg2_grain16_marked.mpg"), 60, dump);
            expect("file: grain decodes", rep.frames > 10, true);
            expect("file: grain is marked interlaced", rep.marked > 10, true);
            expectInt("file: grain is never deinterlaced (no comb)", rep.deinterlaced, 0);
        }

        // A change in mid-file: 4 s interlaced, then 4 s progressive in one transport stream (the sequence
        // parameters change mid-file). The first part is deinterlaced, the second passes through.
        {
            const FileReport rep = runFile(file("h264_midchange.ts"), 220, dump);
            expect("file: midchange decodes past the change", rep.frames > 150, true);
            expect("file: midchange first part is marked", rep.marked >= 90, true);
            expect("file: midchange second part is not marked", rep.marked < rep.frames, true);
            expect("file: midchange first part is deinterlaced", rep.deinterlaced >= 80, true);
            expect("file: midchange never deinterlaces an unmarked picture", rep.deinterlaced <= rep.marked, true);
        }

        // Through the MediaEngine, as a screen sees it.
        std::printf("-- through the MediaEngine\n");
        engineCheck(file("h264_1080i50_tff.mp4"), true);
        engineCheck(file("h264_1080i50_tff.ts"), true);
        engineCheck(file("h264_1080i50_tff.h264"), true);  // raw stream: the packet-scan path, no timestamps
        engineCheck(file("h264_midchange.ts"), true);
        engineCheck(file("mpeg2_576i50_tff.mpg"), false);
        engineCheck(file("prog_h264.mp4"), false);
        pausedSeekCheck(file("h264_still_then_moving.mp4"));
        thinLinesCheck(file("h264_384x216i_lines.mp4"));

        // The other screens that show such a video: the timeline hover preview and the thumbnail card
        // (the small file is their own size, so no scaling blurs the comb lines away).
        std::printf("-- the other screens\n");
        scrubCheck(file("h264_256x144i.mp4"));
        thumbCheck(file("h264_384x216i.mp4"));
        frameStepCheck(file("h264_256x144i.mp4"));
        scrubJumpCheck(file("h264_still_then_moving.mp4"));
    }
#endif  // PIXELVR_HAVE_MEDIA

    std::printf("%d checks, %d failed\n", checks, failures);
    std::printf(failures == 0 ? "ALL OK\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
