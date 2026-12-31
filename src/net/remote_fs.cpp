#include "net/remote_fs.hpp"

#include "media/jpeg_orientation.hpp"
#include "media/picture_decoder.hpp"
#include "net/smb_credentials.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <chrono>
#include <mutex>
#include <strings.h>
#include <thread>

#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef PIXELVR_HAVE_LIBSSH
#include <libssh/libssh.h>
#include <libssh/sftp.h>
#endif
#ifdef PIXELVR_HAVE_CURL
#include <curl/curl.h>
#endif

namespace pixelvr {

const char* const kRemoteLoginError = "authentication failed (check the user name and password)";
namespace {
// What a WebDAV open or read ended by its `cancelled` says.
const char* const kRemoteCancelled = "stopped";
}  // namespace
const char* const kRemotePermissionError = "access denied (no permission)";
const char* const kRemoteNotFoundError = "not found";

namespace {

// HTTP 403: a refused login, or a folder / file the login may not open (the facade tells which).
const char* const kRemoteForbidden = "forbidden";

[[maybe_unused]] int defaultPort(const std::string& protocol) {
    if (protocol == "sftp") return 22;
    if (protocol == "dav") return 80;
    return 443;
}

}  // namespace

std::string urlDecode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            out += static_cast<char>(std::stoi(in.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

std::string urlEncodePath(const std::string& in) {
    std::string out;
    for (const unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            out += static_cast<char>(c);
        } else {
            char b[4];
            std::snprintf(b, sizeof(b), "%%%02X", c);
            out += b;
        }
    }
    return out;
}

namespace {

SmbShare credentialsFor(const RemoteUri& u) {
    SmbShare s;
    SmbCredentialsManager::instance().findRemote(u.protocol, u.host, u.port, s);
    return s;
}

[[maybe_unused]] std::string serverKey(const RemoteUri& u, const SmbShare& cred) {
    return u.protocol + "|" + cred.username + "@" + u.host + ":" + std::to_string(u.port ? u.port : defaultPort(u.protocol));
}

}  // namespace

bool parseRemoteUri(const std::string& uri, RemoteUri& out) {
    const size_t sch = uri.find("://");
    if (sch == std::string::npos) return false;
    out = RemoteUri{};
    out.protocol = uri.substr(0, sch);
    if (out.protocol != "sftp" && out.protocol != "dav" && out.protocol != "davs" && out.protocol != "http" &&
        out.protocol != "https") {
        return false;
    }
    if (out.protocol == "http" || out.protocol == "https") out.url = uri;
    const size_t slash = uri.find('/', sch + 3);
    std::string authority = uri.substr(sch + 3, slash == std::string::npos ? std::string::npos : slash - sch - 3);
    out.path = slash == std::string::npos ? "/" : uri.substr(slash);
    std::string hostPart = authority;
    const size_t at = hostPart.rfind('@');
    if (at != std::string::npos) hostPart = hostPart.substr(at + 1);
    const size_t colon = hostPart.rfind(':');
    if (colon != std::string::npos && hostPart.find(']', colon) == std::string::npos) {
        out.port = std::atoi(hostPart.c_str() + colon + 1);
        hostPart = hostPart.substr(0, colon);
    }
    if (hostPart.size() > 1 && hostPart.front() == '[' && hostPart.back() == ']') {
        hostPart = hostPart.substr(1, hostPart.size() - 2);
    }
    out.host = hostPart;
    return !out.host.empty();
}

std::string remoteParent(const std::string& uri) {
    const size_t sch = uri.find("://");
    if (sch == std::string::npos) return "";
    const size_t slash = uri.find('/', sch + 3);
    if (slash == std::string::npos) return "";
    std::string u = uri;
    while (u.size() > slash + 1 && u.back() == '/') u.pop_back();
    if (u.size() <= slash + 1) return "";  // the server root
    const size_t cut = u.find_last_of('/');
    return cut <= slash ? u.substr(0, slash + 1) : u.substr(0, cut);
}

// ------------------------------------------------------------------ SFTP --
#ifdef PIXELVR_HAVE_LIBSSH
namespace {

constexpr int kSftpDepth = 24;
constexpr size_t kSftpMaxRead = 128u << 10;
constexpr int kSftpSmallDepth = 8;               // small reads (thumbnails): at most 8 x 64 KiB ahead
constexpr size_t kSftpSmallRead = 64u << 10;
constexpr long kSftpSmallReadTimeoutSec = 4;

void sshInitOnce() {
    static std::once_flag once;
    std::call_once(once, [] { ssh_init(); });
}

struct SshConn {
    ssh_session session = nullptr;
    sftp_session sftp = nullptr;
    std::mutex mutex;  // sftp sessions take one caller at a time

    ~SshConn() {
        if (sftp) sftp_free(sftp);
        if (session) {
            ssh_disconnect(session);
            ssh_free(session);
        }
    }
};

std::string knownHostsPath() {
    const char* home = std::getenv("HOME");
    const std::string dir = std::string(home ? home : ".") + "/.config/pixelvr";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir + "/known_hosts";
}

// Host keys of vault servers, in memory only: the first one seen this session is trusted, a
// different one later is refused (as a changed key in known_hosts is).
bool checkSessionHostKey(ssh_session s, const std::string& host, int port, std::string& err) {
    static std::mutex mu;
    static std::map<std::string, std::string> pinned;  // "host:port" -> SHA-256 of the key
    ssh_key key = nullptr;
    if (ssh_get_server_publickey(s, &key) != SSH_OK || key == nullptr) {
        err = "host key check failed";  // (libssh's text may name the server)
        return false;
    }
    unsigned char* hash = nullptr;
    size_t hlen = 0;
    const int rc = ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &hlen);
    ssh_key_free(key);
    if (rc != 0 || hash == nullptr) {
        err = "host key check failed";
        return false;
    }
    const std::string fp(reinterpret_cast<const char*>(hash), hlen);
    ssh_clean_pubkey_hash(&hash);
    std::string id = host;
    std::transform(id.begin(), id.end(), id.begin(), ::tolower);
    id += ":" + std::to_string(port);
    std::lock_guard<std::mutex> l(mu);
    const auto it = pinned.find(id);
    if (it == pinned.end()) {
        pinned.emplace(id, fp);
        return true;
    }
    if (it->second != fp) {
        err = "the server's host key changed";  // (a vault server: never named)
        return false;
    }
    return true;
}

std::shared_ptr<SshConn> sshConnect(const RemoteUri& u, const SmbShare& cred, std::string& err) {
    sshInitOnce();
    auto conn = std::make_shared<SshConn>();
    conn->session = ssh_new();
    if (!conn->session) {
        err = "cannot create SSH session";
        return nullptr;
    }
    ssh_session s = conn->session;
    const int port = u.port ? u.port : 22;
    const long timeout = 15;
    ssh_options_set(s, SSH_OPTIONS_HOST, u.host.c_str());
    ssh_options_set(s, SSH_OPTIONS_PORT, &port);
    ssh_options_set(s, SSH_OPTIONS_TIMEOUT, &timeout);
    if (!cred.username.empty()) ssh_options_set(s, SSH_OPTIONS_USER, cred.username.c_str());
    // A vault server's host key never goes into the known_hosts file (that would name the server
    // outside the vault): it is checked against the one seen first this session instead. (The host
    // arrives without its IPv6 brackets; the address check needs them back, as the addresses the
    // browser builds carry them.)
    const std::string hostUri = u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host;
    const bool vaultServer = SmbCredentialsManager::isVaultShareUri("sftp://" + hostUri + ":" + std::to_string(port));
    const std::string kh = vaultServer ? std::string("/dev/null") : knownHostsPath();
    // How errors name the server: never by its name for a vault server (they end up in the log and
    // in messages on screen).
    const std::string who = vaultServer ? std::string("the server") : u.host;
    ssh_options_set(s, SSH_OPTIONS_KNOWNHOSTS, kh.c_str());
    if (const char* home = std::getenv("HOME")) {
        for (const char* name : {"id_rsa", "id_ecdsa", "id_ed25519"}) {
            const std::string key = std::string(home) + "/.ssh/" + name;
            if (access(key.c_str(), R_OK) == 0) ssh_options_set(s, SSH_OPTIONS_ADD_IDENTITY, key.c_str());
        }
    }
    if (ssh_connect(s) != SSH_OK) {
        // (libssh's own text repeats the name, e.g. "Timeout connecting to nas.home": left out.)
        err = vaultServer ? std::string("cannot connect to the server")
                          : std::string("cannot connect to ") + who + ": " + ssh_get_error(s);
        return nullptr;
    }
    if (vaultServer) {
        if (!checkSessionHostKey(s, u.host, port, err)) return nullptr;
    } else switch (ssh_session_is_known_server(s)) {
        case SSH_KNOWN_HOSTS_OK:
            break;
        case SSH_KNOWN_HOSTS_CHANGED:
        case SSH_KNOWN_HOSTS_OTHER:
            err = "host key changed for " + u.host;
            return nullptr;
        case SSH_KNOWN_HOSTS_ERROR:
            err = std::string("host key check failed: ") + ssh_get_error(s);
            return nullptr;
        default:  // first contact: trust and remember
            if (ssh_session_update_known_hosts(s) != SSH_OK) {
                PIXELVR_LOG_WARN("SFTP: could not store the host key of %s", log::shown(u.host).c_str());
            }
            break;
    }
    int rc = ssh_userauth_none(s, nullptr);
    if (rc != SSH_AUTH_SUCCESS) {
        rc = ssh_userauth_publickey_auto(s, nullptr, "");
    }
    if (rc != SSH_AUTH_SUCCESS && !cred.password.empty() && !cred.anonymous) {
        rc = ssh_userauth_password(s, nullptr, cred.password.c_str());
        if (rc != SSH_AUTH_SUCCESS) {
            // Some servers only take the password as keyboard-interactive.
            rc = ssh_userauth_kbdint(s, nullptr, nullptr);
            while (rc == SSH_AUTH_INFO) {
                const int n = ssh_userauth_kbdint_getnprompts(s);
                for (int i = 0; i < n; ++i) ssh_userauth_kbdint_setanswer(s, static_cast<unsigned>(i), cred.password.c_str());
                rc = ssh_userauth_kbdint(s, nullptr, nullptr);
            }
        }
    }
    if (rc != SSH_AUTH_SUCCESS) {
        err = kRemoteLoginError;
        return nullptr;
    }
    conn->sftp = sftp_new(s);
    if (!conn->sftp || sftp_init(conn->sftp) != SSH_OK) {
        err = vaultServer ? std::string("SFTP is not available on the server")
                          : std::string("SFTP is not available on ") + who + ": " + ssh_get_error(s);
        return nullptr;
    }
    return conn;
}

std::mutex gSshCacheMutex;
std::map<std::string, std::shared_ptr<SshConn>> gSshCache;

// Idle connections of small readers (thumbnails), one per server and login, each used by one reader at a
// time (taken out while in use). Older than two minutes: closed instead of used.
std::mutex gSmallPoolMutex;
std::map<std::string, std::pair<std::shared_ptr<SshConn>, std::chrono::steady_clock::time_point>> gSmallPool;
std::shared_ptr<SshConn> takeIdleSmallConn(const std::string& key) {
    std::shared_ptr<SshConn> conn;
    {
        std::lock_guard<std::mutex> lk(gSmallPoolMutex);
        auto it = gSmallPool.find(key);
        if (it == gSmallPool.end()) return nullptr;
        if (std::chrono::steady_clock::now() - it->second.second < std::chrono::minutes(2)) conn = it->second.first;
        gSmallPool.erase(it);
    }
    return conn;  // (an old one is closed here, outside the lock)
}
// (The pool's connections, closed when the thumbnail worker has had nothing to do for a while.)
void dropIdleSmallConnsNow() {
    std::map<std::string, std::pair<std::shared_ptr<SshConn>, std::chrono::steady_clock::time_point>> old;
    {
        std::lock_guard<std::mutex> lk(gSmallPoolMutex);
        old.swap(gSmallPool);
    }
}  // (closed here, outside the lock)
void putIdleSmallConn(const std::string& key, std::shared_ptr<SshConn> conn) {
    std::shared_ptr<SshConn> old;
    std::lock_guard<std::mutex> lk(gSmallPoolMutex);
    auto& slot = gSmallPool[key];
    old = std::move(slot.first);
    slot = {std::move(conn), std::chrono::steady_clock::now()};
}

std::shared_ptr<SshConn> cachedConn(const RemoteUri& u, const SmbShare& cred, bool fresh, std::string& err) {
    const std::string key = serverKey(u, cred);
    {
        std::lock_guard<std::mutex> lk(gSshCacheMutex);
        auto it = gSshCache.find(key);
        if (it != gSshCache.end()) {
            if (!fresh) return it->second;
            gSshCache.erase(it);
        }
    }
    auto conn = sshConnect(u, cred, err);  // the handshake is slow: not under the lock
    if (conn) {
        std::lock_guard<std::mutex> lk(gSshCacheMutex);
        gSshCache[key] = conn;
    }
    return conn;
}

// "/~" and "/~/x" are the home folder and a path in it (relative for the server).
std::string sftpPath(const std::string& p) {
    if (p == "/~" || p == "/~/") return ".";
    return p.rfind("/~/", 0) == 0 ? p.substr(3) : p;
}

bool sftpList(const RemoteUri& u, std::vector<RemoteEntry>& out, std::string& err,
              const std::function<bool()>& cancelled) {
    const SmbShare cred = credentialsFor(u);
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto conn = cachedConn(u, cred, attempt > 0, err);
        if (!conn) return false;
        std::lock_guard<std::mutex> lk(conn->mutex);
        sftp_dir dir = sftp_opendir(conn->sftp, sftpPath(u.path).c_str());
        if (!dir) {
            err = std::string("cannot open folder: ") + ssh_get_error(conn->session);
            if (attempt == 0 && !ssh_is_connected(conn->session)) continue;
            return false;
        }
        std::vector<RemoteEntry> entries;
        bool stopped = false;
        while (sftp_attributes a = sftp_readdir(conn->sftp, dir)) {
            // (Asked between entries; a request the server never answers still waits for libssh's timeout.)
            if (cancelled && cancelled()) {
                sftp_attributes_free(a);
                stopped = true;
                break;
            }
            std::string name = a->name ? a->name : "";
            if (!name.empty() && name != "." && name != "..") {
                RemoteEntry e;
                e.name = name;
                e.size = a->size;
                e.mtime = static_cast<int64_t>(a->mtime);
                e.dir = a->type == SSH_FILEXFER_TYPE_DIRECTORY;
                if (a->type == SSH_FILEXFER_TYPE_SYMLINK) {
                    const std::string full = (u.path.back() == '/' ? u.path : u.path + "/") + name;
                    if (sftp_attributes t = sftp_stat(conn->sftp, sftpPath(full).c_str())) {
                        e.dir = t->type == SSH_FILEXFER_TYPE_DIRECTORY;
                        e.size = t->size;
                        sftp_attributes_free(t);
                    }
                }
                entries.push_back(std::move(e));
            }
            sftp_attributes_free(a);
        }
        const bool ok = stopped || sftp_dir_eof(dir) != 0;
        sftp_closedir(dir);
        if (stopped) {
            err = "cancelled";
            return false;
        }
        if (!ok) {
            err = std::string("folder listing interrupted: ") + ssh_get_error(conn->session);
            if (attempt == 0) continue;
            return false;
        }
        out = std::move(entries);
        return true;
    }
    return false;
}

// What an SFTP status code means for a delete, in words (never libssh's text: it can name the server).
std::string sftpDeleteError(const std::shared_ptr<SshConn>& conn) {
    switch (sftp_get_error(conn->sftp)) {
        case SSH_FX_PERMISSION_DENIED:
            return kRemotePermissionError;
        case SSH_FX_NO_SUCH_FILE:
        case SSH_FX_NO_SUCH_PATH:
            return "it is no longer there";
        case SSH_FX_FAILURE:
            return "the server refused it (a folder that is not empty, or a read-only file)";
        default:
            return ssh_is_connected(conn->session) ? "the server refused it" : "the connection was lost";
    }
}

// Deletes `path` (as sftpPath gives it) and, for a folder, everything in it first. Symlinks are
// removed themselves, never followed: a link to a folder must not empty the folder it points to.
// The connection's lock is taken per request, not across the tree (listings share the connection).
// Something already gone inside the folder counts as deleted.
bool sftpDeleteTree(const std::shared_ptr<SshConn>& conn, const std::string& path, int depth,
                    const std::atomic<bool>* stop, std::string& err) {
    if (stop && stop->load()) {
        err = "stopped";
        return false;
    }
    uint8_t type = 0;
    {
        std::lock_guard<std::mutex> lk(conn->mutex);
        sftp_attributes a = sftp_lstat(conn->sftp, path.c_str());
        if (!a) {
            if (depth > 0 && sftp_get_error(conn->sftp) == SSH_FX_NO_SUCH_FILE) return true;
            err = sftpDeleteError(conn);
            return false;
        }
        type = a->type;
        sftp_attributes_free(a);
    }
    if (type != SSH_FILEXFER_TYPE_DIRECTORY) {
        std::lock_guard<std::mutex> lk(conn->mutex);
        if (sftp_unlink(conn->sftp, path.c_str()) == 0) return true;
        if (depth > 0 && sftp_get_error(conn->sftp) == SSH_FX_NO_SUCH_FILE) return true;
        err = sftpDeleteError(conn);
        return false;
    }
    if (depth >= kSftpDepth) {
        err = "the folders are nested too deep";
        return false;
    }
    const std::string base = path.back() == '/' ? path : path + "/";
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lk(conn->mutex);
        sftp_dir dir = sftp_opendir(conn->sftp, path.c_str());
        if (!dir) {
            err = sftpDeleteError(conn);
            return false;
        }
        while (sftp_attributes a = sftp_readdir(conn->sftp, dir)) {
            const std::string name = a->name ? a->name : "";
            if (!name.empty() && name != "." && name != "..") names.push_back(name);
            sftp_attributes_free(a);
        }
        const bool ok = sftp_dir_eof(dir) != 0;
        sftp_closedir(dir);
        if (!ok) {
            err = sftpDeleteError(conn);
            return false;
        }
    }
    for (const std::string& name : names) {
        if (!sftpDeleteTree(conn, base + name, depth + 1, stop, err)) return false;
    }
    std::lock_guard<std::mutex> lk(conn->mutex);
    if (sftp_rmdir(conn->sftp, path.c_str()) == 0) return true;
    err = sftpDeleteError(conn);
    return false;
}

