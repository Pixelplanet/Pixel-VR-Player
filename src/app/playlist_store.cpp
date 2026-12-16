#include "app/playlist_store.hpp"

#include "app/vault_manager.hpp"
#include "util/file_copy.hpp"
#ifdef PIXELVR_HAVE_MEDIA
#include "media/media_engine.hpp"
#include "net/remote_fs.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <system_error>
#include <unordered_set>
#include <cstdlib>

namespace pixelvr {
namespace fs = std::filesystem;
namespace {
constexpr size_t kMaxPlaylistBytes = 4 * 1024 * 1024;

std::string trim(std::string s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}
std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return s;
}
bool absoluteEntry(const std::string& p) {
    return (!p.empty() && p[0] == '/') || p.find("://") != std::string::npos;
}
bool hasCredentials(const std::string& uri) {
    const auto scheme = uri.find("://");
    if (scheme == std::string::npos) return false;
    const auto authorityEnd = uri.find_first_of("/?#", scheme + 3);
    const auto at = uri.find('@', scheme + 3);
    if (at != std::string::npos && (authorityEnd == std::string::npos || at < authorityEnd)) return true;
    const auto query = uri.find('?');
    if (query == std::string::npos) return false;
    std::string q = uri.substr(query + 1);
    std::transform(q.begin(), q.end(), q.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* key : {"password=", "passwd=", "token=", "access_token=", "username=", "user="})
        if (q.find(key) != std::string::npos) return true;
    return false;
}
bool isPrivatePlaylistPath(const std::string& path) {
    if (VaultManager::isPrivatePath(path) || path.find(".pvrv") != std::string::npos) return true;
    if (path.find("://") != std::string::npos) return false;
    std::error_code ec;
    const fs::path canonicalPath = fs::weakly_canonical(fs::path(path), ec);
    if (ec) return false;
    const std::string canonical = canonicalPath.string();
    const std::string vault = VaultManager::instance().vaultDir();
    if (vault.empty()) return false;
    ec.clear();
    const std::string canonicalVault = fs::weakly_canonical(fs::path(vault), ec).string();
    return !ec && (canonical == canonicalVault ||
        (canonical.size() > canonicalVault.size() && canonical.compare(0, canonicalVault.size(), canonicalVault) == 0 && canonical[canonicalVault.size()] == '/'));
}
std::string resolve(const std::string& base, const std::string& entry) {
    if (base.find("://") != std::string::npos) {
        const auto authority = base.find("://") + 3;
        const auto slash = base.find('/', authority);
        const std::string origin = slash == std::string::npos ? base : base.substr(0, slash);
        const std::string basePath = slash == std::string::npos ? "/" : base.substr(slash);
        if (entry.find("://") != std::string::npos) return entry;
        if (entry.rfind("//", 0) == 0) return base.substr(0, base.find(':') + 1) + entry;
        const std::string joined = !entry.empty() && entry.front() == '/'
            ? entry : (basePath.back() == '/' ? basePath : basePath + "/") + entry;
        return origin + fs::path(joined).lexically_normal().generic_string();
    }
    if (absoluteEntry(entry)) return entry;
    return (fs::path(base) / fs::path(entry)).lexically_normal().string();
}
std::string playlistBase(const std::string& path) {
    if (path.find("://") != std::string::npos) {
        const auto authority = path.find("://") + 3;
        const auto slash = path.find('/', authority);
        if (slash == std::string::npos) return path + "/";
        const auto last = path.find_last_of('/');
        return path.substr(0, last + 1);
    }
    return fs::path(path).parent_path().string();
}
std::string storedPathFor(const std::string& playlist, const std::string& track) {
    if (track.find("://") != std::string::npos) return track;
    const char* home = std::getenv("HOME");
    const fs::path music = fs::path(home ? home : ".") / "Music";
    std::error_code ec;
    const fs::path target = fs::weakly_canonical(fs::path(track), ec);
    if (ec) return track;
    ec.clear();
    const fs::path musicRoot = fs::weakly_canonical(music, ec);
    if (ec) return track;
    auto ti = target.begin(), mi = musicRoot.begin();
    for (; mi != musicRoot.end() && ti != target.end() && *mi == *ti; ++mi, ++ti) {}
    if (mi != musicRoot.end() || ti == target.end()) return track;
    const fs::path relative = fs::relative(target, fs::path(playlist).parent_path(), ec);
    return ec ? track : relative.generic_string();
}
}

