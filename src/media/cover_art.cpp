#include "media/cover_art.hpp"

#include "media/media_engine.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace pixelvr {

bool isAttachedPicture(const AVFormatContext* fmt, int streamIndex) {
    if (!fmt || streamIndex < 0 || streamIndex >= static_cast<int>(fmt->nb_streams)) return false;
    return (fmt->streams[streamIndex]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
}

int findVideoStream(AVFormatContext* fmt) {
    if (!fmt) return -1;
    const int best = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (best >= 0 && !isAttachedPicture(fmt, best)) return best;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !isAttachedPicture(fmt, static_cast<int>(i))) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

namespace {

// Scales RGBA (or any decoded frame) to w x h RGBA.
bool scaleTo(const uint8_t* const src[4], const int srcStride[4], int sw, int sh, AVPixelFormat fmt, int w, int h,
             std::vector<uint8_t>& out) {
    SwsContext* sws = sws_getContext(sw, sh, fmt, w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) return false;
    out.assign(static_cast<size_t>(w) * h * 4, 0);
    uint8_t* dst[4] = {out.data(), nullptr, nullptr, nullptr};
    int dstStride[4] = {w * 4, 0, 0, 0};
    sws_scale(sws, src, srcStride, 0, sh, dst, dstStride);
    sws_freeContext(sws);
    return true;
}

bool scaleRgba(const std::vector<uint8_t>& in, int iw, int ih, int w, int h, std::vector<uint8_t>& out) {
    const uint8_t* src[4] = {in.data(), nullptr, nullptr, nullptr};
    const int stride[4] = {iw * 4, 0, 0, 0};
    return scaleTo(src, stride, iw, ih, AV_PIX_FMT_RGBA, w, h, out);
}

float smooth(float edge0, float edge1, float x) {
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Signed distance to a rotated ellipse-ish note head (approximate).
float noteHead(float px, float py, float cx, float cy, float r) {
    const float c = std::cos(-0.45f), s = std::sin(-0.45f);
    const float dx = px - cx, dy = py - cy;
    const float x = dx * c - dy * s, y = dx * s + dy * c;
    return std::sqrt((x / 1.25f) * (x / 1.25f) + y * y) - r;
}

}  // namespace

bool decodeCoverArt(AVFormatContext* fmt, std::vector<uint8_t>& rgba, int& width, int& height) {
    if (!fmt) return false;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if (!(st->disposition & AV_DISPOSITION_ATTACHED_PIC) || st->attached_pic.size <= 0) continue;
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!dec) continue;
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (!ctx) continue;
        bool ok = false;
        AVFrame* frame = av_frame_alloc();
        if (frame && avcodec_parameters_to_context(ctx, st->codecpar) >= 0 && avcodec_open2(ctx, dec, nullptr) >= 0 &&
            avcodec_send_packet(ctx, &st->attached_pic) == 0) {
            avcodec_send_packet(ctx, nullptr);
            if (avcodec_receive_frame(ctx, frame) == 0 && frame->width > 0 && frame->height > 0) {
                width = std::min(frame->width, 1024);
                height = std::max(1, frame->height * width / frame->width);
                ok = scaleTo(frame->data, frame->linesize, frame->width, frame->height,
                             static_cast<AVPixelFormat>(frame->format), width, height, rgba);
            }
        }
        av_frame_free(&frame);
        avcodec_free_context(&ctx);
        if (ok) return true;
    }
    return false;
}

