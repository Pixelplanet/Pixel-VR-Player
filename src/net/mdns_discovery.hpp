#pragma once
// Finds servers that advertise a DNS-SD service (here: SMB, "_smb._tcp.local") with a one-shot
// mDNS query of our own, asked as a "legacy unicast" query (RFC 6762 section 6.7): sent from an
// ordinary port to 224.0.0.251:5353, so every responder answers straight back to us by unicast.
//
// Why not only avahi: on the headset's Wi-Fi the multicast answers of a NAS mostly never arrive
// (measured: 1 in 6), unicast ones always do (8 of 8, ~10 ms). avahi asks by multicast and, with
// "avahi-browse -t", gives up after about a second: once its cache is empty (after sleep, or when
// the records expire) the NAS was missing from the Network list.
//
// browse() blocks for its window: call it off the frame thread (the browser's scan thread).

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace pixelvr::mdns {

struct Service {
    std::string instance;  // the advertised name ("My NAS"), control characters dropped
    std::string host;      // SRV target ("mynas.local"), empty if not told
    std::string address;   // IPv4, dotted: from the target's A record, else the answer's sender
    uint16_t port = 0;     // SRV port, 0 if not told
};

// A one-question PTR query for `serviceType` ("_smb._tcp.local") with the id `id` (not 0: a legacy
// unicast query is told apart by its id and source port).
std::vector<uint8_t> buildPtrQuery(const std::string& serviceType, uint16_t id);

// Gathers the answers to one query (any number of packets) and puts them together.
class Collector {
public:
    Collector(std::string serviceType, uint16_t id) : type_(std::move(serviceType)), id_(id) {}
    // One received packet from `sourceAddr` (dotted IPv4). False if it is no answer to our query or
    // malformed (then nothing of it is kept).
    bool add(const uint8_t* data, std::size_t len, const std::string& sourceAddr);
    // The services found so far, one per instance, in the order first seen.
    std::vector<Service> services() const;

private:
    struct Ptr {
        std::string key;    // full name, lower case ("my nas._smb._tcp.local")
        std::string label;  // its first label as sent ("My NAS")
        std::string source;
    };
    struct Srv {
        std::string name, target;
        uint16_t port = 0;
    };
    struct A {
        std::string name, address;
    };
    std::string type_;
    uint16_t id_;
    std::vector<Ptr> ptrs_;
    std::vector<Srv> srvs_;
    std::vector<A> as_;
};

// Asks on every IPv4 multicast interface (sent three times in the window, in case one is lost) and
// collects the answers for `windowMs`. Empty if nothing answered or no socket could be made.
std::vector<Service> browse(const std::string& serviceType, int windowMs);

}  // namespace pixelvr::mdns
