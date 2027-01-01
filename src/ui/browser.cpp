#include "ui/browser.hpp"

#include "ui/downloads_model.hpp"
#include "util/file_copy.hpp"
#include "util/sdcard.hpp"
#include "app/file_ops.hpp"
#include "app/folder_prefs.hpp"
#include "app/vault_manager.hpp"
#include "app/vault_crypto.hpp"
#include "app/playlist_store.hpp"
#include "net/mdns_discovery.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"

#include "util/logging.hpp"
#include "util/media_files.hpp"
#include "util/smb_lock.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <map>
#include <set>
#include <system_error>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include "util/spawn.hpp"

#ifdef PIXELVR_HAVE_SMB
#include <libsmbclient.h>

extern char** environ;
#endif

namespace pixelvr {
namespace fs = std::filesystem;

namespace {

// A download refused because a name (a file in it, for a folder) cannot be handed to smbclient safely.
const char* const kBadNameText = "a file name holds a character the SMB download cannot pass on safely (\" or !, or it is too long)";

bool is_video(const std::string& name) { return isPlayableFile(name); }  // anything playable
// (Not a playlist file: an .m3u8 has no picture of its own.)
bool isPreviewMedia(const std::string& name) {
    return isPictureFile(name) || isFolderVideoFile(name) || isAudioFile(name);
}

#ifdef PIXELVR_HAVE_SMB
void smb_auth(const char* srv, const char* shr, char* wg, int wgLen, char* user, int userLen,
              char* pass, int passLen) {
    std::string u, p, w;
    if (srv != nullptr && SmbCredentialsManager::instance().findCredentials(srv, shr ? shr : "", u, p, w)) {
        if (user && userLen > 0) {
            std::strncpy(user, u.c_str(), userLen - 1);
            user[userLen - 1] = '\0';
        }
        if (pass && passLen > 0) {
            std::strncpy(pass, p.c_str(), passLen - 1);
            pass[passLen - 1] = '\0';
        }
        if (wg && wgLen > 0 && !w.empty()) {
            std::strncpy(wg, w.c_str(), wgLen - 1);
            wg[wgLen - 1] = '\0';
        }
        return;
    }
    if (user != nullptr && userLen > 0) user[0] = '\0';  // anonymous / guest
    if (pass != nullptr && passLen > 0) pass[0] = '\0';
}

bool ensure_smb() {
    static bool inited = false;
    static bool ok = false;
    if (!inited) {
        inited = true;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        ok = (smbc_init(smb_auth, 0) == 0);
#pragma GCC diagnostic pop
        if (!ok) {
            PIXELVR_LOG_WARN("libsmbclient init failed");
        }
    }
    return ok;
}

// Why an SMB delete failed, in words (errno only: Samba's own text may name the share).
std::string smb_delete_error(int err) {
    if (err == EACCES || err == EPERM) return "no permission";
    if (err == ENOTEMPTY || err == EEXIST) return "the folder is not empty";
    if (err == EBUSY || err == ETXTBSY) return "it is in use";
    if (err == ENOENT) return "it is no longer there";
    // A folder that was listed but is "not a directory" when removed: a link the server follows for
    // listings but will not remove (Samba with wide links pointing out of the share).
    if (err == ENOTDIR) return "a link on the server could not be removed";
    return err != 0 ? std::string(std::strerror(err)) : std::string("the server refused it");
}

// Deletes `uri` and, for a folder, everything in it first (hidden files too, or the folder would
// not go). The SMB lock is held per directory read and per delete, never across the tree: the media
// prefetch thread uses libsmbclient too, and a big folder would stall playback. Something already
// gone inside the folder counts as deleted. The caller has run ensure_smb().
// What an SMB folder delete leaves in place (links its check found): addresses as smbScanLinks built them.
struct SmbDeleteKeep {
    std::set<std::string> paths;
    int seen = 0;  // kept entries the delete met
};

// `keep` (optional): entries never entered or deleted; a folder holding one is left too (`left` set for
// the caller, no rmdir: it could not go anyway).
bool smb_delete_tree(const std::string& uri, bool isDir, int depth, const std::atomic<bool>& stop, std::string& err,
                     SmbDeleteKeep* keep = nullptr, bool* left = nullptr) {
    if (stop.load()) {
        err = "stopped";
        return false;
    }
    if (!isDir) {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        errno = 0;
        if (smbc_unlink(smbUrl(uri).c_str()) == 0) return true;
        const int e = errno;
        if (e == ENOENT && depth > 0) return true;
        err = smb_delete_error(e);
        return false;
    }
    if (depth >= 24) {
        err = "the folders are nested too deep";
        return false;
    }
    std::string base = uri;
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::vector<std::pair<std::string, bool>> children;  // (uri, is a folder)
    {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        errno = 0;
        const int dh = smbc_opendir(smbUrl(base).c_str());
        if (dh < 0) {
            const int e = errno;
            if (e == ENOENT && depth > 0) return true;
            err = smb_delete_error(e);
            return false;
        }
        struct smbc_dirent* de = nullptr;
        while ((de = smbc_readdir(dh)) != nullptr) {
            const std::string name = de->name;
            if (name.empty() || name == "." || name == "..") continue;
            // A link is removed itself (never followed into what it points to).
            if (de->smbc_type == SMBC_DIR) children.emplace_back(base + "/" + name, true);
            else if (de->smbc_type == SMBC_FILE || de->smbc_type == SMBC_LINK) children.emplace_back(base + "/" + name, false);
        }
        smbc_closedir(dh);
    }
    bool kept = false;
    for (const auto& c : children) {
        if (keep != nullptr && keep->paths.count(c.first) != 0) {
            ++keep->seen;
            kept = true;
            continue;
        }
        bool childLeft = false;
        if (!smb_delete_tree(c.first, c.second, depth + 1, stop, err, keep, &childLeft)) return false;
        kept = kept || childLeft;
    }
    if (kept) {
        if (left != nullptr) *left = true;
        return true;
    }
    std::lock_guard<std::mutex> smb(smbGlobalLock());
    errno = 0;
    if (smbc_rmdir(smbUrl(base).c_str()) == 0) return true;
    err = smb_delete_error(errno);
    return false;
}

// ---- Symlink detection (see smbScanLinks below and tools/nettest/README.md "Symlinks over SMB") ----

struct PlusEntry {
    std::string name;
    bool dir = false;
    uint16_t attrs = 0;   // DOS attributes from the listing itself (0x400 = reparse point)
    uint64_t ino = 0;     // SMB2 file id as libsmbclient reports it (0 = the server gave none)
    uint64_t size = 0;
    int64_t mtime = 0;
};

constexpr uint16_t kAttrReparsePoint = 0x400;  // FILE_ATTRIBUTE_REPARSE_POINT
constexpr uint16_t kAttrHidden = 0x2;           // FILE_ATTRIBUTE_HIDDEN

// "smb://host/share[/...]": a folder inside a share (not the network, a workgroup or a server).
bool smb_in_share(std::string uri) {
    while (!uri.empty() && uri.back() == '/') uri.pop_back();
    if (uri.rfind("smb://", 0) != 0) return false;
    const std::size_t slash = uri.find('/', 6);
    return slash != std::string::npos && slash + 1 < uri.size();
}

// One folder's entries (no "." / ".."), the SMB lock held for the whole read. False + errno on failure.
bool smb_list_plus(const std::string& base, std::vector<PlusEntry>& out, int& err) {
    out.clear();
    std::lock_guard<std::mutex> smb(smbGlobalLock());
    errno = 0;
    const int dh = smbc_opendir(smbUrl(base).c_str());
    if (dh < 0) {
        err = errno;
        return false;
    }
    for (;;) {
        struct stat st;
        std::memset(&st, 0, sizeof st);
        const struct libsmb_file_info* fi = smbc_readdirplus2(dh, &st);
        if (fi == nullptr) break;
        if (fi->name == nullptr) continue;
        PlusEntry e;
        e.name = fi->name;
        if (e.name.empty() || e.name == "." || e.name == "..") continue;
        e.attrs = fi->attrs;
        e.dir = (fi->attrs & 0x10) != 0 || S_ISDIR(st.st_mode);
        e.ino = static_cast<uint64_t>(st.st_ino);
        e.size = fi->size;
        e.mtime = static_cast<int64_t>(fi->mtime_ts.tv_sec);
        out.push_back(std::move(e));
    }
    smbc_closedir(dh);
    return true;
}

bool smb_same_names(const std::string& a, const std::string& b) {
    std::vector<PlusEntry> la, lb;
    int e = 0;
    if (!smb_list_plus(a, la, e) || !smb_list_plus(b, lb, e) || la.size() != lb.size()) return false;
    auto byName = [](const PlusEntry& x, const PlusEntry& y) { return x.name < y.name; };
    std::sort(la.begin(), la.end(), byName);
    std::sort(lb.begin(), lb.end(), byName);
    for (std::size_t i = 0; i < la.size(); ++i)
        if (la[i].name != lb[i].name) return false;
    return true;
}

struct LinkWalk {
    SmbLinkScan r;
    const std::atomic<bool>& stop;
    int maxItems = 0;
    std::atomic<int>* progress = nullptr;
    std::string root;  // the walked folder (no trailing '/')
    std::map<uint64_t, std::string> dirs;  // folder id -> address (walked folders, ancestors, the parent's folders)
    struct FileId { uint64_t size; int64_t mtime; std::string path; bool counted = false; };
    std::map<uint64_t, FileId> files;      // file id -> what it looked like
    explicit LinkWalk(const std::atomic<bool>& s) : stop(s) {}

    bool fail(const std::string& msg) { r.error = msg; return false; }

    bool walk(const std::string& base, int depth) {
        if (stop.load()) { r.stopped = true; return fail("stopped"); }
        if (depth >= 24) return fail("the folders are nested too deep");
        std::vector<PlusEntry> list;
        int e = 0;
        if (!smb_list_plus(base, list, e)) return fail(smb_delete_error(e));
        for (const PlusEntry& en : list) {
            if (stop.load()) { r.stopped = true; return fail("stopped"); }
            if (maxItems > 0 && ++r.items > maxItems) return fail("too many entries");
            if (maxItems <= 0) ++r.items;
            if (progress != nullptr) progress->store(r.items);
            const std::string child = base + "/" + en.name;
            if (en.attrs & kAttrReparsePoint) {  // what a Windows server says about a symlink / junction
                ++r.links;
                ++r.linksByAttr;
                r.linkPaths.push_back(child);
                if (!en.dir) r.fileLinkPaths.push_back(child);
                r.keepPaths.push_back(child);
                continue;
            }
            if (en.dir) {
                ++r.folders;
                if (en.ino != 0) {
                    const auto seen = dirs.find(en.ino);
                    // A folder has one name: the same id twice is a link to it (a folder seen again on the
                    // way down is a loop). Confirmed by its content: other file systems under one share
                    // (btrfs / ZFS volumes) can repeat an id.
                    if (seen != dirs.end()) {
                        if (stop.load()) { r.stopped = true; return fail("stopped"); }
                        if (smb_same_names(seen->second, child)) {
                            ++r.links;
                            ++r.linksByInode;
                            r.linkPaths.push_back(child);
                            r.keepPaths.push_back(child);
                            // The other name inside this folder (not one of the link's own folders above
                            // it, a loop): either could be the link, so both stay.
                            const std::string& other = seen->second;
                            const bool inside = other.size() > root.size() && other.compare(0, root.size() + 1, root + "/") == 0;
                            const bool above = child.compare(0, other.size() + 1, other + "/") == 0;
                            if (inside && !above) r.keepPaths.push_back(other);
                            continue;
                        }
                    } else {
                        dirs[en.ino] = child;
                    }
                }
                if (!walk(child, depth + 1)) return false;
            } else if (en.ino != 0) {
                const auto seen = files.find(en.ino);
                if (seen != files.end()) {
                    if (seen->second.size == en.size && seen->second.mtime == en.mtime) {  // hard link or link
                        ++r.maybeLinks;
                        // Which of the names is the link cannot be told (on Samba, deleting a file symlink deletes
                        // its target): both names stay.
                        if (!seen->second.counted) {
                            seen->second.counted = true;
                            ++r.maybeFiles;
                            if (seen->second.path.compare(0, root.size() + 1, root + "/") == 0) {  // (not a name beside the folder)
                                r.maybePaths.push_back(seen->second.path);
                                r.keepPaths.push_back(seen->second.path);
                            }
                        }
                        r.maybePaths.push_back(child);
                        r.keepPaths.push_back(child);
                    }
                } else {
                    files[en.ino] = {en.size, en.mtime, child, false};
                }
            }
        }
        return true;
    }
};

// "smb://host/share/a/b" -> "smb://host/share/a" ("" when `uri` is the share itself or above it).
std::string smb_parent_inside_share(std::string uri) {
    while (!uri.empty() && uri.back() == '/') uri.pop_back();
    const std::size_t scheme = uri.find("://");
    if (scheme == std::string::npos) return "";
    const std::size_t hostEnd = uri.find('/', scheme + 3);
    if (hostEnd == std::string::npos) return "";
    const std::size_t shareEnd = uri.find('/', hostEnd + 1);  // npos: `uri` is the share
    if (shareEnd == std::string::npos) return "";
    return uri.substr(0, uri.find_last_of('/'));
}
#endif

std::string smb_parent(const std::string& uri) {
    if (isRemoteFsPath(uri)) {
        const std::string p = remoteParent(uri);
        return p.empty() ? "smb://" : p;  // above a server: the network list
    }
    if (uri.size() <= 6) return "";  // "smb://" -> leave the network
    const std::string rest = uri.substr(6);
    const auto slash = rest.find_last_of('/');
    if (slash == std::string::npos) return "smb://";  // server -> discovery
    return "smb://" + rest.substr(0, slash);
}

// The scheme-less part of a network URI, for labels.
std::string without_scheme(const std::string& uri) {
    const std::size_t at = uri.find("://");
    return at == std::string::npos ? uri : uri.substr(at + 3);
}

// What a folder that needs a login says (names the share, never the login itself).
std::string login_message(const std::string& uri, bool refused) {
    SmbCredentialsManager::LoginTarget t;
    const std::string label =
        SmbCredentialsManager::instance().loginTargetFor(uri, t) ? t.label : without_scheme(uri);
    return refused ? "The user name or password for " + label + " was not accepted"
                   : label + " needs a user name and password";
}

// What a folder says that the login works for but may not be opened with it (a folder ACL).
std::string no_permission_message(const std::string& uri) {
    std::string name = without_scheme(uri);
    while (name.size() > 1 && name.back() == '/') name.pop_back();
    const std::size_t cut = name.find_last_of('/');
    if (cut != std::string::npos && cut + 1 < name.size()) name = name.substr(cut + 1);
    return "No permission to open " + name;
}

// Where a configured server starts: smb://host[/share], sftp://host[:port]/folder, ...
std::string share_uri(const SmbShare& s) {
    if (s.protocol == "smb") {
        std::string child = "smb://" + s.host;
        if (!s.share.empty()) child += "/" + s.share;
        return child;
    }
    std::string child = s.protocol + "://" + s.host;
    if (s.port > 0) child += ":" + std::to_string(s.port);
    std::string folder = s.share;
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    // SFTP: a folder without a leading '/' (or none) is in the user's home,
    // written "/~/..." in the URI; the server resolves relative paths there.
    if (s.protocol == "sftp" && (folder.empty() || folder.front() != '/')) {
        return child + "/~" + (folder.empty() ? "" : "/" + folder);
    }
    while (!folder.empty() && folder.front() == '/') folder.erase(folder.begin());
    return child + "/" + folder;
}

// Seconds since the filesystem clock's epoch; only used to order entries.
long long mtime_of(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
}

// `rev` flips the key only: folders with media stay first (else a reversed list starts with the
// empty ones), and equal or unknown keys stay A-Z (so reversing never scrambles them).
void sort_and_append(std::vector<Browser::Entry>& out,
                     std::vector<Browser::Entry>& dirs,
                     std::vector<Browser::Entry>& files, int mode = 0, bool rev = false) {
    auto order = [mode, rev](const Browser::Entry& a, const Browser::Entry& b) {
        // The network list's "+ Add Network Share" button stays on top in every order.
        const bool aAdd = a.path == "smb://__add_share__";
        const bool bAdd = b.path == "smb://__add_share__";
        if (aAdd != bAdd) return aAdd;
        const bool aHasMedia = a.isVideo || !a.previewPath.empty();
        const bool bHasMedia = b.isVideo || !b.previewPath.empty();
        if (aHasMedia != bHasMedia) return aHasMedia > bHasMedia;
        if (mode == 1 && a.mtime != b.mtime) return rev ? a.mtime < b.mtime : a.mtime > b.mtime;
        if (mode == 2 && a.size != b.size) return rev ? a.size < b.size : a.size > b.size;
        if (mode == 0 && rev) return b.label < a.label;  // (in Name the label is the key)
        return a.label < b.label;
    };
    std::stable_sort(dirs.begin(), dirs.end(), order);
    std::stable_sort(files.begin(), files.end(), order);
    out.insert(out.end(), dirs.begin(), dirs.end());
    out.insert(out.end(), files.begin(), files.end());
}

// Re-sorts a listing in place: navigation/action rows stay at the top, then
// folders, then files.
void resort_entries(std::vector<Browser::Entry>& entries, int mode, bool rev) {
    std::size_t firstItem = 0;
    while (firstItem < entries.size() &&
           (entries[firstItem].isBack || entries[firstItem].isNetwork ||
            entries[firstItem].path.empty())) {
        ++firstItem;
    }
    std::vector<Browser::Entry> head(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(firstItem));
    std::vector<Browser::Entry> dirs, files;
    for (std::size_t i = firstItem; i < entries.size(); ++i) {
        (entries[i].isDir ? dirs : files).push_back(entries[i]);
    }
    sort_and_append(head, dirs, files, mode, rev);
    entries = std::move(head);
}

} // namespace

// A location with its own remembered order and view: a real folder (local, SD card / USB, a share
// folder over SMB / SFTP / WebDAV) and the special pages with a fixed address (Bookmarks,
// Playlists, the network list). Those pages keep what they do today: a pick there is remembered
// and survives leaving the page and a restart (for the page, not for every folder). Only the
// vault's missing page has none: nothing about the vault may land in a plain file.
static bool prefsApplyTo(const std::string& loc) {
    return !loc.empty() && loc != Browser::kVaultMissing;
}

Browser::Browser() {
    const char* home = std::getenv("HOME");
    homeDir_ = (home != nullptr) ? home : "/home/steamos";
    downloadDir_ = homeDir_ + "/Downloads";
    quickPath_ = homeDir_ + "/Videos";
    loadBookmarks();
}

void Browser::open() {
    open_ = true;
    browseOpen_.store(true);
    status_.clear();
    saveCurrentFolderState();
    if (lastLocation_ == "playlists://") {
        beginScan(lastLocation_, false, true);
        return;
    }
    // Resume where the user last was this session (local folder or SMB share).
    if (lastInSmb_ && !lastLocation_.empty()) {
        beginScan(lastLocation_, true, true);
        return;
    }
    std::string start = homeDir_;
    if (!lastInSmb_ && !lastLocation_.empty()) {
        std::error_code ec;
        if (fs::is_directory(lastLocation_, ec)) {
            start = lastLocation_;
        }
    }
    beginScan(start, false, !lastLocation_.empty() && start == lastLocation_);
}

void Browser::move(int delta) {
    if (entries_.empty()) return;
    selected_ += delta;
    if (selected_ < 0) selected_ = 0;
    if (selected_ >= static_cast<int>(entries_.size())) {
        selected_ = static_cast<int>(entries_.size()) - 1;
    }
}

// Human-readable byte size, e.g. "1.4 GB".
std::string format_size(long long bytes) {
    if (bytes <= 0) return "";
    char buf[32];
    const double kb = 1024.0, mb = kb * 1024.0, gb = mb * 1024.0;
    if (bytes >= gb) std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / gb);
    else if (bytes >= mb) std::snprintf(buf, sizeof(buf), "%.0f MB", bytes / mb);
    else if (bytes >= kb) std::snprintf(buf, sizeof(buf), "%.0f KB", bytes / kb);
    else std::snprintf(buf, sizeof(buf), "%lld B", bytes);
    return buf;
}

void Browser::setSortMode(int mode, bool reversed) {
    mode = ((mode % 3) + 3) % 3;
    // (Both exchanged: the scan thread reads them.)
    const bool sameMode = sortMode_.exchange(mode) == mode;
    const bool sameRev = sortRev_.exchange(reversed) == reversed;
    if (sameMode && sameRev) return;
    resort_entries(entries_, mode, reversed);
    selected_ = 0;
    first_ = 0;
    // The choice counts for the folder shown only (a special page keeps none).
    if (prefsApplyTo(location_)) FolderPrefs::instance().setOrder(location_, mode, reversed);
}

void Browser::setViewMode(int mode) {
    mode = ((mode % 3) + 3) % 3;
    viewMode_.store(mode);
    // Back at the global view: no own choice any more (the entry may vanish entirely).
    if (prefsApplyTo(location_)) {
        FolderPrefs::instance().setView(location_, mode == viewFallback_.load() ? -1 : mode);
    }
}

void Browser::loadPrefsFor(const std::string& location) {
    FolderPrefs::Pref p;  // the default: Name A-Z, no own view
    if (prefsApplyTo(location)) p = FolderPrefs::instance().prefFor(location);
    sortMode_.store(p.sort);
    sortRev_.store(p.rev);
    viewMode_.store(p.view >= 0 ? p.view : viewFallback_.load());
}

