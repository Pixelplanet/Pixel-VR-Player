#include "app/playlist_store.hpp"

#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#include "util/file_copy.hpp"
#include "util/media_files.hpp"
#ifdef PIXELVR_HAVE_MEDIA
#include "media/media_engine.hpp"
#include "net/smb_credentials.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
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
bool validPlaylistField(const std::string& field) {
    return field.find_first_of("\r\n\0", 0, 3) == std::string::npos;
}

std::string localFilePath(const std::string& entry) {
    if (entry.rfind("file:///", 0) != 0) return entry;
    std::string path = urlDecode(entry.substr(7));
    return validPlaylistField(path) ? path : std::string();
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
    if (entry.rfind("file:///", 0) == 0) return localFilePath(entry);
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
    if (playlist.find("://") != std::string::npos) {
        if (track.front() == '/') return "file://" + urlEncodePath(track);
        const auto hostEnd = playlist.find('/', playlist.find("://") + 3);
        const std::string origin = playlist.substr(0, hostEnd);
        if (hostEnd == std::string::npos || track.rfind(origin + "/", 0) != 0) return track;
        const fs::path directory = fs::path(playlist.substr(hostEnd)).parent_path();
        const fs::path target = track.substr(hostEnd);
        const fs::path relative = target.lexically_relative(directory);
        // A relative SMB row must stay inside the named share.
        if (origin.rfind("smb://", 0) == 0 && directory.has_relative_path() && target.has_relative_path() &&
            *directory.relative_path().begin() != *target.relative_path().begin()) return track;
        return relative.empty() ? track : relative.generic_string();
    }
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
    const fs::path base = fs::path(playlist).parent_path();
    const fs::path relative = fs::relative(target, base, ec);
    if (ec || relative.empty()) return track;
    // A symlink in the playlist directory can make a parent-relative path
    // resolve differently for the parser and the file system.
    const fs::path resolved = fs::weakly_canonical((base / relative).lexically_normal(), ec);
    return ec || resolved != target ? track : relative.generic_string();
}

using SaveResult = PlaylistStore::SaveResult;

SaveResult serializePlaylist(const std::string& path, const std::vector<PlaylistEntry>& entries,
                             std::string& content, const PlaylistFileMetadata& metadata = {},
                             bool useRelativePaths = true) {
    const bool pls = lowerAscii(fs::path(path).extension().string()) == ".pls";
    content.clear();
    const auto appendLine = [&](const std::string& line) {
        if (!validPlaylistField(line)) return false;
        content += line + "\n";
        return true;
    };
    const auto appendLines = [&](auto first, auto last) {
        for (; first != last; ++first) {
            if (!appendLine(*first)) return false;
        }
        return true;
    };
    if (pls) {
        content = "[playlist]\n";
    } else if (!appendLine(metadata.m3uHeader.empty() ? "#EXTM3U" : metadata.m3uHeader) ||
               !appendLines(metadata.m3uPreamble.begin(), metadata.m3uPreamble.end())) {
        return SaveResult::InvalidTracks;
    }
    std::error_code ec;
    for (size_t i = 0; i < entries.size(); ++i) {
        const PlaylistEntry& entry = entries[i];
        if (entry.path.empty() || !validPlaylistField(entry.path) ||
            !validPlaylistField(entry.title) || (entry.length && !validPlaylistField(*entry.length))) {
            return SaveResult::InvalidTracks;
        }
        const std::string resolved = localFilePath(entry.path);
        if (resolved.empty()) return SaveResult::InvalidTracks;
        const std::string track = absoluteEntry(resolved) ? resolved : fs::absolute(resolved, ec).string();
        if (ec || isPrivatePlaylistPath(track) || hasCredentials(track)) return SaveResult::InvalidTracks;
        if (pls) {
            const std::string number = std::to_string(i + 1);
            content += "File" + number + "=" +
                       (path.find("://") == std::string::npos ? track : storedPathFor(path, track)) + "\n";
            if (!entry.title.empty()) content += "Title" + number + "=" + entry.title + "\n";
            if (entry.length) content += "Length" + number + "=" + *entry.length + "\n";
            for (const auto& [key, value] : entry.metadata.plsFields) {
                if (!appendLine(key + number + "=" + value)) return SaveResult::InvalidTracks;
            }
        } else {
            const auto& directives = entry.metadata.m3uDirectives;
            const auto split = directives.begin() + std::min(entry.metadata.directivesBeforeExtInf, directives.size());
            if (!appendLines(directives.begin(), split)) return SaveResult::InvalidTracks;
            if (entry.length || !entry.title.empty())
                content += "#EXTINF:" + entry.length.value_or("-1") + "," + entry.title + "\n";
            if (!appendLines(split, directives.end())) return SaveResult::InvalidTracks;
            const std::string stored = useRelativePaths ? storedPathFor(path, track) : track;
            if (stored.front() == '#') content += "./";
            content += stored + "\n";
        }
        if (content.size() > kMaxPlaylistBytes) return SaveResult::WriteFailed;
    }
    if (pls) {
        if (!appendLines(metadata.plsFields.begin(), metadata.plsFields.end()))
            return SaveResult::InvalidTracks;
        content += "NumberOfEntries=" + std::to_string(entries.size()) + "\nVersion=2\n";
    } else if (!appendLines(metadata.m3uTrailer.begin(), metadata.m3uTrailer.end())) {
        return SaveResult::InvalidTracks;
    }
    if (content.size() > kMaxPlaylistBytes) return SaveResult::WriteFailed;
    return SaveResult::Saved;
}

