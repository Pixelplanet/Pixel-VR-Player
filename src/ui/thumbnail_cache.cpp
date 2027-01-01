#include "ui/thumbnail_cache.hpp"
#include "media/deinterlace.hpp"
#include "media/picture_decoder.hpp"
#include "media/vault_avio.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"
#include "util/logging.hpp"
#include "util/media_files.hpp"
#include "util/vr_names.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>

#include <sys/stat.h>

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
#include "media/file_clock.hpp"
#include "media/hdr_tags.hpp"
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

static int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// A queued file (local or network) nobody asked for in this long is no longer listed (the folder was
// left): dropped. App asks for every listed file each frame.
constexpr int64_t kNetForgetMs = 10'000;
// A local file asked for as a visible card within this long is "visible": network thumbnails wait for it.
constexpr int64_t kLocalVisibleMs = 1'500;
constexpr int64_t kLocalFailureCheckMs = 1'000;

// ---- Folder mosaics -------------------------------------------------------------------------------
// The gap between cells (and around an empty cell) of a folder card's mosaic: the card's own dark
// background, so the cells read as separate little pictures.
const uint8_t kMosaicGap[4] = {20, 22, 28, 255};
constexpr int kMosaicGapPx = 2;

void ThumbnailCache::mosaicCell(int count, int index, int& x, int& y, int& w, int& h) {
    count = std::clamp(count, 1, kLocalMosaicCells);
    const int cols = count <= 1 ? 1 : count <= 4 ? 2 : 3;
    const int rows = (count + cols - 1) / cols;
    const int gw = kThumbW - kMosaicGapPx * (cols - 1);
    const int gh = kThumbH - kMosaicGapPx * (rows - 1);
    const int baseW = gw / cols, baseH = gh / rows;
    const int col = index % cols, row = index / cols;
    w = baseW + (col < gw % cols ? 1 : 0);
    h = baseH + (row < gh % rows ? 1 : 0);
    x = col * baseW + std::min(col, gw % cols) + col * kMosaicGapPx;
    y = row * baseH + std::min(row, gh % rows) + row * kMosaicGapPx;
}

// One member's 384x216 thumbnail into its cell, centre-cropped to the cell's shape and box-averaged
// down to it (no cheap nearest-neighbour shimmer at a third of the size).
static void mosaicBlit(uint8_t* dst, int x0, int y0, int cw, int ch, const uint8_t* src) {
    int cropW = kThumbW, cropH = kThumbH, offX = 0, offY = 0;
    const double cellAspect = static_cast<double>(cw) / ch;
    const double srcAspect = static_cast<double>(kThumbW) / kThumbH;
    if (cellAspect < srcAspect) {
        cropW = std::clamp(static_cast<int>(std::lround(kThumbH * cellAspect)), 1, kThumbW);
        offX = (kThumbW - cropW) / 2;
    } else if (cellAspect > srcAspect) {
        cropH = std::clamp(static_cast<int>(std::lround(kThumbW / cellAspect)), 1, kThumbH);
        offY = (kThumbH - cropH) / 2;
    }
    for (int y = 0; y < ch; ++y) {
        const int sy0 = offY + static_cast<int>(static_cast<int64_t>(y) * cropH / ch);
        const int sy1 = offY + static_cast<int>(static_cast<int64_t>(y + 1) * cropH / ch);
        for (int x = 0; x < cw; ++x) {
            const int sx0 = offX + static_cast<int>(static_cast<int64_t>(x) * cropW / cw);
            const int sx1 = offX + static_cast<int>(static_cast<int64_t>(x + 1) * cropW / cw);
            uint32_t r = 0, g = 0, b = 0, a = 0;
            int n = 0;
            for (int sy = sy0; sy < std::max(sy1, sy0 + 1); ++sy) {
                for (int sx = sx0; sx < std::max(sx1, sx0 + 1); ++sx) {
                    const uint8_t* p = src + (static_cast<std::size_t>(sy) * kThumbW + sx) * 4;
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    a += p[3];
                    ++n;
                }
            }
            uint8_t* out = dst + (static_cast<std::size_t>(y0 + y) * kThumbW + (x0 + x)) * 4;
            out[0] = static_cast<uint8_t>(r / n);
            out[1] = static_cast<uint8_t>(g / n);
            out[2] = static_cast<uint8_t>(b / n);
            out[3] = static_cast<uint8_t>(a / n);
        }
    }
}

// `count` cells (`pics[i]` empty: not made yet), members in the folder's order: an empty cell keeps the
// gap colour until its member arrives.
static void composeMosaic(std::vector<uint8_t>& out, const std::vector<std::vector<uint8_t>>& pics) {
    out.assign(kThumbBytes, 0);
    for (int i = 0; i < kThumbW * kThumbH; ++i) std::memcpy(out.data() + static_cast<std::size_t>(i) * 4, kMosaicGap, 4);
    const int count = static_cast<int>(pics.size());
    for (int i = 0; i < count && i < ThumbnailCache::kLocalMosaicCells; ++i) {
        if (pics[i].size() != kThumbBytes) continue;
        int x = 0, y = 0, w = 0, h = 0;
        ThumbnailCache::mosaicCell(count, i, x, y, w, h);
        mosaicBlit(out.data(), x, y, w, h, pics[i].data());
    }
}

// A folder mosaic on the disk is written further down (after the thumbnail file helpers): the same
// .rgba/.meta pair as a thumbnail (a vault item encrypted).

struct DiskMetaHeader {
    uint32_t magic = 0x5056524D; // 'PVRM'
    int32_t width = 0;
    int32_t height = 0;
    double fps = 0.0;
    double durationSec = 0.0;
};

// .meta files: the header, then the format hints, then (from 'PVR3') the HDR mark, then the
// source file's path. Older files: 'PVR2' (no mark), 'PVRM' (the header, then the path or
// nothing). A reader that does not know 'PVR3' refuses the file, so the thumbnail is made again,
// never misread (the path is read as the bytes after the hints, so extra bytes in front of it
// would corrupt it).
constexpr uint32_t kMetaMagicV1 = 0x5056524D;  // 'PVRM'
constexpr uint32_t kMetaMagicV2 = 0x32525650;  // 'PVR2'
constexpr uint32_t kMetaMagicV3 = 0x33525650;  // 'PVR3': the HDR mark after the hints
struct DiskMetaHints {
    int32_t projection = -1;
    int32_t stereo = -1;
};
// Written after the hints in a 'PVR3' file: 1 = made by a build with the HDR conversion.
struct DiskMetaHdrMark {
    int32_t hdr = 0;
};

// The bytes a reader skips before the source path, by magic (unknown magic: as 'PVRM' today).
static std::streamoff metaPathOffset(uint32_t magic) {
    if (magic == kMetaMagicV3) return sizeof(DiskMetaHeader) + sizeof(DiskMetaHints) + sizeof(DiskMetaHdrMark);
    if (magic == kMetaMagicV2) return sizeof(DiskMetaHeader) + sizeof(DiskMetaHints);
    return sizeof(DiskMetaHeader);
}

// Reads the header, the hints and (from 'PVR3') the HDR mark from a .meta stream at its start.
// False when the magic is unknown or a read fails; `mark` stays 0 for 'PVR2' files.
static bool readMetaStream(std::istream& in, DiskMetaHeader& hdr, DiskMetaHints& hints, int& mark) {
    mark = 0;
    if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) return false;
    if (hdr.magic != kMetaMagicV2 && hdr.magic != kMetaMagicV3) return false;
    if (!in.read(reinterpret_cast<char*>(&hints), sizeof(hints))) return false;
    if (hdr.magic == kMetaMagicV3) {
        DiskMetaHdrMark m{};
        if (!in.read(reinterpret_cast<char*>(&m), sizeof(m))) return false;
        mark = m.hdr;
    }
    return true;
}

// The same from a .meta file's bytes in memory (vault entries are decrypted first).
static bool readMetaFields(const char* data, size_t size, DiskMetaHeader& hdr, DiskMetaHints& hints, int& mark) {
    if (size < sizeof(DiskMetaHeader) + sizeof(DiskMetaHints)) return false;
    std::memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != kMetaMagicV2 && hdr.magic != kMetaMagicV3) return false;
    std::memcpy(&hints, data + sizeof(hdr), sizeof(hints));
    mark = 0;
    if (hdr.magic == kMetaMagicV3) {
        if (size < sizeof(DiskMetaHeader) + sizeof(DiskMetaHints) + sizeof(DiskMetaHdrMark)) return false;
        DiskMetaHdrMark m{};
        std::memcpy(&m, data + sizeof(hdr) + sizeof(hints), sizeof(m));
        mark = m.hdr;
    }
    return true;
}

static void writeMeta(const std::string& metaFile, const ThumbnailCache::MediaMeta& meta, const std::string& sourcePath) {
    const uint32_t magic = meta.hdrMark ? kMetaMagicV3 : kMetaMagicV2;
    const DiskMetaHeader hdr{magic, meta.width, meta.height, meta.fps, meta.durationSec};
    const DiskMetaHints hints{meta.projectionHint, meta.stereoHint};
    const DiskMetaHdrMark mark{meta.hdrMark};
    std::ofstream out(metaFile, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(&hints), sizeof(hints));
    if (magic == kMetaMagicV3) out.write(reinterpret_cast<const char*>(&mark), sizeof(mark));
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

// Network thumbnails (and folder notes) in the normal cache: cut back to this much at each start, the
// least recently shown first (it may grow past it until the next one). (A file changed or renamed on the
// share leaves its old thumbnail behind.)
constexpr std::uintmax_t kNetCacheCap = 1ull << 30;

static void pruneThumbnails(const std::string& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return;
    using namespace std::chrono_literals;
    const auto now = fs::file_time_type::clock::now();
    constexpr auto kUnknownMaxAge = 30 * 24h;   // no recorded source
    constexpr auto kUnusedMaxAge = 180 * 24h;   // local files on a drive that is not mounted
    constexpr auto kNetMaxAge = 30 * 24h;       // network files (and folder notes) not shown for this long
    int removed = 0;
    struct NetEntry {
        fs::file_time_type used;
        std::uintmax_t bytes = 0;
        fs::path rgba, meta;  // (a folder note: only `meta`)
    };
    std::vector<NetEntry> net;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) files.push_back(e.path());
    for (const fs::path& p : files) {
        if (p.extension() == ".dir") {  // which video a network folder's card shows: by age only
            std::error_code te;
            const auto used = fs::last_write_time(p, te);
            if (te) continue;
            if (now - used > kNetMaxAge) {
                fs::remove(p, te);
                ++removed;
            } else {
                net.push_back({used, fs::file_size(p, te), {}, p});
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
            in.seekg(metaPathOffset(magic));
            source.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        bool drop;
        const bool network = !source.empty() && source[0] != '/';
        if (!source.empty() && source[0] == '/') drop = sourceDeleted(source) || age > kUnusedMaxAge;
        else if (network) drop = age > kNetMaxAge;
        else drop = age > kUnknownMaxAge;
        if (drop) {
            fs::remove(rgba, te);
            fs::remove(meta, te);
            ++removed;
        } else if (network) {
            std::error_code se;
            std::uintmax_t bytes = 0;
            for (const fs::path& f : {rgba, meta}) {
                const auto n = fs::file_size(f, se);
                if (!se) bytes += n;
            }
            net.push_back({now - age, bytes, rgba, meta});
        }
    }
    // Over the cap: the least recently shown network thumbnails go.
    std::uintmax_t total = 0;
    for (const NetEntry& n : net) total += n.bytes;
    if (total > kNetCacheCap) {
        std::sort(net.begin(), net.end(), [](const NetEntry& a, const NetEntry& b) { return a.used < b.used; });
        int capped = 0;
        for (const NetEntry& n : net) {
            if (total <= kNetCacheCap) break;
            std::error_code te;
            if (!n.rgba.empty()) fs::remove(n.rgba, te);
            fs::remove(n.meta, te);
            total -= n.bytes;
            ++capped;
        }
        removed += capped;
        PIXELVR_LOG_INFO("Thumbnails: network thumbnails over %llu MB, the %d least recently shown removed",
                         static_cast<unsigned long long>(kNetCacheCap >> 20), capped);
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
    slotCv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    if (netWorker_.joinable()) netWorker_.join();
}

void ThumbnailCache::request(const std::string& videoPath, bool highPriority, bool forcePixels) {
    if (videoPath.empty() || videoPath[0] != '/') return;
    std::lock_guard<std::mutex> lk(mutex_);
    if (cache_.find(videoPath) != cache_.end()) {
        return;
    }
    const int64_t now = steadyMs();
    const auto fail = failed_.find(videoPath);
    if (fail != failed_.end() && now < fail->second.nextCheckMs) return;
    // Background requests only fill in what is unknown: with the in-memory cap,
    // re-loading evicted pixels for every listed file would churn forever.
    // Visible cards ask with high priority and get their pixels back. A folder mosaic needs the
    // member's pixels (forcePixels), but never jumps ahead of a visible card for them.
    if (!highPriority && !forcePixels && fail == failed_.end()) {
        if (const auto m = metaCache_.find(videoPath); m != metaCache_.end() && m->second.ready) return;
    }
    if (highPriority) {
        // If already queued, move it to the front so visible items decode immediately
        LocalAsk& ask = queuedPaths_[videoPath];
        const bool queued = ask.askedMs != 0;
        ask.askedMs = ask.highMs = now;
        if (queued && !queue_.empty() && queue_.front() == videoPath) return;  // already next
        if (queued) {
            auto it = std::find(queue_.begin(), queue_.end(), videoPath);
            if (it != queue_.end()) queue_.erase(it);
        }
        queue_.push_front(videoPath);
        cv_.notify_one();
        return;
    }
    if (const auto q = queuedPaths_.find(videoPath); q != queuedPaths_.end()) {
        q->second.askedMs = now;  // still listed
        return;
    }
    queuedPaths_[videoPath].askedMs = now;
    queue_.push_back(videoPath);
    cv_.notify_one();
}

// (mutex_ held) A kept picture goes from the memory (the disk entry stays): a folder card whose mosaic
// left the memory is made again from it, and a network folder is asked for again even though its note
// (`folderDone`) was already used.
void ThumbnailCache::dropCachedLocked(const std::string& path) {
    cache_.erase(path);
    revisions_.erase(path);
    if (const auto f = localFolders_.find(path); f != localFolders_.end()) f->second.state = 0;
    if (const auto n = netInfo_.find(path); n != netInfo_.end()) n->second.folderDone = n->second.diskTried = false;
}

void ThumbnailCache::remember(const std::string& path, std::vector<uint8_t>&& rgba) {
    if (cache_.find(path) == cache_.end()) cacheOrder_.push_back(path);
    cache_[path] = std::move(rgba);
    revisions_[path] = ++revisionCounter_;
    while (cache_.size() > kMaxCached && !cacheOrder_.empty()) {
        const std::string gone = cacheOrder_.front();
        cacheOrder_.pop_front();
        dropCachedLocked(gone);
    }
}

void ThumbnailCache::evictForTest(const std::string& path) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (cache_.find(path) == cache_.end()) return;
    cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), path), cacheOrder_.end());
    dropCachedLocked(path);
}

