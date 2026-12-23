#pragma once
// The music library index (docs/MUSIC_PLAYER.md, "Stage 7 - library index (backend)"): which audio files
// lie in the library folders, their tags, and the Albums / Artists / Recently added / Recently played
// views and the search over them. No UI here.
//
// Threads: a background worker does every disk and tag read; share requests run on a second thread, so a
// server that hangs holds up neither the worker nor what it is asked to do. Every MusicIndex call is
// non-blocking and safe on the XR frame thread: requests are queued, results are immutable snapshots
// (snapshot() copies one shared_ptr). The worker also frees old snapshots, so dropping one costs nothing.
//
// Two players at once: the first one keeps the files (a lock). The other one works from what it loaded
// and writes nothing until the first has ended; then its own changes are made again on the current files.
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
    std::vector<uint32_t> tracks;  // in play order: disc (MusicLibrary::discOf), track number, file name
    std::vector<uint32_t> roots;   // the library folders its tracks lie in (MusicSnapshot::roots), ascending
    // Cover source: a picture file in the album's folder, or (coverIsTrack) a track with an embedded
    // cover; empty when there is none.
    std::string cover;
    bool coverIsTrack = false;
    // Changes when that file's size or date does (path and stamp together key a cover cache); 0 = no cover.
    uint64_t coverStamp = 0;
};

struct MusicArtist {
    uint64_t id = 0;
    std::string name;              // empty: tracks without any artist (listed last)
    std::vector<uint32_t> albums;  // where this is the album artist; newest year first, unknown years last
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
        uint64_t stamp = 0;  // of the file's size and date (MusicAlbum::coverStamp)
    };
    struct FolderCover {
        std::string name;
        uint64_t stamp = 0;
    };
    // folder path -> the cover picture file in it
    using FolderCovers = std::unordered_map<std::string, FolderCover>;
    static std::shared_ptr<const MusicLibrary> build(std::vector<Item> items, const FolderCovers& covers);

    std::size_t size() const { return items_.size(); }
    // All tracks, by title.
    const MusicTrack& track(uint32_t i) const { return *items_[i].track; }
    uint32_t albumOf(uint32_t track) const { return albumOf_[track]; }
    uint32_t rootOf(uint32_t track) const { return items_[track].root; }  // index into MusicSnapshot::roots
    // The disc it is on in its album, at least 1: the tag, else its "CD 2" folder (what the play order
    // uses). An album has a "Disc 2" line where this changes from one of its tracks to the next.
    int discOf(uint32_t track) const { return disc_[track]; }
    const std::vector<MusicAlbum>& albums() const { return albums_; }     // by title
    // By artist, then year (unknown last), then title; Various Artists and unknown artists at the end.
    const std::vector<uint32_t>& albumsByArtist() const { return albumsByArtist_; }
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
    std::vector<int> disc_;
    std::vector<MusicAlbum> albums_;
    std::vector<uint32_t> albumsByArtist_;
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
    MusicRootState state = MusicRootState::Pending;  // of its last check; see MusicRootProgress for a running one
    int tracks = 0;  // (0 for a folder inside another one of the list: they count there)
};

// What the user started music from (notePlayed), so that "Recently played" can show the album or playlist.
struct MusicSource {
    enum class Kind { None, Album, Playlist } kind = Kind::None;
    uint64_t album = 0;    // MusicAlbum::id
    std::string playlist;  // the playlist file: local path or share address
    std::string title;     // empty: the album's title, the playlist's file name
};

struct MusicPlayed {
    std::string path, title, artist;
    int64_t playedAt = 0;  // Unix seconds
    MusicSource source;
    int track = -1;        // index into the library, -1 when the file is not in it
};
struct MusicPlayedList {
    MusicSource source;    // Album or Playlist, with its title
    std::string artist;    // an album's
    int64_t playedAt = 0;
    int album = -1;        // index into the library, -1 for a playlist or when the album is not in it (now)
};

enum class MusicAvailability { All, Some, None };
struct MusicAlbumState {
    MusicAvailability available = MusicAvailability::All;
    int root = -1;  // the first library folder some of its tracks cannot be reached in, -1 when all can
};

struct MusicSnapshot {
    uint64_t revision = 0;
    bool loaded = false;  // false until the cache of the last session has been read
    std::shared_ptr<const MusicLibrary> library;  // never null
    std::vector<MusicRoot> roots;
    // Folders below a local library folder whose own drive is not there (a link to an SD card).
    std::vector<std::string> offlineFolders;
    std::vector<MusicAlbumState> albumStates;   // one per album; empty: everything can be reached
    std::vector<MusicPlayed> played;            // tracks, latest first
    std::vector<MusicPlayedList> playedLists;   // albums and playlists, latest first
    bool available(uint32_t track) const;
    MusicAlbumState albumState(uint32_t album) const {
        return album < albumStates.size() ? albumStates[album] : MusicAlbumState{};
    }
};