void Browser::scanLocalInto(const std::string& dir, ScanResult& out) {
    if (dir == homeDir_ + "/Music/Playlists") PlaylistStore(dir).migrateLegacy();
    out.inSmb = false;
    out.location = dir;
    if (VaultManager::instance().isVaultPath(dir)) {
        out.title = "Vault (Private)";
    } else if (!dir.empty() && dir == sdCardMount()) {
        out.title = "SD card";
    } else {
        out.title = dir;
    }
    out.entries.clear();

    if (dir == homeDir_) {
        out.entries.push_back({"[ Network ]", "", false, false, false, true});
        // The SD card, while one is inserted, right below Network.
        const std::string card = sdCardMount();
        if (!card.empty()) {
            const uint64_t freeB = freeBytes(card);
            out.entries.push_back({"SD card/", card, true, false, false, false,
                                   "SD card" + (freeB ? "  \xB7  " + gigabytes(freeB) + " free" : std::string())});
        }
    }
    if (dir != "/") {
        out.entries.push_back({".. (up)", "", false, false, true, false});
    }

    std::vector<Entry> dirs, files;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const fs::path p = it->path();
        const std::string name = p.filename().string();
        if (name.empty() || name[0] == '.') continue;  // skip hidden
        if (name.size() > 10 && name.compare(name.size() - 10, 10, ".pvrv.part") == 0) continue;  // being encrypted
        std::error_code dec;
        if (it->is_directory(dec)) {
            if (dir == homeDir_) {
                if (name == "devkit-game" || name == "devkit-utils" ||
                    name == "ffbuild" || name == "pixelvr-src" ||
                    name == "steamvr" || name == "work" ||
                    name == "Desktop" || name == "Templates" ||
                    name == "Public" || name == "Documents") {
                    continue;
                }
            }
            std::string preview;
            long long bestPreviewSize = -1;
            FolderCardCounts cardCounts;  // the card's "3 videos, 1 playlist" (util/media_files.hpp)
            // The folder card's mosaic: pictures and videos directly in it, in name order (audio only
            // when there is nothing else). A fallback picture (one level deeper, or audio) is a single
            // member so the card looks as it did before.
            constexpr std::size_t kMosaicMembers = 9;
            std::vector<std::pair<std::string, std::string>> mosaicMedia, mosaicSound;  // (name, path)
            std::error_code sec;
            for (fs::directory_iterator subIt(p, sec), subEnd; !sec && subIt != subEnd; subIt.increment(sec)) {
                const std::string subName = subIt->path().filename().string();
                if (subName.empty() || subName[0] == '.') continue;
                std::error_code sdec;
                const bool subDir = subIt->is_directory(sdec);
                if (!subDir) cardCounts.add(folderCardCount(subName));
                if (!subDir && isPreviewMedia(subName)) {
                    std::error_code fsec;
                    const long long vsz = static_cast<long long>(fs::file_size(subIt->path(), fsec));
                    const long long score = (!fsec ? vsz : 1);
                    if (score > bestPreviewSize) {
                        bestPreviewSize = score;
                        preview = subIt->path().string();
                    }
                    if (isPictureFile(subName) || isVideoFile(subName)) {
                        mosaicMedia.emplace_back(subName, subIt->path().string());
                    } else if (isAudioFile(subName)) {
                        mosaicSound.emplace_back(subName, subIt->path().string());
                    }
                } else if (subDir) {
                    // Check one level deeper (e.g. ~/Videos/MovieFolder/movie.mp4)
                    std::error_code ssec2;
                    for (fs::directory_iterator subIt2(subIt->path(), ssec2), subEnd2;
                         !ssec2 && subIt2 != subEnd2; subIt2.increment(ssec2)) {
                        const std::string subName2 = subIt2->path().filename().string();
                        if (subName2.empty() || subName2[0] == '.') continue;
                        const bool subDir2 = subIt2->is_directory(ssec2);
                        if (!subDir2) cardCounts.add(folderCardCount(subName2));
                        if (!subDir2 && isPreviewMedia(subName2)) {
                            std::error_code fsec2;
                            const long long vsz2 = static_cast<long long>(fs::file_size(subIt2->path(), fsec2));
                            const long long score2 = (!fsec2 ? vsz2 : 1);
                            if (score2 > bestPreviewSize) {
                                bestPreviewSize = score2;
                                preview = subIt2->path().string();
                            }
                        }
                    }
                }
            }
            const std::string counts = folderCardSummary(cardCounts);
            std::string detail = !counts.empty()
                ? (counts + (bestPreviewSize > 0 ? "  \xB7  " + format_size(bestPreviewSize) : ""))
                : "Folder";
            auto byName = [](const std::pair<std::string, std::string>& a,
                             const std::pair<std::string, std::string>& b) { return a.first < b.first; };
            std::sort(mosaicMedia.begin(), mosaicMedia.end(), byName);
            std::sort(mosaicSound.begin(), mosaicSound.end(), byName);
            if (mosaicMedia.empty()) mosaicMedia.swap(mosaicSound);
            std::vector<std::string> previewMembers;
            for (const auto& m : mosaicMedia) {
                if (previewMembers.size() >= kMosaicMembers) break;
                previewMembers.push_back(m.second);
            }
            if (previewMembers.empty() && !preview.empty()) previewMembers.push_back(preview);
            Entry dirEntry{name + "/", p.string(), true, false, false, false, detail,
                           bestPreviewSize > 0 ? bestPreviewSize : 0, preview, mtime_of(p)};
            dirEntry.previewMembers = std::move(previewMembers);
            dirs.push_back(std::move(dirEntry));
        } else {
            // Encrypted vault file: shown under its real name (stored inside it) and plain size.
            std::string shown = name;
            long long plainSize = -1;
            if (name.size() > 5 && name.compare(name.size() - 5, 5, vaultcrypto::kExtension) == 0) {
                vaultcrypto::Reader vr;
                if (vr.open(p.string())) {
                    shown = vr.name();
                    plainSize = static_cast<long long>(vr.size());
                } else {
                    shown = "Encrypted file (vault locked)";
                }
            }
            const bool isVid = is_video(shown);
            if (dir == homeDir_ && !isVid) continue;  // hide log/tarball files in home root
            std::error_code sec;
            const long long sz = plainSize >= 0 ? plainSize : static_cast<long long>(fs::file_size(p, sec));
            files.push_back({shown, p.string(), false, isVid, false, false,
                             format_size(sec ? 0 : sz), sec ? 0 : sz, isVid ? p.string() : "",
                             mtime_of(p)});
        }
    }
    sort_and_append(out.entries, dirs, files, out.sortMode, out.sortRev);
}

void Browser::scanSmbInto(const std::string& uri, ScanResult& out) {
    out.inSmb = true;
    out.location = uri;
    out.title = uri;
    out.entries.clear();
    out.entries.push_back({".. (up)", "", false, false, true, false});

    if (isRemoteFsPath(uri)) {
        std::vector<RemoteEntry> list;
        std::string err;
        if (!remoteList(uri, list, err)) {
            if (isRemoteLoginError(err)) {  // (remoteList sends no login known to be missing or refused)
                const SmbCredentialsManager& creds = SmbCredentialsManager::instance();
                // "Not accepted" only when a password was sent; else it "needs" one.
                out.login = (creds.loginHasPassword(uri) && !creds.loginMissing(uri)) ? 2 : 1;
                out.status = login_message(uri, out.login == 2);
                return;
            }
            if (isRemotePermissionError(err)) {  // the login works on the server, not for this folder
                out.status = no_permission_message(uri);
                return;
            }
            out.status = "Cannot browse " + without_scheme(uri) + ": " + err;
            return;
        }
        std::vector<Entry> rdirs, rfiles;
        std::string base = uri;
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        for (const RemoteEntry& e : list) {
            if (e.name.empty() || e.name[0] == '.') continue;
            const std::string child = base + "/" + e.name;
            if (e.dir) {
                // The folder's date sorts it under Newest / Oldest. Not its size: SFTP gives the
                // directory node's size (4096) and WebDAV 0, never what is inside.
                Entry d{e.name + "/", child, true, false, false, false};
                d.mtime = static_cast<long long>(e.mtime);
                d.inShare = true;
                rdirs.push_back(std::move(d));
            } else {
                const long long sz = static_cast<long long>(e.size);
                Entry f{e.name, child, false, is_video(e.name), false, false, format_size(sz), sz, "",
                        static_cast<long long>(e.mtime)};
                f.inShare = true;
                rfiles.push_back(std::move(f));
            }
        }
        sort_and_append(out.entries, rdirs, rfiles, out.sortMode, out.sortRev);
        out.status.clear();  // (the header shows "1-6 of N"; the bottom row the focused name)
        return;
    }

#ifdef PIXELVR_HAVE_SMB
    std::vector<Entry> dirs, files;
    bool browsed = false;
    int openErr = 0;  // errno of a failed smbc_opendir
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    // The network list: SMB servers that advertise themselves by mDNS, asked by our own unicast-answered
    // query (mdns_discovery.hpp) while libsmbclient browses NetBIOS below, so it adds no time. (The future
    // waits for it on every way out of here.)
    std::future<std::vector<mdns::Service>> mdnsScan;
    if (uri == "smb://") {
        try {
            mdnsScan = std::async(std::launch::async, [] { return mdns::browse("_smb._tcp.local", 1200); });
        } catch (const std::system_error&) {  // (no thread to be had: the list goes without it)
        }
    }
    if (uri != "smb://") {
        // A password that is not saved (asked at the first access), or a login refused here before:
        // ask for it without sending anything to the server.
        const bool missing = creds.loginMissing(uri);
        if (missing || creds.loginRefused(uri)) {
            out.login = missing ? 1 : 2;
            out.status = login_message(uri, !missing);
            return;
        }
    }
    {
        // libsmbclient is not thread-safe: hold the global SMB lock across the
        // whole enumeration so it can't race the media stream's prefetch thread
        // (concurrent use aborts inside Samba name resolution).
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        if (!ensure_smb()) {
            out.status = "SMB unavailable";
            return;
        }
        errno = 0;
        int dh = smbc_opendir(smbUrl(uri).c_str());
        openErr = dh < 0 ? errno : 0;
        if (dh >= 0) {
            browsed = true;
            if (uri != "smb://") creds.noteLoginWorked(uri);
            // Inside a share: names with their size, date and DOS attributes in one pass (no request per
            // entry). Hidden is what the server says (FILE_ATTRIBUTE_HIDDEN: Samba's "hide dot files",
            // the default, and "hide files"; Windows' hidden flag); a dot-file the server shows is listed.
            if (smb_in_share(uri)) {
                std::string base = uri;
                while (!base.empty() && base.back() == '/') base.pop_back();
                for (;;) {
                    struct stat st;
                    std::memset(&st, 0, sizeof st);
                    const struct libsmb_file_info* fi = smbc_readdirplus2(dh, &st);
                    if (fi == nullptr) break;
                    if (fi->name == nullptr) continue;
                    const std::string name = fi->name;
                    if (name.empty() || name == "." || name == "..") continue;
                    if (fi->attrs & kAttrHidden) continue;
                    const std::string child = base + "/" + name;
                    if ((fi->attrs & 0x10) != 0 || S_ISDIR(st.st_mode)) {
                        Entry d{name + "/", child, true, false, false, false};
                        d.mtime = static_cast<long long>(st.st_mtime);
                        d.inShare = true;
                        dirs.push_back(std::move(d));
                    } else {
                        const long long sz = static_cast<long long>(fi->size);
                        Entry f{name, child, false, is_video(name), false, false, format_size(sz), sz, "",
                                static_cast<long long>(st.st_mtime)};
                        f.inShare = true;
                        files.push_back(std::move(f));
                    }
                }
                smbc_closedir(dh);
                dh = -1;
            }
            struct smbc_dirent* de = nullptr;
            while (dh >= 0 && (de = smbc_readdir(dh)) != nullptr) {
                const std::string name = de->name;
                if (name.empty() || name[0] == '.') continue;  // ".", ".." (workgroups, servers, shares)
                if (name.back() == '$') continue;  // hidden admin shares
                std::string child = uri;
                if (child.empty() || child.back() != '/') child += '/';
                child += name;
                switch (de->smbc_type) {
                    case SMBC_WORKGROUP:
                    case SMBC_SERVER:
                    case SMBC_FILE_SHARE:
                        // (No meaningful date: these stay in name order.)
                        dirs.push_back({name + "/", child, true, false, false, false});
                        break;
                    case SMBC_DIR: {
                        // The folder's date, so Newest / Oldest order a share of one folder per film
                        // (one round trip each, as files already pay). Its size stays unknown: that
                        // would mean listing inside every folder under the SMB lock.
                        Entry d{name + "/", child, true, false, false, false};
                        struct stat st{};
                        if (smbc_stat(smbUrl(child).c_str(), &st) == 0) d.mtime = static_cast<long long>(st.st_mtime);
                        d.inShare = true;
                        dirs.push_back(std::move(d));
                        break;
                    }
                    case SMBC_FILE: {
                        struct stat st{};
                        long long sz = 0;
                        long long mt = 0;
                        if (smbc_stat(smbUrl(child).c_str(), &st) == 0) {
                            sz = static_cast<long long>(st.st_size);
                            mt = static_cast<long long>(st.st_mtime);
                        }
                        Entry f{name, child, false, is_video(name), false, false, format_size(sz), sz, "", mt};
                        f.inShare = true;
                        files.push_back(std::move(f));
                        break;
                    }
                    default:
                        break;
                }
            }
            if (dh >= 0) smbc_closedir(dh);
        }
    }

    // NetBIOS browsing often misses modern servers; augment the network root with
    // configured manual shares and mDNS-advertised SMB hosts (NAS, macOS, Samba+avahi).
    if (uri == "smb://") {
        std::set<std::string> seen;
        // The very first entry in the SMB list is the "+ Add SMB Share" button!
        dirs.push_back({"+ Add Network Share", "smb://__add_share__", true, false, false, false, "SMB, SFTP or WebDAV"});
        seen.insert("smb://__add_share__");

        // Prepend all user-configured manual shares (SMB, SFTP, WebDAV) so private/unadvertised servers always appear
        const auto configuredShares = SmbCredentialsManager::instance().shares();
        for (const auto& s : configuredShares) {
            if (s.host.empty()) continue;
            const std::string child = share_uri(s);
            if (!seen.insert(child).second) continue;
            std::string label = s.name.empty() ? s.host : s.name;
            std::string detail = s.anonymous ? "Configured (Guest)" : "Configured (Protected)";
            if (s.protocol != "smb") detail = std::string(remoteProtocolLabel(child)) + (s.anonymous ? " (Guest)" : "");
            // (Vault shares are only in the list while the vault is unlocked.) Marked as the vault's
            // own folder is: "Vault (Private)".
            if (s.vault) detail = std::string(remoteProtocolLabel(child)) + " \xB7 Vault (Private)";
            if (s.protocol != "smb") {
                dirs.push_back({label + "  (" + s.host + ")", child, true, false, false, false, detail});
            } else if (!s.share.empty()) {
                dirs.push_back({label + "  (" + s.host + "/" + s.share + ")", child, true, false, false, false, detail});
            } else {
                dirs.push_back({label + "  (" + s.host + ")", child, true, false, false, false, detail});
            }
        }
        for (const auto& d : dirs) seen.insert(d.path);
        // mDNS first: avahi only knows what its cache holds within about a second, and on Wi-Fi the
        // multicast answers it waits for mostly never arrive (a NAS vanished from this list after the
        // headset slept). Its names are also the plain ones (avahi-browse -p escapes spaces as "\032").
        int byMdns = 0, byAvahi = 0;
        for (const mdns::Service& sv : mdnsScan.valid() ? mdnsScan.get() : std::vector<mdns::Service>{}) {
            const std::string child = "smb://" + sv.address;
            if (!seen.insert(child).second) continue;
            dirs.push_back({sv.instance + "  (" + sv.address + ")", child, true, false, false, false});
            ++byMdns;
        }
        // (Not popen: its shell would inherit every descriptor of ours, a playing video's decoder too.)
        std::string avahi;
        if (spawnutil::runCapture({"timeout", "4", "avahi-browse", "-trp", "_smb._tcp"}, avahi)) {
            std::size_t pos = 0;
            while (pos < avahi.size()) {
                std::size_t nl = avahi.find('\n', pos);
                if (nl == std::string::npos) nl = avahi.size();
                const std::string line = avahi.substr(pos, nl - pos);
                pos = nl + 1;
                if (line.empty() || line[0] != '=') continue;  // resolved records only
                std::vector<std::string> f;
                std::string cur;
                for (const char* c = line.c_str(); *c != '\0'; ++c) {
                    if (*c == ';') {
                        f.push_back(cur);
                        cur.clear();
                    } else if (*c != '\n') {
                        cur += *c;
                    }
                }
                f.push_back(cur);
                if (f.size() < 8 || f[7].empty()) continue;
                const std::string child = "smb://" + f[7];
                if (!seen.insert(child).second) continue;
                const std::string label = (f[3].empty() ? f[7] : f[3]);
                dirs.push_back({label + "  (" + f[7] + ")", child, true, false,
                                false, false});
                ++byAvahi;
            }
        }
        PIXELVR_LOG_INFO("Network list: %d server(s) by mDNS, %d more by avahi", byMdns, byAvahi);
        browsed = browsed || !dirs.empty();
    }

    if (!browsed) {
        if (uri != "smb://" && SmbCredentialsManager::isLoginErrno(openErr)) {
            // Logon failure / access denied: remembered, so this login is not sent to the share
            // again. Not when this login already listed a folder of the share: then only this
            // folder may not be opened with it.
            if (!creds.noteLoginRefused(uri)) {
                out.status = no_permission_message(uri);
                return;
            }
            out.login = creds.loginHasPassword(uri) ? 2 : 1;
            out.status = login_message(uri, out.login == 2);
            return;
        }
        out.status = "Cannot browse " + uri;
        return;
    }
    sort_and_append(out.entries, dirs, files, out.sortMode, out.sortRev);
    out.status.clear();  // (the header shows "1-6 of N"; the bottom row the focused name)
#else
    out.status = "SMB support not built";
#endif
}

void Browser::updateActiveFilterFor(const std::string& loc, bool isSmb) {
    if (loc == "playlists://") {
        activeFilter_ = 3;
    } else if (loc == "bookmarks://") {
        activeFilter_ = 6;
    } else if (isSmb || isRemotePath(loc)) {
        activeFilter_ = 4;
    } else if (loc == kVaultMissing || VaultManager::instance().isVaultPath(loc)) {
        activeFilter_ = 7;
    } else if (!downloadDir_.empty() && (loc == downloadDir_ || loc.rfind(downloadDir_ + "/", 0) == 0)) {
        activeFilter_ = 5;
    } else if (loc == homeDir_ + "/Downloads" || loc.rfind(homeDir_ + "/Downloads/", 0) == 0) {
        activeFilter_ = 5;
    } else if (loc == homeDir_ + "/Music" || loc.rfind(homeDir_ + "/Music/", 0) == 0) {
        activeFilter_ = 2;
    } else if (loc == homeDir_ + "/Videos" || loc.rfind(homeDir_ + "/Videos/", 0) == 0) {
        activeFilter_ = 1;
    } else {
        activeFilter_ = 0;
    }
}

void Browser::saveCurrentFolderState() {
    if (location_.empty() || scanning_.load()) return;
    if (entries_.size() == 1 && entries_[0].label == "Scanning..." && entries_[0].path.empty()) {
        return;
    }
    std::string selPath;
    if (selected_ >= 0 && selected_ < static_cast<int>(entries_.size())) {
        selPath = entries_[static_cast<std::size_t>(selected_)].path;
    }
    folderHistory_[location_] = {selected_, first_, selPath};
}

// Starts a background scan so SMB discovery (NetBIOS + mDNS, seconds) and large
// directories never freeze the render loop. poll() publishes the result.
void Browser::beginScan(const std::string& location, bool isSmb,
                        bool restoreView, const std::string& childPath) {
    // (A folder in the vault has a plain name: not logged.)
    PIXELVR_LOG_INFO("beginScan '%s' smb=%d scanning=%d restore=%d", log::shown(VaultManager::forLog(location)).c_str(),
                     isSmb ? 1 : 0, scanning_.load() ? 1 : 0, restoreView ? 1 : 0);
    updateActiveFilterFor(location, isSmb);
    if (location != location_ && !location_.empty()) {  // where a Cancel in the sign-in dialog goes back to
        backLoc_ = location_;
        backSmb_ = inSmb_;
    }
    location_ = location;
    inSmb_ = isSmb;
    loadPrefsFor(location);  // the order and view of the folder being opened (before the scan thread starts)
    if (location == kVaultMissing || VaultManager::instance().isVaultPath(location)) {
        title_ = "Vault (Private)";
    } else if (!location.empty() && location == sdCardMount()) {
        title_ = "SD card";
    } else if (location == "playlists://") {
        title_ = "Playlists";
    } else if (location == "bookmarks://") {
        title_ = "Bookmarks";
    } else {
        title_ = location;
    }
    status_ = "Scanning...";
    entries_.clear();
    entries_.push_back({"Scanning...", "", false, false, false, false});
    selected_ = 0;

    if (scanning_.load() && scanThread_.joinable()) {
        PIXELVR_LOG_INFO("beginScan DEFERRED (scan in progress)");
        // A scan is already running (possibly waiting on the SMB lock held by a
        // download). Defer this request rather than joining on the main thread,
        // which would freeze the UI until the download's read returns.
        pendingScanLoc_ = location;
        pendingScanSmb_ = isSmb;
        pendingScanRestore_ = restoreView;
        pendingScanChildPath_ = childPath;
        hasPendingScan_ = true;
        cancelPlaylistScan_.store(true);
        return;
    }
    if (scanThread_.joinable()) scanThread_.join();  // previous scan has finished
    restoreViewOnScan_ = restoreView;
    restoreChildPath_ = childPath;
    scanReady_.store(false);
    scanning_.store(true);
    cancelPlaylistScan_.store(false);
    scanBookmarks_ = bookmarks_;  // the scan thread never reads bookmarks_ itself
    scanThread_ = std::thread([this, location, isSmb, playlistDir = playlistDir_] {
        runScan(location, isSmb, playlistDir);
    });
}

void Browser::openPath(const std::string& localDir) {
    open_ = true;
    browseOpen_.store(true);
    status_.clear();
    beginScan(localDir, false);
}

void Browser::openFolderAt(const std::string& dir, const std::string& child) {
    const bool remote = isRemotePath(dir);  // (SMB too: a local listing of an address finds nothing)
    // (Its remembered place would win over `child`.)
    folderHistory_.erase(dir);
    open_ = true;
    browseOpen_.store(true);
    status_.clear();
    beginScan(dir, remote, /*restoreView=*/true, child);
    activeFilter_ = remote ? 4 : 0;
}

void Browser::openNetwork() {
    open_ = true;
    browseOpen_.store(true);
    status_.clear();
    beginScan("smb://", true);
    activeFilter_ = 4;
}

void Browser::leaveLoginFolder() {
    const std::string here = location_;
    quietLogin_ = true;
    if (!backLoc_.empty() && backLoc_ != here) {
        // (A copy: beginScan overwrites backLoc_ with the folder we are leaving, and would then scan
        // that one again instead of going back.)
        const std::string back = backLoc_;
        beginScan(back, backSmb_, true, here);
    } else {
        beginScan("smb://", true, true, here);
    }
}

void Browser::openHome() {
    openPath(homeDir_);
    activeFilter_ = 0;
}

void Browser::openVideos() {
    const std::string v = homeDir_ + "/Videos";
    std::error_code ec;
    if (fs::is_directory(v, ec)) {
        openPath(v);
    } else {
        openPath(homeDir_);
    }
    activeFilter_ = 1;
}

void Browser::openMusic() {
    const std::string m = homeDir_ + "/Music";
    std::error_code ec;
    if (fs::is_directory(m, ec)) {
        openPath(m);
    } else {
        openPath(homeDir_);
    }
    activeFilter_ = 2;
}

void Browser::openPlaylists(const std::string& playlistDir) {
    playlistDir_ = playlistDir;
    openPath("playlists://");
}

void Browser::openDownloads() {
    std::error_code ec;
    if (!fs::is_directory(downloadDir_, ec)) {
        fs::create_directories(downloadDir_, ec);
    }
    openPath(downloadDir_);
    activeFilter_ = 5;
}

void Browser::openDrives() {
    const std::string d = "/run/media";
    std::error_code ec;
    if (fs::is_directory(d, ec)) {
        openPath(d);
    } else {
        openPath("/");
    }
    activeFilter_ = 0;
}

void Browser::openVault() {
    VaultManager& vm = VaultManager::instance();
    if (!vm.isUnlocked()) return;
    if (!vm.ensureDirectories()) {  // on an SD card that is not inserted: say so, never make a new vault
        open_ = true;
        browseOpen_.store(true);
        status_.clear();
        beginScan(kVaultMissing, false);
        activeFilter_ = 7;
        return;
    }
    openPath(vm.vaultDir());
    activeFilter_ = 7;
}

void Browser::openBookmarks() {
    open_ = true;
    browseOpen_.store(true);
    status_.clear();
    beginScan("bookmarks://", false);
    activeFilter_ = 6;
}

void Browser::addBookmark(const std::string& path, const std::string& label) {
    if (path.empty() || path == "bookmarks://" || path == "smb://__add_share__" || path == kVaultMissing) return;
    for (auto& b : bookmarks_) {
        if (b.path == path) return;
    }
    std::string l = label;
    if (l.empty()) {
        if (isRemotePath(path)) {
            std::string rest = without_scheme(path);
            while (!rest.empty() && rest.back() == '/') rest.pop_back();
            l = rest;
        } else {
            fs::path p(path);
            l = p.filename().string();
            if (l.empty()) l = path;
        }
    }
    bookmarks_.push_back({path, l});
    quickPath_ = path;
    saveBookmarks();
    if (location_ == "bookmarks://") {
        beginScan("bookmarks://", false);
    }
}

void Browser::removeBookmark(const std::string& path) {
    auto it = std::remove_if(bookmarks_.begin(), bookmarks_.end(), [&](const Bookmark& b) {
        return b.path == path;
    });
    if (it != bookmarks_.end()) {
        bookmarks_.erase(it, bookmarks_.end());
        saveBookmarks();
        if (location_ == "bookmarks://") {
            beginScan("bookmarks://", false);
        }
    }
}

bool Browser::isBookmarked(const std::string& path) const {
    if (path.empty() || path == "bookmarks://") return false;
    for (const auto& b : bookmarks_) {
        if (b.path == path) return true;
    }
    return false;
}