bool ThumbnailCache::get(const std::string& videoPath, std::vector<uint8_t>& outRgba, uint64_t* outRevision) {
    if (videoPath.empty()) return false;
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = cache_.find(videoPath);
    if (it != cache_.end() && it->second.size() == kThumbBytes) {
        outRgba = it->second;
        if (outRevision != nullptr) {
            const auto rev = revisions_.find(videoPath);
            *outRevision = rev != revisions_.end() ? rev->second : 0;
        }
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
    for (auto it = revisions_.begin(); it != revisions_.end();) it = pred(it->first) ? revisions_.erase(it) : std::next(it);
    for (auto it = metaCache_.begin(); it != metaCache_.end();) it = pred(it->first) ? metaCache_.erase(it) : std::next(it);
    for (auto it = queuedPaths_.begin(); it != queuedPaths_.end();) it = pred(it->first) ? queuedPaths_.erase(it) : std::next(it);
    for (auto it = failed_.begin(); it != failed_.end();) it = pred(it->first) ? failed_.erase(it) : std::next(it);
    queue_.erase(std::remove_if(queue_.begin(), queue_.end(), pred), queue_.end());
    for (auto it = netInfo_.begin(); it != netInfo_.end();) it = pred(it->first) ? netInfo_.erase(it) : std::next(it);
    for (auto it = netFailed_.begin(); it != netFailed_.end();) it = pred(it->first) ? netFailed_.erase(it) : std::next(it);
    for (auto it = netQueued_.begin(); it != netQueued_.end();) it = pred(it->first) ? netQueued_.erase(it) : std::next(it);
    for (auto it = netItems_.begin(); it != netItems_.end();) it = pred(it->first) ? netItems_.erase(it) : std::next(it);
    for (auto it = netFolderVideo_.begin(); it != netFolderVideo_.end();) it = pred(it->first) ? netFolderVideo_.erase(it) : std::next(it);
    // (Turned pictures' counters: a vault address must not stay. A worker that read one sees it change.)
    for (auto it = invalidations_.begin(); it != invalidations_.end();) it = pred(it->first) ? invalidations_.erase(it) : std::next(it);
    netQueue_.erase(std::remove_if(netQueue_.begin(), netQueue_.end(), pred), netQueue_.end());
    netPartials_.erase(std::remove_if(netPartials_.begin(), netPartials_.end(), [&](const NetPartial& p) { return pred(p.uri); }),
                       netPartials_.end());
    // Folder mosaics: a folder that moved / was deleted goes entirely; a member that went is dropped
    // from its folder's roster, whose mosaic is composed again from what is left.
    for (auto it = localFolders_.begin(); it != localFolders_.end();) {
        if (pred(it->first)) {
            for (const std::string& m : it->second.members) {
                const auto r = localMemberFolder_.find(m);
                if (r != localMemberFolder_.end() && r->second == it->first) localMemberFolder_.erase(r);
            }
            it = localFolders_.erase(it);
            continue;
        }
        auto& list = it->second.members;
        const std::size_t before = list.size();
        list.erase(std::remove_if(list.begin(), list.end(), pred), list.end());
        if (list.size() != before) {
            it->second.state = 0;  // asked again (a member's picture went)
            cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), it->first), cacheOrder_.end());
            cache_.erase(it->first);
            metaCache_.erase(it->first);
        }
        ++it;
    }
    for (auto it = localMemberFolder_.begin(); it != localMemberFolder_.end();) {
        it = pred(it->first) ? localMemberFolder_.erase(it) : std::next(it);
    }
    localMosaicQueue_.erase(std::remove_if(localMosaicQueue_.begin(), localMosaicQueue_.end(), pred),
                            localMosaicQueue_.end());
    for (auto it = netFolderMembers_.begin(); it != netFolderMembers_.end();) {
        if (pred(it->first)) {
            for (const NetMember& m : it->second) {
                const auto r = netMemberFolder_.find(m.uri);
                if (r != netMemberFolder_.end() && r->second == it->first) netMemberFolder_.erase(r);
            }
            it = netFolderMembers_.erase(it);
            continue;
        }
        auto& list = it->second;
        const std::size_t before = list.size();
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [&](const NetMember& m) { return pred(m.uri); }),
                   list.end());
        if (list.size() != before) {
            cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), it->first), cacheOrder_.end());
            cache_.erase(it->first);
            metaCache_.erase(it->first);
        }
        ++it;
    }
    for (auto it = netMemberFolder_.begin(); it != netMemberFolder_.end();) {
        it = pred(it->first) ? netMemberFolder_.erase(it) : std::next(it);
    }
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

void ThumbnailCache::setOrientationLookup(OrientationLookup lookup) {
    std::lock_guard<std::mutex> lk(mutex_);
    orientationLookup_ = std::move(lookup);
}

uint64_t ThumbnailCache::invalidationsLocked(const std::string& path) const {
    const auto it = invalidations_.find(path);
    return it == invalidations_.end() ? 0 : it->second;
}

uint64_t ThumbnailCache::invalidationsOf(const std::string& path) {
    std::lock_guard<std::mutex> lk(mutex_);
    return invalidationsLocked(path);
}

int ThumbnailCache::orientationFor(const std::string& path, long long size, long long mtime) {
    OrientationLookup lookup;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        lookup = orientationLookup_;
    }
    if (!lookup) return 0;
    // A local file: its size and date (seconds) to check the remembered turn against. (Not a vault file:
    // nothing about it is looked at.)
    if (size < 0 && path[0] == '/' && !vaultcrypto::hasExtension(path) && !VaultManager::isPrivatePath(path)) {
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0) {
            size = static_cast<long long>(st.st_size);
            mtime = static_cast<long long>(st.st_mtim.tv_sec);
        }
    }
    const int o = lookup(path, size, mtime);
    return o >= 1 && o <= 8 ? o : 0;
}

// The disk name of a thumbnail made with a remembered orientation: the plain one's key and the turn.
static std::string orientedKey(const std::string& key, int orientation) {
    return orientation != 0 ? key + "\no" + std::to_string(orientation) : key;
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
    int64_t pos = 0;      // where FFmpeg reads
    int64_t filePos = 0;  // where the remote file stands
    int64_t run = 0;      // read there in one go so far
    NetPartial kept;
    int seeks = 0;        // jumps in the remote file
    // Why it ended early: 1 a network video needs the link (no cushion), 2 stopped / vault locked, 3 too slow, 4 read error.
    int why = 0;
    // The decode slot (shared with the local worker) is held by this thumbnail now. Never while waiting
    // for the server: a read or seek gives it back and takes it again afterwards.
    ThumbnailCache* owner = nullptr;
    bool slotHeld = false;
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
    // (deadline false: everything but the deadline, while waiting for the local worker.)
    bool cancelled(bool deadlineCounts = true) {
        if (why == 0) {
            if (stop->load() || (vault && !vaultcrypto::hasKey())) why = 2;
            else if (!netplay::backgroundMayRead()) why = 1;
            else if (deadlineCounts && std::chrono::steady_clock::now() > deadline) why = 3;
        }
        return why != 0;
    }
    // Around a read or seek inside a decode step (FFmpeg's stream probe reads while it decodes): the
    // slot is given back first, so a visible local card does not wait for a slow or stalled server.
    bool ioBegin() {
        if (!slotHeld) return false;
        owner->netDecodeEnd();
        slotHeld = false;
        return true;
    }
    bool ioEnd(bool hadSlot) {
        if (hadSlot) slotHeld = owner->netDecodeBegin(*this);
        return !hadSlot || slotHeld;
    }
#ifdef PIXELVR_HAVE_MEDIA
    static int readCb(void* opaque, uint8_t* buf, int size) {
        auto* n = static_cast<NetRead*>(opaque);
        if (n->cancelled()) return AVERROR_EXIT;
        if (size <= 0) return 0;
        int64_t next = -1;                   // the first kept piece beyond pos
        NetPartial::Piece* onto = nullptr;  // the piece that ends at pos
        for (NetPartial::Piece& p : n->kept.pieces) {
            if (n->pos >= p.at && n->pos < p.end()) {
                const int have = static_cast<int>(std::min<int64_t>(size, p.end() - n->pos));
                std::memcpy(buf, p.data.data() + (n->pos - p.at), static_cast<std::size_t>(have));
                n->pos += have;
                return have;
            }
            if (p.end() == n->pos) onto = &p;
            if (p.at > n->pos && (next < 0 || p.at < next)) next = p.at;
        }
        const int64_t fileSize = n->file->size();
        if (fileSize >= 0 && n->pos >= fileSize) return AVERROR_EOF;
        // A small read at a new place; larger ones once it goes on there (an index of several MB: far fewer trips
        // to the server).
        const bool goesOn = n->filePos == n->pos;
        if (!goesOn) n->run = onto ? static_cast<int64_t>(onto->data.size()) : 0;  // (taken up again: at full size)
        int64_t want = n->run >= (1 << 20) ? 512 << 10 : n->run >= (256 << 10) ? 256 << 10 : 0;
        want = std::max<int64_t>(want, size);
        if (next >= 0) want = std::min(want, next - n->pos);
        const bool keep = n->kept.bytes + static_cast<std::size_t>(want) <= NetPartial::kMaxBytes;
        uint8_t* to = buf;
        std::size_t before = 0;
        if (keep) {
            if (!onto) {
                n->kept.pieces.push_back({n->pos, {}});
                onto = &n->kept.pieces.back();
            }
            before = onto->data.size();
            onto->data.resize(before + static_cast<std::size_t>(want));
            to = onto->data.data() + before;
        } else {
            want = std::min<int64_t>(want, size);
        }
        const bool hadSlot = n->ioBegin();
        int got = -1;
        if (goesOn || n->file->seek(n->pos)) {
            if (!goesOn) ++n->seeks;
            got = n->file->read(to, static_cast<int>(want));
        }
        n->filePos = got >= 0 ? n->pos + got : -1;
        n->run += std::max(0, got);
        if (keep) {
            onto->data.resize(before + static_cast<std::size_t>(std::max(0, got)));
            n->kept.bytes += static_cast<std::size_t>(std::max(0, got));
            got = std::min(got, size);
            if (got > 0) std::memcpy(buf, onto->data.data() + before, static_cast<std::size_t>(got));
        }
        if (!n->ioEnd(hadSlot)) return AVERROR_EXIT;  // (ended while waiting for the slot)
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
        n->pos = target;  // (the remote file follows at the next read that is not in memory)
        return target;
    }
    static int interruptCb(void* opaque) { return static_cast<NetRead*>(opaque)->cancelled() ? 1 : 0; }
#endif
};

bool ThumbnailCache::extractLocal(const std::string& path, std::vector<uint8_t>& outRgba, MediaMeta& outMeta,
                                  int orientation) {
    {
        std::unique_lock<std::mutex> lk(mutex_);
        // A visible card goes first: the network worker stops at its next decode step. A background file
        // lets a network step that is already waiting go first (else it could wait out a whole folder).
        if (localUrgent_) localBusy_ = true;
        slotCv_.wait(lk, [this] { return stop_.load() || (!netDecoding_ && (localUrgent_ || !netWantsSlot_)); });
        if (stop_.load()) {  // quitting: not a whole decode first (an 8K one takes seconds)
            localBusy_ = false;
            localUrgent_ = false;
            return false;
        }
        localBusy_ = true;
        netStats_.maxDecodes = std::max(netStats_.maxDecodes, ++decodesNow_);
    }
    const bool ok = extractThumbnailAndMeta(path, outRgba, outMeta, nullptr, orientation);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        --decodesNow_;
        localBusy_ = false;
        localUrgent_ = false;
        if (ok && !outRgba.empty()) ++netStats_.localMade;
    }
    slotCv_.notify_all();
    netCv_.notify_all();
    return ok;
}

bool ThumbnailCache::netDecodeBegin(NetRead& net) {
    std::unique_lock<std::mutex> lk(mutex_);
    const auto t0 = std::chrono::steady_clock::now();
    netWantsSlot_ = true;
    // (Waiting for the local worker is not the server's slowness: the deadline does not count meanwhile,
    // and moves on by the time waited.)
    while (localBusy_ && !net.cancelled(false)) slotCv_.wait_for(lk, std::chrono::milliseconds(50));
    netWantsSlot_ = false;
    net.deadline += std::chrono::steady_clock::now() - t0;
    if (net.cancelled()) {
        lk.unlock();
        slotCv_.notify_all();
        return false;
    }
    netDecoding_ = true;
    netStats_.maxDecodes = std::max(netStats_.maxDecodes, ++decodesNow_);
    return true;
}

void ThumbnailCache::netDecodeEnd() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        netDecoding_ = false;
        --decodesNow_;
    }
    slotCv_.notify_all();
}

void ThumbnailCache::setNetTimingForTest(int deadlineMs, int64_t retryMs) {
    std::lock_guard<std::mutex> lk(mutex_);
    netDeadlineMs_ = deadlineMs;
    netRetryMs_ = retryMs;
}

