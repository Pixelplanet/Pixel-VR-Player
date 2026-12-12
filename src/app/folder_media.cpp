#include "app/folder_media.hpp"

#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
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

}  // namespace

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
    for (FolderMediaEntry& e : entries) {
        if (isPictureFile(e.name) || isWebClipFile(e.name)) {
            out.pictures.push_back(std::move(e.path));
        } else if (isVideoFile(e.name) && !vrNameIsImmersive(e.name)) {
            // (A 180 / 360 video plays alone: the folder's playlist steps over it, so it is not in it.)
            out.videos.push_back(std::move(e.path));
        }
    }
    return out;
}

bool scanLocalFolderMedia(const std::string& dir, std::vector<FolderMediaEntry>& out, std::string& err) {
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
        const std::string name = it->path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        FolderMediaEntry e;
        e.path = it->path().string();
        if (!incoming.empty() && e.path.rfind(incoming, 0) == 0) continue;  // (downloads still arriving)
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

bool matchesFolderMediaKind(FolderMediaKind kind, const std::string& name) {
    switch (kind) {
        case FolderMediaKind::Pictures: return isPictureFile(name);
        case FolderMediaKind::PicturesAndClips: return isPictureFile(name) || isWebClipFile(name);
        case FolderMediaKind::Audio: return isAudioFile(name);
        case FolderMediaKind::Videos: return isVideoFile(name);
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

}  // namespace pixelvr