void Browser::loadBookmarks() {
    bookmarks_.clear();
    const char* home = std::getenv("HOME");
    std::string path = std::string(home ? home : ".") + "/.config/pixelvr/bookmarks.json";
    std::ifstream f(path);
    if (f.is_open()) {
        std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        f.close();

        std::size_t pos = 0;
        while ((pos = content.find('{', pos)) != std::string::npos) {
            std::size_t endObj = content.find('}', pos);
            if (endObj == std::string::npos) break;
            std::string obj = content.substr(pos, endObj - pos + 1);
            pos = endObj + 1;

            auto extract = [&](const std::string& key) -> std::string {
                std::string pat = "\"" + key + "\"";
                auto kpos = obj.find(pat);
                if (kpos == std::string::npos) return "";
                auto col = obj.find(':', kpos + pat.length());
                if (col == std::string::npos) return "";
                auto q1 = obj.find('\"', col + 1);
                if (q1 == std::string::npos) return "";
                auto q2 = obj.find('\"', q1 + 1);
                if (q2 == std::string::npos) return "";
                return obj.substr(q1 + 1, q2 - q1 - 1);
            };
            std::string bPath = extract("path");
            std::string bLabel = extract("label");
            if (!bPath.empty()) {
                bookmarks_.push_back({bPath, bLabel});
            }
        }
    }
    // Written by an older version: bookmarks into vault folders were saved too. Kept for this run
    // (hidden while locked), and the file is written again without them.
    if (std::any_of(bookmarks_.begin(), bookmarks_.end(), [](const Bookmark& b) { return VaultManager::isPrivatePath(b.path); })) {
        saveBookmarks();
    }

    if (bookmarks_.empty() && !quickPath_.empty()) {
        addBookmark(quickPath_);
    }
}

void Browser::saveBookmarks() const {
    const char* home = std::getenv("HOME");
    std::string configDir = std::string(home ? home : ".") + "/.config/pixelvr";
    std::error_code ec;
    std::filesystem::create_directories(configDir, ec);

    std::string path = configDir + "/bookmarks.json";
    std::ofstream f(path, std::ios::trunc);
    if (!f.is_open()) return;

    // Bookmarks into vault shares or vault folders are never written (the file is outside the vault):
    // they last in memory until the vault locks (a share's) or the player quits (a folder's, hidden
    // while locked).
    std::vector<const Bookmark*> kept;
    for (const Bookmark& b : bookmarks_) {
        if (!VaultManager::isPrivatePath(b.path)) kept.push_back(&b);
    }
    f << "[\n";
    for (std::size_t i = 0; i < kept.size(); ++i) {
        f << "  {\n";
        f << "    \"path\": \"" << kept[i]->path << "\",\n";
        f << "    \"label\": \"" << kept[i]->label << "\"\n";
        f << "  }" << (i + 1 < kept.size() ? ",\n" : "\n");
    }
    f << "]\n";
    f.close();
}

void Browser::scanBookmarksInto(ScanResult& out) {
    out.inSmb = false;
    out.location = "bookmarks://";
    out.title = "Bookmarks";
    out.entries.clear();
    out.entries.push_back({".. (Home)", homeDir_, true, false, true, false});

    std::size_t visible = 0;  // vault bookmarks only count while the vault is open
    for (const auto& bm : scanBookmarks_) {
        if (!VaultManager::isPrivatePath(bm.path) || VaultManager::instance().isUnlocked()) ++visible;
    }
    if (visible == 0) return;  // the content area says what to do (the app's empty state)
    out.status.clear();

    for (const auto& bm : scanBookmarks_) {
        // Bookmarks into the vault stay invisible while it is locked.
        if (VaultManager::isPrivatePath(bm.path) && !VaultManager::instance().isUnlocked()) continue;
        if (bm.path.empty()) continue;
        const bool isSmb = isRemotePath(bm.path);
        std::error_code ec;
        const bool isVid = is_video(bm.path);
        const bool isDir = isSmb ? !isVid : fs::is_directory(bm.path, ec);
        std::string label = bm.label;
        if (label.empty()) {
            if (isSmb) {
                label = without_scheme(bm.path);
                while (!label.empty() && label.back() == '/') label.pop_back();
            } else {
                fs::path p(bm.path);
                label = p.filename().string();
                if (label.empty()) label = bm.path;
            }
        }
        std::string detail = isSmb ? std::string(remoteProtocolLabel(bm.path)) + (isVid ? " Video" : " Share")
                                   : (isDir ? "Folder" : "Video File");
        std::string previewPath = isDir ? "" : bm.path;
        out.entries.push_back({label, bm.path, isDir, isVid, false, false, detail, 0, previewPath});
    }
}

bool Browser::inVault() const {
    return location_ == kVaultMissing || VaultManager::instance().isVaultPath(location_);
}

bool Browser::inPrivateShare() const {
    return isRemotePath(location_) && SmbCredentialsManager::isVaultShareUri(location_);
}

void Browser::forgetPrivate() {
    auto priv = [](const std::string& p) { return isRemotePath(p) && SmbCredentialsManager::isVaultShareUri(p); };
    // Rows shown now (the network list, bookmarks): the vault shares' ones go at once.
    if (!priv(location_)) {
        const std::string selPath = focused() != nullptr ? focused()->path : std::string();
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry& e) { return priv(e.path); }),
                       entries_.end());
        if (priv(selPath) || selected_ >= static_cast<int>(entries_.size())) selected_ = 0;
        first_ = std::min(first_, std::max(0, static_cast<int>(entries_.size()) - 1));
    }
    // Bookmarks into vault shares (never saved: in memory only).
    bookmarks_.erase(std::remove_if(bookmarks_.begin(), bookmarks_.end(), [&](const Bookmark& b) { return priv(b.path); }),
                     bookmarks_.end());
    // Folder history: where the browser was, and the rows focused there.
    for (auto it = folderHistory_.begin(); it != folderHistory_.end();) {
        it = (priv(it->first) || priv(it->second.selectedPath)) ? folderHistory_.erase(it) : std::next(it);
    }
    if (priv(lastLocation_)) {
        lastLocation_.clear();
        lastInSmb_ = false;
    }
    if (priv(backLoc_)) {
        backLoc_.clear();
        backSmb_ = false;
    }
    if (priv(restoreChildPath_)) restoreChildPath_.clear();
    if (hasPendingScan_ && priv(pendingScanLoc_)) {
        pendingScanLoc_ = "smb://";
        pendingScanChildPath_.clear();
    }
    if (priv(pendingScanChildPath_)) pendingScanChildPath_.clear();
    if (priv(loginNeed_.uri)) loginNeed_ = {};
    status_.clear();  // (it may name a file of a vault share: "Downloaded ...", "Can't play ...")
    // Downloads from vault shares: the running one stops (its partial file is removed), queued ones
    // go, and none of them stays in the list. One that finished in this very frame (its thread is
    // done, poll() has not seen it yet) counts as running: it is not reported or settled either.
    // A job counts as private when it started as one (its share may have left the vault since), when
    // its share is a vault share now, or when it points into the vault.
    VaultManager& vm = VaultManager::instance();
    auto privJob = [&](const DownloadJob& j) { return j.intoVault || priv(j.uri) || vm.isVaultPath(j.localPath); };
    const bool privateRunning = (dlActive_.load() || dlDone_.load()) && dlActiveJob_ >= 0 &&
                                dlActiveJob_ < static_cast<int>(dlJobs_.size()) &&
                                privJob(dlJobs_[static_cast<std::size_t>(dlActiveJob_)]);
    if (privateRunning) {
        if (dlActive_.load()) stopDownload();
        dlPrivateDropped_ = true;
        dlVaultSwitched_ = false;  // (nothing is said about it now)
        dlDroppedPath_ = dlJobs_[static_cast<std::size_t>(dlActiveJob_)].localPath;
        dlName_.clear();
    } else {
        // Nothing writes into the vault's download folder: what is left there (a finished download
        // not encrypted yet) goes now.
        wipeVaultIncoming({});
    }
    dlQueue_.erase(std::remove_if(dlQueue_.begin(), dlQueue_.end(),
                                  [&](const DownloadQueueItem& q) { return q.intoVault || priv(q.uri) || vm.isVaultPath(q.destDir); }),
                   dlQueue_.end());
    dlJobs_.erase(std::remove_if(dlJobs_.begin(), dlJobs_.end(), privJob), dlJobs_.end());
    dlActiveJob_ = -1;  // (indexes moved)
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
    }
}

void Browser::wipeVaultIncoming(const std::string& droppedPath) {
    VaultManager& vm = VaultManager::instance();
    std::error_code ec;
    if (!vm.isUnlocked()) {
        // Locked: nothing in it may stay (finished downloads not encrypted yet, partial files).
        const std::string incoming = vm.incomingDir();
        if (!incoming.empty()) fs::remove_all(incoming, ec);
    } else if (!droppedPath.empty() && fs::path(droppedPath).parent_path().filename() == ".incoming") {
        // Unlocked again before the stopped download's thread ended: only its own file goes.
        fs::remove_all(droppedPath, ec);
        fs::remove(droppedPath + ".part", ec);
    }
}

bool Browser::downloadingIntoVault() const {
    return std::any_of(dlJobs_.begin(), dlJobs_.end(), [](const DownloadJob& j) {
        return (j.state == 0 || j.state == 4) &&
               (j.intoVault || (isRemotePath(j.uri) && SmbCredentialsManager::isVaultShareUri(j.uri)));
    });
}

bool Browser::isFileActionTarget(const Entry& e) const {
    if (e.isBack || e.isNetwork || e.playlistLink || e.path.empty() || e.path[0] != '/' || inSmb_) return false;
    if (location_ == kVaultMissing || isRemotePath(e.path)) return false;
    const std::string card = sdCardMount();
    if (!card.empty() && e.path == card) return false;  // the card itself (Delete would wipe it)
    if (e.path.size() > 5 && e.path.compare(e.path.size() - 5, 5, ".part") == 0) return false;  // being written
    if (isDownloadTarget(e.path)) return false;  // a running or queued download's target
    if (!e.isDir && e.label == "Encrypted file (vault locked)") return false;
    return true;
}

namespace {
bool pathUnder(const std::string& p, const std::string& dir) {
    return p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/');
}

// Why a download can't go where it belongs (Browser::destinationFor): the status line and the
// Downloads list's reason. (Neither names the share or the file.) 2 = kDestVaultMoving.
std::string destStatus(int why) {
    return why == 2 ? "Download not started: wait until the vault has moved" : "Download failed: the vault can't be used now";
}
std::string destError(int why) {
    return why == 2 ? "Wait until the vault has moved" : "The vault can't be used now";
}
}  // namespace

// What a stopped download of a new folder leaves: nothing, or (the player quits) its finished files.
static void dropPartialFolder(const std::string& dir, bool keepFinished) {
    std::error_code ec;
    if (!keepFinished) {
        fs::remove_all(dir, ec);
        return;
    }
    // (The unfinished file is gone already. Folders with nothing in them go: deepest first.)
    std::vector<fs::path> dirs{dir};
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code tec;
        if (it->is_directory(tec) && !it->is_symlink(tec)) dirs.push_back(it->path());
    }
    for (auto d = dirs.rbegin(); d != dirs.rend(); ++d) {
        std::error_code rec;
        fs::remove(*d, rec);  // (refused while something is in it)
    }
}

bool Browser::isUnfinishedDownload(const std::string& path) const {
    if (path.empty() || isRemotePath(path)) return false;
    // Plain copies of vault-share downloads (being written, or waiting to be encrypted).
    const std::string incoming = VaultManager::instance().incomingDir();
    if (!incoming.empty() && pathUnder(path, incoming)) return true;
    const bool part = path.size() > 5 && path.compare(path.size() - 5, 5, ".part") == 0;
    for (const DownloadJob& j : dlJobs_) {
        if ((j.state != 0 && j.state != 4) || j.localPath.empty() || !pathUnder(path, j.localPath)) continue;
        // A file in a folder has the name <name>.part until it is whole: under its real name it can be
        // played while the rest still downloads. (Not one on its way into the vault: a plain copy.)
        const bool wholeInFolder = j.isDir && !part && path != j.localPath && !j.intoVault &&
                                   !(isRemotePath(j.uri) && SmbCredentialsManager::isVaultShareUri(j.uri));
        if (!wholeInFolder) return true;
    }
    return false;
}

int Browser::destinationFor(const std::string& uri, const std::string& name, std::string& target, bool& intoVault) {
    intoVault = isRemotePath(uri) && SmbCredentialsManager::isVaultShareUri(uri);
    std::string destDir = downloadDir_.empty() ? homeDir_ + "/Downloads" : downloadDir_;
    if (intoVault) {
        // From a vault share: into the vault (never the download folder). Written into a hidden
        // folder inside it until complete, then encrypted from there into the vault.
        VaultManager& vm = VaultManager::instance();
        if (!vm.isUnlocked() || !vm.ensureDirectories() || vm.incomingDir().empty()) return kDestVaultUnusable;
        // The vault is moving (to / from the SD card): its download folder would be left behind
        // at the old place, outside the vault.
        if (FileOps::instance().relocationPending()) return kDestVaultMoving;
        destDir = vm.incomingDir();
        std::error_code ec;
        fs::create_directories(destDir, ec);
        fs::permissions(destDir, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (!fs::is_directory(destDir, ec)) return kDestVaultUnusable;
    }
    target = destDir + "/" + name;
    return 0;
}

bool Browser::dlPrivate(const std::string& uri) const {
    return dlQuiet_.load() || VaultManager::isPrivatePath(uri);
}

int Browser::reconcileVaultDownloads() {
    // Whether a download from `uri` belongs into the vault now.
    auto vaultNow = [](const std::string& uri) { return isRemotePath(uri) && SmbCredentialsManager::isVaultShareUri(uri); };
    int n = 0;
    // The running one: stopped (it can't be moved while smbclient writes it). One that finished in
    // this very frame is left to poll(): a finished vault download is encrypted into the vault even
    // when its share has just left it, and a finished normal one is complete where it is.
    if (dlActive_.load() && dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size())) {
        const DownloadJob& a = dlJobs_[static_cast<std::size_t>(dlActiveJob_)];
        if (vaultNow(a.uri) != a.intoVault && !dlPrivateDropped_) {
            stopDownload();
            dlVaultSwitched_ = true;  // poll(): says why, removes what it wrote
            dlDroppedPath_ = a.localPath;
            ++n;
        }
    }
    // Queued ones: where their share belongs now; failed if that can't be used.
    for (DownloadJob& j : dlJobs_) {
        if (j.state != 4 || vaultNow(j.uri) == j.intoVault) continue;
        std::string target;
        bool iv = false;
        const int bad = destinationFor(j.uri, fs::path(j.localPath).filename().string(), target, iv);
        for (auto it = dlQueue_.begin(); it != dlQueue_.end(); ++it) {
            if (it->uri != j.uri) continue;
            if (bad != 0) {
                dlQueue_.erase(it);
            } else {
                it->destDir = target;
                it->intoVault = iv;
            }
            break;
        }
        if (bad != 0) {
            failJob(j, destError(bad));
            ++n;
        } else {
            j.localPath = target;  // (nothing lost: not counted)
            j.intoVault = iv;
        }
    }
    return n;
}

// How hard the system struggled for the processor, memory and disk (seconds waited in all, and % of the
// last 10 s): SteamVR ending during a download is one of the reasons for a shutdown.
static std::string systemPressure() {
    std::string out;
    for (const char* what : {"cpu", "memory", "io"}) {
        std::ifstream f(std::string("/proc/pressure/") + what);
        std::string line;
        if (!std::getline(f, line)) continue;
        double avg10 = 0.0;
        long long total = 0;
        if (std::sscanf(line.c_str(), "some avg10=%lf avg60=%*f avg300=%*f total=%lld", &avg10, &total) != 2) continue;
        char buf[80];
        std::snprintf(buf, sizeof buf, "%s%s %.0f%% %.1f s", out.empty() ? "" : ", ", what, avg10, static_cast<double>(total) / 1e6);
        out += buf;
    }
    std::ifstream vm("/proc/vmstat");
    std::string key;
    long long value = 0;
    while (vm >> key >> value) {
        if (key.rfind("allocstall_", 0) == 0 && value > 0) out += ", " + key + " " + std::to_string(value);
    }
    return out;
}

void Browser::beginShutdownDownloads() {
    dlQueue_.clear();
    if (dlActive_.load() && !dlShutdown_) {
        dlShutdown_ = true;  // (told once: shutdownDownloads() comes after this)
        // A paused one too: SIGCONT first (a stopped child must never be left behind), then the
        // kill. The thread removes the partial file (dlStopped_); a folder starts no further file.
        dlPaused_.store(false);  // (a folder thread waiting in its pause loop goes on to the abort)
        // Nobody asked for this folder to go: its finished files stay (SteamVR ending took ten finished
        // films with it), and the same download later only fetches the rest. Not after a Stop (that one
        // says the files are deleted), and never a private one.
        if (!dlAbort_.load() && !dlQuiet_.load()) dlKeepFinished_.store(true);
        dlAbort_.store(true);
        dlStopped_.store(true);
        const int pid = dlPid_.load();
        if (pid > 0) {
            kill(pid, SIGCONT);
            kill(pid, SIGKILL);
        }
        PIXELVR_LOG_INFO("Download stopped at shutdown (%s)", systemPressure().c_str());
    }
}

void Browser::shutdownDownloads() {
    beginShutdownDownloads();
    if (dlThread_.joinable()) dlThread_.join();
    dlActive_.store(false);
    dlShutdown_ = false;
}

void Browser::retargetBookmarks(const std::string& from, const std::string& to) {
    bool changed = false;
    for (Bookmark& b : bookmarks_) {
        if (!pathUnder(b.path, from)) continue;
        const bool exact = b.path == from;
        b.path = to + b.path.substr(from.size());
        if (exact && !to.empty()) {
            const std::string leaf = fs::path(to).filename().string();
            if (!leaf.empty() && !VaultManager::isPrivatePath(to)) b.label = leaf;
        }
        changed = true;
    }
    if (changed) {
        saveBookmarks();
        if (location_ == "bookmarks://") beginScan("bookmarks://", false);
    }
}

void Browser::dropBookmarksUnder(const std::string& path) {
    const auto it = std::remove_if(bookmarks_.begin(), bookmarks_.end(), [&](const Bookmark& b) { return pathUnder(b.path, path); });
    if (it == bookmarks_.end()) return;
    bookmarks_.erase(it, bookmarks_.end());
    saveBookmarks();
    if (location_ == "bookmarks://") beginScan("bookmarks://", false);
}

bool Browser::deleteFocused(std::string& deletedName) {
    const Entry* e = focused();
    if (e == nullptr || e->isBack || inSmb_) return false;
    std::error_code ec;
    deletedName = e->label;
    fs::path p(e->path);
    VaultManager::instance().cleanPublicThumbs(e->path);
    VaultManager::instance().cleanVaultThumbs(e->path);  // a deleted vault file takes its thumbnail along
    if (fs::is_directory(p, ec)) {
        fs::remove_all(p, ec);
    } else {
        fs::remove(p, ec);
    }
    if (ec) {
        status_ = "Delete failed: " + ec.message();
        return false;
    }
    status_ = "Deleted " + deletedName;
    saveCurrentFolderState();
    beginScan(location_, inSmb_, true);
    return true;
}

bool Browser::isRemoteDeleteTarget(const Entry& e) const {
    if (!inSmb_ || e.isBack || e.isNetwork || !e.inShare || e.path.empty() || !isRemotePath(e.path)) return false;
    if (location_.empty() || location_ == "smb://" || e.path == "smb://__add_share__") return false;
    // (A vault share's rows are only listed while the vault is unlocked; never acted on after.)
    if (SmbCredentialsManager::isVaultShareUri(e.path) && !VaultManager::instance().isUnlocked()) return false;
    return true;
}

const char* const kSmbLinkWarning = "Links on the server can't always be detected: what they point to is deleted too.";

namespace {
std::string with_thousands(long long n) {
    std::string d = std::to_string(n < 0 ? -n : n);
    for (int i = static_cast<int>(d.size()) - 3; i > 0; i -= 3) d.insert(static_cast<std::size_t>(i), ",");
    return n < 0 ? "-" + d : d;
}
bool under_any_other(const std::string& p, const std::vector<std::string>& all) {
    for (const std::string& o : all) {
        if (o != p && p.size() > o.size() && p.compare(0, o.size() + 1, o + "/") == 0) return true;
    }
    return false;
}
constexpr int kDeleteCheckMaxItems = 100000;  // (a loop no id gives away, SMB1: ends the walk)
}  // namespace

std::string networkDeleteQuestion(const std::string& label, bool isDir, bool isSmb, const DeleteCheckResult* check) {
    const std::string q = "\"" + label + "\"";
    if (!isDir) return q + " is deleted permanently.";
    if (!isSmb) return q + " and everything in it are deleted permanently.";
    std::string t;
    if (check != nullptr && check->ok) {
        t = check->items == 0 ? q + " (empty) is deleted permanently."
                              : q + " and " + with_thousands(check->items) + (check->items == 1 ? " item" : " items") +
                                    " in it are deleted permanently.";
    } else {
        t = q + " and everything in it are deleted permanently.";
        if (check != nullptr) t += " It could not be checked for links (" + check->error + ").";
    }
    if (check != nullptr && check->ok && check->keptLinks > 0) {
        const int n = check->keptLinks;
        const bool one = n == 1;
        const int files = n - check->keptLinkDirs;
        const std::string what = files == 0 ? (one ? "another folder" : "other folders")
                                 : check->keptLinkDirs == 0 ? (one ? "another file" : "other files")
                                                            : "other folders or files";
        t += "\nThis folder contains " + with_thousands(n) + (one ? " link to " : " links to ") + what + "." +
             (one ? " It is kept, so what it points to is not deleted." : " They are kept, so what they point to is not deleted.");
    }
    if (check != nullptr && check->ok && check->keptMaybe > 0) {
        const int n = check->keptMaybe;
        t += "\n" + with_thousands(n) + (n == 1 ? " file appears twice under different names (a link or a second name of the same file). Both names are kept."
                                                 : " files appear twice under different names (a link or a second name of the same file). They are kept.");
    }
    t += "\n";
    t += kSmbLinkWarning;
    return t;
}

bool Browser::needsDeleteCheck(const Entry& e) {
    return e.isDir && !e.path.empty() && e.path.rfind("smb://", 0) == 0;
}

// The guards every network delete (and its check) passes. False with `why`.
static bool remote_delete_blocked_by_download(const std::vector<Browser::DownloadJob>& jobs, const Browser::Entry& e) {
    // A running or queued download reads it (or the folder it is in): it would fail halfway.
    for (const Browser::DownloadJob& j : jobs) {
        if ((j.state == 0 || j.state == 4) && !j.uri.empty() &&
            (pathUnder(j.uri, e.path) || (j.isDir && pathUnder(e.path, j.uri)))) {
            return true;
        }
    }
    return false;
}

bool Browser::startDeleteCheck(const Entry& e, std::string& why) {
    if (!isRemoteDeleteTarget(e) || !needsDeleteCheck(e)) {
        why = "This can't be deleted";
        return false;
    }
    if (rdActive_.load()) {
        why = "Wait until the other delete has finished";
        return false;
    }
    if (remote_delete_blocked_by_download(dlJobs_, e)) {
        why = "It is being downloaded: stop the download first";
        return false;
    }
    // As the delete: nothing is sent with a login known to be missing or refused there.
    const SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    if (creds.loginMissing(e.path) || creds.loginRefused(e.path)) {
        why = "Sign in to the share first";
        return false;
    }
    if (dcRunning_.load()) {
        if (dcUri_ == e.path) return true;  // (already checking it)
        // Another folder's check, or a cancelled one still on its last request.
        why = dcUri_.empty() ? "Wait a moment: the last check is still stopping" : "Wait until the other folder has been checked";
        return false;
    }
    if (dcThread_.joinable()) dcThread_.join();
    dcUri_ = e.path;
    dcHave_ = false;
    {
        std::lock_guard<std::mutex> lk(dcMutex_);
        dcPendingSet_ = false;
    }
    dcAbort_.store(false);
    dcProgress_.store(0);
    dcRunning_.store(true);
    PIXELVR_LOG_INFO("Network delete: checking %s for links", log::shown(VaultManager::forLog(e.path)).c_str());
    const std::string uri = e.path;
    dcThread_ = std::thread([this, uri] {
        const SmbLinkScan r = smbScanLinks(uri, dcAbort_, kDeleteCheckMaxItems, &dcProgress_);
        DeleteCheckResult c;
        c.uri = uri;
        c.ok = r.ok;
        c.error = r.error;
        c.items = r.items;
        c.keepPaths = r.keepPaths;
        for (const std::string& k : r.keepPaths) {
            if (under_any_other(k, r.keepPaths)) continue;  // (left with the one it is in)
            if (std::find(r.linkPaths.begin(), r.linkPaths.end(), k) != r.linkPaths.end()) {
                ++c.keptLinks;
                if (std::find(r.fileLinkPaths.begin(), r.fileLinkPaths.end(), k) == r.fileLinkPaths.end()) ++c.keptLinkDirs;
            } else if (std::find(r.maybePaths.begin(), r.maybePaths.end(), k) != r.maybePaths.end()) {
                ++c.keptMaybeNames;
            } else {
                ++c.keptTargets;
            }
        }
        c.keptMaybe = r.maybeFiles;
        PIXELVR_LOG_INFO("Network delete check: %s, %d items, %d links (%d maybe)", r.ok ? "done" : (r.stopped ? "stopped" : "failed"),
                         r.items, r.links, r.maybeLinks);
        {
            std::lock_guard<std::mutex> lk(dcMutex_);
            dcPending_ = std::move(c);
            dcPendingSet_ = true;
        }
        dcRunning_.store(false);
    });
    return true;
}

