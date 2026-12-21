#include "media/lyrics_online.hpp"

#include "../../browser/mini_json.hpp"
#include "media/folder_scan.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#ifdef PIXELVR_HAVE_CURL
#include <curl/curl.h>
#endif

#ifndef PIXELVR_VERSION_STRING
#define PIXELVR_VERSION_STRING "dev"
#endif

namespace pixelvr {
namespace fs = std::filesystem;

namespace {

constexpr const char* kLrclibBase = "https://lrclib.net/api/";
constexpr const char* kProjectPage = "https://github.com/Pixelplanet/Pixel-VR-Player";
constexpr double kDurationTolerance = 2.0;  // LRCLIB's own +-2 s rule
constexpr std::size_t kMaxBody = 1u << 20;  // an answer is a few KiB; a search of 20 records well under this

std::string trim(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
    return s.substr(a, b - a);
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// Plain text: CR / CRLF normalised, a BOM and blank lines at both ends removed.
std::string cleanPlain(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0;
    if (in.size() >= 3 && static_cast<unsigned char>(in[0]) == 0xEF && static_cast<unsigned char>(in[1]) == 0xBB &&
        static_cast<unsigned char>(in[2]) == 0xBF) {
        i = 3;
    }
    for (; i < in.size(); ++i) {
        if (in[i] == '\r') {
            out += '\n';
            if (i + 1 < in.size() && in[i + 1] == '\n') ++i;
        } else {
            out += in[i];
        }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\t')) out.pop_back();
    std::size_t lead = 0;
    while (lead < out.size() && out[lead] == '\n') ++lead;
    return out.substr(lead);
}

LyricsData plainData(const std::string& text) {
    LyricsData d;
    d.plain = cleanPlain(text);
    d.available = !d.plain.empty();
    return d;
}

const pvrjson::Value* field(const pvrjson::Value& rec, const char* key) { return rec.get(key); }

std::string stringField(const pvrjson::Value& rec, const char* key) {
    const pvrjson::Value* v = field(rec, key);
    return v && v->type == pvrjson::Value::Type::String ? v->str : std::string();
}

bool boolField(const pvrjson::Value& rec, const char* key) {
    const pvrjson::Value* v = field(rec, key);
    return v && v->type == pvrjson::Value::Type::Bool && v->boolean;
}

// One LRCLIB record -> a result (synced first, then plain; instrumental; else not found).
OnlineLyricsResult fromRecord(const pvrjson::Value& rec) {
    OnlineLyricsResult r;
    if (rec.type != pvrjson::Value::Type::Object) {
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    const std::string synced = stringField(rec, "syncedLyrics");
    if (!trim(synced).empty()) {
        LyricsData d = parseLrc(synced);
        if (d.available && d.synced) {
            r.status = OnlineLyricsStatus::Found;
            r.lyrics = std::move(d);
            return r;
        }
    }
    const std::string plain = stringField(rec, "plainLyrics");
    if (!trim(plain).empty()) {
        r.lyrics = plainData(plain);
        if (r.lyrics.available) {
            r.status = OnlineLyricsStatus::Found;
            return r;
        }
    }
    if (boolField(rec, "instrumental")) {
        r.lyrics = {};
        r.status = OnlineLyricsStatus::Instrumental;
        return r;
    }
    r.lyrics = {};
    r.status = OnlineLyricsStatus::NotFound;
    return r;
}

// Rebuilds the LRC text of synced lines (the cache stores what is shown, not LRCLIB's raw text).
std::string toLrc(const LyricsData& d) {
    std::string out;
    char stamp[32];
    for (const LyricLine& l : d.lines) {
        const double t = std::max(0.0, l.time);
        const int cs = static_cast<int>(std::lround(t * 100.0));
        std::snprintf(stamp, sizeof(stamp), "[%02d:%02d.%02d]", cs / 6000, (cs / 100) % 60, cs % 100);
        out += stamp;
        out += l.text;
        out += '\n';
    }
    return out;
}

int64_t unixNow() { return static_cast<int64_t>(std::time(nullptr)); }

}  // namespace

// ---------------------------------------------------------------- pure --

bool onlineLyricsAllowed(const std::string& path, bool vaultTrack) {
    if (vaultTrack || path.empty()) return false;
    return !mediaPathPrivate(path);
}

bool onlineLyricsQueryUsable(const OnlineLyricsQuery& q) { return !trim(q.title).empty(); }

std::string lrclibUserAgent() {
    std::string v = PIXELVR_VERSION_STRING;
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    // A version string is a tag or a short hash: keep it to safe characters.
    std::string safe;
    for (char c : v) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' ||
            c == '_' || c == '+') {
            safe += c;
        }
    }
    if (safe.empty()) safe = "dev";
    return "PixelVRPlayer/" + safe + " (" + kProjectPage + ")";
}

std::string lrclibUrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

std::string lrclibGetUrl(const OnlineLyricsQuery& q) {
    std::string url = std::string(kLrclibBase) + "get?artist_name=" + lrclibUrlEncode(trim(q.artist)) +
                      "&track_name=" + lrclibUrlEncode(trim(q.title));
    const std::string album = trim(q.album);
    if (!album.empty()) url += "&album_name=" + lrclibUrlEncode(album);
    const long secs = std::lround(q.duration);
    if (secs >= 1 && secs <= 3600) url += "&duration=" + std::to_string(secs);
    return url;
}

std::string lrclibSearchUrl(const OnlineLyricsQuery& q) {
    std::string url = std::string(kLrclibBase) + "search?track_name=" + lrclibUrlEncode(trim(q.title));
    const std::string artist = trim(q.artist);
    if (!artist.empty()) url += "&artist_name=" + lrclibUrlEncode(artist);
    return url;
}

OnlineLyricsResult parseLrclibRecord(const std::string& json) {
    pvrjson::Value v;
    if (!pvrjson::parse(json, v) || v.type != pvrjson::Value::Type::Object) {
        OnlineLyricsResult r;
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    return fromRecord(v);
}

OnlineLyricsResult parseLrclibSearch(const std::string& json, double duration) {
    OnlineLyricsResult r;
    pvrjson::Value v;
    if (!pvrjson::parse(json, v) || v.type != pvrjson::Value::Type::Array) {
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    const bool anyLength = !(duration > 0.0);
    int best = -1;
    double bestDiff = 1e9;
    bool bestSynced = false;
    for (std::size_t i = 0; i < v.array.size(); ++i) {
        const pvrjson::Value& rec = v.array[i];
        if (rec.type != pvrjson::Value::Type::Object) continue;
        const OnlineLyricsResult one = fromRecord(rec);
        if (one.status != OnlineLyricsStatus::Found && one.status != OnlineLyricsStatus::Instrumental) continue;
        double diff = 0.0;
        if (!anyLength) {
            const pvrjson::Value* d = rec.get("duration");
            if (!d || d->type != pvrjson::Value::Type::Number) continue;
            diff = std::fabs(d->number - duration);
            if (diff > kDurationTolerance) continue;
        }
        const bool synced = one.status == OnlineLyricsStatus::Found && one.lyrics.synced;
        // Closest length first (to the second); at the same distance a synced record beats a plain one.
        const double rounded = std::round(diff);
        const double bestRounded = std::round(bestDiff);
        if (best < 0 || rounded < bestRounded || (rounded == bestRounded && synced && !bestSynced)) {
            best = static_cast<int>(i);
            bestDiff = diff;
            bestSynced = synced;
        }
    }
    if (best < 0) {
        r.status = OnlineLyricsStatus::NotFound;
        return r;
    }
    return fromRecord(v.array[static_cast<std::size_t>(best)]);
}

std::string onlineLyricsCacheKey(const OnlineLyricsQuery& q) {
    const long secs = q.duration > 0.0 ? std::lround(q.duration) : 0;
    const std::string norm = lowerAscii(trim(q.artist)) + '\x1f' + lowerAscii(trim(q.title)) + '\x1f' +
                             lowerAscii(trim(q.album)) + '\x1f' + std::to_string(secs);
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : norm) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string serializeOnlineLyricsCache(const OnlineLyricsResult& r, int64_t now) {
    const char* status = nullptr;
    switch (r.status) {
        case OnlineLyricsStatus::Found: status = "found"; break;
        case OnlineLyricsStatus::Instrumental: status = "instrumental"; break;
        case OnlineLyricsStatus::NotFound: status = "notfound"; break;
        default: return {};
    }
    const bool synced = r.status == OnlineLyricsStatus::Found && r.lyrics.synced;
    std::string out = "PVRLYRICS 1\nstatus ";
    out += status;
    out += "\ntime " + std::to_string(now) + "\nsynced " + (synced ? "1" : "0") + "\n---\n";
    if (r.status == OnlineLyricsStatus::Found) out += synced ? toLrc(r.lyrics) : r.lyrics.plain;
    return out;
}

bool parseOnlineLyricsCache(const std::string& text, int64_t now, OnlineLyricsResult& out) {
    std::istringstream in(text);
    std::string line;
    if (!std::getline(in, line) || line != "PVRLYRICS 1") return false;
    std::string status;
    int64_t time = -1;
    int synced = -1;
    bool body = false;
    while (std::getline(in, line)) {
        if (line == "---") {
            body = true;
            break;
        }
        if (line.rfind("status ", 0) == 0) status = line.substr(7);
        else if (line.rfind("time ", 0) == 0) time = std::strtoll(line.c_str() + 5, nullptr, 10);
        else if (line.rfind("synced ", 0) == 0) synced = line.substr(7) == "1" ? 1 : 0;
    }
    if (!body || time < 0 || synced < 0) return false;
    const std::size_t cut = text.find("\n---\n");
    const std::string rest = cut == std::string::npos ? std::string() : text.substr(cut + 5);
    OnlineLyricsResult r;
    r.fromCache = true;
    int64_t ttl = 0;
    if (status == "found") {
        r.status = OnlineLyricsStatus::Found;
        r.lyrics = synced ? parseLrc(rest) : plainData(rest);
        if (!r.lyrics.available || (synced != 0) != r.lyrics.synced) return false;
        ttl = kFoundTtlSec;
    } else if (status == "instrumental") {
        r.status = OnlineLyricsStatus::Instrumental;
        ttl = kFoundTtlSec;
    } else if (status == "notfound") {
        r.status = OnlineLyricsStatus::NotFound;
        ttl = kNotFoundTtlSec;
    } else {
        return false;
    }
    // A stamp from the future (a clock set back) counts as fresh only up to a day ahead.
    if (now - time > ttl || time - now > 24 * 3600) return false;
    out = std::move(r);
    return true;
}

std::string defaultOnlineLyricsCacheDir() {
    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::string(home) + "/.cache/pixelvr/lyrics";
}

// ---------------------------------------------------------------- HTTP --

#ifdef PIXELVR_HAVE_CURL
namespace {
struct CurlSink {
    std::string* body = nullptr;
    bool overflow = false;
};
size_t curlWrite(char* p, size_t s, size_t n, void* user) {
    auto* sink = static_cast<CurlSink*>(user);
    if (sink->body->size() + s * n > kMaxBody) {
        sink->overflow = true;
        return 0;  // aborts the transfer
    }
    sink->body->append(p, s * n);
    return s * n;
}
int curlProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* cancelled = static_cast<const std::function<bool()>*>(user);
    return (*cancelled && (*cancelled)()) ? 1 : 0;  // non-zero aborts
}
void curlInitOnce() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}
}  // namespace
#endif

int OnlineLyrics::curlFetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled,
                            int& retryAfterSec) {
    retryAfterSec = 0;
    body.clear();
#ifdef PIXELVR_HAVE_CURL
    curlInitOnce();
    CURL* c = curl_easy_init();
    if (!c) return -1;
    CurlSink sink;
    sink.body = &body;
    const std::string ua = lrclibUserAgent();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);  // a worker thread: no SIGALRM for DNS timeouts
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 5000L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");  // gzip if offered
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, curlProgress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cancelled);
    struct curl_slist* headers = curl_slist_append(nullptr, "Accept: application/json");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    const CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
