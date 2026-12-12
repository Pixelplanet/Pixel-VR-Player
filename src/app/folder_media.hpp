#pragma once
// Shared "everything of this media kind in this folder" helper, used by the
// picture slideshow, music queue (App::buildMusicQueue), and folder video
// stepping (App::noteFolderVideos) so all three share the file browser's sort
// modes (0 = Name, 1 = Newest, 2 = Largest) and sortReversed direction across
// local folders, network shares, and the vault. Music keeps two historical
// rules: a local folder read from the disk is always in natural track order,
// and the browser listing it is played from is queued as a whole (Bookmarks
// works as a playlist across folders).

#include "ui/browser.hpp"

#include <string>
#include <vector>

namespace pixelvr {

enum class FolderMediaKind {
    Pictures,
    // Pictures plus .webm clips: the picture slideshow's list only (a .webm plays like a GIF there).
    // Music (Audio) and folder videos (Videos) keep their own kinds and do not change.
    PicturesAndClips,
    Audio,
    Videos,
};

bool matchesFolderMediaKind(FolderMediaKind kind, const std::string& name);

std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                            FolderMediaKind kind,
                                            int sortMode = 0,
                                            bool sortReversed = false,
                                            const std::vector<Browser::Entry>* browserEntries = nullptr,
                                            const std::string& browserLocation = std::string());

inline std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                                   FolderMediaKind kind,
                                                   const Browser& browser) {
    return collectFolderMedia(targetPath, kind, browser.sortMode(), browser.sortReversed(),
                              &browser.entries(), browser.currentLocation());
}

// ---- "Play Folder" on a folder card (docs/PICTURE_VIEWER.md 10.1) ----------------------------------
// A folder's own listing, read off the frame thread (a worker or the browser), sorted like the browser
// would show it, and split into the two groups Play Folder plays.
struct FolderMediaEntry {
    std::string path;  // full path or remote URL
    std::string name;  // the shown name (decrypted inside the vault)
    long long size = 0;
    long long mtime = 0;  // seconds since the epoch (the browser's Newest / Oldest order)
};

// The browser's order: 0 = name A-Z, 1 = newest first, 2 = largest first; `reversed` gives Z-A /
// oldest / smallest. (The same comparator as Browser's, so a folder card's Play Folder starts where the
// folder would: folders never come into it, only these files.)
void sortFolderMediaEntries(std::vector<FolderMediaEntry>& entries, int sortMode, bool sortReversed);

struct FolderPlayGroups {
    std::vector<std::string> pictures;  // pictures and .webm clips: the slideshow (playing)
    std::vector<std::string> videos;    // flat videos: the playlist (a 180 / 360 video plays alone, left out)
    bool empty() const { return pictures.empty() && videos.empty(); }
};
// Splits a folder listing (sorted here) into those two groups, each in the browser's order.
FolderPlayGroups folderPlayGroups(std::vector<FolderMediaEntry> entries, int sortMode, bool sortReversed);

// What Play Folder on a folder does, from those groups: one group starts at its first item, both are put
// to the user as a question (two rows), nothing playable gets a notice. Headless-tested.
enum class FolderPlayChoice { Nothing, Pictures, Videos, AskBoth };
inline FolderPlayChoice folderPlayChoice(const FolderPlayGroups& groups) {
    if (groups.pictures.empty() && groups.videos.empty()) return FolderPlayChoice::Nothing;
    if (groups.pictures.empty()) return FolderPlayChoice::Videos;
    if (groups.videos.empty()) return FolderPlayChoice::Pictures;
    return FolderPlayChoice::AskBoth;
}

// A local (or vault) folder's files, for Play Folder on a folder card: names inside the vault are
// decrypted here (call it from a worker; a locked vault lists nothing). Hidden dotfiles, the vault's
// .incoming downloads and subfolders are left out. False (with `err` for the log) when the folder
// cannot be read. Headless-tested in tools/picture_test.
bool scanLocalFolderMedia(const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err);

// The next video of a "Play Folder" video playlist: the item after `current` in the folder's list, or -1
// at the end (and when the file is not in the list). Headless-tested in tools/picture_test.
inline int nextFolderVideoIndex(const std::vector<std::string>& paths, const std::string& current) {
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (paths[i] == current) return (i + 1 < paths.size()) ? static_cast<int>(i + 1) : -1;
    }
    return -1;
}

// The next video of the playlist that may play in it: a 180 / 360 video plays alone (it would switch the
// screen to immersive and close the others), so it is stepped over like an absent item. -1 when none is
// left, and when `current` is not in the list. `playsAlone(i)` is asked for each later item only.
// Headless-tested in tools/picture_test.
template <typename PlaysAlone>
inline int nextPlaylistVideoIndex(const std::vector<std::string>& paths, const std::string& current,
                                  PlaysAlone playsAlone) {
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (paths[i] != current) continue;
        for (++i; i < paths.size(); ++i) {
            if (!playsAlone(i)) return static_cast<int>(i);
        }
        return -1;
    }
    return -1;
}

}  // namespace pixelvr