int Browser::deleteCheckState() {
    if (dcUri_.empty()) return 0;
    if (!dcHave_) {
        std::lock_guard<std::mutex> lk(dcMutex_);
        if (dcPendingSet_ && dcPending_.uri == dcUri_) {
            dcResult_ = std::move(dcPending_);
            dcPendingSet_ = false;
            dcHave_ = true;
        }
    }
    return dcHave_ ? 2 : 1;
}

void Browser::cancelDeleteCheck() {
    if (dcUri_.empty()) return;
    if (!dcHave_) PIXELVR_LOG_INFO("Network delete check: cancelled");
    dcAbort_.store(true);  // (joined once it has ended: poll(), the next check, the destructor)
    dcUri_.clear();
    dcHave_ = false;
}

bool Browser::startRemoteDelete(const Entry& e, std::string& why) {
    if (!isRemoteDeleteTarget(e)) {
        why = "This can't be deleted";
        return false;
    }
    if (rdActive_.load()) {
        why = "Wait until the other delete has finished";
        return false;
    }
    if (remote_delete_blocked_by_download(dlJobs_, e)) {
        why = "It is being downloaded: stop the download first";
        return false;
    }
    if (dcRunning_.load() && dcUri_ == e.path) {
        why = "Wait until the folder has been checked";
        return false;
    }
    if (rdThread_.joinable()) rdThread_.join();  // (ended: poll() has taken its result)
    // The check of this folder (SMB): its links stay.
    rdKeep_.clear();
    rdKeptLinks_ = 0;
    rdKeptMaybe_ = 0;
    if (deleteCheckState() == 2 && dcResult_.uri == e.path && dcResult_.ok) {
        rdKeep_ = dcResult_.keepPaths;
        rdKeptLinks_ = dcResult_.keptLinks;
        rdKeptMaybe_ = dcResult_.keptMaybeNames;
    }
    if (dcUri_ == e.path) {
        dcUri_.clear();
        dcHave_ = false;
    }
    rdUri_ = e.path;
    rdName_ = e.label;
    while (!rdName_.empty() && rdName_.back() == '/') rdName_.pop_back();
    rdParent_ = location_;
    {
        std::lock_guard<std::mutex> lk(rdMutex_);
        rdOk_ = false;
        rdError_.clear();
        rdKeptSeen_ = 0;
    }
    rdHasResult_ = false;
    rdDone_.store(false);
    rdAbort_.store(false);
    rdActive_.store(true);  // until poll() has taken the result: one at a time
    PIXELVR_LOG_INFO("Network delete: %s (%s)", log::shown(VaultManager::forLog(e.path)).c_str(), e.isDir ? "folder" : "file");
    const std::string uri = e.path;
    const bool isDir = e.isDir;
    if (!rdKeep_.empty()) PIXELVR_LOG_INFO("Network delete: %d links are left in place", rdKeptLinks_);
    rdThread_ = std::thread([this, uri, isDir, keepList = rdKeep_] {
        std::string err;
        bool ok = false;
        int keptSeen = 0;
        if (isRemoteFsPath(uri)) {
            ok = remoteDelete(uri, isDir, err, &rdAbort_);
        } else {
#ifdef PIXELVR_HAVE_SMB
            // As the listing: nothing is sent with a login known to be missing or refused there.
            const SmbCredentialsManager& creds = SmbCredentialsManager::instance();
            if (creds.loginMissing(uri) || creds.loginRefused(uri)) {
                std::lock_guard<std::mutex> lk(rdMutex_);
                rdOk_ = false;
                rdError_ = "sign in to the share first";
                rdDone_.store(true);
                return;
            }
            bool ready = false;
            {
                std::lock_guard<std::mutex> smb(smbGlobalLock());
                ready = ensure_smb();
            }
            if (ready) {
                SmbDeleteKeep keep;
                keep.paths.insert(keepList.begin(), keepList.end());
                ok = smb_delete_tree(uri, isDir, 0, rdAbort_, err, keep.paths.empty() ? nullptr : &keep);
                keptSeen = keep.seen;
            } else {
                err = "SMB unavailable";
            }
#else
            err = "SMB support not built";
#endif
        }
        {
            std::lock_guard<std::mutex> lk(rdMutex_);
            rdOk_ = ok;
            rdError_ = err;
            rdKeptSeen_ = keptSeen;
        }
        rdDone_.store(true);
    });
    return true;
}

bool Browser::takeRemoteDeleteResult(std::string& message, bool& ok, bool& priv) {
    if (!rdHasResult_) return false;
    rdHasResult_ = false;
    message = std::move(rdResult_);
    rdResult_.clear();
    ok = rdResultOk_;
    priv = rdResultPriv_;
    return true;
}

void Browser::rescan() {
    saveCurrentFolderState();
    beginScan(location_, inSmb_, true);
}

std::vector<Browser::Crumb> Browser::crumbs() const {
    std::vector<Crumb> out;
    if (location_.empty()) return out;
    if (location_ == "bookmarks://") return {{"Bookmarks", location_, false}};
    if (onPlaylists()) return {{"Playlists", location_, false}};
    if (location_ == kVaultMissing) return {{"Vault (Private)", location_, false}};
    auto lastPart = [](const std::string& p) {
        std::string s = p;
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        const std::size_t slash = s.find_last_of('/');
        return slash == std::string::npos ? s : s.substr(slash + 1);
    };
    if (inSmb_) {
        // Same steps as "..": folder -> share -> server -> network list.
        for (std::string p = location_; !p.empty() && out.size() < 64; p = smb_parent(p)) {
            out.push_back({p == "smb://" ? "Network" : lastPart(without_scheme(p)), p, true});
        }
    } else {
        const std::string vault = VaultManager::instance().vaultDir();
        const bool inVaultDir = VaultManager::instance().isVaultPath(location_);
        const std::string card = sdCardMount();
        for (fs::path p(location_); out.size() < 64; p = p.parent_path()) {
            const std::string ps = p.string();
            if (inVaultDir && ps == vault) {
                out.push_back({"Vault (Private)", ps, false});
                break;
            }
            if (!inVaultDir && !card.empty() && ps == card) {  // the card is a root, like Home
                out.push_back({"SD card", ps, false});
                break;
            }
            if (ps == homeDir_) {
                out.push_back({"Home", ps, false});
                break;
            }
            if (ps.empty() || ps == "/" || !p.has_parent_path() || p.parent_path() == p) {
                if (ps == "/") out.push_back({"/", ps, false});
                break;
            }
            out.push_back({lastPart(ps), ps, false});
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

void Browser::openCrumb(int index) {
    const std::vector<Crumb> c = crumbs();
    if (index < 0 || index + 1 >= static_cast<int>(c.size())) return;  // the current folder: nothing to do
    const Crumb& to = c[static_cast<std::size_t>(index)];
    // Coming back up keeps the folder we came from selected, like "..".
    beginScan(to.path, to.smb, true, c[static_cast<std::size_t>(index) + 1].path);
}

bool Browser::canCreateFolder() const {
    return !inSmb_ && !location_.empty() && location_[0] == '/' && !isRemotePath(location_);
}

bool Browser::createFolder(const std::string& name) {
    if (!canCreateFolder() || name.empty()) return false;
    if (name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos) {
        status_ = "Folder names can't contain / or \\";
        return false;
    }
    std::error_code ec;
    const fs::path dest = fs::path(location_) / name;
    if (fs::exists(dest, ec)) {
        status_ = "An item with that name already exists";
        return false;
    }
    if (!fs::create_directory(dest, ec) || ec) {
        status_ = "Could not create folder: " + (ec ? ec.message() : std::string("unknown error"));
        return false;
    }
    status_ = "Created folder " + name;
    saveCurrentFolderState();
    folderHistory_[location_].selectedPath = dest.string();
    beginScan(location_, inSmb_, true);
    return true;
}

bool Browser::renameFocused(const std::string& newName) {
    const Entry* e = focused();
    if (e == nullptr || e->isBack || inSmb_ || newName.empty() || !isFileActionTarget(*e)) return false;
    if (newName == "." || newName == ".." || newName.find_first_of("/\\") != std::string::npos) {
        status_ = "A name can't contain / or \\";
        return false;
    }
    std::error_code ec;
    fs::path src(e->path);
    if (src.extension() == vaultcrypto::kExtension) {
        // Encrypted vault file: the real name lives inside it.
        if (!vaultcrypto::setStoredName(src.string(), newName)) {
            status_ = "Rename failed (vault locked?)";
            return false;
        }
        status_ = "Renamed to " + newName;
        beginScan(location_, inSmb_, true);
        return true;
    }
    fs::path dest = src.parent_path() / newName;
    if (dest == src) return true; // unchanged
    if (fs::exists(dest, ec)) {
        status_ = "An item with that name already exists";
        return false;
    }
    fs::rename(src, dest, ec);
    if (ec) {
        status_ = "Rename failed: " + ec.message();
        return false;
    }
    status_ = "Renamed to " + newName;
    saveCurrentFolderState();
    folderHistory_[location_].selectedPath = dest.string();
    beginScan(location_, inSmb_, true);
    return true;
}

std::string Browser::parentDir() const {
    if (onPlaylists()) return homeDir_ + "/Music";
    if (location_ == "bookmarks://") return homeDir_;
    if (location_.empty() || location_ == "/" || inSmb_) return "";
    fs::path p(location_);
    return p.parent_path().string();
}

std::string Browser::homeDir() const {
    const char* h = std::getenv("HOME");
    return h ? std::string(h) : "/";
}

std::string Browser::videosDir() const {
    std::string d = homeDir() + "/Videos";
    std::error_code ec;
    return fs::is_directory(d, ec) ? d : homeDir();
}

std::string Browser::downloadsDir() const {
    std::string d = homeDir() + "/Downloads";
    std::error_code ec;
    return fs::is_directory(d, ec) ? d : homeDir();
}

void Browser::runScan(std::string location, bool isSmb, const std::string& playlistDir) {
    ScanResult r;
    if (location == kVaultMissing) {
        r.location = location;
        r.title = "Vault (Private)";
        r.status = "Insert the SD card with your vault";
        r.entries.push_back({".. (up)", "", false, false, true, false});
        r.entries.push_back({"Insert the SD card with your vault", "", false, false, false, false,
                             "The vault is on the SD card"});
    } else if (location == "bookmarks://") {
        scanBookmarksInto(r);
    } else if (location == "playlists://") {
        r.location = location;
        r.title = "Playlists";
        r.entries.push_back({".. (Music)", homeDir_ + "/Music", true, false, true, false});
        for (const auto& file : PlaylistStore(playlistDir).library(true, [this] { return cancelPlaylistScan_.load(); })) {
            std::string label = file.name;
            if (!file.available) label += " (unavailable)";
            Entry row{std::move(label), file.path, false, file.available, false, false,
                      file.linked ? "Linked playlist" : "Playlist"};
            row.playlistLink = file.linked;
            row.playlistUnavailable = !file.available;
            if (!file.linked) {
                std::error_code ec;
                const auto bytes = fs::file_size(file.path, ec);
                if (!ec) row.size = static_cast<long long>(bytes);
                row.mtime = mtime_of(file.path);
            }
            r.entries.push_back(std::move(row));
        }
        r.sortMode = sortMode_.load();
        r.sortRev = sortRev_.load();
        resort_entries(r.entries, r.sortMode, r.sortRev);
    } else {
        // The order is read once here and kept with the result (see poll()).
        r.sortMode = sortMode_.load();
        r.sortRev = sortRev_.load();
        if (isSmb) {
            scanSmbInto(location, r);
        } else {
            scanLocalInto(location, r);
        }
    }
    // (A folder in the vault has a plain name, and the status of a vault share's folder may name the
    // share: neither is logged.)
    const bool privScan = VaultManager::isPrivatePath(location);
    PIXELVR_LOG_INFO("scan done '%s': %zu entries (status=%s)", log::shown(privScan ? "(private)" : location).c_str(), r.entries.size(),
                     log::shown(privScan ? "(private)" : r.status).c_str());
    {
        std::lock_guard<std::mutex> lk(scanMutex_);
        scanResult_ = std::move(r);
    }
    scanReady_.store(true);
    scanning_.store(false);  // last: keeps isBusy() true until results are ready
}

Browser::Result Browser::activate(std::string& playPath) {
    if (selected_ < 0 || selected_ >= static_cast<int>(entries_.size())) {
        return Result::None;
    }
    const Entry e = entries_[static_cast<std::size_t>(selected_)];

    if (e.isBack) {
        const std::string prevChild = location_;
        if (onPlaylists()) {
            beginScan(homeDir_ + "/Music", false, true);
            return Result::Navigated;
        }
        if (location_ == "bookmarks://" || location_ == kVaultMissing) {
            beginScan(homeDir_, false, true, location_ == kVaultMissing ? std::string() : prevChild);
            return Result::Navigated;
        }
        if (!inSmb_ && !location_.empty() && location_ == sdCardMount()) {  // up from the card: home
            beginScan(homeDir_, false, true, prevChild);
            return Result::Navigated;
        }
        if (inSmb_) {
            const std::string parent = smb_parent(location_);
            if (parent.empty()) {
                beginScan(homeDir_, false, true, prevChild);
            } else {
                beginScan(parent, true, true, prevChild);
            }
        } else {
            if (VaultManager::instance().isVaultPath(location_)) {
                if (location_ == VaultManager::instance().vaultDir()) {
                    beginScan(homeDir_, false, true, prevChild);
                } else {
                    const fs::path p(location_);
                    beginScan(p.has_parent_path() ? p.parent_path().string() : homeDir_, false, true, prevChild);
                }
            } else {
                const fs::path p(location_);
                beginScan(p.has_parent_path() ? p.parent_path().string() : "/", false, true, prevChild);
            }
        }
        return Result::Navigated;
    }
    if (e.path == "smb://__add_share__") {
        return Result::AddSmbShare;
    }
    if (e.isNetwork) {
        saveCurrentFolderState();
        beginScan("smb://", true, false);
        return Result::Navigated;
    }
    if (e.isDir) {
        saveCurrentFolderState();
        const bool isSmb = e.isNetwork || isRemotePath(e.path);
        beginScan(e.path, isSmb, false);
        return Result::Navigated;
    }
    if (e.isVideo) {
        saveCurrentFolderState();
        // Stream by default: local files and SMB shares both play in place. The
        // media engine opens smb:// URLs directly, so there is no need to copy
        // the file to the device first. Downloading is an explicit action
        // (downloadFocused), surfaced as the browser's context option.
        playPath = e.path;
        return Result::Play;
    }
    if (!isRemotePath(e.path) && hasExtension(e.path, {".pvrplugin"})) {
        playPath = e.path;
        return Result::InstallPlugin;
    }
    return Result::None;
}

bool Browser::downloadFocused() {
    if (selected_ < 0 ||
        selected_ >= static_cast<int>(entries_.size())) {
        return false;
    }
    const Entry e = entries_[static_cast<std::size_t>(selected_)];
    if (!inSmb_ || e.isBack || e.isNetwork || e.isDir || e.path.empty()) {
        status_ = inSmb_ ? "Highlight a file to download (folders ask to confirm)"
                         : "Downloads are for network files";
        PIXELVR_LOG_WARN("Download: nothing downloadable focused (dir=%d smb=%d)",
                         e.isDir ? 1 : 0, inSmb_ ? 1 : 0);
        return false;
    }
    startDownload(e.path, e.label, false);
    return true;
}

const Browser::Entry* Browser::focused() const {
    if (selected_ < 0 || selected_ >= static_cast<int>(entries_.size())) {
        return nullptr;
    }
    return &entries_[static_cast<std::size_t>(selected_)];
}

Browser::~Browser() {
    shutdownDownloads();  // (normally done already, before the XR teardown)
    cancelPlaylistScan_.store(true);
    if (scanThread_.joinable()) scanThread_.join();
    if (dlThread_.joinable()) dlThread_.join();
    if (measureThread_.joinable()) measureThread_.join();
    rdAbort_.store(true);  // a network delete stops after the item it is on
    if (rdThread_.joinable()) rdThread_.join();
    dcAbort_.store(true);  // as the check before one
    if (dcThread_.joinable()) dcThread_.join();
}

void Browser::startDownload(const std::string& uri, const std::string& nameIn,
                            bool isDir) {
    std::string name = nameIn;
    while (!name.empty() && name.back() == '/') name.pop_back();
    const std::size_t slash = name.find_last_of('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.empty()) return;
    // Being deleted (or inside / around what is): the download would fail halfway.
    if (rdActive_.load() && !rdUri_.empty() && (pathUnder(uri, rdUri_) || pathUnder(rdUri_, uri))) {
        status_ = "Download not started: it is being deleted";
        return;
    }

    for (const auto& j : dlJobs_) {
        if (j.uri == uri && (j.state == 0 || j.state == 4)) {
            status_ = "Already downloading or in queue: " + name;
            return;
        }
    }

    // Where it goes, and whether it is a vault download, is decided here once and stays with the job.
    std::string targetPath;
    bool intoVault = false;
    if (const int bad = destinationFor(uri, name, targetPath, intoVault); bad != 0) {
        status_ = destStatus(bad);
        return;
    }
    const std::string destDir = fs::path(targetPath).parent_path().string();

    if (removableMissing(destDir, true)) {  // the chosen folder is on a drive that is not inserted
        DownloadJob j{name, targetPath, uri, 0, 0, 0, isDir};
        failJob(j, "SD card removed");
        j.intoVault = intoVault;
        j.id = ++dlJobSerial_;
        dlJobs_.push_back(j);
        status_ = "Download failed: SD card removed";
        return;
    }
    // A job that finished this frame is resolved in poll(): until then the slot is still taken.
    if (dlActive_.load() || dlDone_.load()) {
        dlQueue_.push_back({uri, name, targetPath, isDir, intoVault});
        DownloadJob j{name, targetPath, uri, 4, 0, 0, isDir};
        j.intoVault = intoVault;
        j.id = ++dlJobSerial_;
        dlJobs_.push_back(j);
        status_ = "Added to download queue: " + name;
        PIXELVR_LOG_INFO("Added to download queue: %s",
                         log::shown(intoVault ? "(private)" : VaultManager::forLog(uri, name + " (" + uri + ")")).c_str());
        return;
    }

    dlName_ = name;
    if (isDir) {
        startDownloadFolder(uri, targetPath, intoVault);
    } else {
        startDownloadFile(uri, targetPath, intoVault);
    }
}

void Browser::startDownloadFile(const std::string& uri, const std::string& local, bool intoVault) {
#ifdef PIXELVR_HAVE_SMB
    if (dlThread_.joinable()) dlThread_.join();
    // (Its thread reads this: set while no download thread runs.)
    dlQuiet_.store(intoVault || VaultManager::isPrivatePath(uri) || VaultManager::isPrivatePath(local));
    dlDone_.store(false);
    dlOk_.store(false);
    dlBytes_.store(0);
    dlTotal_.store(0);
    dlLocalPath_.clear();
    dlSpeed_ = 0.0;
    speedBytes_ = 0;
    speedTime_ = {};
    dlStopped_.store(false);
    dlCardGone_.store(false);
    dlLoginFailed_.store(false);
    dlBadName_.store(false);
    dlPid_.store(-1);
    dlBaseBytes_.store(0);
    pausedByBrowse_ = false;
    {
        std::lock_guard<std::mutex> lk(dlCurMutex_);
        dlCurFile_.clear();
    }
    dlPaused_.store(false);
    dlAbort_.store(false);
    dlKeepFinished_.store(false);
    dlSkippedBytes_.store(0);
    skippedSeen_ = 0;
    // (A single file has no file rows: clear any folder list a previous download left.)
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        dlFiles_.clear();
        dlListing_ = false;
        dlListFailed_ = false;
    }
    dlFilesSerial_.fetch_add(1);
    dlFilesShownSerial_ = 0;
    dlCurIndex_.store(-1);
    dlCurCmd_.store(0);
    dlCurCmdFile_.store(-1);
    dlStopMode_.store(0);
    dlVaultSettled_.store(false);
    dlRunFilesDone_.store(0);
    dlWritten_.clear();
    dlMadeDirs_.clear();
    dlActive_.store(true);
    status_ = "Downloading " + dlName_ + " ...";
    PIXELVR_LOG_INFO("Download file: %s", log::shown(dlQuiet_.load() ? "(private)" : uri + " -> " + local).c_str());

    int existingIdx = -1;
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].uri == uri && (dlJobs_[i].state == 4 || dlJobs_[i].state == 0)) {
            existingIdx = static_cast<int>(i);
            dlJobs_[i].state = 0;
            dlJobs_[i].name = dlName_;
            dlJobs_[i].localPath = local;
            dlJobs_[i].intoVault = intoVault;
            break;
        }
    }
    if (existingIdx >= 0) {
        dlActiveJob_ = existingIdx;
    } else {
        DownloadJob nj{dlName_, local, uri, 0, 0, 0, false};
        nj.intoVault = intoVault;
        nj.id = ++dlJobSerial_;
        dlJobs_.push_back(nj);
        dlActiveJob_ = static_cast<int>(dlJobs_.size()) - 1;
        if (dlJobs_.size() > 16) {
            for (auto it = dlJobs_.begin(); it != dlJobs_.end(); ++it) {
                if (it->state != 0 && it->state != 4) {
                    dlJobs_.erase(it);
                    break;
                }
            }
            for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
                if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
            }
        }
    }
    const std::string name = dlName_;
    // Every download writes <name>.part and renames it when complete: a file under its real name is
    // always a whole one (poll() measures progress from the .part file).
    dlLocalPath_ = local + ".part";
    if (dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size())) {
        dlJobs_[static_cast<std::size_t>(dlActiveJob_)].wrote = !(isRemoteFsPath(uri) || isHttpUrl(uri));
    }
    if (isRemoteFsPath(uri) || isHttpUrl(uri)) {
        dlThread_ = std::thread([this, uri, local, name]() { downloadRemoteFile(uri, local, name); });
        return;
    }
    // Copy with a curl child process: it opens its own SMB connection, so the
    // browser's libsmbclient is never blocked and browsing keeps working.
    dlThread_ = std::thread([this, uri, local, name]() {
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(local).parent_path(), ec);
        const std::string part = local + ".part";

        struct stat st{};
        long long total = 0;
        // The share wants a login (not saved, or refused before): stop before smbclient sends one.
        SmbCredentialsManager& creds = SmbCredentialsManager::instance();
        bool loginFailed = creds.loginBlocked(uri);
        if (!loginFailed) {
            std::lock_guard<std::mutex> smb(smbGlobalLock());
            // Initialise libsmbclient here too: this download can be the first SMB use in the process
            // (an uninitialised libsmbclient crashes inside smbc_stat).
            if (!ensure_smb()) {
                PIXELVR_LOG_WARN("Download: SMB unavailable");
                dlOk_.store(false);
                dlDone_.store(true);
                dlActive_.store(false);
                return;
            }
            errno = 0;
            if (smbc_stat(smbUrl(uri).c_str(), &st) == 0) {
                total = static_cast<long long>(st.st_size);
                creds.noteLoginWorked(uri);
            } else if (SmbCredentialsManager::isLoginErrno(errno)) {
                // (False: the login works in the share, this file may not be read; smbclient below
                // then fails on it like on any other unreadable file.)
                loginFailed = creds.noteLoginRefused(uri);
            }
        }
        if (loginFailed) {
            PIXELVR_LOG_WARN("Download: %s needs a login", log::shown(dlPrivate(uri) ? "(private)" : name).c_str());
            dlLoginFailed_.store(true);
            dlDone_.store(true);
            dlActive_.store(false);
            return;
        }
        dlTotal_.store(total);
        PIXELVR_LOG_INFO("Download: %s size=%lld bytes", log::shown(dlPrivate(uri) ? "(private)" : name).c_str(), total);

        // Reuse a previous complete download instead of fetching again.
        std::error_code lec;
        if (total > 0 && std::filesystem::exists(local, lec) &&
            static_cast<long long>(std::filesystem::file_size(local, lec)) == total) {
            dlBaseBytes_.store(total);
            dlBytes_.store(total);
            dlOk_.store(true);
            dlDone_.store(true);
            dlActive_.store(false);
            return;
        }
        if (dlAbort_.load()) {  // stopped (or the player quits) before smbclient started
            dlDone_.store(true);
            dlActive_.store(false);
            return;
        }

        std::filesystem::remove(part, lec);  // (an old partial one: smbclient starts from the beginning anyway)
        const int pid = spawnCurl(uri, part, dlPrivate(uri));
        dlPid_.store(pid);
        if (pid <= 0) {
            if (pid == -2) dlBadName_.store(true);
            else PIXELVR_LOG_WARN("Download: smbclient could not be started");
            dlDone_.store(true);
            dlActive_.store(false);
            return;
        }
        // A stop that came while it was being started saw no pid yet: it is killed here instead.
        if (dlAbort_.load()) kill(pid, SIGKILL);
        const int status = filecopy::waitForWriter(pid, part, [this] { return dlPaused_.load(); });
        dlPid_.store(-1);
        bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && !dlStopped_.load();
        long long got = -1;
        if (ok) {
            // smbclient's exit status alone does not prove the file is whole: the size must match
            // the server's (asked again once: the file may have grown since the first look).
            std::error_code zec;
            const auto sz = std::filesystem::file_size(part, zec);
            got = zec ? -1 : static_cast<long long>(sz);
            // (A name with ';' goes to smbclient on stdin, where a failed transfer still exits 0: its size
            // must be known and match, also when the first look at the server found none.)
            const bool strict = uri.find(';') != std::string::npos || part.find(';') != std::string::npos;
            if (got >= 0 && (total > 0 ? got != total : strict)) {
                struct stat again{};
                std::lock_guard<std::mutex> smb(smbGlobalLock());
                if (smbc_stat(smbUrl(uri).c_str(), &again) == 0 && static_cast<long long>(again.st_size) == got) {
                    total = got;
                    dlTotal_.store(total);
                }
            }
            if (got < 0 || (total > 0 && got != total) || (total <= 0 && strict && got > 0)) {
                PIXELVR_LOG_WARN("Download %s: incomplete (%lld of %lld bytes)", log::shown(dlPrivate(uri) ? "(private)" : name).c_str(),
                                 got, total);
                ok = false;
            }
        }
        if (ok) {  // on disk before "Downloaded" (an SD card pulled right after keeps the file)
            filecopy::syncFile(part);
            // (poll() reads the base once the .part is renamed away: the job keeps its full size.)
            dlBaseBytes_.store(got);
            dlBytes_.store(got);
            std::error_code rec;
            std::filesystem::rename(part, local, rec);
            ok = !rec;
            if (ok) filecopy::syncDir(std::filesystem::path(local).parent_path().string());
        }
        if (!ok) {
            std::error_code rec;
            std::filesystem::remove(part, rec);  // no partial file left behind
        }
        dlOk_.store(ok);
        dlDone_.store(true);
        dlActive_.store(false);
        PIXELVR_LOG_INFO("Download %s: ok=%d (smbclient exit %d)", log::shown(dlPrivate(uri) ? "(private)" : name + " -> " + local).c_str(),
                         ok ? 1 : 0, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    });