std::string safePlaylistName(const std::string& raw) {
    std::string name = trim(raw), out;
    if (name.size() >= 4 && name.substr(name.size()-4) == ".m3u") name.resize(name.size()-4);
    if (name.size() >= 5 && name.substr(name.size()-5) == ".m3u8") name.resize(name.size()-5);
    for (unsigned char c : name) {
        if (std::isalnum(c) || c >= 0x80 || c == ' ' || c == '-' || c == '_' || c == '.') out += static_cast<char>(c);
    }
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.size() > 96) out.resize(96);
    return out;
}

bool playlistContainsVaultPath(const std::vector<std::string>& tracks) {
    return std::any_of(tracks.begin(), tracks.end(), [](const std::string& p) {
        return isPrivatePlaylistPath(p) || hasCredentials(p);
    });
}

ParsedPlaylist parsePlaylist(const std::string& content, const std::string& base) {
    ParsedPlaylist result;
    std::string text = content;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xef &&
        static_cast<unsigned char>(text[1]) == 0xbb && static_cast<unsigned char>(text[2]) == 0xbf) text.erase(0,3);
    std::vector<std::string> lines;
    for (size_t pos=0; pos <= text.size();) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        lines.push_back(trim(text.substr(pos, end-pos)));
        if (end == text.size()) break;
        pos = end + 1;
    }
    for (const auto& line : lines) if (line.rfind("#EXT-X-", 0) == 0) { result.hls = true; return result; }
    const bool pls = std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
        return lowerAscii(line) == "[playlist]";
    });
    std::string pendingTitle;
    if (pls) {
        std::map<int, std::string> files, titles;
        bool inPlaylist = false;
        for (const auto& line : lines) {
            if (line.empty() || line.front() == ';' || line.front() == '#') continue;
            if (line.front() == '[') {
                inPlaylist = lowerAscii(line) == "[playlist]";
                continue;
            }
            if (!inPlaylist) continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = lowerAscii(trim(line.substr(0, eq)));
            const bool isFile = key.rfind("file", 0) == 0;
            if (!isFile && key.rfind("title", 0) != 0) continue;
            const char* end = key.data() + key.size();
            int n = 0;
            const auto [ptr, error] = std::from_chars(key.data() + (isFile ? 4 : 5), end, n);
            if (error != std::errc{} || ptr != end || n <= 0) continue;
            std::string value = trim(line.substr(eq + 1));
            if (!value.empty()) (isFile ? files : titles)[n] = std::move(value);
        }
        for (const auto& [n,p] : files) result.entries.push_back({resolve(base,p), titles[n]});
    } else {
        for (const auto& line : lines) {
            if (line.empty()) continue;
            if (line.rfind("#EXTINF:",0)==0) { const auto comma=line.find(','); pendingTitle=comma==std::string::npos?std::string():line.substr(comma+1); continue; }
            if (line[0]=='#') continue;
            result.entries.push_back({resolve(base,line),pendingTitle}); pendingTitle.clear();
        }
    }
    result.ok = pls || !result.entries.empty() || std::find(lines.begin(), lines.end(), "#EXTM3U") != lines.end();
    return result;
}

ParsedPlaylist readPlaylistFile(const std::string& path, const std::function<bool()>& cancelled,
                                std::string* error) {
    constexpr size_t kBlockBytes = 16 * 1024;
    std::string text;
    if (path.find("://") != std::string::npos) {
#ifdef PIXELVR_HAVE_MEDIA
        std::string why;
        auto file = openRemoteMedia(path, why, true, cancelled);
        if (!file) {
            if (error) *error = why.empty() ? "could not read playlist" : why;
            return {};
        }
        if (file->size() > static_cast<int64_t>(kMaxPlaylistBytes)) {
            if (error) *error = "playlist is too large";
            return {};
        }
        std::vector<uint8_t> buffer(kBlockBytes);
        for (;;) {
            if (cancelled && cancelled()) {
                if (error) *error = "cancelled";
                return {};
            }
            const int n = file->read(buffer.data(), static_cast<int>(buffer.size()));
            if (n < 0) {
                if (error) *error = "could not read playlist";
                return {};
            }
            if (n == 0) break;
            if (text.size() + static_cast<size_t>(n) > kMaxPlaylistBytes) {
                if (error) *error = "playlist is too large";
                return {};
            }
            text.append(reinterpret_cast<const char*>(buffer.data()), static_cast<size_t>(n));
        }
#else
        if (error) *error = "network playlist reading is unavailable";
        return {};
#endif
    } else {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            if (error) *error = "could not read playlist";
            return {};
        }
        char buffer[kBlockBytes];
        do {
            if (cancelled && cancelled()) {
                if (error) *error = "cancelled";
                return {};
            }
            in.read(buffer, sizeof buffer);
            const auto n = static_cast<size_t>(in.gcount());
            if (text.size() + n > kMaxPlaylistBytes) {
                if (error) *error = "playlist is too large";
                return {};
            }
            text.append(buffer, n);
        } while (in);
        if (in.bad() || !in.eof()) {
            if (error) *error = "could not read playlist";
            return {};
        }
    }
    if (error) error->clear();
    return parsePlaylist(text, playlistBase(path));
}

