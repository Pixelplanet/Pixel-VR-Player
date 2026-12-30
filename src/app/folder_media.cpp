#include "app/folder_media.hpp"

#include "app/folder_prefs.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#ifdef PIXELVR_HAVE_MEDIA
#include "media/media_engine.hpp"
#endif
#include "util/media_files.hpp"
#include "util/vr_names.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <filesystem>

namespace pixelvr {

namespace {

std::string parentFolderOf(const std::string& p) {
    const std::size_t s = p.find_last_of('/');
    if (s == std::string::npos) return {};
    return s == 0 ? std::string("/") : p.substr(0, s);
}

// File-name order with numbers compared by value ("2 x" before "10 x").
bool naturalLess(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) {
            size_t ie = i, je = j;
            while (ie < a.size() && std::isdigit(static_cast<unsigned char>(a[ie]))) ++ie;
            while (je < b.size() && std::isdigit(static_cast<unsigned char>(b[je]))) ++je;
            const std::string na = a.substr(i, ie - i), nb = b.substr(j, je - j);
            const unsigned long long va = std::strtoull(na.c_str(), nullptr, 10);
            const unsigned long long vb = std::strtoull(nb.c_str(), nullptr, 10);
            if (va != vb) return va < vb;
            i = ie;
            j = je;
            continue;
        }
        const int ca = std::tolower(static_cast<unsigned char>(a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(b[j]));
        if (ca != cb) return ca < cb;
        ++i;
        ++j;
    }
    return a.size() - i < b.size() - j;
}

std::string trimTrailingSlash(std::string s) {
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

// The last part of a path ("/a/b/" -> "b").
std::string lastComponent(const std::string& p) {
    const std::string t = trimTrailingSlash(p);
    const std::size_t s = t.find_last_of('/');
    return s == std::string::npos ? t : t.substr(s + 1);
}

// Static cover/album artwork filenames commonly bundled with music albums (never GIF animations).
bool isAlbumArtworkName(const std::string& name) {
    if (!isPictureFile(name)) return false;
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return false;
    std::string ext;
    for (std::size_t i = dot + 1; i < name.size(); ++i) {
        ext += static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
    }
    if (ext == "gif") return false;
    std::string stem;
    for (std::size_t i = 0; i < dot; ++i) {
        stem += static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
    }
    // "cover (1)", "cover 2", "cover-1", "front_2": a copy's number after the stem is still the stem.
    while (!stem.empty() && (std::isdigit(static_cast<unsigned char>(stem.back())) || stem.back() == ' ' ||
                             stem.back() == '(' || stem.back() == ')' || stem.back() == '-' || stem.back() == '_')) {
        stem.pop_back();
    }
    static const char* const kArtworkStems[] = {
        "cover", "folder", "front", "back", "album", "artwork", "albumart", "albumartsmall", "thumb",
        "cd", "disc", "disk", "inlay", "inside", "booklet", "insert", "tray",
    };
    // (Never "scan": "scan0001.jpg", "Scan 12.jpg" are a folder of scanned photos far more often than an
    // album's artwork, and as artwork their slideshow could not be played with Play Folder any more.)
    for (const char* s : kArtworkStems) {
        if (stem == s) return true;
    }
    // Windows Media Player's "AlbumArt_{GUID}_Large.jpg" / "_Small.jpg", "booklet 01.jpg" ... "booklet-12.jpg".
    if (stem.rfind("albumart_", 0) == 0 || stem.rfind("booklet", 0) == 0) return true;
    return false;
}

}  // namespace

std::string folderParentOf(const std::string& path) {
    const std::string parent = parentFolderOf(trimTrailingSlash(path));
    // Never above a server: "smb://srv" has no parent folder ("smb:/" is not a place).
    if (parent.size() >= 2 && parent.back() == '/' && parent[parent.size() - 2] == ':') return {};
    return parent;
}

std::string joinFolderPath(const std::string& base, const std::string& name) {
    return trimTrailingSlash(base) + "/" + name;
}

void sortFolderMediaEntries(std::vector<FolderMediaEntry>& entries, int sortMode, bool sortReversed) {
    const int mode = ((sortMode % 3) + 3) % 3;
    const bool rev = sortReversed;
    std::stable_sort(entries.begin(), entries.end(), [mode, rev](const FolderMediaEntry& a, const FolderMediaEntry& b) {
        // (Exactly Browser's file order: size / date when asked, else the shown name, reversed when asked.)
        if (mode == 1 && a.mtime != b.mtime) return rev ? a.mtime < b.mtime : a.mtime > b.mtime;
        if (mode == 2 && a.size != b.size) return rev ? a.size < b.size : a.size > b.size;
        if (mode == 0 && rev) return b.name < a.name;
        return a.name < b.name;
    });
}

FolderPlayGroups folderPlayGroups(std::vector<FolderMediaEntry> entries, int sortMode, bool sortReversed) {
    sortFolderMediaEntries(entries, sortMode, sortReversed);
    FolderPlayGroups out;
    std::vector<FolderMediaEntry> audioEntries;
    bool allPicsArtwork = true;
    for (FolderMediaEntry& e : entries) {
        if (isPictureFile(e.name) || isWebClipFile(e.name)) {
            if (!isAlbumArtworkName(e.name)) allPicsArtwork = false;
            out.pictures.push_back(std::move(e.path));
        } else if (isFolderVideoFile(e.name)) {  // (flat and 180 / 360 alike: one playlist; never a .m3u8)
            out.videoVr.push_back(vrNameIsImmersive(e.name) ? 1 : 0);
            out.videos.push_back(std::move(e.path));
        } else if (isAudioFile(e.name)) {
            audioEntries.push_back(std::move(e));
        }
    }
    out.picturesAreArtworkOnly = !out.pictures.empty() && allPicsArtwork;
    const int mode = ((sortMode % 3) + 3) % 3;
    if (mode == 0 && !audioEntries.empty() && !isRemotePath(audioEntries.front().path)) {
        std::stable_sort(audioEntries.begin(), audioEntries.end(),
                         [sortReversed](const FolderMediaEntry& a, const FolderMediaEntry& b) {
                             return sortReversed ? naturalLess(b.name, a.name) : naturalLess(a.name, b.name);
                         });
    }
    out.audio.reserve(audioEntries.size());
    for (FolderMediaEntry& e : audioEntries) out.audio.push_back(std::move(e.path));
    return out;
}

std::vector<std::string> folderPlayRows(const FolderPlayGroups& groups) {
    std::vector<std::string> rows;
    if (folderPlayOffersPictures(groups)) rows.emplace_back("Play Pictures & Clips");
    if (groups.mixedVideos()) {
        rows.emplace_back("Play All Videos");
        rows.emplace_back("Only Flat Videos");
        rows.emplace_back("Only VR Videos");
    } else if (!groups.videos.empty()) {
        rows.emplace_back("Play Videos");
    }
    if (!groups.audio.empty()) rows.emplace_back("Play Music");
    rows.emplace_back("Cancel");
    return rows;
}

std::vector<std::string> folderPlayVideosFor(const FolderPlayGroups& groups, int onlyVr) {
    if (onlyVr < 0) return groups.videos;
    std::vector<std::string> out;
    for (std::size_t i = 0; i < groups.videos.size(); ++i) {
        const bool vr = i < groups.videoVr.size() && groups.videoVr[i];
        if (vr == (onlyVr == 1)) out.push_back(groups.videos[i]);
    }
    return out;
}

bool scanLocalFolderMedia(const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err,
                          bool withDirs, const std::function<bool()>& cancelled) {
    out.clear();
    err.clear();
    if (dir.empty()) return false;
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(dir),
                                           std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) {
        err = "the folder could not be read";
        return false;
    }
    const std::string incoming = VaultManager::instance().incomingDir();
    for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (cancelled && cancelled()) {
            out.clear();
            err = "cancelled";
            return false;
        }
        const std::string name = it->path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        std::error_code fec;
        FolderMediaEntry e;
        e.path = it->path().string();
        if (!incoming.empty() && e.path.rfind(incoming, 0) == 0) continue;  // (downloads still arriving)
        if (withDirs && it->is_directory(fec)) {
            // A subfolder keeps its plain name even in the vault (only file names are encrypted).
            e.name = name;
            e.dir = true;
            const auto dwt = it->last_write_time(fec);
            if (!fec) e.mtime = std::chrono::duration_cast<std::chrono::seconds>(dwt.time_since_epoch()).count();
            out.push_back(std::move(e));
            if (out.size() >= 5000) break;
            continue;
        }
        fec.clear();
        if (!it->is_regular_file(fec)) continue;
        if (vaultcrypto::hasExtension(name)) {
            // A vault item: its real name lives inside it, and only while the vault is unlocked.
            if (!vaultcrypto::hasKey()) continue;
            vaultcrypto::Reader reader;
            if (!reader.open(e.path)) continue;
            e.name = reader.name();
            e.size = static_cast<long long>(reader.size());
            if (e.name.empty() || e.name[0] == '.') continue;
        } else {
            e.name = name;
            const auto sz = it->file_size(fec);
            if (!fec) e.size = static_cast<long long>(sz);
        }
        const auto wt = it->last_write_time(fec);
        if (!fec) e.mtime = std::chrono::duration_cast<std::chrono::seconds>(wt.time_since_epoch()).count();
        out.push_back(std::move(e));
        if (out.size() >= 5000) break;
    }
    return true;
}

