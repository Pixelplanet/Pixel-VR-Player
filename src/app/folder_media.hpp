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

#include <chrono>
#include <functional>
#include <string>
#include <utility>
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

// The same with the browser's listing as the fast path: the order of the folder the item is in
// (its own remembered choice, else Name A-Z — src/app/folder_prefs.hpp). When the browser shows
// that folder its listing is already in that order; the disk fallback sorts with it.
std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                            FolderMediaKind kind,
                                            const Browser& browser);

// ---- "Play Folder" on a folder card (docs/PICTURE_VIEWER.md 10.1) ----------------------------------
// A folder's own listing, read off the frame thread (a worker or the browser), sorted like the browser
// would show it, and split into the two groups Play Folder plays.
struct FolderMediaEntry {
    std::string path;  // full path or remote URL
    std::string name;  // the shown name (decrypted inside the vault)
    long long size = 0;
    long long mtime = 0;  // seconds since the epoch (the browser's Newest / Oldest order)
    bool dir = false;     // a subfolder (only in listings asked for with them; `name` has no trailing '/')
};

// "/a/b/c" -> "/a/b", "smb://srv/share/x" -> "smb://srv/share", "" when there is no '/'. A folder row's
// trailing '/' is dropped first. (Any path or URI of the browser; it never climbs above the first '/'.)
std::string folderParentOf(const std::string& path);
// base + "/" + name, without doubling the slash a folder row carries.
std::string joinFolderPath(const std::string& base, const std::string& name);

// The browser's order: 0 = name A-Z, 1 = newest first, 2 = largest first; `reversed` gives Z-A /
// oldest / smallest. (The same comparator as Browser's, so a folder card's Play Folder starts where the
// folder would: folders never come into it, only these files.)
void sortFolderMediaEntries(std::vector<FolderMediaEntry>& entries, int sortMode, bool sortReversed);

struct FolderPlayGroups {
    std::vector<std::string> pictures;  // pictures and .webm clips: the slideshow (playing)
    // Videos, flat and 180 / 360 mixed: the playlist (a VR one switches the screen to immersive and back).
    std::vector<std::string> videos;
    std::vector<char> videoVr;  // per video: 180 / 360 by its name (vrNameIsImmersive), else flat
    std::vector<std::string> audio;     // audio files: the music queue
    // True when `pictures` contains only static album artwork (cover.jpg, folder.jpg, ...).
    // Set by folderPlayGroups(); lets a music album folder with cover art play music directly.
    bool picturesAreArtworkOnly = false;
    bool empty() const { return pictures.empty() && videos.empty() && audio.empty(); }
    int vrCount() const {
        int n = 0;
        for (char v : videoVr) n += v ? 1 : 0;
        return n;
    }
    // Both kinds of video: Play Folder on the folder asks which (all, flat only, VR only).
    bool mixedVideos() const {
        const int vr = vrCount();
        return vr > 0 && vr < static_cast<int>(videos.size());
    }
};
// Splits a folder listing (sorted here) into those groups, each in the browser's order
// (audio in Name mode uses natural track order on disk and browser order on shares).
FolderPlayGroups folderPlayGroups(std::vector<FolderMediaEntry> entries, int sortMode, bool sortReversed);

