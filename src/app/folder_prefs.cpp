#include "app/folder_prefs.hpp"

#include "app/vault_manager.hpp"
#include "util/file_copy.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

namespace pixelvr {

namespace {

constexpr const char* kHeader = "pixelvr-folder-prefs\t1";
constexpr std::chrono::milliseconds kSaveSettle{400};  // a row of clicks becomes one write

// The address of a folder with nothing private left in it: no login (user / password before "@"),
// no token or other query, no default port, the host lower case (DNS is not case sensitive).
// Local paths are only tidied lexically (no disk access here).
std::string normalizeFolder(const std::string& folder) {
    std::string s = folder;
    while (s.size() > 1 && s.back() == '/') {
        if (s.size() >= 3 && s.compare(s.size() - 3, 3, "://") == 0) break;  // ("smb://" stays)
        s.pop_back();
    }
    const std::size_t scheme = s.find("://");
    if (scheme == std::string::npos) {
        if (s.empty()) return s;
        std::string normal = std::filesystem::path(s).lexically_normal().string();
        if (normal.empty()) normal = s;
        while (normal.size() > 1 && normal.back() == '/') normal.pop_back();
        return normal;
    }
    std::string out = s.substr(0, scheme);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    out += "://";
    std::string rest = s.substr(scheme + 3);
    const std::size_t slash = rest.find('/');
    std::string auth = rest.substr(0, slash);
    std::string path = slash == std::string::npos ? std::string() : rest.substr(slash);
    const std::size_t at = auth.rfind('@');
    if (at != std::string::npos) auth = auth.substr(at + 1);  // the login never reaches the key
    std::string host = auth;
    int port = 0;
    const std::size_t colon = auth.rfind(':');
    if (colon != std::string::npos && auth.find(']', colon) == std::string::npos) {
        port = std::atoi(auth.c_str() + colon + 1);
        host = auth.substr(0, colon);
    }
    if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    int defaultPort = 0;
    if (out == "sftp://") defaultPort = 22;
    else if (out == "dav://" || out == "http://") defaultPort = 80;
    else if (out == "davs://" || out == "https://") defaultPort = 443;
    else if (out == "smb://") defaultPort = 445;
    else if (out == "ftp://") defaultPort = 21;
    out += host;
    if (port > 0 && port != defaultPort) out += ":" + std::to_string(port);
    const std::size_t query = path.find_first_of("?#");
    if (query != std::string::npos) path = path.substr(0, query);  // tokens and the like stay out
    out += path;
    return out;
}

bool isHexKey(const std::string& k) {
    if (k.size() != 16) return false;
    for (char c : k) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

}  // namespace

FolderPrefs& FolderPrefs::instance() {
    static FolderPrefs s_instance;
    return s_instance;
}

std::string FolderPrefs::defaultFilePath() {
    const char* home = std::getenv("HOME");
    return std::string(home != nullptr ? home : ".") + "/.config/pixelvr/folder_prefs.tsv";
}

FolderPrefs::FolderPrefs(std::string filePath, std::function<bool(const std::string&)> privateTest)
    : filePath_(std::move(filePath)), privateTest_(std::move(privateTest)) {
    if (filePath_.empty()) filePath_ = defaultFilePath();
    if (!privateTest_) privateTest_ = [](const std::string& p) { return VaultManager::isPrivatePath(p); };
}

FolderPrefs::~FolderPrefs() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stopWorker_ = true;
    }
    cv_.notify_one();
    if (worker_.joinable()) worker_.join();
    saveNow();  // what came in during the last write (a small file, on the way out)
}

std::string FolderPrefs::keyFor(const std::string& folder) {
    if (folder.empty()) return {};
    const std::string normal = normalizeFolder(folder);
    // FNV-1a over the normalized address: the file holds no readable name, login or token.
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char c : normal) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