bool sftpDelete(const RemoteUri& u, const std::atomic<bool>* stop, std::string& err) {
    const std::string path = sftpPath(u.path);
    // Never the home folder or the server's root itself (only rows inside a share get here).
    if (path.empty() || path == "." || path == "/" || path == "~") {
        err = "not a file or folder";
        return false;
    }
    const SmbShare cred = credentialsFor(u);
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto conn = cachedConn(u, cred, attempt > 0, err);
        if (!conn) return false;
        if (sftpDeleteTree(conn, path, 0, stop, err)) return true;
        // A dropped cached connection: once more on a new one (what was deleted stays deleted).
        if (attempt > 0 || ssh_is_connected(conn->session)) return false;
    }
    return false;
}

std::string sftpReadError(const SshConn& conn, const char* context) {
    if (!ssh_is_connected(conn.session)) return "the connection was lost";
    switch (sftp_get_error(conn.sftp)) {
        case SSH_FX_NO_SUCH_FILE:
        case SSH_FX_NO_SUCH_PATH:
            return kRemoteNotFoundError;
        case SSH_FX_PERMISSION_DENIED:
            return kRemotePermissionError;
        default:
            return context + std::string(ssh_get_error(conn.session));
    }
}

class SftpFile : public RemoteFile {
public:
    ~SftpFile() override {
        for (Req& r : queue_) sftp_aio_free(r.aio);
        queue_.clear();
        // A small read that timed out: the connection's socket is shut first, so closing the file does not
        // wait for the stalled server again (it is not kept for the next reader either). (Not
        // ssh_disconnect: that frees the channel sftp_close still uses.)
        if (broken_ && conn_) {
            const socket_t fd = ssh_get_fd(conn_->session);
            if (fd != SSH_INVALID_SOCKET) ::shutdown(fd, SHUT_RDWR);
        }
        if (file_) sftp_close(file_);
        if (!poolKey_.empty() && conn_ && ssh_is_connected(conn_->session)) putIdleSmallConn(poolKey_, std::move(conn_));
    }