#if LIBCURL_VERSION_NUM >= 0x074200
    if (status == 429) {
        curl_off_t ra = 0;
        if (curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &ra) == CURLE_OK && ra > 0) {
            retryAfterSec = static_cast<int>(std::min<curl_off_t>(ra, 3600));
        }
    }
#endif
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    if (rc == CURLE_ABORTED_BY_CALLBACK || (cancelled && cancelled())) return -2;
    if (rc != CURLE_OK || sink.overflow) return -1;
    return static_cast<int>(status);
#else
    (void)url;
    (void)cancelled;
    return -1;
#endif
}

// ---------------------------------------------------------------- worker --

struct OnlineLyrics::Shared {
    struct Job {
        bool pending = false;
        uint64_t token = 0;
        uint64_t gen = 0;
        OnlineLyricsQuery query;
        bool cacheOnly = false;
        bool force = false;
    };
    struct Done {
        bool ready = false;
        uint64_t token = 0;
        OnlineLyricsResult result;
    };
    std::string cacheDir;
    Fetcher fetcher;
    std::mutex mutex;
    std::condition_variable cv;
    Job jobs[kChannels];
    Done done[kChannels];
    std::atomic<uint64_t> gen[kChannels];
    std::atomic<bool> stop{false};  // (stored under the lock, read lock-free by the cancel check)
    bool running = false;
    int fetches = 0;
    int writes = 0;
    std::chrono::steady_clock::time_point lastFetch{};
    std::chrono::steady_clock::time_point retryUntil{};

