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
