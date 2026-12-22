#pragma once
// The playlists as the Music tab shows them (docs/concepts/MUSIC_LIBRARY_UI.md, stage 7c): PlaylistStore's
// player playlists and links with their songs. Read on a worker: refresh() asks for a new look, table() is the
// last complete picture (one shared_ptr copy), so both are safe on the XR frame thread.
//
// Playlist files on a share are read after the local ones and wait, like every background share read, until
// playback leaves the network alone; until then the entry says so (`pending`) or keeps what was read before.
// Private playlists and private songs in a playlist never get into the table. Nothing is logged.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pixelvr {

struct PlaylistSong {
    std::string path;
    std::string title;      // from the playlist, else the file name without its extension
    double length = 0.0;    // seconds as the playlist says, 0 = unknown
    bool missing = false;   // a local file that is not there
    bool operator==(const PlaylistSong&) const = default;
};

struct PlaylistInfo {
    uint64_t id = 0;         // of its path (playlistId): the same from one table to the next
    std::string path, name;  // the file, its name without the extension
    bool linked = false;     // a file kept elsewhere (Add to Playlists)
    bool listed = true;      // false: not one of the user's playlists, only known from the history
    bool available = true;   // false: not found, not reachable or not readable now
    bool hls = false;        // a stream, not a list of songs: it plays on a screen, as a video
    bool pending = false;    // on a share and not read yet
    int64_t modified = 0;    // Unix seconds, 0 = unknown (shares)
    // The songs the player would queue, in order (the rows of readMusicPlaylist).
    std::vector<PlaylistSong> songs;
    bool operator==(const PlaylistInfo&) const = default;
};

struct PlaylistTable {
    bool loaded = false;               // the local ones have been read once
    std::vector<PlaylistInfo> lists;   // by name
    const PlaylistInfo* find(uint64_t id) const;
};

uint64_t playlistId(const std::string& path);

class MusicPlaylists {
public:
    struct Options {
        std::string root;  // empty: ~/Music/Playlists
        // Whether a read on `uri` must wait now. Empty: the player's rule for background share reads.
        std::function<bool(const std::string& uri)> mustWait;
    };
    MusicPlaylists();
    explicit MusicPlaylists(Options options);
    ~MusicPlaylists();  // never waits (a share that hangs is left behind)
    MusicPlaylists(const MusicPlaylists&) = delete;
    MusicPlaylists& operator=(const MusicPlaylists&) = delete;

    // Reads what changed (local files by size and date, shares again). `alsoRead`: playlists of the history
    // that may not be among the user's own. The first call starts the worker.
    void refresh(std::vector<std::string> alsoRead = {});
    // Something became private: the table is emptied at once and read anew.
    void reset(std::vector<std::string> alsoRead = {});
    // Music was turned off: what still runs or waits for a share ends, nothing more is read until refresh().
    void cancel();
    std::shared_ptr<const PlaylistTable> table() const;  // never null

    // Tests: true once nothing is left to do.
    bool waitIdleForTest(std::chrono::milliseconds timeout) const;

private:
    struct Shared;
    std::shared_ptr<Shared> shared_;
};

}  // namespace pixelvr
