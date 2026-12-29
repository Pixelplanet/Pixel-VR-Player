#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pixelvr {

class ThumbnailCache {
public:
    struct MediaMeta {
        int width = 0;
        int height = 0;
        double fps = 0.0;
        double durationSec = 0.0;
        bool ready = false;
        // 3D / VR layout found in the file (metadata, else the picture):
        // projection 0 flat / 1 360 / 2 180, stereo 0 mono / 1 SBS / 2 TB, -1 unknown.
        int projectionHint = -1;
        int stereoHint = -1;
        // 1 when the picture was made by a build with the HDR conversion (docs/HDR_TO_SDR.md): an
        // HDR video opened whose cached entry lacks the mark gets it made again, converted.
        int hdrMark = 0;
        // The equirect span the file's bounds say (degrees, 0 = nothing said / 180). In memory only:
        // the .meta file's hint pair is unchanged, so a card read back from disk crops as 180.
        int hAngle = 0;
        int vAngle = 0;
    };

    // Thumbnail size: about 1:1 with a big card on the UI layer (256x144 was
    // magnified there; much larger would alias on the small cards, no mips).
    static constexpr int kWidth = 384;
    static constexpr int kHeight = 216;
    // A folder card shows a mosaic of its members: up to a 3x3 locally, up to a 2x2 on a share (each
    // member there is a network read, so fewer).
    static constexpr int kLocalMosaicCells = 9;
    static constexpr int kNetMosaicCells = 4;
    // The cell (x, y, w, h within the kWidth x kHeight picture) of member `index` when a mosaic shows
    // `count` members: the smallest grid that holds them (1x1, 2x1, 2x2, 3x2, 3x3), with a small gap
    // between the cells. Members past `count` have no cell (the layout is fixed by the folder's roster,
    // so a cell fills in when its member's thumbnail arrives).
    static void mosaicCell(int count, int index, int& x, int& y, int& w, int& h);

    ThumbnailCache();
    ~ThumbnailCache();

    // Requests thumbnail extraction/load and metadata probe for a path (non-blocking).
    // If highPriority is true, it is inserted at the front of the queue (e.g. visible page cards).
    // forcePixels asks for the picture even when the metadata is already known (a folder mosaic needs
    // the member's pixels); it never raises the priority, so it cannot push a visible card back.
    void request(const std::string& videoPath, bool highPriority = false, bool forcePixels = false);

    // The same for a video on a network share (smb:// sftp:// dav(s)://), with the size and modification
    // time from the listing: they key the thumbnail (a share can't be stat'd cheaply), so a changed file
    // gets a new one. Network thumbnails are made one at a time on a thread of their own, after visible
    // local cards (never decoding at the same time as a local one), with small reads, only while
    // a playing network video has its cushion (netplay::backgroundMayRead; those made before come from the
    // disk also without it), and for a vault share only while the vault is unlocked (stored encrypted, like vault files). Ask again each
    // frame while the file is listed: a queued file not asked for in a while is dropped (folder left).
    void requestRemote(const std::string& uri, long long size, long long mtime, bool highPriority = false);
    // A network folder's card (`mtime`: the folder's date from the listing): a mosaic of up to 4 pictures
    // / videos directly in it, found with one listing of the folder (remembered on disk until the
    // folder's date changes). Each member's thumbnail is made by the network worker under the usual
    // rules (one read at a time, nothing while a network video lacks its cushion, per-key failure memory, vault
    // shares only while unlocked); the mosaic composes what exists and fills in as members arrive.
    // get() / getMeta() with the folder's address. Members are asked for only while the card is visible.
    void requestRemoteFolder(const std::string& uri, long long mtime, bool highPriority = false);
    // The video a network folder's card is judged by (the largest video in it; "" while unknown / none).
    std::string remoteFolderVideo(const std::string& uri);
    // A local folder's card: a mosaic of up to 9 pictures / videos in it, `members` in the browser's name
    // order (empty: the worker lists the folder itself, for a folder the browser had no preview for).
    // The members' thumbnails are made by the local worker, only while the card is visible; the mosaic
    // composes what exists and fills in as they arrive. `mtime` (the folder's date) keys it on disk, so
    // a changed folder gets a new mosaic. get() / getMeta() with the folder's path.
    void requestLocalFolder(const std::string& dir, const std::vector<std::string>& members, long long mtime,
                            bool highPriority = false);

