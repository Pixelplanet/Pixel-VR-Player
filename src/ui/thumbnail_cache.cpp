#include "ui/thumbnail_cache.hpp"
#include "media/vault_avio.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#ifdef __linux__
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#ifdef PIXELVR_HAVE_MEDIA
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#include "media/cover_art.hpp"
#include "media/media_engine.hpp"
#include "media/stereo_detect.hpp"
#endif

namespace fs = std::filesystem;

namespace pixelvr {

constexpr int kThumbW = ThumbnailCache::kWidth;
constexpr int kThumbH = ThumbnailCache::kHeight;
// Thumbnails kept in memory (~330 KB each); older ones reload from the disk cache.
constexpr std::size_t kMaxCached = 300;
constexpr std::size_t kThumbBytes = kThumbW * kThumbH * 4;

struct DiskMetaHeader {
    uint32_t magic = 0x5056524D; // 'PVRM'
    int32_t width = 0;
    int32_t height = 0;
    double fps = 0.0;
    double durationSec = 0.0;
};

// .meta files: the header ('PVR2': followed by the format hints), then the
// source file's path. Older files: 'PVRM' header, then the path or nothing.
constexpr uint32_t kMetaMagicV1 = 0x5056524D;  // 'PVRM'
constexpr uint32_t kMetaMagicV2 = 0x32525650;  // 'PVR2'
struct DiskMetaHints {
    int32_t projection = -1;
    int32_t stereo = -1;
};
static void writeMeta(const std::string& metaFile, const ThumbnailCache::MediaMeta& meta, const std::string& sourcePath) {
    const DiskMetaHeader hdr{kMetaMagicV2, meta.width, meta.height, meta.fps, meta.durationSec};
    const DiskMetaHints hints{meta.projectionHint, meta.stereoHint};
    std::ofstream out(metaFile, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(&hints), sizeof(hints));
    out.write(sourcePath.data(), static_cast<std::streamsize>(sourcePath.size()));
}

// Removes thumbnails nobody needs any more: ones whose source file is gone,
// and ones not shown for a long time (unknown source, network shares).
// Local path whose file is known to be gone. Files on removable drives
// (/run/media/<user>/<drive>/...) only count while that drive is mounted.
static bool sourceDeleted(const std::string& path) {
    std::error_code ec;
    if (path.rfind("/run/media/", 0) == 0 || path.rfind("/media/", 0) == 0) {
        const int depth = path.rfind("/run/media/", 0) == 0 ? 4 : 2;  // slashes after the leading one, up to the drive folder
        size_t pos = 0;
        for (int i = 0; i < depth && pos != std::string::npos; ++i) pos = path.find('/', pos + 1);
        if (pos == std::string::npos || !fs::exists(path.substr(0, pos), ec)) return false;
    }
    return !fs::exists(path, ec);
}

static void pruneThumbnails(const std::string& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return;
    using namespace std::chrono_literals;
    const auto now = fs::file_time_type::clock::now();
    constexpr auto kUnknownMaxAge = 30 * 24h;   // no recorded source
    constexpr auto kUnusedMaxAge = 180 * 24h;   // e.g. SMB paths we can't check cheaply
    int removed = 0;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) files.push_back(e.path());
    for (const fs::path& p : files) {
        if (p.extension() == ".dir") {  // which video a network folder's card shows: by age only
            std::error_code te;
            if (now - fs::last_write_time(p, te) > kUnusedMaxAge && !te) {
                fs::remove(p, te);
                ++removed;
            }
            continue;
        }
        if (p.extension() != ".rgba" && p.extension() != ".meta") continue;
        const fs::path rgba = fs::path(p).replace_extension(".rgba");
        const fs::path meta = fs::path(p).replace_extension(".meta");
        if (p.extension() == ".meta" && fs::exists(rgba, ec)) continue;  // handled with its .rgba
        std::error_code te;
        const fs::path stamp = fs::exists(rgba, te) ? rgba : meta;
        const auto age = now - fs::last_write_time(stamp, te);
        std::string source;
        if (fs::file_size(meta, te) > sizeof(DiskMetaHeader)) {
            std::ifstream in(meta, std::ios::binary);
            uint32_t magic = 0;
            in.read(reinterpret_cast<char*>(&magic), sizeof(magic));
            in.seekg(sizeof(DiskMetaHeader) + (magic == kMetaMagicV2 ? sizeof(DiskMetaHints) : 0));
            source.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        bool drop;
        if (!source.empty() && source[0] == '/') drop = sourceDeleted(source) || age > kUnusedMaxAge;
        else if (!source.empty()) drop = age > kUnusedMaxAge;
        else drop = age > kUnknownMaxAge;
        if (drop) {
            fs::remove(rgba, te);
            fs::remove(meta, te);
            ++removed;
        }
    }
    if (removed > 0) PIXELVR_LOG_INFO("Thumbnails: removed %d unused from %s", removed, dir.c_str());
}

// Size and modification time in one number: tells whether a file changed.
static long long fileStamp(const std::string& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    const auto mtime = fs::last_write_time(path, ec).time_since_epoch().count();
    return ec ? -1 : static_cast<long long>(size) * 1000003LL ^ static_cast<long long>(mtime);
}

static uint64_t fnv1a64(const std::string& str) {
    uint64_t hash = 14695981039346656037ULL;
    for (char c : str) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

ThumbnailCache::ThumbnailCache() {
    const char* home = std::getenv("HOME");
    std::string base = (home != nullptr) ? home : "/home/steamos";
    cacheDir_ = base + "/.cache/pixelvr/thumbs";
    std::error_code ec;
    fs::create_directories(cacheDir_, ec);

    worker_ = std::thread([this] { workerLoop(); });
}

ThumbnailCache::~ThumbnailCache() {
    {
        std::lock_guard<std::mutex> lk(mutex_);  // (so a worker between its check and its wait sees it)
        stop_.store(true);
    }
    cv_.notify_all();
    netCv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    if (netWorker_.joinable()) netWorker_.join();
}

void ThumbnailCache::request(const std::string& videoPath, bool highPriority) {
    if (videoPath.empty() || videoPath[0] != '/') return;
    std::lock_guard<std::mutex> lk(mutex_);
    if (cache_.find(videoPath) != cache_.end()) {
        return;
    }
    if (const auto f = failed_.find(videoPath); f != failed_.end()) {
        if (f->second == fileStamp(videoPath)) return;  // unchanged: it would fail again
        failed_.erase(f);  // changed since (e.g. its download finished): try again
    }
    // Background requests only fill in what is unknown: with the in-memory cap,
    // re-loading evicted pixels for every listed file would churn forever.
    // Visible cards ask with high priority and get their pixels back.
    if (!highPriority) {
        if (const auto m = metaCache_.find(videoPath); m != metaCache_.end() && m->second.ready) return;
    }
    if (highPriority) {
        // If already queued, move it to the front so visible items decode immediately
        auto it = std::find(queue_.begin(), queue_.end(), videoPath);
        if (it != queue_.end()) {
            queue_.erase(it);
        }
        queuedPaths_[videoPath] = true;
        queue_.push_front(videoPath);
        cv_.notify_one();
        return;
    }
    if (queuedPaths_.find(videoPath) != queuedPaths_.end()) {
        return;
    }
    queuedPaths_[videoPath] = true;
    queue_.push_back(videoPath);
    cv_.notify_one();
}

void ThumbnailCache::remember(const std::string& path, std::vector<uint8_t>&& rgba) {
    if (cache_.find(path) == cache_.end()) cacheOrder_.push_back(path);
    cache_[path] = std::move(rgba);
    while (cache_.size() > kMaxCached && !cacheOrder_.empty()) {
        cache_.erase(cacheOrder_.front());
        cacheOrder_.pop_front();
    }
}

bool ThumbnailCache::get(const std::string& videoPath, std::vector<uint8_t>& outRgba) {
    if (videoPath.empty()) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = cache_.find(videoPath);
    if (it != cache_.end() && it->second.size() == kThumbBytes) {
        outRgba = it->second;
        return true;
    }
    return false;
}

bool ThumbnailCache::getMeta(const std::string& videoPath, MediaMeta& outMeta) {
    if (videoPath.empty()) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = metaCache_.find(videoPath);
    if (it != metaCache_.end() && it->second.ready) {
        outMeta = it->second;
        return true;
    }
    return false;
}

template <class Pred>
void ThumbnailCache::forgetIf(Pred pred) {
    std::lock_guard<std::mutex> lk(mutex_);
    cacheOrder_.erase(std::remove_if(cacheOrder_.begin(), cacheOrder_.end(), pred), cacheOrder_.end());
    for (auto it = cache_.begin(); it != cache_.end();) it = pred(it->first) ? cache_.erase(it) : std::next(it);
    for (auto it = metaCache_.begin(); it != metaCache_.end();) it = pred(it->first) ? metaCache_.erase(it) : std::next(it);
    for (auto it = queuedPaths_.begin(); it != queuedPaths_.end();) it = pred(it->first) ? queuedPaths_.erase(it) : std::next(it);
    for (auto it = failed_.begin(); it != failed_.end();) it = pred(it->first) ? failed_.erase(it) : std::next(it);
    queue_.erase(std::remove_if(queue_.begin(), queue_.end(), pred), queue_.end());
    for (auto it = netInfo_.begin(); it != netInfo_.end();) it = pred(it->first) ? netInfo_.erase(it) : std::next(it);
    for (auto it = netFailed_.begin(); it != netFailed_.end();) it = pred(it->first) ? netFailed_.erase(it) : std::next(it);
    for (auto it = netQueued_.begin(); it != netQueued_.end();) it = pred(it->first) ? netQueued_.erase(it) : std::next(it);
    for (auto it = netItems_.begin(); it != netItems_.end();) it = pred(it->first) ? netItems_.erase(it) : std::next(it);
    for (auto it = netFolderVideo_.begin(); it != netFolderVideo_.end();) it = pred(it->first) ? netFolderVideo_.erase(it) : std::next(it);
    netQueue_.erase(std::remove_if(netQueue_.begin(), netQueue_.end(), pred), netQueue_.end());
}

void ThumbnailCache::clearPrivateThumbs() {
    forgetIf([](const std::string& p) { return VaultManager::isPrivatePath(p); });
}

void ThumbnailCache::forgetUnder(const std::string& path) {
    if (path.empty()) return;
    forgetIf([&](const std::string& p) {
        return p == path || (p.size() > path.size() && p.compare(0, path.size(), path) == 0 && p[path.size()] == '/');
    });
}

// One network thumbnail being made: the file on the share behind an FFmpeg reader, what it cost, and
// when to give up (stopped, a network video started, the vault locked, too slow).
struct ThumbnailCache::NetRead {
    std::string uri;
    std::string name;  // the file name (the SBS / TB guess looks at it, never at the host or folders)
    std::unique_ptr<RemoteFile> file;
    std::string openErr;
    bool vault = false;
    const std::atomic<bool>* stop = nullptr;
    std::chrono::steady_clock::time_point deadline;
    int64_t pos = 0;
    int seeks = 0;
    // Why it ended early: 1 a network video plays, 2 stopped / vault locked, 3 too slow, 4 read error.
    int why = 0;
#ifdef PIXELVR_HAVE_MEDIA
    AVIOContext* ctx = nullptr;
#endif
    ~NetRead() {
#ifdef PIXELVR_HAVE_MEDIA
        if (ctx) {
            av_freep(&ctx->buffer);
            avio_context_free(&ctx);
        }
#endif
    }
    bool cancelled() {
        if (why == 0) {
            if (stop->load() || (vault && !vaultcrypto::hasKey())) why = 2;
            else if (netplay::busy()) why = 1;
            else if (std::chrono::steady_clock::now() > deadline) why = 3;
        }
        return why != 0;
    }
#ifdef PIXELVR_HAVE_MEDIA
    static int readCb(void* opaque, uint8_t* buf, int size) {
        auto* n = static_cast<NetRead*>(opaque);
        if (n->cancelled()) return AVERROR_EXIT;
        const int got = n->file->read(buf, size);
        if (got < 0) {
            // (A read that failed after the player stopped, a video started or the vault locked meanwhile
            // ended for that reason.)
            if (!n->cancelled()) n->why = 4;
            return AVERROR(EIO);
        }
        if (got == 0) return AVERROR_EOF;
        n->pos += got;
        return got;
    }
    static int64_t seekCb(void* opaque, int64_t offset, int whence) {
        auto* n = static_cast<NetRead*>(opaque);
        const int64_t size = n->file->size();
        if ((whence & ~AVSEEK_FORCE) == AVSEEK_SIZE) return size;
        const int w = whence & ~AVSEEK_FORCE;
        const int64_t target = w == SEEK_SET ? offset : w == SEEK_CUR ? n->pos + offset
                                                      : (w == SEEK_END && size >= 0 ? size + offset : -1);
        if (target < 0 || n->cancelled()) return -1;
        if (target == n->pos) return target;
        if (!n->file->seek(target)) return -1;
        ++n->seeks;
        n->pos = target;
        return target;
    }
    static int interruptCb(void* opaque) { return static_cast<NetRead*>(opaque)->cancelled() ? 1 : 0; }
#endif
};

bool ThumbnailCache::extractThumbnailAndMeta(const std::string& videoPath,
                                             std::vector<uint8_t>& outRgba,
                                             MediaMeta& outMeta,
                                             NetRead* net) {
#ifdef PIXELVR_HAVE_MEDIA
    std::unique_ptr<VaultAvio> vaultIo;  // encrypted vault file: decrypted while reading (outlives fmt)
    AVFormatContext* fmt = nullptr;
    const bool encrypted = !net && vaultcrypto::isEncrypted(videoPath);
    if (net) {
        constexpr int kBuf = 64 << 10;
        auto* buffer = static_cast<unsigned char*>(av_malloc(kBuf));
        net->ctx = buffer ? avio_alloc_context(buffer, kBuf, 0, net, &NetRead::readCb, nullptr, &NetRead::seekCb)
                          : nullptr;
        if (!net->ctx) av_free(buffer);
        fmt = net->ctx ? avformat_alloc_context() : nullptr;
        if (!fmt) return false;
        fmt->pb = net->ctx;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        fmt->interrupt_callback.callback = &NetRead::interruptCb;
        fmt->interrupt_callback.opaque = net;
        // (No address for FFmpeg: its messages must not name the share or the file.)
        if (avformat_open_input(&fmt, nullptr, nullptr, nullptr) < 0) return false;  // (frees fmt)
    } else if (encrypted ? !openVaultFormat(videoPath, fmt, vaultIo)
                         : (avformat_open_input(&fmt, videoPath.c_str(), nullptr, nullptr) < 0 || !fmt)) {
        return false;
    }
    // Over the network: when the container's header already gives the size, frame rate and duration (mp4,
    // most mkv), FFmpeg's probe is skipped: it decodes the first frames, one more keyframe over the network.
    bool probe = true;
    if (net) {
        const int v = findVideoStream(fmt);
        if (v >= 0) {
            const AVStream* s = fmt->streams[v];
            const bool rate = (s->avg_frame_rate.num > 0 && s->avg_frame_rate.den > 0) ||
                              (s->r_frame_rate.num > 0 && s->r_frame_rate.den > 0);
            const bool length = fmt->duration > 0 || (s->duration > 0 && s->time_base.den > 0);
            probe = !(s->codecpar->codec_id != AV_CODEC_ID_NONE && s->codecpar->width > 0 && s->codecpar->height > 0 &&
                      rate && length);
        }
    }
    if (probe && avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    int vIdx = findVideoStream(fmt);  // cover art is not video
    if (vIdx < 0) {
        // Audio file: the same card the player shows (cover art or a note).
        const bool audio = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) >= 0;
        if (audio) {
            if (fmt->duration > 0) outMeta.durationSec = static_cast<double>(fmt->duration) / AV_TIME_BASE;
            outMeta.ready = true;
            std::vector<uint8_t> cover;
            int cw = 0, ch = 0;
            decodeCoverArt(fmt, cover, cw, ch);
            composeAudioCard(cover, cw, ch, kThumbW, kThumbH, outRgba);
        }
        avformat_close_input(&fmt);
        return audio;
    }

    AVStream* st = fmt->streams[vIdx];
    outMeta.width = st->codecpar->width;
    outMeta.height = st->codecpar->height;
    const FormatHint hint = formatFromMetadata(st);
    outMeta.projectionHint = hint.projection;
    outMeta.stereoHint = hint.stereo;
    if (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0) {
        outMeta.fps = av_q2d(st->avg_frame_rate);
    } else if (st->r_frame_rate.den > 0 && st->r_frame_rate.num > 0) {
        outMeta.fps = av_q2d(st->r_frame_rate);
    }
    if (fmt->duration > 0) {
        outMeta.durationSec = static_cast<double>(fmt->duration) / AV_TIME_BASE;
    } else if (st->duration > 0 && st->time_base.den > 0) {
        outMeta.durationSec = static_cast<double>(st->duration) * av_q2d(st->time_base);
    }
    outMeta.ready = true;

    // A software decoder for thumbnail extraction, so we never touch the V4L2 / DRM hardware slots
    // (AV1: dav1d; FFmpeg's own AV1 decoder needs hardware support).
    const AVCodec* dec = softwareDecoderFor(st->codecpar->codec_id);
    if (!dec) {
        avformat_close_input(&fmt);
        return false;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    if (!ctx) {
        avformat_close_input(&fmt);
        return false;
    }
    avcodec_parameters_to_context(ctx, st->codecpar);
    ctx->thread_count = 2;
    ctx->skip_loop_filter = AVDISCARD_ALL;
    if (avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return false;
    }

    // Seek ~10% into the clip (clamped between 3s and 30s) to avoid black intros
    if (outMeta.durationSec > 6.0) {
        double targetSec = std::clamp(outMeta.durationSec * 0.10, 3.0, 30.0);
        int64_t ts = static_cast<int64_t>(targetSec * AV_TIME_BASE);
        av_seek_frame(fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool gotFrame = false;

    auto decodeAttempt = [&]() {
        int packetsRead = 0;
        while (packetsRead < 300 && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vIdx) {
                ++packetsRead;
                if (avcodec_send_packet(ctx, pkt) == 0) {
                    if (avcodec_receive_frame(ctx, frame) == 0) {
                        gotFrame = true;
                        av_packet_unref(pkt);
                        break;
                    }
                }
            }
            av_packet_unref(pkt);
        }
    };

    decodeAttempt();
    if (!gotFrame && outMeta.durationSec > 6.0) {
        // Fallback to start of file if seek landed near EOF
        av_seek_frame(fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
        decodeAttempt();
    }

    // No stereo metadata: look at the picture (stereo pairs repeat in halves).
    if (gotFrame && outMeta.stereoHint < 0) outMeta.stereoHint = std::max(0, stereoFromPicture(frame));
    bool ok = false;
    if (gotFrame && frame->width > 0 && frame->height > 0) {
        // For Side-by-Side (SBS) 3D or VR180 videos (aspect >= 1.95 or width == 2*height),
        // crop the left eye (left half of frame) so the thumbnail shows a normal single view
        // instead of a squished double-eye image!
        int srcW = frame->width;
        int srcH = frame->height;
        // The shape as shown: non-square pixels count (1920x720 flagged 16:9 is not a side-by-side frame).
        float ar = static_cast<float>(srcW) / static_cast<float>(srcH);
        const AVRational sar = av_guess_sample_aspect_ratio(fmt, st, frame);
        if (sar.num > 0 && sar.den > 0) {
            const float pa = static_cast<float>(sar.num) / static_cast<float>(sar.den);
            if (pa >= 0.25f && pa <= 4.0f) ar *= pa;
        }
        std::string lowerPath = net ? net->name : encrypted && vaultIo ? vaultIo->reader.name() : videoPath;
        for (char& c : lowerPath) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool isSbs = (lowerPath.find("sbs") != std::string::npos ||
                            lowerPath.find("vr180") != std::string::npos ||
                            lowerPath.find("180") != std::string::npos ||
                            ar >= 2.6f);
        const bool isTb = (lowerPath.find("tb") != std::string::npos ||
                           lowerPath.find("ou") != std::string::npos ||
                           lowerPath.find("overunder") != std::string::npos ||
                           lowerPath.find("htab") != std::string::npos);
        if (isSbs && srcW >= 2 * kThumbW) {
            srcW = frame->width / 2;
        } else if (isTb && srcH >= 2 * kThumbH) {
            srcH = frame->height / 2;
        }

        SwsContext* sws = sws_getContext(
            srcW, srcH, static_cast<AVPixelFormat>(frame->format),
            kThumbW, kThumbH, AV_PIX_FMT_RGBA,
            SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (sws) {
            outRgba.resize(kThumbBytes);
            uint8_t* dstData[4] = {outRgba.data(), nullptr, nullptr, nullptr};
            int dstLinesize[4] = {kThumbW * 4, 0, 0, 0};
            sws_scale(sws, frame->data, frame->linesize, 0, srcH, dstData, dstLinesize);
            sws_freeContext(sws);
            ok = true;
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return ok;
#else
    (void)videoPath;
    (void)outRgba;
    (void)outMeta;
    (void)net;
    return false;
#endif
}

namespace {

bool readBytes(const std::string& file, std::string& out) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

void writeBytes(const std::string& file, const std::string& data) {
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    std::error_code ec;
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
}

// Vault thumbnails can't name their source (that would be readable without the key): they go after
// half a year without being shown.
void pruneVaultThumbs(const std::string& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return;
    using namespace std::chrono_literals;
    const auto now = fs::file_time_type::clock::now();
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) files.push_back(e.path());
    for (const fs::path& p : files) {
        if (p.extension() != ".rgba" && p.extension() != ".dir") continue;
        std::error_code te;
        if (now - fs::last_write_time(p, te) > 180 * 24h) {
            fs::remove(p, te);
            fs::remove(fs::path(p).replace_extension(".meta"), te);
        }
    }
}

}  // namespace

void ThumbnailCache::handlePrivate(const std::string& path) {
    if (!vaultcrypto::hasKey()) return;  // locked: nothing is read or made
    VaultManager& vm = VaultManager::instance();
    const std::string dir = vm.thumbsDir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    // Encrypted files: keyed by their random name (stays the same when moved inside the vault or to the
    // SD card); plain leftovers in the vault by path.
    const std::string key = vaultcrypto::hasExtension(path) ? fs::path(path).filename().string() : path;
    const std::string base = dir + "/" + std::to_string(fnv1a64(key));
    MediaMeta meta{};
    auto parseMeta = [&](const std::string& plain) {
        if (plain.size() < sizeof(DiskMetaHeader) + sizeof(DiskMetaHints)) return;
        DiskMetaHeader hdr{};
        DiskMetaHints hints{};
        std::memcpy(&hdr, plain.data(), sizeof(hdr));
        std::memcpy(&hints, plain.data() + sizeof(hdr), sizeof(hints));
        if (hdr.magic != kMetaMagicV2) return;
        meta.width = hdr.width;
        meta.height = hdr.height;
        meta.fps = hdr.fps;
        meta.durationSec = hdr.durationSec;
        meta.projectionHint = hints.projection;
        meta.stereoHint = hints.stereo;
        meta.ready = true;
    };
    auto saveMeta = [&] {
        const DiskMetaHeader hdr{kMetaMagicV2, meta.width, meta.height, meta.fps, meta.durationSec};
        const DiskMetaHints hints{meta.projectionHint, meta.stereoHint};
        std::string plain(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        plain.append(reinterpret_cast<const char*>(&hints), sizeof(hints));
        std::string blob;
        if (vaultcrypto::encryptBlob(plain, blob)) writeBytes(base + ".meta", blob);
    };
    std::string blob, plain;
    if (readBytes(base + ".rgba", blob) && vaultcrypto::decryptBlob(blob, plain) && plain.size() == kThumbBytes) {
        std::string mb, mp;
        if (readBytes(base + ".meta", mb) && vaultcrypto::decryptBlob(mb, mp)) parseMeta(mp);
        if (!meta.ready) {
            std::vector<uint8_t> dummy;
            extractThumbnailAndMeta(path, dummy, meta);
            if (meta.ready) saveMeta();
        }
        fs::last_write_time(base + ".rgba", fs::file_time_type::clock::now(), ec);
        std::vector<uint8_t> data(plain.begin(), plain.end());
        std::lock_guard<std::mutex> lk(mutex_);
        if (!vaultcrypto::hasKey()) return;  // locked while reading
        remember(path, std::move(data));
        if (meta.ready) metaCache_[path] = meta;
        return;
    }
    std::vector<uint8_t> rgba;
    const bool ok = extractThumbnailAndMeta(path, rgba, meta);
    if (meta.ready) saveMeta();
    if (ok && rgba.size() == kThumbBytes) {
        std::string enc;
        if (vaultcrypto::encryptBlob(std::string(rgba.begin(), rgba.end()), enc)) writeBytes(base + ".rgba", enc);
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!vaultcrypto::hasKey()) return;
    if (meta.ready) metaCache_[path] = meta;
    if (ok && rgba.size() == kThumbBytes) remember(path, std::move(rgba));
    else failed_[path] = fileStamp(path);
}

// Once: thumbnails of very wide frames made before v1.19.2 may show only the left half (a wide frame with
// non-square pixels was taken for side-by-side 3D). They are dropped and made again on the next visit.
static void dropWideThumbnailsOnce(const std::string& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return;
    const std::string stamp = dir + "/.wide-redone";
    if (fs::exists(stamp, ec)) return;
    std::vector<fs::path> metas;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() == ".meta") metas.push_back(e.path());
    }
    int dropped = 0;
    for (const fs::path& m : metas) {
        DiskMetaHeader hdr{};
        {
            std::ifstream in(m, std::ios::binary);
            if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) continue;
        }
        if (hdr.height <= 0 || static_cast<float>(hdr.width) / static_cast<float>(hdr.height) < 2.6f) continue;
        std::error_code te;
        fs::remove(fs::path(m).replace_extension(".rgba"), te);
        fs::remove(m, te);
        ++dropped;
    }
    std::ofstream(stamp) << "1";
    if (dropped > 0) PIXELVR_LOG_INFO("Thumbnails: %d of very wide videos are made again", dropped);
}

void ThumbnailCache::workerLoop() {
    // Once per start, before any thumbnails are made.
    pruneThumbnails(cacheDir_);
    dropWideThumbnailsOnce(cacheDir_);
    pruneVaultThumbs(VaultManager::instance().thumbsDir());
    {
        // Before v1.19 vault thumbnails were plain pictures inside the vault folder: gone for good.
        std::error_code ec;
        fs::remove_all(VaultManager::instance().internalVaultDir() + "/.thumbs", ec);
    }
    while (!stop_.load()) {
        std::string path;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [this] { return stop_.load() || !queue_.empty(); });
            if (stop_.load()) break;
            path = queue_.front();
            queue_.pop_front();
            queuedPaths_.erase(path);
        }

        if (path.empty() || path[0] != '/') {
            continue;
        }

        if (VaultManager::isPrivatePath(path)) {
            handlePrivate(path);
            continue;
        }
        const std::string targetCacheDir = cacheDir_;
        const std::string baseHash = std::to_string(fnv1a64(path));
        const std::string cacheFile = targetCacheDir + "/" + baseHash + ".rgba";
        const std::string metaFile = targetCacheDir + "/" + baseHash + ".meta";

        std::error_code ec;
        if (fs::is_regular_file(cacheFile, ec) && fs::file_size(cacheFile, ec) == kThumbBytes) {
            std::ifstream in(cacheFile, std::ios::binary);
            std::vector<uint8_t> data(kThumbBytes);
            if (in.read(reinterpret_cast<char*>(data.data()), kThumbBytes)) {
                MediaMeta meta{};
                const auto metaSize = fs::is_regular_file(metaFile, ec) ? fs::file_size(metaFile, ec) : 0;
                // Older .meta files lack the format hints: probe those again.
                if (metaSize >= sizeof(DiskMetaHeader) + sizeof(DiskMetaHints)) {
                    std::ifstream min(metaFile, std::ios::binary);
                    DiskMetaHeader hdr{};
                    DiskMetaHints hints{};
                    if (min.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)) && hdr.magic == kMetaMagicV2 &&
                        min.read(reinterpret_cast<char*>(&hints), sizeof(hints))) {
                        meta.width = hdr.width;
                        meta.height = hdr.height;
                        meta.fps = hdr.fps;
                        meta.durationSec = hdr.durationSec;
                        meta.projectionHint = hints.projection;
                        meta.stereoHint = hints.stereo;
                        meta.ready = true;
                    }
                }
                if (!meta.ready) {
                    // Quick metadata probe if .meta was not cached yet (or is old)
                    std::vector<uint8_t> dummy;
                    extractThumbnailAndMeta(path, dummy, meta);
                    if (meta.ready) writeMeta(metaFile, meta, path);
                }
                fs::last_write_time(cacheFile, fs::file_time_type::clock::now(), ec);  // recently used
                std::lock_guard<std::mutex> lk(mutex_);
                remember(path, std::move(data));
                if (meta.ready) metaCache_[path] = meta;
                continue;
            }
        }

        std::vector<uint8_t> rgba;
        MediaMeta meta{};
        bool ok = extractThumbnailAndMeta(path, rgba, meta);
        {
            // Moved into the vault (or deleted) while it was being decoded: nothing public is written.
            std::error_code gec;
            if (VaultManager::isPrivatePath(path) || !fs::exists(path, gec)) continue;
        }
        if (meta.ready) {
            writeMeta(metaFile, meta, path);
            std::lock_guard<std::mutex> lk(mutex_);
            metaCache_[path] = meta;
        }
        if (ok && rgba.size() == kThumbBytes) {
            {
                std::ofstream out(cacheFile, std::ios::binary);
                out.write(reinterpret_cast<const char*>(rgba.data()), kThumbBytes);
            }
            std::lock_guard<std::mutex> lk(mutex_);
            remember(path, std::move(rgba));
            PIXELVR_LOG_INFO("Thumbnail generated for %s (%dx%d, %.0fs)",
                             log::shown(path).c_str(), meta.width, meta.height, meta.durationSec);
        } else {
            PIXELVR_LOG_WARN("Thumbnail generation failed for %s", log::shown(path).c_str());
            std::lock_guard<std::mutex> lk(mutex_);
            failed_[path] = fileStamp(path);  // e.g. no decoder: asking again every frame floods the log
        }
    }
}

// ---- Network shares ------------------------------------------------------------------------------
namespace {
int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// A queued file nobody asked for in this long is no longer listed (the folder was left): dropped.
constexpr int64_t kNetForgetMs = 10'000;
// A thumbnail that took longer than this is given up (a stalled or very slow server).
constexpr int kNetDeadlineSec = 30;
// A network failure (timeout, server gone) is tried again after this long; an unreadable file only
// when it changed; a missing / refused login when the login changed (looked at once a second).
constexpr int64_t kNetRetryMs = 5 * 60'000;
constexpr int64_t kLoginLookMs = 1'000;
// The worker idle this long: the SFTP connection kept for the next thumbnail is closed.
constexpr int64_t kPoolIdleMs = 20'000;

// Where a network thumbnail is kept on disk: by address, size and date (a changed file is another
// one). Vault shares: in the vault's thumbnail folder, named so that only the key can match it.
std::string remoteBase(const std::string& cacheDir, const std::string& uri, long long size, long long mtime,
                       bool vault) {
    const std::string key = uri + "\n" + std::to_string(size) + "\n" + std::to_string(mtime);
    if (!vault) return cacheDir + "/" + std::to_string(fnv1a64(key));
    std::string name;
    if (!vaultcrypto::keyedName(key, name)) return {};
    return VaultManager::instance().thumbsDir() + "/n" + name;
}
[[maybe_unused]] std::string fileNameOf(const std::string& uri) {
    const auto slash = uri.find_last_of('/');
    return slash == std::string::npos ? uri : uri.substr(slash + 1);
}
[[maybe_unused]] bool parseMetaBytes(const std::string& data, ThumbnailCache::MediaMeta& meta) {
    if (data.size() < sizeof(DiskMetaHeader) + sizeof(DiskMetaHints)) return false;
    DiskMetaHeader hdr{};
    DiskMetaHints hints{};
    std::memcpy(&hdr, data.data(), sizeof(hdr));
    std::memcpy(&hints, data.data() + sizeof(hdr), sizeof(hints));
    if (hdr.magic != kMetaMagicV2) return false;
    meta.width = hdr.width;
    meta.height = hdr.height;
    meta.fps = hdr.fps;
    meta.durationSec = hdr.durationSec;
    meta.projectionHint = hints.projection;
    meta.stereoHint = hints.stereo;
    meta.ready = true;
    return true;
}
}  // namespace

void ThumbnailCache::requestRemote(const std::string& uri, long long size, long long mtime, bool highPriority) {
    requestNet(uri, size, mtime, highPriority, false);
}

void ThumbnailCache::requestRemoteFolder(const std::string& uri, long long mtime, bool highPriority) {
    requestNet(uri, 0, mtime, highPriority, true);
}

std::string ThumbnailCache::remoteFolderVideo(const std::string& uri) {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto it = netFolderVideo_.find(uri);
    return it == netFolderVideo_.end() ? std::string() : it->second;
}

void ThumbnailCache::requestNet(const std::string& uri, long long size, long long mtime, bool highPriority, bool folder) {
#ifndef PIXELVR_HAVE_MEDIA
    return;  // (no FFmpeg: no network thumbnails; the worker never starts)
#endif
    if (!isRemotePath(uri)) return;
    const int64_t now = steadyMs();
    std::lock_guard<std::mutex> lk(mutex_);
    if (stop_.load()) return;
    // Called for every listed entry on every frame: an entry already known at this size and date skips
    // working out whether it is on a vault share (it parses the address). (Locking the vault clears the
    // known entries of its shares: clearPrivateThumbs.)
    const auto known = netInfo_.find(uri);
    const bool same = known != netInfo_.end() && known->second.askedMs != 0 && known->second.size == size &&
                      known->second.mtime == mtime && known->second.folder == folder;
    const bool vault = same ? known->second.vault : SmbCredentialsManager::isVaultShareUri(uri);
    if (vault && !vaultcrypto::hasKey()) return;  // locked: nothing is asked for or kept
    if (same) {
        known->second.askedMs = now;
        if (!highPriority && (cache_.count(uri) != 0 || netQueued_.count(uri) != 0 || uri == netCurrent_)) return;
    }
    NetInfo& info = same ? known->second : netInfo_[uri];
    if (info.askedMs != 0 && (info.size != size || info.mtime != mtime)) {
        // Changed on the share since it was last listed: the old picture goes (memory and disk; a
        // folder's: which video it showed, not that video's own thumbnail).
        cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), uri), cacheOrder_.end());
        cache_.erase(uri);
        metaCache_.erase(uri);
        netItems_.erase(uri);
        netFolderVideo_.erase(uri);
        const std::string old = remoteBase(cacheDir_, info.folder ? "dir:" + uri : uri, info.size, info.mtime, vault);
        if (!old.empty()) {
            std::error_code ec;
            if (info.folder) {
                if (info.mtime != 0) fs::remove(old + ".dir", ec);
            } else {
                fs::remove(old + ".rgba", ec);
                fs::remove(old + ".meta", ec);
            }
        }
    }
    info.size = size;
    info.mtime = mtime;
    info.askedMs = now;
    info.folder = folder;
    info.vault = vault;
    if (cache_.find(uri) != cache_.end() || uri == netCurrent_) return;
    if (const auto f = netFailed_.find(uri); f != netFailed_.end()) {
        NetFail& nf = f->second;
        bool again = nf.size != size || nf.mtime != mtime;  // changed: try the new one
        if (!again && nf.kind == 1 && now - nf.atMs >= kLoginLookMs) {
            nf.atMs = now;
            again = !SmbCredentialsManager::instance().loginBlocked(uri);  // signed in since
        }
        if (!again && nf.kind == 2) again = now - nf.atMs >= kNetRetryMs;
        if (!again) return;
        netFailed_.erase(f);
    }
    // As for local files: background requests only fill in what is unknown.
    if (!highPriority) {
        if (const auto m = metaCache_.find(uri); m != metaCache_.end() && m->second.ready) return;
    }
    if (highPriority) {
        auto it = std::find(netQueue_.begin(), netQueue_.end(), uri);
        if (it == netQueue_.begin() && it != netQueue_.end()) return;  // already next
        if (it != netQueue_.end()) netQueue_.erase(it);
        netQueue_.push_front(uri);
    } else {
        if (netQueued_.find(uri) != netQueued_.end()) return;
        netQueue_.push_back(uri);
    }
    netQueued_[uri] = true;
    if (!netWorker_.joinable()) netWorker_ = std::thread([this] { netLoop(); });
    netCv_.notify_one();
}