PlaylistStore::PlaylistStore(std::string root) : root_(std::move(root)) {
    if (root_.empty()) { const char* home = std::getenv("HOME"); root_ = std::string(home ? home : ".") + "/Music/Playlists"; }
}
std::string PlaylistStore::pathFor(const std::string& name) const { const auto safe=safePlaylistName(name); return safe.empty()?std::string():root_+"/"+safe+".m3u8"; }
void PlaylistStore::migrateLegacy() const {
    const char* home = std::getenv("HOME");
    if (!home || root_ != std::string(home) + "/Music/Playlists") return;
    const fs::path legacy = fs::path(home) / ".config/pixelvr/playlists";
    std::error_code ec;
    if (!fs::is_directory(legacy, ec)) return;
    fs::create_directories(root_, ec);
    if (ec) return;
    for (fs::directory_iterator it(legacy, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != ".m3u8") continue;
        fs::path target = fs::path(root_) / it->path().filename();
        if (fs::exists(target, ec)) {
            ec.clear();
            const std::string stem = it->path().stem().string();
            for (int n = 1; n < 10000; ++n) {
                target = fs::path(root_) / (stem + " (imported " + std::to_string(n) + ").m3u8");
                if (!fs::exists(target, ec) && !ec) break;
                ec.clear();
            }
        }
        ec.clear();
        fs::rename(it->path(), target, ec);
        // A cross-device or permission failure must not lose the old copy.
        if (ec) { ec.clear(); fs::copy_file(it->path(), target, fs::copy_options::none, ec); }
        ec.clear();
    }
    fs::remove(legacy, ec);  // only succeeds if empty
}
std::vector<std::string> PlaylistStore::names() const {
    migrateLegacy();
    std::vector<std::string> out; std::error_code ec;
    for (fs::directory_iterator it(root_,ec), end; !ec && it!=end; it.increment(ec)) if (it->is_regular_file(ec) && it->path().extension()==".m3u8") out.push_back(it->path().stem().string());
    std::sort(out.begin(),out.end()); return out;
}
PlaylistStore::SaveResult PlaylistStore::save(const std::string& name, const std::vector<std::string>& tracks,
                                              bool append) const {
    // A name chosen in the picker is already the stem of an existing file.
    // Sanitizing it again could turn it into the name of a different playlist.
    const std::string stem = append ? name : safePlaylistName(name);
    if (stem.empty() || stem.find('/') != std::string::npos || stem.find('\0') != std::string::npos || tracks.empty()) {
        return SaveResult::NameOrTracksRequired;
    }
    const std::string path = root_ + "/" + stem + ".m3u8";

    std::error_code ec;
    std::vector<PlaylistEntry> entries;
    std::unordered_set<std::string> seen;
    mode_t mode = 0666;
    if (append) {
        const auto status = fs::status(path, ec);
        if (ec || !fs::is_regular_file(status)) return SaveResult::ReadFailed;
        mode = static_cast<mode_t>(status.permissions()) & 0777;
        ParsedPlaylist current = readPlaylistFile(path);
        if (!current.ok) return SaveResult::ReadFailed;
        entries = std::move(current.entries);
        for (const PlaylistEntry& entry : entries) seen.insert(entry.path);
    } else {
        if (fs::exists(path, ec)) return SaveResult::AlreadyExists;
        if (ec) return SaveResult::WriteFailed;
        entries.reserve(tracks.size());
    }
    for (const std::string& track : tracks) {
        if (track.empty()) return SaveResult::InvalidTracks;
        // CLI playback can pass a relative path. The saved file lives in a
        // different directory, so store the original track's absolute path.
        std::string resolved = absoluteEntry(track) ? track : fs::absolute(track, ec).string();
        if (ec) return SaveResult::InvalidTracks;
        if (!append || seen.insert(resolved).second) entries.push_back({std::move(resolved), {}});
    }

    size_t bytes = sizeof("#EXTM3U\n") - 1;
    for (const PlaylistEntry& entry : entries) {
        if (entry.path.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
            isPrivatePlaylistPath(entry.path) || hasCredentials(entry.path)) {
            return SaveResult::InvalidTracks;
        }
        bytes += entry.path.size() + 1;
        if (!entry.title.empty()) bytes += sizeof("#EXTINF:-1,\n") - 1 + entry.title.size();
        if (bytes > kMaxPlaylistBytes) return SaveResult::WriteFailed;
    }

    fs::create_directories(root_, ec);
    if (ec) return SaveResult::WriteFailed;
    // Publish only a complete file, so a failed append leaves the old playlist readable.
    std::string temp;
    const int fd = filecopy::openUniqueTemp(path, temp, mode);
    if (fd < 0) return SaveResult::WriteFailed;
    std::FILE* out = ::fdopen(fd, "wb");
    bool written = out != nullptr;
    if (out != nullptr) {
        written = std::fputs("#EXTM3U\n", out) >= 0;
        for (const PlaylistEntry& entry : entries) {
            if (!written) break;
            if (!entry.title.empty()) written = std::fprintf(out, "#EXTINF:-1,%s\n", entry.title.c_str()) >= 0;
            if (written) {
                const std::string stored = storedPathFor(path, entry.path);
                written = std::fprintf(out, "%s\n", stored.c_str()) >= 0;
            }
        }
        if (append && ::fchmod(fd, mode) != 0) written = false;
        if (std::fclose(out) != 0) written = false;
    } else {
        ::close(fd);
    }
    SaveResult result = SaveResult::WriteFailed;
    if (written) {
        if (append) {
            fs::rename(temp, path, ec);
            if (!ec) return SaveResult::Appended;
        } else {
            if (filecopy::renameNoReplace(temp, path)) return SaveResult::Saved;
            if (errno == EEXIST) result = SaveResult::AlreadyExists;
        }
    }
    fs::remove(temp, ec);
    return result;
}
PlaylistStore::SaveResult PlaylistStore::saveFile(const std::string& path, const std::vector<std::string>& tracks) const {
    if (path.find("://") != std::string::npos) return SaveResult::WriteFailed;
    if (tracks.empty()) return SaveResult::NameOrTracksRequired;
    if (playlistContainsVaultPath(tracks)) return SaveResult::InvalidTracks;
    size_t bytes = 32;
    for (const auto& track : tracks) {
        if (track.empty() || track.find_first_of("\r\n\0", 0, 3) != std::string::npos) return SaveResult::InvalidTracks;
        bytes += track.size() + 1;
        if (bytes > kMaxPlaylistBytes) return SaveResult::WriteFailed;
    }
    const std::string ext = lowerAscii(fs::path(path).extension().string());
    if (ext != ".m3u" && ext != ".m3u8" && ext != ".pls") return SaveResult::WriteFailed;
    std::error_code ec;
    const auto status = fs::status(path, ec);
    if (ec || !fs::is_regular_file(status)) return SaveResult::ReadFailed;
    const mode_t mode = static_cast<mode_t>(status.permissions()) & 0777;
    std::string temp;
    const int fd = filecopy::openUniqueTemp(path, temp, mode);
    if (fd < 0) return SaveResult::WriteFailed;
    std::FILE* out = ::fdopen(fd, "wb");
    bool ok = out != nullptr;
    if (out) {
        if (ext == ".pls") {
            ok = std::fprintf(out, "[playlist]\n") >= 0;
            for (size_t i = 0; ok && i < tracks.size(); ++i)
                ok = std::fprintf(out, "File%zu=%s\n", i + 1, tracks[i].c_str()) >= 0;
            if (ok) ok = std::fprintf(out, "NumberOfEntries=%zu\nVersion=2\n", tracks.size()) >= 0;
        } else {
            ok = std::fputs("#EXTM3U\n", out) >= 0;
            for (const auto& track : tracks) if (ok) {
                const std::string stored = storedPathFor(path, track);
                ok = std::fprintf(out, "%s\n", stored.c_str()) >= 0;
            }
        }
        if (::fchmod(fd, mode) != 0) ok = false;
        if (std::fclose(out) != 0) ok = false;
    } else ::close(fd);
    if (ok) {
        fs::rename(temp, path, ec);
        if (!ec) return SaveResult::Saved;
    }
    fs::remove(temp, ec);
    return SaveResult::WriteFailed;
}
ParsedPlaylist PlaylistStore::load(const std::string& name) const { const auto p=pathFor(name); return p.empty()?ParsedPlaylist{}:readPlaylistFile(p); }
bool PlaylistStore::remove(const std::string& name) const { const auto p=pathFor(name); std::error_code ec; return !p.empty() && fs::remove(p,ec) && !ec; }
bool PlaylistStore::rename(const std::string& oldName,const std::string& newName) const {
    const auto a=pathFor(oldName), b=pathFor(newName); if(a.empty()||b.empty()||a==b) return false;
    std::error_code ec; if (fs::exists(b, ec) || ec) return false;
    fs::rename(a,b,ec); return !ec;
}
} // namespace pixelvr