    static void run(const std::shared_ptr<Shared>& self);
    OnlineLyricsResult lookup(const Job& job, const std::function<bool()>& cancelled);
    bool readCache(const std::string& key, OnlineLyricsResult& out);
    void writeCache(const std::string& key, const OnlineLyricsResult& r);
    void pruneCache();
    int fetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled);
};

OnlineLyrics::OnlineLyrics(std::string cacheDir) : OnlineLyrics(std::move(cacheDir), &OnlineLyrics::curlFetch) {}

OnlineLyrics::OnlineLyrics(std::string cacheDir, Fetcher fetcher) : shared_(std::make_shared<Shared>()) {
    shared_->cacheDir = std::move(cacheDir);
    shared_->fetcher = std::move(fetcher);
    std::thread([s = shared_] { Shared::run(s); }).detach();
}

OnlineLyrics::~OnlineLyrics() {
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        shared_->stop.store(true);
        for (int i = 0; i < kChannels; ++i) shared_->gen[i].fetch_add(1);
    }
    shared_->cv.notify_all();
    // The worker is detached, but no TLS transfer may still run while the process tears down (static
    // destructors, OpenSSL's atexit handler, the logger): a running lookup sees `stop` within about a
    // second (curl's progress callback, the pacing sleep), so wait for it that long at most.
    std::unique_lock<std::mutex> lk(shared_->mutex);
    shared_->cv.wait_for(lk, std::chrono::milliseconds(1500), [&] { return !shared_->running; });
}

