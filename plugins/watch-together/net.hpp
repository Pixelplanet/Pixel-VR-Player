#pragma once
// The network layer for Watch Together (docs/WATCH_TOGETHER.md sections 1.5, 2, 8):
// DNS in a short-lived detached thread that answers through a pipe, non-blocking
// connect over each address in turn, and a non-blocking TLS handshake with
// Mbed TLS. Nothing here ever blocks the plugin's loop: the player's stdin is
// read in the same poll. Everything from the network is untrusted, so lines are
// size- and rate-limited.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md5.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

namespace watchtogether {
namespace net {

inline constexpr size_t kMaxLine = 256u * 1024;  // a line over this disconnects
inline constexpr int kMaxLinesPerSecond = 200;   // a flood disconnects
inline constexpr int kMaxLinesPerTurn = 50;      // so the player is always read
inline constexpr size_t kMaxSendBuffer = 64u * 1024;
inline constexpr size_t kMaxUsers = 32;

// ---------------------------------------------------------------- addresses

struct Address {
    sockaddr_storage addr{};
    socklen_t len = 0;
    bool privateIp = false;
};

inline bool isPrivateIpv4(uint32_t a) {  // a in network byte order
    const uint32_t h = ntohl(a);
    return (h >> 24) == 127 || (h >> 24) == 10 || (h >> 20) == 0xAC1 ||  // 172.16/12
           (h >> 16) == 0xC0A8 ||                                         // 192.168/16
           (h >> 16) == 0xA9FE;                                           // 169.254/16
}

inline bool isPrivateIp(const sockaddr* sa) {
    if (sa->sa_family == AF_INET) {
        return isPrivateIpv4(reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr);
    }
    if (sa->sa_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr.s6_addr;
        static const unsigned char loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        if (std::memcmp(a, loopback, 16) == 0) return true;            // ::1
        if ((a[0] & 0xFE) == 0xFC) return true;                        // fc00::/7
        if (a[0] == 0xFE && (a[1] & 0xC0) == 0x80) return true;        // fe80::/10
        static const unsigned char mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
        if (std::memcmp(a, mapped, 12) == 0) {                         // IPv4-mapped
            uint32_t v4;
            std::memcpy(&v4, a + 12, 4);
            return isPrivateIpv4(v4);
        }
        return false;
    }
    return false;
}

// The typed host looks like a home address: a private IP literal, localhost, a
// name without a dot, or a name ending in .local / .lan / .home.arpa. IP literals
// are parsed BEFORE the "no dot" rule: an IPv6 literal has no dot and would
// otherwise look like a home name whatever its address.
inline bool hostLooksHome(std::string host) {
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (host == "localhost" || host == "localhost.") return true;
    in_addr a4{};
    in6_addr a6{};
    if (inet_pton(AF_INET, host.c_str(), &a4) == 1) return isPrivateIpv4(a4.s_addr);
    if (inet_pton(AF_INET6, host.c_str(), &a6) == 1) {
        sockaddr_in6 sa{};
        sa.sin6_family = AF_INET6;
        sa.sin6_addr = a6;
        return isPrivateIp(reinterpret_cast<sockaddr*>(&sa));
    }
    if (host.find('.') == std::string::npos) return true;  // a name without a dot
    const char* suffixes[] = {".local", ".lan", ".home.arpa"};
    for (const char* s : suffixes) {
        const size_t n = std::strlen(s);
        if (host.size() > n && host.compare(host.size() - n, n, s) == 0) return true;
    }
    return false;
}

// Splits "host", "host:port", "[v6]" or "[v6]:port". No port means 8999.
inline bool splitHostPort(const std::string& text, std::string& host, std::string& port) {
    port = "8999";
    const size_t a = text.find_first_not_of(" \t");
    const size_t b = text.find_last_not_of(" \t");
    if (a == std::string::npos) return false;
    const std::string t = text.substr(a, b - a + 1);
    if (t.empty() || t.size() > 255) return false;
    if (t[0] == '[') {
        const size_t close = t.find(']');
        if (close == std::string::npos) return false;
        host = t.substr(1, close - 1);
        if (close + 1 < t.size()) {
            if (t[close + 1] != ':') return false;
            port = t.substr(close + 2);
        }
    } else {
        const size_t colon = t.rfind(':');
        if (colon != std::string::npos && t.find(':') == colon) {  // exactly one colon: host:port
            host = t.substr(0, colon);
            port = t.substr(colon + 1);
        } else {
            host = t;  // no port, or a bare IPv6 literal
        }
    }
    if (host.empty() || host.size() > 253 || port.empty() || port.size() > 5) return false;
    for (char c : port) {
        if (c < '0' || c > '9') return false;
    }
    const int p = std::atoi(port.c_str());
    if (p <= 0 || p > 65535) return false;
    return true;
}

// ---------------------------------------------------------------- DNS

// getaddrinfo in a short-lived detached thread; the answer arrives through a
// pipe, so the loop never waits on it. Answers carry a generation; stale ones
// are dropped. The writer never blocks (non-blocking pipe): a full pipe drops
// the answer rather than hanging a thread forever. Each answer is written in
// one write() of at most PIPE_BUF bytes, so it is atomic and the reader never
// sees half an answer.
class Dns {
    static_assert(9 + 16 * sizeof(Address) <= 4096,  // PIPE_BUF: atomic writes
                  "a DNS answer must fit in one atomic pipe write");
public:
    Dns() {
        int p[2];
        if (pipe2(p, O_CLOEXEC | O_NONBLOCK) == 0) {
            readFd_ = p[0];
            writeFd_ = p[1];
        }
    }
    ~Dns() {
        if (readFd_ >= 0) close(readFd_);
        if (writeFd_ >= 0) close(writeFd_);
    }
    Dns(const Dns&) = delete;
    Dns& operator=(const Dns&) = delete;