SaveResult publishLocalFile(const std::string& path, const std::string& content,
                            bool replace, std::optional<mode_t> mode = {}) {
    std::string temp;
    const int fd = filecopy::openUniqueTemp(path, temp, mode.value_or(0666));
    if (fd < 0) return errno == EACCES || errno == EPERM || errno == EROFS
        ? SaveResult::ReadOnly : SaveResult::WriteFailed;
    std::FILE* out = ::fdopen(fd, "wb");
    bool written = false;
    if (out) {
        written = std::fwrite(content.data(), 1, content.size(), out) == content.size() &&
                  std::fflush(out) == 0 && (!mode || ::fchmod(fd, *mode) == 0) && ::fsync(fd) == 0;
        if (std::fclose(out) != 0) written = false;
    } else {
        ::close(fd);
    }
    SaveResult result = SaveResult::WriteFailed;
    std::error_code ec;
    if (written) {
        if (replace) {
            fs::rename(temp, path, ec);
            if (!ec) return SaveResult::Saved;
            if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted ||
                ec == std::errc::read_only_file_system) result = SaveResult::ReadOnly;
        } else {
            if (filecopy::renameNoReplace(temp, path)) return SaveResult::Saved;
            if (errno == EEXIST) result = SaveResult::AlreadyExists;
        }
    }
    fs::remove(temp, ec);
    return result;
}

SaveResult writePlaylist(const std::string& path, const std::vector<PlaylistEntry>& entries,
                         bool replace, std::optional<mode_t> mode = {},
                         const PlaylistFileMetadata& metadata = {}) {
    std::string content;
    const SaveResult result = serializePlaylist(path, entries, content, metadata);
    return result == SaveResult::Saved ? publishLocalFile(path, content, replace, mode) : result;
}

#ifdef PIXELVR_HAVE_MEDIA
SaveResult editResult(EditError error) {
    switch (error) {
        case EditError::None: return SaveResult::Saved;
        case EditError::ReadOnly: return SaveResult::ReadOnly;
        case EditError::Gone: return SaveResult::ReadFailed;
        case EditError::Login:
        case EditError::Network: return SaveResult::ShareUnavailable;
        default: return SaveResult::WriteFailed;
    }
}

bool writeRemoteContents(EditFile& file, const std::string& content) {
    constexpr int block = 64 * 1024;
    for (size_t offset = 0; offset < content.size(); offset += block) {
        const int size = static_cast<int>(std::min<size_t>(block, content.size() - offset));
        if (!file.pwrite(reinterpret_cast<const uint8_t*>(content.data() + offset), size, offset)) return false;
    }
    return true;
}