#ifdef PIXELVR_HAVE_MEDIA
namespace {
// A network file read through the thumbnail's NetRead callbacks (reads give the decode slot back meanwhile).
class NetPictureSource : public PictureByteSource {
public:
    NetPictureSource(int64_t size, std::function<int(uint8_t*, int)> rd, std::function<bool()> cancelled)
        : size_(size), rd_(std::move(rd)), cancelled_(std::move(cancelled)) {}
    int64_t size() const override { return size_; }
    int read(uint8_t* buf, int n) override {
        const int got = rd_(buf, n);
        return got == AVERROR_EOF ? 0 : got;
    }
    bool cancelled() const override { return cancelled_(); }

private:
    int64_t size_;
    std::function<int(uint8_t*, int)> rd_;
    std::function<bool()> cancelled_;
};
// Pictures a network thumbnail will download: a bigger file (a 100 MP panorama) is left alone.
constexpr int64_t kMaxNetPictureBytes = 48ll << 20;
}  // namespace

bool ThumbnailCache::extractPictureThumbnail(const std::string& path, const std::string& name,
                                             std::vector<uint8_t>& outRgba, MediaMeta& outMeta, NetRead* net,
                                             int orientation) {
    PictureDecodeOptions opts;
    opts.firstFrameOnly = true;
    opts.orientationOverride = orientation;  // (what the user turned it to: the thumbnail follows)
    opts.thumbWidth = kThumbW;
    opts.thumbHeight = kThumbH;
    opts.nameHint = name;
    DecodedPicture pic;
    if (!net) {
        if (!decodePicture(path, opts, pic)) return false;
    } else {
        const int64_t size = net->file->size();
        if (size > kMaxNetPictureBytes) return false;
        NetPictureSource src(
            size, [net](uint8_t* b, int n) { return NetRead::readCb(net, b, n); }, [net] { return net->cancelled(); });
        std::vector<uint8_t> bytes;
        PictureErrorKind kind = PictureErrorKind::None;
        if (!readPictureBytes(src, bytes, kind, static_cast<std::size_t>(kMaxNetPictureBytes))) return false;
        // The decode itself takes the shared decode slot (never together with a local decode).
        net->slotHeld = netDecodeBegin(*net);
        if (!net->slotHeld) return false;
        const bool ok = decodePictureFromMemory(bytes.data(), bytes.size(), opts, pic);
        netDecodeEnd();
        net->slotHeld = false;
        if (!ok) return false;
    }
    if (pic.frames.empty() || pic.frames[0].rgba.size() != kThumbBytes) return false;
    outRgba = std::move(pic.frames[0].rgba);
    outMeta.width = pic.sourceWidth;
    outMeta.height = pic.sourceHeight;
    outMeta.durationSec = 0.0;
    outMeta.fps = 0.0;
    outMeta.projectionHint = static_cast<int>(pic.projectionHint);
    outMeta.stereoHint = 0;  // (3D pictures are not supported yet)
    outMeta.ready = true;
    return true;
}
#endif