void readAudioTags(AVFormatContext* fmt, AudioTags& out) {
    if (!fmt) return;
    auto tag = [&](const char* key) -> std::string {
        if (AVDictionaryEntry* e = av_dict_get(fmt->metadata, key, nullptr, 0)) return e->value;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            if (fmt->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
            if (AVDictionaryEntry* e = av_dict_get(fmt->streams[i]->metadata, key, nullptr, 0)) return e->value;
        }
        return {};
    };
    out.title = tag("title");
    out.artist = tag("artist");
    if (out.artist.empty()) out.artist = tag("album_artist");
    out.album = tag("album");
    if (fmt->duration > 0) {
        out.duration = static_cast<double>(fmt->duration) / AV_TIME_BASE;
    } else {
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* st = fmt->streams[i];
            if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && st->duration > 0 && st->time_base.den > 0) {
                out.duration = static_cast<double>(st->duration) * av_q2d(st->time_base);
                break;
            }
        }
    }
    // Library fields. "3/12" (number of total) reads as 3.
    auto number = [](const std::string& s) {
        const long v = std::strtol(s.c_str(), nullptr, 10);
        return v > 0 && v < 100000 ? static_cast<int>(v) : 0;
    };
    auto firstOf = [&](std::initializer_list<const char*> keys) {
        for (const char* key : keys) {
            std::string v = tag(key);
            if (!v.empty()) return v;
        }
        return std::string();
    };
    out.albumArtist = firstOf({"album_artist", "album artist", "albumartist"});
    out.track = number(firstOf({"track", "tracknumber"}));
    out.disc = number(firstOf({"disc", "discnumber"}));
    out.compilation = number(tag("compilation")) != 0;
    // The first four-digit year in the date ("2004", "2004-05-01", "01.05.2004").
    const std::string date = firstOf({"date", "year"});
    out.year = 0;
    for (size_t i = 0; i < date.size() && out.year == 0;) {
        size_t e = i;
        while (e < date.size() && date[e] >= '0' && date[e] <= '9') ++e;
        if ((e - i == 4 || e - i == 8) && date[i] != '0') out.year = number(date.substr(i, 4));  // (or 20040501)
        i = e + 1;
    }
    out.embeddedCover = false;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (isAttachedPicture(fmt, static_cast<int>(i)) && fmt->streams[i]->attached_pic.size > 0) {
            out.embeddedCover = true;
        }
    }
}

bool probeAudioTags(const std::string& path, AudioTags& out) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0 || !fmt) return false;
    // Durations of tag-only headers (MP3 without stream info) need a short look.
    if (fmt->duration <= 0) avformat_find_stream_info(fmt, nullptr);
    readAudioTags(fmt, out);
    avformat_close_input(&fmt);
    return true;
}

AudioProbe probeAudioFile(const std::string& path, AudioTags& out) {
    auto trouble = [](int rc) {  // the system's errors, not the demuxer's (which also uses EINVAL)
        for (const int e : {EIO, ENXIO, ENODEV, ENOMEM, EMFILE, ENFILE, EACCES, EPERM, ENOENT, ENOTDIR, ESTALE, ETIMEDOUT,
                            EREMOTEIO, EINTR, EAGAIN, ENOTCONN, EHOSTDOWN, EHOSTUNREACH, ECONNRESET, ECONNABORTED, ESHUTDOWN,
                            EUCLEAN, ENOMEDIUM, ELOOP}) {
            if (rc == AVERROR(e)) return true;
        }
        return false;
    };
    // Opened here, so that a read error is seen whatever the demuxer makes of it.
    AVIOContext* io = nullptr;
    if (const int rc = avio_open(&io, path.c_str(), AVIO_FLAG_READ); rc < 0) {
        return trouble(rc) ? AudioProbe::ReadError : AudioProbe::NoAudio;
    }
    AVFormatContext* fmt = avformat_alloc_context();
    if (fmt == nullptr) {
        avio_closep(&io);
        return AudioProbe::ReadError;
    }
    fmt->pb = io;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    const int rc = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);  // (frees fmt when it fails)
    bool audio = false;
    if (rc >= 0) {
        auto haveAudio = [&] { return av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) >= 0; };
        if (fmt->duration <= 0 || !haveAudio()) avformat_find_stream_info(fmt, nullptr);
        audio = haveAudio();
        if (audio) readAudioTags(fmt, out);
        avformat_close_input(&fmt);
    }
    const bool failed = trouble(rc) || trouble(io->error);
    avio_closep(&io);
    return failed ? AudioProbe::ReadError : audio ? AudioProbe::Ok : AudioProbe::NoAudio;
}

namespace {
std::mutex gRemoteTagProbeMutex;

struct RemoteTagRead {
    std::unique_ptr<RemoteFile> file;
    std::function<bool()> cancelled;
    std::chrono::steady_clock::time_point deadline;
    int64_t pos = 0;
    bool abortedByCaller = false;

    bool checkCancelled() {
        if (cancelled && cancelled()) {
            abortedByCaller = true;
            return true;
        }
        return std::chrono::steady_clock::now() > deadline;
    }