SaveResult overwriteRemote(EditFs& share, EditFile& file, const std::string& path, const std::string& content) {
    // Keep an in-memory copy for an in-place write. Limit it to the same size
    // as the readable playlist, and leave the original alone if it can't be read.
    int64_t size = 0, mtime = 0;
    if (!file.stat(size, mtime) || size < 0 || size > static_cast<int64_t>(kMaxPlaylistBytes))
        return SaveResult::ReadFailed;
    std::string backup(static_cast<size_t>(size), '\0');
    for (int64_t offset = 0; offset < size;) {
        const int n = file.pread(reinterpret_cast<uint8_t*>(backup.data() + offset),
                                 static_cast<int>(std::min<int64_t>(64 * 1024, size - offset)), offset);
        if (n <= 0) return SaveResult::ReadFailed;
        offset += n;
    }
    auto overwrite = [&](const std::string& bytes, int64_t previousSize) {
        return writeRemoteContents(file, bytes) &&
               (static_cast<int64_t>(bytes.size()) >= previousSize || share.resizeExisting(path, file, bytes.size())) &&
               file.sync();
    };
    if (overwrite(content, size)) return file.close() ? SaveResult::Saved : SaveResult::WriteFailed;
    const bool restored = overwrite(backup, std::max<int64_t>(size, content.size()));
    return restored && file.close() ? SaveResult::WriteFailed : SaveResult::RecoveryNeeded;
}

SaveResult writeSharePlaylist(const std::string& path, const std::string& content) {
    if (!isRemotePath(path)) return SaveResult::WriteFailed;
    if (SmbCredentialsManager::instance().loginBlocked(path)) return SaveResult::ShareUnavailable;
    if (hasPrefix(path, "dav://") || hasPrefix(path, "davs://")) return editResult(replaceDavFile(path, content));

    EditError error = EditError::Failed;
    auto share = hasPrefix(path, "smb://") ? makeSmbEditFs(path, {}) : makeSftpEditFs(path, {}, error);
    if (!share) return editResult(error);
    auto original = share->openExisting(path, error);
    if (!original) return editResult(error);
    int64_t size = 0, mtime = 0;
    if (!original->stat(size, mtime)) return SaveResult::ReadFailed;
    const std::string temp = share->tempNameFor(path);
    auto copy = share->createNew(temp, *original, error);
    if (copy) {
        const bool flushed = writeRemoteContents(*copy, content) && copy->sync();
        const bool closed = copy->close();
        if (!flushed || !closed) {
            share->remove(temp);
            return flushed ? SaveResult::WriteFailed : editResult(copy->lastError());
        }
        // Some servers reject renaming a file with an open handle.
        if (!original->close()) {
            share->remove(temp);
            return SaveResult::WriteFailed;
        }
        if (share->replace(temp, path, error)) return SaveResult::Saved;
        if (!share->strandedOriginal().empty()) return SaveResult::RecoveryNeeded;
        share->remove(temp);
    }
    if (error != EditError::ReadOnly && error != EditError::Unsupported) return editResult(error);
    if (copy) original = share->openExisting(path, error);
    if (!original) return editResult(error);
    return overwriteRemote(*share, *original, path, content);
}
#endif

std::string playlistLinksFile() {
    const char* home = std::getenv("HOME");
    return std::string(home ? home : ".") + "/.config/pixelvr/playlist-links.txt";
}
std::mutex playlistLinksMutex;

bool validPlaylistPath(const std::string& path) {
    if (path.empty() || !validPlaylistField(path) || !isPlaylistFile(path) ||
        hasCredentials(path) || isPrivatePlaylistPath(path)) return false;
    if (path.front() == '/') return path.find("://") == std::string::npos;
#ifdef PIXELVR_HAVE_MEDIA
    return isRemotePath(path) && !remoteParent(path).empty();
#else
    return false;
#endif
}

bool readPlaylistLinks(const std::string& file, std::vector<std::string>& paths) {
    std::error_code ec;
    if (!fs::exists(file, ec)) return !ec;
    if (fs::file_size(file, ec) > kMaxPlaylistBytes || ec) return false;
    std::ifstream in(file, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) paths.push_back(std::move(line));
    }
    return in.eof() && !in.bad();
}

bool writePlaylistLinks(const std::string& config, const std::vector<std::string>& paths) {
    std::string contents;
    for (const auto& entry : paths) {
        if (validPlaylistPath(entry)) contents += entry + "\n";
    }
    if (contents.size() > kMaxPlaylistBytes) return false;
    std::error_code ec;
    fs::create_directories(fs::path(config).parent_path(), ec);
    if (ec) return false;
    return publishLocalFile(config, contents, true, 0600) == SaveResult::Saved;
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
        return isPrivatePlaylistPath(localFilePath(p)) || hasCredentials(p);
    });
}