    int readFd() const { return readFd_; }
    uint64_t generation() const { return generation_.load(); }

    void start(const std::string& host, const std::string& port) {
        if (readFd_ < 0) return;
        const uint64_t gen = ++generation_;
        const int wd = dup(writeFd_);  // the thread owns this copy
        if (wd < 0) return;
        std::thread([this, host, port, gen, wd]() {
            addrinfo hints{};
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* res = nullptr;
            const int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
            std::vector<Address> out;
            if (rc == 0 && res) {
                for (addrinfo* a = res; a && out.size() < 16; a = a->ai_next) {
                    if (a->ai_addrlen > sizeof(sockaddr_storage)) continue;
                    Address ad;
                    std::memcpy(&ad.addr, a->ai_addr, a->ai_addrlen);
                    ad.len = static_cast<socklen_t>(a->ai_addrlen);
                    ad.privateIp = isPrivateIp(a->ai_addr);
                    out.push_back(ad);
                }
                freeaddrinfo(res);
            }
            std::lock_guard<std::mutex> lock(writeMutex_);  // answers never interleave
            // One single write for the whole answer: at most 9 + 16 * sizeof(Address)
            // bytes, under PIPE_BUF, so it is atomic on the non-blocking pipe. The
            // reader then always sees complete answers, never half of one (half an
            // answer read as EAGAIN looked like corruption and failed the lookup).
            unsigned char msg[9 + 16 * sizeof(Address)];
            const size_t count = out.size();
            msg[0] = 'D';
            msg[1] = 'N';
            msg[2] = 'S';
            msg[3] = static_cast<unsigned char>(gen & 0xFF);
            msg[4] = static_cast<unsigned char>((gen >> 8) & 0xFF);
            msg[5] = static_cast<unsigned char>((gen >> 16) & 0xFF);
            msg[6] = static_cast<unsigned char>((gen >> 24) & 0xFF);
            msg[7] = static_cast<unsigned char>(rc == 0 ? 1 : 0);
            msg[8] = static_cast<unsigned char>(count & 0xFF);
            size_t len = 9;
            for (const Address& ad : out) {
                std::memcpy(msg + len, &ad, sizeof(Address));
                len += sizeof(Address);
            }
            // atomic: all of it or none; a full pipe drops the answer (it is stale anyway)
            const ssize_t put = ::write(wd, msg, len);
            (void)put;
            close(wd);
        }).detach();
    }