#else
    (void)uri;
    (void)local;
    (void)intoVault;
    status_ = "SMB support not built";
#endif
}

// Spawns a child that copies `uri` (smb://) to `local`; returns its pid. Uses
// Samba's own smbclient (same stack as our libsmbclient) so guest access matches.
// NOTE: posix_spawn (not fork) — forking a multithreaded process can deadlock.
// `quiet`: a private download (nothing about it in the log).
// `resume`: reget instead of get (appends to `local`; the caller checked size and mtime first).
int Browser::spawnCurl(const std::string& uri, const std::string& local, bool quiet, bool resume) {
    std::string rest = uri;
    if (rest.rfind("smb://", 0) == 0) rest = rest.substr(6);
    const std::size_t s1 = rest.find('/');
    const std::size_t s2 =
        (s1 == std::string::npos) ? std::string::npos : rest.find('/', s1 + 1);
    if (s2 == std::string::npos) return -1;
    const std::string host = rest.substr(0, s1);
    const std::string share = rest.substr(s1 + 1, s2 - s1 - 1);
    const std::string service = "//" + rest.substr(0, s2);
    const std::string remote = rest.substr(s2 + 1);
    std::string cmd = resume ? "reget \"" : "get \"";
    cmd += remote;
    cmd += "\" \"";
    cmd += local;
    cmd += "\"";
    // smbclient reads one command per line (stdin) and runs a line starting with '!' in a local shell:
    // a name with a line break must never reach it (a hostile server can list any name).
    if (cmd.find_first_of("\n\r") != std::string::npos || cmd.find('\0') != std::string::npos) {
        PIXELVR_LOG_WARN("DL: a file name with a line break is not downloaded");
        return -2;
    }
    // smbclient has no escape for a '"' inside a quoted argument: one in the remote name (which the server
    // chooses) or in the local one ends the argument there and shifts the rest, so the file would be
    // written to a local name taken from the server's ("x\" \"name" saves x as ./name). Never passed on.
    if (remote.find('"') != std::string::npos || local.find('"') != std::string::npos) {
        PIXELVR_LOG_WARN("DL: a file name with a double quote is not downloaded over SMB");
        return -2;
    }

    // The login goes to smbclient as an auth file read from a pipe (/dev/fd/3 in the child): the
    // password never lands on the disk (a password kept for this session only, too).
    std::string authText = SmbCredentialsManager::instance().authFileText(host, share);
    int authPipe[2] = {-1, -1};
    if (!authText.empty()) {
        bool sent = pipe2(authPipe, O_CLOEXEC) == 0;
        // (A few lines: they fit the pipe's buffer, so this write never waits for the reader.)
        if (sent) sent = ::write(authPipe[1], authText.data(), authText.size()) == static_cast<ssize_t>(authText.size());
        std::fill(authText.begin(), authText.end(), '\0');
        if (authPipe[1] >= 0) ::close(authPipe[1]);
        if (!sent) {
            if (authPipe[0] >= 0) ::close(authPipe[0]);
            PIXELVR_LOG_WARN("DL: could not hand the login to smbclient");
            return -1;
        }
    }
    const std::string authFile = authPipe[0] >= 0 ? "/dev/fd/3" : "";
    // (The share and the remote file name only in detailed logs; a private one never.)
    if (quiet || SmbCredentialsManager::isVaultShareUri(uri) || !log::detailed()) {
        PIXELVR_LOG_INFO("DL spawn: smbclient");
    } else {
        PIXELVR_LOG_INFO("DL spawn: smbclient %s %s -c '%s'", service.c_str(),
                         authFile.empty() ? "-N" : ("-A " + authFile).c_str(), cmd.c_str());
    }

    // smbclient -c splits its command at every ';', also inside quotes: a name with a ';' ("a;b.mp4")
    // was looked for as "a" (not found). Such a command goes in on stdin instead (a pipe, closed after
    // the write, so smbclient ends when it has run it); every other one stays on the command line.
    const bool viaStdin = cmd.find(';') != std::string::npos;
    // smbclient reads a non-terminal stdin in pieces of BUFSIZ bytes, so a line of 1024 bytes or more may
    // be split into two commands (the second one is the tail of a name the server chose); and a '!'
    // anywhere in a stdin command is refused as well, whatever smbclient makes of it.
    if (viaStdin && (cmd.size() + 1 >= 1024 || cmd.find('!') != std::string::npos)) {
        PIXELVR_LOG_WARN("DL: a file name with ';' that is too long or holds '!' is not downloaded over SMB");
        return -2;
    }
    int inPipe[2] = {-1, -1};
    if (viaStdin) {
        const std::string line = cmd + "\n";
        bool sent = pipe2(inPipe, O_CLOEXEC) == 0;
        // (A path and a name: far less than the pipe's buffer, so this write never waits for the reader.)
        if (sent) sent = ::write(inPipe[1], line.data(), line.size()) == static_cast<ssize_t>(line.size());
        if (inPipe[1] >= 0) ::close(inPipe[1]);
        if (!sent) {
            if (inPipe[0] >= 0) ::close(inPipe[0]);
            if (authPipe[0] >= 0) ::close(authPipe[0]);
            PIXELVR_LOG_WARN("DL: could not hand the command to smbclient");
            return -1;
        }
    }

    char* argv[8] = {nullptr};
    argv[0] = const_cast<char*>("smbclient");
    argv[1] = const_cast<char*>(service.c_str());
    int na = 2;
    if (!authFile.empty()) {
        argv[na++] = const_cast<char*>("-A");
        argv[na++] = const_cast<char*>(authFile.c_str());
    } else {
        argv[na++] = const_cast<char*>("-N");
    }
    if (!viaStdin) {
        argv[na++] = const_cast<char*>("-c");
        argv[na++] = const_cast<char*>(cmd.c_str());
    }
    argv[na] = nullptr;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    // Take stdin from /dev/null so smbclient can never block on an auth prompt (or from the command pipe).
    if (viaStdin) posix_spawn_file_actions_adddup2(&fa, inPipe[0], 0);
    else posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    // Its own output names the file and the share ("getting file \...") and would go straight into
    // the player's log, past the log filter: never kept (nothing is read from it).
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    if (authPipe[0] >= 0) posix_spawn_file_actions_adddup2(&fa, authPipe[0], 3);  // (dup2 clears close-on-exec)
    // Nothing else of ours goes along: an inherited hardware decoder keeps its session alive in the
    // driver for the whole download (every new 8K video is then refused).
    spawnutil::closeFrom(&fa, authPipe[0] >= 0 ? 4 : 3);
    pid_t pid = -1;
    const int rc = posix_spawn(&pid, "/usr/bin/smbclient", &fa, nullptr, argv,
                               environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc == 0) ::setpriority(PRIO_PROCESS, static_cast<id_t>(pid), 10);  // the picture comes first
    if (authPipe[0] >= 0) ::close(authPipe[0]);  // (the child has its own copy)
    if (inPipe[0] >= 0) ::close(inPipe[0]);
    if (rc != 0) {
        PIXELVR_LOG_WARN("DL: posix_spawn failed rc=%d", rc);
        return -1;
    }
    return static_cast<int>(pid);
}