    static int readCb(void* opaque, uint8_t* buf, int size) {
        auto* r = static_cast<RemoteTagRead*>(opaque);
        if (r->checkCancelled()) return AVERROR_EXIT;
        const int got = r->file->read(buf, size);
        if (got < 0) {
            r->checkCancelled();
            return AVERROR(EIO);
        }
        if (got == 0) return AVERROR_EOF;
        r->pos += got;
        return got;
    }

    static int64_t seekCb(void* opaque, int64_t offset, int whence) {
        auto* r = static_cast<RemoteTagRead*>(opaque);
        const int64_t sz = r->file->size();
        if ((whence & ~AVSEEK_FORCE) == AVSEEK_SIZE) return sz;
        const int w = whence & ~AVSEEK_FORCE;
        const int64_t target = w == SEEK_SET ? offset : (w == SEEK_CUR ? r->pos + offset
                                                                       : (w == SEEK_END && sz >= 0 ? sz + offset : -1));
        if (target < 0 || r->checkCancelled()) return -1;
        if (target == r->pos) return target;
        if (!r->file->seek(target)) return -1;
        r->pos = target;
        return target;
    }

    static int interruptCb(void* opaque) {
        return static_cast<RemoteTagRead*>(opaque)->checkCancelled() ? 1 : 0;
    }
};
}  // namespace

namespace {
// Opens a share URI with small reads (serialized with every other remote probe) and hands the opened
// format context to `use`; false when it could not be opened or `use` said no. `*interrupted`: the caller's
// `cancelled` stopped it (worth trying again later), not a failure of the file.
bool withRemoteFormat(const std::string& uri, const std::function<bool()>& cancelled, bool* interrupted,
                      const std::function<bool(AVFormatContext*, RemoteTagRead&)>& use) {
    if (interrupted) *interrupted = false;
    if (!isRemotePath(uri)) return false;

    std::lock_guard<std::mutex> probeLock(gRemoteTagProbeMutex);
    if (SmbCredentialsManager::instance().loginBlocked(uri)) return false;

    RemoteTagRead reader;
    reader.cancelled = cancelled;
    reader.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (reader.checkCancelled()) {
        if (interrupted) *interrupted = reader.abortedByCaller;
        return false;
    }

    std::string err;
    reader.file = openRemoteMedia(uri, err, /*smallReads=*/true, [&reader] { return reader.checkCancelled(); });
    if (!reader.file) {
        if (interrupted) *interrupted = reader.abortedByCaller;
        return false;
    }

    constexpr int kBuf = 32 << 10;
    auto* buffer = static_cast<unsigned char*>(av_malloc(kBuf));
    AVIOContext* avio = buffer ? avio_alloc_context(buffer, kBuf, 0, &reader, &RemoteTagRead::readCb, nullptr,
                                                    &RemoteTagRead::seekCb)
                               : nullptr;
    if (!avio) {
        av_free(buffer);
        return false;
    }
    AVFormatContext* fmt = avformat_alloc_context();
    if (!fmt) {
        av_freep(&avio->buffer);
        avio_context_free(&avio);
        return false;
    }
    fmt->pb = avio;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    fmt->probesize = 256 * 1024;
    fmt->max_analyze_duration = 1 * AV_TIME_BASE;
    fmt->interrupt_callback.callback = &RemoteTagRead::interruptCb;
    fmt->interrupt_callback.opaque = &reader;

    // Never pass the share URI into FFmpeg so av_log cannot print server/file names.
    if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0 || !fmt) {
        av_freep(&avio->buffer);
        avio_context_free(&avio);
        if (interrupted) *interrupted = reader.abortedByCaller;
        return false;
    }
    const bool ok = use(fmt, reader);
    avformat_close_input(&fmt);
    av_freep(&avio->buffer);
    avio_context_free(&avio);
    if (!ok && interrupted) *interrupted = reader.abortedByCaller;
    return ok;
}
}  // namespace