    // Call when the pipe is readable, repeatedly until it returns 0.
    // Returns 1 = complete answer (fills out, answerGen and ok), 0 = nothing
    // (complete) read, -1 = corrupt.
    int poll(std::vector<Address>& out, uint64_t& answerGen, bool& ok) {
        unsigned char header[9];
        const ssize_t n = ::read(readFd_, header, sizeof(header));
        if (n == 0) return 0;
        if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        if (n != (ssize_t)sizeof(header) || header[0] != 'D' || header[1] != 'N' || header[2] != 'S') return -1;
        const uint64_t gen = header[3] | ((uint64_t)header[4] << 8) | ((uint64_t)header[5] << 16) |
                             ((uint64_t)header[6] << 24);
        ok = header[7] != 0;
        const size_t count = header[8];
        out.clear();
        for (size_t i = 0; i < count; ++i) {
            Address ad;
            size_t got = 0;
            while (got < sizeof(Address)) {
                const ssize_t r = ::read(readFd_, reinterpret_cast<char*>(&ad) + got, sizeof(Address) - got);
                if (r > 0) {
                    got += static_cast<size_t>(r);
                    continue;
                }
                if (r < 0 && errno == EINTR) continue;
                return -1;  // partial answer: the stream is corrupt
            }
            out.push_back(ad);
        }
        answerGen = gen;
        return 1;
    }

private:
    int readFd_ = -1;
    int writeFd_ = -1;
    std::atomic<uint64_t> generation_{0};
    std::mutex writeMutex_;
};

// ---------------------------------------------------------------- CA certificates

// The first file that loads: $SSL_CERT_FILE, then the usual system places.
// Parsing is permissive: a few unreadable entries are fine; none loads means no CA.
inline bool loadCaCertificates(mbedtls_x509_crt* chain, std::string& usedPath) {
    const char* candidates[4] = {nullptr, "/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/cert.pem",
                                 "/etc/pki/tls/certs/ca-bundle.crt"};
    if (const char* env = getenv("SSL_CERT_FILE")) candidates[0] = env;
    for (const char* path : candidates) {
        if (!path || !*path) continue;
        mbedtls_x509_crt_init(chain);
        const int ret = mbedtls_x509_crt_parse_file(chain, path);
        if (ret >= 0 && chain->raw.p != nullptr) {
            usedPath = path;
            return true;
        }
        mbedtls_x509_crt_free(chain);
    }
    mbedtls_x509_crt_init(chain);
    return false;
}

inline std::string md5Hex(const std::string& text) {
    unsigned char out[16];
    mbedtls_md5(reinterpret_cast<const unsigned char*>(text.data()), text.size(), out);
    char hex[33];
    for (int i = 0; i < 16; ++i) std::snprintf(hex + 2 * i, 3, "%02x", out[i]);
    return std::string(hex, 32);
}

// ---------------------------------------------------------------- connection

// One server connection. Driven by poll() once per loop turn; every stage has a
// deadline (10 s each, design 1.5). The protocol above the transport (TLS answer,
// Hello) is driven by main through the small public methods below.
class Conn {
public:
    enum class State {
        Idle,           // no socket
        Dns,            // lookup running
        Connect,        // non-blocking connect
        WaitTlsAnswer,  // sent {"TLS":{"startTLS":"send"}}, waiting for the answer line (plain)
        TlsHandshake,   // Mbed TLS handshake in progress
        Open,           // transport ready (plain or TLS): main speaks the protocol
        Failed,         // error() says why
    };

    ~Conn() { close(); }

    State state() const { return state_; }
    const std::string& error() const { return error_; }
    int fd() const { return fd_; }
    bool tlsActive() const { return tlsActive_; }
    bool certVerified() const { return certVerified_; }
    bool home() const { return home_; }
    size_t bufferedInput() const { return inBuf_.size(); }
    size_t outBuffered() const { return outBuf_.size(); }