    // What network thumbnails cost (tests and measurements).
    struct NetItem {
        int result = 0;          // 1 made, 2 from the disk cache, 3 failed, 4 interrupted (made again later)
        long long bytes = 0;     // over the network, read-ahead included
        long long fileSize = 0;
        double seconds = 0.0;    // open to picture
        int seeks = 0;           // jumps the reader made
    };
    struct NetStats {
        int made = 0, fromDisk = 0, failed = 0, interrupted = 0, opened = 0, listed = 0;
        long long bytes = 0;
        int localMade = 0;     // local thumbnails decoded (not from the disk cache)
        int localDropped = 0;  // queued local files dropped: not asked for in a while (folder left)
        int maxDecodes = 0;    // most thumbnail decodes (local + network) seen running at once
    };
    NetStats netStats();
    bool netItem(const std::string& uri, NetItem& out);

    // Returns true and copies out the kWidth x kHeight RGBA pixels if ready. `outRevision` (when not
    // null) is set to a number that changes whenever a new picture is kept under this key: a folder
    // card's mosaic is composed again as its members arrive, and the card must show the newer one.
    bool get(const std::string& videoPath, std::vector<uint8_t>& outRgba, uint64_t* outRevision = nullptr);

    // Returns true and populates MediaMeta if probed.
    bool getMeta(const std::string& videoPath, MediaMeta& outMeta);

    // Tests only: a network thumbnail's deadline (default 30 s) and the wait before a network failure is
    // tried again (default 5 min).
    void setNetTimingForTest(int deadlineMs, int64_t retryMs);
    // Tests only: drop a kept picture from the memory as the cache cap would (its disk entry and the
    // folder's roster stay).
    void evictForTest(const std::string& path);

    // The orientation (1..8) the player remembers for a picture the user turned (0 = none: the file's own
    // is used): asked on the cache's workers for every picture it decodes, with the size and date
    // (seconds; -1 when not known) the answer may be checked against. The thumbnail is decoded with it
    // and kept on disk under a name that holds it, so a turned picture's thumbnail never meets the
    // plain one, also after a restart. Set once, before the first request.
    using OrientationLookup = std::function<int(const std::string& path, long long size, long long mtime)>;
    void setOrientationLookup(OrientationLookup lookup);
    // A picture was turned (or its file now carries the turn): its thumbnail goes from the memory and
    // the disk and is made again, and the folder card whose mosaic shows it is composed again. Only
    // this one picture: folder rosters and everything else stay. `size` / `mtime`: a network picture as
    // listed (its thumbnail is keyed by them); -1 for a local or vault picture. Nothing blocks.
    void invalidate(const std::string& path, long long size = -1, long long mtime = -1);

    // A video that plays turned out to be HDR (the engine's tags). A thumbnail cached before the HDR
    // conversion carries no mark in its .meta and would stay pale: such an entry is dropped once and
    // made again, converted (the check runs on the worker; nothing blocks). On a share only when
    // the browser has read the entry (it is keyed by the listing).
    void noteHdrVideoOpened(const std::string& path);

