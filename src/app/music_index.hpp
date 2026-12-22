#pragma once
// The music library index (docs/MUSIC_PLAYER.md, "Stage 7 - library index (backend)"): which audio files
// lie in the library folders, their tags, and the Albums / Artists / Recently added / Recently played
// views and the search over them. No UI here.
//
// Threads: one background worker does every disk, network and tag read. Every MusicIndex call is
// non-blocking and safe on the XR frame thread: requests are queued, results are immutable snapshots
// (snapshot() copies one shared_ptr). The worker also frees old snapshots, so dropping one costs nothing.
//
// Privacy: vault files (.pvrv, the vault folder, vault shares) and other private paths never enter the
// index, its files or a log line; addresses with a login in them are refused; logs give counts only.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pixelvr {

struct AudioTags;
struct RemoteEntry;

struct MusicTrack {
    std::string path;    // local path or smb:// sftp:// dav(s):// address
    std::string title;   // the title tag, else the file name without its extension
    std::string artist;  // may be empty
    std::string albumArtist;  // the tag as written (often empty); see MusicAlbum::artist
    std::string album;        // the tag as written (empty: the album is the track's folder)
    int track = 0, disc = 0, year = 0;  // 0 = unknown
    double duration = 0.0;              // seconds, 0 = unknown
    bool compilation = false;           // tagged as part of a compilation
    bool embeddedCover = false;
    int64_t added = 0;  // Unix seconds: when it came into the library (first scan: the file's date)
};

// (Indexes below are into MusicLibrary's own tables: valid for that library only. `id` stays the same
// from one snapshot to the next, so a view can find its open album or artist again.)
struct MusicAlbum {
    uint64_t id = 0;
    std::string title;
    std::string artist;       // "Various Artists" for a compilation, empty when unknown
    bool compilation = false;
    bool fromFolder = false;  // no album tags: the tracks of one folder, `title` is the folder's name
    int year = 0;
    double duration = 0.0;
    int64_t added = 0;             // its newest track
    std::vector<uint32_t> tracks;  // in play order: disc, track number, file name
    // Cover source: a picture file in the album's folder, or (coverIsTrack) a track with an embedded
    // cover; empty when there is none.
    std::string cover;
    bool coverIsTrack = false;
};

struct MusicArtist {
    uint64_t id = 0;
    std::string name;              // empty: tracks without any artist (listed last)
    std::vector<uint32_t> albums;  // where this is the album artist; oldest year first, unknown years last
    std::vector<uint32_t> tracks;  // every track by them, guest tracks on compilations too; by title
};

// Lower case, without diacritics, typographic quotes and dashes made plain: what search and sorting
// compare ("Bjo\u0308rk" and "BJÖRK" are both "bjork"). Latin, Greek and Cyrillic. Pure.
std::string musicFold(std::string_view text);
// A key whose plain byte order is the natural order of `text`: folded, numbers by value ("2" before "10").
std::string musicSortKey(std::string_view text);

struct MusicSearchResult {
    std::vector<uint32_t> tracks, albums, artists;
};

// The library's tables. Immutable once built.
class MusicLibrary {
public:
    struct Item {
        std::shared_ptr<const MusicTrack> track;
        uint32_t root = 0;
    };
    // folder path -> name of the cover picture file in it
    using FolderCovers = std::unordered_map<std::string, std::string>;
    static std::shared_ptr<const MusicLibrary> build(std::vector<Item> items, const FolderCovers& covers);

    std::size_t size() const { return items_.size(); }
    // All tracks, by title.
    const MusicTrack& track(uint32_t i) const { return *items_[i].track; }
    uint32_t albumOf(uint32_t track) const { return albumOf_[track]; }
    uint32_t rootOf(uint32_t track) const { return items_[track].root; }  // index into MusicSnapshot::roots
    const std::vector<MusicAlbum>& albums() const { return albums_; }     // by title
    const std::vector<MusicArtist>& artists() const { return artists_; }  // by name
    const std::vector<uint32_t>& recentAlbums() const { return recentAlbums_; }  // newest first, all of them
    const std::vector<uint32_t>& recentTracks() const { return recentTracks_; }  // newest first, kRecentTracks
    static constexpr std::size_t kRecentTracks = 500;

    // The track at `path`, the album / artist with `id`; -1 when there is none.
    int find(std::string_view path) const;
    int albumById(uint64_t id) const;
    int artistById(uint64_t id) const;

    // Ignores case and diacritics; every word of the query must appear somewhere in the title, artist,
    // album artist or album (anywhere in a word). `limit` per list, 0 = all. An empty query finds
    // nothing. Memory only: about a millisecond for 10 000 tracks, so call it when the text changes,
    // not every frame.
    MusicSearchResult search(std::string_view query, std::size_t limit = 0) const;

private:
    struct SearchText {  // folded records, one after the other
        std::string text;
        std::vector<uint32_t> start;
        void add(std::initializer_list<std::string_view> fields);
        void find(const std::vector<std::string>& words, std::size_t limit, std::vector<uint32_t>& out) const;
    };
    std::vector<Item> items_;
    std::vector<uint32_t> albumOf_;
    std::vector<MusicAlbum> albums_;
    std::vector<MusicArtist> artists_;
    std::vector<uint32_t> recentAlbums_, recentTracks_;
    std::unordered_map<std::string_view, uint32_t> byPath_;  // (views of the tracks' own strings)
    SearchText trackText_, albumText_, artistText_;
};