void OnlineLyrics::request(int channel, uint64_t token, const OnlineLyricsQuery& q, bool cacheOnly, bool force) {
    if (channel < 0 || channel >= kChannels) return;
    Shared& s = *shared_;
    {
        std::lock_guard<std::mutex> lk(s.mutex);
        Shared::Job& j = s.jobs[channel];
        j.pending = true;
        j.token = token;
        j.gen = s.gen[channel].fetch_add(1) + 1;  // cancels a running lookup of this channel
        j.query = q;
        j.cacheOnly = cacheOnly;
        j.force = force;
        s.done[channel].ready = false;
    }
    s.cv.notify_all();
}

void OnlineLyrics::cancel(int channel) {
    if (channel < 0 || channel >= kChannels) return;
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    s.jobs[channel].pending = false;
    s.gen[channel].fetch_add(1);
    s.done[channel].ready = false;
}

bool OnlineLyrics::take(int channel, uint64_t& token, OnlineLyricsResult& out) {
    if (channel < 0 || channel >= kChannels) return false;
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    Shared::Done& d = s.done[channel];
    if (!d.ready) return false;
    d.ready = false;
    token = d.token;
    out = std::move(d.result);
    return true;
}

bool OnlineLyrics::waitIdleForTest(int timeoutMs) {
    Shared& s = *shared_;
    std::unique_lock<std::mutex> lk(s.mutex);
    return s.cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] {
        if (s.running) return false;
        for (const Shared::Job& j : s.jobs) {
            if (j.pending) return false;
        }
        return true;
    });
}