struct MusicScanCounts {
    int folders = 0;     // folders listed
    int found = 0;       // audio files seen
    int toRead = 0;      // new or changed files (grows while folders are listed)
    int read = 0;        // of those, done
    int unreadable = 0;  // of those, without readable tags or sound (left out of the library)
    bool operator==(const MusicScanCounts&) const = default;
};
struct MusicScanProgress : MusicScanCounts {  // all library folders together
    bool scanning = false;
    bool waiting = false;  // only shares are left and they wait for playback to leave the network alone
};
struct MusicRootProgress : MusicScanCounts {  // one library folder: of its running scan, else of the last one
    std::string path;
    bool scanning = false;
    bool waiting = false;      // for playback that uses the network
    bool firstScan = false;    // never read completely yet
    int64_t lastChecked = 0;   // Unix seconds: when it was last read completely, 0 = never
    bool operator==(const MusicRootProgress&) const = default;
};

enum class MusicRootCheck { Ok, Invalid, Private, HasLogin, AlreadyIncluded };
// Whether `path` may be a library folder: an absolute local folder (not "/" or a system folder) or a
// folder on a share (SMB: at least the share, SFTP: at least one folder), nothing private, no login in
// the address. No disk access. `normalized` (optional) gets the form that is stored. (AlreadyIncluded
// comes from MusicIndex::addRoot only.)
MusicRootCheck checkMusicRoot(const std::string& path, std::string* normalized = nullptr);

enum class MusicRead {
    Ok,
    NoAudio,      // read, but nothing to play in it (a few scans try, then it is remembered)
    Failed,       // the disk, not the file: nothing is remembered
    Interrupted,  // `cancelled` stopped it: tried again in a moment
};

class MusicIndex {
public:
    struct Options {
        std::string configDir;  // empty: ~/.config/pixelvr
        std::string cacheDir;   // empty: ~/.cache/pixelvr
        std::vector<std::string> defaultRoots;  // while the user has no list of their own; empty: ~/Music
        std::size_t maxTracks = 100000;
        // Replaced in tests; empty: the player's own. (Local files are read on the worker, shares on a
        // thread of their own: these may be called from both at the same time.)
        std::function<MusicRead(const std::string& path, AudioTags& out, const std::function<bool()>& cancelled)> readTags;
        std::function<bool(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                           const std::function<bool()>& cancelled)> listShare;
        std::function<bool(const std::string& uri)> mustWait;  // network work on `uri` must yield now
        std::function<int64_t()> now;                          // Unix seconds
        std::function<std::string(const std::string& path)> mountOf;  // the mount point holding a (real) path now
    };

    MusicIndex();
    explicit MusicIndex(Options options);
    // Stops the worker. Waits a moment at most, a little longer while a change (forget(), a library
    // folder, the history) is still to be written. A share that hangs is left behind.
    ~MusicIndex();
    MusicIndex(const MusicIndex&) = delete;
    MusicIndex& operator=(const MusicIndex&) = delete;

    // Starts the worker: publishes the last session's library, then scans. Once.
    void start();
    // Looks for new, changed and removed files (opening the library view, after a sign-in): everywhere,
    // or in one library folder ("Check for New Music", "Try Again").
    void rescan();
    void rescan(const std::string& root);
    // Stops the running scan; what it read so far is kept, nothing is removed.
    void cancelScan();

    // Never null.
    std::shared_ptr<const MusicSnapshot> snapshot() const;
    // snapshot()->revision without taking the snapshot: compare once per frame.
    uint64_t revision() const;
    MusicScanProgress progress() const;
    // Per library folder, in the order of MusicSnapshot::roots (compare the path: a change of the list may
    // show here first). Never null; renewed about ten times a second while a scan runs.
    std::shared_ptr<const std::vector<MusicRootProgress>> rootProgress() const;

    // Library folders. What is not Ok is refused and changes nothing; otherwise saved and scanned in the
    // background. AlreadyIncluded: it is one of them or lies inside one (`covering` gets that one).
    // Removing one takes its tracks out of the index (never touches the files).
    MusicRootCheck addRoot(const std::string& path, std::string* covering = nullptr);
    void removeRoot(const std::string& path);
    // The library folder `path` is or lies in, empty when none reads it: "Add to" / "Remove from Music
    // Library" in Files. No disk access. (Empty until the list has been loaded, a moment after start().)
    std::string rootCovering(const std::string& path) const;

    // Recently played: call when a track has started. The title / artist are shown for files that are
    // not in the library. `source`: the album or playlist it was started from; it moves to the front of
    // playedLists. Private paths and web addresses are ignored, also when a link hides them.
    void notePlayed(const std::string& path, const std::string& title = {}, const std::string& artist = {},
                    const MusicSource& source = {});
    // A playlist file got another name: the history follows it (else it would point to a file that is gone).
    void renamePlaylist(const std::string& from, const std::string& to);
    void clearHistory();
    static constexpr std::size_t kMaxPlayed = 100;
    static constexpr std::size_t kMaxPlayedLists = 50;

    // Files or folders that were moved into the vault or deleted: forgotten at once, everywhere, by
    // whatever path (through a link or not) the library or the history knows them.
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

// What a build with the library left in ~/.config/pixelvr and ~/.cache/pixelvr: the index, the play history and
// the covers; `folders`: the list of library folders too. For a build without it, where no MusicIndex runs.
void removeMusicLibraryFiles(bool folders);

}  // namespace pixelvr