// What Play Folder on a folder does, from those groups: one group starts at its first item; pictures,
// videos, and/or music, or flat and VR videos, are put to the user as a question (folderPlayRows); nothing
// playable gets a notice. `hasStart`: the playlist starts at a chosen video (a movie folder's card), which
// plays without a question. Headless-tested.
enum class FolderPlayChoice { Nothing, Pictures, Videos, Audio, AskBoth };
// Whether the pictures are a group of their own: an album's artwork (cover.jpg, folder.jpg, disc.png ...)
// beside its music is part of the album, never a "Play Pictures & Clips" row.
inline bool folderPlayOffersPictures(const FolderPlayGroups& groups) {
    return !groups.pictures.empty() && !(!groups.audio.empty() && groups.picturesAreArtworkOnly);
}
inline FolderPlayChoice folderPlayChoice(const FolderPlayGroups& groups, bool hasStart = false) {
    const bool hasPic = !groups.pictures.empty();
    const bool hasVid = !groups.videos.empty();
    const bool hasAud = !groups.audio.empty();
    if (!hasPic && !hasVid && !hasAud) return FolderPlayChoice::Nothing;
    if (hasStart && hasVid) return FolderPlayChoice::Videos;
    // A music album folder with cover artwork (cover.jpg, folder.jpg, ...) plays music directly
    // rather than prompting for a slideshow of the cover image (and with videos too, the question
    // has no pictures row: folderPlayRows uses the same rule).
    const bool effectivePic = folderPlayOffersPictures(groups);
    if ((effectivePic ? 1 : 0) + (hasVid ? 1 : 0) + (hasAud ? 1 : 0) > 1) return FolderPlayChoice::AskBoth;
    if (effectivePic) return FolderPlayChoice::Pictures;
    if (hasVid) return groups.mixedVideos() ? FolderPlayChoice::AskBoth : FolderPlayChoice::Videos;
    return FolderPlayChoice::Audio;
}
// The question's rows, in order (the first is the default): "Play Pictures & Clips" when there are any,
// then "Play Videos" (or with flat and VR videos mixed "Play All Videos", "Only Flat Videos" and
// "Only VR Videos"), then "Play Music" when there are any; "Cancel" last. Headless-tested.
std::vector<std::string> folderPlayRows(const FolderPlayGroups& groups);
// The videos of a row: all, or only the flat / only the VR ones (`onlyVr` -1 all, 0 flat, 1 VR), in order.
std::vector<std::string> folderPlayVideosFor(const FolderPlayGroups& groups, int onlyVr);

// A local (or vault) folder's files, for Play Folder on a folder card: names inside the vault are
// decrypted here (call it from a worker; a locked vault lists nothing). Hidden dotfiles, the vault's
// .incoming downloads and subfolders are left out. False (with `err` for the log) when the folder
// cannot be read. Headless-tested in tools/picture_test.
// `withDirs` also lists the subfolders (FolderMediaEntry::dir, their plain name and date; a vault's
// folder names are not encrypted), for Play Folder's look into "movie folders".
// `cancelled` (optional) is asked before each entry (a vault folder opens every file); true stops with
// err "cancelled" and nothing listed. A read the disk itself blocks on cannot be interrupted.
bool scanLocalFolderMedia(const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err,
                          bool withDirs = false, const std::function<bool()>& cancelled = {});

// ---- "Movie folders" (docs/PICTURE_VIEWER.md 10.1) ---------------------------------------------------
// A downloaded movie often sits in a folder of its own with a subtitle, an .nfo and a poster. Play Folder
// counts such a folder as its one movie. The rule, on the folder's own files (decrypted names in the
// vault): exactly one flat video, whatever else is subtitles, .nfo / .txt, audio or up to four pictures
// (artwork), and subfolders of a movie's extras (Subs/, Extras/, Featurettes/ ...: movieExtrasFolderName) are
// ignored. Two or more videos, a .webm (a picture slideshow clip) or any other subfolder (Season 1/, movies of
// their own) make it an ordinary folder; a 180 / 360 video counts like a flat one. Pure: headless-tested.
bool movieExtrasFolderName(const std::string& name);
bool movieFolderVideo(const std::vector<FolderMediaEntry>& files, FolderMediaEntry& movie);

// One folder's own listing with its subfolders, for the steps below (a worker's: local disk, vault or a
// share). False with `err` when it cannot be read; a folder that cannot be read is simply not a movie
// folder to resolveMoviePlaylist.
using FolderLister = std::function<bool(const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err)>;

struct MovieLimits {
    int maxDirs = 200;  // folders looked into (a share ~200, the disk ~2000); the rest are left out
    // Looking stops here (what was found is kept). The default, a time of 0, is no deadline. The folder
    // asked for first is always looked into.
    std::chrono::steady_clock::time_point deadline{};
};