int OnlineLyrics::fetchCountForTest() {
    std::lock_guard<std::mutex> lk(shared_->mutex);
    return shared_->fetches;
}

void OnlineLyrics::Shared::run(const std::shared_ptr<Shared>& self) {
    Shared& s = *self;
    int next = 0;  // round robin over the channels
    for (;;) {
        Job job;
        int channel = -1;
        {
            std::unique_lock<std::mutex> lk(s.mutex);
            s.cv.wait(lk, [&] {
                if (s.stop.load()) return true;
                for (const Job& j : s.jobs) {
                    if (j.pending) return true;
                }
                return false;
            });
            if (s.stop.load()) return;
            for (int k = 0; k < kChannels; ++k) {
                const int c = (next + k) % kChannels;
                if (s.jobs[c].pending) {
                    channel = c;
                    break;
                }
            }
            if (channel < 0) continue;
            next = (channel + 1) % kChannels;
            job = s.jobs[channel];
            s.jobs[channel].pending = false;
            s.running = true;
        }
        const uint64_t myGen = job.gen;
        const std::shared_ptr<Shared> keep = self;
        const std::function<bool()> cancelled = [keep, channel, myGen] {
            return keep->stop.load() || keep->gen[channel].load() != myGen;
        };
        OnlineLyricsResult r = s.lookup(job, cancelled);
        {
            std::lock_guard<std::mutex> lk(s.mutex);
            s.running = false;
            if (!s.stop.load() && s.gen[channel].load() == myGen) {
                s.done[channel].ready = true;
                s.done[channel].token = job.token;
                s.done[channel].result = std::move(r);
            }
        }
        s.cv.notify_all();
    }
}

int OnlineLyrics::Shared::fetch(const std::string& url, std::string& body, const std::function<bool()>& cancelled) {
    // Sequential and paced (LRCLIB asks for 200-500 ms between requests), and a 429's Retry-After (plus
    // up to 30 % jitter) is respected: nothing is sent before it has passed.
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(mutex);
        if (now < retryUntil) return 429;
    }
    const auto gap = std::chrono::milliseconds(400);
    if (lastFetch.time_since_epoch().count() != 0 && now - lastFetch < gap) {
        const auto until = lastFetch + gap;
        while (std::chrono::steady_clock::now() < until) {
            if (cancelled()) return -2;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    if (cancelled()) return -2;
    lastFetch = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(mutex);
        ++fetches;
    }
    int retryAfter = 0;
    const int status = fetcher ? fetcher(url, body, cancelled, retryAfter) : -1;
    if (status == 429) {
        const int base = std::max(retryAfter, 30);
        const int jitter = static_cast<int>(static_cast<unsigned>(std::rand()) % static_cast<unsigned>(base * 3 / 10 + 1));
        std::lock_guard<std::mutex> lk(mutex);
        retryUntil = std::chrono::steady_clock::now() + std::chrono::seconds(base + jitter);
    }
    return status;
}

