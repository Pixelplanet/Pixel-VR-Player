#pragma once
// Small cover thumbnails for the music queue's rows (docs/concepts/MUSIC_PLAYER_REDESIGN.md R2; owner
// decision 5, 2026-12-21: covers of tracks on a share are fetched in the background).
//
// One worker thread makes them, one at a time, the most urgent request first (the priority the App gives:
// the rows on view from the top, then the rest):
//   - a local track: its embedded cover, else the folder's cover.jpg / folder.jpg / ... (folder_cover);
//   - a track on a share (smb / sftp / dav): first one cover per folder ("album"), the folder's cover file
//     (one cached listing + one small image read). A folder without one is marked so (keyFor then gives
//     each of its tracks its own key) and each track's embedded cover is read instead: a folder of mixed
//     singles never shows one track's picture on every row. Every network step waits while the share is
//     busy with playback, by the rule of the tag probes and the late cover / lyrics lookups
//     (netplay::backgroundShareLookupShouldWait: never while a network read runs or just ended, on SMB never
//     while any stream is open). The worker never sits waiting on one share request: a request that must
//     wait is put back for a moment and the others (local covers) are served meanwhile. The rule is asked
//     between the steps, never from inside the lookup's own reads (they count as network activity
//     themselves); only an SMB stream opening meanwhile cuts a lookup short. A lookup cut short is tried
//     again later instead of being remembered as "no cover".
// Vault / private files and web addresses never get a key (no cover is ever read for them), so nothing of
// a locked vault is touched or kept here. Results stay in memory only (a capped LRU); only with Options::diskDir (the library's album
// covers, which are never private) they are kept on disk as well, under hashed names. Nothing is logged.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pixelvr {

// The cover key of a queue row: the track's path for a local file, its folder ("smb://host/share/album/")
// for a track on a share (one cover per album there), empty when the row gets no cover (vault / private
// files, encrypted files, http(s), empty paths). Pure.
std::string musicRowCoverKey(const std::string& path);

// A `size` x `size` RGBA square from any RGBA picture: the centre square cropped, box-filtered down, the
// corners rounded off in alpha (radius `radiusFrac` x size). Pure.
void squareCoverThumb(const uint8_t* rgba, int width, int height, int size, float radiusFrac,
                      std::vector<uint8_t>& out);

class MusicRowCovers {
public:
    static constexpr int kSize = 96;           // thumbnail edge, pixels
    static constexpr std::size_t kMaxKept = 160;  // pictures kept in memory (LRU)
    // What a lookup reads: Any = a local track (embedded, else the folder's cover file); FolderFile = a
    // share folder's cover file only; Embedded = a share track's embedded picture only.
    // Picture = `path` is a picture file itself (an album's cover in the library index).
    enum class Source { Any, FolderFile, Embedded, Picture };
    // The library's album cards use the same worker for bigger pictures kept on disk too (albumCoverKey).
    struct Options {
        int size = kSize;                   // thumbnail edge, pixels
        float radius = 0.10f;               // corners rounded in the picture (x size)
        std::size_t maxKept = kMaxKept;
        std::string diskDir;                // empty: memory only
        std::size_t maxDiskFiles = 600;     // the oldest go first
    };
    // Reads the cover picture of `path` (any size, RGBA). `cancelled` is asked while it reads; `mayUseNetwork`
    // before each network step (false: stop there). Sets `*interrupted` when either stopped it (tried again
    // later), else a false return means "none".
    using Loader = std::function<bool(const std::string& path, Source source, std::vector<uint8_t>& rgba, int& width,
                                      int& height, const std::function<bool()>& cancelled,
                                      const std::function<bool()>& mayUseNetwork, bool* interrupted)>;
    // Whether a background lookup on `uri` must wait now (network busy). Tests inject both.
    using WaitRule = std::function<bool(const std::string& uri)>;

    MusicRowCovers();  // the real loader (embedded / folder covers) and netplay's wait rule
    explicit MusicRowCovers(Options options);
    MusicRowCovers(Loader loader, WaitRule wait);
    MusicRowCovers(Loader loader, WaitRule wait, Options options);
    ~MusicRowCovers();
    MusicRowCovers(const MusicRowCovers&) = delete;
    MusicRowCovers& operator=(const MusicRowCovers&) = delete;

    // The key a row of `path` uses now: musicRowCoverKey(path), except a share track whose folder turned
    // out to have no cover file: then the track's own path (its embedded cover). Empty: no cover.
    std::string keyFor(const std::string& path);
    // Asks for `key` (keyFor of `path`), `path` the track that stands for it. Non-blocking; ask again every
    // frame while the row is on view: a request not renewed for a few seconds is dropped from the queue
    // (the row scrolled away), never read. `priority`: lower is made sooner (the App: 0 for the top row on
    // view); the lowest asked within the last moment counts.
    void request(const std::string& key, const std::string& path, int priority = 0);
    // The same for an album of the library index: `cover` / `coverIsTrack` as in MusicAlbum, `key` from
    // albumCoverKey. Asks nothing for a private path (the index has none; checked here once more).
    void requestAlbum(const std::string& key, const std::string& cover, bool coverIsTrack, int priority = 0);
    // One picture made of four covers (a playlist's card): top left, top right, bottom left, bottom right. A
    // quarter whose cover cannot be read stays dark. Nothing is asked when one of them is private.
    struct Part {
        std::string cover;
        bool coverIsTrack = false;
        bool operator==(const Part&) const = default;
    };
    void requestMosaic(const std::string& key, const std::vector<Part>& parts, int priority = 0);
    // The key of such a picture, of its parts' keys (albumCoverKey). Pure.
    static std::string mosaicKey(const std::vector<std::string>& keys);
    // Cover file and its stamp: another picture (or an edited one) is another key. Empty: no cover. Pure.
    static std::string albumCoverKey(const std::string& cover, uint64_t stamp);
    // The thumbnail (kSize x kSize RGBA) once made. False while pending, or when the track has no cover.
    bool get(const std::string& key, std::vector<uint8_t>& out);
    // 0 = unknown / pending, 1 = ready, 2 = no cover, 3 = a share folder without a cover file (its rows
    // use per-track keys, keyFor).
    int state(const std::string& key);
    // Forgets every picture and request (a vault lock, a moved folder: nothing is kept that should not be).
    void clear();
    // clear(), and the pictures on disk go too: files moved into the vault, or their share became private.
    // (The names on disk are hashes: which ones belong to them is not known, and they are quickly made again.)
    // The files are removed on the worker.
    void clearAll();
    // Tests: requests not yet made.
    int pendingForTest();

    // The default loader (see Source).
    static bool loadTrackCover(const std::string& path, Source source, std::vector<uint8_t>& rgba, int& width,
                               int& height, const std::function<bool()>& cancelled,
                               const std::function<bool()>& mayUseNetwork, bool* interrupted);

private:
    // Shared with the worker thread, which is detached: the App never waits on a share lookup at exit.
    struct Shared;
    std::shared_ptr<Shared> shared_;
};

}  // namespace pixelvr
