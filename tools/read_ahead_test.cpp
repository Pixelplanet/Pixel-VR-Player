// The network read-ahead (src/media/read_ahead.hpp) against a made-up remote file: every byte the reader gets is
// checked, and how much was fetched for it. No network, no media.
#include "media/read_ahead.hpp"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace pixelvr;
using Clock = std::chrono::steady_clock;

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const std::string& what, const std::string& detail = "") {
    ++g_checks;
    if (!ok) ++g_failed;
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : " - ", detail.c_str());
}
double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }
void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
uint8_t byteAt(int64_t at) {
    uint64_t x = static_cast<uint64_t>(at) * 0x9E3779B97F4A7C15ull;
    return static_cast<uint8_t>((x >> 56) ^ (x >> 23));
}

struct Server {  // what the fake file does and saw
    std::atomic<int64_t> grown{0};  // bytes more than when it was opened
    std::atomic<int64_t> fetched{0};
    std::atomic<int> seeks{0}, failNext{0}, usPerRead{0};
    std::atomic<int64_t> failFrom{-1};  // reads at or past this place fail
    std::atomic<bool> shortReads{false};
};
class FakeFile : public RemoteFile {
public:
    FakeFile(Server& s, int64_t size, bool sizeKnown = true) : s_(s), size_(size), known_(sizeKnown) {}
    int64_t size() const override { return known_ ? size_ : -1; }
    int read(uint8_t* buf, int n) override {
        if (const int us = s_.usPerRead.load()) std::this_thread::sleep_for(std::chrono::microseconds(us));
        if (s_.failNext.load() > 0) {
            --s_.failNext;
            pos_ += 12345;  // (a failed read leaves the place unknown)
            return -1;
        }
        if (s_.failFrom.load() >= 0 && pos_ >= s_.failFrom.load()) return -1;
        int64_t k = std::min<int64_t>(n, size_ + s_.grown.load() - pos_);
        if (k <= 0) return 0;
        if (s_.shortReads.load()) k = std::max<int64_t>(1, k / 3);
        for (int64_t i = 0; i < k; ++i) buf[i] = byteAt(pos_ + i);
        pos_ += k;
        s_.fetched += k;
        return static_cast<int>(k);
    }
    bool seek(int64_t p) override {
        ++s_.seeks;
        pos_ = p;
        return true;
    }

private:
    Server& s_;
    int64_t size_, pos_ = 0;
    bool known_;
};