bool probeRemoteAudioTags(const std::string& uri, AudioTags& out, const std::function<bool()>& cancelled,
                          bool* interrupted) {
    return withRemoteFormat(uri, cancelled, interrupted, [&out](AVFormatContext* fmt, RemoteTagRead& reader) {
        if (fmt->duration <= 0) avformat_find_stream_info(fmt, nullptr);
        const bool haveAudio = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) >= 0;
        const bool ok = haveAudio && !reader.checkCancelled();
        if (ok) readAudioTags(fmt, out);
        return ok;
    });
}

bool probeTrackCoverArt(const std::string& path, std::vector<uint8_t>& rgba, int& width, int& height,
                        const std::function<bool()>& cancelled, bool* interrupted) {
    if (interrupted) *interrupted = false;
    if (path.empty()) return false;
    if (path[0] == '/') {
        AVFormatContext* fmt = nullptr;
        if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0 || !fmt) return false;
        const bool ok = decodeCoverArt(fmt, rgba, width, height);
        avformat_close_input(&fmt);
        return ok;
    }
    // (The attached picture is read with the header: no stream info, no audio packets.)
    return withRemoteFormat(path, cancelled, interrupted, [&](AVFormatContext* fmt, RemoteTagRead& reader) {
        return !reader.checkCancelled() && decodeCoverArt(fmt, rgba, width, height);
    });
}

namespace {

std::string lowerAscii(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string formatSampleRate(int rate) {
    if (rate <= 0) return {};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", rate / 1000.0);
    std::string s = buf;
    while (s.size() > 1 && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s + " kHz";
}

std::string channelName(int channels) {
    switch (channels) {
        case 1: return "Mono";
        case 2: return "Stereo";
        case 3: return "2.1";
        case 4: return "4.0";
        case 5: return "5.0";
        case 6: return "5.1";
        case 7: return "6.1";
        case 8: return "7.1";
        default: return channels > 0 ? std::to_string(channels) + " ch" : std::string();
    }
}

std::string codecDisplayName(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_FLAC: return "FLAC";
        case AV_CODEC_ID_MP3: return "MP3";
        case AV_CODEC_ID_MP2: return "MP2";
        case AV_CODEC_ID_AAC: return "AAC";
        case AV_CODEC_ID_ALAC: return "ALAC";
        case AV_CODEC_ID_VORBIS: return "Vorbis";
        case AV_CODEC_ID_OPUS: return "Opus";
        case AV_CODEC_ID_WMAV1:
        case AV_CODEC_ID_WMAV2:
        case AV_CODEC_ID_WMAPRO:
        case AV_CODEC_ID_WMALOSSLESS: return "WMA";
        case AV_CODEC_ID_AC3: return "AC-3";
        case AV_CODEC_ID_EAC3: return "E-AC-3";
        case AV_CODEC_ID_DTS: return "DTS";
        case AV_CODEC_ID_TRUEHD: return "TrueHD";
        case AV_CODEC_ID_MLP: return "MLP";
        case AV_CODEC_ID_WAVPACK: return "WavPack";
        case AV_CODEC_ID_APE: return "APE";
        case AV_CODEC_ID_MUSEPACK7:
        case AV_CODEC_ID_MUSEPACK8: return "MPC";
        case AV_CODEC_ID_TTA: return "TTA";
        case AV_CODEC_ID_TAK: return "TAK";
        case AV_CODEC_ID_SHORTEN: return "Shorten";
        default: break;
    }
    std::string s = avcodec_get_name(id);
    if (s.rfind("pcm_", 0) == 0) return "PCM";
    if (s.rfind("adpcm_", 0) == 0) return "ADPCM";
    if (!s.empty()) s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}

}  // namespace

std::string formatAudioStreamLine(const AudioStreamFormat& f) {
    std::string out = f.codec;
    auto add = [&](const std::string& part) {
        if (part.empty()) return;
        if (!out.empty()) out += " \xB7 ";
        out += part;
    };
    if (f.lossless) {
        // Lossless: bit depth / sample rate say more than the bitrate.
        std::string detail;
        if (f.bitsPerSample > 0) detail = std::to_string(f.bitsPerSample) + "-bit";
        if (f.sampleRate > 0) {
            if (!detail.empty()) detail += " / ";
            detail += formatSampleRate(f.sampleRate);
        }
        add(detail);
    } else if (f.bitRate > 0) {
        add(std::to_string((f.bitRate + 500) / 1000) + " kbps");
    } else if (f.sampleRate > 0) {
        add(formatSampleRate(f.sampleRate));
    }
    add(channelName(f.channels));
    return out;
}

AudioStreamFormat audioStreamFormatFromCodecpar(const AVCodecParameters* par) {
    AudioStreamFormat f;
    if (!par || par->codec_type != AVMEDIA_TYPE_AUDIO) return f;
    f.codec = codecDisplayName(par->codec_id);
    if (const AVCodecDescriptor* desc = avcodec_descriptor_get(par->codec_id)) {
        // Lossless only when the codec cannot be lossy: DTS and WavPack carry both flags (a lossy
        // DTS core, a lossy / hybrid WavPack), and those show their bitrate.
        f.lossless = (desc->props & AV_CODEC_PROP_LOSSLESS) != 0 && (desc->props & AV_CODEC_PROP_LOSSY) == 0;
    }
    f.sampleRate = par->sample_rate > 0 ? par->sample_rate : 0;
    f.channels = par->ch_layout.nb_channels > 0 ? par->ch_layout.nb_channels : 0;
    std::string name = avcodec_get_name(par->codec_id);
    const bool pcm = name.rfind("pcm_", 0) == 0;
    if (par->bits_per_raw_sample > 0) f.bitsPerSample = par->bits_per_raw_sample;
    else if (pcm && par->bits_per_coded_sample > 0) f.bitsPerSample = par->bits_per_coded_sample;
    f.bitRate = par->bit_rate > 0 ? par->bit_rate : 0;
    return f;
}

bool readEmbeddedLyrics(AVFormatContext* fmt, std::string& out) {
    out.clear();
    if (!fmt) return false;
    auto keyMatch = [](const char* key) {
        const std::string k = lowerAscii(key ? key : "");
        if (k == "lyrics" || k == "unsyncedlyrics" || k == "unsynced_lyrics" || k == "unsynced lyrics") {
            return true;
        }
        return k.rfind("lyrics-", 0) == 0;  // ID3 USLT: "lyrics-<lang>"
    };
    const AVDictionaryEntry* e = nullptr;
    while ((e = av_dict_iterate(fmt->metadata, e)) != nullptr) {
        if (keyMatch(e->key) && e->value && *e->value) {
            out = e->value;
            return true;
        }
    }
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        e = nullptr;
        while ((e = av_dict_iterate(fmt->streams[i]->metadata, e)) != nullptr) {
            if (keyMatch(e->key) && e->value && *e->value) {
                out = e->value;
                return true;
            }
        }
    }
    return false;
}

