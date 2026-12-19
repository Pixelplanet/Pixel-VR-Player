// Checks the network list's own mDNS discovery (net/mdns_discovery.cpp) headlessly: the query it
// sends and how answers are put together, with made-up packets. Development tool, never released.
//
//   mdns_test            the packet checks; exits 1 on a mismatch
//   mdns_test --live     also asks the real network for SMB servers and prints how many answered
//                        (add --show for their names and addresses)

#include "net/mdns_discovery.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using pixelvr::mdns::Collector;
using pixelvr::mdns::Service;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

// A small DNS message writer for the test packets.
struct Packet {
    std::vector<uint8_t> b;
    void u16(unsigned v) {
        b.push_back(static_cast<uint8_t>(v >> 8));
        b.push_back(static_cast<uint8_t>(v & 0xFF));
    }
    void u32(unsigned v) {
        u16(v >> 16);
        u16(v & 0xFFFF);
    }
    // Labels of `dotted`, then either the end or a pointer to `ptr` (if not 0).
    void name(const std::string& dotted, unsigned ptr = 0) {
        std::size_t start = 0;
        while (start < dotted.size()) {
            std::size_t dot = dotted.find('.', start);
            if (dot == std::string::npos) dot = dotted.size();
            b.push_back(static_cast<uint8_t>(dot - start));
            b.insert(b.end(), dotted.begin() + static_cast<std::ptrdiff_t>(start),
                     dotted.begin() + static_cast<std::ptrdiff_t>(dot));
            start = dot + 1;
        }
        if (ptr != 0) {
            u16(0xC000 | ptr);
        } else {
            b.push_back(0);
        }
    }
    void label(const std::string& raw) {  // one label holding anything (dots, spaces, control bytes)
        b.push_back(static_cast<uint8_t>(raw.size()));
        b.insert(b.end(), raw.begin(), raw.end());
    }
    void header(unsigned id, unsigned flags, unsigned qd, unsigned an) {
        u16(id);
        u16(flags);
        u16(qd);
        u16(an);
        u16(0);
        u16(0);
    }
    // Record head: type, class IN, TTL 10; returns where the length goes.
    std::size_t record(unsigned type) {
        u16(type);
        u16(1);
        u32(10);
        const std::size_t at = b.size();
        u16(0);
        return at;
    }
    void endRecord(std::size_t at) {
        const std::size_t n = b.size() - at - 2;
        b[at] = static_cast<uint8_t>(n >> 8);
        b[at + 1] = static_cast<uint8_t>(n & 0xFF);
    }
};

// The answer a NAS gives (as Samba + avahi on a real one does): the question again, then PTR, TXT,
// SRV and A, names compressed against the question (offset 12) and the instance.
Packet nasAnswer(unsigned id, const std::string& instance, const char* ip) {
    Packet p;
    p.header(id, 0x8400, 1, 4);
    p.name("_smb._tcp.local");  // at 12: "_smb" 12, "_tcp" 17, "local" 22
    p.u16(12);
    p.u16(1);
    p.u16(0xC00C);  // PTR record owner: the type
    std::size_t at = p.record(12);
    const std::size_t instAt = p.b.size();
    p.label(instance);
    p.u16(0xC00C);
    p.endRecord(at);
    p.u16(0xC000 | static_cast<unsigned>(instAt));  // TXT (empty)
    at = p.record(16);
    p.b.push_back(0);
    p.endRecord(at);
    p.u16(0xC000 | static_cast<unsigned>(instAt));  // SRV 0 0 445 -> <instance>.local
    at = p.record(33);
    p.u16(0);
    p.u16(0);
    p.u16(445);
    const std::size_t hostAt = p.b.size();
    p.name("mynas", 22);
    p.endRecord(at);
    p.u16(0xC000 | static_cast<unsigned>(hostAt));  // A
    at = p.record(1);
    unsigned a[4] = {};
    std::sscanf(ip, "%u.%u.%u.%u", &a[0], &a[1], &a[2], &a[3]);
    for (unsigned v : a) p.b.push_back(static_cast<uint8_t>(v));
    p.endRecord(at);
    return p;
}

// Only the PTR (no SRV / A): the sender's address is used.
Packet ptrOnly(unsigned id, const std::string& instance, const std::string& type = "_smb._tcp.local") {
    Packet p;
    p.header(id, 0x8400, 0, 1);
    p.name(type);
    std::size_t at = p.record(12);
    p.label(instance);
    p.u16(0xC00C);
    p.endRecord(at);
    return p;
}