void Browser::startDownloadFolder(const std::string& uri,
                                  const std::string& destDir, bool intoVault) {
#ifdef PIXELVR_HAVE_SMB
    if (dlThread_.joinable()) dlThread_.join();
    // (Its thread reads this: set while no download thread runs.)
    dlQuiet_.store(intoVault || VaultManager::isPrivatePath(uri) || VaultManager::isPrivatePath(destDir));
    dlIntoVault_.store(intoVault);
    dlDone_.store(false);
    dlOk_.store(false);
    dlBytes_.store(0);
    dlBaseBytes_.store(0);  // the previous folder's finished files must not count
    dlTotal_.store(0);
    {
        std::lock_guard<std::mutex> lk(dlCurMutex_);
        dlCurFile_.clear();
    }
    dlLocalPath_ = destDir;
    dlSpeed_ = 0.0;
    speedBytes_ = 0;
    speedTime_ = {};
    dlActive_.store(true);
    status_ = "Downloading folder " + dlName_ + " ...";
    PIXELVR_LOG_INFO("Download folder: %s", log::shown(dlQuiet_.load() ? "(private)" : uri + " -> " + destDir).c_str());
    {
        std::error_code xec;
        dlDestExisted_.store(std::filesystem::exists(destDir, xec));
    }
    dlStopped_.store(false);
    dlCardGone_.store(false);
    dlLoginFailed_.store(false);
    dlBadName_.store(false);
    dlPaused_.store(false);
    dlAbort_.store(false);
    dlKeepFinished_.store(false);
    dlSkippedBytes_.store(0);
    skippedSeen_ = 0;
    // The file list and the per-file controls start empty (the thread fills the list as it walks).
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        dlFiles_.clear();
        dlListing_ = false;
        dlListFailed_ = false;
    }
    dlFilesSerial_.fetch_add(1);
    dlFilesShownSerial_ = 0;
    dlCurIndex_.store(-1);
    dlCurCmd_.store(0);
    dlCurCmdFile_.store(-1);
    dlStopMode_.store(0);
    dlVaultSettled_.store(false);
    dlRunFilesDone_.store(0);
    dlWritten_.clear();
    dlMadeDirs_.clear();
    int existingIdx = -1;
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].uri == uri && (dlJobs_[i].state == 4 || dlJobs_[i].state == 0)) {
            existingIdx = static_cast<int>(i);
            dlJobs_[i].state = 0;
            dlJobs_[i].name = dlName_;
            dlJobs_[i].localPath = destDir;
            dlJobs_[i].intoVault = intoVault;
            break;
        }
    }
    if (existingIdx >= 0) {
        dlActiveJob_ = existingIdx;
    } else {
        DownloadJob nj{dlName_, destDir, uri, 0, 0, 0, true};
        nj.intoVault = intoVault;
        nj.id = ++dlJobSerial_;
        dlJobs_.push_back(nj);
        dlActiveJob_ = static_cast<int>(dlJobs_.size()) - 1;
        if (dlJobs_.size() > 16) {
            for (auto it = dlJobs_.begin(); it != dlJobs_.end(); ++it) {
                if (it->state != 0 && it->state != 4) {
                    dlJobs_.erase(it);
                    break;
                }
            }
            for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
                if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
            }
        }
    }
    if (dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size())) {
        DownloadJob& j = dlJobs_[static_cast<std::size_t>(dlActiveJob_)];
        j.files.clear();
        j.listing = false;
        j.listFailed = false;
        j.filesDone = j.filesStopped = j.filesTotal = 0;
        j.written.clear();
        j.madeDirs.clear();
    }
    if (isRemoteFsPath(uri)) {
        dlThread_ = std::thread([this, uri, destDir]() { downloadRemoteFolder(uri, destDir); });
        return;
    }
    dlThread_ = std::thread([this, uri, destDir]() {
        std::error_code ec;
        long long got = 0;
        long long count = 0;
        bool ok = true;
        SmbCredentialsManager& creds = SmbCredentialsManager::instance();
        {
            // The thread lists and stats over libsmbclient itself: initialise it here, not left to an
            // earlier browse (a download can be the first SMB use in the process, and an
            // uninitialised libsmbclient crashes inside smbc_opendir).
            std::lock_guard<std::mutex> smb(smbGlobalLock());
            if (!ensure_smb()) {
                PIXELVR_LOG_WARN("Download folder: SMB unavailable");
                dlOk_.store(false);
                dlDone_.store(true);
                dlActive_.store(false);
                return;
            }
        }
        if (creds.loginBlocked(uri)) {  // stop before any login is sent (not saved, or refused before)
            PIXELVR_LOG_WARN("Download folder: the share needs a login");
            dlLoginFailed_.store(true);
            dlDone_.store(true);
            dlActive_.store(false);
            return;
        }
        // Helpers over the shared file list (the frame thread reads its own copy in poll()).
        auto setFileState = [&](int idx, int state, bool existed = false) {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            if (idx < 0 || idx >= static_cast<int>(dlFiles_.size())) return;
            DownloadFile& f = dlFiles_[static_cast<std::size_t>(idx)];
            f.state = state;
            if (existed) f.existed = true;
            dlFilesSerial_.fetch_add(1);
        };
        auto fileState = [&](int idx) {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            return (idx >= 0 && idx < static_cast<int>(dlFiles_.size())) ? dlFiles_[static_cast<std::size_t>(idx)].state : -1;
        };
        // Pre-walk the tree to total the size, so % progress and ETA can be shown, and to record the
        // file list the Downloads rows show (path inside the folder, size, mtime for a safe resume).
        // Each file's size is kept: a copy only counts when it is that long.
        long long total = 0;
        std::unordered_map<std::string, long long> sizes;
        std::vector<std::string> walkDirs;  // every folder the walk saw (empty ones come too)
        int rootErr = 0;  // errno when the folder itself could not be listed (0 = it could)
        bool walkOk = true;  // false when any folder could not be listed: copy as before, without rows
        {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            dlListing_ = true;
            dlFilesSerial_.fetch_add(1);
        }
        std::function<void(const std::string&, const std::string&)> walk =
            [&](const std::string& src, const std::string& rel) {
                if (dlAbort_.load()) return;  // stopped (or the player quits) meanwhile
                int d = -1;
                {
                    std::lock_guard<std::mutex> smb(smbGlobalLock());
                    errno = 0;
                    d = smbc_opendir(smbUrl(src).c_str());
                    if (d < 0 && rel.empty()) rootErr = errno ? errno : EIO;
                }
                if (d < 0) {
                    walkOk = false;
                    return;
                }
                if (rel.empty()) creds.noteLoginWorked(uri);
                for (;;) {
                    if (dlAbort_.load()) break;  // stopped / quitting: no more stats (closedir still runs)
                    std::string nm;
                    int typ = 0;
                    {
                        std::lock_guard<std::mutex> smb(smbGlobalLock());
                        struct smbc_dirent* de = smbc_readdir(d);
                        if (de == nullptr) break;
                        nm = de->name;
                        typ = de->smbc_type;
                    }
                    if (nm.empty() || nm == "." || nm == "..") continue;
                    std::string s = src;
                    if (!s.empty() && s.back() != '/') s += '/';
                    s += nm;
                    const std::string r = rel.empty() ? nm : rel + "/" + nm;
                    if (typ == SMBC_DIR) {
                        walkDirs.push_back(r);
                        walk(s, r);
                    } else {
                        struct stat st{};
                        bool known = false;
                        {
                            std::lock_guard<std::mutex> smb(smbGlobalLock());
                            known = smbc_stat(smbUrl(s).c_str(), &st) == 0;
                        }
                        total += static_cast<long long>(st.st_size);
                        if (known) sizes[s] = static_cast<long long>(st.st_size);
                        std::lock_guard<std::mutex> lk(dlFilesMutex_);
                        DownloadFile f;
                        f.rel = r;
                        const std::size_t slash = r.find_last_of('/');
                        f.name = slash == std::string::npos ? r : r.substr(slash + 1);
                        f.size = known ? static_cast<long long>(st.st_size) : 0;
                        f.mtime = known ? static_cast<long long>(st.st_mtime) : 0;
                        dlFiles_.push_back(std::move(f));
                        dlFilesSerial_.fetch_add(1);
                    }
                }
                {
                    std::lock_guard<std::mutex> smb(smbGlobalLock());
                    smbc_closedir(d);
                }
            };
        walk(uri, "");
        {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            dlListing_ = false;
            dlListFailed_ = !walkOk;
            dlFilesSerial_.fetch_add(1);
        }
        if (rootErr != 0 && SmbCredentialsManager::isLoginErrno(rootErr)) {
            // The folder refused access: no second try below. A refused login is remembered (and
            // shown as "needs a login"); else this login may not open the folder.
            const bool login = creds.noteLoginRefused(uri);
            PIXELVR_LOG_WARN("Download folder: %s", login ? "the share refused the login" : "no permission");
            dlLoginFailed_.store(login);
            dlOk_.store(false);
            dlDone_.store(true);
            dlActive_.store(false);
            return;
        }
        dlTotal_.store(total);
        const bool listed = walkOk && !dlAbort_.load();
        // What a stop does with what this run wrote (stopDownload's mode; the shutdown keeps the
        // finished files through dlKeepFinished_ as before).
        auto removeUnfinishedParts = [&]() {
            // The half-loaded files always go: every .part this run wrote, whatever its row's state
            // says now (a resumed file waits with its part still on disk). A part an earlier run left
            // is not this download's to remove.
            // (Removed without the lock: gigabytes take a second or more, and the frames ask for this
            // list meanwhile. Only this thread adds files or writes parts.)
            std::vector<std::string> parts;
            {
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                for (const DownloadFile& f : dlFiles_) {
                    if (f.wrotePart) parts.push_back(destDir + "/" + f.rel + ".part");
                }
            }
            for (const std::string& p : parts) {
                std::error_code rec;
                std::filesystem::remove(p, rec);
            }
        };
        auto removeEmptyMadeDirs = [&]() {
            // Deepest first; remove() refuses while something is still in it.
            std::vector<std::string> dirs = dlMadeDirs_;
            std::sort(dirs.begin(), dirs.end(),
                      [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
            for (const std::string& d : dirs) {
                std::error_code rec;
                std::filesystem::remove(d, rec);
            }
        };
        auto finishAborted = [&]() {
            const int mode = dlStopMode_.load();
            const bool keep = dlKeepFinished_.load() || mode == 1;
            if (!dlCardGone_.load()) {
                if (mode == 2) {
                    // Delete Files: exactly what this run wrote (never a file that was there before),
                    // its half-loaded parts, and the empty folders it made.
                    for (const std::string& p : dlWritten_) {
                        std::error_code rec;
                        std::filesystem::remove(p, rec);
                    }
                    removeUnfinishedParts();
                    removeEmptyMadeDirs();
                } else {
                    removeUnfinishedParts();  // the half-loaded files always go
                    if (!dlDestExisted_.load()) {
                        dropPartialFolder(destDir, keep);  // a new folder: all of it is this run's
                    } else if (keep) {
                        removeEmptyMadeDirs();
                    }
                    // (mode 0 into a folder that was there: the finished files stay, as before)
                }
                // Into the vault: whatever whole files remain go into it encrypted (the background
                // pass), never left as plain copies in its download folder.
                if (dlIntoVault_.load()) {
                    std::error_code vec;
                    if (std::filesystem::exists(destDir, vec)) {
                        VaultManager::instance().settleDownload(destDir);
                        dlVaultSettled_.store(true);  // (poll() marks the job: its files went in)
                    }
                }
            }
            dlStopped_.store(true);
            dlOk_.store(false);
            dlDone_.store(true);
            dlActive_.store(false);
            PIXELVR_LOG_INFO("Download folder stopped: %s", log::shown(dlPrivate(uri) ? "(private)" : destDir).c_str());
        };

        if (listed) {
            // Copy from the recorded list, file by file: each file can be paused, resumed and stopped
            // on its own from its row. A resume continues where the .part ends when the source is
            // unchanged (same size and mtime as the listing), else from the start.
            std::vector<std::string> madeDirs;
            auto ensureDir = [&](const std::string& dir) {
                std::error_code xec;
                if (std::filesystem::exists(dir, xec)) return;
                // Every level create_directories makes is recorded, not just the deepest one (a
                // Delete removes the empty folders this run made, all of them).
                std::vector<std::string> missing;
                for (std::filesystem::path p(dir); !p.empty(); p = p.parent_path()) {
                    std::error_code e2;
                    const bool ex = std::filesystem::exists(p, e2);
                    if (e2 || ex) break;
                    missing.push_back(p.string());
                }
                std::filesystem::create_directories(dir, xec);
                if (!xec) madeDirs.insert(madeDirs.end(), missing.begin(), missing.end());
            };
            ensureDir(destDir);
            for (const std::string& d : walkDirs) {
                ensureDir(destDir + "/" + d);  // a folder on the server comes too, even an empty one
            }
            auto fileWaits = [&] {
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                return nextWaitingFile(dlFiles_) >= 0;
            };
            bool aborted = false;
            for (;;) {
                // One file after the other, chosen anew each time: a file resumed on its row comes
                // right after the running one, not in another pass at the very end. Every turn leaves
                // its file done, failed, paused or stopped (or ends the run).
                while (ok) {
                    if (dlAbort_.load()) {
                        aborted = true;
                        break;
                    }
                    if (!fileWaits()) break;
                    while (!dlAbort_.load() && dlPaused_.load()) {  // the whole folder paused, as before
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    if (dlAbort_.load()) {
                        aborted = true;
                        break;
                    }
                    DownloadFile f;
                    int i = -1;
                    {
                        std::lock_guard<std::mutex> lk(dlFilesMutex_);
                        i = nextWaitingFile(dlFiles_);
                        if (i < 0) break;  // paused / stopped meanwhile
                        f = dlFiles_[static_cast<std::size_t>(i)];
                        dlFiles_[static_cast<std::size_t>(i)].state = kFileActive;  // (the rows see it)
                        dlFiles_[static_cast<std::size_t>(i)].resumeTurn = 0;
                        f.state = kFileActive;
                        dlCurIndex_.store(i);
                        dlCurCmd_.store(0);
                        dlCurCmdFile_.store(-1);
                        dlFilesSerial_.fetch_add(1);
                    }
                    std::string src = uri;
                    if (!src.empty() && src.back() != '/') src += '/';
                    src += f.rel;
                    const std::string dst = destDir + "/" + f.rel;
                    ensureDir(std::filesystem::path(dst).parent_path().string());
                    // Already there and whole (this folder was downloaded in part before): not fetched again.
                    const auto known = sizes.find(src);
                    std::error_code hec;
                    if (known != sizes.end() && std::filesystem::is_regular_file(dst, hec) &&
                        static_cast<long long>(std::filesystem::file_size(dst, hec)) == known->second && !hec) {
                        setFileState(i, kFileDone, true);
                        got += known->second;
                        dlSkippedBytes_.fetch_add(known->second);  // (before the total: not download speed)
                        dlBaseBytes_.store(got);
                        dlBytes_.store(got);
                        dlFilesDone_.fetch_add(1);
                        dlRunFilesDone_.fetch_add(1);
                        ++count;
                        dlCurIndex_.store(-1);
                        continue;
                    }
                    // Written as <name>.part and renamed once it is whole (its size is the server's).
                    const std::string part = dst + ".part";
                    long long partSize = 0;
                    {
                        std::error_code pec;
                        const auto psz = std::filesystem::file_size(part, pec);
                        if (!pec) partSize = static_cast<long long>(psz);
                    }
                    // A resume continues where the .part ends only when THIS run wrote that part (a
                    // part an earlier run left may hold another file's bytes) and the source has not
                    // changed since the listing.
                    bool resume = false;
                    if (f.wrotePart && partSize > 0 && known != sizes.end() && partSize < known->second && f.mtime != 0) {
                        struct stat st2 {};
                        std::lock_guard<std::mutex> smb(smbGlobalLock());
                        resume = smbc_stat(smbUrl(src).c_str(), &st2) == 0 &&
                                 static_cast<long long>(st2.st_size) == known->second &&
                                 static_cast<long long>(st2.st_mtime) == f.mtime;
                    }
                    if (!resume) {
                        std::error_code rec;
                        std::filesystem::remove(part, rec);  // (an old partial one: from the beginning)
                    }
                    const bool existedBefore = std::filesystem::exists(dst, hec);
                    {
                        std::lock_guard<std::mutex> lk(dlCurMutex_);
                        dlCurFile_ = part;  // for live progress in poll()
                    }
                    // Each file is copied by its own smbclient child (own SMB connection).
                    const int pid = spawnCurl(src, part, dlPrivate(uri), resume);
                    if (pid <= 0) {
                        if (pid == -2) dlBadName_.store(true);
                        setFileState(i, kFileFailed);
                        ok = false;
                        break;
                    }
                    {
                        // From here on the .part is this run's: a resume may continue it, a stop removes it.
                        std::lock_guard<std::mutex> lk(dlFilesMutex_);
                        dlFiles_[static_cast<std::size_t>(i)].wrotePart = true;
                    }
                    dlPid_.store(pid);
                    if (dlAbort_.load()) kill(pid, SIGKILL);  // a stop that saw no pid yet
                    const int status = filecopy::waitForWriter(pid, part, [this] { return dlPaused_.load(); },
                                                               [this, i] {
                                                                   return dlCurCmd_.load() != 0 && dlCurCmdFile_.load() == i;
                                                               });
                    dlPid_.store(-1);
                    {
                        std::lock_guard<std::mutex> lk(dlCurMutex_);
                        dlCurFile_.clear();
                    }
                    const int cmd = dlCurCmd_.exchange(0);
                    dlCurCmdFile_.store(-1);
                    dlCurIndex_.store(-1);
                    const bool exited = WIFEXITED(status) && WEXITSTATUS(status) == 0;
                    std::error_code pec;
                    const auto partSz = std::filesystem::file_size(part, pec);
                    const long long have = pec ? -1 : static_cast<long long>(partSz);
                    const auto want = sizes.find(src);
                    // (A name with ';' goes to smbclient on stdin, where a failed transfer still exits 0: its size
                    // must be known and match.)
                    const bool strict = src.find(';') != std::string::npos || part.find(';') != std::string::npos;
                    bool whole = have >= 0 && (want == sizes.end() ? !strict : want->second == have);
                    if (exited && !whole && have >= 0) {  // asked again once: the file may have grown since the walk
                        struct stat again {};
                        std::lock_guard<std::mutex> smb(smbGlobalLock());
                        whole = smbc_stat(smbUrl(src).c_str(), &again) == 0 && static_cast<long long>(again.st_size) == have;
                    }
                    if (dlAbort_.load()) {
                        aborted = true;
                        break;  // (its part goes in the unwind)
                    }
                    // smbclient's reget can exit with an error closing the remote file although the
                    // resumed transfer is complete (seen with Samba 4.23, the data verified whole):
                    // a resume counts when the part reached the listed size, whatever the exit status.
                    if (whole && (exited || resume)) {
                        filecopy::syncFile(part);
                        std::error_code mec;
                        std::filesystem::rename(part, dst, mec);
                        if (mec) {
                            std::error_code rec;
                            std::filesystem::remove(part, rec);
                            setFileState(i, kFileFailed);
                            ok = false;
                            break;
                        }
                        filecopy::syncDir(std::filesystem::path(dst).parent_path().string());
                        if (!existedBefore) dlWritten_.push_back(dst);  // (Delete Files removes only these)
                        setFileState(i, kFileDone);
                        got += have;
                        dlBaseBytes_.store(got);
                        dlBytes_.store(got);
                        dlFilesDone_.fetch_add(1);
                        dlRunFilesDone_.fetch_add(1);
                        ++count;
                        continue;
                    }
                    if (cmd == 1) {  // paused on its own row: the .part stays, the next file starts
                        setFileState(i, kFilePaused);
                        continue;
                    }
                    if (cmd == 3) {  // stopped on its own row: only its unfinished part goes
                        std::error_code rec;
                        std::filesystem::remove(part, rec);
                        setFileState(i, kFileStopped);
                        continue;
                    }
                    // A plain failure, as before: the folder fails.
                    if (exited && !whole) PIXELVR_LOG_WARN("Download folder: a file came out incomplete (%lld bytes)", have);
                    // Report partial bytes too, so progress is not lost on failure.
                    if (have > 0) got += have;
                    dlBaseBytes_.store(got);
                    std::error_code rec;
                    std::filesystem::remove(part, rec);  // no partial file left behind
                    setFileState(i, kFileFailed);
                    ok = false;
                    break;
                }
                if (aborted || !ok) break;
                // Another pass only when a file waits (a resumed one). When only paused files are left
                // the folder is paused, not done: the thread waits for a resume (or a stop).
                bool waiting = false, paused = false;
                {
                    std::lock_guard<std::mutex> lk(dlFilesMutex_);
                    for (const DownloadFile& f : dlFiles_) {
                        waiting = waiting || f.state == kFileWaiting;
                        paused = paused || f.state == kFilePaused;
                    }
                }
                if (waiting) continue;
                if (!paused) break;
                for (;;) {
                    if (dlAbort_.load()) {
                        aborted = true;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    waiting = false;
                    paused = false;
                    {
                        std::lock_guard<std::mutex> lk(dlFilesMutex_);
                        for (const DownloadFile& f : dlFiles_) {
                            waiting = waiting || f.state == kFileWaiting;
                            paused = paused || f.state == kFilePaused;
                        }
                    }
                    if (waiting || !paused) break;
                }
                if (aborted) break;
                bool again = false;
                {
                    std::lock_guard<std::mutex> lk(dlFilesMutex_);
                    for (const DownloadFile& f : dlFiles_) again = again || f.state == kFileWaiting;
                }
                if (!again) break;
            }
            dlMadeDirs_ = std::move(madeDirs);
        } else {
            // The listing failed: download as before (a depth-first walk), marking the rows that are
            // known as the walk passes them. No per-file controls in this mode.
            std::unordered_map<std::string, int> rowOf;
            {
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                for (int i = 0; i < static_cast<int>(dlFiles_.size()); ++i) rowOf[dlFiles_[static_cast<std::size_t>(i)].rel] = i;
            }
            auto relOf = [&](const std::string& src) {
                std::string r = src;
                if (r.compare(0, uri.size(), uri) == 0) r = r.substr(uri.size());
                while (!r.empty() && r.front() == '/') r.erase(r.begin());
                return r;
            };
            auto markRow = [&](const std::string& src, int state, bool existed = false) {
                const auto it = rowOf.find(relOf(src));
                if (it != rowOf.end()) setFileState(it->second, state, existed);
            };
            // Depth-first copy of an SMB folder. Recomputes a running byte total so
            // the overlay can show progress as files complete.
            std::function<void(const std::string&, const std::string&)> copyDir;
            auto copyFile = [&](const std::string& src, const std::string& dst) {
                while (!dlAbort_.load() && dlPaused_.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (dlAbort_.load()) {
                    ok = false;
                    return;
                }
                {
                    const auto it = rowOf.find(relOf(src));
                    if (it != rowOf.end()) {
                        const int st = fileState(it->second);
                        // (A file paused while the folder was being read is fetched: its row is gone
                        // with the failed listing, nobody could resume it.)
                        if (st == kFileStopped) return;  // passed over
                        dlCurIndex_.store(it->second);
                        setFileState(it->second, kFileActive);
                    }
                }
                // Already there and whole (this folder was downloaded in part before): not fetched again.
                const auto known = sizes.find(src);
                std::error_code hec;
                if (known != sizes.end() && std::filesystem::is_regular_file(dst, hec) &&
                    static_cast<long long>(std::filesystem::file_size(dst, hec)) == known->second && !hec) {
                    got += known->second;
                    dlSkippedBytes_.fetch_add(known->second);  // (before the total: not download speed)
                    dlBaseBytes_.store(got);
                    dlBytes_.store(got);
                    dlFilesDone_.fetch_add(1);
                    dlRunFilesDone_.fetch_add(1);
                    ++count;
                    markRow(src, kFileDone, true);
                    dlCurIndex_.store(-1);
                    return;
                }
                // Written as <name>.part and renamed once it is whole (its size is the server's).
                const std::string part = dst + ".part";
                const bool existedBefore = std::filesystem::exists(dst, hec);
                {
                    std::lock_guard<std::mutex> lk(dlCurMutex_);
                    dlCurFile_ = part;  // for live progress in poll()
                }
                // Each file is copied by its own smbclient child (own SMB connection).
                std::filesystem::remove(part, hec);  // (an old partial one: smbclient starts from the beginning anyway)
                const int pid = spawnCurl(src, part, dlPrivate(uri));
                if (pid <= 0) {
                    if (pid == -2) dlBadName_.store(true);
                    markRow(src, kFileFailed);
                    ok = false;
                    dlCurIndex_.store(-1);
                    return;
                }
                dlPid_.store(pid);
                if (dlAbort_.load()) kill(pid, SIGKILL);  // a stop that saw no pid yet
                const int status = filecopy::waitForWriter(pid, part, [this] { return dlPaused_.load(); });
                dlPid_.store(-1);
                {
                    std::lock_guard<std::mutex> lk(dlCurMutex_);
                    dlCurFile_.clear();
                }
                dlCurIndex_.store(-1);
                const bool exited = WIFEXITED(status) && WEXITSTATUS(status) == 0;
                std::error_code pec;
                const auto partSize = std::filesystem::file_size(part, pec);
                const long long have = pec ? -1 : static_cast<long long>(partSize);
                const auto want = sizes.find(src);
                // (A name with ';' goes to smbclient on stdin, where a failed transfer still exits 0: its size
                // must be known and match.)
                const bool strict = src.find(';') != std::string::npos || part.find(';') != std::string::npos;
                bool whole = have >= 0 && (want == sizes.end() ? !strict : want->second == have);
                if (exited && !whole && have >= 0) {  // asked again once: the file may have grown since the walk
                    struct stat again {};
                    std::lock_guard<std::mutex> smb(smbGlobalLock());
                    whole = smbc_stat(smbUrl(src).c_str(), &again) == 0 && static_cast<long long>(again.st_size) == have;
                }
                if (!exited || !whole || dlAbort_.load()) {
                    if (exited && !whole) PIXELVR_LOG_WARN("Download folder: a file came out incomplete (%lld bytes)", have);
                    // Report partial bytes too, so progress is not lost on failure.
                    if (have > 0) got += have;
                    dlBaseBytes_.store(got);
                    std::error_code rec;
                    std::filesystem::remove(part, rec);  // no partial file left behind
                    markRow(src, kFileFailed);
                    ok = false;
                    return;
                }
                filecopy::syncFile(part);
                std::error_code mec;
                std::filesystem::rename(part, dst, mec);
                if (mec) {
                    std::error_code rec;
                    std::filesystem::remove(part, rec);
                    markRow(src, kFileFailed);
                    ok = false;
                    return;
                }
                filecopy::syncDir(std::filesystem::path(dst).parent_path().string());
                if (!existedBefore) dlWritten_.push_back(dst);  // (Delete Files removes only these)
                got += have;
                dlBaseBytes_.store(got);
                dlBytes_.store(got);
                dlFilesDone_.fetch_add(1);
                dlRunFilesDone_.fetch_add(1);
                ++count;
                markRow(src, kFileDone);
            };
            copyDir = [&](const std::string& src, const std::string& dst) {
                {
                    std::error_code xec;
                    if (!std::filesystem::exists(dst, xec)) {
                        std::filesystem::create_directories(dst, ec);
                        if (!ec) dlMadeDirs_.push_back(dst);
                    }
                }
                int d = -1;
                int openErr = 0;
                {
                    std::lock_guard<std::mutex> smb(smbGlobalLock());
                    errno = 0;
                    d = smbc_opendir(smbUrl(src).c_str());
                    openErr = d < 0 ? errno : 0;
                }
                if (d < 0) {
                    // (A subfolder the login may not open is a plain failure: the login listed the
                    // folder above, so noteLoginRefused records nothing then.)
                    if (SmbCredentialsManager::isLoginErrno(openErr) && creds.noteLoginRefused(src)) {
                        dlLoginFailed_.store(true);
                    }
                    ok = false;
                    return;
                }
                for (;;) {
                    std::string nm;
                    int typ = 0;
                    {
                        std::lock_guard<std::mutex> smb(smbGlobalLock());
                        struct smbc_dirent* de = smbc_readdir(d);
                        if (de == nullptr) break;
                        nm = de->name;
                        typ = de->smbc_type;
                    }
                    if (nm.empty() || nm == "." || nm == "..") continue;
                    std::string s = src;
                    if (!s.empty() && s.back() != '/') s += '/';
                    s += nm;
                    const std::string t = dst + "/" + nm;
                    if (typ == SMBC_DIR) {
                        copyDir(s, t);
                    } else {
                        copyFile(s, t);
                    }
                    if (!ok) break;
                }
                {
                    std::lock_guard<std::mutex> smb(smbGlobalLock());
                    smbc_closedir(d);
                }
            };
            copyDir(uri, destDir);
        }
        if (dlAbort_.load()) {
            finishAborted();
            return;
        }
        dlOk_.store(ok);
        dlDone_.store(true);
        dlActive_.store(false);
        PIXELVR_LOG_INFO("Download folder done: %lld files, %lld bytes (ok=%d)",
                         count, got, ok ? 1 : 0);
    });
#else
    (void)uri;
    (void)destDir;
    (void)intoVault;
    status_ = "SMB support not built";
#endif
}

// Copies `uri` to `local` (via local.part, renamed when complete). With
// `setTotal` the file's size becomes the download's total (single files).
// `interrupt` (folder downloads): asked between chunks; when it fires the copy stops and the .part
// STAYS (the caller removes it for a stop, keeps it for a pause). `resumeFrom` > 0: the source is
// seeked there and the .part appended to (the caller checked the source has not changed).
bool Browser::copyRemoteFile(const std::string& uri, const std::string& localIn, bool setTotal, std::string* usedLocal,
                             const std::function<bool()>& interrupt, long long resumeFrom) {
    std::string err;
    auto src = remoteOpen(uri, err);
    if (!src) {
        // (The reason may name the file: neither for a private download.)
        if (dlPrivate(uri)) {
            PIXELVR_LOG_WARN("Download: cannot open (private)");
        } else {
            PIXELVR_LOG_WARN("Download: cannot open %s: %s", log::shown(uri).c_str(), err.c_str());
        }
        if (isRemoteLoginError(err)) dlLoginFailed_.store(true);
        return false;
    }
    std::string local = localIn;
    if (setTotal && isHttpUrl(uri)) {
        // The server's own name (Content-Disposition) beats whatever the page guessed;
        // switch before anything is written. poll() applies it to the job on the main thread.
        const std::string suggested = src->fileName();
        if (!suggested.empty() && suggested != fs::path(local).filename().string()) {
            local = (fs::path(local).parent_path() / suggested).string();
            std::lock_guard<std::mutex> lk(dlRenameMutex_);
            pendingRenameName_ = suggested;
            pendingRenameLocal_ = local;
            hasRename_ = true;
        }
    }
    if (usedLocal) *usedLocal = local;
    const int64_t size = src->size();
    if (setTotal) dlTotal_.store(size);
    std::error_code ec;
    fs::create_directories(fs::path(local).parent_path(), ec);
    if (size > 0 && fs::is_regular_file(local, ec) && static_cast<int64_t>(fs::file_size(local, ec)) == size) {
        return true;  // a previous complete download
    }
    const std::string part = local + ".part";
    long long already = 0;
    if (resumeFrom > 0) {
        std::error_code pec;
        const auto have = fs::file_size(part, pec);
        if (!pec && static_cast<long long>(have) == resumeFrom && (size < 0 || resumeFrom < size)) {
            already = resumeFrom;
        } else {
            resumeFrom = 0;  // (the .part is not what the caller expected: from the start)
        }
    }
    if (already > 0 && !src->seek(already)) already = 0;  // (a source that cannot seek: from the start)
    FILE* out = std::fopen(part.c_str(), already > 0 ? "r+be" : "wbe");
    if (out == nullptr) {
        PIXELVR_LOG_WARN("Download: cannot write %s", log::shown(dlPrivate(uri) ? "(private)" : VaultManager::forLog(part)).c_str());
        return false;
    }
    if (already > 0 && std::fseek(out, 0, SEEK_END) != 0) {
        std::fclose(out);
        return false;
    }
    std::vector<uint8_t> buf(1u << 20);
    int64_t got = already;
    filecopy::PageTrim trim;
    bool ok = true;
    bool interrupted = false;
    for (;;) {
        // The whole folder paused: wait — but a command for this file (Pause / Stop on its row)
        // still lands; it must not wait for the folder to be resumed.
        bool cmd = false;
        while (!dlAbort_.load() && dlPaused_.load()) {
            if (interrupt && interrupt()) {
                cmd = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (dlAbort_.load()) {
            ok = false;
            break;
        }
        if (cmd || (interrupt && interrupt())) {
            ok = false;
            interrupted = true;  // (the .part stays: the caller decides what happens to it)
            break;
        }
        const int n = src->read(buf.data(), static_cast<int>(buf.size()));
        if (n < 0) {
            PIXELVR_LOG_WARN("Download: read error at %lld of %s", static_cast<long long>(got),
                             log::shown(dlPrivate(uri) ? "(private)" : uri).c_str());
            ok = false;
            break;
        }
        if (n == 0) break;
        if (std::fwrite(buf.data(), 1, static_cast<std::size_t>(n), out) != static_cast<std::size_t>(n)) {
            ok = false;
            break;
        }
        got += n;
        trim.step(fileno(out), static_cast<uint64_t>(got));
    }
    // On disk before it counts as done (an SD card pulled right after "Downloaded" keeps the file).
    if (ok) ok = std::fflush(out) == 0 && ::fsync(fileno(out)) == 0;
    if (ok) ::posix_fadvise(fileno(out), 0, 0, POSIX_FADV_DONTNEED);
    ok = (std::fclose(out) == 0) && ok && (size < 0 || got == size);
    if (ok) {
        fs::rename(part, local, ec);
        ok = !ec;
        if (ok) filecopy::syncDir(fs::path(local).parent_path().string());
    }
    if (!ok && !interrupted) fs::remove(part, ec);
    return ok;
}

void Browser::downloadRemoteFile(const std::string& uri, const std::string& local, const std::string& name) {
    std::string used = local;
    const bool ok = copyRemoteFile(uri, local, true, &used);
    if (dlStopped_.load()) {
        std::error_code ec;
        fs::remove(used + ".part", ec);
    }
    dlOk_.store(ok);
    dlDone_.store(true);
    dlActive_.store(false);
    PIXELVR_LOG_INFO("Download %s: ok=%d", log::shown(dlPrivate(uri) ? "(private)" : name + " -> " + used).c_str(), ok ? 1 : 0);
}

void Browser::downloadRemoteFolder(const std::string& uri, const std::string& destDir) {
    long long got = 0;
    bool ok = true;
    // Helpers over the shared file list (as in the SMB folder download).
    auto setFileState = [&](int idx, int state, bool existed = false) {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        if (idx < 0 || idx >= static_cast<int>(dlFiles_.size())) return;
        DownloadFile& f = dlFiles_[static_cast<std::size_t>(idx)];
        f.state = state;
        if (existed) f.existed = true;
        dlFilesSerial_.fetch_add(1);
    };
    auto fileState = [&](int idx) {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        return (idx >= 0 && idx < static_cast<int>(dlFiles_.size())) ? dlFiles_[static_cast<std::size_t>(idx)].state : -1;
    };
    auto removeUnfinishedParts = [&]() {
        // The half-loaded files always go: every .part this run wrote, whatever its row's state says
        // now (a resumed file waits with its part still on disk). A part an earlier run left is not
        // this download's to remove.
        // (Removed without the lock: gigabytes take a second or more, and the frames ask for this
        // list meanwhile. Only this thread adds files or writes parts.)
        std::vector<std::string> parts;
        {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            for (const DownloadFile& f : dlFiles_) {
                if (f.wrotePart) parts.push_back(destDir + "/" + f.rel + ".part");
            }
        }
        for (const std::string& p : parts) {
            std::error_code rec;
            fs::remove(p, rec);
        }
    };
    auto removeEmptyMadeDirs = [&]() {
        std::vector<std::string> dirs = dlMadeDirs_;
        std::sort(dirs.begin(), dirs.end(),
                  [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
        for (const std::string& d : dirs) {
            std::error_code rec;
            fs::remove(d, rec);
        }
    };
    auto finishAborted = [&]() {
        const int mode = dlStopMode_.load();
        const bool keep = dlKeepFinished_.load() || mode == 1;
        if (!dlCardGone_.load()) {
            if (mode == 2) {
                for (const std::string& p : dlWritten_) {
                    std::error_code rec;
                    fs::remove(p, rec);
                }
                removeUnfinishedParts();
                removeEmptyMadeDirs();
            } else {
                removeUnfinishedParts();
                if (!dlDestExisted_.load()) {
                    dropPartialFolder(destDir, keep);
                } else if (keep) {
                    removeEmptyMadeDirs();
                }
            }
            // Into the vault: whatever whole files remain go into it encrypted (the background
            // pass), never left as plain copies in its download folder.
            if (dlIntoVault_.load()) {
                std::error_code vec;
                if (fs::exists(destDir, vec)) {
                    VaultManager::instance().settleDownload(destDir);
                    dlVaultSettled_.store(true);  // (poll() marks the job: its files went in)
                }
            }
        }
        dlStopped_.store(true);
        dlOk_.store(false);
    };
    // The pre-walk totals the size and records the file list for the rows (path inside the folder,
    // size, mtime for a safe resume). A folder that cannot be listed: copy as before, without rows.
    bool walkOk = true;
    std::vector<std::string> walkDirs;  // every folder the walk saw (empty ones come too)
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        dlListing_ = true;
        dlFilesSerial_.fetch_add(1);
    }
    std::function<long long(const std::string&, const std::string&)> walk =
        [&](const std::string& src, const std::string& rel) -> long long {
        std::vector<RemoteEntry> list;
        std::string err;
        if (!remoteList(src, list, err)) {
            walkOk = false;
            if (isRemoteLoginError(err)) dlLoginFailed_.store(true);
            return 0;
        }
        long long total = 0;
        for (const RemoteEntry& e : list) {
            if (e.name.empty() || e.name == "." || e.name == ".." || dlAbort_.load()) continue;
            const std::string s = src + (src.back() == '/' ? "" : "/") + e.name;
            const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
            if (e.dir) {
                walkDirs.push_back(r);
                total += walk(s, r);
            } else {
                total += static_cast<long long>(e.size);
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                DownloadFile f;
                f.rel = r;
                const std::size_t slash = r.find_last_of('/');
                f.name = slash == std::string::npos ? r : r.substr(slash + 1);
                f.size = static_cast<long long>(e.size);
                f.mtime = static_cast<long long>(e.mtime);
                dlFiles_.push_back(std::move(f));
                dlFilesSerial_.fetch_add(1);
            }
        }
        return total;
    };
    dlTotal_.store(walk(uri, ""));
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        dlListing_ = false;
        dlListFailed_ = !walkOk;
        dlFilesSerial_.fetch_add(1);
    }
    const bool listed = walkOk && !dlAbort_.load();
    if (listed) {
        // Copy from the recorded list, file by file (per-file pause / resume / stop, as over SMB).
        std::vector<std::string> madeDirs;
        auto ensureDir = [&](const std::string& dir) {
            std::error_code xec;
            if (fs::exists(dir, xec)) return;
            // Every level create_directories makes is recorded, not just the deepest one (a Delete
            // removes the empty folders this run made, all of them).
            std::vector<std::string> missing;
            for (fs::path p(dir); !p.empty(); p = p.parent_path()) {
                std::error_code e2;
                const bool ex = fs::exists(p, e2);
                if (e2 || ex) break;
                missing.push_back(p.string());
            }
            fs::create_directories(dir, xec);
            if (!xec) madeDirs.insert(madeDirs.end(), missing.begin(), missing.end());
        };
        ensureDir(destDir);
        for (const std::string& d : walkDirs) {
            ensureDir(destDir + "/" + d);  // a folder on the server comes too, even an empty one
        }
        auto fileWaits = [&] {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            return nextWaitingFile(dlFiles_) >= 0;
        };
        bool aborted = false;
        for (;;) {
            // One file after the other, chosen anew each time: a file resumed on its row comes
            // right after the running one, not in another pass at the very end. Every turn leaves
            // its file done, failed, paused or stopped (or ends the run).
            while (ok) {
                if (dlAbort_.load()) {
                    aborted = true;
                    break;
                }
                if (!fileWaits()) break;
                while (!dlAbort_.load() && dlPaused_.load()) {  // the whole folder paused, as before
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                if (dlAbort_.load()) {
                    aborted = true;
                    break;
                }
                DownloadFile f;
                int i = -1;
                {
                    std::lock_guard<std::mutex> lk(dlFilesMutex_);
                    i = nextWaitingFile(dlFiles_);
                    if (i < 0) break;  // paused / stopped meanwhile
                    f = dlFiles_[static_cast<std::size_t>(i)];
                    dlFiles_[static_cast<std::size_t>(i)].state = kFileActive;  // (the rows see it)
                    dlFiles_[static_cast<std::size_t>(i)].resumeTurn = 0;
                    f.state = kFileActive;
                    dlCurIndex_.store(i);
                    dlCurCmd_.store(0);
                    dlCurCmdFile_.store(-1);
                    dlFilesSerial_.fetch_add(1);
                }
                const std::string src = uri + (uri.back() == '/' ? "" : "/") + f.rel;
                const std::string dst = destDir + "/" + f.rel;
                ensureDir(fs::path(dst).parent_path().string());
                std::error_code hec;
                if (f.size > 0 && fs::is_regular_file(dst, hec) && fs::file_size(dst, hec) == static_cast<uintmax_t>(f.size) && !hec) {
                    // Already there and whole: not fetched again.
                    setFileState(i, kFileDone, true);
                    got += f.size;
                    dlSkippedBytes_.fetch_add(f.size);
                    dlBaseBytes_.store(got);
                    dlBytes_.store(got);
                    dlFilesDone_.fetch_add(1);
                    dlRunFilesDone_.fetch_add(1);
                    dlCurIndex_.store(-1);
                    continue;
                }
                const std::string part = dst + ".part";
                long long partSize = 0;
                {
                    std::error_code pec;
                    const auto psz = fs::file_size(part, pec);
                    if (!pec) partSize = static_cast<long long>(psz);
                }
                // A resume continues where the .part ends only when this run wrote that part (a part
                // an earlier run left may hold another file's bytes) and the source has not changed
                // (size and mtime re-read from the server, as the listing recorded them).
                long long resumeFrom = 0;
                if (f.wrotePart && partSize > 0 && f.size > 0 && partSize < f.size && f.mtime != 0) {
                    std::vector<RemoteEntry> parent;
                    std::string err;
                    const std::string dir = src.substr(0, src.find_last_of('/'));
                    const std::string leaf = src.substr(src.find_last_of('/') + 1);
                    if (remoteList(dir, parent, err)) {
                        for (const RemoteEntry& e : parent) {
                            if (e.name != leaf) continue;
                            if (static_cast<long long>(e.size) == f.size && static_cast<long long>(e.mtime) == f.mtime) {
                                resumeFrom = partSize;
                            }
                            break;
                        }
                    }
                }
                if (resumeFrom == 0) {
                    std::error_code rec;
                    fs::remove(part, rec);
                }
                const bool existedBefore = fs::exists(dst, hec);
                {
                    std::lock_guard<std::mutex> lk(dlCurMutex_);
                    dlCurFile_ = part;  // live progress in poll()
                }
                {
                    // From here on the .part is this run's: a resume may continue it, a stop removes it.
                    std::lock_guard<std::mutex> lk(dlFilesMutex_);
                    dlFiles_[static_cast<std::size_t>(i)].wrotePart = true;
                }
                const bool fileOk = copyRemoteFile(src, dst, false, nullptr,
                                                   [this, i] { return dlCurCmd_.load() != 0 && dlCurCmdFile_.load() == i; },
                                                   resumeFrom);
                {
                    std::lock_guard<std::mutex> lk(dlCurMutex_);
                    dlCurFile_.clear();
                }
                const int cmd = dlCurCmd_.exchange(0);
                dlCurCmdFile_.store(-1);
                dlCurIndex_.store(-1);
                if (fileOk) {
                    // (Recorded before the stop check: the copy already renamed the file whole, so
                    // a stop here must still know this run wrote it — Delete Files removes it.)
                    if (!existedBefore) dlWritten_.push_back(dst);
                    setFileState(i, kFileDone);
                    got += f.size;
                    dlBaseBytes_.store(got);
                    dlBytes_.store(got);
                    dlFilesDone_.fetch_add(1);
                    dlRunFilesDone_.fetch_add(1);
                }
                if (dlAbort_.load()) {
                    aborted = true;
                    break;
                }
                if (fileOk) continue;
                if (cmd == 1) {  // paused on its own row: the .part stays, the next file starts
                    setFileState(i, kFilePaused);
                    continue;
                }
                if (cmd == 3) {  // stopped on its own row: only its unfinished part goes
                    std::error_code rec;
                    fs::remove(part, rec);
                    setFileState(i, kFileStopped);
                    continue;
                }
                setFileState(i, kFileFailed);
                ok = false;
                break;
            }
            if (aborted || !ok) break;
            bool waiting = false, paused = false;
            {
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                for (const DownloadFile& f : dlFiles_) {
                    waiting = waiting || f.state == kFileWaiting;
                    paused = paused || f.state == kFilePaused;
                }
            }
            if (waiting) continue;
            if (!paused) break;
            for (;;) {
                if (dlAbort_.load()) {
                    aborted = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                waiting = false;
                paused = false;
                {
                    std::lock_guard<std::mutex> lk(dlFilesMutex_);
                    for (const DownloadFile& f : dlFiles_) {
                        waiting = waiting || f.state == kFileWaiting;
                        paused = paused || f.state == kFilePaused;
                    }
                }
                if (waiting || !paused) break;
            }
            if (aborted) break;
            bool again = false;
            {
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                for (const DownloadFile& f : dlFiles_) again = again || f.state == kFileWaiting;
            }
            if (!again) break;
        }
        dlMadeDirs_ = std::move(madeDirs);
    } else {
        // The listing failed: download as before (a depth-first walk), marking the known rows.
        std::unordered_map<std::string, int> rowOf;
        {
            std::lock_guard<std::mutex> lk(dlFilesMutex_);
            for (int i = 0; i < static_cast<int>(dlFiles_.size()); ++i) rowOf[dlFiles_[static_cast<std::size_t>(i)].rel] = i;
        }
        auto relOf = [&](const std::string& src) {
            std::string r = src;
            if (r.compare(0, uri.size(), uri) == 0) r = r.substr(uri.size());
            while (!r.empty() && r.front() == '/') r.erase(r.begin());
            return r;
        };
        auto markRow = [&](const std::string& src, int state, bool existed = false) {
            const auto it = rowOf.find(relOf(src));
            if (it != rowOf.end()) setFileState(it->second, state, existed);
        };
        std::function<void(const std::string&, const std::string&)> copyDir = [&](const std::string& src, const std::string& dst) {
            {
                std::error_code xec;
                if (!fs::exists(dst, xec)) {
                    std::error_code ec;
                    fs::create_directories(dst, ec);
                    if (!ec) dlMadeDirs_.push_back(dst);
                }
            }
            std::vector<RemoteEntry> list;
            std::string err;
            if (!remoteList(src, list, err)) {
                if (dlPrivate(uri)) {
                    PIXELVR_LOG_WARN("Download: cannot list (private)");
                } else {
                    PIXELVR_LOG_WARN("Download: cannot list %s: %s", log::shown(src).c_str(), err.c_str());
                }
                if (isRemoteLoginError(err)) dlLoginFailed_.store(true);
                ok = false;
                return;
            }
            for (const RemoteEntry& e : list) {
                if (e.name.empty() || e.name == "." || e.name == "..") continue;
                const std::string s = src + (src.back() == '/' ? "" : "/") + e.name;
                const std::string t = dst + "/" + e.name;
                if (e.dir) {
                    copyDir(s, t);
                } else {
                    {
                        const auto it = rowOf.find(relOf(s));
                        if (it != rowOf.end()) {
                            const int st = fileState(it->second);
                            if (st == kFileStopped) {  // (a paused one is fetched, as over SMB)
                                if (!ok || dlAbort_.load()) return;
                                continue;
                            }
                            dlCurIndex_.store(it->second);
                            setFileState(it->second, kFileActive);
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lk(dlCurMutex_);
                        dlCurFile_ = t + ".part";  // live progress in poll()
                    }
                    std::error_code hec;
                    const bool existedBefore = fs::exists(t, hec);
                    if (e.size > 0 && fs::is_regular_file(t, hec) && fs::file_size(t, hec) == static_cast<uintmax_t>(e.size) && !hec) {
                        dlSkippedBytes_.fetch_add(static_cast<long long>(e.size));  // (copyRemoteFile keeps it: not download speed)
                    }
                    const bool fileOk = copyRemoteFile(s, t, false);
                    {
                        std::lock_guard<std::mutex> lk(dlCurMutex_);
                        dlCurFile_.clear();
                    }
                    dlCurIndex_.store(-1);
                    if (!fileOk) {
                        markRow(s, kFileFailed);
                        ok = false;
                    } else {
                        if (!existedBefore) dlWritten_.push_back(t);  // (Delete Files removes only these)
                        got += static_cast<long long>(e.size);
                        dlBaseBytes_.store(got);
                        dlBytes_.store(got);
                        dlFilesDone_.fetch_add(1);
                        dlRunFilesDone_.fetch_add(1);
                        markRow(s, kFileDone);
                    }
                }
                if (!ok || dlAbort_.load()) return;
            }
        };
        copyDir(uri, destDir);
    }
    if (dlAbort_.load()) {
        finishAborted();
    } else {
        dlOk_.store(ok);
    }
    dlDone_.store(true);
    dlActive_.store(false);
    PIXELVR_LOG_INFO("Download folder done: %lld bytes (ok=%d)", got, ok ? 1 : 0);
}

void Browser::togglePause() {
    const bool p = !dlPaused_.load();
    dlPaused_.store(p);
    const int pid = dlPid_.load();
    if (pid > 0) kill(pid, p ? SIGSTOP : SIGCONT);
    if (!p) resumePausedFiles();  // "Resume All": the files paused on their own rows go on too
}

int Browser::nextWaitingFile(const std::vector<DownloadFile>& files) {
    int best = -1;
    for (int i = 0; i < static_cast<int>(files.size()); ++i) {
        const DownloadFile& f = files[static_cast<std::size_t>(i)];
        if (f.state != kFileWaiting) continue;
        if (best < 0) {
            best = i;
            continue;
        }
        const uint64_t turn = files[static_cast<std::size_t>(best)].resumeTurn;
        if (f.resumeTurn != 0 && (turn == 0 || f.resumeTurn < turn)) best = i;
    }
    return best;
}

bool Browser::downloadHeld() const {
    if (!dlActive_.load()) return false;
    if (dlPaused_.load()) return true;
    std::lock_guard<std::mutex> lk(dlFilesMutex_);
    if (dlListing_) return false;  // (more files are still coming)
    bool paused = false;
    for (const DownloadFile& f : dlFiles_) {
        if (f.state == kFileWaiting || f.state == kFileActive) return false;
        paused = paused || f.state == kFilePaused;
    }
    return paused;
}

void Browser::resumeDownload() {
    if (!dlActive_.load()) return;
    if (dlPaused_.load()) togglePause();  // (the files paused on their own rows go on too)
    else resumePausedFiles();
}

void Browser::pauseOrResumeDownload() {
    if (!dlActive_.load()) return;
    if (downloadHeld()) resumeDownload();
    else togglePause();
}

void Browser::stopDownload(int mode) {
    dlStopMode_.store(mode);
    dlAbort_.store(true);
    dlStopped_.store(true);
    const int pid = dlPid_.load();
    if (pid > 0) kill(pid, SIGKILL);
}

void Browser::pauseFile(int file) {
    if (!dlActive_.load() || file < 0) return;
    bool bump = false;
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        if (file >= static_cast<int>(dlFiles_.size())) return;
        DownloadFile& f = dlFiles_[static_cast<std::size_t>(file)];
        if (f.state == kFileWaiting) {
            f.state = kFilePaused;  // passed over until resumed
            bump = true;
        } else if (f.state == kFileActive && dlCurIndex_.load() == file) {
            dlCurCmdFile_.store(file);  // (the file first: a late command never hits the next one)
            dlCurCmd_.store(1);         // the running file: its transfer ends, the next one starts
            return;
        } else {
            return;  // done / failed / stopped / already paused: nothing to pause
        }
    }
    if (bump) dlFilesSerial_.fetch_add(1);
}

void Browser::resumeFile(int file) {
    if (!dlActive_.load() || file < 0) return;
    bool bump = false;
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        if (file >= static_cast<int>(dlFiles_.size())) return;
        DownloadFile& f = dlFiles_[static_cast<std::size_t>(file)];
        if (f.state == kFilePaused || f.state == kFileStopped) {
            f.state = kFileWaiting;  // (a stopped file comes back; its part went, so it starts over)
            f.resumeTurn = ++dlResumeTurn_;  // next, once the running file is done
            bump = true;
        }
    }
    if (bump) dlFilesSerial_.fetch_add(1);
}

void Browser::stopFile(int file) {
    if (!dlActive_.load() || file < 0) return;
    std::string part;
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        if (file >= static_cast<int>(dlFiles_.size())) return;
        DownloadFile& f = dlFiles_[static_cast<std::size_t>(file)];
        if (f.state == kFileActive && dlCurIndex_.load() == file) {
            dlCurCmdFile_.store(file);
            dlCurCmd_.store(3);  // the running file: killed, its part removed by the thread
            return;
        }
        if (f.state != kFileWaiting && f.state != kFilePaused) return;  // done / failed: never touched
        f.state = kFileStopped;
        if (f.wrotePart) part = dlLocalPath_ + "/" + f.rel + ".part";  // (this run's part: it goes)
        dlFilesSerial_.fetch_add(1);
    }
    if (!part.empty()) {
        std::error_code ec;
        std::filesystem::remove(part, ec);  // only its unfinished part goes (one unlink, as clearFinished does)
    }
}

void Browser::resumePausedFiles() {
    if (!dlActive_.load()) return;
    bool bump = false;
    {
        std::lock_guard<std::mutex> lk(dlFilesMutex_);
        for (DownloadFile& f : dlFiles_) {
            if (f.state == kFilePaused) {
                f.state = kFileWaiting;  // (all of them at once: in the list's order)
                f.resumeTurn = 0;
                bump = true;
            }
        }
    }
    if (bump) dlFilesSerial_.fetch_add(1);
}

void Browser::settleIntoVault(DownloadJob& j) {
    VaultManager& vm = VaultManager::instance();
    // Only a download started from a vault share is written into a vault download folder
    // (".incoming"). It is encrypted straight from there into the vault (the background pass), so no
    // plain copy is ever in the vault itself, and that holds even when its share has left the vault
    // since (it started as a vault download). (Also from an older place of the download folder: into
    // the vault where it is now.)
    if (!j.intoVault || fs::path(j.localPath).parent_path().filename() != ".incoming") return;
    vm.settleDownload(j.localPath);
    j.vaultStored = true;  // (its files went into the vault: no retry can tell what is missing)
    // The list's "open" goes to the vault folder (the encrypted file is there under its real name).
    j.localPath = vm.vaultDir() + "/";
    j.isDir = true;
}

void Browser::clearFinished() {
    std::vector<DownloadJob> keep;
    keep.reserve(dlJobs_.size());
    for (const DownloadJob& j : dlJobs_) {
        if (j.state == 0 || j.state == 4) {
            keep.push_back(j);  // keep the in-flight and queued jobs
            continue;
        }
        // Remove partial files from stopped/failed single-file downloads that wrote there themselves
        // (only the .part: never an older complete file of the same name; HTTP/SFTP clean up theirs).
        if (j.state != 1 && !j.isDir && j.wrote && !j.localPath.empty()) {
            std::error_code ec;
            std::filesystem::remove(j.localPath + ".part", ec);
        }
    }
    dlJobs_.swap(keep);
    dlActiveJob_ = -1;
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
    }
    status_ = "Cleared finished downloads";
}

void Browser::removeJob(int index) {
    if (index < 0 || index >= static_cast<int>(dlJobs_.size())) return;
    const DownloadJob j = dlJobs_[static_cast<std::size_t>(index)];
    if (j.state == 0) return;  // the active job is stopped, not removed
    if (j.state == 4) {
        cancelQueued(j.uri);
        return;
    }
    if (j.state != 1 && !j.isDir && j.wrote && !j.localPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(j.localPath + ".part", ec);
    }
    dlJobs_.erase(dlJobs_.begin() + index);
    dlActiveJob_ = -1;
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
    }
    status_ = "Removed " + j.name;
}

void Browser::cancelQueued(const std::string& uri) {
    for (auto it = dlQueue_.begin(); it != dlQueue_.end(); ++it) {
        if (it->uri == uri) {
            dlQueue_.erase(it);
            break;
        }
    }
    for (auto it = dlJobs_.begin(); it != dlJobs_.end(); ++it) {
        if (it->uri == uri && it->state == 4) {
            dlJobs_.erase(it);
            break;
        }
    }
    dlActiveJob_ = -1;  // indexes moved
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
    }
    status_ = "Removed from download queue";
}

void Browser::dropQueuedDownloads() {
    dlQueue_.clear();
    dlJobs_.erase(std::remove_if(dlJobs_.begin(), dlJobs_.end(),
                                 [](const DownloadJob& j) { return j.state == 4; }),
                  dlJobs_.end());
    dlActiveJob_ = -1;  // indexes moved
    for (std::size_t i = 0; i < dlJobs_.size(); ++i) {
        if (dlJobs_[i].state == 0) dlActiveJob_ = static_cast<int>(i);
    }
}

void Browser::startNextQueued() {
    if (dlActive_.load()) return;
    DownloadQueueItem item;
    for (;;) {
        if (dlQueue_.empty()) return;
        item = dlQueue_.front();
        dlQueue_.pop_front();
        auto failQueued = [&](const std::string& why) {
            for (DownloadJob& j : dlJobs_) {
                if (j.uri == item.uri && j.state == 4) {
                    failJob(j, why);
                }
            }
        };
        // Its share moved into / out of the vault since it was queued (reconcileVaultDownloads
        // normally re-targets it then): where it belongs now.
        if ((isRemotePath(item.uri) && SmbCredentialsManager::isVaultShareUri(item.uri)) != item.intoVault) {
            std::string target;
            bool iv = false;
            if (const int bad = destinationFor(item.uri, fs::path(item.destDir).filename().string(), target, iv); bad != 0) {
                failQueued(destError(bad));
                continue;
            }
            item.destDir = target;
            item.intoVault = iv;
            for (DownloadJob& j : dlJobs_) {
                if (j.uri == item.uri && j.state == 4) {
                    j.localPath = target;
                    j.intoVault = iv;
                }
            }
        }
        if (!removableMissing(item.destDir, true)) break;
        failQueued("SD card removed");  // its drive is gone: fail it, try the next one
    }

    dlName_ = item.name;
    PIXELVR_LOG_INFO("Starting next queued download: %s",
                     log::shown(item.intoVault ? "(private)" : VaultManager::forLog(item.uri, item.name + " (" + item.uri + ")")).c_str());
    if (item.isDir) {
        startDownloadFolder(item.uri, item.destDir, item.intoVault);
    } else {
        startDownloadFile(item.uri, item.destDir, item.intoVault);
    }
}

bool Browser::isDownloadTarget(const std::string& path) const {
    auto under = [](const std::string& p, const std::string& dir) {
        return !dir.empty() && (p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/') ||
                                (dir.size() > p.size() && dir.compare(0, p.size(), p) == 0 && dir[p.size()] == '/'));
    };
    for (const DownloadJob& j : dlJobs_) {
        if ((j.state == 0 || j.state == 4) && under(path, j.localPath)) return true;  // also a folder holding it
    }
    return false;
}

bool Browser::retryJob(int index) {
    if (index < 0 || index >= static_cast<int>(dlJobs_.size())) return false;
    DownloadJob& j = dlJobs_[static_cast<std::size_t>(index)];
    // Failed / stopped as before; also a folder that finished with files passed over (stopped on
    // their rows): the retry fetches only what is missing (whole files are not fetched again).
    // Refused only when files of this job were really stored in the vault (vaultStored): there a
    // retry cannot tell what is missing and would fetch everything again, into the vault a second
    // time. A failed one never settled (its whole files are still there), and a stopped one that
    // never settled starts over — where its share belongs now.
    if (!dlmodel::jobRetryable(j)) {
        if (j.vaultStored) status_ = "Start the download again from the share";
        return false;
    }
    for (const DownloadJob& o : dlJobs_) {
        if (&o != &j && o.uri == j.uri && (o.state == 0 || o.state == 4)) {
            status_ = "Already downloading or in queue: " + j.name;
            return false;
        }
    }
    if (j.intoVault || (isRemotePath(j.uri) && SmbCredentialsManager::isVaultShareUri(j.uri))) {
        // From a vault share: into the vault's download folder where the vault is now (it may have
        // moved since), never while it is moving. One that started as a vault download but whose
        // share is a normal one now goes into the download folder instead.
        std::string target;
        bool iv = false;
        if (const int bad = destinationFor(j.uri, fs::path(j.localPath).filename().string(), target, iv); bad != 0) {
            status_ = destStatus(bad);
            return false;
        }
        j.localPath = target;
        j.intoVault = iv;
    }
    if (removableMissing(j.localPath, true)) {
        status_ = "Insert the SD card again to retry";
        return false;
    }
    j.state = 4;
    j.error.clear();
    j.bytes = 0;
    dlQueue_.push_back({j.uri, j.name, j.localPath, j.isDir, j.intoVault});
    if (!dlActive_.load() && !dlDone_.load()) startNextQueued();
    return true;
}

void Browser::measureFolder(const std::string& uri) {
#ifdef PIXELVR_HAVE_SMB
    if (measuring_.load()) return;
    if (measureThread_.joinable()) measureThread_.join();
    measuredSize_.store(0);
    // A login known to be missing (not saved) or refused: nothing is sent to measure the folder
    // (the download itself then says that it needs a login). Only SMB folders are measured here:
    // libsmbclient cannot read the others.
    if (uri.rfind("smb://", 0) != 0 || SmbCredentialsManager::instance().loginBlocked(uri)) {
        measuring_.store(false);
        return;
    }
    measuring_.store(true);
    measureThread_ = std::thread([this, uri]() {
        long long total = 0;
        SmbCredentialsManager& creds = SmbCredentialsManager::instance();
        bool stop = false;  // the folder refused the login: no further folders are tried
        std::function<void(const std::string&)> sum = [&](const std::string& src) {
            if (stop) return;
            int d = -1;
            int e = 0;
            {
                std::lock_guard<std::mutex> smb(smbGlobalLock());
                errno = 0;
                d = smbc_opendir(smbUrl(src).c_str());
                e = d < 0 ? errno : 0;
            }
            if (d < 0) {
                // Remembered as refused unless this login already listed a folder of the share
                // (then only this folder may not be opened, and the others are still summed).
                if (SmbCredentialsManager::isLoginErrno(e) && creds.noteLoginRefused(src)) stop = true;
                return;
            }
            creds.noteLoginWorked(src);
            for (;;) {
                std::string nm;
                int typ = 0;
                {
                    std::lock_guard<std::mutex> smb(smbGlobalLock());
                    struct smbc_dirent* de = smbc_readdir(d);
                    if (de == nullptr) break;
                    nm = de->name;
                    typ = de->smbc_type;
                }
                if (nm.empty() || nm == "." || nm == "..") continue;
                std::string s = src;
                if (!s.empty() && s.back() != '/') s += '/';
                s += nm;
                if (typ == SMBC_DIR) {
                    sum(s);
                } else {
                    struct stat st{};
                    {
                        std::lock_guard<std::mutex> smb(smbGlobalLock());
                        smbc_stat(smbUrl(s).c_str(), &st);
                    }
                    total += static_cast<long long>(st.st_size);
                    measuredSize_.store(total);  // live-updating estimate
                }
            }
            {
                std::lock_guard<std::mutex> smb(smbGlobalLock());
                smbc_closedir(d);
            }
        };
        sum(uri);
        measuredSize_.store(total);
        measuring_.store(false);
    });
#else
    (void)uri;
#endif
}

void Browser::applyPendingRename() {
    std::string name, local;
    {
        std::lock_guard<std::mutex> lk(dlRenameMutex_);
        if (!hasRename_) return;
        name = pendingRenameName_;
        local = pendingRenameLocal_;
        hasRename_ = false;
    }
    dlName_ = name;
    dlLocalPath_ = local + ".part";  // poll() measures progress from this file
    if (dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size())) {
        dlJobs_[static_cast<std::size_t>(dlActiveJob_)].name = name;
        dlJobs_[static_cast<std::size_t>(dlActiveJob_)].localPath = local;
    }
}

Browser::Result Browser::poll(std::string& playPath) {
    applyPendingRename();
    if (dcThread_.joinable() && !dcRunning_.load()) dcThread_.join();  // (a check that has ended)
    // A network delete ended: its message for the app (takeRemoteDeleteResult), and the folder read
    // again while it is still shown (also after a failure: part of a folder may be gone).
    if (rdDone_.exchange(false)) {
        if (rdThread_.joinable()) rdThread_.join();
        bool ok = false;
        std::string err;
        int keptSeen = 0;
        {
            std::lock_guard<std::mutex> lk(rdMutex_);
            ok = rdOk_;
            err = rdError_;
            keptSeen = rdKeptSeen_;
        }
        const bool priv = VaultManager::isPrivatePath(rdUri_);
        PIXELVR_LOG_INFO("Network delete %s: %s%s%s", ok ? "done" : "failed", log::shown(VaultManager::forLog(rdUri_)).c_str(),
                         ok ? "" : ": ", ok ? "" : log::shown(priv ? "(private)" : err).c_str());
        rdResult_ = ok ? "Deleted \"" + rdName_ + "\"" : "Could not delete \"" + rdName_ + "\": " + err;
        if (ok && keptSeen > 0 && rdKeptMaybe_ > 0) {
            const int n = rdKeptLinks_ + rdKeptMaybe_;
            rdResult_ = "Deleted, except " + with_thousands(n) + (n == 1 ? " item" : " items") + " (kept)";
            PIXELVR_LOG_INFO("Network delete: %d items kept", n);
        } else if (ok && keptSeen > 0 && rdKeptLinks_ > 0) {
            // (The links found by the check are still there, and a folder inside that one of them shares its id with.)
            rdResult_ = "Deleted, except " + with_thousands(rdKeptLinks_) + (rdKeptLinks_ == 1 ? " link" : " links") + " (kept)";
            PIXELVR_LOG_INFO("Network delete: %d links kept", rdKeptLinks_);
        }
        rdResultOk_ = ok;
        rdResultPriv_ = priv;
        // (The vault locked meanwhile: a vault share's name is not shown any more.)
        rdHasResult_ = !(priv && !VaultManager::instance().isUnlocked());
        rdActive_.store(false);
        if (inSmb_ && !scanning_.load()) {
            if (location_ == rdParent_) {
                rescan();
            } else if (ok && pathUnder(location_, rdUri_)) {
                beginScan(rdParent_, true, true);  // inside the deleted folder: back to where it was
            }
        }
    }
    // Publish a finished async directory scan (SMB discovery / large dirs).
    if (scanReady_.exchange(false)) {
        if (scanThread_.joinable()) scanThread_.join();
        // If the user switched to another directory while this scan was busy,
        // discard the stale result and immediately start the pending scan.
        if (hasPendingScan_) {
            hasPendingScan_ = false;
            const int savedFilter = activeFilter_;
            beginScan(pendingScanLoc_, pendingScanSmb_,
                      pendingScanRestore_, pendingScanChildPath_);
            activeFilter_ = savedFilter;
        } else if (!VaultManager::instance().isUnlocked() && isRemotePath(scanResult_.location) &&
                   SmbCredentialsManager::isVaultShareUri(scanResult_.location)) {
            // A folder of a vault share that was still being read when the vault locked: never shown.
            {
                std::lock_guard<std::mutex> lk(scanMutex_);
                scanResult_ = ScanResult{};
            }
            beginScan("smb://", true);
            return Result::None;
        } else {
            std::lock_guard<std::mutex> lk(scanMutex_);
            std::erase_if(scanResult_.entries, [](const Entry& entry) {
                return entry.playlistLink && VaultManager::isPrivatePath(entry.path);
            });
            if (!VaultManager::instance().isUnlocked()) {
                // (A list read while the vault was unlocked, e.g. the network list with its vault shares.)
                auto& es = scanResult_.entries;
                es.erase(std::remove_if(es.begin(), es.end(),
                                        [](const Entry& e) {
                                            return isRemotePath(e.path) && SmbCredentialsManager::isVaultShareUri(e.path);
                                        }),
                         es.end());
            }
            entries_ = std::move(scanResult_.entries);
            // The order was changed while this scan ran: its list is still in the old one.
            if (scanResult_.sortMode >= 0 &&
                (scanResult_.sortMode != sortMode_.load() || scanResult_.sortRev != sortRev_.load())) {
                resort_entries(entries_, sortMode_.load(), sortRev_.load());
            }
            title_ = std::move(scanResult_.title);
            status_ = std::move(scanResult_.status);
            location_ = scanResult_.location;
            inSmb_ = scanResult_.inSmb;
            lastLocation_ = location_;  // remember for the next open()
            lastInSmb_ = inSmb_;
            ++scanSerial_;
            lastScanOk_ = status_.empty() && scanResult_.login == 0;
            // A folder that wants a login: the app asks for it (not after leaving such a folder, so
            // a Cancel never lands in a second question).
            loginNeed_ = {};
            if (scanResult_.login != 0 && !quietLogin_) loginNeed_ = {location_, scanResult_.login == 2};
            quietLogin_ = false;

            const int n = static_cast<int>(entries_.size());
            if (restoreViewOnScan_ && n > 0) {
                auto it = folderHistory_.find(location_);
                if (it != folderHistory_.end()) {
                    const FolderViewState& st = it->second;
                    int foundIdx = -1;
                    if (!st.selectedPath.empty()) {
                        for (int i = 0; i < n; ++i) {
                            if (entries_[static_cast<std::size_t>(i)].path == st.selectedPath) {
                                foundIdx = i;
                                break;
                            }
                        }
                    }
                    if (foundIdx < 0 && !restoreChildPath_.empty()) {
                        for (int i = 0; i < n; ++i) {
                            if (entries_[static_cast<std::size_t>(i)].path == restoreChildPath_) {
                                foundIdx = i;
                                break;
                            }
                        }
                    }
                    selected_ = (foundIdx >= 0) ? foundIdx : std::clamp(st.selected, 0, n - 1);
                    first_ = std::clamp(st.first, 0, n - 1);
                    pendingRestoreFirst_ = first_;
                    hasPendingRestoreFirst_ = true;
                } else {
                    int foundIdx = 0;
                    if (!restoreChildPath_.empty()) {
                        for (int i = 0; i < n; ++i) {
                            if (entries_[static_cast<std::size_t>(i)].path == restoreChildPath_) {
                                foundIdx = i;
                                break;
                            }
                        }
                    }
                    selected_ = foundIdx;
                    first_ = 0;
                    pendingRestoreFirst_ = 0;
                    hasPendingRestoreFirst_ = true;
                }
            } else {
                selected_ = 0;
                first_ = 0;
                pendingRestoreFirst_ = 0;
                hasPendingRestoreFirst_ = true;
            }
            restoreViewOnScan_ = false;
            restoreChildPath_.clear();
        }
    }
    // The folder shown is (in) the one that downloads: a file that just finished appears under its real name.
    // (Not while a folder is being read: it may have been read just before the file finished.)
    if (const int filesDone = dlFilesDone_.load(); filesDone != filesDoneShown_ && !scanning_.load() && !scanReady_.load()) {
        const auto now = std::chrono::steady_clock::now();
        // (Any folder job, not only the running one: the last file may end the job in this very frame.)
        const bool shown = open_ && !inSmb_ && std::any_of(dlJobs_.begin(), dlJobs_.end(), [&](const DownloadJob& j) {
            return j.isDir && !j.localPath.empty() && pathUnder(location_, j.localPath);
        });
        if (!shown) {
            filesDoneShown_ = filesDone;  // (entering it reads it anyway)
        } else if (now >= nextDownloadRescan_) {
            filesDoneShown_ = filesDone;
            nextDownloadRescan_ = now + std::chrono::seconds(3);  // (many small files)
            rescan();
        }
    }
    if (dlActive_.load()) {
        // Progress: a single file from its own size; a folder from completed
        // files plus the in-flight file.
        long long curBytes = 0;  // the in-flight file's live bytes (its row's percentage)
        if (!dlLocalPath_.empty()) {
            std::error_code sec;
            if (std::filesystem::is_regular_file(dlLocalPath_, sec)) {
                const auto sz = std::filesystem::file_size(dlLocalPath_, sec);
                if (!sec) dlBytes_.store(static_cast<long long>(sz));
            } else {
                long long cur = 0;
                {
                    std::lock_guard<std::mutex> lk(dlCurMutex_);
                    if (!dlCurFile_.empty()) {
                        std::error_code cec;
                        cur = static_cast<long long>(
                            std::filesystem::file_size(dlCurFile_, cec));
                    }
                }
                curBytes = cur;
                dlBytes_.store(dlBaseBytes_.load() + cur);
            }
        }
        const long long b = dlBytes_.load();
        const long long t = dlTotal_.load();
        const auto now = std::chrono::steady_clock::now();
        if (speedTime_.time_since_epoch().count() == 0) {
            speedTime_ = now;
            speedBytes_ = b;
        }
        const long long skipped = dlSkippedBytes_.load();  // files that were there already
        speedBytes_ += skipped - skippedSeen_;
        skippedSeen_ = skipped;
        const double dt = std::chrono::duration<double>(now - speedTime_).count();
        if (dt > 0.25) {
            const double inst = std::max(0.0, static_cast<double>(b - speedBytes_) / dt);
            dlSpeed_ = (dlSpeed_ <= 0.0) ? inst : dlSpeed_ * 0.6 + inst * 0.4;
            speedBytes_ = b;
            speedTime_ = now;
        }
        status_ = downloadText();
        if (dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size())) {
            dlJobs_[dlActiveJob_].bytes = b;
            dlJobs_[dlActiveJob_].total = t;
            // The folder's file rows: the thread's list, copied when it changed (the frame thread
            // never reads the thread's vector live).
            DownloadJob& j = dlJobs_[dlActiveJob_];
            const unsigned serial = dlFilesSerial_.load();
            if (j.isDir && serial != dlFilesShownSerial_) {
                dlFilesShownSerial_ = serial;
                std::lock_guard<std::mutex> lk(dlFilesMutex_);
                j.files = dlFiles_;
                j.listing = dlListing_;
                j.listFailed = dlListFailed_;
            }
            // The in-flight file's live bytes, for its row's percentage (the frame thread's own copy).
            const int ci = dlCurIndex_.load();
            if (ci >= 0 && ci < static_cast<int>(j.files.size()) && j.files[static_cast<std::size_t>(ci)].state == kFileActive) {
                j.files[static_cast<std::size_t>(ci)].bytes = curBytes;
            }
        }
        // The SD card (or USB drive) under the target pulled: stop, reported as "SD card removed".
        if (now >= dlNextDriveCheck_) {
            dlNextDriveCheck_ = now + std::chrono::milliseconds(500);
            if (!dlCardGone_.load() && !dlLocalPath_.empty() && removableMissing(dlLocalPath_)) {
                PIXELVR_LOG_WARN("Download: the drive under %s was removed",
                                 log::shown(dlQuiet_.load() ? "(private)" : VaultManager::forLog(dlLocalPath_)).c_str());
                dlCardGone_.store(true);
                dlAbort_.store(true);
                const int pid = dlPid_.load();
                if (pid > 0) kill(pid, SIGKILL);
            }
        }
        return Result::None;
    }
    applyPendingRename();  // a download that finished within this very frame
    if (dlDone_.exchange(false)) {
        if (dlThread_.joinable()) dlThread_.join();
        bool keptAfterSwitch = false;  // stopped by a share's vault switch, but it had just finished
        if (dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size())) {
            DownloadJob& j = dlJobs_[dlActiveJob_];
            j.bytes = dlBytes_.load();
            j.total = dlTotal_.load();
            if (dlVaultSettled_.load()) j.vaultStored = true;  // (its stop settled files into the vault)
            const bool gone = dlCardGone_.load() || (!dlOk_.load() && !dlStopped_.load() && removableMissing(j.localPath, true));
            if (gone) {
                failJob(j, "SD card removed");
            } else if (dlStopped_.load()) {
                j.state = 3;
                j.error.clear();
            } else if (dlOk_.load()) {
                j.state = 1;
                j.error.clear();
            } else {
                failJob(j, "");
            }
            if (j.isDir) {
                // The run is over (its thread has ended): publish what it wrote and the final counts.
                j.written = std::move(dlWritten_);
                j.madeDirs = std::move(dlMadeDirs_);
                dlWritten_.clear();
                dlMadeDirs_.clear();
                {
                    std::lock_guard<std::mutex> lk(dlFilesMutex_);
                    j.files = dlFiles_;
                    j.listing = false;
                    j.listFailed = dlListFailed_;
                }
                dlFilesShownSerial_ = dlFilesSerial_.load();
                j.filesTotal = static_cast<int>(j.files.size());
                j.filesDone = 0;
                j.filesStopped = 0;
                for (const DownloadFile& f : j.files) {
                    if (f.state == kFileDone) ++j.filesDone;
                    else if (f.state == kFileStopped) ++j.filesStopped;
                }
            }
            if (!gone && !dlOk_.load() && !dlStopped_.load() && dlLoginFailed_.load()) {
                j.error = "Needs a login: open the share in Files to sign in";
            }
            if (!gone && !dlOk_.load() && !dlStopped_.load() && dlBadName_.load()) j.error = kBadNameText;
            if (j.state == 1) settleIntoVault(j);  // (only a download started from a vault share)
            std::error_code xec;
            if (!dlVaultSwitched_ || dlPrivateDropped_ || gone) {
                // (not stopped by a share's vault switch)
            } else if (j.state == 3 && dlOk_.load() && fs::exists(j.localPath, xec)) {
                // It had just finished when it was stopped: kept as done (a download started from a
                // vault share is still encrypted into the vault).
                j.state = 1;
                j.error.clear();
                settleIntoVault(j);
                keptAfterSwitch = true;
            } else if (j.state != 1) {
                // Stopped because its share moved into / out of the vault: what it wrote goes (its
                // thread removed the partial file or new folder; a .part it left goes here), and a
                // retry goes where the share belongs now. (Not wipeVaultIncoming: unlocked, that
                // removes the final name too, which may be an earlier download still being encrypted.)
                j.state = 3;
                j.error = "Stopped: the share's vault setting changed";
                if (!dlDroppedPath_.empty()) fs::remove(dlDroppedPath_ + ".part", xec);
                std::string target;
                bool iv = false;
                if (destinationFor(j.uri, fs::path(j.localPath).filename().string(), target, iv) == 0) {
                    j.localPath = target;
                    j.intoVault = iv;
                }
            }
        }
        dlActiveJob_ = -1;
        const bool vaultSwitched = dlVaultSwitched_;
        dlVaultSwitched_ = false;
        if (dlPrivateDropped_) {
            dlPrivateDropped_ = false;  // stopped by locking the vault: nothing is said about it
            // Its thread has ended: nothing writes into the vault's download folder any more.
            wipeVaultIncoming(dlDroppedPath_);
            dlDroppedPath_.clear();
        } else if (vaultSwitched && !dlCardGone_.load()) {
            status_ = keptAfterSwitch ? "Downloaded " + dlName_
                                      : std::string("Download stopped: the share's vault setting changed");  // (names no file)
            dlDroppedPath_.clear();
        } else if (dlCardGone_.load()) {
            status_ = "Download failed: SD card removed";
            // Queued downloads to that drive fail the same way (never sent elsewhere).
            for (DownloadJob& q : dlJobs_) {
                if (q.state == 4 && removableMissing(q.localPath)) {
                    failJob(q, "SD card removed");
                }
            }
            dlQueue_.erase(std::remove_if(dlQueue_.begin(), dlQueue_.end(),
                                          [](const DownloadQueueItem& it) { return removableMissing(it.destDir); }),
                           dlQueue_.end());
        } else if (dlStopped_.load()) {
            status_ = "Stopped " + dlName_;
        } else if (dlOk_.load()) {
            // Completing a download must NOT interrupt current playback (it used
            // to auto-play, and for a folder that fed a directory to the media
            // engine). Finished items are played from the downloads window.
            status_ = "Downloaded " + dlName_;
        } else if (dlLoginFailed_.load()) {
            status_ = "Download failed: the share needs a login (open it in Files to sign in)";
        } else if (dlBadName_.load()) {
            status_ = std::string("Download failed: ") + kBadNameText;
        } else {
            status_ = "Download failed: " + dlName_;
        }
        startNextQueued();
    }
    return Result::None;
}

