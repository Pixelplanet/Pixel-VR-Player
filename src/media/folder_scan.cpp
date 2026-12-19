#include "media/folder_scan.hpp"

#include "media/media_engine.hpp"  // listRemoteFolder, kRemoteListCancelled
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <mutex>
#include <unordered_map>

namespace pixelvr {
namespace {

std::string lowerAscii(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

struct FolderCache {
    std::mutex mutex;
    // Only successful listings are cached (a missing file included); a cancelled
    // or failed remote scan is retried on the next look-up.
    std::unordered_map<std::string, std::vector<std::string>> names;
    static constexpr size_t kMaxFolders = 512;
};

FolderCache& cache() {
    static FolderCache c;
    return c;
}

// Matches the candidates (lowercased, in priority order) against the listing.
std::string matchNames(const std::vector<std::string>& names,
                       const std::vector<std::string>& candidatesLower) {
    for (const std::string& cand : candidatesLower) {
        for (const std::string& n : names) {
            if (lowerAscii(n) == cand) return n;
        }
    }
    return {};
}

}  // namespace

bool mediaPathPrivate(const std::string& path) {
    if (path.empty()) return true;
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) return true;
    if (log::is_private_path(path)) return true;
    // .pvrv by name (no file access here), and shares that belong to the vault.
    if (path.size() >= 5 && path.compare(path.size() - 5, 5, ".pvrv") == 0) return true;
    if (isRemotePath(path) && SmbCredentialsManager::isVaultShareUri(path)) return true;
    return false;
}

std::string folderOfPath(const std::string& path) {
    const std::size_t cut = path.find_last_of('/');
    if (cut == std::string::npos) return {};
    // Keep the root of a local path and of a share URI ("/t.mp3" -> "/",
    // "smb://host/share/t.mp3" -> "smb://host/share").
    if (cut == 0) return "/";
    if (path.rfind("smb://", 0) == 0 || path.rfind("sftp://", 0) == 0 ||
        path.rfind("dav://", 0) == 0 || path.rfind("davs://", 0) == 0) {
        const std::size_t schemeEnd = path.find("//") + 2;
        const std::size_t hostEnd = path.find('/', schemeEnd);
        if (hostEnd == std::string::npos || cut <= hostEnd) return path.substr(0, hostEnd == std::string::npos ? cut : hostEnd);
    }
    return path.substr(0, cut);
}

std::string findInFolder(const std::string& folderUri,
                         const std::vector<std::string>& candidatesLower,
                         const std::function<bool()>& cancelled) {
    if (folderUri.empty() || candidatesLower.empty()) return {};
    if (mediaPathPrivate(folderUri)) return {};
    if (cancelled && cancelled()) return {};

    FolderCache& c = cache();
    {
        std::lock_guard<std::mutex> lock(c.mutex);
        const auto it = c.names.find(folderUri);
        if (it != c.names.end()) return matchNames(it->second, candidatesLower);
    }

    // Not cached yet: list the folder (off the frame thread, by contract).
    std::vector<std::string> names;
    bool cacheable = false;
    if (isRemotePath(folderUri)) {
        std::vector<RemoteEntry> entries;
        std::string err;
        if (listRemoteFolder(folderUri, entries, err, cancelled) && err != kRemoteListCancelled) {
            for (const RemoteEntry& e : entries) {
                if (!e.dir) names.push_back(e.name);
            }
            cacheable = true;
        }
    } else if (folderUri[0] == '/') {
        // Explicit increment(ec): the range-for ++ throws filesystem_error on an entry that
        // fails mid-iteration (unplugged USB, permission), which would escape the worker.
        std::error_code ec;
        for (std::filesystem::directory_iterator it(folderUri, ec), end; !ec && it != end;
             it.increment(ec)) {
            std::error_code ec2;
            if (it->is_directory(ec2)) continue;
            names.push_back(it->path().filename().string());
        }
        cacheable = !ec;
    }
    if (!cacheable) return {};  // failed or cancelled: not cached, retried later

    {
        std::lock_guard<std::mutex> lock(c.mutex);
        if (c.names.size() >= FolderCache::kMaxFolders) c.names.clear();
        auto [it, inserted] = c.names.emplace(folderUri, std::move(names));
        return matchNames(it->second, candidatesLower);
    }
}

void clearFolderScanCache() {
    FolderCache& c = cache();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.names.clear();
}

}  // namespace pixelvr
