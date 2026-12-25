#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pixelvr {

struct PlaylistEntryMetadata {
    std::vector<std::string> m3uDirectives;
    std::size_t directivesBeforeExtInf = 0;
    // Keep the key's spelling and value, and supply the current row number when writing.
    std::vector<std::pair<std::string, std::string>> plsFields;

    bool operator==(const PlaylistEntryMetadata&) const = default;
};

struct PlaylistEntry {
    std::string path;
    std::string title;
    // The value from EXTINF (before the comma) or LengthN, if present.
    std::optional<std::string> length;
    PlaylistEntryMetadata metadata{};

    bool operator==(const PlaylistEntry&) const = default;
};

struct PlaylistFileMetadata {
    std::string m3uHeader;
    std::vector<std::string> m3uPreamble;
    std::vector<std::string> m3uTrailer;
    std::vector<std::string> plsFields;
};

struct ParsedPlaylist {
    bool ok = false;
    bool hls = false;
    std::vector<PlaylistEntry> entries;
    PlaylistFileMetadata metadata;
};

// Parses UTF-8 M3U/M3U8 and PLS text, resolving relative entries against base (a
// directory path or URI). HLS manifests are identified by #EXT-X- tags.
ParsedPlaylist parsePlaylist(const std::string& text, const std::string& base);
ParsedPlaylist readPlaylistFile(const std::string& path, const std::function<bool()>& cancelled = {},
                                std::string* error = nullptr, bool userWaits = true);
std::string safePlaylistName(const std::string& name);
bool playlistContainsVaultPath(const std::vector<std::string>& tracks);
// A lexical key for comparing playlist source paths on the frame thread.
std::string playlistPathKey(const std::string& path);
// Worker-side source identity also resolves local symlinks.
std::string playlistSourceKey(const std::string& path);

class PlaylistStore {
public:
    enum class SaveResult {
        Saved, Appended, NameOrTracksRequired, AlreadyExists, ReadFailed, InvalidTracks,
        ReadOnly, ShareUnavailable, RecoveryNeeded, WriteFailed
    };
    enum class LinkResult { Updated, AlreadyAdded, InvalidPath, WriteFailed };
    struct LibraryEntry {
        std::string path;
        std::string name;
        bool linked = false;
        bool available = true;
        std::string sourceKey;
    };

    explicit PlaylistStore(std::string root = {});
    const std::string& root() const { return root_; }
    std::vector<std::string> names() const;
    // Both operations perform disk or share I/O. Call from a worker.
    std::vector<LibraryEntry> library(bool checkAvailability = true,
                                      const std::function<bool()>& cancelled = {}) const;
    LinkResult editLink(const std::string& path, bool remove) const;
    LinkResult pruneLinks(const std::vector<std::string>& movedToPrivate) const;
    std::string renamePlayerFile(const std::string& path, const std::string& newName) const;
    bool deletePlayerFile(const std::string& path) const;
    // One-time import from the pre-MU1 config directory. Runs with the caller's
    // worker-side library scan, never from the XR frame loop.
    void migrateLegacy() const;
    std::string pathFor(const std::string& name) const;
    // A new save preserves playback order and duplicates. Appending leaves
    // existing rows in place and adds each new path at most once. Its name
    // comes from names(), which returns the exact on-disk stem.
    SaveResult save(const std::string& name, const std::vector<std::string>& tracks, bool append = false) const;
    SaveResult saveNew(const std::string& name, const std::vector<PlaylistEntry>& entries) const;
    // Replace an opened local or share playlist in its original format.
    SaveResult saveFile(const std::string& path, const std::vector<PlaylistEntry>& entries,
                        const PlaylistFileMetadata& metadata = {}) const;
    SaveResult appendFile(const std::string& path, const std::vector<std::string>& tracks,
                          std::vector<PlaylistEntry>* saved = nullptr) const;
    ParsedPlaylist load(const std::string& name) const;
    bool remove(const std::string& name) const;
    bool rename(const std::string& oldName, const std::string& newName) const;
private:
    std::string root_;
};

} // namespace pixelvr