// Reads n bytes from where the reader stands (`at`): right bytes, and the end only at the file's end.
bool readOk(ReadAhead& r, int64_t& at, int64_t n, int64_t size) {
    std::vector<uint8_t> buf(65536);
    while (n > 0) {
        const int got = r.read(buf.data(), static_cast<int>(std::min<int64_t>(n, static_cast<int64_t>(buf.size()))));
        if (got == AVERROR_EOF) return at >= size;
        if (got <= 0) return false;
        for (int i = 0; i < got; ++i) {
            if (buf[static_cast<std::size_t>(i)] != byteAt(at + i)) return false;
        }
        at += got;
        n -= got;
    }
    return true;
}
bool jump(ReadAhead& r, int64_t& at, int64_t to) {
    at = to;
    return r.seek(to, SEEK_SET) == to;
}
constexpr int64_t kMb = 1 << 20;
// Waits until nothing more is fetched.
void quiet(Server& s) {
    int64_t last = -1;
    for (int i = 0; i < 400 && last != s.fetched.load(); ++i) last = s.fetched.load(), nap(60);
}
std::string mb(int64_t b) { return std::to_string(b / 1024) + " KB"; }
}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    using RA = ReadAhead;
    // How large the ring is.
    {
        const int64_t big = 40000 * kMb;
        check(RA::ringSize(big, true, 0, 9000) == 256u * kMb && RA::ringSize(big, true, 256u * kMb, 9000) == 128u * kMb &&
                  RA::ringSize(big, true, 384u * kMb, 9000) == 64u * kMb && RA::ringSize(big, true, 448u * kMb, 9000) == 64u * kMb,
              "a video gets 256 MB, the second 128, further ones 64");
        check(RA::ringSize(big, false, 0, 9000) == 64u * kMb && RA::ringSize(big, true, 0, 2000) == 64u * kMb &&
                  RA::ringSize(big, true, 0, -1) == 256u * kMb && RA::ringSize(-1, true, 0, 9000) == 256u * kMb,
              "music gets 64 MB, a video too while the memory is short");
        check(RA::ringSize(30 * kMb, true, 0, 9000) == 30u * kMb + RA::kChunk && RA::ringSize(10, true, 0, 9000) == 4 * RA::kChunk,
              "never more than the file needs");
        check(RA::availableMb() > 0, "the free memory is read", std::to_string(RA::availableMb()) + " MB");
    }
    // From start to end; a file smaller than its ring is read once, whatever is skipped.
    {
        Server s;
        const int64_t size = 9 * kMb + 4321;
        ReadAhead r;
        r.start(std::make_unique<FakeFile>(s, size), false, true);
        int64_t at = 0;
        bool ok = readOk(r, at, size + 100, size) && at == size;
        check(ok, "a small file reads right to its end");
        check(netplay::openStreams() == 1 && netplay::backgroundMayRead(), "all of it in memory: background work may read");
        for (const int64_t to : {int64_t{0}, 8 * kMb, 3 * kMb, size, 5 * kMb + 77}) ok = jump(r, at, to) && ok && readOk(r, at, 200000, size) && ok;
        check(ok && s.fetched.load() == size, "skips anywhere in it fetch nothing again", mb(s.fetched.load()));
        r.shutdown();
        check(netplay::openStreams() == 0 && RA::ringsInUse().load() == 0, "closed: nothing counted");
    }
    // A large file: short skips from memory, the index at the end, a real jump.
    {
        Server s;
        const int64_t size = 900 * kMb;
        ReadAhead r;
        r.start(std::make_unique<FakeFile>(s, size), false, false, 64u * kMb);
        int64_t at = 0;
        bool ok = readOk(r, at, 20 * kMb, size);
        quiet(s);
        check(ok && s.fetched.load() > 60 * kMb && s.fetched.load() < 80 * kMb, "it fills its ring and stops", mb(s.fetched.load()));
        check(netplay::backgroundMayRead(), "filled: background work may read");
        int64_t f0 = s.fetched.load();
        const int k0 = s.seeks.load();
        ok = jump(r, at, 40 * kMb) && readOk(r, at, 100000, size);
        ok = jump(r, at, 34 * kMb) && ok && readOk(r, at, 100000, size);
        check(ok && netplay::backgroundMayRead(), "a skip forward and one back read right, the cushion stays");
        quiet(s);
        check(s.seeks.load() == k0 && s.fetched.load() - f0 < 32 * kMb, "both were served from memory", mb(s.fetched.load() - f0) + " fetched ahead");
        // The index at the file's end, as a Matroska file's first skip does.
        f0 = s.fetched.load();
        ok = jump(r, at, size - 700000) && readOk(r, at, 300000, size);
        check(ok && !netplay::backgroundMayRead(), "a look at the file's end reads right, without a cushion meanwhile");
        ok = jump(r, at, 45 * kMb) && readOk(r, at, 5 * kMb, size);
        check(ok && netplay::backgroundMayRead(), "back from it the ring is still there");
        quiet(s);
        check(s.fetched.load() - f0 < 26 * kMb, "and was not read again", mb(s.fetched.load() - f0));
        // The same over a slow link: the first piece of the index takes longer than a reader needs to be taken for
        // one that stays. The ring is still kept, for a read that was running at the skip as well.
        for (const bool running : {false, true}) {
            quiet(s);
            s.usPerRead = 700000;
            if (running) ok = readOk(r, at, 10 * kMb, size), nap(50);
            f0 = s.fetched.load();
            ok = jump(r, at, size - 700000) && readOk(r, at, 50000, size) && ok;
            const auto t0 = Clock::now();
            ok = jump(r, at, 52 * kMb) && readOk(r, at, 3 * kMb, size) && ok;
            const double back = since(t0);
            s.usPerRead = 0;
            check(ok && back < 0.4 && netplay::backgroundMayRead() && s.fetched.load() - f0 < 3 * kMb,
                  std::string("an index over a slow link: the ring is kept") + (running ? ", with a read running" : ""),
                  mb(s.fetched.load() - f0) + ", back in " + std::to_string(back) + " s");
        }
        // Twice between the same two far places, then a real jump: read on there.
        ok = true;
        for (int i = 0; i < 4; ++i) ok = jump(r, at, size - 700000) && readOk(r, at, 50000, size) && jump(r, at, (50 + i) * kMb) && readOk(r, at, 50000, size) && ok;
        check(ok, "to and fro reads right");
        ok = jump(r, at, 500 * kMb) && readOk(r, at, 30 * kMb, size);
        check(ok, "a real jump reads on at the new place");
        quiet(s);
        check(netplay::backgroundMayRead(), "and has its cushion again");
        const int k1 = s.seeks.load();
        ok = jump(r, at, 560 * kMb) && readOk(r, at, 1000, size) && jump(r, at, 555 * kMb) && readOk(r, at, 1000, size);
        check(ok && s.seeks.load() == k1, "skips there come from memory too");
        // A jump where the reader then waits (paused): the ring follows after half a second.
        ok = jump(r, at, 100 * kMb);
        nap(700);
        quiet(s);
        check(ok && netplay::backgroundMayRead() && readOk(r, at, 40 * kMb, size), "a jump while paused fills the ring as well");
        // Near the end, and past it.
        ok = jump(r, at, size - 1000) && readOk(r, at, 5000, size) && at == size;
        uint8_t b;
        ok = ok && r.seek(size + 5000, SEEK_SET) == size + 5000 && r.read(&b, 1) == AVERROR_EOF;
        check(ok && r.seek(0, AVSEEK_SIZE) == size && r.seek(-5, SEEK_END) == size - 5 && r.seek(-1, SEEK_SET) == -1, "the end, past it, the size");
        r.shutdown();
    }
    // Errors: passing ones are not noticed; one that stays ends the reading until a seek or retry().
    {
        Server s;
        const int64_t size = 300 * kMb;
        ReadAhead r;
        s.usPerRead = 200;
        r.start(std::make_unique<FakeFile>(s, size), false, false, 8u * kMb, 1u * kMb);
        int64_t at = 0;
        bool ok = readOk(r, at, 3 * kMb, size);
        s.failNext = 3;
        ok = readOk(r, at, 30 * kMb, size) && ok;
        check(ok, "three failed reads in a row: no wrong byte, no end");
        // The server fails while the ring is full: no cushion from there on, however much is still read from it.
        quiet(s);
        const bool had = netplay::backgroundMayRead();
        s.failNext = 3;
        ok = readOk(r, at, 600000, size);
        nap(100);
        bool none = !netplay::backgroundMayRead();
        ok = readOk(r, at, 300000, size) && ok;
        none = none && !netplay::backgroundMayRead();
        for (const auto t = Clock::now(); since(t) < 5 && !netplay::backgroundMayRead();) nap(20);
        check(had && ok && none && netplay::backgroundMayRead(), "a failing server: no cushion until it answers again");
        s.failFrom = at + 20 * kMb;
        const int64_t bad = s.failFrom.load();
        std::vector<uint8_t> buf(65536);
        int got = 0;
        const auto t0 = Clock::now();
        while ((got = r.read(buf.data(), static_cast<int>(buf.size()))) > 0) at += got;
        check(got == AVERROR_EOF && at >= bad && at < bad + kMb && since(t0) > 4.0, "a place that stays unreadable ends it after about 6 s",
              std::to_string(since(t0)) + " s");
        check(!netplay::backgroundMayRead(), "a stream in trouble has no cushion");
        s.failFrom = -1;
        r.retry();
        check(readOk(r, at, 5 * kMb, size), "retry() reads on from there");
        s.failFrom = 0;
        while ((got = r.read(buf.data(), static_cast<int>(buf.size()))) > 0) at += got;
        s.failFrom = -1;
        ok = got == AVERROR_EOF && jump(r, at, at) && readOk(r, at, 5 * kMb, size);
        check(ok, "a seek to the same place tries again too");
        r.shutdown();
    }
    // The cushion as a playing time: soon there for a film, later for a larger data rate, gone at half of it.
    {
        Server s;
        const int64_t size = 900 * kMb;
        const auto cushionAt = [&](double seconds) {  // MB read when background work may first read
            ReadAhead r;
            s.usPerRead = 1000;
            const int64_t f0 = s.fetched.load();
            r.start(std::make_unique<FakeFile>(s, size), false, true);
            if (seconds > 0) r.setLength(seconds);
            for (const auto t = Clock::now(); since(t) < 20 && !netplay::backgroundMayRead();) std::this_thread::yield();
            const int64_t got = s.fetched.load() - f0;
            s.usPerRead = 0;
            r.shutdown();
            return static_cast<double>(got) / kMb;
        };
        const double film = cushionAt(900), vr = cushionAt(90), unknown = cushionAt(0), huge = cushionAt(9);
        check(film >= 11.9 && film < 20 && vr >= 39.9 && vr < 52 && unknown >= 63.9 && huge >= 63.9 && huge < 80,
              "the cushion is 4 s of playing time, 12 to 64 MB", std::to_string(film) + ", " + std::to_string(vr) + ", " +
                  std::to_string(unknown) + ", " + std::to_string(huge) + " MB");
        ReadAhead r;
        r.start(std::make_unique<FakeFile>(s, size), false, false, 32u * kMb);  // (4 MB of it behind the reader)
        r.setLength(900);
        int64_t at = 0;
        bool ok = readOk(r, at, kMb, size);
        quiet(s);
        s.usPerRead = 3000000;  // (nothing more comes for now)
        const int64_t high = s.fetched.load();
        nap(20);
        const int64_t left = 31 * kMb;  // what is ahead of the reader
        ok = readOk(r, at, left - 11 * kMb, size) && ok;
        const bool still = netplay::backgroundMayRead();
        ok = readOk(r, at, 5 * kMb, size) && ok;
        check(ok && still && !netplay::backgroundMayRead(), "it is kept until a quarter of it is gone", mb(high));
        s.usPerRead = 0;
        r.shutdown();
    }
    // A file that is still being written: a skip back asks again where it ended.
    {
        Server s;
        const int64_t size = 5 * kMb;
        ReadAhead r;
        r.start(std::make_unique<FakeFile>(s, size), false, true);
        int64_t at = 0;
        bool ok = readOk(r, at, size + 1, size) && at == size;
        s.grown = 400000;
        ok = jump(r, at, 2 * kMb) && readOk(r, at, 3 * kMb + 400000, size + 400000) && ok;
        check(ok && at == size + 400000, "a file that has grown is read on after a skip back", mb(at));
        r.shutdown();
    }
    // Random: small rings, short reads, failures, a slow server; every byte checked.
    for (int round = 0; round < 6; ++round) {
        std::mt19937 rnd(static_cast<unsigned>(77 + round));
        Server s;
        const int64_t size = 20 * kMb + round * 333;
        s.shortReads = round % 2 == 1;
        s.usPerRead = round >= 4 ? 300 : 0;
        ReadAhead r;
        r.start(std::make_unique<FakeFile>(s, size, round != 3), false, true, (round == 5 ? 1u : 3u) * kMb, round == 2 ? 0 : 256u << 10);
        int64_t at = 0;
        bool ok = true;
        int n = 0;
        for (const auto t0 = Clock::now(); since(t0) < 4.0 && ok; ++n) {
            const unsigned what = rnd() % 10;
            if (what < 4) ok = jump(r, at, std::clamp<int64_t>(at + static_cast<int64_t>(rnd() % (4 * kMb)) - 2 * kMb, 0, size));
            else if (what == 4) ok = jump(r, at, static_cast<int64_t>(rnd() % static_cast<unsigned>(size)));
            else if (what == 5) ok = jump(r, at, size - static_cast<int64_t>(rnd() % 100000));
            if (rnd() % 60 == 0) s.failNext = 1;
            if (rnd() % 40 == 0) nap(static_cast<int>(rnd() % 30));
            const int64_t want = rnd() % 4 == 0 ? rnd() % (2 * kMb) : rnd() % 50000, from = at;
            ok = ok && readOk(r, at, want, size);
            if (!ok) std::printf("      step %d: %lld bytes from %lld\n", n, static_cast<long long>(want), static_cast<long long>(from));
        }
        check(ok && n > 50, "random reads and skips, round " + std::to_string(round + 1), std::to_string(n) + " steps");
        r.shutdown();
    }
    // Stopping: a reader that waits comes back at once; started again it works.
    {
        Server s;
        s.usPerRead = 1500000;
        ReadAhead r;
        r.start(std::make_unique<FakeFile>(s, 100 * kMb));
        std::atomic<int> got{0};
        std::thread reader([&] {
            uint8_t b;
            got = r.read(&b, 1);
        });
        nap(100);
        const auto t0 = Clock::now();
        r.abort();
        reader.join();
        check(got.load() == AVERROR_EXIT && since(t0) < 0.5, "abort() lets a waiting reader go");
        r.shutdown();
        s.usPerRead = 0;
        r.start(std::make_unique<FakeFile>(s, 100 * kMb));
        int64_t at = 0;
        check(readOk(r, at, 10 * kMb, 100 * kMb), "used again after shutdown()");
        ReadAhead second;
        second.start(std::make_unique<FakeFile>(s, 100 * kMb));
        check(netplay::openStreams() == 2, "two streams counted");
        second.shutdown();
        r.shutdown();
        check(netplay::openStreams() == 0 && netplay::backgroundMayRead() && RA::ringsInUse().load() == 0, "all closed: nothing counted");
    }
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