bool movieExtrasFolderName(const std::string& name) {
    std::string n;
    for (char c : name) {
        if (c == '/') continue;
        n += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    static const char* const kExtras[] = {
        "subs", "sub", "subtitles", "subtitle", "extras", "extra", "featurettes", "featurette", "behind the scenes",
        "deleted scenes", "interviews", "scenes", "shorts", "trailers", "trailer", "sample", "samples", "other",
        "others", "bonus", "artwork", "art", "covers", "posters", "extrafanart", "extrathumbs", "metadata", "proof",
    };
    for (const char* x : kExtras) {
        if (n == x) return true;
    }
    return false;
}

bool movieFolderVideo(const std::vector<FolderMediaEntry>& files, FolderMediaEntry& movie) {
    int videos = 0, pictures = 0;
    const FolderMediaEntry* found = nullptr;
    for (const FolderMediaEntry& e : files) {
        if (e.name.empty() || e.name[0] == '.') continue;  // (hidden files say nothing)
        if (e.dir) {
            // Subs/, Extras/, Featurettes/ ... belong to the movie. Any other subfolder (Season 1/, a folder of
            // movies) makes it an ordinary folder: its own Play Folder looks into those.
            if (!movieExtrasFolderName(e.name)) return false;
            continue;
        }
        if (isWebClipFile(e.name)) return false;  // a .webm is a slideshow clip: an ordinary folder
        if (isFolderVideoFile(e.name)) {  // (a 180 / 360 one too; an album's .m3u8 is no movie)
            if (++videos > 1) return false;
            found = &e;
        } else if (isPictureFile(e.name)) {
            if (++pictures > 4) return false;  // (a poster, fanart, a cover: not a folder of pictures)
        }
    }
    if (found == nullptr) return false;
    movie = *found;
    return true;
}

MoviePlaylist resolveMoviePlaylist(const std::vector<FolderMediaEntry>& rows, const std::string& priorityDir,
                                   const FolderLister& lister, const MovieLimits& limits,
                                   const std::function<bool()>& cancelled) {
    MoviePlaylist out;
    const std::string prio = trimTrailingSlash(priorityDir);
    struct Slot {
        const FolderMediaEntry* row = nullptr;
        bool found = false;
        MovieItem item;
    };
    std::vector<Slot> slots(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) slots[i].row = &rows[i];
    const auto isCancelled = [&] { return cancelled && cancelled(); };
    const auto lookInto = [&](Slot& sl) {
        ++out.dirsLooked;
        std::vector<FolderMediaEntry> files;
        std::string err;
        if (!lister(sl.row->path, files, err)) return;  // (cannot be read: not a movie folder)
        FolderMediaEntry movie;
        if (!movieFolderVideo(files, movie)) return;
        sl.found = true;
        sl.item.path = movie.path;
        sl.item.dir = trimTrailingSlash(sl.row->path);
        sl.item.size = movie.size;
        sl.item.mtime = movie.mtime;
        sl.item.dirMtime = sl.row->mtime;
        sl.item.vr = vrNameIsImmersive(movie.name);
        ++out.movieFolders;
    };
    const auto isCandidate = [](const FolderMediaEntry& r) {
        return r.dir && !r.path.empty() && !r.name.empty() && r.name[0] != '.';
    };
    const bool hasDeadline = limits.deadline.time_since_epoch().count() != 0;
    // The folder the user chose first (the cap and the deadline never leave it out) ...
    if (!prio.empty()) {
        for (Slot& sl : slots) {
            if (isCandidate(*sl.row) && trimTrailingSlash(sl.row->path) == prio) {
                if (!isCancelled()) lookInto(sl);
                break;
            }
        }
    }
    // ... then the others in the order they are shown.
    for (Slot& sl : slots) {
        if (!isCandidate(*sl.row)) continue;
        if (!prio.empty() && trimTrailingSlash(sl.row->path) == prio) continue;
        if (out.cancelled || isCancelled()) {
            out.cancelled = true;
            ++out.dirsSkipped;
            continue;
        }
        if (out.dirsLooked >= limits.maxDirs || (hasDeadline && std::chrono::steady_clock::now() >= limits.deadline)) {
            ++out.dirsSkipped;
            continue;
        }
        lookInto(sl);
    }
    if (isCancelled()) out.cancelled = true;
    for (Slot& sl : slots) {
        if (sl.row->dir) {
            if (sl.found) out.items.push_back(std::move(sl.item));
        } else {
            MovieItem it;
            it.path = sl.row->path;
            it.size = sl.row->size;
            it.mtime = sl.row->mtime;
            it.vr = vrNameIsImmersive(sl.row->name);
            out.items.push_back(std::move(it));
        }
    }
    return out;
}

void orderMovieItemsLikeBrowser(std::vector<MovieItem>& items, int sortMode, bool sortReversed, bool dirSizes) {
    const int mode = ((sortMode % 3) + 3) % 3;
    const bool rev = sortReversed;
    std::vector<std::size_t> at;  // the movie folders' slots
    std::vector<MovieItem> dirs;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i].dir.empty()) continue;
        at.push_back(i);
        dirs.push_back(items[i]);
    }
    // (Browser's order for folders: the shown label "name/" is the key in Name and the tie-break.)
    std::stable_sort(dirs.begin(), dirs.end(), [mode, rev, dirSizes](const MovieItem& a, const MovieItem& b) {
        if (mode == 1 && a.dirMtime != b.dirMtime) return rev ? a.dirMtime < b.dirMtime : a.dirMtime > b.dirMtime;
        if (mode == 2 && dirSizes && a.size != b.size) return rev ? a.size < b.size : a.size > b.size;
        const std::string la = lastComponent(a.dir) + "/", lb = lastComponent(b.dir) + "/";
        if (mode == 0 && rev) return lb < la;
        return la < lb;
    });
    for (std::size_t k = 0; k < at.size(); ++k) items[at[k]] = std::move(dirs[k]);
}