enum class MusicRootState {
    Pending,      // not looked at yet in this session (entries of the last session are shown)
    Ready,        // read completely
    Unavailable,  // share not reachable, drive not there: its old entries are kept
    NeedsLogin,   // share without an accepted login: same; rescan() after signing in
};
struct MusicRoot {
    std::string path;
    MusicRootState state = MusicRootState::Pending;
    int tracks = 0;  // (0 for a folder inside another one of the list: they count there)
};

struct MusicPlayed {
    std::string path, title, artist;
    int64_t playedAt = 0;  // Unix seconds
    int track = -1;        // index into the library, -1 when the file is not in it
};

struct MusicSnapshot {
    uint64_t revision = 0;
    bool loaded = false;  // false until the cache of the last session has been read
    std::shared_ptr<const MusicLibrary> library;  // never null
    std::vector<MusicRoot> roots;
    std::vector<MusicPlayed> played;  // latest first
    bool available(uint32_t track) const {
        const uint32_t r = library->rootOf(track);
        return r < roots.size() && roots[r].state != MusicRootState::Unavailable &&
               roots[r].state != MusicRootState::NeedsLogin;
    }
};

struct MusicScanProgress {
    bool scanning = false;
    bool waiting = false;  // only shares are left and they wait for playback to leave the network alone
    int folders = 0;       // folders listed
    int found = 0;         // audio files seen
    int toRead = 0;        // new or changed files (grows while folders are listed)
    int read = 0;          // of those, done
    int unreadable = 0;    // of those, without readable tags or sound (left out of the library)
};

enum class MusicRootCheck { Ok, Invalid, Private, HasLogin };
// Whether `path` may be a library folder: an absolute local folder (not "/" or a system folder) or a
// folder on a share (SMB: at least the share, SFTP: at least one folder), nothing private, no login in
// the address. No disk access. `normalized` (optional) gets the form that is stored.
MusicRootCheck checkMusicRoot(const std::string& path, std::string* normalized = nullptr);

class MusicIndex {
public:
    struct Options {
        std::string configDir;  // empty: ~/.config/pixelvr
        std::string cacheDir;   // empty: ~/.cache/pixelvr
        std::vector<std::string> defaultRoots;  // while the user has no list of their own; empty: ~/Music
        std::size_t maxTracks = 100000;
        // Replaced in tests; empty: the player's own.
        // Reads one file's tags. `*interrupted`: `cancelled` stopped it (tried again later).
        std::function<bool(const std::string& path, AudioTags& out, const std::function<bool()>& cancelled,
                           bool* interrupted)> readTags;
        std::function<bool(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                           const std::function<bool()>& cancelled)> listShare;
        std::function<bool(const std::string& uri)> mustWait;  // network work on `uri` must yield now
        std::function<int64_t()> now;                          // Unix seconds
    };

    MusicIndex();
    explicit MusicIndex(Options options);
    ~MusicIndex();  // stops the worker; waits at most a moment (a share that hangs is left behind)
    MusicIndex(const MusicIndex&) = delete;
    MusicIndex& operator=(const MusicIndex&) = delete;

    // Starts the worker: publishes the last session's library, then scans. Once.
    void start();
    // Looks for new, changed and removed files (opening the library view, after a sign-in).
    void rescan();
    // Stops the running scan; what it read so far is kept, nothing is removed.
    void cancelScan();

    // Never null.
    std::shared_ptr<const MusicSnapshot> snapshot() const;
    // snapshot()->revision without taking the snapshot: compare once per frame.
    uint64_t revision() const;
    MusicScanProgress progress() const;

    // Library folders. What is not Ok is refused; otherwise saved and scanned in the background.
    // Removing one takes its tracks out of the index (never touches the files).
    MusicRootCheck addRoot(const std::string& path);
    void removeRoot(const std::string& path);

    // Recently played: call when a track has started. The title / artist are shown for files that are
    // not in the library. Private paths and web addresses are ignored.
    void notePlayed(const std::string& path, const std::string& title = {}, const std::string& artist = {});
    void clearHistory();
    static constexpr std::size_t kMaxPlayed = 100;

    // Files or folders that were moved into the vault or deleted: forgotten at once, everywhere.
    void forget(const std::vector<std::string>& paths);
    // A share became a vault share, or the vault moved: drops everything that is private now.
    void purgePrivate();

    // Tests: true once the worker has nothing left to do (within `timeout`).
    bool waitIdleForTest(std::chrono::milliseconds timeout) const;

private:
    struct Shared;
    class Worker;
    std::shared_ptr<Shared> shared_;
};

}  // namespace pixelvr