    void start(const std::string& host, const std::string& port, bool home, bool strict, long long nowMs) {
        close();
        host_ = host;
        port_ = port;
        home_ = home;
        strict_ = strict;
        state_ = State::Dns;
        stageStarted_ = nowMs;
        dnsGen_ = dns_.generation() + 1;
        dns_.start(host, port);
    }

    void close() {
        freeTls();
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        inBuf_.clear();
        outBuf_.clear();
        addresses_.clear();
        addrIndex_ = 0;
        state_ = State::Idle;
        error_.clear();
        linesWindow_.clear();
        tlsWantWrite_ = false;
        certVerified_ = false;
    }

    void fail(const std::string& why) {
        error_ = why;
        close();
        state_ = State::Failed;
        error_ = why;
    }

    // Queues one protocol line (without the terminator). False when the buffer
    // is full: we drop rather than block the loop.
    bool sendLine(const std::string& line) {
        if (state_ != State::Open) return false;
        if (outBuf_.size() + line.size() + 2 > kMaxSendBuffer) return false;
        outBuf_ += line;
        outBuf_ += "\r\n";
        return true;
    }

    // The server answered startTLS "true": begin the handshake. False on setup failure.
    bool startTls() {
        if (!setupTls()) return false;
        state_ = State::TlsHandshake;
        stageStarted_ = 0;  // caller sets the deadline
        return handshakeStep();
    }

    // The server answered "false" (or an old server errored): continue in plain.
    void usePlain() {
        state_ = State::Open;
        inBuf_.clear();  // anything behind the answer line was not protected
    }

    void markOpen() { state_ = State::Open; }

    short events() const {
        if (fd_ < 0) return 0;
        short e = POLLIN;
        if (state_ == State::Connect || !outBuf_.empty() || tlsWantWrite_) e |= POLLOUT;
        return e;
    }

    int dnsFd() const { return state_ == State::Dns ? dns_.readFd() : -1; }

    void setStageDeadline(long long nowMs) { stageStarted_ = nowMs; }

    // Once per loop turn. revents are for fd(), dnsRevents for dnsFd().
    void poll(short revents, short dnsRevents, long long nowMs) {
        if (state_ == State::Failed || state_ == State::Idle) return;
        if (state_ != State::Open && stageStarted_ > 0 && nowMs - stageStarted_ > 10000) {
            fail("timeout");
            return;
        }
        switch (state_) {
            case State::Dns: {
                if (!(dnsRevents & (POLLIN | POLLHUP | POLLERR))) break;
                for (int i = 0; i < 64; ++i) {
                    std::vector<Address> out;
                    uint64_t gen = 0;
                    bool ok = false;
                    const int r = dns_.poll(out, gen, ok);
                    if (r == 0) break;
                    if (r < 0) {
                        fail("dns");  // a corrupt pipe
                        return;
                    }
                    // The generation is compared BEFORE ok: a failed answer of a
                    // stale lookup (a previous Join that was left or timed out)
                    // must not fail this one.
                    if (gen != dnsGen_) continue;  // stale answer
                    if (!ok || out.empty()) {
                        fail("dns");
                        return;
                    }
                    addresses_ = std::move(out);
                    addrIndex_ = 0;
                    // Home needs the connected address to be private too; the
                    // first answer decides tentatively, onConnected confirms.
                    home_ = home_ && addresses_[0].privateIp;
                    tryNextAddress(nowMs);
                    return;
                }
                break;
            }
            case State::Connect: {
                if (revents & (POLLOUT | POLLERR | POLLHUP)) {
                    int err = 0;
                    socklen_t n = sizeof(err);
                    getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &n);
                    if (err == 0) {
                        onConnected(nowMs);
                    } else {
                        ::close(fd_);
                        fd_ = -1;
                        tryNextAddress(nowMs);
                    }
                }
                break;
            }
            case State::WaitTlsAnswer:
            case State::Open: {
                if (revents & POLLOUT) flushOut();
                if (state_ != State::Open && state_ != State::WaitTlsAnswer) break;
                if (revents & (POLLIN | POLLHUP | POLLERR)) {
                    if (!readAvailable()) fail("closed");
                }
                break;
            }
            case State::TlsHandshake: {
                if (revents & (POLLIN | POLLOUT | POLLERR | POLLHUP)) {
                    if (!handshakeStep()) fail("tls");
                }
                break;
            }
            default:
                break;
        }
    }