namespace {

// A card's video: a .webm is a slideshow clip (the pictures' group), never a video of the playlist.
bool isCardVideo(const std::string& name) {
    return isFolderVideoFile(name) && !isWebClipFile(name);
}

void keepRowsForPlaylist(const std::vector<FolderMediaEntry>& in, bool cardOnly, std::vector<FolderMediaEntry>& out) {
    for (const FolderMediaEntry& r : in) {
        if (r.dir) out.push_back(r);
        else if (cardOnly ? isCardVideo(r.name) : isFolderVideoFile(r.name)) out.push_back(r);
    }
}

// The folders in the order the browser would show them, as far as a listing tells: the name (Name,
// reversed when asked) or the date (Date). A folder's size is not known before it is looked into, so
// Largest falls back to the name. Used before the looking, so a cap or the deadline leaves out the folders
// the browser would show last, not the ones that come last in the alphabet.
void sortFolderRowsForLooking(std::vector<FolderMediaEntry>& dirs, int sortMode, bool sortReversed) {
    const int mode = ((sortMode % 3) + 3) % 3;
    const bool rev = sortReversed;
    std::stable_sort(dirs.begin(), dirs.end(), [mode, rev](const FolderMediaEntry& a, const FolderMediaEntry& b) {
        if (mode == 1 && a.mtime != b.mtime) return rev ? a.mtime < b.mtime : a.mtime > b.mtime;
        const std::string la = a.name + "/", lb = b.name + "/";
        if (mode == 0 && rev) return lb < la;
        return la < lb;
    });
}

}  // namespace