std::string playlistPathKey(const std::string& path) {
    const auto scheme = path.find("://");
    if (scheme == std::string::npos) return fs::path(path).lexically_normal().string();
    const auto slash = path.find('/', scheme + 3);
    if (slash == std::string::npos) return lowerAscii(path);
    return lowerAscii(path.substr(0, slash)) + fs::path(path.substr(slash)).lexically_normal().generic_string();
}

std::string playlistSourceKey(const std::string& path) {
    if (!path.empty() && path.front() == '/') {
        std::error_code ec;
        const auto canonical = fs::weakly_canonical(path, ec);
        if (!ec) return canonical.string();
    }
    return playlistPathKey(path);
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
        size_t length = end - pos;
        if (length && text[end - 1] == '\r') --length;
        lines.push_back(text.substr(pos, length));
        if (end == text.size()) break;
        pos = end + 1;
    }
    for (const auto& line : lines) if (trim(line).starts_with("#EXT-X-")) { result.hls = true; return result; }
    const bool pls = std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
        return lowerAscii(trim(line)) == "[playlist]";
    });
    if (pls) {
        std::map<int, PlaylistEntry> entries;
        bool inPlaylist = false;
        for (const auto& raw : lines) {
            const std::string line = trim(raw);
            if (line.empty() || line.front() == ';' || line.front() == '#') continue;
            if (line.front() == '[') {
                inPlaylist = lowerAscii(line) == "[playlist]";
                continue;
            }
            if (!inPlaylist) continue;
            const auto eq = raw.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = trim(raw.substr(0, eq));
            if (key.empty()) continue;
            const auto lastNonDigit = key.find_last_not_of("0123456789");
            const auto digits = lastNonDigit == std::string::npos ? 0 : lastNonDigit + 1;
            if (digits == 0 || digits == key.size()) {
                const std::string field = lowerAscii(key);
                if (field != "numberofentries" && field != "version") result.metadata.plsFields.push_back(raw);
                continue;
            }
            const char* end = key.data() + key.size();
            int n = 0;
            const auto [ptr, error] = std::from_chars(key.data() + digits, end, n);
            if (error != std::errc{} || ptr != end || n <= 0) continue;
            const std::string field = lowerAscii(key.substr(0, digits));
            if (field != "file" && field != "title" && field != "length") {
                entries[n].metadata.plsFields.emplace_back(key.substr(0, digits), raw.substr(eq + 1));
                continue;
            }
            std::string value = trim(raw.substr(eq + 1));
            if (value.empty()) continue;
            if (field == "file") entries[n].path = resolve(base, value);
            else if (field == "title") entries[n].title = std::move(value);
            else entries[n].length = std::move(value);
        }
        for (auto& [n, entry] : entries) {
            if (!entry.path.empty()) result.entries.push_back(std::move(entry));
        }
    } else {
        PlaylistEntry pending;
        for (const auto& raw : lines) {
            const std::string line = trim(raw);
            if (line.empty()) continue;
            if (line == "#EXTM3U" || line.starts_with("#EXTM3U ") || line.starts_with("#EXTM3U\t")) {
                if (result.metadata.m3uHeader.empty()) result.metadata.m3uHeader = raw;
                continue;
            }
            if (result.entries.empty() && (line.starts_with("#EXTENC:") || line.starts_with("#PLAYLIST:"))) {
                result.metadata.m3uPreamble.push_back(raw);
                continue;
            }
            if (line.rfind("#EXTINF:", 0) == 0) {
                const auto comma = line.find(',', 8);
                pending.title = comma == std::string::npos ? std::string() : line.substr(comma + 1);
                pending.length.reset();
                pending.metadata.directivesBeforeExtInf = 0;
                if (comma != std::string::npos) {
                    pending.length = line.substr(8, comma - 8);
                    pending.metadata.directivesBeforeExtInf = pending.metadata.m3uDirectives.size();
                }
                continue;
            }
            if (line.front() == '#') {
                pending.metadata.m3uDirectives.push_back(raw);
                continue;
            }
            pending.path = resolve(base, line);
            result.entries.push_back(std::move(pending));
            pending = {};
        }
        result.metadata.m3uTrailer = std::move(pending.metadata.m3uDirectives);
    }
    result.ok = pls || !result.entries.empty() || !result.metadata.m3uHeader.empty();
    return result;
}