ThumbnailCache::NetStats ThumbnailCache::netStats() {
    std::lock_guard<std::mutex> lk(mutex_);
    return netStats_;
}

bool ThumbnailCache::netItem(const std::string& uri, NetItem& out) {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto it = netItems_.find(uri);
    if (it == netItems_.end()) return false;
    out = it->second;
    return true;
}

void ThumbnailCache::netLoop() {
#ifdef __linux__
    // Lowest priority: never competes with the headset's own threads or a video's decoding.
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
    sched_param sp{};
    sp.sched_priority = 0;
    sched_setscheduler(0, SCHED_BATCH, &sp);
#endif
    bool pooled = false;  // an SFTP connection may be kept for the next thumbnail (remoteOpen smallReads)
    while (!stop_.load()) {
        std::string uri;
        long long size = 0, mtime = 0;
        bool folder = false;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            auto ready = [this] { return stop_.load() || !netQueue_.empty(); };
            if (pooled && !netCv_.wait_for(lk, std::chrono::milliseconds(kPoolIdleMs), ready)) {
                // Nothing to do for a while: the kept connection is closed (no idle SSH session on the
                // server, nor one on a login changed or removed meanwhile).
                pooled = false;
                lk.unlock();
                remoteDropIdleConns();
                continue;
            }
            netCv_.wait(lk, ready);
            if (stop_.load()) break;
            // After local work, and never while a network video plays or buffers.
            if (!queue_.empty() || netplay::busy()) {
                netCv_.wait_for(lk, std::chrono::milliseconds(250), [this] { return stop_.load(); });
                continue;
            }
            uri = netQueue_.front();
            netQueue_.pop_front();
            netQueued_.erase(uri);
            const auto info = netInfo_.find(uri);
            if (info == netInfo_.end() || steadyMs() - info->second.askedMs > kNetForgetMs) continue;
            size = info->second.size;
            mtime = info->second.mtime;
            folder = info->second.folder;
            const auto f = netFailed_.find(uri);
            if (cache_.count(uri) || (f != netFailed_.end() && f->second.size == size && f->second.mtime == mtime)) continue;
            netCurrent_ = uri;
        }
        if (folder) handleRemoteFolder(uri, mtime);
        else handleRemote(uri, size, mtime, uri, size, mtime);
        pooled = true;
        std::lock_guard<std::mutex> lk(mutex_);
        netCurrent_.clear();
    }
}