std::string Browser::downloadText() const {
    const long long b = dlBytes_.load();
    // The total as the folder's row counts it (dlmodel::folderRowTotal: the files that were not
    // stopped) — the line says the same percentage and ETA as the row on the same page, not one
    // that still counts the stopped files. A single file / an unlisted folder keeps its own total.
    long long t = dlTotal_.load();
    if (dlActiveJob_ >= 0 && dlActiveJob_ < static_cast<int>(dlJobs_.size()))
        t = dlmodel::folderRowTotal(dlJobs_[static_cast<std::size_t>(dlActiveJob_)]);
    std::string n = dlName_;
    if (n.size() > 24) n = n.substr(0, 23) + "~";
    std::string s = n + "  ";
    char buf[160];
    const double mb = static_cast<double>(b) / (1024.0 * 1024.0);
    if (t > 0) {
        std::snprintf(buf, sizeof(buf), "%lld%%  %.0f/%.0f MB", b * 100 / t, mb,
                      static_cast<double>(t) / (1024.0 * 1024.0));
        s += buf;
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f MB", mb);
        s += buf;
    }
    if (dlSpeed_ > 1.0) {
        std::snprintf(buf, sizeof(buf), "  %.1f MB/s",
                      dlSpeed_ / (1024.0 * 1024.0));
        s += buf;
    }
    if (t > 0 && !dlPaused_.load() && dlSpeed_ >= 100 * 1024.0) {
        double eta = static_cast<double>(t - b) / dlSpeed_;
        if (eta < 0.0) eta = 0.0;
        const int secs = static_cast<int>(eta);
        std::snprintf(buf, sizeof(buf), "  ETA %d:%02d", secs / 60, secs % 60);
        s += buf;
    } else if (t > 0) {
        s += "  ETA --:--";
    }
    return s;
}