ParsedPlaylist readPlaylistFile(const std::string& path, const std::function<bool()>& cancelled,
                                std::string* error, bool userWaits) {
    constexpr size_t kBlockBytes = 16 * 1024;
    std::string text;
    if (path.find("://") != std::string::npos) {
#ifdef PIXELVR_HAVE_MEDIA
        std::string why;
        auto file = openRemoteMedia(path, why, true, cancelled, userWaits);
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
    // Both the Files browser and the Add to Playlist picker can scan at once.
    static std::mutex migrationMutex;
    std::lock_guard lock(migrationMutex);
    const fs::path legacy = fs::path(home) / ".config/pixelvr/playlists";
    std::error_code ec;
    if (!fs::is_directory(legacy, ec)) return;
    fs::create_directories(root_, ec);
    if (ec) return;
    for (fs::directory_iterator it(legacy, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path source = it->path();
        const auto status = it->status(ec);
        if (ec || !fs::is_regular_file(status) || source.extension() != ".m3u8") {
            ec.clear();
            continue;
        }
        // Resolve paths using the old directory before publishing on the new
        // file system. Never unlink the source until the destination is complete.
        const ParsedPlaylist parsed = readPlaylistFile(source.string());
        if (!parsed.ok) continue;
        const mode_t mode = static_cast<mode_t>(status.permissions()) & 0777;
        const std::string stem = source.stem().string();
        for (int n = 0; n < 10000; ++n) {
            const std::string name = n == 0 ? source.filename().string()
                : stem + " (imported " + std::to_string(n) + ").m3u8";
            const fs::path target = fs::path(root_) / name;
            if (fs::exists(target, ec)) continue;
            if (ec) break;
            const SaveResult result = writePlaylist(target.string(), parsed.entries, false, mode, parsed.metadata);
            if (result == SaveResult::AlreadyExists) continue;
            if (result == SaveResult::Saved) {
                filecopy::syncDir(root_);
                if (!fs::remove(source, ec) && ec) {
                    // Retain the source and undo this import if it could not be moved.
                    fs::remove(target, ec);
                } else {
                    filecopy::syncDir(legacy.string());
                }
            }
            break;
        }
        ec.clear();
    }
    if (fs::is_directory(fs::symlink_status(legacy, ec))) fs::remove(legacy, ec);  // only if empty
}
std::vector<std::string> PlaylistStore::names() const {
    migrateLegacy();
    std::vector<std::string> out; std::error_code ec;
    for (fs::directory_iterator it(root_,ec), end; !ec && it!=end; it.increment(ec)) if (it->is_regular_file(ec) && it->path().extension()==".m3u8") out.push_back(it->path().stem().string());
    std::sort(out.begin(),out.end()); return out;
}

std::vector<PlaylistStore::LibraryEntry> PlaylistStore::library(bool checkAvailability,
                                                               const std::function<bool()>& cancelled) const {
    migrateLegacy();
    const auto stop = [&] { return cancelled && cancelled(); };
    std::vector<LibraryEntry> result;
    std::error_code ec;
    fs::create_directories(root_, ec);
    ec.clear();
    std::unordered_set<std::string> seen;
    for (fs::directory_iterator it(root_, ec), end; !ec && it != end && !stop(); it.increment(ec)) {
        const auto path = it->path().string();
        const auto name = it->path().filename().string();
        std::error_code statError;
        if (name.empty() || name.front() == '.' || !validPlaylistPath(path) || !it->is_regular_file(statError)) continue;
        seen.insert(playlistPathKey(path));
        result.push_back({path, name, false, true, playlistSourceKey(path)});
    }
    std::vector<std::string> links;
    if (readPlaylistLinks(playlistLinksFile(), links)) {
        for (const auto& path : links) {
            if (stop()) break;
            if (!validPlaylistPath(path) || !seen.insert(playlistPathKey(path)).second) continue;
            bool available = true;
            if (checkAvailability) {
#ifdef PIXELVR_HAVE_MEDIA
                if (isRemotePath(path)) {
                    std::string ignored;
                    available = static_cast<bool>(openRemoteMedia(path, ignored, true, cancelled));
                } else
#endif
                {
                    std::error_code statError;
                    available = fs::is_regular_file(path, statError) && static_cast<bool>(std::ifstream(path));
                }
            }
            result.push_back({path, fs::path(path).filename().string(), true, available, playlistSourceKey(path)});
        }
    }
    std::stable_sort(result.begin(), result.end(), [](const LibraryEntry& a, const LibraryEntry& b) {
        return lowerAscii(a.name) < lowerAscii(b.name);
    });
    return result;
}

PlaylistStore::LinkResult PlaylistStore::editLink(const std::string& path, bool remove) const {
    if (!remove && !validPlaylistPath(path)) return LinkResult::InvalidPath;
    const std::string key = playlistPathKey(path);
    if (!remove && playlistPathKey(fs::path(path).parent_path().string()) == playlistPathKey(root_))
        return LinkResult::AlreadyAdded;
    std::lock_guard lock(playlistLinksMutex);
    const std::string config = playlistLinksFile();
    std::vector<std::string> paths;
    if (!readPlaylistLinks(config, paths)) return LinkResult::WriteFailed;
    const auto found = std::find_if(paths.begin(), paths.end(), [&](const std::string& old) {
        return playlistPathKey(old) == key;
    });
    if (!remove && found != paths.end()) return LinkResult::AlreadyAdded;
    if (remove) {
        if (found == paths.end()) return LinkResult::Updated;
        std::erase_if(paths, [&](const std::string& entry) { return playlistPathKey(entry) == key; });
    } else {
        paths.push_back(path);
    }
    return writePlaylistLinks(config, paths) ? LinkResult::Updated : LinkResult::WriteFailed;
}

PlaylistStore::LinkResult PlaylistStore::pruneLinks(const std::vector<std::string>& movedToPrivate) const {
    const std::string config = playlistLinksFile();
    std::lock_guard lock(playlistLinksMutex);
    std::vector<std::string> paths;
    if (!readPlaylistLinks(config, paths)) return LinkResult::WriteFailed;
    std::vector<std::string> keys;
    for (const auto& path : movedToPrivate) keys.push_back(playlistPathKey(path));
    const size_t removed = std::erase_if(paths, [&](const std::string& path) {
        if (!validPlaylistPath(path)) return true;
        const std::string key = playlistPathKey(path);
        return std::any_of(keys.begin(), keys.end(), [&](const std::string& moved) {
            return key == moved || key.rfind(moved + "/", 0) == 0;
        });
    });
    return removed == 0 || writePlaylistLinks(config, paths) ? LinkResult::Updated : LinkResult::WriteFailed;
}

std::string PlaylistStore::renamePlayerFile(const std::string& path, const std::string& newName) const {
    const fs::path source(path);
    if (source.parent_path().lexically_normal() != fs::path(root_).lexically_normal() || !validPlaylistPath(path))
        return {};
    if (source.stem() == newName) return path;
    if (newName.find('/') != std::string::npos || !validPlaylistField(newName)) return {};
    fs::path name(newName);
    if (isPlaylistFile(newName)) name = name.stem();
    const std::string leaf = safePlaylistName(name.string());
    if (leaf.empty()) return {};
    const fs::path target = source.parent_path() / (leaf + source.extension().string());
    if (target == source) return path;
    return filecopy::renameNoReplace(path, target.string()) ? target.string() : std::string();
}

bool PlaylistStore::deletePlayerFile(const std::string& path) const {
    return fs::path(path).parent_path().lexically_normal() == fs::path(root_).lexically_normal() &&
           validPlaylistPath(path) && ::unlink(path.c_str()) == 0;
}

PlaylistStore::SaveResult PlaylistStore::save(const std::string& name, const std::vector<std::string>& tracks,
                                               bool append) const {
    if (append) {
        // The name is an existing file's exact stem.
        if (name.empty() || name.find('/') != std::string::npos || !validPlaylistField(name))
            return SaveResult::NameOrTracksRequired;
        return appendFile(root_ + "/" + name + ".m3u8", tracks);
    }
    std::vector<PlaylistEntry> entries;
    entries.reserve(tracks.size());
    for (const auto& track : tracks) entries.push_back({track, {}});
    return saveNew(name, entries);
}

PlaylistStore::SaveResult PlaylistStore::saveNew(const std::string& name, const std::vector<PlaylistEntry>& entries) const {
    const std::string path = pathFor(name);
    if (path.empty() || entries.empty()) return SaveResult::NameOrTracksRequired;
    if (isPrivatePlaylistPath(path)) return SaveResult::InvalidTracks;
    std::error_code ec;
    if (fs::exists(path, ec)) return SaveResult::AlreadyExists;
    if (ec) return SaveResult::WriteFailed;
    fs::create_directories(root_, ec);
    if (ec) return SaveResult::WriteFailed;
    return writePlaylist(path, entries, false);
}

PlaylistStore::SaveResult PlaylistStore::saveFile(const std::string& path, const std::vector<PlaylistEntry>& entries,
                                                  const PlaylistFileMetadata& metadata) const {
    if (entries.empty()) return SaveResult::NameOrTracksRequired;
    if (!validPlaylistPath(path)) return SaveResult::InvalidTracks;
    if (path.find("://") != std::string::npos) {
#ifdef PIXELVR_HAVE_MEDIA
        std::string content;
        const SaveResult result = serializePlaylist(path, entries, content, metadata);
        return result == SaveResult::Saved ? writeSharePlaylist(path, content) : result;
#else
        return SaveResult::WriteFailed;
#endif
    }
    std::error_code ec;
    const auto target = fs::canonical(path, ec);
    if (ec) return SaveResult::ReadFailed;
    if (isPrivatePlaylistPath(target.string())) return SaveResult::InvalidTracks;
    const auto status = fs::status(target, ec);
    if (ec || !fs::is_regular_file(status)) return SaveResult::ReadFailed;
    const mode_t mode = static_cast<mode_t>(status.permissions()) & 0777;
    if ((mode & 0222) == 0 || ::faccessat(AT_FDCWD, path.c_str(), W_OK, AT_EACCESS) != 0)
        return SaveResult::ReadOnly;
    std::string content;
    // Both the alias and the original should still play after saving a symlink.
    const bool sameDirectory = fs::equivalent(fs::path(path).parent_path(), target.parent_path(), ec);
    const SaveResult result = serializePlaylist(path, entries, content, metadata, sameDirectory);
    if (result != SaveResult::Saved) return result;
    return publishLocalFile(target.string(), content, true, mode);
}

PlaylistStore::SaveResult PlaylistStore::appendFile(const std::string& path, const std::vector<std::string>& tracks,
                                                    std::vector<PlaylistEntry>* saved) const {
    if (tracks.empty()) return SaveResult::NameOrTracksRequired;
    if (!validPlaylistPath(path)) return SaveResult::InvalidTracks;
    ParsedPlaylist current = readPlaylistFile(path);
    if (!current.ok) return SaveResult::ReadFailed;
    std::unordered_set<std::string> seen;
    for (const auto& entry : current.entries) seen.insert(entry.path);
    for (const auto& track : tracks) {
        if (track.empty() || !validPlaylistField(track)) return SaveResult::InvalidTracks;
        std::error_code ec;
        const std::string resolved = absoluteEntry(track) ? track : fs::absolute(track, ec).string();
        if (ec) return SaveResult::InvalidTracks;
        if (seen.insert(resolved).second) current.entries.push_back({resolved, {}});
    }
    const SaveResult result = saveFile(path, current.entries, current.metadata);
    if (saved) *saved = std::move(current.entries);
    return result == SaveResult::Saved ? SaveResult::Appended : result;
}
ParsedPlaylist PlaylistStore::load(const std::string& name) const { const auto p=pathFor(name); return p.empty()?ParsedPlaylist{}:readPlaylistFile(p); }
bool PlaylistStore::remove(const std::string& name) const { const auto p=pathFor(name); std::error_code ec; return !p.empty() && fs::remove(p,ec) && !ec; }
bool PlaylistStore::rename(const std::string& oldName,const std::string& newName) const {
    const auto a=pathFor(oldName), b=pathFor(newName); if(a.empty()||b.empty()||a==b) return false;
    std::error_code ec; if (fs::exists(b, ec) || ec) return false;
    fs::rename(a,b,ec); return !ec;
}
} // namespace pixelvr