void FolderPrefs::load() {
    std::lock_guard<std::mutex> lk(mutex_);
    loadLocked();
    // The writer thread starts here (App::init), not on the first click in the frame loop.
    if (!worker_.joinable()) worker_ = std::thread([this] { workerMain(); });
}

void FolderPrefs::ensureLoadedLocked() {
    if (!loaded_) loadLocked();
}

void FolderPrefs::loadLocked() {
    entries_.clear();
    loaded_ = true;
    dirty_ = false;
    nextSeq_ = 1;
    std::ifstream in(filePath_);
    if (!in.is_open()) return;
    std::string line;
    if (!std::getline(in, line)) return;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != kHeader) return;  // a broken file is ignored, not partly believed
    // Valid lines, in file order (the file is written newest first).
    std::vector<std::pair<std::string, Entry>> rows;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // key \t sort \t rev \t view
        std::vector<std::string> f;
        std::size_t at = 0;
        for (;;) {
            const std::size_t tab = line.find('\t', at);
            f.push_back(line.substr(at, tab == std::string::npos ? tab : tab - at));
            if (tab == std::string::npos) break;
            at = tab + 1;
        }
        if (f.size() != 4 || !isHexKey(f[0])) continue;
        if (f[2] != "0" && f[2] != "1") continue;
        try {
            Entry e;
            e.pref.sort = std::stoi(f[1]);
            e.pref.rev = std::stoi(f[2]) != 0;
            e.pref.view = std::stoi(f[3]);
            if (e.pref.sort < 0 || e.pref.sort > 2 || e.pref.view < -1 || e.pref.view > 2) continue;
            rows.emplace_back(f[0], e);
        } catch (const std::exception&) {
            continue;  // a malformed line is skipped, the rest is still read
        }
    }
    // The first line is the most recently used: it gets the highest sequence number.
    for (std::size_t i = 0; i < rows.size(); ++i) {
        rows[i].second.seq = rows.size() - i;
        entries_[rows[i].first] = rows[i].second;
    }
    nextSeq_ = rows.size() + 1;
}

FolderPrefs::Pref FolderPrefs::prefFor(const std::string& folder) {
    if (folder.empty()) return {};
    const std::string key = keyFor(folder);
    const bool priv = privateTest_(folder);
    std::lock_guard<std::mutex> lk(mutex_);
    ensureLoadedLocked();
    auto& map = priv ? privateEntries_ : entries_;
    const auto it = map.find(key);
    if (it == map.end()) return {};
    it->second.seq = nextSeq_++;  // the use counts for the pruning order
    return it->second.pref;
}

void FolderPrefs::setOrder(const std::string& folder, int sort, bool rev) {
    if (folder.empty()) return;
    const std::string key = keyFor(folder);
    const bool priv = privateTest_(folder);
    std::lock_guard<std::mutex> lk(mutex_);
    ensureLoadedLocked();
    auto& map = priv ? privateEntries_ : entries_;
    const auto it = map.find(key);
    Pref p = it != map.end() ? it->second.pref : Pref{};
    p.sort = ((sort % 3) + 3) % 3;
    p.rev = rev;
    if (p.sort == 0 && !p.rev && p.view < 0) {
        if (it != map.end()) map.erase(it);  // back at the default: no entry to remember
    } else {
        Entry& e = map[key];
        e.pref = p;
        e.seq = nextSeq_++;
    }
    pruneLocked();
    if (!priv) {
        dirty_ = true;
        scheduleSaveLocked();
    }
}

void FolderPrefs::setView(const std::string& folder, int view) {
    if (folder.empty()) return;
    const std::string key = keyFor(folder);
    const bool priv = privateTest_(folder);
    std::lock_guard<std::mutex> lk(mutex_);
    ensureLoadedLocked();
    auto& map = priv ? privateEntries_ : entries_;
    const auto it = map.find(key);
    Pref p = it != map.end() ? it->second.pref : Pref{};
    p.view = (view >= 0 && view <= 2) ? view : -1;
    if (p.sort == 0 && !p.rev && p.view < 0) {
        if (it != map.end()) map.erase(it);
    } else {
        Entry& e = map[key];
        e.pref = p;
        e.seq = nextSeq_++;
    }
    pruneLocked();
    if (!priv) {
        dirty_ = true;
        scheduleSaveLocked();
    }
}