    // `reuse` (small reads, not a vault share): the connection the previous small reader of this server
    // left behind is taken over, and given back at the end (an SSH handshake costs more than a thumbnail).
    bool open(const RemoteUri& u, std::string& err, bool smallReads, bool reuse) {
        small_ = smallReads;
        const SmbShare cred = credentialsFor(u);
        if (reuse) {
            // (Per login, password included: a changed login never rides on a session the old one opened.)
            poolKey_ = serverKey(u, cred) + "|" + std::to_string(std::hash<std::string>{}(cred.password));
            conn_ = takeIdleSmallConn(poolKey_);
        }
        sftp_attributes st = nullptr;
        for (int attempt = 0; attempt < 2 && !st; ++attempt) {
            const bool reused = conn_ != nullptr;
            if (!conn_) conn_ = sshConnect(u, cred, err);
            if (!conn_) return false;
            st = sftp_stat(conn_->sftp, sftpPath(u.path).c_str());
            if (!st && reused && !ssh_is_connected(conn_->session)) {
                conn_.reset();  // the server dropped the idle connection: a new one
                continue;
            }
            if (!st) {
                err = sftpReadError(*conn_, "cannot read file: ");
                return false;
            }
        }
        if (!st) return false;
        size_ = static_cast<int64_t>(st->size);
        sftp_attributes_free(st);
        file_ = sftp_open(conn_->sftp, sftpPath(u.path).c_str(), O_RDONLY, 0);
        if (!file_) {
            err = sftpReadError(*conn_, "cannot open file: ");
            return false;
        }
        chunkLen_ = kSftpMaxRead;
        if (sftp_limits_t lim = sftp_limits(conn_->sftp)) {
            if (lim->max_read_length > 0) chunkLen_ = std::min<size_t>(chunkLen_, static_cast<size_t>(lim->max_read_length));
            sftp_limits_free(lim);
        } else {
            chunkLen_ = 32768;
        }
        // Small reads: 64 KiB pieces, one in flight after a jump (more while reading straight on), so
        // a seek does not leave megabytes of requests to wait for.
        if (small_) chunkLen_ = std::min<size_t>(chunkLen_, kSftpSmallRead);
        depth_ = small_ ? 1 : kSftpDepth;
        if (small_) {
            // A small reader (a thumbnail) waits at most this long for a reply: a stalled server then holds
            // its worker (and the player's exit) for seconds, not the connection's 15 s per wait.
            const long readTimeout = kSftpSmallReadTimeoutSec;
            ssh_options_set(conn_->session, SSH_OPTIONS_TIMEOUT, &readTimeout);
        }
        buf_.resize(chunkLen_);
        scratch_.resize(chunkLen_);
        return true;
    }

    int64_t size() const override { return size_; }
    int64_t bytesFetched() const override { return fetched_; }

    int read(uint8_t* out, int n) override {
        if (n <= 0) return 0;
        if (pos_ >= size_) return 0;
        if (have_ == haveOff_ && !fillChunk()) return failed_ ? -1 : 0;
        const size_t take = std::min<size_t>(static_cast<size_t>(n), have_ - haveOff_);
        std::memcpy(out, buf_.data() + haveOff_, take);
        haveOff_ += take;
        pos_ += static_cast<int64_t>(take);
        return static_cast<int>(take);
    }

    bool seek(int64_t p) override {
        if (p < 0) return false;
        drain();
        have_ = haveOff_ = 0;
        pos_ = reqPos_ = p;
        failed_ = false;
        if (small_) depth_ = 1;
        return true;
    }

private:
    struct Req {
        sftp_aio aio = nullptr;
        int64_t off = 0;
        size_t len = 0;
    };

    void drain() {
        for (Req& r : queue_) {
            const ssize_t got = sftp_aio_wait_read(&r.aio, scratch_.data(), scratch_.size());
            if (got > 0) fetched_ += got;
        }
        queue_.clear();
    }

    bool fillChunk() {
        if (broken_) {
            failed_ = true;
            return false;
        }
        while (queue_.size() < static_cast<size_t>(depth_) && reqPos_ < size_) {
            const size_t want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(chunkLen_), size_ - reqPos_));
            sftp_aio aio = nullptr;
            sftp_seek64(file_, static_cast<uint64_t>(reqPos_));
            const ssize_t sent = sftp_aio_begin_read(file_, want, &aio);
            if (sent <= 0) {
                if (queue_.empty()) {
                    failed_ = true;
                    return false;
                }
                break;
            }
            queue_.push_back({aio, reqPos_, static_cast<size_t>(sent)});
            reqPos_ += sent;
        }
        if (queue_.empty()) return false;
        Req front = queue_.front();
        queue_.pop_front();
        const ssize_t got = sftp_aio_wait_read(&front.aio, buf_.data(), buf_.size());
        if (got < 0) {
            failed_ = true;
            // (A reply that timed out may still come: the connection is not kept for the next reader.)
            poolKey_.clear();
            if (small_) {
                broken_ = true;  // (no more requests on it: what is still in flight may never answer)
                for (Req& r : queue_) sftp_aio_free(r.aio);
                queue_.clear();
            } else {
                drain();
            }
            return false;
        }
        if (got == 0) return false;
        fetched_ += got;
        if (static_cast<size_t>(got) < front.len) {  // short read: restart the pipeline after it
            drain();
            reqPos_ = front.off + got;
        }
        if (small_) depth_ = std::min(depth_ * 2, kSftpSmallDepth);  // reading straight on
        have_ = static_cast<size_t>(got);
        haveOff_ = 0;
        return true;
    }

    std::shared_ptr<SshConn> conn_;
    sftp_file file_ = nullptr;
    int64_t size_ = 0;
    int64_t pos_ = 0;     // next byte handed to the caller
    int64_t reqPos_ = 0;  // next offset to request
    size_t chunkLen_ = 0;
    std::deque<Req> queue_;
    std::vector<uint8_t> buf_;      // the chunk being served
    std::vector<uint8_t> scratch_;  // discarded replies
    size_t have_ = 0;
    size_t haveOff_ = 0;
    bool failed_ = false;
    bool small_ = false;
    bool broken_ = false;     // a small read timed out: the connection is given up
    std::string poolKey_;     // given back to the small readers' pool at the end (when set)
    int depth_ = kSftpDepth;  // requests in flight at most
    int64_t fetched_ = 0;
};


// ---- writing a picture's orientation over SFTP (app/picture_orientation_writer.cpp) ----------------------

EditError sftpEditError(const std::shared_ptr<SshConn>& conn) {
    if (!ssh_is_connected(conn->session)) return EditError::Network;
    switch (sftp_get_error(conn->sftp)) {
        case SSH_FX_PERMISSION_DENIED:
        case SSH_FX_WRITE_PROTECT:
            return EditError::ReadOnly;
        case SSH_FX_NO_SUCH_FILE:
        case SSH_FX_NO_SUCH_PATH:
            return EditError::Gone;
        case SSH_FX_FILE_ALREADY_EXISTS:
            return EditError::Exists;
        case SSH_FX_OP_UNSUPPORTED:
            return EditError::Unsupported;
        case SSH_FX_CONNECTION_LOST:
        case SSH_FX_NO_CONNECTION:
            return EditError::Network;
        default:
            return EditError::Failed;
    }
}