SmbLinkScan smbScanLinks(const std::string& uri, const std::atomic<bool>& stop, int maxItems, std::atomic<int>* progress) {
#ifdef PIXELVR_HAVE_SMB
    {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        if (!ensure_smb()) {
            SmbLinkScan r;
            r.error = "SMB unavailable";
            return r;
        }
    }
    std::string root = uri;
    while (!root.empty() && root.back() == '/') root.pop_back();
    LinkWalk w(stop);
    w.maxItems = maxItems;
    w.progress = progress;
    w.root = root;
    // The folder itself, its parent and the parent's folders and files: a link inside the folder that
    // points at one of them shows the same id as the entry it points at.
    auto idOf = [](const std::string& u) -> uint64_t {
        std::lock_guard<std::mutex> smb(smbGlobalLock());
        struct stat st;
        std::memset(&st, 0, sizeof st);
        return smbc_stat(smbUrl(u).c_str(), &st) == 0 ? static_cast<uint64_t>(st.st_ino) : 0;
    };
    if (const uint64_t id = idOf(root)) w.dirs[id] = root;
    const std::string parent = smb_parent_inside_share(root);
    if (!parent.empty()) {
        if (const uint64_t id = idOf(parent)) w.dirs.emplace(id, parent);
        std::vector<PlusEntry> sib;
        int e = 0;
        const std::string self = root.substr(parent.size() + 1);
        if (smb_list_plus(parent, sib, e)) {
            for (const PlusEntry& s : sib) {
                if (s.name == self || s.ino == 0 || (s.attrs & kAttrReparsePoint)) continue;
                if (s.dir) w.dirs.emplace(s.ino, parent + "/" + s.name);
                else w.files.emplace(s.ino, LinkWalk::FileId{s.size, s.mtime, parent + "/" + s.name, false});
            }
        }
    }
    w.r.ok = w.walk(root, 0);
    if (!w.r.ok && w.r.error.empty()) w.r.error = "failed";
    return w.r;
#else
    (void)uri;
    (void)stop;
    (void)maxItems;
    (void)progress;
    SmbLinkScan r;
    r.error = "SMB support not built";
    return r;
#endif
}

} // namespace pixelvr