bool ThumbnailCache::extractThumbnailAndMeta(const std::string& videoPath,
                                             std::vector<uint8_t>& outRgba,
                                             MediaMeta& outMeta,
                                             NetRead* net, int orientation) {
#ifdef PIXELVR_HAVE_MEDIA
    // A picture: no stream probing, the whole file is read (over the network through the same reader as
    // a video thumbnail: its stop / network-video / deadline checks and decode slot) and decoded once.
    {
        std::string pictureName;
        if (net) pictureName = net->name;
        else if (vaultcrypto::isEncrypted(videoPath)) pictureName = vaultcrypto::storedName(videoPath);
        else pictureName = fs::path(videoPath).filename().string();
        if (isPictureFile(pictureName)) return extractPictureThumbnail(videoPath, pictureName, outRgba, outMeta, net, orientation);
    }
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
    // (Over the network each decode step takes the decode slot: never at the same time as a local one.)
    // (Reads and seeks inside a step give it back meanwhile: NetRead::ioBegin.)
    struct Slot {
        ThumbnailCache* self;
        NetRead* net;
        bool take() {
            if (net && !net->slotHeld) net->slotHeld = self->netDecodeBegin(*net);
            return !net || net->slotHeld;
        }
        void give() {
            if (net && net->slotHeld) self->netDecodeEnd();
            if (net) net->slotHeld = false;
        }
        ~Slot() { give(); }
    } slot{this, net};
    if (probe) {
        const bool found = slot.take() && avformat_find_stream_info(fmt, nullptr) >= 0;
        slot.give();
        if (!found) {
            avformat_close_input(&fmt);
            return false;
        }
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
            if (slot.take()) decodeCoverArt(fmt, cover, cw, ch);
            slot.give();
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
    outMeta.hAngle = hint.hAngle;
    outMeta.vAngle = hint.vAngle;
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
    // One picture, from a keyframe: slice threads only (frame threads read and decode extra frames before
    // the first comes out), non-key frames skipped, no reordering delay (dav1d: no frame queue), so the
    // keyframe's packet gives the picture.
    ctx->thread_count = 2;
    ctx->thread_type = FF_THREAD_SLICE;
    ctx->skip_frame = AVDISCARD_NONKEY;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->skip_loop_filter = AVDISCARD_ALL;
    AVDictionary* decOpts = nullptr;
    if (std::strcmp(dec->name, "libdav1d") == 0) av_dict_set(&decOpts, "max_frame_delay", "1", 0);
    const int opened = avcodec_open2(ctx, dec, &decOpts);
    av_dict_free(&decOpts);
    if (opened < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return false;
    }

    // Seek ~10% into the clip (clamped between 3s and 30s) to avoid black intros. Over the network only
    // when the file's index reaches that far: without one (an mkv without cues) FFmpeg reads its way
    // there, ~10% of the file; the first keyframe is taken instead. (Matroska loads its cues on the first
    // seek: a seek to the start, cheap either way, tells.)
    // (In the file's own clock: a TV recording's starts anywhere.)
    const double seekSec = std::clamp(outMeta.durationSec * 0.10, 3.0, 30.0) + fileClockStart(fmt);
    auto indexReaches = [&](double sec) {
        const int n = avformat_index_get_entries_count(st);
        const AVIndexEntry* last = n > 0 ? avformat_index_get_entry(st, n - 1) : nullptr;
        return last && last->timestamp != AV_NOPTS_VALUE && st->time_base.den > 0 &&
               static_cast<double>(last->timestamp) * av_q2d(st->time_base) >= sec - 1.0;
    };
    bool indexed = !net || indexReaches(seekSec);
    if (!indexed && outMeta.durationSec > 6.0) {
        // (A seek to before the start: with cues they load, and it lands on the first one. Without,
        // FFmpeg's generic seek reads up to the first keyframe (a seek to 0 would read on to the next
        // one) and indexes it; the byte seek back to it is the cheap way there (matroska would read on to
        // the next keyframe again for a time seek past its last index entry).)
        const int64_t first = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
        av_seek_frame(fmt, vIdx, first - 1, AVSEEK_FLAG_BACKWARD);
        indexed = indexReaches(seekSec);
        if (!indexed && avformat_index_get_entries_count(st) > 0) {
            av_seek_frame(fmt, vIdx, avformat_index_get_entry(st, 0)->pos, AVSEEK_FLAG_BYTE);
        }
        avcodec_flush_buffers(ctx);
    }
    if (outMeta.durationSec > 6.0 && indexed) {
        double targetSec = seekSec;
        int64_t ts = static_cast<int64_t>(targetSec * AV_TIME_BASE);
        av_seek_frame(fmt, -1, ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool gotFrame = false;

    // Only keyframes are decoded. H.264 I pictures that are not IDR and carry no recovery point never
    // count as one (some broadcast TS recordings, files cut out of a stream): after 50 packets without a
    // picture every picture is decoded (FFmpeg's H.264 decoder puts out none built on missing references;
    // it takes the next I picture when the stream uses one reference frame, else none comes out, as before
    // the keyframe-only decoder), and when none came out at all, once more from the start like that.
    const bool h264 = st->codecpar->codec_id == AV_CODEC_ID_H264;
    // The HDR SEI messages (the peak, HLG) ride in the packets: the ones read on the way to the
    // keyframe are scanned, as the engine does at open. SDR BT.709 never scans.
    const bool scanHdrSei = hdrMayCarrySei(st->codecpar);
    const int hdrLenSize = scanHdrSei ? hdrSeiLenSize(st->codecpar) : 0;
    HdrSeiScan hdrSei;
    auto decodeAttempt = [&]() {
        int packetsRead = 0;
        while (packetsRead < 300 && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vIdx) {
                if (scanHdrSei) hdrScanPacket(pkt->data, static_cast<size_t>(pkt->size), hdrLenSize, hdrSei);
                if (++packetsRead > 50 && h264) ctx->skip_frame = AVDISCARD_DEFAULT;
                if (!slot.take()) {
                    av_packet_unref(pkt);
                    break;
                }
                if (avcodec_send_packet(ctx, pkt) == 0) {
                    int rc = avcodec_receive_frame(ctx, frame);
                    if (rc == AVERROR(EAGAIN) && (pkt->flags & AV_PKT_FLAG_KEY)) {
                        // A decoder that holds the keyframe back for reordering (HEVC's output delay):
                        // drained, so it comes out now instead of after more packets.
                        avcodec_send_packet(ctx, nullptr);
                        rc = avcodec_receive_frame(ctx, frame);
                        if (rc != 0) avcodec_flush_buffers(ctx);  // (and on with the next packets)
                    }
                    if (rc == 0) {
                        gotFrame = true;
                        slot.give();
                        av_packet_unref(pkt);
                        break;
                    }
                }
                slot.give();
            }
            av_packet_unref(pkt);
        }
    };

    decodeAttempt();
    if (!gotFrame && outMeta.durationSec > 6.0 && indexed) {
        // Fallback to start of file if seek landed near EOF
        av_seek_frame(fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
        decodeAttempt();
    }
    if (!gotFrame && ctx->skip_frame != AVDISCARD_DEFAULT && (!net || !net->cancelled())) {
        ctx->skip_frame = AVDISCARD_DEFAULT;
        av_seek_frame(fmt, -1, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx);
        decodeAttempt();
    }

    // Interlaced pictures are deinterlaced on the CPU (src/media/deinterlace.hpp), so the card shows
    // the clean picture. One picture: the work frame's buffers move into `frame`.
    if (gotFrame) {
        AVFrame* deintWork = av_frame_alloc();
        if (deintWork != nullptr) {
            Deinterlacer deinterlacer;
            const AVFrame* use = deinterlacer.process(frame, deintWork);
            if (use != frame) {
                av_frame_unref(frame);
                av_frame_move_ref(frame, deintWork);
            }
            av_frame_free(&deintWork);
        }
    }

    // The layout decides the crop the way the player decides how to show the video: the file's own
    // stereo metadata first, then the file name (the player's rules), then the picture (a stereo pair's
    // halves repeat). Side-by-side (3D movies, VR180) shows the left eye, top-bottom the top one.
    std::string lowerName = net ? net->name : encrypted && vaultIo ? vaultIo->reader.name() : videoPath;
    if (const std::size_t slash = lowerName.find_last_of('/'); slash != std::string::npos) {
        lowerName = lowerName.substr(slash + 1);  // (folders say nothing about this file's layout)
    }
    for (char& c : lowerName) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const int fromMetadata = outMeta.stereoHint;
    const int fromPicture = (gotFrame && fromMetadata < 0) ? stereoFromPicture(frame) : -1;
    if (gotFrame && outMeta.stereoHint < 0) outMeta.stereoHint = std::max(0, fromPicture);
    const int fromName = stereoFromName(lowerName);
    // A 180 / 360 / fisheye video: its card is the view straight ahead of one eye. A lens word in the
    // name wins over the file's metadata here too, as it does when the file plays. A network entry's
    // name is its URI's last part, still percent-encoded and with its query: the lens word is read
    // from the URI itself (lensFromName takes the last part, cuts an http query and decodes it).
    const int nameLens = lensFromName(to_lower(net ? net->uri : lowerName));
    const LensShape cardLens =
        vrCardLens(lowerName, nameLens, outMeta.projectionHint, outMeta.hAngle, outMeta.vAngle);
    int layout = fromMetadata >= 0 ? fromMetadata : fromName >= 0 ? fromName : fromPicture;
    const int vrProj = nameLens > 0 ? 2
                       : outMeta.projectionHint > 0 ? outMeta.projectionHint
                       : is_vr360_text(lowerName) ? 1
                       : is_vr180_text(lowerName) || (gotFrame && vr180PairShape(frame->width, frame->height, layout)) ? 2
                                                                                                                       : 0;
    if (vrProj > 0 && layout <= 0 && gotFrame && frame->height > 0) {
        // (Its eyes by the frame's shape when nothing else said: a 180 eye is square, a 360 one 2:1.)
        const double ar = static_cast<double>(frame->width) / frame->height;
        if (vrProj == 2) layout = ar >= 1.6 ? 1 : ar <= 0.7 ? 2 : layout;
        else layout = ar >= 3.0 ? 1 : ar <= 1.3 ? 2 : layout;
    }
    bool ok = false;
    if (gotFrame && frame->width > 0 && frame->height > 0) {
        int srcW = frame->width;
        int srcH = frame->height;
        if (layout == 1 && srcW >= 2 * 64) {
            srcW = frame->width / 2;  // half-SBS halves are squeezed: scaling to the card's 16:9 unsqueezes them
        } else if (layout == 2 && srcH >= 2 * 64) {
            srcH = frame->height / 2;
        }

        // The shape as shown: non-square pixels and the display matrix (a phone's portrait video is
        // stored landscape with a turn). A mono video whose shape is far from the card's is fitted whole
        // (centred, transparent sides) and turned upright; stereo / VR frames and near-16:9 ones fill the
        // card as before (an eye of a VR180 frame is meant to fill it).
        double dispW = srcW;
        const AVRational sar = av_guess_sample_aspect_ratio(fmt, st, frame);
        if (sar.num > 0 && sar.den > 0) {
            const double pa = static_cast<double>(sar.num) / sar.den;
            if (pa >= 0.25 && pa <= 4.0) dispW *= pa;
        }
        int orient = sideDataOrientation(st, frame);
        if (orient < 1 || orient > 8) orient = 1;
        const bool turned = orient >= 5;
        const int upW = static_cast<int>(std::lround(turned ? srcH : dispW));
        const int upH = static_cast<int>(std::lround(turned ? dispW : srcH));
        const bool mono = layout <= 0;
        // (Scaled so that the centred card-sized part is the view straight ahead: cropped below.)
        double vrW = 1.0, vrH = 1.0;
        const bool vrCrop = orient == 1 &&
                            vrThumbnailCrop(vrProj, cardLens, static_cast<double>(srcW) / std::max(srcH, 1), vrW, vrH);
        const bool fit = !vrCrop && mono && (orient != 1 || thumbnailShouldFit(upW, upH, kThumbW, kThumbH));
        int outW = kThumbW, outH = kThumbH;  // the scaled size, before turning upright
        if (vrCrop) {
            outW = std::max(kThumbW, static_cast<int>(std::lround(kThumbW / vrW)));
            outH = std::max(kThumbH, static_cast<int>(std::lround(kThumbH / vrH)));
        }
        if (fit) {
            const double s = std::min(static_cast<double>(kThumbW) / upW, static_cast<double>(kThumbH) / upH);
            const int fw = std::clamp(static_cast<int>(std::lround(upW * s)), 1, kThumbW);
            const int fh = std::clamp(static_cast<int>(std::lround(upH * s)), 1, kThumbH);
            outW = turned ? fh : fw;
            outH = turned ? fw : fh;
        }
        // The HDR tags of this frame (thumbnails are always converted, at Normal: they are cached).
        const HdrInfo hdr = hdrPictureTags(*st, *frame, hdrSei);
        std::vector<uint8_t> scaled;
        if (scaleVideoToRgba(*frame, st->codecpar, srcW, srcH, outW, outH, hdr, 1.0f, scaled)) {
            int w = outW, h = outH;
            if (orient != 1) {
                std::vector<uint8_t> up;
                int nw = 0, nh = 0;
                applyExifOrientationRgba(scaled.data(), w, h, orient, up, nw, nh);
                scaled = std::move(up);
                w = nw;
                h = nh;
            }
            if (fit) padCentreRgba(scaled, w, h, kThumbW, kThumbH);
            if (vrCrop && (w != kThumbW || h != kThumbH)) {
                std::vector<uint8_t> view(static_cast<std::size_t>(kThumbW) * kThumbH * 4);
                const int x0 = (w - kThumbW) / 2, y0 = (h - kThumbH) / 2;
                for (int y = 0; y < kThumbH; ++y) {
                    std::memcpy(view.data() + static_cast<std::size_t>(y) * kThumbW * 4,
                                scaled.data() + (static_cast<std::size_t>(y + y0) * w + x0) * 4,
                                static_cast<std::size_t>(kThumbW) * 4);
                }
                scaled = std::move(view);
                w = kThumbW;
                h = kThumbH;
            }
            outRgba = std::move(scaled);
            ok = static_cast<int>(outRgba.size()) == kThumbW * kThumbH * 4;
            if (ok) outMeta.hdrMark = 1;  // made by a build with the HDR conversion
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
    (void)orientation;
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

// A folder mosaic on the disk: the same .rgba/.meta pair as a thumbnail (a vault item encrypted).
static bool loadMosaicFile(const std::string& base, bool vault, std::vector<uint8_t>& rgba,
                           ThumbnailCache::MediaMeta& meta) {
    if (base.empty()) return false;
    std::string pixels, metaBytes;
    {
        std::ifstream in(base + ".rgba", std::ios::binary);
        if (!in) return false;
        pixels.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    {
        std::ifstream in(base + ".meta", std::ios::binary);
        if (!in) return false;
        metaBytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (vault) {
        std::string plainPixels, plainMeta;
        if (!vaultcrypto::decryptBlob(pixels, plainPixels) || !vaultcrypto::decryptBlob(metaBytes, plainMeta)) return false;
        pixels.swap(plainPixels);
        metaBytes.swap(plainMeta);
    }
    if (pixels.size() != kThumbBytes) return false;
    DiskMetaHeader hdr{};
    DiskMetaHints hints{};
    int mark = 0;
    if (!readMetaFields(reinterpret_cast<const char*>(metaBytes.data()), metaBytes.size(), hdr, hints, mark)) return false;
    meta.width = hdr.width;
    meta.height = hdr.height;
    meta.fps = hdr.fps;
    meta.durationSec = hdr.durationSec;
    meta.projectionHint = hints.projection;
    meta.stereoHint = hints.stereo;
    meta.hdrMark = mark;
    // (A mosaic whose largest video's thumbnail was not known yet was saved with no size: its info is
    // not ready, though the picture is.)
    meta.ready = hdr.width > 0 && hdr.height > 0;
    rgba.assign(pixels.begin(), pixels.end());
    return true;
}

static void saveMosaicFile(const std::string& base, bool vault, const std::vector<uint8_t>& rgba,
                           const ThumbnailCache::MediaMeta& meta, const std::string& source) {
    if (base.empty() || rgba.size() != kThumbBytes) return;
    const DiskMetaHeader hdr{kMetaMagicV2, meta.width, meta.height, meta.fps, meta.durationSec};
    const DiskMetaHints hints{meta.projectionHint, meta.stereoHint};
    if (vault) {
        std::string plain(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        plain.append(reinterpret_cast<const char*>(&hints), sizeof(hints));
        std::string encPixels, encMeta;
        if (vaultcrypto::encryptBlob(std::string(rgba.begin(), rgba.end()), encPixels) &&
            vaultcrypto::encryptBlob(plain, encMeta)) {
            std::error_code ec;
            fs::create_directories(fs::path(base).parent_path(), ec);
            fs::permissions(fs::path(base).parent_path(), fs::perms::owner_all, fs::perm_options::replace, ec);
            writeBytes(base + ".rgba", encPixels);
            writeBytes(base + ".meta", encMeta);
        }
        return;
    }
    {
        std::ofstream out(base + ".rgba", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(rgba.data()), static_cast<std::streamsize>(rgba.size()));
    }
    writeMeta(base + ".meta", meta, source);
}

// Where a local folder's mosaic is kept: by path and date, in the normal cache (or encrypted in the
// vault's thumbnail folder), so a changed folder gets a new one.
static std::string localFolderBase(const std::string& cacheDir, const std::string& dir, long long mtime) {
    const std::string key = "dir:" + dir + "\n" + std::to_string(mtime);
    if (VaultManager::isPrivatePath(dir)) {
        return VaultManager::instance().thumbsDir() + "/d" + std::to_string(fnv1a64(key));
    }
    return cacheDir + "/" + std::to_string(fnv1a64(key));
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
    // A picture the user turned: its thumbnail (turned) is kept under the name with the turn in it.
    const uint64_t gen = invalidationsOf(path);  // (before the turn is looked at)
    const int turned = orientationFor(path);
    const std::string key =
        orientedKey(vaultcrypto::hasExtension(path) ? fs::path(path).filename().string() : path, turned);
    const std::string base = dir + "/" + std::to_string(fnv1a64(key));
    MediaMeta meta{};
    auto parseMeta = [&](const std::string& plain) {
        DiskMetaHeader hdr{};
        DiskMetaHints hints{};
        int mark = 0;
        if (!readMetaFields(plain.data(), plain.size(), hdr, hints, mark)) return;
        meta.width = hdr.width;
        meta.height = hdr.height;
        meta.fps = hdr.fps;
        meta.durationSec = hdr.durationSec;
        meta.projectionHint = hints.projection;
        meta.stereoHint = hints.stereo;
        meta.hdrMark = mark;
        meta.ready = true;
    };
    auto saveMeta = [&] {
        const uint32_t magic = meta.hdrMark ? kMetaMagicV3 : kMetaMagicV2;
        const DiskMetaHeader hdr{magic, meta.width, meta.height, meta.fps, meta.durationSec};
        const DiskMetaHints hints{meta.projectionHint, meta.stereoHint};
        const DiskMetaHdrMark mark{meta.hdrMark};
        std::string plain(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        plain.append(reinterpret_cast<const char*>(&hints), sizeof(hints));
        if (magic == kMetaMagicV3) plain.append(reinterpret_cast<const char*>(&mark), sizeof(mark));
        std::string blob;
        if (vaultcrypto::encryptBlob(plain, blob)) writeBytes(base + ".meta", blob);
    };
    std::string blob, plain;
    if (readBytes(base + ".rgba", blob) && vaultcrypto::decryptBlob(blob, plain) && plain.size() == kThumbBytes) {
        std::string mb, mp;
        if (readBytes(base + ".meta", mb) && vaultcrypto::decryptBlob(mb, mp)) parseMeta(mp);
        if (!meta.ready) {
            std::vector<uint8_t> dummy;
            extractLocal(path, dummy, meta, turned);
            if (meta.ready) saveMeta();
        }
        fs::last_write_time(base + ".rgba", fs::file_time_type::clock::now(), ec);
        std::vector<uint8_t> data(plain.begin(), plain.end());
        std::lock_guard<std::mutex> lk(mutex_);
        if (!vaultcrypto::hasKey()) return;  // locked while reading
        if (invalidationsLocked(path) != gen) return;  // turned while it was read: made again (invalidate asked)
        remember(path, std::move(data));
        if (meta.ready) metaCache_[path] = meta;
        return;
    }
    std::vector<uint8_t> rgba;
    const bool ok = extractLocal(path, rgba, meta, turned);
    if (stop_.load()) return;
    // Turned (or turned back) while it was made: this one shows the old way up. Made again.
    if (orientationFor(path) != turned) {
        request(path, /*highPriority=*/true);
        return;
    }
    if (meta.ready) saveMeta();
    const bool made = ok && rgba.size() == kThumbBytes;
    if (made) {
        std::string enc;
        if (vaultcrypto::encryptBlob(std::string(rgba.begin(), rgba.end()), enc)) writeBytes(base + ".rgba", enc);
    }
    const long long failedStamp = made ? 0 : fileStamp(path);
    std::lock_guard<std::mutex> lk(mutex_);
    if (!vaultcrypto::hasKey()) return;
    if (invalidationsLocked(path) != gen) return;  // turned since: made again (invalidate asked)
    if (meta.ready) metaCache_[path] = meta;
    if (made) remember(path, std::move(rgba));
    else failed_[path] = {failedStamp, steadyMs() + kLocalFailureCheckMs};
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

// Once: 180 / 360 videos' thumbnails made before they showed the view straight ahead (the whole eye was
// squeezed into the card). Dropped and made again on the next visit: the plain cache by the source's name
// or format hint (its .meta says both), the vault's all at once (its files say nothing without the key;
// they are made again from the disk). (-2 / vault -3: VR180 known by its shape only, and fisheye cards.)
// The stamps live in the plain cache's folder (always made here): a folder that does not exist yet has
// nothing old in it, and must not lose the thumbnails made from now on at the next start.
static void dropVrThumbnailsOnce(const std::string& dir, bool vault, const std::string& stampDir) {
    std::error_code ec;
    if (dir.empty() || stampDir.empty()) return;
    const std::string stamp = stampDir + (vault ? "/.vr-ahead-3" : "/.vr-ahead-2");
    if (fs::exists(stamp, ec)) return;
    fs::create_directories(stampDir, ec);
    if (!fs::is_directory(dir, ec)) {
        std::ofstream(stamp) << "1";
        return;
    }
    std::vector<fs::path> metas;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() == ".meta") metas.push_back(e.path());
    }
    int dropped = 0;
    for (const fs::path& m : metas) {
        bool drop = vault;
        if (!drop) {
            std::ifstream in(m, std::ios::binary);
            DiskMetaHeader hdr{};
            if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) continue;
            DiskMetaHints hints{};
            if ((hdr.magic == kMetaMagicV2 || hdr.magic == kMetaMagicV3) &&
                !in.read(reinterpret_cast<char*>(&hints), sizeof(hints))) continue;
            if (hdr.magic == kMetaMagicV3) {  // the HDR mark sits between the hints and the path
                DiskMetaHdrMark mark{};
                if (!in.read(reinterpret_cast<char*>(&mark), sizeof(mark))) continue;
            }
            std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (const std::size_t slash = source.find_last_of('/'); slash != std::string::npos) source = source.substr(slash + 1);
            drop = hints.projection > 0 || vrNameIsImmersive(source) || vr180PairShape(hdr.width, hdr.height, hints.stereo);
        }
        if (!drop) continue;
        std::error_code te;
        fs::remove(fs::path(m).replace_extension(".rgba"), te);
        fs::remove(m, te);
        ++dropped;
    }
    std::ofstream(stamp) << "1";
    // (Not for the vault: a count would hint at it while it is locked, and its entries are all of them.)
    if (dropped > 0 && !vault) PIXELVR_LOG_INFO("Thumbnails: %d of 180 / 360 videos are made again", dropped);
}

// Once: thumbnails made before the crop followed the video's layout (3D side-by-side showed both eyes;
// a name with "ou" or "tb" anywhere showed only the top half). All are made again on the next visit.
static void dropThumbnailsForLayoutOnce(const std::string& dir) {
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return;
    const std::string stamp = dir + "/.layout-redone-2";  // (-2: portrait pictures and videos fitted, not stretched)
    if (fs::exists(stamp, ec)) return;
    std::vector<fs::path> drop;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const auto ext = e.path().extension();
        if (ext == ".rgba" || ext == ".meta") drop.push_back(e.path());
    }
    for (const fs::path& f : drop) {
        std::error_code te;
        fs::remove(f, te);
    }
    std::ofstream(stamp) << "1";
    if (!drop.empty()) PIXELVR_LOG_INFO("Thumbnails: made again once (%zu files: 3D layouts, portrait shapes)", drop.size());
}

static void lowerThreadPriority();

void ThumbnailCache::workerLoop() {
    lowerThreadPriority();
    // Once per start, before any thumbnails are made.
    pruneThumbnails(cacheDir_);
    dropWideThumbnailsOnce(cacheDir_);
    dropThumbnailsForLayoutOnce(cacheDir_);
    dropVrThumbnailsOnce(cacheDir_, false, cacheDir_);
    pruneVaultThumbs(VaultManager::instance().thumbsDir());
    dropVrThumbnailsOnce(VaultManager::instance().thumbsDir(), true, cacheDir_);
    {
        // Before v1.19 vault thumbnails were plain pictures inside the vault folder: gone for good.
        std::error_code ec;
        fs::remove_all(VaultManager::instance().internalVaultDir() + "/.thumbs", ec);
    }
    while (!stop_.load()) {
        // A folder mosaic first: composing is quick, and a card that is already listed should not show
        // the plain folder icon for a whole folder of other thumbnails.
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [this] {
                return stop_.load() || !localRemoveQueue_.empty() || !localMosaicQueue_.empty() ||
                       !hdrCheckQueue_.empty() || !queue_.empty();
            });
            if (stop_.load()) break;
            if (!hdrCheckQueue_.empty()) {
                // An opened HDR video: its cached entry may predate the conversion (quick disk read).
                const std::string p = hdrCheckQueue_.front();
                hdrCheckQueue_.pop_front();
                lk.unlock();
                checkHdrMarkOnDisk(p);
                continue;
            }
            if (!localRemoveQueue_.empty()) {
                // A folder that changed: its old mosaic on the disk is unused (deleted here, off the
                // frame thread and without mutex_).
                std::vector<std::string> bases(localRemoveQueue_.begin(), localRemoveQueue_.end());
                localRemoveQueue_.clear();
                lk.unlock();
                for (const std::string& base : bases) {
                    std::error_code ec;
                    fs::remove(base + ".rgba", ec);
                    fs::remove(base + ".meta", ec);
                }
                continue;
            }
            if (!localMosaicQueue_.empty()) {
                const std::string dir = localMosaicQueue_.front();
                localMosaicQueue_.pop_front();
                lk.unlock();
                handleLocalFolder(dir);
                continue;
            }
        }
        std::string path;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [this] {
                return stop_.load() || !localRemoveQueue_.empty() || !localMosaicQueue_.empty() ||
                       !hdrCheckQueue_.empty() || !queue_.empty();
            });
            if (stop_.load()) break;
            if (!localRemoveQueue_.empty() || !localMosaicQueue_.empty() || !hdrCheckQueue_.empty()) continue;  // (one arrived while this lock was taken)
            path = queue_.front();
            queue_.pop_front();
            LocalAsk ask;
            if (const auto q = queuedPaths_.find(path); q != queuedPaths_.end()) {
                ask = q->second;
                queuedPaths_.erase(q);
            }
            const int64_t now = steadyMs();
            if (now - ask.askedMs > kNetForgetMs) {
                // Not asked for in a while: no longer listed (the folder was left). Made when it is
                // listed again, instead of keeping network thumbnails waiting behind it.
                ++netStats_.localDropped;
                continue;
            }
            if (cache_.find(path) != cache_.end()) continue;  // requested again during the decode
            if (const auto fail = failed_.find(path); fail != failed_.end()) {
                if (now < fail->second.nextCheckMs) continue;
                fail->second.nextCheckMs = now + kLocalFailureCheckMs;
                const uint64_t gen = invalidationsLocked(path);
                lk.unlock();
                const long long stamp = fileStamp(path);
                lk.lock();
                const auto current = failed_.find(path);
                if (current == failed_.end() || invalidationsLocked(path) != gen) continue;
                if (current->second.stamp == stamp) {
                    current->second.nextCheckMs = steadyMs() + kLocalFailureCheckMs;
                    continue;  // unchanged: avoid another decode that would fail
                }
                failed_.erase(current);
            }
            localUrgent_ = ask.highMs != 0 && now - ask.highMs < kLocalVisibleMs;
        }

        if (path.empty() || path[0] != '/') {
            continue;
        }

        if (VaultManager::isPrivatePath(path)) {
            handlePrivate(path);
            localMemberMade(path);  // a vault folder's mosaic fills in too (only while unlocked)
            continue;
        }
        const std::string targetCacheDir = cacheDir_;
        // A picture the user turned: its thumbnail (turned) is kept under the name with the turn in it.
        const uint64_t gen = invalidationsOf(path);  // (before the turn is looked at)
        const int turned = orientationFor(path);
        const std::string baseHash = std::to_string(fnv1a64(orientedKey(path, turned)));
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
                    int mark = 0;
                    if (readMetaStream(min, hdr, hints, mark)) {
                        meta.width = hdr.width;
                        meta.height = hdr.height;
                        meta.fps = hdr.fps;
                        meta.durationSec = hdr.durationSec;
                        meta.projectionHint = hints.projection;
                        meta.stereoHint = hints.stereo;
                        meta.hdrMark = mark;
                        meta.ready = true;
                    }
                }
                if (!meta.ready) {
                    // Quick metadata probe if .meta was not cached yet (or is old)
                    std::vector<uint8_t> dummy;
                    extractLocal(path, dummy, meta, turned);
                    if (meta.ready) writeMeta(metaFile, meta, path);
                }
                fs::last_write_time(cacheFile, fs::file_time_type::clock::now(), ec);  // recently used
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (invalidationsLocked(path) != gen) continue;  // turned while it was read: made again
                    remember(path, std::move(data));
                    if (meta.ready) metaCache_[path] = meta;
                }
                localMemberMade(path);  // a folder card showing it fills in that cell
                continue;
            }
        }

        std::vector<uint8_t> rgba;
        MediaMeta meta{};
        bool ok = extractLocal(path, rgba, meta, turned);
        if (stop_.load()) break;  // (quitting: not "failed")
        if (orientationFor(path) != turned) {
            // Turned (or turned back) while it was decoded: this one shows the old way up. Made again.
            request(path, /*highPriority=*/true);
            continue;
        }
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
            {
                std::lock_guard<std::mutex> lk(mutex_);
                if (invalidationsLocked(path) != gen) continue;  // turned meanwhile: made again
                remember(path, std::move(rgba));
            }
            PIXELVR_LOG_INFO("Thumbnail generated for %s (%dx%d, %.0fs)",
                             log::shown(path).c_str(), meta.width, meta.height, meta.durationSec);
            localMemberMade(path);  // a folder card showing it fills in that cell
        } else {
            PIXELVR_LOG_WARN("Thumbnail generation failed for %s", log::shown(path).c_str());
            const long long stamp = fileStamp(path);
            std::lock_guard<std::mutex> lk(mutex_);
            if (invalidationsLocked(path) == gen) failed_[path] = {stamp, steadyMs() + kLocalFailureCheckMs};
        }
    }
}