class SftpEditFile : public EditFile {
public:
    SftpEditFile(std::shared_ptr<SshConn> conn, sftp_file f) : conn_(std::move(conn)), file_(f) {}
    ~SftpEditFile() override { close(); }
    bool stat(int64_t& size, int64_t& mtime) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        sftp_attributes a = sftp_fstat(file_);
        if (!a) return false;
        size = static_cast<int64_t>(a->size);
        mtime = static_cast<int64_t>(a->mtime);
        mode = (a->flags & SSH_FILEXFER_ATTR_PERMISSIONS) ? (a->permissions & 0777) : 0644;
        sftp_attributes_free(a);
        return true;
    }
    int pread(uint8_t* buf, int n, int64_t offset) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        if (sftp_seek64(file_, static_cast<uint64_t>(offset)) != 0) return -1;
        return static_cast<int>(sftp_read(file_, buf, static_cast<size_t>(std::min<int>(n, 32768))));
    }
    bool pwrite(const uint8_t* buf, int n, int64_t offset) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        if (sftp_seek64(file_, static_cast<uint64_t>(offset)) != 0) {
            err_ = sftpEditError(conn_);
            return false;
        }
        while (n > 0) {
            const ssize_t put = sftp_write(file_, buf, static_cast<size_t>(std::min<int>(n, 32768)));
            if (put <= 0) {
                err_ = sftpEditError(conn_);
                return false;
            }
            buf += put;
            n -= static_cast<int>(put);
        }
        return true;
    }
    bool sync() override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        (void)sftp_fsync(file_);  // (only where the server has the extension)
        return true;
    }
    bool close() override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        bool ok = true;
        if (file_) {
            ok = sftp_close(file_) == SSH_OK;
            file_ = nullptr;
        }
        return ok;
    }
    EditError lastError() const override { return err_; }
    mode_t mode = 0644;

private:
    std::shared_ptr<SshConn> conn_;
    sftp_file file_;
    EditError err_ = EditError::Failed;
};

// Names are sftp:// addresses of one server; the connection is the one the browser and the readers share.
class SftpEditFs : public EditFs {
public:
    SftpEditFs(std::shared_ptr<SshConn> conn, std::function<bool()> interrupted)
        : conn_(std::move(conn)), interrupted_(std::move(interrupted)) {}
    std::unique_ptr<EditFile> openExisting(const std::string& name, EditError& err) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        sftp_file f = sftp_open(conn_->sftp, pathOf(name).c_str(), O_RDWR, 0);
        if (!f) {
            err = sftpEditError(conn_);
            return nullptr;
        }
        return std::make_unique<SftpEditFile>(conn_, f);
    }
    std::unique_ptr<EditFile> createNew(const std::string& name, EditFile& modeLike, EditError& err) override {
        int64_t s, m;
        modeLike.stat(s, m);  // (reads the permissions into the file object)
        const mode_t mode = static_cast<SftpEditFile&>(modeLike).mode | 0600;
        std::lock_guard<std::mutex> lk(conn_->mutex);
        sftp_file f = sftp_open(conn_->sftp, pathOf(name).c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
        if (!f) {
            err = sftpEditError(conn_);
            return nullptr;
        }
        return std::make_unique<SftpEditFile>(conn_, f);
    }
    std::string tempNameFor(const std::string& name) override {
        static std::atomic<unsigned> seq{0};
        const std::size_t slash = name.find_last_of('/');
        char tag[40];
        std::snprintf(tag, sizeof tag, "%x%x", static_cast<unsigned>(::getpid()), ++seq);
        return name.substr(0, slash + 1) + "." + name.substr(slash + 1) + "." + tag + ".pvtmp";
    }
    bool replace(const std::string& from, const std::string& to, EditError& err) override {
        // (Servers without the POSIX rename extension refuse to rename over a file: the old one steps
        // aside first and goes once the new one is in.)
        if (rename(from, to, err)) return true;
        if (err == EditError::ReadOnly || err == EditError::Network || err == EditError::Gone) return false;
        return replaceViaAside([this](const std::string& a, const std::string& b, EditError& e) { return rename(a, b, e); },
                               [this](const std::string& n) { remove(n); }, from, to, tempNameFor(to), err, stranded_);
    }
    std::string strandedOriginal() const override { return stranded_; }
    bool resizeExisting(const std::string& name, EditFile&, int64_t size) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        sftp_attributes_struct sizeAttr{};
        sizeAttr.flags = SSH_FILEXFER_ATTR_SIZE;
        sizeAttr.size = static_cast<uint64_t>(size);
        return sftp_setstat(conn_->sftp, pathOf(name).c_str(), &sizeAttr) == SSH_OK;
    }
    void remove(const std::string& name) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        sftp_unlink(conn_->sftp, pathOf(name).c_str());
    }
    bool setMtime(const std::string& name, int64_t mtime) override {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        struct timeval tv[2];
        tv[0].tv_sec = static_cast<time_t>(mtime);
        tv[0].tv_usec = 0;
        tv[1] = tv[0];
        return sftp_utimes(conn_->sftp, pathOf(name).c_str(), tv) == 0;
    }
    bool interrupted() override { return interrupted_ && interrupted_(); }

private:
    static std::string pathOf(const std::string& uri) {
        RemoteUri u;
        return parseRemoteUri(uri, u) ? sftpPath(u.path) : std::string();
    }
    bool rename(const std::string& from, const std::string& to, EditError& err) {
        std::lock_guard<std::mutex> lk(conn_->mutex);
        if (sftp_rename(conn_->sftp, pathOf(from).c_str(), pathOf(to).c_str()) == 0) return true;
        err = sftpEditError(conn_);
        return false;
    }
    std::shared_ptr<SshConn> conn_;
    std::function<bool()> interrupted_;
    std::string stranded_;
};

}  // namespace
#endif

// ---------------------------------------------------------------- WebDAV --
#ifdef PIXELVR_HAVE_CURL
namespace {

constexpr int64_t kDavRange = 4 << 20;
constexpr int64_t kDavRangeMax = 32 << 20;
constexpr int64_t kDavSmallRange = 256 << 10;
constexpr int64_t kDavSmallRangeMax = 4 << 20;

void curlInitOnce() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string davUrl(const RemoteUri& u, const std::string& path) {
    std::string url = u.protocol == "davs" ? "https://" : "http://";
    url += u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host;
    if (u.port) url += ":" + std::to_string(u.port);
    return url + urlEncodePath(path);
}

struct Collected {
    std::string body;
    std::string contentRange;
    std::string disposition;
    std::string etag;          // the ETag header, as the server sent it
    std::string lastModified;  // the Last-Modified header
    int64_t limit = -1;  // stop receiving past this many bytes
    int64_t received = 0;
};

size_t onBody(char* p, size_t sz, size_t n, void* ud) {
    auto* c = static_cast<Collected*>(ud);
    const size_t bytes = sz * n;
    if (c->limit >= 0) {
        const size_t room = static_cast<size_t>(std::max<int64_t>(0, c->limit - c->received));
        const size_t take = std::min(bytes, room);
        c->body.append(p, take);
        c->received += static_cast<int64_t>(take);
        return take < bytes ? 0 : bytes;  // 0 aborts a server that ignores Range
    }
    c->body.append(p, bytes);
    return bytes;
}

size_t onHeader(char* p, size_t sz, size_t n, void* ud) {
    auto* c = static_cast<Collected*>(ud);
    const std::string line(p, sz * n);
    if (line.size() > 14 && strncasecmp(line.c_str(), "content-range:", 14) == 0) c->contentRange = line.substr(14);
    if (line.size() > 20 && strncasecmp(line.c_str(), "content-disposition:", 20) == 0) c->disposition = line.substr(20);
    auto trimmed = [&](std::size_t from) {
        std::string v = line.substr(from);
        const std::size_t a = v.find_first_not_of(" \t");
        const std::size_t b = v.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
    };
    if (line.size() > 5 && strncasecmp(line.c_str(), "etag:", 5) == 0) c->etag = trimmed(5);
    if (line.size() > 14 && strncasecmp(line.c_str(), "last-modified:", 14) == 0) c->lastModified = trimmed(14);
    return sz * n;
}

// The file name of a Content-Disposition value: filename*=UTF-8''... first, else filename=...
std::string dispositionFileName(const std::string& header) {
    auto lower = header;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    std::string name;
    size_t at = lower.find("filename*=");
    if (at != std::string::npos) {
        std::string v = header.substr(at + 10);
        v = v.substr(0, v.find(';'));
        const size_t q = v.find("''");
        if (q != std::string::npos) v = v.substr(q + 2);
        name = urlDecode(v);
    } else if ((at = lower.find("filename=")) != std::string::npos) {
        std::string v = header.substr(at + 9);
        const size_t first = v.find_first_not_of(" \t");
        v = first == std::string::npos ? std::string() : v.substr(first);
        if (!v.empty() && v[0] == '"') {
            const size_t end = v.find('"', 1);
            name = v.substr(1, end == std::string::npos ? std::string::npos : end - 1);
        } else {
            name = v.substr(0, v.find(';'));
        }
    }
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string clean;
    for (const char c : name) {
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) clean += c;
    }
    while (!clean.empty() && (clean.back() == ' ' || clean.back() == '\r' || clean.back() == '\n')) clean.pop_back();
    return clean;
}

// One keep-alive handle per request thread of use; owner locks around it.
struct DavHandle {
    CURL* curl = nullptr;
    std::mutex mutex;
    DavHandle() : curl(curl_easy_init()) {}
    ~DavHandle() {
        if (curl) curl_easy_cleanup(curl);
    }
};

void davPrepare(CURL* c, const RemoteUri& u, const SmbShare& cred, const std::string& path, Collected& col) {
    curl_easy_reset(c);
    const std::string url = u.url.empty() ? davUrl(u, path) : u.url;
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    if (u.url.empty() && !cred.username.empty() && !cred.anonymous) {
        curl_easy_setopt(c, CURLOPT_USERNAME, cred.username.c_str());
        curl_easy_setopt(c, CURLOPT_PASSWORD, cred.password.c_str());
        curl_easy_setopt(c, CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_ANY));
    }
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "PixelVRPlayer");
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &col);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &col);
}

std::string httpError(long code, CURLcode rc, CURL* c) {
    if (rc != CURLE_OK && rc != CURLE_WRITE_ERROR) return curl_easy_strerror(rc);
    (void)c;
    if (code == 401) return kRemoteLoginError;
    if (code == 403) return kRemoteForbidden;
    if (code == 404) return kRemoteNotFoundError;
    return "HTTP " + std::to_string(code);
}