    // Forgets (in memory) every vault item: vault paths and any encrypted file. On lock.
    void clearPrivateThumbs();
    // Forgets (in memory) a path and everything under it (a file / folder that was moved or deleted).
    void forgetUnder(const std::string& path);

private:
    struct NetRead;
    // The parts of a share's file read for its thumbnail, kept while it is made and, when that is cut short, for the
    // next try (a large film's index alone is several MB).
    struct NetPartial {
        static constexpr std::size_t kMaxBytes = 24u << 20;  // per file; what is read beyond it is not kept
        static constexpr std::size_t kMaxFiles = 3;
        struct Piece {
            int64_t at = 0;
            std::vector<uint8_t> data;
            int64_t end() const { return at + static_cast<int64_t>(data.size()); }
        };
        std::string uri;
        long long size = 0, mtime = 0;
        std::vector<Piece> pieces;
        std::size_t bytes = 0;
    };
    void workerLoop();
    void netLoop();
    void requestNet(const std::string& uri, long long size, long long mtime, bool highPriority, bool folder);
    void handleRemote(const std::string& key, long long keySize, long long keyMtime, const std::string& uri,
                      long long size, long long mtime, bool diskOnly);  // (diskOnly: only if it was made before)
    void handleRemoteFolder(const std::string& uri, long long mtime, bool diskOnly);
    void handlePrivate(const std::string& path);  // vault items: encrypted thumbnails, internal folder
    // The worker: an opened HDR video's cached entry is checked for the HDR mark and invalidated
    // once when it lacks it (noteHdrVideoOpened).
    void checkHdrMarkOnDisk(const std::string& path);
    // Folder mosaics (all with mutex_ held, except the composition itself):
    void handleLocalFolder(const std::string& dir);       // worker: list if needed, load from disk, compose
    void composeLocalFolder(const std::string& dir);      // worker: compose from the members in memory
    void localMemberMade(const std::string& path);        // worker: a member's pixels are in memory
    void composeNetFolder(const std::string& folderUri);  // worker: compose from the members in memory
    void netMemberMade(const std::string& memberUri);     // worker: a member's pixels are in memory
    void askNetMemberLocked(const std::string& uri, long long size, long long mtime, bool high);
    bool netRetryAllowedLocked(const std::string& uri, long long size, long long mtime, int64_t now);
    void forgetNetChangeLocked(const std::string& uri, long long size, long long mtime, bool folder, bool vault);
    void pruneLocalFoldersLocked(int64_t now);
    void pruneNetFoldersLocked(int64_t now);  // shares' rosters nobody asks for any more
    template <class Pred> void forgetIf(Pred pred);
    // `orientation`: what orientationFor() said when this thumbnail was keyed (pictures only).
    bool extractThumbnailAndMeta(const std::string& videoPath,
                                 std::vector<uint8_t>& outRgba,
                                 MediaMeta& outMeta,
                                 NetRead* net = nullptr, int orientation = 0);
    bool extractPictureThumbnail(const std::string& path, const std::string& name, std::vector<uint8_t>& outRgba,
                                 MediaMeta& outMeta, NetRead* net, int orientation);
    // The local worker's decodes: one at a time with the network worker's (see localBusy_).
    bool extractLocal(const std::string& path, std::vector<uint8_t>& outRgba, MediaMeta& outMeta, int orientation = 0);
    // The remembered orientation of a picture (0 = none), asked of the lookup without mutex_ held; a local
    // path is looked at on the disk for the size and date.
    int orientationFor(const std::string& path, long long size = -1, long long mtime = -1);
    bool netDecodeBegin(NetRead& net);  // false: the thumbnail was cancelled while it waited
    void netDecodeEnd();
    bool localUrgentLocked() const;     // (mutex_ held) visible local cards wait for the local worker

    // How often each picture was invalidated (a turn): a worker that read or decoded a thumbnail before
    // that must not remember it afterwards (it shows the old way up). Only turned pictures are in it.
    std::unordered_map<std::string, uint64_t> invalidations_;  // (with mutex_ held)
    uint64_t invalidationsOf(const std::string& path);         // takes mutex_
    uint64_t invalidationsLocked(const std::string& path) const;
    std::string cacheDir_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    // Queued local files: when they were last asked for (a file not asked for in a while is no longer
    // listed and is dropped, as network ones), and last asked for as a visible card (high priority).
    struct LocalAsk {
        int64_t askedMs = 0;
        int64_t highMs = 0;
    };
    std::unordered_map<std::string, LocalAsk> queuedPaths_;
    // Local folder cards (with mutex_ held): the members the browser listed (or the worker found), the
    // folder's date the mosaic is keyed by, and how far it got: 0 nothing yet, 1 a job is queued,
    // 2 listed and no media, 3 a mosaic is in cache_. localMemberFolder_ maps a member back to its
    // folder, so a thumbnail arriving later recomposes the mosaic.
    struct LocalFolder {
        std::vector<std::string> members;
        long long mtime = 0;
        int64_t askedMs = 0;
        int64_t highMs = 0;
        int state = 0;
        // `filled` cells of this folder's mosaic are in cache_ (and on the disk), so a composition with
        // fewer never replaces it (a member's pixels can leave the in-memory cache again). `fromDisk`: the
        // mosaic came from the disk (nothing over the network is known about it) — it is only replaced
        // once every member is in memory, so a complete saved mosaic is never overwritten by a partial one.
        int filled = 0;
        bool fromDisk = false;
    };
    std::unordered_map<std::string, LocalFolder> localFolders_;
    std::unordered_map<std::string, std::string> localMemberFolder_;
    std::deque<std::string> localMosaicQueue_;
    std::deque<std::string> hdrCheckQueue_;  // opened HDR videos whose cached .meta mark is checked
    std::unordered_set<std::string> netHdrRemade_;  // on a share: made again for it, once per start
    std::deque<std::string> localRemoveQueue_;  // old mosaic / thumbnail files (their names without extension) for the worker to delete
    OrientationLookup orientationLookup_;
    int64_t netFoldersPrunedMs_ = 0;
    int64_t localFoldersPrunedMs_ = 0;
    // Decodes never run on both workers at once (the headset renders VR at 72-120 Hz on a phone SoC; two
    // software 8K decodes at once hurt). The local worker goes first: localBusy_ while it decodes (the
    // network worker waits at its next decode step); netDecoding_ while the network worker decodes one
    // step (the local one waits for it to end); netWantsSlot_ lets a waiting network step in between two
    // background local files. localUrgent_: the local worker is decoding a visible card.
    bool localBusy_ = false;
    bool localUrgent_ = false;
    bool netDecoding_ = false;
    bool netWantsSlot_ = false;
    int decodesNow_ = 0;
    std::condition_variable slotCv_;
    std::unordered_map<std::string, std::vector<uint8_t>> cache_;
    std::deque<std::string> cacheOrder_;  // insertion order: the oldest leave past kMaxCached
    // Changes whenever the picture kept under a key is replaced (get()'s outRevision): never repeats, so
    // a card that compares it to the one it drew notices even a mosaic that changes back and forth.
    std::unordered_map<std::string, uint64_t> revisions_;
    uint64_t revisionCounter_ = 0;
    void remember(const std::string& path, std::vector<uint8_t>&& rgba);  // with mutex_ held
    void dropCachedLocked(const std::string& path);  // with mutex_ held: gone from the memory (disk stays)
    std::unordered_map<std::string, MediaMeta> metaCache_;
    struct LocalFailure {
        long long stamp = 0;      // size and mtime when the attempt failed
        int64_t nextCheckMs = 0;  // throttle repeated checks for a visible card
    };
    std::unordered_map<std::string, LocalFailure> failed_;
    std::atomic<bool> stop_{false};
    std::thread worker_;

