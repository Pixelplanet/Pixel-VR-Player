#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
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
    };

    // Thumbnail size: about 1:1 with a big card on the UI layer (256x144 was
    // magnified there; much larger would alias on the small cards, no mips).
    static constexpr int kWidth = 384;
    static constexpr int kHeight = 216;

    ThumbnailCache();
    ~ThumbnailCache();

    // Requests thumbnail extraction/load and metadata probe for a path (non-blocking).
    // If highPriority is true, it is inserted at the front of the queue (e.g. visible page cards).
    void request(const std::string& videoPath, bool highPriority = false);

    // The same for a video on a network share (smb:// sftp:// dav(s)://), with the size and modification
    // time from the listing: they key the thumbnail (a share can't be stat'd cheaply), so a changed file
    // gets a new one. Network thumbnails are made one at a time on a thread of their own, after visible
    // local cards (never decoding at the same time as a local one), with small reads, never while a
    // network video plays or buffers (netplay::busy; SMB ones not while one is open at all), and for a
    // vault share only while the vault is unlocked (stored encrypted, like vault files). Ask again each
    // frame while the file is listed: a queued file not asked for in a while is dropped (folder left).
    void requestRemote(const std::string& uri, long long size, long long mtime, bool highPriority = false);
    // A network folder's card (`mtime`: the folder's date from the listing): the picture and info of the
    // largest video directly in it, found with one listing of the folder (remembered on disk until the
    // folder's date changes) plus that video's thumbnail. get() / getMeta() with the folder's address.
    void requestRemoteFolder(const std::string& uri, long long mtime, bool highPriority = false);
    // The video a network folder's card shows ("" while unknown, or none in it).
    std::string remoteFolderVideo(const std::string& uri);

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

    // Returns true and copies out the kWidth x kHeight RGBA pixels if ready.
    bool get(const std::string& videoPath, std::vector<uint8_t>& outRgba);

    // Returns true and populates MediaMeta if probed.
    bool getMeta(const std::string& videoPath, MediaMeta& outMeta);

    // Tests only: a network thumbnail's deadline (default 30 s) and the wait before a network failure is
    // tried again (default 5 min).
    void setNetTimingForTest(int deadlineMs, int64_t retryMs);

    // Forgets (in memory) every vault item: vault paths and any encrypted file. On lock.
    void clearPrivateThumbs();
    // Forgets (in memory) a path and everything under it (a file / folder that was moved or deleted).
    void forgetUnder(const std::string& path);

private:
    struct NetRead;
    void workerLoop();
    void netLoop();
    void requestNet(const std::string& uri, long long size, long long mtime, bool highPriority, bool folder);
    void handleRemote(const std::string& key, long long keySize, long long keyMtime, const std::string& uri,
                      long long size, long long mtime);
    void handleRemoteFolder(const std::string& uri, long long mtime);
    void handlePrivate(const std::string& path);  // vault items: encrypted thumbnails, internal folder
    template <class Pred> void forgetIf(Pred pred);
    bool extractThumbnailAndMeta(const std::string& videoPath,
                                 std::vector<uint8_t>& outRgba,
                                 MediaMeta& outMeta,
                                 NetRead* net = nullptr);
    bool extractPictureThumbnail(const std::string& path, const std::string& name, std::vector<uint8_t>& outRgba,
                                 MediaMeta& outMeta, NetRead* net);
    // The local worker's decodes: one at a time with the network worker's (see localBusy_).
    bool extractLocal(const std::string& path, std::vector<uint8_t>& outRgba, MediaMeta& outMeta);
    bool netDecodeBegin(NetRead& net);  // false: the thumbnail was cancelled while it waited
    void netDecodeEnd();
    bool localUrgentLocked() const;     // (mutex_ held) visible local cards wait for the local worker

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
    void remember(const std::string& path, std::vector<uint8_t>&& rgba);  // with mutex_ held
    std::unordered_map<std::string, MediaMeta> metaCache_;
    std::unordered_map<std::string, long long> failed_;  // path -> size+mtime when it failed
    std::atomic<bool> stop_{false};
    std::thread worker_;

    // Network files (all with mutex_ held). netInfo_: size and mtime last listed (what the thumbnail
    // in memory, or the one queued, belongs to).
    struct NetInfo {
        long long size = 0, mtime = 0;
        int64_t askedMs = 0;  // last asked for (a queued job not asked for a while is dropped)
        bool folder = false;  // a folder's card (requestRemoteFolder)
        bool vault = false;   // on a vault share (isVaultShareUri when it was first asked for)
        int slowMisses = 0;   // times it ran past the deadline at this size and date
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
    std::unordered_map<std::string, std::string> netFolderVideo_;  // folder -> the video its card shows
    std::string netCurrent_;  // being made now (not queued again meanwhile)
    NetStats netStats_;
    int netDeadlineMs_ = 30'000;     // a thumbnail that takes longer is given up (stalled or very slow server)
    int64_t netRetryMs_ = 5 * 60'000;  // a network failure is tried again after this long
    std::condition_variable netCv_;
    std::thread netWorker_;  // started with the first network request
};

} // namespace pixelvr