std::mutex gDavCacheMutex;
std::map<std::string, std::shared_ptr<DavHandle>> gDavCache;

std::shared_ptr<DavHandle> davHandle(const RemoteUri& u, const SmbShare& cred) {
    std::lock_guard<std::mutex> lk(gDavCacheMutex);
    auto& h = gDavCache[serverKey(u, cred)];
    if (!h) h = std::make_shared<DavHandle>();
    return h;
}

struct XmlResponse {
    std::string href;
    bool dir = false;
    std::string length, modified;
};

std::string xmlText(std::string s) {
    static const std::pair<const char*, char> kEnt[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    for (const auto& e : kEnt) {
        for (size_t p = 0; (p = s.find(e.first, p)) != std::string::npos; ++p) s.replace(p, std::strlen(e.first), 1, e.second);
    }
    return s;
}

std::vector<XmlResponse> parsePropfind(const std::string& xml) {
    std::vector<XmlResponse> out;
    XmlResponse cur;
    std::string text, field;
    for (size_t i = 0; i < xml.size();) {
        if (xml[i] != '<') {
            const size_t e = xml.find('<', i);
            text.assign(xml, i, e == std::string::npos ? std::string::npos : e - i);
            i = e == std::string::npos ? xml.size() : e;
            continue;
        }
        const size_t e = xml.find('>', i);
        if (e == std::string::npos) break;
        std::string tag = xml.substr(i + 1, e - i - 1);
        i = e + 1;
        if (tag.empty() || tag[0] == '?' || tag[0] == '!') continue;
        const bool closing = tag[0] == '/';
        const bool selfClosing = tag.back() == '/';
        if (closing) tag.erase(0, 1);
        if (selfClosing) tag.pop_back();
        const size_t sp = tag.find_first_of(" \t\r\n");
        if (sp != std::string::npos) tag.erase(sp);
        const size_t colon = tag.rfind(':');
        if (colon != std::string::npos) tag.erase(0, colon + 1);
        std::transform(tag.begin(), tag.end(), tag.begin(), ::tolower);
        if (closing || selfClosing) {
            if (closing && tag == "href") cur.href = xmlText(text);
            else if (closing && tag == "getcontentlength") cur.length = xmlText(text);
            else if (closing && tag == "getlastmodified") cur.modified = xmlText(text);
            else if (closing && tag == "response") {
                out.push_back(cur);
                cur = XmlResponse{};
            }
            if (selfClosing && tag == "collection") cur.dir = true;
            text.clear();
        } else {
            if (tag == "collection") cur.dir = true;
            text.clear();
        }
    }
    return out;
}

// A listing's request ends (curl asks about once a second, also while the server says nothing) once the
// caller gives up: a newer Play Folder, a vault lock, the deadline.
int davListCancelCheck(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancelled = static_cast<const std::function<bool()>*>(ud);
    return (cancelled && *cancelled && (*cancelled)()) ? 1 : 0;
}

bool davList(const RemoteUri& u, std::vector<RemoteEntry>& out, std::string& err,
             const std::function<bool()>& cancelled) {
    curlInitOnce();
    const SmbShare cred = credentialsFor(u);
    auto h = davHandle(u, cred);
    std::string folder = u.path;
    if (folder.empty() || folder.back() != '/') folder += '/';
    Collected col;
    long code = 0;
    CURLcode rc;
    {
        std::lock_guard<std::mutex> lk(h->mutex);
        davPrepare(h->curl, u, cred, folder, col);
        static const char kBody[] =
            "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:prop><d:resourcetype/><d:getcontentlength/>"
            "<d:getlastmodified/></d:prop></d:propfind>";
        curl_slist* hdr = nullptr;
        hdr = curl_slist_append(hdr, "Depth: 1");
        hdr = curl_slist_append(hdr, "Content-Type: application/xml");
        curl_easy_setopt(h->curl, CURLOPT_CUSTOMREQUEST, "PROPFIND");
        curl_easy_setopt(h->curl, CURLOPT_POSTFIELDS, kBody);
        curl_easy_setopt(h->curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(sizeof(kBody) - 1));
        curl_easy_setopt(h->curl, CURLOPT_HTTPHEADER, hdr);
        if (cancelled) {
            curl_easy_setopt(h->curl, CURLOPT_XFERINFOFUNCTION, davListCancelCheck);
            curl_easy_setopt(h->curl, CURLOPT_XFERINFODATA, &cancelled);
            curl_easy_setopt(h->curl, CURLOPT_NOPROGRESS, 0L);
        }
        rc = curl_easy_perform(h->curl);
        curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(hdr);
    }
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        err = "cancelled";
        return false;
    }
    if (rc != CURLE_OK || code != 207) {
        err = httpError(code, rc, nullptr);
        return false;
    }
    std::string selfPath = folder;
    while (selfPath.size() > 1 && selfPath.back() == '/') selfPath.pop_back();
    out.clear();
    for (const XmlResponse& r : parsePropfind(col.body)) {
        std::string href = r.href;
        const size_t sch = href.find("://");
        if (sch != std::string::npos) {
            const size_t sl = href.find('/', sch + 3);
            href = sl == std::string::npos ? "/" : href.substr(sl);
        }
        std::string path = urlDecode(href);
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        if (path == selfPath || path.empty()) continue;
        RemoteEntry e;
        e.name = path.substr(path.find_last_of('/') + 1);
        if (e.name.empty()) continue;
        e.dir = r.dir;
        e.size = std::strtoull(r.length.c_str(), nullptr, 10);
        if (!r.modified.empty()) {
            std::tm tm{};
            if (strptime(r.modified.c_str(), "%a, %d %b %Y %H:%M:%S", &tm)) e.mtime = static_cast<int64_t>(timegm(&tm));
        }
        out.push_back(std::move(e));
    }
    return true;
}

// A stop request ends a running DELETE (curl calls this about once a second, also while waiting).
int davStopCheck(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* stop = static_cast<const std::atomic<bool>*>(ud);
    return (stop && stop->load()) ? 1 : 0;
}

// One DELETE on the item's address: the server removes a folder with everything in it.
bool davDelete(const RemoteUri& u, bool isDir, const std::atomic<bool>* stop, std::string& err) {
    curlInitOnce();
    std::string path = u.path;
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    if (path.empty() || path == "/") {
        err = "not a file or folder";
        return false;
    }
    if (isDir) path += '/';  // a collection's address ends with a slash
    const SmbShare cred = credentialsFor(u);
    auto h = davHandle(u, cred);
    Collected col;
    col.limit = 64 << 10;  // (only an error page or a 207 report comes back)
    long code = 0;
    CURLcode rc;
    {
        std::lock_guard<std::mutex> lk(h->mutex);
        davPrepare(h->curl, u, cred, path, col);
        curl_easy_setopt(h->curl, CURLOPT_CUSTOMREQUEST, "DELETE");
        // A big folder can take the server a while before it answers at all: no low-speed abort.
        curl_easy_setopt(h->curl, CURLOPT_LOW_SPEED_LIMIT, 0L);
        curl_easy_setopt(h->curl, CURLOPT_LOW_SPEED_TIME, 0L);
        curl_easy_setopt(h->curl, CURLOPT_TIMEOUT, 600L);
        if (stop) {
            curl_easy_setopt(h->curl, CURLOPT_XFERINFOFUNCTION, davStopCheck);
            curl_easy_setopt(h->curl, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(stop));
            curl_easy_setopt(h->curl, CURLOPT_NOPROGRESS, 0L);
        }
        rc = curl_easy_perform(h->curl);
        curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &code);
    }
    const bool answered = rc == CURLE_OK || rc == CURLE_WRITE_ERROR;
    if (answered && (code == 200 || code == 202 || code == 204)) return true;
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        err = "stopped";
        return false;
    }
    // (A 403 is not noted as a refused login: listing worked with it, only this item may not go.)
    if (answered && code == 403) err = kRemotePermissionError;
    else if (answered && code == 207) err = "some items in it could not be deleted";
    else if (answered && code == 423) err = "it is locked on the server";
    else if (answered && code == 405) err = "the server does not allow deleting it";
    else if (answered && code == 404) err = "it is no longer there";
    else err = httpError(code, rc, nullptr);
    return false;
}

// ---- writing a picture's orientation over WebDAV (app/picture_orientation_writer.cpp) --------------------
// WebDAV has no partial write: the whole file is fetched (and checked against the size and date the player
// recorded), the header changed, and the file put back in one request that the server only accepts when the
// file is still the one fetched (If-Match with its ETag, else If-Unmodified-Since with its date). The date
// cannot be kept: the server sets it.

struct DavUpload {
    const std::string* body = nullptr;
    std::size_t sent = 0;
};
size_t onDavRead(char* p, size_t sz, size_t n, void* ud) {
    auto* u = static_cast<DavUpload*>(ud);
    const size_t take = std::min(sz * n, u->body->size() - u->sent);
    std::memcpy(p, u->body->data() + u->sent, take);
    u->sent += take;
    return take;
}
// A server that wants a login answers the first PUT with 401; curl then sends the body again (a handle is
// reset for every request, so it does not know the login is needed yet): it must be able to rewind.
int onDavSeek(void* ud, curl_off_t offset, int origin) {
    auto* u = static_cast<DavUpload*>(ud);
    if (origin != SEEK_SET || offset < 0 || static_cast<std::size_t>(offset) > u->body->size()) return CURL_SEEKFUNC_CANTSEEK;
    u->sent = static_cast<std::size_t>(offset);
    return CURL_SEEKFUNC_OK;
}
int davInterruptCheck(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* f = static_cast<const std::function<bool()>*>(ud);
    return (f && *f && (*f)()) ? 1 : 0;
}