// ---- Network shares ------------------------------------------------------------------------------
namespace {
// A network failure (server gone, too slow once) is tried again after netRetryMs_; one that ran past the
// deadline twice at the same size and date, or an unreadable file, only when it changed; a missing /
// refused login when the login changed (looked at once a second).
constexpr int64_t kLoginLookMs = 1'000;
// A folder card's note (which video it shows) is listed again after this long, date unchanged or not.
constexpr long long kFolderRelistSec = 24 * 3600;
long long unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
// The worker idle this long: the SFTP connection kept for the next thumbnail is closed.
constexpr int64_t kPoolIdleMs = 20'000;

// A folder note is line based: a member's name is stored with '%', line breaks and CRs escaped, so a
// name the server allows with one in it cannot break the roster.
std::string noteEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '%') out += "%25";
        else if (c == '\n') out += "%0A";
        else if (c == '\r') out += "%0D";
        else out.push_back(ch);
    }
    return out;
}
std::string noteUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// Where a network thumbnail is kept on disk: by address, size and date (a changed file is another
// one). Vault shares: in the vault's thumbnail folder, named so that only the key can match it.
std::string remoteBase(const std::string& cacheDir, const std::string& uri, long long size, long long mtime,
                       bool vault, int orientation = 0) {
    const std::string key = orientedKey(uri + "\n" + std::to_string(size) + "\n" + std::to_string(mtime), orientation);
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
    DiskMetaHeader hdr{};
    DiskMetaHints hints{};
    int mark = 0;
    if (!readMetaFields(data.data(), data.size(), hdr, hints, mark)) return false;
    meta.width = hdr.width;
    meta.height = hdr.height;
    meta.fps = hdr.fps;
    meta.durationSec = hdr.durationSec;
    meta.projectionHint = hints.projection;
    meta.stereoHint = hints.stereo;
    meta.hdrMark = mark;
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

// ---- Local folder mosaics -------------------------------------------------------------------------
void ThumbnailCache::pruneLocalFoldersLocked(int64_t now) {
    if (now - localFoldersPrunedMs_ < kNetForgetMs) return;
    localFoldersPrunedMs_ = now;
    for (auto it = localFolders_.begin(); it != localFolders_.end();) {
        if (now - it->second.askedMs <= kNetForgetMs) {
            ++it;
            continue;
        }
        // No longer listed (the folder was left): forget the roster, not the mosaic on the disk.
        for (const std::string& m : it->second.members) {
            const auto r = localMemberFolder_.find(m);
            if (r != localMemberFolder_.end() && r->second == it->first) localMemberFolder_.erase(r);
        }
        it = localFolders_.erase(it);
    }
}

// (mutex_ held) A share's roster nobody asked for in a while (the folder was left): forgotten, so
// browsing many shares does not accumulate them. The folder's picture stays in the cache / on the
// disk; folderDone goes with the roster, so a later visit lists it (or reads its note) again.
void ThumbnailCache::pruneNetFoldersLocked(int64_t now) {
    if (now - netFoldersPrunedMs_ < kNetForgetMs) return;
    netFoldersPrunedMs_ = now;
    for (auto it = netFolderMembers_.begin(); it != netFolderMembers_.end();) {
        const auto info = netInfo_.find(it->first);
        if (info != netInfo_.end() && now - info->second.askedMs <= kNetForgetMs) {
            ++it;
            continue;
        }
        for (const NetMember& m : it->second) {
            const auto r = netMemberFolder_.find(m.uri);
            if (r != netMemberFolder_.end() && r->second == it->first) netMemberFolder_.erase(r);
        }
        netFolderVideo_.erase(it->first);
        if (info != netInfo_.end() && info->second.folder) info->second.folderDone = info->second.diskTried = false;
        it = netFolderMembers_.erase(it);
    }
}

void ThumbnailCache::requestLocalFolder(const std::string& dir, const std::vector<std::string>& members,
                                        long long mtime, bool highPriority) {
    if (dir.empty() || dir[0] != '/') return;
    std::vector<std::string> ask;
    bool queueJob = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (stop_.load()) return;
        const bool vault = VaultManager::isPrivatePath(dir);
        if (vault && !vaultcrypto::hasKey()) return;  // locked: nothing is listed or kept
        const int64_t now = steadyMs();
        pruneLocalFoldersLocked(now);
        auto& f = localFolders_[dir];
        if (f.askedMs == 0) {
            f.mtime = mtime;
            f.members = members;
        } else if (f.mtime != mtime || f.members != members) {
            // The folder changed (or the browser listed it anew): the old mosaic goes and the roster
            // is the new one. (The disk entry is keyed by the date, so the old one is simply unused.)
            cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), dir), cacheOrder_.end());
            cache_.erase(dir);
            revisions_.erase(dir);
            metaCache_.erase(dir);
            for (const std::string& m : f.members) {
                const auto r = localMemberFolder_.find(m);
                if (r != localMemberFolder_.end() && r->second == dir) localMemberFolder_.erase(r);
            }
            // (The old picture on the disk is no longer used; the worker deletes it: not under mutex_
            // and not on the frame thread.)
            const std::string old = localFolderBase(cacheDir_, dir, f.mtime);
            if (!old.empty()) {
                localRemoveQueue_.push_back(old);
                queueJob = true;  // (wakes the worker, which also drains the removal queue)
            }
            f.mtime = mtime;
            f.members = members;
            f.state = 0;
            f.filled = 0;
            f.fromDisk = false;
        }
        f.askedMs = now;
        if (highPriority) f.highMs = now;
        for (const std::string& m : f.members) localMemberFolder_[m] = dir;
        if (f.state == 0) {
            f.state = 1;  // a compose job is queued (it lists the folder when nobody did)
            localMosaicQueue_.push_back(dir);
            queueJob = true;
        }
        if (highPriority) {
            // A visible card: its members' thumbnails are asked for (background priority, pixels
            // included). Not cached and not queued: the worker makes them now.
            bool anyCached = false;
            for (const std::string& m : f.members) {
                if (cache_.count(m) != 0) anyCached = true;
                else if (queuedPaths_.count(m) == 0) ask.push_back(m);
            }
            // (A folder listed while off screen and then scrolled into view: compose from the
            // members that are already there.)
            if (f.state == 2 && anyCached) {
                f.state = 1;
                localMosaicQueue_.push_back(dir);
                queueJob = true;
            }
        }
    }
    if (queueJob) cv_.notify_one();
    for (const std::string& m : ask) request(m, /*highPriority=*/false, /*forcePixels=*/true);
}