struct MovieItem {
    std::string path;       // the video
    std::string dir;        // the movie folder it was found in; empty for a file lying in the browsed folder
    long long size = 0;     // the video's size / date as listed (a share's filmstrip key)
    long long mtime = 0;
    long long dirMtime = 0;  // the movie folder's own date (its card's place in Newest / Oldest)
    bool vr = false;         // 180 / 360 by its name
};
struct MoviePlaylist {
    std::vector<MovieItem> items;  // in row order: a movie folder's slot holds its movie
    int dirsLooked = 0;            // folders listed
    int dirsSkipped = 0;           // folders not looked into (the cap, the deadline, a cancel)
    int movieFolders = 0;
    bool cancelled = false;        // `cancelled` ended it (the result is not to be used)
};
// The playlist of a browsed folder's rows, `rows` in the order the browser shows them (folders, then
// files): each folder row (FolderMediaEntry::dir) is listed with `lister` and takes the place of its one
// movie if it is a movie folder; the other rows (the caller left only the videos in) stay as they are.
// `priorityDir` (may be empty) is looked into first, whatever the cap and the deadline say, so the
// folder Play Folder was chosen on is never the one left out. `cancelled` (optional) is asked between
// folders. Headless-tested with a fake lister.
MoviePlaylist resolveMoviePlaylist(const std::vector<FolderMediaEntry>& rows, const std::string& priorityDir,
                                   const FolderLister& lister, const MovieLimits& limits,
                                   const std::function<bool()>& cancelled = {});

// The browser's order for folder cards (label "name/", Newest by date, Largest by size), for the movie
// folders of a listing the browser is not showing: only the folders' slots are sorted, among
// themselves. The browser gives a folder card a size only on the disk (its largest playable file, here
// its movie's size stands in); a share's folder (and a vault's) has none, so Largest is the name order
// there: `dirSizes` false. Headless-tested in all six orders.
void orderMovieItemsLikeBrowser(std::vector<MovieItem>& items, int sortMode, bool sortReversed, bool dirSizes = true);

// The rows a file browser shows for `folder`, copied as FolderMediaEntry for a worker (App's click
// on Play Folder does it on the frame thread; nettest checks the same code). `entries` is anything
// iterable of Browser::Entry-like rows (label, path, isDir, isBack, isNetwork, size, mtime), `currentLoc`
// the browser's location. False when the browser does not show `folder` (no rows are taken). Only rows
// that lie in that folder (a Bookmarks or search view lists several) and no navigation rows; a folder
// row's name has no trailing '/'.
template <class Entries>
bool copyBrowsedFolderRows(const std::string& currentLoc, const std::string& folder, const Entries& entries,
                           std::vector<FolderMediaEntry>& rows) {
    rows.clear();
    if (folder.empty()) return false;
    std::string loc = currentLoc;
    while (loc.size() > 1 && loc.back() == '/') loc.pop_back();
    std::string want = folder;
    while (want.size() > 1 && want.back() == '/') want.pop_back();
    if (loc != want) return false;
    for (const auto& e : entries) {
        if (e.isBack || e.isNetwork || e.path.empty()) continue;
        if (folderParentOf(e.path) != want) continue;
        FolderMediaEntry r;
        r.path = e.path;
        r.name = e.label;
        if (e.isDir && !r.name.empty() && r.name.back() == '/') r.name.pop_back();
        r.size = e.size;
        r.mtime = e.mtime;
        r.dir = e.isDir;
        rows.push_back(std::move(r));
    }
    return true;
}

#ifdef PIXELVR_HAVE_MEDIA
class RemoteFolderLister;
// The lister Play Folder's worker uses: network folders (SMB through `remote`, so one connection serves
// all the folders of a share; sftp / dav(s) as listRemoteFolder) and local folders (the vault's names
// decrypted). A private folder (vault, vault share) is refused while the vault is locked. `cancelled`
// (optional) ends a listing early (share, sftp / dav request, local folder). `giveUpAt` (optional, a
// time_since_epoch of 0 is none) is the hard stop for any single listing that is still running: the
// 20 s deadline is otherwise only looked at between folders. `remote` must outlive the returned lister.
FolderLister makeFolderLister(RemoteFolderLister& remote, const std::function<bool()>& cancelled = {},
                              std::chrono::steady_clock::time_point giveUpAt = {});
#endif