bool decodeImageFile(const std::string& path, std::vector<uint8_t>& rgba, int& width, int& height,
                     const std::function<bool()>& cancelled) {
    rgba.clear();
    width = height = 0;
    if (path.empty()) return false;

    AVFormatContext* fmt = nullptr;
    AVIOContext* avio = nullptr;
    RemoteTagRead reader;  // remote reads only (below)
    std::unique_ptr<netplay::Waiting> netWait;  // remote: our reads count as network activity
    if (isRemotePath(path)) {
        if (SmbCredentialsManager::instance().loginBlocked(path)) return false;
        reader.cancelled = cancelled;
        reader.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        if (reader.checkCancelled()) return false;
        std::string err;
        reader.file = openRemoteMedia(path, err, /*smallReads=*/true,
                                      [&reader] { return reader.checkCancelled(); });
        if (!reader.file) return false;
        netWait = std::make_unique<netplay::Waiting>();  // other background work yields meanwhile
        constexpr int kBuf = 32 << 10;
        auto* buffer = static_cast<unsigned char*>(av_malloc(kBuf));
        avio = buffer ? avio_alloc_context(buffer, kBuf, 0, &reader, &RemoteTagRead::readCb, nullptr,
                                           &RemoteTagRead::seekCb)
                      : nullptr;
        if (!avio) {
            av_free(buffer);
            return false;
        }
        fmt = avformat_alloc_context();
        if (!fmt) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
            return false;
        }
        fmt->pb = avio;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        fmt->probesize = 256 * 1024;
        fmt->max_analyze_duration = 1 * AV_TIME_BASE;
        fmt->interrupt_callback.callback = &RemoteTagRead::interruptCb;
        fmt->interrupt_callback.opaque = &reader;
        // Never pass the share URI into FFmpeg so av_log cannot print server/file names.
        if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0 || !fmt) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
            return false;
        }
    } else {
        if (path[0] != '/') return false;
        // Regular files only: open(2) on a FIFO (or a link to one) named cover.jpg would block the
        // open worker until a writer appears, and nothing can cancel it.
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) return false;
        if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0 || !fmt) return false;
    }

    bool ok = false;
    const int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (si >= 0) {
        AVStream* st = fmt->streams[si];
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        AVCodecContext* ctx = dec ? avcodec_alloc_context3(dec) : nullptr;
        AVFrame* frame = av_frame_alloc();
        AVPacket* pkt = av_packet_alloc();
        if (ctx && frame && pkt && avcodec_parameters_to_context(ctx, st->codecpar) >= 0 &&
            avcodec_open2(ctx, dec, nullptr) >= 0) {
            auto decodeOne = [&](const AVPacket* p) {
                if (avcodec_send_packet(ctx, p) < 0) return false;
                return avcodec_receive_frame(ctx, frame) == 0 && frame->width > 0 && frame->height > 0;
            };
            if (st->attached_pic.size > 0) {
                ok = decodeOne(&st->attached_pic);
            }
            while (!ok && av_read_frame(fmt, pkt) >= 0) {
                if (pkt->stream_index == si) ok = decodeOne(pkt);
                av_packet_unref(pkt);
            }
            if (ok) {
                width = std::min(frame->width, 1024);
                height = std::max(1, frame->height * width / frame->width);
                ok = scaleTo(frame->data, frame->linesize, frame->width, frame->height,
                             static_cast<AVPixelFormat>(frame->format), width, height, rgba);
            }
        }
        av_packet_free(&pkt);
        av_frame_free(&frame);
        avcodec_free_context(&ctx);
    }
    avformat_close_input(&fmt);
    if (avio) {
        av_freep(&avio->buffer);
        avio_context_free(&avio);
    }
    return ok;
}