void ThumbnailCache::composeLocalFolder(const std::string& dir) {
    std::vector<std::string> roster, members;
    long long mtime = 0;
    bool vault = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = localFolders_.find(dir);
        if (it == localFolders_.end()) return;
        roster = it->second.members;
        mtime = it->second.mtime;
        vault = VaultManager::isPrivatePath(dir);
        if (vault && !vaultcrypto::hasKey()) {
            it->second.state = 0;
            return;
        }
    }
    if (roster.empty()) return;
    members = roster;
    members.resize(std::min<std::size_t>(members.size(), kLocalMosaicCells));
    std::vector<std::vector<uint8_t>> pics(members.size());
    std::vector<MediaMeta> metas(members.size());
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto c = cache_.find(members[i]);
            if (c != cache_.end() && c->second.size() == kThumbBytes) pics[i] = c->second;
            const auto m = metaCache_.find(members[i]);
            if (m != metaCache_.end() && m->second.ready) metas[i] = m->second;
        }
    }
    int filled = 0;
    for (const auto& p : pics) filled += p.empty() ? 0 : 1;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = localFolders_.find(dir);
        if (it == localFolders_.end() || it->second.mtime != mtime || it->second.members != roster) return;
        if (vault && !vaultcrypto::hasKey()) return;
        if (filled == 0) {
            it->second.state = 2;  // nothing made yet; a member arriving recomposes
            return;
        }
        // Never replace the picture with one holding fewer of the members: a mosaic read from the disk
        // (a restart) waits until every member is in memory, so a complete saved one is never overwritten
        // by a partial recomposition (a member's pixels may have left the cache since it was made).
        if (it->second.fromDisk) {
            if (filled < static_cast<int>(members.size())) return;
        } else if (filled <= it->second.filled) {
            return;
        }
        it->second.state = 3;
    }
    std::vector<uint8_t> mosaic;
    composeMosaic(mosaic, pics);
    MediaMeta meta{};
    for (std::size_t i = 0; i < pics.size(); ++i) {
        if (!pics[i].empty() && metas[i].ready) {
            meta = metas[i];
            break;
        }
    }
    saveMosaicFile(localFolderBase(cacheDir_, dir, mtime), vault, mosaic, meta, dir);
    std::lock_guard<std::mutex> lk(mutex_);
    const auto it = localFolders_.find(dir);
    if (it == localFolders_.end() || it->second.mtime != mtime || it->second.members != roster) return;
    if (vault && !vaultcrypto::hasKey()) return;
    remember(dir, std::move(mosaic));
    it->second.filled = filled;
    it->second.fromDisk = false;
    if (meta.ready) metaCache_[dir] = meta;
}

void ThumbnailCache::localMemberMade(const std::string& path) {
    std::string folder;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = localMemberFolder_.find(path);
        if (it == localMemberFolder_.end()) return;
        folder = it->second;
        const auto f = localFolders_.find(folder);
        if (f == localFolders_.end()) return;
        if (f->second.state == 1) return;  // the queued job composes with it
    }
    composeLocalFolder(folder);
}

void ThumbnailCache::handleLocalFolder(const std::string& dir) {
    std::vector<std::string> members;
    long long mtime = 0;
    bool vault = false, needList = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = localFolders_.find(dir);
        if (it == localFolders_.end() || it->second.state != 1) return;
        members = it->second.members;
        mtime = it->second.mtime;
        vault = VaultManager::isPrivatePath(dir);
        if (vault && !vaultcrypto::hasKey()) {
            it->second.state = 0;
            return;
        }
        needList = members.empty();
    }
    if (needList) {
        // Nobody listed it for us (a bookmark, or a folder without a preview): one level, pictures
        // and videos in name order, audio only when there is nothing else. (Encrypted vault files
        // cannot be told apart here: the browser lists a vault folder.)
        std::vector<std::string> media, sound;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path p = it->path();
            const std::string name = p.filename().string();
            if (name.empty() || name[0] == '.') continue;
            std::error_code sec;
            if (it->is_directory(sec)) continue;
            if (isPictureFile(name) || isVideoFile(name)) media.push_back(name);
            else if (isAudioFile(name)) sound.push_back(name);
        }
        std::sort(media.begin(), media.end());
        std::sort(sound.begin(), sound.end());
        if (media.empty()) media = sound;
        if (media.size() > static_cast<std::size_t>(kLocalMosaicCells)) media.resize(kLocalMosaicCells);
        members.clear();
        for (const std::string& n : media) members.push_back(dir + "/" + n);
        bool empty = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            const auto f = localFolders_.find(dir);
            if (f == localFolders_.end() || f->second.state != 1 || f->second.mtime != mtime) return;
            if (f->second.members.empty()) {
                // (A browser list that arrived meanwhile is the better one: it follows its own order.)
                for (const std::string& m : members) localMemberFolder_[m] = dir;
                f->second.members = members;
            }
            members = f->second.members;
            empty = members.empty();
            if (empty) f->second.state = 2;  // no media: nothing to compose (asked again if it changes)
        }
        if (empty) return;
    }
    if (members.empty()) {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto f = localFolders_.find(dir);
        if (f != localFolders_.end()) f->second.state = 2;
        return;
    }
    // Made before, at this folder date: from the disk, the members are not read again.
    std::vector<uint8_t> rgba;
    MediaMeta meta{};
    if (loadMosaicFile(localFolderBase(cacheDir_, dir, mtime), vault, rgba, meta)) {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto f = localFolders_.find(dir);
        if (f == localFolders_.end() || f->second.state != 1 || f->second.mtime != mtime) return;
        if (vault && !vaultcrypto::hasKey()) return;
        remember(dir, std::move(rgba));
        if (meta.ready) metaCache_[dir] = meta;
        f->second.state = 3;
        // (What the saved picture holds is not known here: it is only replaced once every member is in
        // memory, so a complete saved mosaic is never overwritten by a partial recomposition.)
        f->second.filled = 0;
        f->second.fromDisk = true;
        return;
    }
    composeLocalFolder(dir);
}



// (mutex_ held) A failure remembered for this file at this size and date is tried again when the file
// changed, when the login changed (kind 1) or after netRetryMs_ (kind 2).
bool ThumbnailCache::netRetryAllowedLocked(const std::string& uri, long long size, long long mtime, int64_t now) {
    const auto f = netFailed_.find(uri);
    if (f == netFailed_.end()) return true;
    NetFail& nf = f->second;
    bool again = nf.size != size || nf.mtime != mtime;  // changed: try the new one
    if (!again && nf.kind == 1 && now - nf.atMs >= kLoginLookMs) {
        nf.atMs = now;
        again = !SmbCredentialsManager::instance().loginBlocked(uri);  // signed in since
    }
    if (!again && nf.kind == 2) again = now - nf.atMs >= netRetryMs_;
    if (!again) return false;
    netFailed_.erase(f);
    return true;
}

// (mutex_ held) An entry changed on the share since it was last listed: its picture, info and record go
// (memory and disk; a folder's: which video it showed and its roster, not the members' own thumbnails).
void ThumbnailCache::forgetNetChangeLocked(const std::string& uri, long long size, long long mtime, bool folder,
                                           bool vault) {
    cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), uri), cacheOrder_.end());
    cache_.erase(uri);
    metaCache_.erase(uri);
    netItems_.erase(uri);
    std::error_code ec;
    if (folder) {
        netFolderVideo_.erase(uri);
        const auto list = netFolderMembers_.find(uri);
        if (list != netFolderMembers_.end()) {
            for (const NetMember& m : list->second) {
                const auto r = netMemberFolder_.find(m.uri);
                if (r != netMemberFolder_.end() && r->second == uri) netMemberFolder_.erase(r);
            }
            netFolderMembers_.erase(list);
        }
        const std::string note = remoteBase(cacheDir_, "dir:" + uri, size, mtime, vault);
        if (!note.empty() && mtime != 0) fs::remove(note + ".dir", ec);
        // The folder's mosaic is keyed by its address at that date.
        const std::string mosaic = remoteBase(cacheDir_, uri, 0, mtime, vault);
        if (!mosaic.empty()) {
            fs::remove(mosaic + ".rgba", ec);
            fs::remove(mosaic + ".meta", ec);
        }
        return;
    }
    const std::string old = remoteBase(cacheDir_, uri, size, mtime, vault);
    if (!old.empty()) {
        fs::remove(old + ".rgba", ec);
        fs::remove(old + ".meta", ec);
    }
}

// (mutex_ held) One member of a visible folder card: as requestNet for a file, but background priority
// (a member never pushes a visible card back) and the pixels are always wanted for the mosaic.
void ThumbnailCache::askNetMemberLocked(const std::string& uri, long long size, long long mtime, bool high) {
    if (stop_.load() || !isRemotePath(uri)) return;
    const int64_t now = steadyMs();
    const auto known = netInfo_.find(uri);
    const bool same = known != netInfo_.end() && known->second.askedMs != 0 && known->second.size == size &&
                      known->second.mtime == mtime && !known->second.folder;
    const bool vault = same ? known->second.vault : SmbCredentialsManager::isVaultShareUri(uri);
    if (vault && !vaultcrypto::hasKey()) return;
    NetInfo& info = same ? known->second : netInfo_[uri];
    if (info.askedMs != 0 && (info.size != size || info.mtime != mtime)) {
        forgetNetChangeLocked(uri, info.size, info.mtime, /*folder=*/false, vault);
    }
    if (info.size != size || info.mtime != mtime) info.slowMisses = 0, info.diskTried = false;
    info.size = size;
    info.mtime = mtime;
    info.askedMs = now;
    if (high) info.highMs = now;
    info.folder = false;
    info.vault = vault;
    if (cache_.find(uri) != cache_.end() || uri == netCurrent_) return;
    if (!netRetryAllowedLocked(uri, size, mtime, now)) return;
    if (netQueued_.find(uri) != netQueued_.end()) return;
    netQueue_.push_back(uri);
    netQueued_[uri] = true;
    if (!netWorker_.joinable()) netWorker_ = std::thread([this] { netLoop(); });
    netCv_.notify_one();
}

void ThumbnailCache::requestNet(const std::string& uri, long long size, long long mtime, bool highPriority, bool folder) {
#ifndef PIXELVR_HAVE_MEDIA
    return;  // (no FFmpeg: no network thumbnails; the worker never starts)
#endif
    if (!isRemotePath(uri)) return;
    const int64_t now = steadyMs();
    std::lock_guard<std::mutex> lk(mutex_);
    if (stop_.load()) return;
    pruneNetFoldersLocked(now);
    // Called for every listed entry on every frame: an entry already known at this size and date skips
    // working out whether it is on a vault share (it parses the address). (Locking the vault clears the
    // known entries of its shares: clearPrivateThumbs.)
    const auto known = netInfo_.find(uri);
    const bool same = known != netInfo_.end() && known->second.askedMs != 0 && known->second.size == size &&
                      known->second.mtime == mtime && known->second.folder == folder;
    const bool vault = same ? known->second.vault : SmbCredentialsManager::isVaultShareUri(uri);
    if (vault && !vaultcrypto::hasKey()) return;  // locked: nothing is asked for or kept
    NetInfo& info = same ? known->second : netInfo_[uri];
    if (same) {
        info.askedMs = now;
        if (highPriority) info.highMs = now;
    } else if (info.askedMs != 0 && (info.size != size || info.mtime != mtime)) {
        forgetNetChangeLocked(uri, info.size, info.mtime, info.folder, vault);
        info.folderDone = false;
        info.mosaicFilled = 0;
        info.mosaicFromDisk = false;
    }
    if (info.size != size || info.mtime != mtime) info.slowMisses = 0, info.diskTried = false;
    info.size = size;
    info.mtime = mtime;
    info.askedMs = now;
    if (highPriority) info.highMs = now;
    info.folder = folder;
    info.vault = vault;
    // (Copied: asking for members may add entries to netInfo_, which can invalidate `info`.)
    const bool folderDone = info.folderDone;
    const int64_t highMs = info.highMs;
    // A visible folder card: keep its members' thumbnails asked for (each arrival recomposes the
    // mosaic). Background requests of folders not on screen do not start member reads.
    if (folder && now - highMs < kLocalVisibleMs) {
        const auto list = netFolderMembers_.find(uri);
        if (list != netFolderMembers_.end()) {
            for (const NetMember& m : list->second) askNetMemberLocked(m.uri, m.size, m.mtime, /*high=*/true);
        }
    }
    if (!highPriority && (cache_.count(uri) != 0 || netQueued_.count(uri) != 0 || uri == netCurrent_)) return;
    if (cache_.find(uri) != cache_.end() || uri == netCurrent_) return;
    if (folder && folderDone) return;  // its one listing (or disk note) has been used
    if (!netRetryAllowedLocked(uri, size, mtime, now)) return;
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

bool ThumbnailCache::localUrgentLocked() const {
    if (localBusy_ && localUrgent_) return true;
    if (queue_.empty()) return false;
    // (Visible cards are moved to the front each frame: if the first is not one, none is queued.)
    const auto q = queuedPaths_.find(queue_.front());
    return q != queuedPaths_.end() && q->second.highMs != 0 && steadyMs() - q->second.highMs < kLocalVisibleMs;
}

// Lowest priority: never competes with the headset's own threads or a video's decoding. (The decoder's
// own threads inherit it.)
static void lowerThreadPriority() {
#ifdef __linux__
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
    sched_param sp{};
    sp.sched_priority = 0;
    sched_setscheduler(0, SCHED_BATCH, &sp);
#endif
}

void ThumbnailCache::netLoop() {
    lowerThreadPriority();
    bool pooled = false;  // an SFTP connection may be kept for the next thumbnail (remoteOpen smallReads)
    while (!stop_.load()) {
        std::string uri;
        long long size = 0, mtime = 0;
        bool folder = false, diskOnly = false;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            auto ready = [this] { return stop_.load() || !netQueue_.empty(); };
            if ((pooled || !netPartials_.empty()) && !netCv_.wait_for(lk, std::chrono::milliseconds(kPoolIdleMs), ready)) {
                // Nothing to do for a while: the kept connection is closed (no idle SSH session on the
                // server, nor one on a login changed or removed meanwhile).
                // (Nor what was read for a thumbnail nobody asks for any more.)
                netPartials_.clear();
                if (!pooled) continue;
                pooled = false;
                lk.unlock();
                remoteDropIdleConns();
                continue;
            }
            netCv_.wait(lk, ready);
            if (stop_.load()) break;
            // After visible local cards.
            if (localUrgentLocked()) {
                netCv_.wait_for(lk, std::chrono::milliseconds(250), [this] { return stop_.load(); });
                continue;
            }
            // The first queued one that may start now. Without room for a read (a network video opens, seeks or
            // runs low): one that was made before, from the disk - each is looked for there once, and stays in
            // the queue. The same for a server that did not answer just now. Ones not asked for in a while are dropped on the way.
            const bool noRoom = !netplay::backgroundMayRead();
            const int64_t now = steadyMs();
            // (Found or not is a flag: erasing from a deque invalidates every iterator, end() taken
            // before the loop included, so "pick == end()" afterwards compared a stale iterator and
            // could read a freed string: the crash after leaving a folder or stopping a network video.)
            auto pick = netQueue_.begin();
            bool picked = false;
            // Cards and strip items in view that were made before come first, all of them: a look on the disk each,
            // instead of waiting behind one that has to be read. (They stand at the front of the queue.)
            for (auto it = netQueue_.begin(); it != netQueue_.end(); ++it) {
                const auto info = netInfo_.find(*it);
                if (info == netInfo_.end() || info->second.highMs == 0 || now - info->second.highMs >= kLocalVisibleMs) break;
                if (info->second.diskTried || cache_.count(*it) != 0) continue;
                pick = it;
                picked = diskOnly = true;
                break;
            }
            for (auto it = netQueue_.begin(); !picked && it != netQueue_.end();) {
                const auto info = netInfo_.find(*it);
                if (info == netInfo_.end() || now - info->second.askedMs > kNetForgetMs) {
                    netQueued_.erase(*it);
                    it = netQueue_.erase(it);
                    continue;
                }
                diskOnly = noRoom || netplay::smbServerQuiet(*it);
                if (diskOnly && (info->second.diskTried || cache_.count(*it) != 0)) {
                    ++it;
                    continue;
                }
                pick = it;
                picked = true;
                break;
            }
            if (!picked) {
                netCv_.wait_for(lk, std::chrono::milliseconds(250), [this] { return stop_.load(); });
                continue;
            }
            uri = *pick;
            if (!diskOnly) {
                netQueue_.erase(pick);
                netQueued_.erase(uri);
            }
            const auto info = netInfo_.find(uri);
            if (info == netInfo_.end()) continue;  // (checked in the loop above; never read a missing one)
            size = info->second.size;
            mtime = info->second.mtime;
            folder = info->second.folder;
            if (diskOnly) info->second.diskTried = true;
            const auto f = netFailed_.find(uri);
            if (cache_.count(uri) || (f != netFailed_.end() && f->second.size == size && f->second.mtime == mtime)) continue;
            netCurrent_ = uri;
        }
        if (folder) handleRemoteFolder(uri, mtime, diskOnly);
        else handleRemote(uri, size, mtime, uri, size, mtime, diskOnly);
        if (!diskOnly) pooled = true;
        std::lock_guard<std::mutex> lk(mutex_);
        netCurrent_.clear();
        if (diskOnly && cache_.count(uri) != 0 && netQueued_.erase(uri) != 0) {  // (it came: nothing left to do)
            netQueue_.erase(std::remove(netQueue_.begin(), netQueue_.end(), uri), netQueue_.end());
        }
    }
}