void FolderPrefs::forgetPrivate() {
    std::lock_guard<std::mutex> lk(mutex_);
    privateEntries_.clear();
}

void FolderPrefs::pruneLocked() {
    // The least recently used go first, at the limit and on every change (the file stays small).
    while (entries_.size() > kMaxEntries) {
        auto oldest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.seq < oldest->second.seq) oldest = it;
        }
        entries_.erase(oldest);
    }
}

std::string FolderPrefs::serializeLocked() {
    pruneLocked();
    std::vector<const std::pair<const std::string, Entry>*> rows;
    rows.reserve(entries_.size());
    for (const auto& kv : entries_) rows.push_back(&kv);
    std::sort(rows.begin(), rows.end(),
              [](const auto* a, const auto* b) { return a->second.seq > b->second.seq; });  // newest first
    std::string out = kHeader;
    out += '\n';
    for (const auto* r : rows) {
        out += r->first;
        out += '\t';
        out += std::to_string(r->second.pref.sort);
        out += '\t';
        out += r->second.pref.rev ? '1' : '0';
        out += '\t';
        out += std::to_string(r->second.pref.view);
        out += '\n';
    }
    return out;
}

bool FolderPrefs::writeFileContent(const std::string& path, const std::string& content) {
    // Replaces `path` in one step, readable for the user only (like the other private files there).
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::string temp;
    const int fd = filecopy::openUniqueTemp(path, temp, 0600);
    if (fd < 0) return false;
    bool ok = true;
    for (std::size_t at = 0; ok && at < content.size();) {
        const ssize_t put = ::write(fd, content.data() + at, content.size() - at);
        if (put < 0 && errno == EINTR) continue;
        ok = put > 0;
        if (ok) at += static_cast<std::size_t>(put);
    }
    ok = ::fsync(fd) == 0 && ok;
    ok = ::close(fd) == 0 && ok;
    ok = ok && ::rename(temp.c_str(), path.c_str()) == 0;
    if (!ok) ::unlink(temp.c_str());
    return ok;
}

bool FolderPrefs::saveNow() {
    std::string content;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        ensureLoadedLocked();
        if (!dirty_) return true;
        dirty_ = false;
        content = serializeLocked();
    }
    if (!writeFileContent(filePath_, content)) {
        PIXELVR_LOG_WARN("Could not save the folder choices");
        std::lock_guard<std::mutex> lk(mutex_);
        dirty_ = true;
        return false;
    }
    return true;
}

bool FolderPrefs::dirty() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return dirty_;
}

std::size_t FolderPrefs::size() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return entries_.size() + privateEntries_.size();
}

void FolderPrefs::scheduleSaveLocked() {
    if (!worker_.joinable()) worker_ = std::thread([this] { workerMain(); });
    cv_.notify_one();
}

void FolderPrefs::workerMain() {
    std::unique_lock<std::mutex> lk(mutex_);
    while (!stopWorker_) {
        cv_.wait(lk, [this] { return stopWorker_ || dirty_; });
        if (stopWorker_) break;
        // Let a row of clicks settle into one write.
        while (!stopWorker_ &&
               cv_.wait_for(lk, kSaveSettle) == std::cv_status::no_timeout) {
        }
        if (stopWorker_) break;
        if (!dirty_) continue;
        dirty_ = false;
        const std::string content = serializeLocked();
        lk.unlock();
        if (!writeFileContent(filePath_, content)) {
            PIXELVR_LOG_WARN("Could not save the folder choices");
            lk.lock();
            dirty_ = true;
            continue;
        }
        lk.lock();
    }
}

}  // namespace pixelvr
