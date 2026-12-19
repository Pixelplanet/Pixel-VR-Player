#include "net/mdns_discovery.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace pixelvr::mdns {

namespace {

constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypePtr = 12;
constexpr uint16_t kTypeSrv = 33;

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

// Reads a (possibly compressed) name at `pos` into its labels; `pos` moves past it in the record.
// False for a malformed one (out of bounds, a pointer loop, too long).
bool readName(const uint8_t* d, std::size_t len, std::size_t& pos, std::vector<std::string>& labels) {
    labels.clear();
    std::size_t p = pos;
    bool jumped = false;
    int jumps = 0;
    std::size_t total = 0;
    for (;;) {
        if (p >= len) return false;
        const uint8_t l = d[p];
        if ((l & 0xC0) == 0xC0) {
            if (p + 1 >= len || ++jumps > 32) return false;
            const std::size_t to = static_cast<std::size_t>(((l & 0x3F) << 8) | d[p + 1]);
            if (!jumped) pos = p + 2;
            jumped = true;
            p = to;
            continue;
        }
        if ((l & 0xC0) != 0) return false;  // (the 0x40 / 0x80 label kinds are not used)
        if (l == 0) {
            if (!jumped) pos = p + 1;
            return true;
        }
        if (p + 1 + l > len) return false;
        total += l + 1u;
        if (total > 255) return false;
        labels.emplace_back(reinterpret_cast<const char*>(d + p + 1), l);
        p += 1u + l;
    }
}

// The name as one lower-case key ("my nas._smb._tcp.local"), for comparing (DNS names are
// case-insensitive in ASCII).
std::string key(const std::vector<std::string>& labels) {
    std::string k;
    for (const std::string& l : labels) {
        if (!k.empty()) k += '.';
        for (const char c : l) k += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return k;
}

std::string key(const std::string& dotted) {
    std::string k;
    for (const char c : dotted) k += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    while (!k.empty() && k.back() == '.') k.pop_back();
    return k;
}

// The instance's own name as shown: its first label (which may hold dots and spaces), without
// control characters.
std::string shownLabel(const std::string& label) {
    std::string s;
    for (const char c : label) {
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) s += c;
    }
    return s;
}

}  // namespace

std::vector<uint8_t> buildPtrQuery(const std::string& serviceType, uint16_t id) {
    std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF),
                              0, 0,   // standard query
                              0, 1,   // one question
                              0, 0, 0, 0, 0, 0};
    std::size_t start = 0;
    while (start <= serviceType.size()) {
        std::size_t dot = serviceType.find('.', start);
        if (dot == std::string::npos) dot = serviceType.size();
        const std::size_t n = std::min<std::size_t>(dot - start, 63);
        if (n > 0) {
            q.push_back(static_cast<uint8_t>(n));
            q.insert(q.end(), serviceType.begin() + static_cast<std::ptrdiff_t>(start),
                     serviceType.begin() + static_cast<std::ptrdiff_t>(start + n));
        }
        start = dot + 1;
    }
    q.push_back(0);
    q.push_back(0);
    q.push_back(kTypePtr);
    q.push_back(0);
    q.push_back(1);  // class IN, QU bit clear (a legacy unicast query is answered by unicast anyway)
    return q;
}

bool Collector::add(const uint8_t* d, std::size_t len, const std::string& sourceAddr) {
    if (d == nullptr || len < 12) return false;
    if (be16(d) != id_) return false;          // not our query's answer
    if ((d[2] & 0x80) == 0) return false;      // a query, not a response
    if ((d[3] & 0x0F) != 0) return false;      // an error
    const unsigned qd = be16(d + 4);
    const unsigned records = static_cast<unsigned>(be16(d + 6)) + be16(d + 8) + be16(d + 10);
    std::size_t pos = 12;
    std::vector<std::string> name;
    for (unsigned i = 0; i < qd; ++i) {  // (a legacy unicast answer repeats the question)
        if (!readName(d, len, pos, name) || pos + 4 > len) return false;
        pos += 4;
    }
    std::vector<Ptr> ptrs;
    std::vector<Srv> srvs;
    std::vector<A> as;
    const std::string typeKey = key(type_);
    for (unsigned i = 0; i < records; ++i) {
        if (!readName(d, len, pos, name) || pos + 10 > len) return false;
        const uint16_t type = be16(d + pos);
        const uint16_t rdlen = be16(d + pos + 8);
        pos += 10;
        if (pos + rdlen > len) return false;
        const std::size_t rdata = pos;
        pos += rdlen;
        if (type == kTypePtr && key(name) == typeKey) {
            std::size_t p = rdata;
            std::vector<std::string> target;
            if (!readName(d, len, p, target) || p > rdata + rdlen || target.size() < 2) return false;
            // (Its first label is the instance; it must sit under the type asked for.)
            std::vector<std::string> under(target.begin() + 1, target.end());
            if (key(under) != typeKey) continue;
            ptrs.push_back({key(target), target.front(), sourceAddr});
        } else if (type == kTypeSrv) {
            if (rdlen < 7) return false;
            std::size_t p = rdata + 6;
            std::vector<std::string> target;
            if (!readName(d, len, p, target) || p > rdata + rdlen) return false;
            srvs.push_back({key(name), key(target), be16(d + rdata + 4)});
        } else if (type == kTypeA && rdlen == 4) {
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, d + rdata, buf, sizeof buf) == nullptr) continue;
            as.push_back({key(name), buf});
        }
    }
    for (Ptr& p : ptrs) {
        const bool known = std::any_of(ptrs_.begin(), ptrs_.end(), [&](const Ptr& o) { return o.key == p.key; });
        if (!known) ptrs_.push_back(std::move(p));
    }
    srvs_.insert(srvs_.end(), srvs.begin(), srvs.end());
    as_.insert(as_.end(), as.begin(), as.end());
    return true;
}