// `key` (with the size and date it was asked for) is what the result is kept under: the video itself, or
// the folder whose card shows it.
void ThumbnailCache::handleRemote(const std::string& key, long long keySize, long long keyMtime, const std::string& uri,
                                  long long size, long long mtime, bool diskOnly) {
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
    // A picture the user turned: its thumbnail (turned) is kept under the name with the turn in it.
    const uint64_t gen = invalidationsOf(uri);  // (before the turn is looked at)
    const int turned = orientationFor(uri, size, mtime);
    const std::string base = remoteBase(cacheDir_, uri, size, mtime, vault, turned);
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
        if (invalidationsLocked(uri) != gen) return false;  // turned meanwhile: asked again by invalidate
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
            if (store(std::vector<uint8_t>(pixels.begin(), pixels.end()), meta, 2, nullptr)) netMemberMade(uri);
            return;
        }
    }
    if (diskOnly) return;  // (not made before: once there is room for a read)

    NetRead net;
    net.uri = uri;
    net.name = fileNameOf(uri);
    net.vault = vault;
    net.stop = &stop_;
    net.owner = this;
    net.kept.uri = uri;
    net.kept.size = size;
    net.kept.mtime = mtime;
    const auto t0 = std::chrono::steady_clock::now();
    const auto keepPart = [&] {  // (with mutex_ held) cut short: what was read stays for the next try
        if (net.why != 1 || net.kept.bytes == 0 || (vault && !vaultcrypto::hasKey())) return;
        netPartials_.push_back(std::move(net.kept));
        while (netPartials_.size() > NetPartial::kMaxFiles) netPartials_.pop_front();
    };
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto it = netPartials_.begin(); it != netPartials_.end(); ++it) {
            if (it->uri != uri) continue;
            if (it->size == size && it->mtime == mtime) net.kept = std::move(*it);
            netPartials_.erase(it);
            break;
        }
        ++netStats_.opened;
        net.deadline = t0 + std::chrono::milliseconds(netDeadlineMs_);
    }
    std::string err;
    // (A WebDAV request waiting for the server ends once the thumbnail is given up: quitting, a video
    // starting, the vault locking or the deadline.)
    net.file = openRemoteMedia(uri, err, /*smallReads=*/true, [&net] { return net.cancelled(); });
    if (!net.file && (net.why == 1 || net.why == 2)) {
        std::lock_guard<std::mutex> lk(mutex_);  // (stopped while opening: as below, not a failure)
        keepPart();
        ++netStats_.interrupted;
        if (!(vault && !vaultcrypto::hasKey())) netItems_[key].result = 4;
        return;
    }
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
    const bool ok = extractThumbnailAndMeta(uri, rgba, meta, &net, turned) && rgba.size() == kThumbBytes;
    NetItem item;
    item.bytes = std::max<int64_t>(0, net.file->bytesFetched());
    item.fileSize = net.file->size();
    item.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    item.seeks = net.seeks;
    net.file.reset();  // (the connection closes now, before anything is written)
    if (net.why == 1 || net.why == 2) {
        // A network video started (or the player stops / the vault locked): not a failure. Asked for
        // again while it is still listed, and made once the video has its cushion again.
        std::lock_guard<std::mutex> lk(mutex_);
        keepPart();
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
        int kind = net.why == 4 ? 2 : 3;  // a read error: the network; else the file (unreadable)
        if (net.why == 3) {
            // Too slow (a slow link, a huge keyframe, a file FFmpeg reads far into): tried again after a
            // while once; past the deadline a second time at this size and date, it is left until it
            // changes (not fetched for 30 s every few minutes forever).
            std::lock_guard<std::mutex> lk(mutex_);
            const auto info = netInfo_.find(key);
            const int misses = info != netInfo_.end() && stillAsked() ? ++info->second.slowMisses : 1;
            kind = misses >= 2 ? 3 : 2;
        }
        fail(kind, &meta);
        return;
    }
    if (orientationFor(uri, size, mtime) != turned) {
        // Turned (or turned back) while it was read: this one shows the old way up. Made again.
        std::lock_guard<std::mutex> lk(mutex_);
        askNetMemberLocked(uri, size, mtime, /*high=*/false);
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
    if (store(std::move(rgba), meta, 1, &item)) netMemberMade(uri);
#else
    (void)key, (void)keySize, (void)keyMtime, (void)uri, (void)size, (void)mtime;
#endif
}

void ThumbnailCache::handleRemoteFolder(const std::string& uri, long long mtime, bool diskOnly) {
#ifdef PIXELVR_HAVE_MEDIA
    const bool vault = SmbCredentialsManager::isVaultShareUri(uri);
    if (vault && !vaultcrypto::hasKey()) return;
    auto noPicture = [&](int kind) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        netFailed_[uri] = NetFail{0, mtime, kind, steadyMs()};
        netFolderVideo_[uri].clear();
        const auto roster = netFolderMembers_.find(uri);
        if (roster != netFolderMembers_.end()) {
            for (const NetMember& m : roster->second) {
                const auto r = netMemberFolder_.find(m.uri);
                if (r != netMemberFolder_.end() && r->second == uri) netMemberFolder_.erase(r);
            }
            netFolderMembers_.erase(roster);
        }
    };
    if (SmbCredentialsManager::instance().loginBlocked(uri)) {
        noPicture(1);
        return;
    }
    // Which videos it shows: from the disk while the folder's date is the same (no listing). The note
    // holds the largest video (what the card is judged by) and the members of its mosaic.
    const std::string pointer = mtime != 0 ? remoteBase(cacheDir_, "dir:" + uri, 0, mtime, vault) : std::string();
    if (mtime != 0 && pointer.empty()) return;  // (vault locked meanwhile)
    std::string base = uri;
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::string video;
    long long vSize = 0, vMtime = 0;
    std::vector<NetMember> members;
    const auto canShowInMosaic = [](const std::string& name) { return isPictureFile(name) || isVideoFile(name); };
    bool known = false;
    if (!pointer.empty()) {
        std::string data, plain;
        if (readBytes(pointer + ".dir", data) && (!vault || vaultcrypto::decryptBlob(data, plain))) {
            if (!vault) plain.swap(data);
            std::istringstream in(plain);
            std::string first;
            // A folder's date does not change when a file in it is replaced in place (or grows): a note
            // older than a day is listed again. (Notes without the listing time: listed again once.)
            if (std::getline(in, first) && first == "2") {
                std::string atLine, videoLine, szLine, mtLine, countLine;
                long long listedAt = -1;
                bool parsesOk = false;
                if (std::getline(in, atLine) && std::getline(in, videoLine) && std::getline(in, szLine) &&
                    std::getline(in, mtLine) && std::getline(in, countLine)) {
                    listedAt = std::atoll(atLine.c_str());
                    video = noteUnescape(videoLine);
                    vSize = std::atoll(szLine.c_str());
                    vMtime = std::atoll(mtLine.c_str());
                    const long long n = std::atoll(countLine.c_str());
                    bool ok = n >= 0 && n <= kNetMosaicCells;
                    for (long long i = 0; ok && i < n; ++i) {
                        std::string name, sz, mt;
                        if (!std::getline(in, name) || !std::getline(in, sz) || !std::getline(in, mt) || name.empty()) {
                            ok = false;
                            break;
                        }
                        members.push_back(NetMember{base + "/" + noteUnescape(name), std::atoll(sz.c_str()),
                                                    std::atoll(mt.c_str())});
                    }
                    // (The largest video is always one of the members, and no members means no video.)
                    parsesOk = ok && (members.empty() == video.empty());
                }
                const long long age = unixNow() - listedAt;
                // (No members in it is a note too: the folder has no media, so it is not listed again
                // on every start. A note that does not parse is listed again.)
                if (parsesOk && listedAt > 0 && age >= 0 && age < kFolderRelistSec) {
                    known = true;
                    std::error_code ec;
                    fs::last_write_time(pointer + ".dir", fs::file_time_type::clock::now(), ec);  // recently used
                } else {
                    members.clear();
                    video.clear();
                }
            } else {
                // An older note (which video the card shows): one member, the picture it showed before.
                std::string sz, mt, at;
                video = first;
                const long long listedAt = std::getline(in, sz) && std::getline(in, mt) && std::getline(in, at)
                                               ? std::atoll(at.c_str())
                                               : -1;
                const long long age = unixNow() - listedAt;
                if (listedAt > 0 && age >= 0 && age < kFolderRelistSec) {
                    vSize = std::atoll(sz.c_str());
                    vMtime = std::atoll(mt.c_str());
                    if (!video.empty()) members.push_back(NetMember{video, vSize, vMtime});
                    known = true;
                    std::error_code ec;
                    fs::last_write_time(pointer + ".dir", fs::file_time_type::clock::now(), ec);
                } else {
                    video.clear();
                }
            }
        }
    }
    if (known && ((!video.empty() && !canShowInMosaic(video)) ||
                  std::any_of(members.begin(), members.end(),
                              [&](const NetMember& member) { return !canShowInMosaic(member.uri); }))) {
        // A saved roster may have treated a playable music playlist as a visual file.
        // Read the folder again and drop its old mosaic.
        known = false;
        members.clear();
        video.clear();
        const std::string mosaic = remoteBase(cacheDir_, uri, 0, mtime, vault);
        if (!mosaic.empty()) {
            std::error_code ec;
            fs::remove(mosaic + ".rgba", ec);
            fs::remove(mosaic + ".meta", ec);
        }
    }
    if (!known && diskOnly) return;  // (listed once there is room for a read)
    if (!known) {
        // One listing of the folder (one level, as cheap as a file's header): its largest video.
        std::vector<RemoteEntry> list;
        std::string err;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            ++netStats_.listed;
        }
        // Ended between entries when the player stops, a network video starts or the vault locks.
        int deadlineMs = 0;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            deadlineMs = netDeadlineMs_;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadlineMs);
        bool interrupted = false, late = false;
        auto cancelled = [&] {
            if (stop_.load() || (vault && !vaultcrypto::hasKey()) || !netplay::backgroundMayRead()) interrupted = true;
            if (!interrupted && std::chrono::steady_clock::now() > deadline) late = true;
            return interrupted || late;
        };
        if (!listRemoteFolder(uri, list, err, cancelled)) {
            if (interrupted) {
                // Not a failure: asked for again while it is listed, once the video is paused or closed.
                std::lock_guard<std::mutex> lk(mutex_);
                ++netStats_.interrupted;
                return;
            }
            int kind = SmbCredentialsManager::instance().loginBlocked(uri) ? 1 : 2;
            if (late) {
                // (As a file's thumbnail: too slow twice at this date, left until the folder changes.)
                std::lock_guard<std::mutex> lk(mutex_);
                const auto info = netInfo_.find(uri);
                const int misses = info != netInfo_.end() && info->second.mtime == mtime ? ++info->second.slowMisses : 1;
                if (misses >= 2) kind = 3;
            }
            noPicture(kind);
            return;
        }
        long long best = -1;
        std::vector<const RemoteEntry*> media;
        for (const RemoteEntry& e : list) {
            if (e.dir || e.name.empty() || e.hidden || !canShowInMosaic(e.name)) continue;
            const long long sz = static_cast<long long>(e.size);
            if (sz > best) {
                best = sz;
                video = base + "/" + e.name;
                vSize = sz;
                vMtime = static_cast<long long>(e.mtime);
            }
            media.push_back(&e);
        }
        // In the folder's name order, up to the mosaic's cells; the largest video stays one of them
        // (the card is judged by it, and the info the card shows comes from its thumbnail).
        std::sort(media.begin(), media.end(),
                  [](const RemoteEntry* a, const RemoteEntry* b) { return a->name < b->name; });
        for (std::size_t i = 0; i < media.size() && members.size() < static_cast<std::size_t>(kNetMosaicCells); ++i) {
            members.push_back(NetMember{base + "/" + media[i]->name, static_cast<long long>(media[i]->size),
                                        static_cast<long long>(media[i]->mtime)});
        }
        if (!video.empty() && members.size() == static_cast<std::size_t>(kNetMosaicCells)) {
            bool hasMain = false;
            for (const NetMember& m : members) hasMain = hasMain || m.uri == video;
            if (!hasMain) members.back() = NetMember{video, vSize, vMtime};
        }
        if (!pointer.empty()) {
            std::string plain = "2\n" + std::to_string(unixNow()) + "\n" + noteEscape(video) + "\n" +
                                std::to_string(vSize) + "\n" + std::to_string(vMtime) + "\n" +
                                std::to_string(members.size()) + "\n";
            for (const NetMember& m : members) {
                const std::string prefix = base + "/";
                const std::string name = m.uri.size() > prefix.size() && m.uri.compare(0, prefix.size(), prefix) == 0
                                             ? m.uri.substr(prefix.size())
                                             : fileNameOf(m.uri);
                plain += noteEscape(name) + "\n" + std::to_string(m.size) + "\n" + std::to_string(m.mtime) + "\n";
            }
            std::string enc;
            if (!vault) writeBytes(pointer + ".dir", plain);
            else if (vaultcrypto::encryptBlob(plain, enc)) writeBytes(pointer + ".dir", enc);
        }
    }
    if (video.empty() || members.empty()) {
        noPicture(3);  // no video in it: asked again when the folder's date changes
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        auto& roster = netFolderMembers_[uri];
        for (const NetMember& m : roster) {
            const auto r = netMemberFolder_.find(m.uri);
            if (r != netMemberFolder_.end() && r->second == uri) netMemberFolder_.erase(r);
        }
        roster = members;
        for (const NetMember& m : members) netMemberFolder_[m.uri] = uri;
        netFolderVideo_[uri] = video;
        const auto info = netInfo_.find(uri);
        if (info != netInfo_.end() && info->second.mtime == mtime) {
            info->second.folderDone = true;
            // A fresh listing (the note was missing / a day old): the roster may differ from the picture
            // kept before, so nothing about that picture is known any more.
            if (!known) {
                info->second.mosaicFilled = 0;
                info->second.mosaicFromDisk = false;
            }
        }
    }
    // Made before at this folder date: from the disk, nothing over the network (an older note's single
    // picture loads as a 1x1 mosaic).
    const std::string mosaicBase = remoteBase(cacheDir_, uri, 0, mtime, vault);
    if (!mosaicBase.empty()) {
        std::vector<uint8_t> rgba;
        MediaMeta meta{};
        if (loadMosaicFile(mosaicBase, vault, rgba, meta)) {
            std::lock_guard<std::mutex> lk(mutex_);
            if (vault && !vaultcrypto::hasKey()) return;
            const auto info = netInfo_.find(uri);
            if (info == netInfo_.end() || info->second.mtime != mtime) return;
            netItems_[uri].result = 2;
            remember(uri, std::move(rgba));
            if (meta.ready) metaCache_[uri] = meta;
            // (Only replaced once every member is in memory: a complete saved mosaic must not be
            // overwritten by a partial recomposition.)
            info->second.mosaicFilled = 0;
            info->second.mosaicFromDisk = true;
            return;
        }
    }
    // From the members already in memory (usually none on the first pass): requestNet asks for them
    // while the card is visible, and every arrival recomposes the mosaic.
    composeNetFolder(uri);