int live(bool show) {
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<Service> found = pixelvr::mdns::browse("_smb._tcp.local", 1200);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("live: %zu SMB server(s) answered in a %lld ms window\n", found.size(), ms);
    if (show) {
        for (const Service& s : found) {
            std::printf("  %s  %s  (%s port %u)\n", s.instance.c_str(), s.address.c_str(), s.host.c_str(), s.port);
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    bool doLive = false, show = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--live") == 0) doLive = true;
        if (std::strcmp(argv[i], "--show") == 0) show = true;
    }

    {
        const std::vector<uint8_t> q = pixelvr::mdns::buildPtrQuery("_smb._tcp.local", 0x1234);
        const uint8_t want[] = {0x12, 0x34, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 4, '_', 's', 'm', 'b', 4, '_', 't', 'c', 'p',
                                5, 'l', 'o', 'c', 'a', 'l', 0, 0, 12, 0, 1};
        check(q.size() == sizeof want && std::memcmp(q.data(), want, sizeof want) == 0,
              "query: one PTR question, our id, no flags");
    }
    {
        Collector c("_smb._tcp.local", 0x4242);
        const Packet p = nasAnswer(0x4242, "MyNas", "192.168.1.20");
        check(c.add(p.b.data(), p.b.size(), "192.168.1.99"), "full answer accepted");
        const auto s = c.services();
        check(s.size() == 1, "full answer: one server");
        if (s.size() == 1) {
            check(s[0].instance == "MyNas", "full answer: its name");
            check(s[0].address == "192.168.1.20", "full answer: address from the A record, not the sender");
            check(s[0].host == "mynas.local" && s[0].port == 445, "full answer: SRV target and port");
        }
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet p = ptrOnly(7, "Office PC");
        check(c.add(p.b.data(), p.b.size(), "10.0.0.5"), "PTR-only answer accepted");
        const auto s = c.services();
        check(s.size() == 1 && s[0].address == "10.0.0.5" && s[0].instance == "Office PC",
              "PTR only: the sender's address, name with its space");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet a = ptrOnly(7, "Box");
        const Packet b = nasAnswer(7, "BOX", "10.0.0.9");  // the same instance, other case, with its A
        c.add(a.b.data(), a.b.size(), "10.0.0.9");
        c.add(b.b.data(), b.b.size(), "10.0.0.9");
        c.add(a.b.data(), a.b.size(), "10.0.0.9");  // (asked three times: answered three times)
        const auto s = c.services();
        check(s.size() == 1 && s[0].instance == "Box" && s[0].port == 445, "repeated answers: one server, SRV merged");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet a = ptrOnly(7, "One");
        const Packet b = ptrOnly(7, "Two");
        c.add(a.b.data(), a.b.size(), "10.0.0.1");
        c.add(b.b.data(), b.b.size(), "10.0.0.2");
        const auto s = c.services();
        check(s.size() == 2 && s[0].instance == "One" && s[1].address == "10.0.0.2", "two servers, in order");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet p = ptrOnly(8, "Stranger");
        check(!c.add(p.b.data(), p.b.size(), "10.0.0.1") && c.services().empty(), "another id: ignored");
    }
    {
        Collector c("_smb._tcp.local", 7);
        Packet p = ptrOnly(7, "Asker");
        p.b[2] = 0;  // QR clear: a query
        check(!c.add(p.b.data(), p.b.size(), "10.0.0.1") && c.services().empty(), "a query: ignored");
    }
    {
        Collector c("_smb._tcp.local", 7);
        Packet p = ptrOnly(7, "Err");
        p.b[3] = 0x03;  // NXDOMAIN
        check(!c.add(p.b.data(), p.b.size(), "10.0.0.1"), "an error answer: ignored");
    }
    {
        Collector c("_smb._tcp.local", 0x4242);
        const Packet full = nasAnswer(0x4242, "MyNas", "192.168.1.20");
        bool anyCrash = false;
        for (std::size_t n = 0; n < full.b.size(); ++n) {  // every truncation: refused or partial, never past the end
            Collector t("_smb._tcp.local", 0x4242);
            t.add(full.b.data(), n, "1.2.3.4");
            for (const Service& s : t.services()) anyCrash = anyCrash || s.instance.empty();
        }
        check(!anyCrash, "truncated answers: no empty names");
        Collector t("_smb._tcp.local", 0x4242);
        check(!t.add(full.b.data(), full.b.size() - 3, "1.2.3.4") && t.services().empty(),
              "cut inside the last record: nothing of it kept");
        (void)c;
    }
    {
        Collector c("_smb._tcp.local", 7);
        Packet p;
        p.header(7, 0x8400, 0, 1);
        p.u16(0xC00C);  // owner points at itself: a loop
        p.record(12);
        check(!c.add(p.b.data(), p.b.size(), "10.0.0.1") && c.services().empty(), "a pointer loop: refused");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet p = ptrOnly(7, "Printer", "_ipp._tcp.local");
        check(c.add(p.b.data(), p.b.size(), "10.0.0.1") && c.services().empty(), "another service type: not listed");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet p = ptrOnly(7, "Loud", "_SMB._TCP.Local");
        check(c.add(p.b.data(), p.b.size(), "10.0.0.1") && c.services().size() == 1, "type matched in any case");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet p = ptrOnly(7, std::string("Bad\x01Name.v2\n"));
        c.add(p.b.data(), p.b.size(), "10.0.0.1");
        const auto s = c.services();
        check(s.size() == 1 && s[0].instance == "BadName.v2", "control characters dropped, dots kept");
    }
    {
        Collector c("_smb._tcp.local", 7);
        const Packet p = ptrOnly(7, std::string("\x01\x02"));
        c.add(p.b.data(), p.b.size(), "10.0.0.1");
        check(c.services().empty(), "a name of control characters only: not listed");
    }

    if (doLive) live(show);
    std::printf("%s\n", failures == 0 ? "all passed" : "FAILURES");
    return failures == 0 ? 0 : 1;
}