void davPrepareUpload(CURL* curl, DavUpload& up) {
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, onDavRead);
    curl_easy_setopt(curl, CURLOPT_READDATA, &up);
    curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, onDavSeek);
    curl_easy_setopt(curl, CURLOPT_SEEKDATA, &up);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(up.body->size()));
}

EditError davReplaceFile(const RemoteUri& uri, const std::string& body) {
    curlInitOnce();
    const SmbShare cred = credentialsFor(uri);
    auto handle = davHandle(uri, cred);
    if (!handle->curl) return EditError::Failed;

    struct Response {
        long code = 0;
        CURLcode transfer = CURLE_OK;
        bool ok() const { return transfer == CURLE_OK && code >= 200 && code < 300 && code != 207; }
        bool permitsOverwrite() const {
            // Some DAV servers (including mod_dav_fs) report a failed write
            // to a protected directory as 500. The original can still be writable.
            return transfer == CURLE_OK && (code == 403 || code == 405 || code == 500 || code == 501);
        }
        EditError error() const {
            if (transfer != CURLE_OK) return EditError::Network;
            if (code == 401) return EditError::Login;
            if (code == 403 || code == 405 || code == 423 || code == 501) return EditError::ReadOnly;
            if (code == 404 || code == 410) return EditError::Gone;
            return EditError::Failed;
        }
    };
    auto request = [&](const char* method, const std::string& path, Collected& answer,
                       std::initializer_list<std::string> headers = {}) {
        std::lock_guard lock(handle->mutex);
        CURL* curl = handle->curl;
        davPrepare(curl, uri, cred, path, answer);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
        answer.limit = 64 << 10;
        DavUpload upload{&body, 0};
        if (std::strcmp(method, "PUT") == 0) davPrepareUpload(curl, upload);
        else if (std::strcmp(method, "HEAD") == 0) curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        else curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
        curl_slist* list = nullptr;
        for (const auto& header : headers) list = curl_slist_append(list, header.c_str());
        if (list) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
        Response response;
        response.transfer = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.code);
        curl_slist_free_all(list);
        return response;
    };

    Collected original;
    const Response head = request("HEAD", uri.path, original);
    if (!head.ok()) return head.error();
    const bool strongTag = !original.etag.empty() && original.etag.rfind("W/", 0) != 0;

    static std::atomic<unsigned> sequence{0};
    const auto slash = uri.path.find_last_of('/');
    const std::string temp = uri.path.substr(0, slash + 1) + ".pixelvr-playlist-" +
                             std::to_string(::getpid()) + "-" + std::to_string(++sequence) + ".pvtmp";
    Collected upload;
    Response published = request("PUT", temp, upload, {"If-None-Match: *"});
    if (published.ok()) {
        Collected moved;
        const std::string destination = davUrl(uri, uri.path);
        // A tagged If applies to the destination of MOVE, whereas If-Match would
        // refer to the newly uploaded temporary file.
        const std::string condition = "If: <" + destination + "> ([" + original.etag + "])";
        const std::string header = "Destination: " + destination;
        published = strongTag ? request("MOVE", temp, moved, {header, "Overwrite: T", condition})
                              : request("MOVE", temp, moved, {header, "Overwrite: T"});
        if (published.ok()) return EditError::None;
        Collected cleanup;
        request("DELETE", temp, cleanup);
    }
    if (!published.permitsOverwrite()) return published.error();

    Collected put;
    const std::string match = "If-Match: " + (strongTag ? original.etag : "*");
    const Response overwritten = !strongTag && !original.lastModified.empty()
        ? request("PUT", uri.path, put, {"If-Unmodified-Since: " + original.lastModified})
        : request("PUT", uri.path, put, {match});
    return overwritten.ok() ? EditError::None : overwritten.error();
}

OrientationWriteResult davWriteJpegOrientation(const RemoteUri& u, int target, int64_t expectSize,
                                               int64_t expectMtime, const std::function<bool()>& interrupted) {
    OrientationWriteResult res;
    curlInitOnce();
    const SmbShare cred = credentialsFor(u);
    auto h = davHandle(u, cred);
    auto setup = [&](Collected& col) {
        davPrepare(h->curl, u, cred, u.path, col);
        curl_easy_setopt(h->curl, CURLOPT_TIMEOUT, 600L);
        curl_easy_setopt(h->curl, CURLOPT_XFERINFOFUNCTION, davInterruptCheck);
        curl_easy_setopt(h->curl, CURLOPT_XFERINFODATA, const_cast<std::function<bool()>*>(&interrupted));
        curl_easy_setopt(h->curl, CURLOPT_NOPROGRESS, 0L);
    };
    auto failure = [&](CURLcode rc, long code) {
        if (rc == CURLE_ABORTED_BY_CALLBACK) return OrientationWrite::Busy;
        if (rc != CURLE_OK && rc != CURLE_WRITE_ERROR) return OrientationWrite::Network;
        if (code == 401) return OrientationWrite::Login;
        if (code == 403 || code == 405 || code == 423 || code == 409) return OrientationWrite::ReadOnly;
        if (code == 404 || code == 410 || code == 412) return OrientationWrite::Changed;
        if (code >= 500) return OrientationWrite::Network;
        return OrientationWrite::Failed;
    };

    // 1. The file as it is now.
    Collected got;
    got.limit = static_cast<int64_t>(kMaxPictureFileBytes) + 1;
    long code = 0;
    CURLcode rc;
    {
        std::lock_guard<std::mutex> lk(h->mutex);
        setup(got);
        rc = curl_easy_perform(h->curl);
        curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &code);
    }
    if (rc == CURLE_WRITE_ERROR && got.received > static_cast<int64_t>(kMaxPictureFileBytes)) {
        res.status = OrientationWrite::Refused;
        return res;
    }
    if (rc != CURLE_OK || code != 200) {
        res.status = failure(rc, code);
        return res;
    }
    const int64_t size = static_cast<int64_t>(got.body.size());
    int64_t mtime = -1;
    if (!got.lastModified.empty()) {
        const time_t t = curl_getdate(got.lastModified.c_str(), nullptr);
        if (t != static_cast<time_t>(-1)) mtime = static_cast<int64_t>(t);
    }
    if ((expectSize >= 0 && size != expectSize) || (expectMtime >= 0 && mtime >= 0 && mtime != expectMtime)) {
        res.status = OrientationWrite::Changed;
        return res;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(got.body.data());
    const JpegOrientationPlan plan =
        planJpegOrientation(bytes, std::min<std::size_t>(got.body.size(), kJpegPlanHeaderBytes), target);
    res.size = size;
    res.mtime = mtime;
    if (plan.kind == JpegOrientationPlan::Kind::Refuse) {
        res.status = OrientationWrite::Refused;
        return res;
    }
    if (plan.kind == JpegOrientationPlan::Kind::NoChange) {
        res.status = OrientationWrite::NoChange;
        return res;
    }
    std::string body = got.body.substr(0, plan.offset);
    body.append(reinterpret_cast<const char*>(plan.replacement.data()), plan.replacement.size());
    body.append(got.body, plan.offset + plan.oldLen, std::string::npos);
    got.body.clear();
    got.body.shrink_to_fit();
    if (interrupted && interrupted()) {
        res.status = OrientationWrite::Busy;
        return res;
    }

    // 2. Put it back, if it is still the file we read.
    Collected answer;
    answer.limit = 64 << 10;
    DavUpload up;
    up.body = &body;
    curl_slist* hdr = nullptr;
    const bool strongTag = !got.etag.empty() && got.etag.rfind("W/", 0) != 0;
    if (!strongTag && got.lastModified.empty()) {
        // Nothing to make the PUT conditional on: a change on the server since the GET would be silently
        // overwritten. The player keeps the turn itself instead.
        res.status = OrientationWrite::Refused;
        return res;
    }
    if (strongTag) hdr = curl_slist_append(hdr, ("If-Match: " + got.etag).c_str());
    else if (!got.lastModified.empty()) hdr = curl_slist_append(hdr, ("If-Unmodified-Since: " + got.lastModified).c_str());
    {
        std::lock_guard<std::mutex> lk(h->mutex);
        setup(answer);
        davPrepareUpload(h->curl, up);
        if (hdr) curl_easy_setopt(h->curl, CURLOPT_HTTPHEADER, hdr);
        rc = curl_easy_perform(h->curl);
        curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &code);
    }
    if (hdr) curl_slist_free_all(hdr);
    if (!((rc == CURLE_OK || rc == CURLE_WRITE_ERROR) && (code == 200 || code == 201 || code == 204))) {
        res.status = failure(rc, code);
        res.size = res.mtime = -1;
        return res;
    }
    // 3. The date the server gave it now (so the player's own record of the file stays right).
    res.status = OrientationWrite::Written;
    res.size = static_cast<int64_t>(body.size());
    res.mtime = -1;
    Collected head;
    head.limit = 0;
    {
        std::lock_guard<std::mutex> lk(h->mutex);
        davPrepare(h->curl, u, cred, u.path, head);
        curl_easy_setopt(h->curl, CURLOPT_NOBODY, 1L);
        curl_easy_setopt(h->curl, CURLOPT_TIMEOUT, 30L);
        if (curl_easy_perform(h->curl) == CURLE_OK && !head.lastModified.empty()) {
            const time_t t = curl_getdate(head.lastModified.c_str(), nullptr);
            if (t != static_cast<time_t>(-1)) res.mtime = static_cast<int64_t>(t);
        }
    }
    return res;
}