// `key` (with the size and date it was asked for) is what the result is kept under: the video itself, or
// the folder whose card shows it.
void ThumbnailCache::handleRemote(const std::string& key, long long keySize, long long keyMtime, const std::string& uri,
                                  long long size, long long mtime) {
#ifdef PIXELVR_HAVE_MEDIA
    const bool vault = SmbCredentialsManager::isVaultShareUri(uri);
    if (vault && !vaultcrypto::hasKey()) return;
    const bool logIt = !vault;  // (nothing about a vault share in the log)
    auto stillAsked = [&] {  // (with mutex_ held) not changed since
        const auto info = netInfo_.find(key);
        return info != netInfo_.end() && info->second.size == keySize && info->second.mtime == keyMtime;
    };
    auto fail = [&](int kind, const MediaMeta* meta) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        netFailed_[key] = NetFail{keySize, keyMtime, kind, steadyMs()};
        ++netStats_.failed;
        netItems_[key].result = 3;
        if (meta && meta->ready && stillAsked()) metaCache_[key] = *meta;
    };
    // A login known to be missing or refused there: nothing is sent (it would be refused again).
    if (SmbCredentialsManager::instance().loginBlocked(uri)) {
        fail(1, nullptr);
        return;
    }
    const std::string base = remoteBase(cacheDir_, uri, size, mtime, vault);
    if (base.empty()) return;  // (vault locked meanwhile)
    if (vault) {
        std::error_code ec;
        fs::create_directories(fs::path(base).parent_path(), ec);
        fs::permissions(fs::path(base).parent_path(), fs::perms::owner_all, fs::perm_options::replace, ec);
    }
    // Made before (this file at this size and date): from the disk, nothing over the network.
    auto store = [&](std::vector<uint8_t>&& rgba, const MediaMeta& meta, int result, const NetItem* item) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return false;  // locked while it was made
        if (item) {
            netItems_[key] = *item;
            netStats_.bytes += item->bytes;
        }
        netItems_[key].result = result;
        if (result == 2) ++netStats_.fromDisk;
        else ++netStats_.made;
        if (!stillAsked()) return false;  // changed meanwhile
        remember(key, std::move(rgba));
        if (meta.ready) metaCache_[key] = meta;
        return true;
    };
    {
        std::string pixels, metaBytes;
        MediaMeta meta{};
        bool ok = readBytes(base + ".rgba", pixels) && readBytes(base + ".meta", metaBytes);
        if (ok && vault) {
            std::string plainPixels, plainMeta;
            ok = vaultcrypto::decryptBlob(pixels, plainPixels) && vaultcrypto::decryptBlob(metaBytes, plainMeta);
            pixels.swap(plainPixels);
            metaBytes.swap(plainMeta);
        }
        if (ok && pixels.size() == kThumbBytes && parseMetaBytes(metaBytes, meta)) {
            std::error_code ec;
            fs::last_write_time(base + ".rgba", fs::file_time_type::clock::now(), ec);  // recently used
            store(std::vector<uint8_t>(pixels.begin(), pixels.end()), meta, 2, nullptr);
            return;
        }
    }

    NetRead net;
    net.uri = uri;
    net.name = fileNameOf(uri);
    net.vault = vault;
    net.stop = &stop_;
    const auto t0 = std::chrono::steady_clock::now();
    net.deadline = t0 + std::chrono::seconds(kNetDeadlineSec);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        ++netStats_.opened;
    }
    std::string err;
    net.file = openRemoteMedia(uri, err, /*smallReads=*/true);
    if (!net.file) {
        // A refused login is remembered by the credentials manager (and never sent again); then this
        // file waits for a new login. Anything else: the server, the network or the file.
        const bool login = SmbCredentialsManager::instance().loginBlocked(uri);
        if (logIt) PIXELVR_LOG_WARN("Thumbnail: cannot open %s (%s)", log::shown(uri).c_str(), log::shown(err).c_str());
        fail(login ? 1 : 2, nullptr);
        return;
    }
    std::vector<uint8_t> rgba;
    MediaMeta meta{};
    const bool ok = extractThumbnailAndMeta(uri, rgba, meta, &net) && rgba.size() == kThumbBytes;
    NetItem item;
    item.bytes = std::max<int64_t>(0, net.file->bytesFetched());
    item.fileSize = net.file->size();
    item.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    item.seeks = net.seeks;
    net.file.reset();  // (the connection closes now, before anything is written)
    if (net.why == 1 || net.why == 2) {
        // A network video started (or the player stops / the vault locked): not a failure. Asked for
        // again while it is still listed, and made once the video is paused or closed.
        std::lock_guard<std::mutex> lk(mutex_);
        ++netStats_.interrupted;
        netStats_.bytes += item.bytes;
        if (!(vault && !vaultcrypto::hasKey())) {
            item.result = 4;
            netItems_[key] = item;
        }
        return;
    }
    if (!ok) {
        if (logIt) PIXELVR_LOG_WARN("Thumbnail generation failed for %s", log::shown(uri).c_str());
        {
            std::lock_guard<std::mutex> lk(mutex_);
            netStats_.bytes += item.bytes;
        }
        fail(net.why == 3 || net.why == 4 ? 2 : 3, &meta);
        return;
    }
    // On the disk first (vault shares: encrypted), then in memory.
    const DiskMetaHeader hdr{kMetaMagicV2, meta.width, meta.height, meta.fps, meta.durationSec};
    const DiskMetaHints hints{meta.projectionHint, meta.stereoHint};
    if (vault) {
        std::string plainMeta(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        plainMeta.append(reinterpret_cast<const char*>(&hints), sizeof(hints));
        std::string encPixels, encMeta;
        if (vaultcrypto::encryptBlob(std::string(rgba.begin(), rgba.end()), encPixels) &&
            vaultcrypto::encryptBlob(plainMeta, encMeta)) {
            writeBytes(base + ".rgba", encPixels);
            writeBytes(base + ".meta", encMeta);
        }
    } else {
        {
            std::ofstream out(base + ".rgba", std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(rgba.data()), kThumbBytes);
        }
        writeMeta(base + ".meta", meta, uri);  // (the address: old ones go after kUnusedMaxAge unused)
    }
    if (logIt) {
        PIXELVR_LOG_INFO("Thumbnail generated for %s (%dx%d, %.0fs; %.0f KB over the network in %.2f s)",
                         log::shown(uri).c_str(), meta.width, meta.height, meta.durationSec, item.bytes / 1024.0,
                         item.seconds);
    }
    store(std::move(rgba), meta, 1, &item);
#else
    (void)key, (void)keySize, (void)keyMtime, (void)uri, (void)size, (void)mtime;
#endif
}