#else
    (void)uri, (void)mtime;
#endif
}

// (worker, no mutex_ held) Composes the folder's mosaic from the members whose thumbnails are already in
// memory; it never starts a read itself. One cell per member in the roster's order, an empty cell until
// its member arrives.
void ThumbnailCache::composeNetFolder(const std::string& folderUri) {
#ifdef PIXELVR_HAVE_MEDIA
    std::vector<NetMember> members;
    std::string main;
    long long mtime = 0;
    bool vault = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto roster = netFolderMembers_.find(folderUri);
        if (roster == netFolderMembers_.end()) return;
        const auto info = netInfo_.find(folderUri);
        if (info == netInfo_.end()) return;
        members = roster->second;
        mtime = info->second.mtime;
        vault = info->second.vault;
        if (vault && !vaultcrypto::hasKey()) return;
        const auto v = netFolderVideo_.find(folderUri);
        if (v != netFolderVideo_.end()) main = v->second;
    }
    if (members.empty()) return;
    std::vector<std::vector<uint8_t>> pics(members.size());
    std::vector<MediaMeta> metas(members.size());
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto c = cache_.find(members[i].uri);
            if (c != cache_.end() && c->second.size() == kThumbBytes) pics[i] = c->second;
            const auto m = metaCache_.find(members[i].uri);
            if (m != metaCache_.end() && m->second.ready) metas[i] = m->second;
        }
    }
    int filled = 0;
    for (const auto& p : pics) filled += p.empty() ? 0 : 1;
    if (filled == 0) return;  // nothing yet: a member arriving composes it
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        const auto info = netInfo_.find(folderUri);
        if (info == netInfo_.end() || info->second.mtime != mtime) return;
        // As for local folders: never replace the picture with one holding fewer members, and wait
        // until every member is in memory before replacing one read from the disk.
        if (info->second.mosaicFromDisk) {
            if (filled < static_cast<int>(members.size())) return;
        } else if (filled <= info->second.mosaicFilled) {
            return;
        }
    }
    // The card is judged by its largest video: its info (resolution) is the folder's, and it is only
    // ready once that member's thumbnail is.
    MediaMeta meta{};
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (members[i].uri == main && !pics[i].empty() && metas[i].ready) {
            meta = metas[i];
            break;
        }
    }
    std::vector<uint8_t> mosaic;
    composeMosaic(mosaic, pics);
    saveMosaicFile(remoteBase(cacheDir_, folderUri, 0, mtime, vault), vault, mosaic, meta, folderUri);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (vault && !vaultcrypto::hasKey()) return;
        const auto info = netInfo_.find(folderUri);
        if (info == netInfo_.end() || info->second.mtime != mtime) return;
        remember(folderUri, std::move(mosaic));
        if (meta.ready) metaCache_[folderUri] = meta;
        netItems_[folderUri].result = 1;
        info->second.mosaicFilled = filled;
        info->second.mosaicFromDisk = false;
    }
#else
    (void)folderUri;
#endif
}

void ThumbnailCache::netMemberMade(const std::string& memberUri) {
    std::string folder;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = netMemberFolder_.find(memberUri);
        if (it == netMemberFolder_.end()) return;
        folder = it->second;
    }
    composeNetFolder(folder);
}

void ThumbnailCache::noteHdrVideoOpened(const std::string& path) {
    if (path.empty()) return;
    if (isRemotePath(path)) {
        // A share's entry is keyed by its listing: what the browser read of it says whether it has the mark.
        // (Not read yet: left alone, or a good one would be fetched over the network again.)
        {
            std::lock_guard<std::mutex> lk(mutex_);
            const auto m = metaCache_.find(path);
            if (m == metaCache_.end() || m->second.hdrMark || !netHdrRemade_.insert(path).second) return;
        }
        invalidate(path);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto m = metaCache_.find(path);
        if (m != metaCache_.end() && m->second.hdrMark) return;  // made with the conversion
        if (std::find(hdrCheckQueue_.begin(), hdrCheckQueue_.end(), path) != hdrCheckQueue_.end()) return;
        hdrCheckQueue_.push_back(path);
    }
    cv_.notify_all();
}

// The worker: the disk entry of an opened HDR video is checked for the HDR mark. One that has
// pixels but no mark predates the conversion and would stay pale: invalidated once, so it is made
// again, converted (invalidate re-asks it and recomposes the folder card that shows it).
void ThumbnailCache::checkHdrMarkOnDisk(const std::string& path) {
    const bool vault = VaultManager::isPrivatePath(path);
    if (vault && !vaultcrypto::hasKey()) return;
    if (!vault && (path.empty() || path[0] != '/')) return;
    std::string base;
    if (vault) {
        const std::string key = vaultcrypto::hasExtension(path) ? fs::path(path).filename().string() : path;
        base = VaultManager::instance().thumbsDir() + "/" + std::to_string(fnv1a64(orientedKey(key, orientationFor(path))));
    } else {
        base = cacheDir_ + "/" + std::to_string(fnv1a64(orientedKey(path, orientationFor(path))));
    }
    std::error_code ec;
    if (!fs::exists(base + ".rgba", ec)) return;  // nothing cached: the next request makes it converted
    int mark = 0;
    bool have = false;
    if (vault) {
        std::string blob, plain;
        DiskMetaHeader hdr{};
        DiskMetaHints hints{};
        if (readBytes(base + ".meta", blob) && vaultcrypto::decryptBlob(blob, plain)) {
            have = readMetaFields(plain.data(), plain.size(), hdr, hints, mark);
        }
    } else {
        std::ifstream in(base + ".meta", std::ios::binary);
        DiskMetaHeader hdr{};
        DiskMetaHints hints{};
        have = in && readMetaStream(in, hdr, hints, mark);
    }
    if (have && mark) return;  // made with the conversion
    invalidate(path);
}

void ThumbnailCache::invalidate(const std::string& path, long long size, long long mtime) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lk(mutex_);
    ++invalidations_[path];
    const bool net = isRemotePath(path);
    const bool vault = VaultManager::isPrivatePath(path);
    // What is kept on the disk for it: under every name the thumbnail can have (plain, and each turn). The
    // worker deletes them (not here: the frame thread calls this).
    auto removeDisk = [&](const std::function<std::string(int)>& baseFor) {
        for (int o = 0; o <= 8; ++o) {  // (0: the plain name; 1 is a name of its own: a file turned to 1 that is not)
            const std::string base = baseFor(o);
            if (!base.empty()) localRemoveQueue_.push_back(base);
        }
    };
    bool wake = false;
    // The memory: the picture and what is known about it (made again by the next request).
    cacheOrder_.erase(std::remove(cacheOrder_.begin(), cacheOrder_.end(), path), cacheOrder_.end());
    cache_.erase(path);
    metaCache_.erase(path);
    failed_.erase(path);
    queuedPaths_.erase(path);
    queue_.erase(std::remove(queue_.begin(), queue_.end(), path), queue_.end());
    revisions_.erase(path);  // (the card shows nothing until the new picture arrives, with a new revision)
    if (!net) {
        if (!vault) {
            removeDisk([&](int o) { return cacheDir_ + "/" + std::to_string(fnv1a64(orientedKey(path, o))); });
            wake = true;
        } else if (vaultcrypto::hasKey()) {
            const std::string key = vaultcrypto::hasExtension(path) ? fs::path(path).filename().string() : path;
            removeDisk([&](int o) {
                return VaultManager::instance().thumbsDir() + "/" + std::to_string(fnv1a64(orientedKey(key, o)));
            });
            wake = true;
        }
        // The folder card that shows it: composed again when the picture is back (a mosaic only ever grows,
        // so what it holds is reset; the old one on the disk goes so a restart does not bring it back).
        const auto mf = localMemberFolder_.find(path);
        if (mf != localMemberFolder_.end()) {
            const auto f = localFolders_.find(mf->second);
            if (f != localFolders_.end()) {
                f->second.filled = 0;
                f->second.fromDisk = false;
                const std::string old = localFolderBase(cacheDir_, f->first, f->second.mtime);
                if (!old.empty()) localRemoveQueue_.push_back(old);
                wake = true;
            }
        }
        // Asked for again at once (no card may be waiting: a mosaic member or the filmstrip is).
        const int64_t now = steadyMs();
        queuedPaths_[path].askedMs = now;
        queue_.push_back(path);
        wake = true;
    } else {
        netItems_.erase(path);
        netFailed_.erase(path);
        netQueued_.erase(path);
        netQueue_.erase(std::remove(netQueue_.begin(), netQueue_.end(), path), netQueue_.end());
        const auto info = netInfo_.find(path);
        const long long keySize = info != netInfo_.end() ? info->second.size : size;
        const long long keyMtime = info != netInfo_.end() ? info->second.mtime : mtime;
        const bool shareVault = vault && vaultcrypto::hasKey();
        if ((!vault || shareVault) && keySize >= 0) {
            removeDisk([&](int o) { return remoteBase(cacheDir_, path, keySize, keyMtime, vault, o); });
            if (keySize != size && size >= 0) {
                removeDisk([&](int o) { return remoteBase(cacheDir_, path, size, mtime, vault, o); });
            }
            wake = true;
        }
        const auto mf = netMemberFolder_.find(path);
        if (mf != netMemberFolder_.end()) {
            const auto fi = netInfo_.find(mf->second);
            if (fi != netInfo_.end()) {
                fi->second.mosaicFilled = 0;
                fi->second.mosaicFromDisk = false;
                const std::string old = remoteBase(cacheDir_, mf->second, 0, fi->second.mtime, fi->second.vault);
                if (!old.empty()) localRemoveQueue_.push_back(old);
                wake = true;
            }
        }
        // Made again while it is listed (a visible card asks every frame); a member of a folder card asked
        // for once more here, with the size and date it was keyed by.
        if (info != netInfo_.end() && !info->second.folder && keySize >= 0 && !(vault && !vaultcrypto::hasKey())) {
            const std::string uri = path;
            askNetMemberLocked(uri, keySize, keyMtime, /*high=*/false);
        }
    }
    if (wake) cv_.notify_one();
}

} // namespace pixelvr