void composeAudioCard(const std::vector<uint8_t>& cover, int coverW, int coverH, int w, int h,
                      std::vector<uint8_t>& out, bool musicLayout) {
    out.assign(static_cast<size_t>(w) * h * 4, 255);
    // Music view: a square box in the left column (screen model units -> px).
    const float boxCx = musicLayout ? (music::kCoverCx + 1.6f) / 3.2f * w : 0.5f * w;
    const float boxCy = musicLayout ? (0.9f - music::kCoverCy) / 1.8f * h : 0.5f * h;
    const float boxW = musicLayout ? 2.0f * music::kCoverHalf / 3.2f * w : kAudioCardBoxW * w;
    const float boxH = musicLayout ? 2.0f * music::kCoverHalf / 1.8f * h : kAudioCardBoxH * h;
    if (!cover.empty() && coverW > 0 && coverH > 0) {
        // Background: the cover blurred (tiny, then scaled back up) and darkened.
        std::vector<uint8_t> tiny, bg;
        if (scaleRgba(cover, coverW, coverH, 24, 14, tiny) && scaleRgba(tiny, 24, 14, w, h, bg)) {
            for (size_t i = 0; i < bg.size(); i += 4) {
                for (int c = 0; c < 3; ++c) out[i + c] = static_cast<uint8_t>(bg[i + c] * 0.42f);
            }
        }
        if (musicLayout) return;  // (R5: the music view draws the cover as its own image)
        // Foreground: the cover itself, as large as fits its box.
        const float fit = std::min(boxH / coverH, boxW / coverW);
        const int fw = std::max(1, static_cast<int>(coverW * fit));
        const int fh = std::max(1, static_cast<int>(coverH * fit));
        std::vector<uint8_t> fg;
        if (scaleRgba(cover, coverW, coverH, fw, fh, fg)) {
            const int x0 = static_cast<int>(boxCx) - fw / 2, y0 = static_cast<int>(boxCy) - fh / 2;
            // Soft shadow under the cover.
            const int sh = std::max(4, h / 60);
            for (int y = std::max(0, y0 - sh); y < std::min(h, y0 + fh + 2 * sh); ++y) {
                for (int x = std::max(0, x0 - sh); x < std::min(w, x0 + fw + sh); ++x) {
                    const float dx = std::max({static_cast<float>(x0 - x), 0.0f, static_cast<float>(x - (x0 + fw - 1))});
                    const float dy = std::max({static_cast<float>(y0 + sh / 2 - y), 0.0f,
                                               static_cast<float>(y - (y0 + fh - 1 + sh / 2))});
                    const float k = 1.0f - 0.55f * (1.0f - smooth(0.0f, static_cast<float>(sh), std::sqrt(dx * dx + dy * dy)));
                    uint8_t* p = &out[(static_cast<size_t>(y) * w + x) * 4];
                    for (int c = 0; c < 3; ++c) p[c] = static_cast<uint8_t>(p[c] * k);
                }
            }
            for (int y = 0; y < fh; ++y) {
                std::copy_n(&fg[static_cast<size_t>(y) * fw * 4], static_cast<size_t>(fw) * 4,
                            &out[(static_cast<size_t>(y0 + y) * w + x0) * 4]);
            }
        }
        return;
    }
    // No cover: a dark gradient with a large beamed music note (a music screen: a neutral dark only).
    const float u = std::min(boxW, boxH) / 80.0f;  // drawing unit
    const float cx = boxCx, cy = boxCy;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float t = (static_cast<float>(x) / w + static_cast<float>(y) / h) * 0.5f;
            // (A music screen: a neutral dark, the screen's glass and the cover's accent glow go over it;
            // the purple gradient read as a theme of its own: MAXIMIZED_PLAYER_REWORK 3.)
            float r = musicLayout ? 16 + 8 * t : 22 + 30 * t;
            float g = musicLayout ? 18 + 8 * t : 26 + 14 * t;
            float b = musicLayout ? 24 + 10 * t : 48 + 40 * t;
            const float px = x - cx, py = y - cy;
            // Two heads, two stems, a beam (all relative to the centre).
            float d = std::min(noteHead(px, py, -13 * u, 17 * u, 7 * u), noteHead(px, py, 13 * u, 11 * u, 7 * u));
            const float stem1 = std::max(std::abs(px - (-5.5f * u)) - 1.6f * u, std::abs(py - (-3 * u)) - 20 * u);
            const float stem2 = std::max(std::abs(px - 20.5f * u) - 1.6f * u, std::abs(py - (-9 * u)) - 20 * u);
            // Beam: a slanted band from the left stem top to the right one.
            const float beamY = -23 * u + (px + 5.5f * u) * (-6.0f / 26.0f);
            const float beam = std::max(std::abs(py - beamY) - 3.2f * u, std::abs(px - 7.5f * u) - 14.6f * u);
            d = std::min({d, stem1, stem2, beam});
            const float a = musicLayout ? 0.0f : 1.0f - smooth(-0.8f, 0.8f, d);
            r += (225 - r) * a;
            g += (230 - g) * a;
            b += (245 - b) * a;
            uint8_t* p = &out[(static_cast<size_t>(y) * w + x) * 4];
            p[0] = static_cast<uint8_t>(r);
            p[1] = static_cast<uint8_t>(g);
            p[2] = static_cast<uint8_t>(b);
            p[3] = 255;
        }
    }
}

bool scaleCoverPicture(const std::vector<uint8_t>& cover, int coverW, int coverH, int maxSide,
                       std::vector<uint8_t>& out, int& w, int& h) {
    out.clear();
    w = h = 0;
    if (cover.empty() || coverW <= 0 || coverH <= 0 || maxSide <= 0 ||
        cover.size() < static_cast<size_t>(coverW) * coverH * 4) {
        return false;
    }
    const float k = std::min(1.0f, static_cast<float>(maxSide) / static_cast<float>(std::max(coverW, coverH)));
    w = std::max(1, static_cast<int>(std::lround(coverW * k)));
    h = std::max(1, static_cast<int>(std::lround(coverH * k)));
    if (w == coverW && h == coverH) {
        out.assign(cover.begin(), cover.begin() + static_cast<std::ptrdiff_t>(static_cast<size_t>(w) * h * 4));
        return true;
    }
    if (!scaleRgba(cover, coverW, coverH, w, h, out)) {
        out.clear();
        w = h = 0;
        return false;
    }
    return true;
}

}  // namespace pixelvr