void ThumbnailCache::handleRemoteFolder(const std::string& uri, long long mtime) {
#ifdef PIXELVR_HAVE_MEDIA
    const bool vault = SmbCredentialsManager::isVaultShareUri(uri);
    if (vault && !vaultcrypto::hasKey()) return;
    auto noPicture = [&](int kind) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        netFailed_[uri] = NetFail{0, mtime, kind, steadyMs()};
        netFolderVideo_[uri].clear();
    };
    if (SmbCredentialsManager::instance().loginBlocked(uri)) {
        noPicture(1);
        return;
    }
    // Which video it shows, from the disk while the folder's date is the same (no listing).
    const std::string pointer = mtime != 0 ? remoteBase(cacheDir_, "dir:" + uri, 0, mtime, vault) : std::string();
    if (mtime != 0 && pointer.empty()) return;  // (vault locked meanwhile)
    std::string video;
    long long vSize = 0, vMtime = 0;
    bool known = false;
    if (!pointer.empty()) {
        std::string data, plain;
        if (readBytes(pointer + ".dir", data) && (!vault || vaultcrypto::decryptBlob(data, plain))) {
            if (!vault) plain.swap(data);
            std::istringstream in(plain);
            std::string sz, mt;
            if (std::getline(in, video) && std::getline(in, sz) && std::getline(in, mt)) {
                vSize = std::atoll(sz.c_str());
                vMtime = std::atoll(mt.c_str());
                known = true;
                std::error_code ec;
                fs::last_write_time(pointer + ".dir", fs::file_time_type::clock::now(), ec);  // recently used
            }
        }
    }
    if (!known) {
        // One listing of the folder (one level, as cheap as a file's header): its largest video.
        std::vector<RemoteEntry> list;
        std::string err;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            ++netStats_.listed;
        }
        // Ended between entries when the player stops, a network video starts or the vault locks.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kNetDeadlineSec);
        bool interrupted = false;
        auto cancelled = [&] {
            if (stop_.load() || (vault && !vaultcrypto::hasKey()) || netplay::busy()) interrupted = true;
            return interrupted || std::chrono::steady_clock::now() > deadline;
        };
        if (!listRemoteFolder(uri, list, err, cancelled)) {
            if (interrupted) {
                // Not a failure: asked for again while it is listed, once the video is paused or closed.
                std::lock_guard<std::mutex> lk(mutex_);
                ++netStats_.interrupted;
                return;
            }
            noPicture(SmbCredentialsManager::instance().loginBlocked(uri) ? 1 : 2);
            return;
        }
        std::string base = uri;
        while (!base.empty() && base.back() == '/') base.pop_back();
        long long best = -1;
        for (const RemoteEntry& e : list) {
            if (e.dir || e.name.empty() || e.name[0] == '.' || !isPlayableFile(e.name) || isAudioFile(e.name)) continue;
            if (static_cast<long long>(e.size) > best) {
                best = static_cast<long long>(e.size);
                video = base + "/" + e.name;
                vSize = static_cast<long long>(e.size);
                vMtime = static_cast<long long>(e.mtime);
            }
        }
        if (!pointer.empty()) {
            const std::string plain = video.empty() ? std::string("\n0\n0\n")
                                                    : video + "\n" + std::to_string(vSize) + "\n" + std::to_string(vMtime) + "\n";
            std::string enc;
            if (!vault) writeBytes(pointer + ".dir", plain);
            else if (vaultcrypto::encryptBlob(plain, enc)) writeBytes(pointer + ".dir", enc);
        }
    }
    if (video.empty()) {
        noPicture(3);  // no video in it: asked again when the folder's date changes
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        netFolderVideo_[uri] = video;
    }
    handleRemote(uri, 0, mtime, video, vSize, vMtime);
#else
    (void)uri, (void)mtime;
#endif
}

} // namespace pixelvr