PlayFolderPlan planPlayFolder(const PlayFolderRequest& req, const FolderLister& lister,
                              const std::function<bool()>& cancelled) {
    PlayFolderPlan plan;
    // The order of the folder `dir` lies in: a movie folder card plays that folder's listing (the
    // items are in it), while everything below `dir` keeps `dir`'s own order (sortMode).
    const int rowMode = req.rowSortMode >= 0 ? req.rowSortMode : req.sortMode;
    const bool rowRev = req.rowSortMode >= 0 ? req.rowSortRev : req.sortRev;
    const auto isCancelled = [&] { return cancelled && cancelled(); };
    const auto noteKey = [&plan](const std::string& path, long long size, long long mtime) {
        FolderMediaEntry k;
        k.path = path;
        k.size = size;
        k.mtime = mtime;
        plan.keys.push_back(std::move(k));
    };
    const auto takeResult = [&](MoviePlaylist& mp, std::vector<std::string>& videos, std::vector<char>& vr) {
        for (const MovieItem& it : mp.items) {
            videos.push_back(it.path);
            vr.push_back(it.vr ? 1 : 0);
            noteKey(it.path, it.size, it.mtime);
        }
        plan.dirsLooked = mp.dirsLooked;
        plan.dirsSkipped = mp.dirsSkipped;
        plan.movieFolders = mp.movieFolders;
    };
    // (The browser's folder cards have a size only on the disk, outside the vault: see orderMovieItemsLikeBrowser.)
    const bool dirSizes = !req.dir.empty() && !isRemotePath(req.dir) && !VaultManager::isPrivatePath(req.dir);

    if (!req.dir.empty()) {
        std::vector<FolderMediaEntry> own;
        std::string err;
        if (!lister(req.dir, own, err)) {
            plan.ok = false;
            plan.cancelled = isCancelled();
            return plan;
        }
        if (isCancelled()) {
            plan.cancelled = true;
            return plan;
        }
        FolderMediaEntry movie;
        if (movieFolderVideo(own, movie)) {
            // A movie folder: the playlist of the folder it lies in, from this movie.
            std::vector<FolderMediaEntry> rows;
            if (req.haveRows) {
                keepRowsForPlaylist(req.rows, true, rows);
            } else {
                std::vector<FolderMediaEntry> listed;
                std::string perr;
                const std::string parent = folderParentOf(req.dir);
                if (!parent.empty() && lister(parent, listed, perr)) {
                    std::vector<FolderMediaEntry> dirs, files;
                    keepRowsForPlaylist(listed, true, dirs);  // (dirs and videos, still mixed)
                    std::vector<FolderMediaEntry> onlyDirs;
                    for (FolderMediaEntry& r : dirs) (r.dir ? onlyDirs : files).push_back(std::move(r));
                    sortFolderRowsForLooking(onlyDirs, rowMode, rowRev);  // (the final order comes below)
                    sortFolderMediaEntries(files, rowMode, rowRev);
                    rows = std::move(onlyDirs);
                    rows.insert(rows.end(), files.begin(), files.end());
                }
            }
            const std::string chosen = trimTrailingSlash(req.dir);
            bool listedRow = false;
            for (const FolderMediaEntry& r : rows) listedRow = listedRow || (r.dir && trimTrailingSlash(r.path) == chosen);
            if (!listedRow) {  // (not among the rows: it still plays)
                FolderMediaEntry self;
                self.path = chosen;
                self.name = lastComponent(chosen);
                self.dir = true;
                rows.insert(rows.begin(), std::move(self));
            }
            const FolderLister withOwn = [&](const std::string& d, std::vector<FolderMediaEntry>& o, std::string& e) {
                if (trimTrailingSlash(d) == chosen) {  // (already read: not asked again)
                    o = own;
                    return true;
                }
                return lister(d, o, e);
            };
            MoviePlaylist mp = resolveMoviePlaylist(rows, req.dir, withOwn, req.limits, cancelled);
            if (mp.cancelled) {
                plan.cancelled = true;
                return plan;
            }
            if (!req.haveRows) orderMovieItemsLikeBrowser(mp.items, rowMode, rowRev, dirSizes);
            takeResult(mp, plan.groups.videos, plan.groups.videoVr);
            plan.start = movie.path;
            return plan;
        }
        // An ordinary folder: its own pictures and videos as ever, and the movie of each movie folder in it.
        std::vector<FolderMediaEntry> files, dirs;
        for (FolderMediaEntry& e : own) (e.dir ? dirs : files).push_back(std::move(e));
        for (const FolderMediaEntry& f : files) noteKey(f.path, f.size, f.mtime);
        plan.groups = folderPlayGroups(std::move(files), req.sortMode, req.sortRev);
        sortFolderRowsForLooking(dirs, req.sortMode, req.sortRev);
        MoviePlaylist mp = resolveMoviePlaylist(dirs, std::string(), lister, req.limits, cancelled);
        if (mp.cancelled) {
            plan.cancelled = true;
            return plan;
        }
        orderMovieItemsLikeBrowser(mp.items, req.sortMode, req.sortRev, dirSizes);  // (the browser shows the parent, not this)
        std::vector<std::string> videos;
        std::vector<char> vr;
        takeResult(mp, videos, vr);
        videos.insert(videos.end(), plan.groups.videos.begin(), plan.groups.videos.end());
        vr.insert(vr.end(), plan.groups.videoVr.begin(), plan.groups.videoVr.end());
        plan.groups.videos = std::move(videos);
        plan.groups.videoVr = std::move(vr);
        return plan;
    }

    // A video file of the folder the browser shows: that folder's rows, movie folders included.
    if (req.file.empty() || !req.haveRows) {
        plan.ok = false;
        return plan;
    }
    std::vector<FolderMediaEntry> rows;
    keepRowsForPlaylist(req.rows, false, rows);
    MoviePlaylist mp = resolveMoviePlaylist(rows, std::string(), lister, req.limits, cancelled);
    if (mp.cancelled) {
        plan.cancelled = true;
        return plan;
    }
    takeResult(mp, plan.groups.videos, plan.groups.videoVr);
    plan.start = req.file;
    return plan;
}