class DavFile : public RemoteFile {
public:
    bool open(const RemoteUri& u, std::string& err, bool smallReads, std::function<bool()> cancelled = {}) {
        small_ = smallReads;
        cancelled_ = std::move(cancelled);
        rangeLen_ = small_ ? kDavSmallRange : kDavRange;
        curlInitOnce();
        uri_ = u;
        cred_ = credentialsFor(u);
        curl_ = curl_easy_init();
        if (!curl_) {
            err = "cannot start the HTTP client";
            return false;
        }
        Collected col;
        davPrepare(curl_, uri_, cred_, uri_.path, col);
        watchCancel();
        curl_easy_setopt(curl_, CURLOPT_NOBODY, 1L);
        CURLcode rc = curl_easy_perform(curl_);
        if (rc == CURLE_ABORTED_BY_CALLBACK) {
            err = kRemoteCancelled;
            return false;
        }
        long code = 0;
        curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &code);
        curl_off_t len = -1;
        disposition_ = col.disposition;
        if (rc == CURLE_OK && code / 100 == 2) curl_easy_getinfo(curl_, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &len);
        if (small_ && rc == CURLE_OK && code == 401) {
            // Background (thumbnails): the login was refused, so it is not sent a second time for the
            // one-byte try below. (Playback still tries: a server may refuse HEAD but serve GET.)
            err = httpError(code, rc, curl_);
            return false;
        }
        if (len < 0) {  // HEAD refused: ask for one byte
            std::string e;
            int64_t total = -1;
            const bool got = fetch(0, 1, &total, &e);
            if (!got && e == kRemoteCancelled) {
                err = e;
                return false;
            }
            if (got && total >= 0) len = total;
            chunk_.clear();
            if (len < 0 && got) {
                // Answered, but without a size: a generated file from a server that ignores Range (a media
                // server's subtitle stream). Taken whole if it is small; reads are then served from chunk_.
                if (fetch(0, kDavRangeMax + 1, nullptr, &e) && static_cast<int64_t>(chunk_.size()) <= kDavRangeMax) {
                    len = static_cast<int64_t>(chunk_.size());
                } else {
                    chunk_.clear();
                    if (e.empty()) e = "the server gives no file size";
                }
            }
            if (len < 0) {
                err = e.empty() ? httpError(code, rc, curl_) : e;
                return false;
            }
        }
        size_ = len;
        return true;
    }

    ~DavFile() override {
        if (curl_) curl_easy_cleanup(curl_);
    }

    int64_t size() const override { return size_; }
    int64_t bytesFetched() const override { return fetched_; }
    std::string fileName() const override { return uri_.url.empty() ? std::string() : dispositionFileName(disposition_); }

    void limitRequest(int64_t bytes) override { rangeMax_ = std::clamp(bytes, kDavRange, kDavRangeMax); }
    int read(uint8_t* out, int n) override {
        if (n <= 0) return 0;
        if (pos_ >= size_) return 0;
        if (pos_ < chunkOff_ || pos_ >= chunkOff_ + static_cast<int64_t>(chunk_.size())) {
            // Reading straight on (a download): double the range up to 32 MB, since every request
            // costs the server a lookup (Jellyfin 4 MB: 46 MB/s, 32 MB: 72 MB/s on the user's LAN).
            // After a jump (seeking in playback) start small again for a quick answer.
            // Small reads (thumbnails): 256 KiB after a jump, at most 4 MB.
            const bool sequential = !chunk_.empty() && pos_ == chunkOff_ + static_cast<int64_t>(chunk_.size());
            rangeLen_ = sequential ? std::min<int64_t>(rangeLen_ * 2, small_ ? kDavSmallRangeMax : rangeMax_)
                                   : (small_ ? kDavSmallRange : kDavRange);
            const int64_t want = std::min<int64_t>(rangeLen_, size_ - pos_);
            std::string e;
            bool fetched = false;
            // A long transfer sees dropped connections now and then: back off and retry.
            for (int attempt = 0; attempt < 6 && !fetched; ++attempt) {
                if (attempt > 0) {
                    // (A small reader's caller may have given up meanwhile: no more tries then.)
                    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(250 << attempt);
                    while (std::chrono::steady_clock::now() < until && !(cancelled_ && cancelled_())) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
                if (cancelled_ && cancelled_()) break;
                fetched = fetch(pos_, want, nullptr, &e);
            }
            if (!fetched) return -1;
            chunkOff_ = pos_;
        }
        const size_t at = static_cast<size_t>(pos_ - chunkOff_);
        const size_t take = std::min<size_t>(static_cast<size_t>(n), chunk_.size() - at);
        std::memcpy(out, chunk_.data() + at, take);
        pos_ += static_cast<int64_t>(take);
        return static_cast<int>(take);
    }

    bool seek(int64_t p) override {
        if (p < 0) return false;
        pos_ = p;
        return true;
    }

private:
    // Fetches [from, from+len) into chunk_.
    bool fetch(int64_t from, int64_t len, int64_t* total, std::string* err) {
        Collected col;
        col.limit = len;
        davPrepare(curl_, uri_, cred_, uri_.path, col);
        watchCancel();
        const std::string range = std::to_string(from) + "-" + std::to_string(from + len - 1);
        curl_easy_setopt(curl_, CURLOPT_RANGE, range.c_str());
        const CURLcode rc = curl_easy_perform(curl_);
        if (rc == CURLE_ABORTED_BY_CALLBACK) {
            if (err) *err = kRemoteCancelled;
            return false;
        }
        long code = 0;
        curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &code);
        if (!(rc == CURLE_OK || (rc == CURLE_WRITE_ERROR && col.received >= len)) ||
            (code != 206 && !(code == 200 && from == 0)) || col.body.empty()) {
            if (err) *err = httpError(code, rc, curl_);
            return false;
        }
        fetched_ += static_cast<int64_t>(col.body.size());
        if (!col.disposition.empty()) disposition_ = col.disposition;
        if (total) {
            const size_t slash = col.contentRange.find('/');
            *total = slash == std::string::npos ? -1 : std::atoll(col.contentRange.c_str() + slash + 1);
        }
        chunk_.swap(col.body);  // no copy of up to 32 MB
        return true;
    }

    // A small reader's request ends (about once a second curl asks, also while nothing arrives) once the
    // caller gives up: the player quits, a video starts, the vault locks.
    static int cancelCheck(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        const auto* f = static_cast<const DavFile*>(ud);
        return f->cancelled_ && f->cancelled_() ? 1 : 0;
    }
    void watchCancel() {
        if (!cancelled_) return;
        curl_easy_setopt(curl_, CURLOPT_XFERINFOFUNCTION, &DavFile::cancelCheck);
        curl_easy_setopt(curl_, CURLOPT_XFERINFODATA, this);
        curl_easy_setopt(curl_, CURLOPT_NOPROGRESS, 0L);
    }

    std::function<bool()> cancelled_;
    RemoteUri uri_;
    SmbShare cred_;
    std::string disposition_;
    CURL* curl_ = nullptr;
    int64_t size_ = 0;
    int64_t pos_ = 0;
    int64_t chunkOff_ = 0;
    std::string chunk_;
    int64_t rangeLen_ = kDavRange;  // grows while reading sequentially
    int64_t rangeMax_ = kDavRangeMax;
    bool small_ = false;
    int64_t fetched_ = 0;
};

}  // namespace
#endif

// ---------------------------------------------------------------- facade --
namespace {
bool listServer(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                const std::function<bool()>& cancelled);
std::unique_ptr<RemoteFile> openServer(const std::string& uri, std::string& err, bool smallReads,
                                       std::function<bool()> cancelled);

// After an access: a success marks the login as working on that server; a refusal is a refused
// login (remembered, so it is not sent again), unless that login already worked on the server:
// then it is a folder or file the login may not open.
void noteAccess(const std::string& uri, bool ok, std::string& err) {
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    if (ok) {
        creds.noteLoginWorked(uri);
    } else if (err == kRemoteForbidden || isRemoteLoginError(err)) {
        err = creds.noteLoginRefused(uri) ? kRemoteLoginError : kRemotePermissionError;
    }
}
}  // namespace

void remoteForgetHostKey(const std::string& host, int port) {
    const char* home = std::getenv("HOME");
    const std::string file = std::string(home ? home : ".") + "/.config/pixelvr/known_hosts";
    std::ifstream in(file);
    if (!in.is_open() || host.empty()) return;
    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        return s;
    };
    // The names a known_hosts line uses for it: "host" on port 22, else "[host]:port".
    const std::string name = lower(port == 0 || port == 22 ? host : "[" + host + "]:" + std::to_string(port));
    std::string kept, line;
    bool changed = false;
    while (std::getline(in, line)) {
        const std::string hosts = lower(line.substr(0, line.find_first_of(" \t")));
        bool match = false;
        std::size_t b = 0;
        while (b <= hosts.size()) {  // a comma-separated list of names
            const std::size_t e = std::min(hosts.find(',', b), hosts.size());
            if (hosts.compare(b, e - b, name) == 0 && e - b == name.size()) match = true;
            b = e + 1;
        }
        if (match) {
            changed = true;
        } else {
            kept += line + "\n";
        }
    }
    const bool readAll = !in.bad();  // (a read error: `kept` would be cut short)
    in.close();
    if (!changed || !readAll) return;
    // Replaced only by a complete copy: a cut-off or empty known_hosts would trust any key the next
    // server shows ("first contact"). Private like the original (0600).
    const std::string tmp = file + ".tmp";
    std::error_code ec;
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    if (ok) {
        std::size_t done = 0;
        while (ok && done < kept.size()) {
            const ssize_t w = ::write(fd, kept.data() + done, kept.size() - done);
            if (w < 0 && errno == EINTR) continue;
            ok = w > 0;
            if (ok) done += static_cast<std::size_t>(w);
        }
        ok = ::fsync(fd) == 0 && ok;
        ok = ::close(fd) == 0 && ok;
    }
    if (ok) {
        std::filesystem::rename(tmp, file, ec);
        ok = !ec;
    }
    if (!ok) {
        std::filesystem::remove(tmp, ec);
        PIXELVR_LOG_WARN("SFTP: a host key could not be removed from known_hosts (left as it was)");
    }
}

