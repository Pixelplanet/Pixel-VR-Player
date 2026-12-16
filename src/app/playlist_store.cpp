#include "app/playlist_store.hpp"

#include "app/vault_manager.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <system_error>

namespace pixelvr {
namespace fs = std::filesystem;
namespace {
std::string trim(std::string s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}
bool absoluteEntry(const std::string& p) {
    return (!p.empty() && p[0] == '/') || p.find("://") != std::string::npos;
}
std::string resolve(const std::string& base, const std::string& entry) {
    if (absoluteEntry(entry)) return entry;
    if (base.find("://") != std::string::npos) {
        const auto slash = base.find_last_of('/');
        return (slash == std::string::npos ? base + "/" : base.substr(0, slash + 1)) + entry;
    }
    return (fs::path(base) / fs::path(entry)).lexically_normal().string();
}
std::string playlistBase(const std::string& path) {
    if (path.find("://") != std::string::npos) return path;
    return fs::path(path).parent_path().string();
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
        return VaultManager::isPrivatePath(p) || p.find(".pvrv") != std::string::npos;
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
    const bool pls = std::any_of(lines.begin(), lines.end(), [](const std::string& l) { return l == "[playlist]"; });
    std::string pendingTitle;
    if (pls) {
        std::map<int, std::string> files, titles;
        for (const auto& line : lines) {
            if (line.empty() || line[0] == '[' || line[0] == ';') continue;
            const auto eq = line.find('='); if (eq == std::string::npos) continue;
            const std::string key = line.substr(0,eq), val = line.substr(eq+1);
            for (const char* prefix : {"File", "Title"}) if (key.rfind(prefix,0)==0) {
                try { int n = std::stoi(key.substr(std::char_traits<char>::length(prefix))); if (n > 0) (std::string(prefix)=="File" ? files : titles)[n]=val; } catch (...) {}
            }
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
    result.ok = !result.entries.empty() || std::any_of(lines.begin(),lines.end(),[](const auto& l){return l=="#EXTM3U" || l=="[playlist]";});
    return result;
}

ParsedPlaylist readPlaylistFile(const std::string& path) {
    if (path.find("://") != std::string::npos) return {};
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::string text((std::istreambuf_iterator<char>(in)), {});
    return parsePlaylist(text, playlistBase(path));
}

bool writePlaylistFile(const std::string& path, const std::vector<std::string>& tracks) {
    if (playlistContainsVaultPath(tracks)) return false;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "#EXTM3U\n";
    for (const auto& track : tracks) out << track << '\n';
    return out.good();
}

PlaylistStore::PlaylistStore(std::string root) : root_(std::move(root)) {
    if (root_.empty()) { const char* home = std::getenv("HOME"); root_ = std::string(home ? home : ".") + "/.config/pixelvr/playlists"; }
}
std::string PlaylistStore::pathFor(const std::string& name) const { const auto safe=safePlaylistName(name); return safe.empty()?std::string():root_+"/"+safe+".m3u8"; }
std::vector<std::string> PlaylistStore::names() const {
    std::vector<std::string> out; std::error_code ec;
    for (fs::directory_iterator it(root_,ec), end; !ec && it!=end; it.increment(ec)) if (it->is_regular_file(ec) && it->path().extension()==".m3u8") out.push_back(it->path().stem().string());
    std::sort(out.begin(),out.end()); return out;
}
bool PlaylistStore::save(const std::string& name,const std::vector<std::string>& tracks) const {
    const auto p=pathFor(name); if(p.empty() || tracks.empty() || playlistContainsVaultPath(tracks)) return false;
    std::error_code ec; fs::create_directories(root_,ec); return !ec && writePlaylistFile(p,tracks);
}
ParsedPlaylist PlaylistStore::load(const std::string& name) const { const auto p=pathFor(name); return p.empty()?ParsedPlaylist{}:readPlaylistFile(p); }
bool PlaylistStore::remove(const std::string& name) const { const auto p=pathFor(name); std::error_code ec; return !p.empty() && fs::remove(p,ec) && !ec; }
bool PlaylistStore::rename(const std::string& oldName,const std::string& newName) const {
    const auto a=pathFor(oldName), b=pathFor(newName); if(a.empty()||b.empty()||a==b) return false;
    std::error_code ec; fs::rename(a,b,ec); return !ec;
}
} // namespace pixelvr