std::vector<Service> Collector::services() const {
    std::vector<Service> out;
    for (const Ptr& p : ptrs_) {
        const std::string& k = p.key;
        Service s;
        s.instance = shownLabel(p.label);
        s.address = p.source;
        for (auto it = srvs_.rbegin(); it != srvs_.rend(); ++it) {
            if (it->name != k) continue;
            s.host = it->target;
            s.port = it->port;
            break;
        }
        if (!s.host.empty()) {
            for (auto it = as_.rbegin(); it != as_.rend(); ++it) {
                if (it->name == s.host) {
                    s.address = it->address;
                    break;
                }
            }
        }
        if (s.instance.empty() || s.address.empty()) continue;
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<Service> browse(const std::string& serviceType, int windowMs) {
    windowMs = std::max(windowMs, 50);
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return {};
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = 0;  // an ordinary port: what makes it a legacy unicast query
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&any), sizeof any) != 0) {
        ::close(fd);
        return {};
    }
    const int ttl = 255;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);

    // Every IPv4 interface that is up, not loopback and can multicast (Wi-Fi, USB network, hotspot).
    std::vector<in_addr> ifs;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (const ifaddrs* i = list; i != nullptr; i = i->ifa_next) {
            if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET) continue;
            if ((i->ifa_flags & IFF_UP) == 0 || (i->ifa_flags & IFF_LOOPBACK) != 0 ||
                (i->ifa_flags & IFF_MULTICAST) == 0) {
                continue;
            }
            ifs.push_back(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr);
        }
        freeifaddrs(list);
    }
    if (ifs.empty()) {  // (none listed: let the routing table pick one)
        in_addr none{};
        none.s_addr = htonl(INADDR_ANY);
        ifs.push_back(none);
    }

    const auto now = [] { return std::chrono::steady_clock::now(); };
    const uint16_t id = static_cast<uint16_t>(
        1u + static_cast<unsigned>(now().time_since_epoch().count() % 65534));
    const std::vector<uint8_t> query = buildPtrQuery(serviceType, id);
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_port = htons(5353);
    inet_pton(AF_INET, "224.0.0.251", &group.sin_addr);
    auto sendAll = [&] {
        for (const in_addr& a : ifs) {
            setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &a, sizeof a);
            ::sendto(fd, query.data(), query.size(), MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&group),
                     sizeof group);
        }
    };

    Collector c(serviceType, id);
    const auto start = now();
    const auto end = start + std::chrono::milliseconds(windowMs);
    // Asked again a little later and again near the middle: a lost query (or answer) costs nothing.
    const std::chrono::milliseconds resend[] = {std::chrono::milliseconds(0), std::chrono::milliseconds(windowMs / 4),
                                                std::chrono::milliseconds(windowMs / 2)};
    std::size_t sent = 0;
    uint8_t buf[9000];
    for (;;) {
        const auto t = now();
        if (t >= end) break;
        while (sent < 3 && t >= start + resend[sent]) {
            sendAll();
            ++sent;
        }
        auto next = end;
        if (sent < 3) next = std::min(next, start + resend[sent]);
        const int waitMs = static_cast<int>(
            std::max<long long>(1, std::chrono::duration_cast<std::chrono::milliseconds>(next - t).count()));
        pollfd p{fd, POLLIN, 0};
        const int r = ::poll(&p, 1, waitMs);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;
        for (;;) {
            sockaddr_in from{};
            socklen_t fromLen = sizeof from;
            const ssize_t n = ::recvfrom(fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n <= 0) break;
            // mDNS responders answer from port 5353 (RFC 6762 6.7); anything else is not an answer.
            if (from.sin_port != htons(5353)) continue;
            char addr[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &from.sin_addr, addr, sizeof addr) == nullptr) continue;
            c.add(buf, static_cast<std::size_t>(n), addr);
        }
    }
    ::close(fd);
    return c.services();
}

}  // namespace pixelvr::mdns