// What Play Folder (a folder card or a video file) plays, worked out on a worker.
struct PlayFolderRequest {
    std::string dir;   // Play Folder on this folder card (a movie folder or a parent folder), or
    std::string file;  // on this video file of the folder the browser shows
    int sortMode = 0;   // the order of `dir`: Play Folder starts from it, all the way down
    bool sortRev = false;
    int rowSortMode = -1;   // the order of the folder `dir` lies in: a movie folder card plays that
    bool rowSortRev = false;  // folder's listing (-1: the same as sortMode)
    // The browser's rows of the folder the card / file lies in (as shown: folders, then files, with
    // FolderMediaEntry::dir), when it shows that folder; else not given and the folder is listed.
    bool haveRows = false;
    std::vector<FolderMediaEntry> rows;
    MovieLimits limits;
};
struct PlayFolderPlan {
    bool ok = true;         // false: the folder could not be listed
    bool cancelled = false;
    FolderPlayGroups groups;  // pictures & clips (a folder card only) and the video playlist
    std::string start;        // the video the playlist starts with; empty = its first
    // path -> size / date of every file the groups name, as listed: a share's filmstrip thumbnails
    // need them (the browser lists another folder). Local files are not keyed.
    std::vector<FolderMediaEntry> keys;
    int dirsLooked = 0, dirsSkipped = 0, movieFolders = 0;
};
// Play Folder on a folder card: a movie folder plays the browsed folder's playlist from its movie; any
// other folder gives its own pictures & videos as before, plus the movies of its movie folders. On a
// video file: the browsed folder's playlist (movie folders included) from that file. The chosen folder is
// listed first. Headless-tested (fake lister: picture_test; real shares: nettest).
PlayFolderPlan planPlayFolder(const PlayFolderRequest& req, const FolderLister& lister,
                              const std::function<bool()>& cancelled = {});

// Does a screen keep its folder list when `path` is loaded (App::noteFolderVideos)? A step to a video
// the list holds (bumper, filmstrip, the end of a video) keeps it; the file a Play Folder was chosen on
// (`playFolderStart`, empty when none waits) always starts its own list, even when the old one holds it:
// otherwise Play Folder on a movie after Play Folder on its movie folder's card would keep that card's
// one-item list. Headless-tested in tools/picture_test.
inline bool keepFolderVideoList(const std::vector<std::string>& list, const std::string& path,
                                const std::string& playFolderStart) {
    if (!playFolderStart.empty() && path == playFolderStart) return false;
    for (const std::string& p : list) {
        if (p == path) return true;
    }
    return false;
}

// Does opening a file on a screen end THAT screen's "Play Folder" video playlist (App::loadMedia)?
// The rule: a screen's playlist ends only when something else opens on that screen. A step to a video
// of the folder (bumper, filmstrip, the end of a video: `playlistStep`), a reload of the file playing
// (`reload`: a track / format change or the decoder-free reopen - not the same file opened again from
// the browser, which ends the playlist like any other deliberate open) and the file a Play Folder was
// chosen on (`playFolderStart`, which starts the playlist right after) keep it; anything else opened
// on the screen ends it. Other screens are not asked here: each screen's own open decides for that
// screen only. Headless-tested in tools/picture_test.
inline bool folderPlaylistEnds(bool reload, bool playlistStep, bool playFolderStart) {
    return !reload && !playlistStep && !playFolderStart;
}

// The next video of a "Play Folder" video playlist: the item after `current` in the folder's list, or -1
// at the end (and when the file is not in the list). Headless-tested in tools/picture_test.
inline int nextFolderVideoIndex(const std::vector<std::string>& paths, const std::string& current) {
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (paths[i] == current) return (i + 1 < paths.size()) ? static_cast<int>(i + 1) : -1;
    }
    return -1;
}

// The next video of the playlist that may play in it now: at a video's end a 180 / 360 video is stepped
// over only while other screens are open (it would close them; App asks `playsAlone` only then), so a
// flat video after it still plays. -1 when none is left, and when `current` is not in the list.
// `playsAlone(i)` is asked for each later item only. Headless-tested in tools/picture_test.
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