    // Network files (all with mutex_ held). netInfo_: size and mtime last listed (what the thumbnail
    // in memory, or the one queued, belongs to).
    struct NetInfo {
        long long size = 0, mtime = 0;
        int64_t askedMs = 0;  // last asked for (a queued job not asked for a while is dropped)
        int64_t highMs = 0;   // last asked for as a visible card (its members are kept asked for too)
        bool folder = false;  // a folder's card (requestRemoteFolder)
        bool vault = false;   // on a vault share (isVaultShareUri when it was first asked for)
        bool folderDone = false;  // the folder's one listing (or its disk note) has been used
        bool diskTried = false;   // looked for on the disk while the network had no room
        int slowMisses = 0;   // times it ran past the deadline at this size and date
        // A folder's mosaic: how many cells the kept one holds (a composition never replaces it with
        // fewer), and whether it came from the disk (only replaced once every member is in memory).
        int mosaicFilled = 0;
        bool mosaicFromDisk = false;
    };
    struct NetFail {
        long long size = 0, mtime = 0;
        int kind = 0;          // 1 login missing / refused, 2 network (server gone, too slow once), 3 unreadable
        int64_t atMs = 0;      // when it failed, or (login) when the login was last looked at
    };
    std::unordered_map<std::string, NetInfo> netInfo_;
    std::unordered_map<std::string, NetFail> netFailed_;
    std::deque<std::string> netQueue_;
    std::unordered_map<std::string, bool> netQueued_;
    std::unordered_map<std::string, NetItem> netItems_;
    std::unordered_map<std::string, std::string> netFolderVideo_;  // folder -> the video its card is judged by
    // Folder mosaics on shares: the folder's roster (name order, from its note or its one listing) and
    // the member -> folder map, so an arriving member recomposes it.
    struct NetMember {
        std::string uri;
        long long size = 0, mtime = 0;
    };
    std::unordered_map<std::string, std::vector<NetMember>> netFolderMembers_;
    std::unordered_map<std::string, std::string> netMemberFolder_;
    std::string netCurrent_;  // being made now (not queued again meanwhile)
    NetStats netStats_;
    // What was read for thumbnails that were cut short (a jump in the playing video): the next try goes on from
    // it instead of from the start. A few, in memory only, gone after a while; a vault share's when it locks.
    std::deque<NetPartial> netPartials_;
    int netDeadlineMs_ = 30'000;     // a thumbnail that takes longer is given up (stalled or very slow server)
    int64_t netRetryMs_ = 5 * 60'000;  // a network failure is tried again after this long
    std::condition_variable netCv_;
    std::thread netWorker_;  // started with the first network request
};

} // namespace pixelvr