    // The next complete line, if any. 1 = line, 0 = none, -1 = connection lost.
    int nextLine(std::string& line, long long nowMs) {
        for (;;) {
            const size_t nl = inBuf_.find('\n');
            if (nl == std::string::npos) {
                if (inBuf_.size() > kMaxLine) {
                    fail("line too long");
                    return -1;
                }
                return 0;
            }
            if (nl > kMaxLine) {
                fail("line too long");
                return -1;
            }
            linesWindow_.erase(std::remove_if(linesWindow_.begin(), linesWindow_.end(),
                                              [nowMs](long long t) { return nowMs - t > 1000; }),
                               linesWindow_.end());
            if (linesWindow_.size() >= static_cast<size_t>(kMaxLinesPerSecond)) {
                fail("flood");
                return -1;
            }
            linesWindow_.push_back(nowMs);
            line = inBuf_.substr(0, nl);
            inBuf_.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return 1;
        }
    }

private:
    void freeTls() {
        if (tlsActive_) {
            mbedtls_ssl_close_notify(&ssl_);  // best effort on a non-blocking socket
            tlsActive_ = false;
        }
        if (sslSetup_) {
            mbedtls_ssl_free(&ssl_);
            mbedtls_ssl_config_free(&conf_);
            mbedtls_x509_crt_free(&caChain_);
            mbedtls_ctr_drbg_free(&ctrDrbg_);
            mbedtls_entropy_free(&entropy_);
            sslSetup_ = false;
        }
    }

    void tryNextAddress(long long nowMs) {
        for (;;) {
            if (addrIndex_ >= addresses_.size()) {
                fail("connect");
                return;
            }
            const Address& ad = addresses_[addrIndex_++];
            fd_ = ::socket(ad.addr.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd_ < 0) continue;
            const int rc = ::connect(fd_, reinterpret_cast<const sockaddr*>(&ad.addr), ad.len);
            if (rc == 0) {
                onConnected(nowMs);
                return;
            }
            if (errno == EINPROGRESS) {
                state_ = State::Connect;
                stageStarted_ = nowMs;
                return;
            }
            ::close(fd_);
            fd_ = -1;
        }
    }

    void onConnected(long long nowMs) {
        sockaddr_storage peer{};
        socklen_t plen = sizeof(peer);
        if (getpeername(fd_, reinterpret_cast<sockaddr*>(&peer), &plen) == 0) {
            home_ = home_ && isPrivateIp(reinterpret_cast<sockaddr*>(&peer));
        }
        if (strict_) home_ = false;  // the test hook only tightens
        state_ = State::WaitTlsAnswer;
        stageStarted_ = nowMs;
        outBuf_ += "{\"TLS\":{\"startTLS\":\"send\"}}\r\n";
        flushOut();
    }