#ifdef PIXELVR_HAVE_MEDIA
FolderLister makeFolderLister(RemoteFolderLister& remote, const std::function<bool()>& jobCancelled,
                              std::chrono::steady_clock::time_point giveUpAt) {
    const bool hasGiveUp = giveUpAt.time_since_epoch().count() != 0;
    // A listing stops when the job is cancelled or, with a hard stop, when that time has passed.
    const std::function<bool()> cancelled = [jobCancelled, hasGiveUp, giveUpAt] {
        return (jobCancelled && jobCancelled()) || (hasGiveUp && std::chrono::steady_clock::now() >= giveUpAt);
    };
    return [&remote, cancelled](const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err) {
        out.clear();
        if (VaultManager::isPrivatePath(dir) && !VaultManager::instance().isUnlocked()) {
            err = "locked";
            return false;
        }
        if (!isRemotePath(dir)) return scanLocalFolderMedia(dir, out, err, true, cancelled);
        std::vector<RemoteEntry> rows;
        if (!remote.list(dir, rows, err, cancelled)) return false;
        for (const RemoteEntry& r : rows) {
            if (r.name.empty() || r.name[0] == '.' || r.hidden) continue;
            FolderMediaEntry e;
            e.path = joinFolderPath(dir, r.name);
            e.name = r.name;
            e.size = static_cast<long long>(r.size);
            e.mtime = r.mtime;
            e.dir = r.dir;
            out.push_back(std::move(e));
        }
        return true;
    };
}
#endif