OnlineLyricsResult OnlineLyrics::Shared::lookup(const Job& job, const std::function<bool()>& cancelled) {
    OnlineLyricsResult r;
    if (!onlineLyricsQueryUsable(job.query)) return r;  // None
    const std::string key = onlineLyricsCacheKey(job.query);
    OnlineLyricsResult cached;
    if (readCache(key, cached)) {
        if (!(job.force && cached.status == OnlineLyricsStatus::NotFound)) return cached;
    }
    if (job.cacheOnly || cancelled()) return r;  // None: nothing cached, nothing sent

    std::string body;
    // 1. The exact match (needs the artist; a blank one would send an empty artist_name, a 400).
    if (!trim(job.query.artist).empty()) {
        const int st = fetch(lrclibGetUrl(job.query), body, cancelled);
        if (st == -2) return r;
        if (st == 200) {
            r = parseLrclibRecord(body);
            if (r.status == OnlineLyricsStatus::Found || r.status == OnlineLyricsStatus::Instrumental) {
                PIXELVR_LOG_INFO("Lyrics online: found (%s)", r.status == OnlineLyricsStatus::Instrumental
                                                                  ? "instrumental"
                                                                  : (r.lyrics.synced ? "synced" : "plain"));
                writeCache(key, r);
                return r;
            }
        } else if (st != 404 && st != 400) {  // (not found or not accepted: the search below may still find it)
            PIXELVR_LOG_INFO("Lyrics online: lookup failed (%s %d)", st < 0 ? "network" : "HTTP", st);
            r = {};
            r.status = OnlineLyricsStatus::Failed;
            return r;
        }
    }
    // 2. The search, the closest length within +-2 s.
    if (cancelled()) return {};
    body.clear();
    const int st = fetch(lrclibSearchUrl(job.query), body, cancelled);
    if (st == -2) return {};
    if (st != 200) {
        PIXELVR_LOG_INFO("Lyrics online: search failed (%s %d)", st < 0 ? "network" : "HTTP", st);
        r = {};
        r.status = OnlineLyricsStatus::Failed;
        return r;
    }
    r = parseLrclibSearch(body, job.query.duration);
    if (r.status == OnlineLyricsStatus::Failed) {
        PIXELVR_LOG_INFO("Lyrics online: search answer not understood");
        return r;
    }
    PIXELVR_LOG_INFO("Lyrics online: %s", r.status == OnlineLyricsStatus::NotFound ? "none found"
                                          : r.status == OnlineLyricsStatus::Instrumental ? "found (instrumental)"
                                          : r.lyrics.synced ? "found (synced)" : "found (plain)");
    writeCache(key, r);
    return r;
}

bool OnlineLyrics::Shared::readCache(const std::string& key, OnlineLyricsResult& out) {
    if (cacheDir.empty()) return false;
    std::ifstream f(cacheDir + "/" + key + ".lrcache", std::ios::binary);
    if (!f) return false;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.size() > kMaxBody) return false;
    return parseOnlineLyricsCache(text, unixNow(), out);
}

void OnlineLyrics::Shared::writeCache(const std::string& key, const OnlineLyricsResult& r) {
    if (cacheDir.empty()) return;
    const std::string text = serializeOnlineLyricsCache(r, unixNow());
    if (text.empty()) return;
    std::error_code ec;
    fs::create_directories(cacheDir, ec);
    const std::string path = cacheDir + "/" + key + ".lrcache";
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f << text;
        if (!f) {
            f.close();
            fs::remove(tmp, ec);
            return;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) fs::remove(tmp, ec);
    if (++writes % 50 == 1) pruneCache();
}

// Keeps the folder small: at most 3000 entries, the oldest go first.
void OnlineLyrics::Shared::pruneCache() {
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& e : fs::directory_iterator(cacheDir, ec)) {
        if (e.path().extension() != ".lrcache") continue;
        std::error_code ec2;
        files.emplace_back(e.last_write_time(ec2), e.path());
    }
    constexpr std::size_t kMax = 3000;
    if (files.size() <= kMax) return;
    std::sort(files.begin(), files.end());
    for (std::size_t i = 0; i + kMax < files.size(); ++i) fs::remove(files[i].second, ec);
}

}  // namespace pixelvr
