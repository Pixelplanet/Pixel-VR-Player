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

constexpr const char* kHeader = "pixelvr-folder-prefs\t2";     // key, server hash, scope hash, sort, rev, view
constexpr const char* kHeaderV1 = "pixelvr-folder-prefs\t1";   // key, sort, rev, view (no scope hashes)
constexpr std::chrono::milliseconds kSaveSettle{400};  // a row of clicks becomes one write

// The FNV-1a hash the key and the scope hashes use.
uint64_t fnv1a(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hexHash(uint64_t h) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string lowered(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The default port of a share protocol, as smb_credentials.cpp's defaultPortOf() has it (0 for SMB:
// its scope key always carries port 0).
int scopeDefaultPort(const std::string& protocol) {
    if (protocol == "sftp") return 22;
    if (protocol == "dav") return 80;
    if (protocol == "davs") return 443;
    return 0;
}

// The scope keys of a share address, built as smb_credentials.cpp's scopeKey() builds them
// (protocol://host:port, plus /share for SMB): what a vault share covers is matched on these, so a
// share that becomes a vault share can take its folders' entries out of the plain file. Empty for
// an address that is not a share address (a local path, a web URL, a special page). The host is read
// as an address reads it (parseAddress): no IPv6 brackets, no port typed into the host field — the
// share form stores the host as typed, brackets and all.
void scopeKeysOf(const std::string& protocol, const std::string& host, const std::string& share, int port,
                 std::string& server, std::string& scope) {
    server.clear();
    scope.clear();
    if (protocol != "smb" && protocol != "sftp" && protocol != "dav" && protocol != "davs") return;
    std::string h = host;
    int hostPort = 0;
    if (!h.empty() && h.front() == '[') {
        const std::size_t close = h.find(']');
        if (close != std::string::npos) {
            if (close + 1 < h.size() && h[close + 1] == ':') hostPort = std::atoi(h.c_str() + close + 2);
            h = h.substr(1, close - 1);
        }
    } else {
        const std::size_t colon = h.rfind(':');
        if (colon != std::string::npos && h.find(':') == colon) {
            hostPort = std::atoi(h.c_str() + colon + 1);
            h = h.substr(0, colon);
        }
    }
    const int effPort = port > 0 ? port : (hostPort > 0 ? hostPort : scopeDefaultPort(protocol));
    server = protocol + "://" + lowered(h) + ":" + std::to_string(protocol == "smb" ? 0 : effPort);
    scope = server;
    if (protocol == "smb" && !share.empty()) scope += "/" + lowered(share);
}

// A folder address with nothing private left in it, and the scope keys of its share (if any).
struct NormalizedFolder {
    std::string address;  // what the key hashes: no login (user / password before "@"), no token or
                         // other query of a web URL, no default port, the host lower case
    std::string server;   // the server scope key ("" when the address is not a share address)
    std::string scope;    // the share scope key (SMB: with the share, the path's first part)
};

// Local paths are only tidied lexically (no disk access here).
NormalizedFolder normalizeFolder(const std::string& folder) {
    NormalizedFolder r;
    std::string s = folder;
    while (s.size() > 1 && s.back() == '/') {
        if (s.size() >= 3 && s.compare(s.size() - 3, 3, "://") == 0) break;  // ("smb://" stays)
        s.pop_back();
    }
    const std::size_t scheme = s.find("://");
    if (scheme == std::string::npos) {
        if (s.empty()) return r;
        std::string normal = std::filesystem::path(s).lexically_normal().string();
        if (normal.empty()) normal = s;
        while (normal.size() > 1 && normal.back() == '/') normal.pop_back();
        r.address = normal;
        return r;
    }
    const std::string proto = lowered(s.substr(0, scheme));
    std::string out = proto + "://";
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
    host = lowered(host);
    int defaultPort = 0;
    if (proto == "sftp") defaultPort = 22;
    else if (proto == "dav" || proto == "http") defaultPort = 80;
    else if (proto == "davs" || proto == "https") defaultPort = 443;
    else if (proto == "smb") defaultPort = 445;
    else if (proto == "ftp") defaultPort = 21;
    out += host;
    if (port > 0 && port != defaultPort) out += ":" + std::to_string(port);
    if (proto == "smb" || proto == "sftp" || proto == "dav" || proto == "davs") {
        // The share is the path's first part (SMB only; SFTP / WebDAV are scoped by server and port).
        std::string share;
        const std::size_t b = path.find_first_not_of('/');
        if (b != std::string::npos) {
            const std::size_t e = path.find('/', b);
            share = path.substr(b, e == std::string::npos ? e : e - b);
        }
        scopeKeysOf(proto, host, proto == "smb" ? share : std::string(), port, r.server, r.scope);
    }
    // A real web URL can carry a token in its query or fragment: it stays out of the key. The
    // player's own addresses (smb / sftp / dav / davs) hold raw names ("#" and "?" are legal name
    // characters there, and no query exists), so their path is kept whole.
    if (proto == "http" || proto == "https") {
        const std::size_t query = path.find_first_of("?#");
        if (query != std::string::npos) path = path.substr(0, query);  // tokens and the like stay out
    }
    out += path;
    r.address = out;
    return r;
}

bool isHexKey(const std::string& k) {
    if (k.size() != 16) return false;
    for (char c : k) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

// A scope hash column: "-" for none, else 16 hex characters.
bool parseHash(const std::string& f, uint64_t& out) {
    if (f == "-") {
        out = 0;
        return true;
    }
    if (!isHexKey(f)) return false;
    try {
        out = std::stoull(f, nullptr, 16);
        return true;
    } catch (const std::exception&) {
        return false;
    }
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
    // FNV-1a over the normalized address: the file holds no readable name, login or token.
    return hexHash(fnv1a(normalizeFolder(folder).address));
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
    changed_ = false;
    newestKey_.clear();
    nextSeq_ = 1;
    std::ifstream in(filePath_);
    if (!in.is_open()) return;
    std::string line;
    if (!std::getline(in, line)) return;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    int fields = 0;
    if (line == kHeader) fields = 6;        // v2: with the scope hashes
    else if (line == kHeaderV1) fields = 4;  // v1: without them (never matched by forgetVaultShare)
    else return;  // a broken file is ignored, not partly believed
    // Valid lines, in file order (the file is written newest first).
    std::vector<std::pair<std::string, Entry>> rows;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f;
        std::size_t at = 0;
        for (;;) {
            const std::size_t tab = line.find('\t', at);
            f.push_back(line.substr(at, tab == std::string::npos ? tab : tab - at));
            if (tab == std::string::npos) break;
            at = tab + 1;
        }
        if (static_cast<int>(f.size()) != fields || !isHexKey(f[0])) continue;
        uint64_t serverHash = 0, scopeHash = 0;
        if (fields == 6) {
            if (!parseHash(f[1], serverHash) || !parseHash(f[2], scopeHash)) continue;
        }
        // key \t [server \t scope \t] sort \t rev \t view
        const std::size_t col = fields == 6 ? 3 : 1;  // the sort column
        if (f[col + 1] != "0" && f[col + 1] != "1") continue;
        try {
            Entry e;
            e.pref.sort = std::stoi(f[col]);
            e.pref.rev = std::stoi(f[col + 1]) != 0;
            e.pref.view = std::stoi(f[col + 2]);
            e.serverHash = serverHash;
            e.scopeHash = scopeHash;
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
    if (!rows.empty()) newestKey_ = rows.front().first;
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
    if (priv) {
        // Memory only: the use order of the plain file must not move for a private folder.
        it->second.seq = nextSeq_++;
        return it->second.pref;
    }
    if (key != newestKey_) {
        // The use order is part of what the file remembers (newest first): a folder used now moves
        // to the front, so the change is written like any other (the least recently used go first).
        it->second.seq = nextSeq_++;
        newestKey_ = key;
        markChangedLocked();
    }
    return it->second.pref;
}

void FolderPrefs::setOrder(const std::string& folder, int sort, bool rev) {
    if (folder.empty()) return;
    const NormalizedFolder nf = normalizeFolder(folder);
    const std::string key = hexHash(fnv1a(nf.address));
    const bool priv = privateTest_(folder);
    std::lock_guard<std::mutex> lk(mutex_);
    ensureLoadedLocked();
    auto& map = priv ? privateEntries_ : entries_;
    const auto it = map.find(key);
    Pref p = it != map.end() ? it->second.pref : Pref{};
    p.sort = ((sort % 3) + 3) % 3;
    p.rev = rev;
    if (p.sort == 0 && !p.rev && p.view < 0) {
        if (it != map.end()) {
            map.erase(it);  // back at the default: no entry to remember
            if (!priv && key == newestKey_) newestKey_.clear();
        }
    } else {
        Entry& e = map[key];
        e.pref = p;
        e.seq = nextSeq_++;
        if (!priv) {
            newestKey_ = key;
            e.serverHash = nf.server.empty() ? 0 : fnv1a(nf.server);
            e.scopeHash = nf.scope.empty() ? 0 : fnv1a(nf.scope);
        }
    }
    pruneLocked();
    if (!priv) markChangedLocked();
}

void FolderPrefs::setView(const std::string& folder, int view) {
    if (folder.empty()) return;
    const NormalizedFolder nf = normalizeFolder(folder);
    const std::string key = hexHash(fnv1a(nf.address));
    const bool priv = privateTest_(folder);
    std::lock_guard<std::mutex> lk(mutex_);
    ensureLoadedLocked();
    auto& map = priv ? privateEntries_ : entries_;
    const auto it = map.find(key);
    Pref p = it != map.end() ? it->second.pref : Pref{};
    p.view = (view >= 0 && view <= 2) ? view : -1;
    if (p.sort == 0 && !p.rev && p.view < 0) {
        if (it != map.end()) {
            map.erase(it);
            if (!priv && key == newestKey_) newestKey_.clear();
        }
    } else {
        Entry& e = map[key];
        e.pref = p;
        e.seq = nextSeq_++;
        if (!priv) {
            newestKey_ = key;
            e.serverHash = nf.server.empty() ? 0 : fnv1a(nf.server);
            e.scopeHash = nf.scope.empty() ? 0 : fnv1a(nf.scope);
        }
    }
    pruneLocked();
    if (!priv) markChangedLocked();
}

void FolderPrefs::forgetPrivate() {
    std::lock_guard<std::mutex> lk(mutex_);
    privateEntries_.clear();
}

void FolderPrefs::forgetVaultShare(const std::string& protocol, const std::string& host,
                                   const std::string& share, int port) {
    std::string server, scope;
    scopeKeysOf(protocol, host, share, port, server, scope);
    if (server.empty()) return;  // not a share address: nothing to match
    const uint64_t serverHash = fnv1a(server);
    const uint64_t scopeHash = fnv1a(scope);
    // A whole-server SMB share (no share name) covers every share of that server; an SFTP / WebDAV
    // share always covers its whole server and port (scope == server there).
    const bool wholeServer = protocol != "smb" || share.empty();
    std::lock_guard<std::mutex> lk(mutex_);
    ensureLoadedLocked();
    bool erased = false;
    for (auto it = entries_.begin(); it != entries_.end();) {
        const Entry& e = it->second;
        const bool hit = (e.scopeHash != 0 && e.scopeHash == scopeHash) ||
                         (wholeServer && e.serverHash != 0 && e.serverHash == serverHash);
        if (hit) {
            if (it->first == newestKey_) newestKey_.clear();
            it = entries_.erase(it);
            erased = true;
        } else {
            ++it;
        }
    }
    if (erased) markChangedLocked();  // the file is written without them
}

void FolderPrefs::pruneLocked() {
    // The least recently used go first, at the limit and on every change (the file stays small).
    while (entries_.size() > kMaxEntries) {
        auto oldest = entries_.begin();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.seq < oldest->second.seq) oldest = it;
        }
        if (oldest->first == newestKey_) newestKey_.clear();
        entries_.erase(oldest);
    }
}

void FolderPrefs::markChangedLocked() {
    dirty_ = true;
    changed_ = true;
    scheduleSaveLocked();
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
        out += r->second.serverHash ? hexHash(r->second.serverHash) : "-";
        out += '\t';
        out += r->second.scopeHash ? hexHash(r->second.scopeHash) : "-";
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
        dirty_ = true;  // retried by the next saveNow() (the way out) or the next change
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
        // changed_, not dirty_: after a failed write the worker waits for the next change instead
        // of retrying every 400 ms forever (a full disk would warn again and again).
        cv_.wait(lk, [this] { return stopWorker_ || changed_; });
        if (stopWorker_) break;
        // Let a row of clicks settle into one write.
        while (!stopWorker_ &&
               cv_.wait_for(lk, kSaveSettle) == std::cv_status::no_timeout) {
        }
        if (stopWorker_) break;
        changed_ = false;
        if (!dirty_) continue;
        dirty_ = false;
        const std::string content = serializeLocked();
        lk.unlock();
        const bool ok = writeFileContent(filePath_, content);
        lk.lock();
        if (!ok) {
            PIXELVR_LOG_WARN("Could not save the folder choices");
            dirty_ = true;  // kept for saveNow() (the way out); the worker waits for the next change
        }
    }
}

}  // namespace pixelvr