bool matchesFolderMediaKind(FolderMediaKind kind, const std::string& name) {
    switch (kind) {
        case FolderMediaKind::Pictures: return isPictureFile(name);
        case FolderMediaKind::PicturesAndClips: return isPictureFile(name) || isWebClipFile(name);
        case FolderMediaKind::Audio: return isAudioFile(name);
        case FolderMediaKind::Videos: return isFolderVideoFile(name);
    }
    return false;
}

std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                            FolderMediaKind kind,
                                            int sortMode,
                                            bool sortReversed,
                                            const std::vector<Browser::Entry>* browserEntries,
                                            const std::string& browserLocation) {
    std::vector<std::string> out;
    if (targetPath.empty() || isHttpUrl(targetPath) || targetPath == "web://browser") return out;

    const std::string dir = parentFolderOf(targetPath);
    if (dir.empty()) return out;

    // 1. Fast path: use the file browser's already-sorted listing when it is
    // showing this folder (covers SMB / SFTP / WebDAV shares without an extra
    // round-trip and carries decrypted labels inside an unlocked vault).
    // Music is the exception: buildMusicQueue has always queued the audio rows of the listing it is
    // played from, even when that view gathers files from several folders (Bookmarks), so it keeps
    // doing exactly that.
    if (browserEntries != nullptr) {
        bool listed = false;
        for (const Browser::Entry& e : *browserEntries) {
            if (e.path == targetPath) {
                listed = true;
                break;
            }
        }
        const std::string loc = trimTrailingSlash(browserLocation);
        const bool musicListing = kind == FolderMediaKind::Audio;
        if (listed && (musicListing || loc == dir || targetPath[0] != '/')) {
            for (const Browser::Entry& e : *browserEntries) {
                if (e.isDir || e.isBack || e.isNetwork || e.path.empty()) continue;
                if (!musicListing && parentFolderOf(e.path) != dir) continue;  // (music: any row in the view)
                const bool matchLabel = !e.label.empty() && matchesFolderMediaKind(kind, e.label);
                const bool matchPath = !vaultcrypto::hasExtension(e.path) && matchesFolderMediaKind(kind, e.path);
                if (matchLabel || matchPath) out.push_back(e.path);
            }
        }
    }

    // 2. Local disk fallback: when the folder is not currently displayed in the
    // browser (e.g. opened from Bookmarks or CLI), read the directory directly
    // and sort with the exact same comparator as Browser::setSortMode.
    // Never scan raw vault directories on disk (filenames are encrypted blobs).
    if (out.empty() && targetPath[0] == '/' && !VaultManager::isPrivatePath(targetPath)) {
        struct FileItem {
            std::string path;
            std::string name;
            long long mtime = 0;
            long long size = 0;
        };
        std::vector<FileItem> files;
        // (Music from the disk keeps the order it has always had, in every browser sort mode and
        // direction: numbers by value, "2 x" before "10 x". Only the browser's own listing wins, so
        // the mode / direction is not even read for it.)
        const bool natural = kind == FolderMediaKind::Audio;
        const int mode = natural ? 0 : ((sortMode % 3) + 3) % 3;
        const bool rev = natural ? false : sortReversed;
        std::error_code ec;
        for (const auto& it : std::filesystem::directory_iterator(
                 std::filesystem::path(dir), std::filesystem::directory_options::skip_permission_denied, ec)) {
            const std::string name = it.path().filename().string();
            std::error_code fec;
            if (name.empty() || name[0] == '.' || !it.is_regular_file(fec)) continue;
            if (vaultcrypto::hasExtension(name) || !matchesFolderMediaKind(kind, name)) continue;
            FileItem f{it.path().string(), name};
            if (mode == 2) {
                const auto sz = it.file_size(fec);
                if (!fec) f.size = static_cast<long long>(sz);
            } else if (mode == 1) {
                const auto wt = it.last_write_time(fec);
                if (!fec) {
                    f.mtime = std::chrono::duration_cast<std::chrono::seconds>(wt.time_since_epoch()).count();
                }
            }
            files.push_back(std::move(f));
            if (files.size() >= 5000) break;
        }
        std::stable_sort(files.begin(), files.end(), [mode, rev, natural](const FileItem& a, const FileItem& b) {
            // (Music from the disk keeps the order it has always had, in every browser sort mode and
            // direction: numbers by value, "2 x" before "10 x". Only the browser's own listing wins.)
            if (natural) return naturalLess(a.name, b.name);
            if (mode == 1 && a.mtime != b.mtime) return rev ? a.mtime < b.mtime : a.mtime > b.mtime;
            if (mode == 2 && a.size != b.size) return rev ? a.size < b.size : a.size > b.size;
            if (mode == 0 && rev) return b.name < a.name;
            return a.name < b.name;
        });
        out.reserve(files.size());
        for (FileItem& f : files) out.push_back(std::move(f.path));
    }

    if (std::find(out.begin(), out.end(), targetPath) == out.end()) out.clear();
    return out;
}

std::vector<std::string> collectFolderMedia(const std::string& targetPath,
                                            FolderMediaKind kind,
                                            const Browser& browser) {
    // The order of the folder the item is in (its own choice, else Name A-Z). The browser's listing,
    // when it shows that folder, is already in that order; the disk fallback sorts with it.
    const FolderPrefs::Pref pref = FolderPrefs::instance().prefFor(parentFolderOf(targetPath));
    return collectFolderMedia(targetPath, kind, pref.sort, pref.rev, &browser.entries(), browser.currentLocation());
}

}  // namespace pixelvr