bool remoteList(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                const std::function<bool()>& cancelled) {
    // No try with a login known to be missing or refused there (a wrong password is not sent again).
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    if (creds.loginBlocked(uri)) {
        err = kRemoteLoginError;
        return false;
    }
    const bool ok = listServer(uri, out, err, cancelled);
    noteAccess(uri, ok, err);
    return ok;
}

std::unique_ptr<RemoteFile> remoteOpen(const std::string& uri, std::string& err, bool smallReads,
                                       std::function<bool()> cancelled) {
    SmbCredentialsManager& creds = SmbCredentialsManager::instance();
    if (creds.loginBlocked(uri)) {
        err = kRemoteLoginError;
        return nullptr;
    }
    std::unique_ptr<RemoteFile> f = openServer(uri, err, smallReads, std::move(cancelled));
    if (!f && err == kRemoteCancelled) return nullptr;  // (stopped by the caller: says nothing about the login)
    noteAccess(uri, f != nullptr, err);
    return f;
}

void remoteDropIdleConns() {
#ifdef PIXELVR_HAVE_LIBSSH
    dropIdleSmallConnsNow();
#endif
}

namespace netplay {
namespace {
std::atomic<int> gOpenStreams{0};
std::atomic<int> gCushioned{0};  // open streams whose read-ahead is well filled
std::atomic<int> gWaiting{0};  // reads (or a reader waiting for data) in progress right now
std::atomic<int64_t> gLastReadMs{0};
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
// A playing video reads at least every few hundred ms (its decoder, or the read-ahead topping up its
// buffer); paused with a full buffer, nothing reads.
constexpr int64_t kIdleAfterMs = 3000;
}  // namespace
void streamOpened() {
    gLastReadMs.store(nowMs());
    gOpenStreams.fetch_add(1);
}
void streamClosed() { gOpenStreams.fetch_sub(1); }
void noteRead() { gLastReadMs.store(nowMs(), std::memory_order_relaxed); }
void waitBegin() {
    gWaiting.fetch_add(1);
    noteRead();
}
void waitEnd() {
    noteRead();
    gWaiting.fetch_sub(1);
}
int openStreams() { return std::max(0, gOpenStreams.load()); }
void cushionOn() { gCushioned.fetch_add(1); }
void cushionOff() { gCushioned.fetch_sub(1); }
bool backgroundMayRead() {
    const int open = gOpenStreams.load();
    return open <= 0 || gCushioned.load() >= open;
}
namespace {
constexpr int64_t kSilentServerMs = 60000;
std::mutex gSilentMutex;
std::map<std::string, int64_t> gSilentServers;  // host (lower case) -> when it did not answer
std::string smbHostOf(const std::string& uri) {
    if (uri.rfind("smb://", 0) != 0) return {};
    std::string host = uri.substr(6, uri.find('/', 6) == std::string::npos ? std::string::npos : uri.find('/', 6) - 6);
    if (const auto at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return host;
}
}  // namespace
void smbServerSilent(const std::string& uri) {
    const std::string host = smbHostOf(uri);
    if (host.empty()) return;
    std::lock_guard<std::mutex> lk(gSilentMutex);
    gSilentServers[host] = nowMs();
}
void smbServerAnswered(const std::string& uri) {
    std::lock_guard<std::mutex> lk(gSilentMutex);
    if (!gSilentServers.empty()) gSilentServers.erase(smbHostOf(uri));
}
bool smbServerQuiet(const std::string& uri) {
    if (gOpenStreams.load() <= 0) return false;
    std::lock_guard<std::mutex> lk(gSilentMutex);
    if (gSilentServers.empty()) return false;
    const auto it = gSilentServers.find(smbHostOf(uri));
    return it != gSilentServers.end() && nowMs() - it->second < kSilentServerMs;
}
bool busy() {
    if (gOpenStreams.load() <= 0) return false;
    // A read that has not come back (a slow or stalled link, a busy server) is buffering, however long ago
    // it started.
    return gWaiting.load() > 0 || nowMs() - gLastReadMs.load(std::memory_order_relaxed) < kIdleAfterMs;
}
}  // namespace netplay

std::unique_ptr<EditFs> makeSftpEditFs(const std::string& uri, std::function<bool()> interrupted, EditError& why) {
    why = EditError::Failed;
#ifdef PIXELVR_HAVE_LIBSSH
    RemoteUri u;
    if (!parseRemoteUri(uri, u) || u.protocol != "sftp" || !u.url.empty()) return nullptr;
    std::string err;
    // (The connection the listings use: a login that worked there works here. A dropped one: a new one.)
    std::shared_ptr<SshConn> conn = cachedConn(u, credentialsFor(u), false, err);
    if (conn && !ssh_is_connected(conn->session)) conn = cachedConn(u, credentialsFor(u), true, err);
    if (!conn) {
        why = isRemoteLoginError(err) ? EditError::Login : EditError::Network;
        return nullptr;
    }
    return std::make_unique<SftpEditFs>(std::move(conn), std::move(interrupted));
#else
    (void)uri;
    (void)interrupted;
    return nullptr;
#endif
}

EditError replaceDavFile(const std::string& uri, const std::string& body) {
#ifdef PIXELVR_HAVE_CURL
    RemoteUri parsed;
    if (!parseRemoteUri(uri, parsed) || (parsed.protocol != "dav" && parsed.protocol != "davs")) return EditError::Failed;
    if (SmbCredentialsManager::instance().loginBlocked(uri)) return EditError::Login;
    return davReplaceFile(parsed, body);
#else
    (void)uri;
    (void)body;
    return EditError::Unsupported;
#endif
}

OrientationWriteResult writeDavJpegOrientation(const std::string& uri, int target, int64_t expectSize,
                                               int64_t expectMtime, const std::function<bool()>& interrupted) {
    OrientationWriteResult res;
    RemoteUri u;
    if (!parseRemoteUri(uri, u) || !u.url.empty() || u.protocol == "sftp") return res;
#ifdef PIXELVR_HAVE_CURL
    return davWriteJpegOrientation(u, target, expectSize, expectMtime, interrupted);
#else
    (void)target;
    (void)expectSize;
    (void)expectMtime;
    (void)interrupted;
    return res;
#endif
}

bool remoteDelete(const std::string& uri, bool isDir, std::string& err, const std::atomic<bool>* stop) {
    // No try with a login known to be missing or refused there (as remoteList).
    if (SmbCredentialsManager::instance().loginBlocked(uri)) {
        err = kRemoteLoginError;
        return false;
    }
    RemoteUri u;
    if (!parseRemoteUri(uri, u) || !u.url.empty()) {
        err = "not a network address";
        return false;
    }
    if (u.protocol == "sftp") {
#ifdef PIXELVR_HAVE_LIBSSH
        return sftpDelete(u, stop, err);
#else
        (void)stop;
        err = "SFTP support not built";
        return false;
#endif
    }
#ifdef PIXELVR_HAVE_CURL
    return davDelete(u, isDir, stop, err);
#else
    (void)isDir;
    (void)stop;
    err = "WebDAV support not built";
    return false;
#endif
}

namespace {
bool listServer(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                const std::function<bool()>& cancelled) {
    RemoteUri u;
    if (!parseRemoteUri(uri, u)) {
        err = "not a network address";
        return false;
    }
    if (!u.url.empty()) {
        err = "not a folder";
        return false;
    }
    if (u.protocol == "sftp") {
#ifdef PIXELVR_HAVE_LIBSSH
        return sftpList(u, out, err, cancelled);
#else
        err = "SFTP support not built";
        return false;
#endif
    }
#ifdef PIXELVR_HAVE_CURL
    return davList(u, out, err, cancelled);
#else
    err = "WebDAV support not built";
    return false;
#endif
}

std::unique_ptr<RemoteFile> openServer(const std::string& uri, std::string& err, bool smallReads,
                                       std::function<bool()> cancelled) {
    RemoteUri u;
    if (!parseRemoteUri(uri, u)) {
        err = "not a network address";
        return nullptr;
    }
    if (u.protocol == "sftp") {
#ifdef PIXELVR_HAVE_LIBSSH
        auto f = std::make_unique<SftpFile>();
        // (Never a vault share's connection kept for later: it would outlive locking the vault.)
        (void)cancelled;  // (libssh waits cannot be interrupted: small reads have a short timeout instead)
        if (!f->open(u, err, smallReads, smallReads && !SmbCredentialsManager::isVaultShareUri(uri))) return nullptr;
        return f;
#else
        (void)smallReads;
        err = "SFTP support not built";
        return nullptr;
#endif
    }
#ifdef PIXELVR_HAVE_CURL
    auto f = std::make_unique<DavFile>();
    if (!f->open(u, err, smallReads, std::move(cancelled))) return nullptr;
    return f;
#else
    (void)smallReads;
    (void)cancelled;
    err = "WebDAV support not built";
    return nullptr;
#endif
}
}  // namespace

}  // namespace pixelvr
