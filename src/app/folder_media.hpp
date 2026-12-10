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

#include <atomic>
#include <memory>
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

// A 180 / 360 video by its file name (vr180 / 180vr / vr360 / 360vr / "360" as a whole token, ...).
// "Play Folder" does not offer these and a flat video playlist leaves them out: the folder would jump in
// and out of the immersive view. (A file's metadata can still say VR; looksImmersive() covers the row.)
bool isVrVideoName(const std::string& fileName);
// A Play Folder playlist keeps only flat videos (see isVrVideoName), in the order given.
std::vector<std::string> flatVideoPlaylist(std::vector<std::string> paths);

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

// The same listing on a worker thread, for opening a picture: a folder with hundreds of files (a share,
// or a slow disk) is never scanned on the frame thread. The browser's entries are copied here (the frame
// thread owns them); the worker only reads that copy. The thread is detached like a PictureJob's: a job
// nobody waits for finishes on its own and frees what it holds.
class FolderMediaJob {
public:
    std::atomic<bool> done{false};
    std::vector<std::string> paths;  // valid once done
    double elapsedMs = 0.0;           // what the listing took on the worker (PERF)
    bool finished() const { return done.load(std::memory_order_acquire); }
};

std::shared_ptr<FolderMediaJob> startFolderMediaScan(const std::string& targetPath, FolderMediaKind kind,
                                                     int sortMode, bool sortReversed,
                                                     std::vector<Browser::Entry> browserEntries,
                                                     std::string browserLocation);

}  // namespace pixelvr