    bool setupTls() {
        psa_crypto_init();
        mbedtls_ssl_init(&ssl_);
        mbedtls_ssl_config_init(&conf_);
        mbedtls_x509_crt_init(&caChain_);
        mbedtls_ctr_drbg_init(&ctrDrbg_);
        mbedtls_entropy_init(&entropy_);
        sslSetup_ = true;
        bool ok = mbedtls_ctr_drbg_seed(&ctrDrbg_, mbedtls_entropy_func, &entropy_, nullptr, 0) == 0 &&
                  mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                              MBEDTLS_SSL_PRESET_DEFAULT) == 0;
        if (ok) mbedtls_ssl_conf_min_tls_version(&conf_, MBEDTLS_SSL_VERSION_TLS1_2);
        // At home a bad certificate is accepted (with a notice); in public it is refused.
        mbedtls_ssl_conf_authmode(&conf_, home_ ? MBEDTLS_SSL_VERIFY_OPTIONAL : MBEDTLS_SSL_VERIFY_REQUIRED);
        std::string caPath;
        const bool haveCa = loadCaCertificates(&caChain_, caPath);
        if (!haveCa && !home_) ok = false;  // public: without a CA we cannot check the server
        mbedtls_ssl_conf_ca_chain(&conf_, &caChain_, nullptr);
        mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &ctrDrbg_);
        if (ok) ok = mbedtls_ssl_setup(&ssl_, &conf_) == 0;
        // Always set the typed host as the expected name; an IP literal then
        // matches the certificate's IP names.
        if (ok) ok = mbedtls_ssl_set_hostname(&ssl_, host_.c_str()) == 0;
        if (ok) {
            mbedtls_ssl_set_bio(&ssl_, &fd_, mbedtls_net_send, mbedtls_net_recv, nullptr);
            tlsActive_ = true;
        }
        if (!ok) {
            freeTls();
            return false;
        }
        return true;
    }

    bool handshakeStep() {
        const int ret = mbedtls_ssl_handshake(&ssl_);
        if (ret == 0) {
            certVerified_ = mbedtls_ssl_get_verify_result(&ssl_) == 0;
            state_ = State::Open;
            tlsWantWrite_ = false;
            inBuf_.clear();  // bytes behind the "true" line were not protected
            return true;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
            tlsWantWrite_ = false;
            return true;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            tlsWantWrite_ = true;
            return true;
        }
        return false;
    }

    bool readAvailable() {
        char buf[16384];
        for (;;) {
            ssize_t n;
            if (tlsActive_) {
                n = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(buf), sizeof(buf));
                if (n == MBEDTLS_ERR_SSL_WANT_READ) return true;
                if (n == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    tlsWantWrite_ = true;
                    return true;
                }
            } else {
                n = ::recv(fd_, buf, sizeof(buf), MSG_DONTWAIT);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
                if (n < 0 && errno == EINTR) continue;
            }
            if (n > 0) {
                if (inBuf_.size() + static_cast<size_t>(n) > 2 * kMaxLine) return false;
                inBuf_.append(buf, static_cast<size_t>(n));
                if (static_cast<size_t>(n) < sizeof(buf)) return true;
                continue;
            }
            return false;  // 0 = closed, or a hard error
        }
    }

    void flushOut() {
        while (!outBuf_.empty() && fd_ >= 0) {
            ssize_t n;
            if (tlsActive_) {
                n = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char*>(outBuf_.data()), outBuf_.size());
                if (n == MBEDTLS_ERR_SSL_WANT_READ) return;
                if (n == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    tlsWantWrite_ = true;
                    return;
                }
            } else {
                n = ::send(fd_, outBuf_.data(), outBuf_.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
                if (n < 0 && errno == EINTR) continue;
            }
            if (n <= 0) {
                fail("write");
                return;
            }
            outBuf_.erase(0, static_cast<size_t>(n));
        }
        tlsWantWrite_ = false;
    }

    State state_ = State::Idle;
    std::string error_;
    int fd_ = -1;
    std::string host_, port_;
    bool home_ = false;
    bool strict_ = false;
    bool tlsActive_ = false;
    bool tlsWantWrite_ = false;
    bool certVerified_ = false;
    bool sslSetup_ = false;
    long long stageStarted_ = 0;
    uint64_t dnsGen_ = 0;
    Dns dns_;
    std::vector<Address> addresses_;
    size_t addrIndex_ = 0;
    std::string inBuf_;
    std::string outBuf_;
    std::vector<long long> linesWindow_;
    mbedtls_ssl_context ssl_{};
    mbedtls_ssl_config conf_{};
    mbedtls_x509_crt caChain_{};
    mbedtls_ctr_drbg_context ctrDrbg_{};
    mbedtls_entropy_context entropy_{};
};

}  // namespace net
}  // namespace watchtogether
