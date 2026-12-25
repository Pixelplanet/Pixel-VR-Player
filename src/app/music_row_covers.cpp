#include "app/music_row_covers.hpp"

#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "media/cover_art.hpp"
#include "media/folder_cover.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pixelvr {

std::string musicRowCoverKey(const std::string& path) {
    if (path.empty()) return {};
    if (VaultManager::isPrivatePath(path) || vaultcrypto::hasExtension(path)) return {};
    if (path[0] == '/') return path;
    if (isRemotePath(path)) {
        const std::size_t slash = path.find_last_of('/');
        // "smb://host/share/album/track.flac" -> "smb://host/share/album/" (never just the scheme's "//").
        if (slash == std::string::npos || slash < path.find("://") + 3) return {};
        return path.substr(0, slash + 1);
    }
    return {};  // http(s) and anything else: no cover read
}

void squareCoverThumb(const uint8_t* rgba, int width, int height, int size, float radiusFrac,
                      std::vector<uint8_t>& out) {
    out.assign(static_cast<std::size_t>(std::max(size, 0)) * std::max(size, 0) * 4, 0);
    if (!rgba || width <= 0 || height <= 0 || size <= 0) return;
    const int side = std::min(width, height);
    const int x0 = (width - side) / 2;
    const int y0 = (height - side) / 2;
    const float step = static_cast<float>(side) / static_cast<float>(size);
    const float radius = std::clamp(radiusFrac, 0.0f, 0.5f) * static_cast<float>(size);
    for (int y = 0; y < size; ++y) {
        const int sy0 = y0 + static_cast<int>(std::floor(y * step));
        const int sy1 = std::max(sy0 + 1, std::min(y0 + side, y0 + static_cast<int>(std::floor((y + 1) * step))));
        for (int x = 0; x < size; ++x) {
            const int sx0 = x0 + static_cast<int>(std::floor(x * step));
            const int sx1 = std::max(sx0 + 1, std::min(x0 + side, x0 + static_cast<int>(std::floor((x + 1) * step))));
            uint32_t acc[4] = {0, 0, 0, 0};
            uint32_t n = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                const uint8_t* row = rgba + (static_cast<std::size_t>(sy) * width + sx0) * 4;
                for (int sx = sx0; sx < sx1; ++sx, row += 4) {
                    acc[0] += row[0];
                    acc[1] += row[1];
                    acc[2] += row[2];
                    acc[3] += row[3];
                    ++n;
                }
            }
            uint8_t* o = &out[(static_cast<std::size_t>(y) * size + x) * 4];
            for (int c = 0; c < 4; ++c) o[c] = static_cast<uint8_t>(acc[c] / std::max<uint32_t>(n, 1));
            // Rounded corners: the pixel's centre against the corner circle (one pixel of soft edge).
            if (radius > 0.5f) {
                const float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
                const float cx = std::clamp(px, radius, static_cast<float>(size) - radius);
                const float cy = std::clamp(py, radius, static_cast<float>(size) - radius);
                const float d = std::hypot(px - cx, py - cy) - radius;
                if (d > -1.0f) {
                    const float k = std::clamp(-d, 0.0f, 1.0f);
                    o[3] = static_cast<uint8_t>(static_cast<float>(o[3]) * k);
                }
            }
        }
    }
}

namespace {
bool shareLookupShouldWait(const std::string& uri) {
    return netplay::backgroundShareLookupShouldWait(uri);
}
}  // namespace

bool MusicRowCovers::loadTrackCover(const std::string& path, Source source, std::vector<uint8_t>& rgba, int& width,
                                    int& height, const std::function<bool()>& cancelled,
                                    const std::function<bool()>& mayUseNetwork, bool* interrupted) {
    if (interrupted) *interrupted = false;
    auto stopped = [&] { return cancelled && cancelled(); };
    auto mayGo = [&] { return !mayUseNetwork || mayUseNetwork(); };
    auto stop = [&] {
        if (interrupted) *interrupted = true;
        return false;
    };
    if (path.empty()) return false;
    if (source == Source::Picture) {
        if (!mayGo()) return stop();
        if (decodeImageFile(path, rgba, width, height, cancelled) && !rgba.empty()) return true;
        return stopped() ? stop() : false;
    }
    if (path[0] == '/' && source == Source::Embedded) return probeTrackCoverArt(path, rgba, width, height);
    if (path[0] == '/') {
        if (probeTrackCoverArt(path, rgba, width, height)) return true;
        const std::string cover = folderCoverPath(path, cancelled);
        return !cover.empty() && decodeImageFile(cover, rgba, width, height, cancelled) && !rgba.empty();
    }
    if (source == Source::FolderFile) {
        // The folder's cover file (its listing is cached per session and shared with the player's own late
        // cover / lyrics lookups). The wait rule is asked before each network step, not from inside them.
        if (!mayGo()) return stop();
        const std::string cover = folderCoverPath(path, cancelled);
        if (cover.empty()) return stopped() ? stop() : false;
        if (!mayGo()) return stop();
        if (decodeImageFile(cover, rgba, width, height, cancelled) && !rgba.empty()) return true;
        return stopped() ? stop() : false;
    }
    // Source::Embedded: the share track's own picture.
    if (!mayGo()) return stop();
    bool cut = false;
    if (probeTrackCoverArt(path, rgba, width, height, cancelled, &cut)) return true;
    if (interrupted) *interrupted = cut || stopped();
    return false;
}

struct MusicRowCovers::Shared {
    struct Entry {
        std::string path;
        int source = -1;            // the Source to read (-1: by the key, a queue row's)
        std::vector<Part> parts;    // requestMosaic: these instead of `path`
        bool diskTried = false;
        int state = 0;              // 0 pending, 1 ready, 2 none, 3 share folder without a cover file
        std::vector<uint8_t> rgba;  // kSize x kSize when ready
        int priority = 0;           // lower first (the lowest asked within kPriorityHold)
        std::chrono::steady_clock::time_point asked{};
        std::chrono::steady_clock::time_point retryAfter{};
        uint64_t lastUse = 0;
    };
    Loader loader;
    WaitRule wait;
    Options opt;
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<std::string, Entry> entries;
    uint64_t useTick = 0;
    uint64_t clearGen = 0;  // bumped by clear(): a lookup running across it keeps nothing
    bool wipeDisk = false;  // clearAll(): the worker removes the files
    bool quit = false;

    void ask(const std::string& key, const std::string& path, int priority, int source, const std::vector<Part>& parts = {});
    void pruneLocked();
    static void run(const std::shared_ptr<Shared>& self);
};

MusicRowCovers::MusicRowCovers() : MusicRowCovers(&MusicRowCovers::loadTrackCover, &shareLookupShouldWait) {}

MusicRowCovers::MusicRowCovers(Options options)
    : MusicRowCovers(&MusicRowCovers::loadTrackCover, &shareLookupShouldWait, std::move(options)) {}

MusicRowCovers::MusicRowCovers(Loader loader, WaitRule wait) : MusicRowCovers(std::move(loader), std::move(wait), Options{}) {}

MusicRowCovers::MusicRowCovers(Loader loader, WaitRule wait, Options options) : shared_(std::make_shared<Shared>()) {
    shared_->loader = std::move(loader);
    shared_->wait = std::move(wait);
    shared_->opt = std::move(options);
    std::thread([s = shared_] { Shared::run(s); }).detach();
}

MusicRowCovers::~MusicRowCovers() {
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        shared_->quit = true;
        shared_->entries.clear();
    }
    shared_->cv.notify_all();
    // (Detached: a running lookup sees `quit` through its cancel check and ends on its own.)
}

std::string MusicRowCovers::keyFor(const std::string& path) {
    std::string key = musicRowCoverKey(path);
    if (key.empty() || key == path) return key;  // (local: per file already)
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    const auto it = s.entries.find(key);
    if (it == s.entries.end() || it->second.state != 3) return key;
    it->second.lastUse = ++s.useTick;  // (the folder's "no cover file" stays known while its rows show)
    return path;
}

std::string MusicRowCovers::albumCoverKey(const std::string& cover, uint64_t stamp) {
    if (cover.empty() || stamp == 0) return {};
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx|", static_cast<unsigned long long>(stamp));
    return buf + cover;
}

void MusicRowCovers::requestAlbum(const std::string& key, const std::string& cover, bool coverIsTrack, int priority) {
    if (key.empty() || musicRowCoverKey(cover).empty()) return;
    shared_->ask(key, cover, priority, static_cast<int>(coverIsTrack ? Source::Embedded : Source::Picture));
}

void MusicRowCovers::request(const std::string& key, const std::string& path, int priority) {
    if (key.empty() || path.empty()) return;
    shared_->ask(key, path, priority, -1);
}

std::string MusicRowCovers::mosaicKey(const std::vector<std::string>& keys) {
    std::string out = "mosaic";
    for (const std::string& k : keys) out += "\n" + k;
    return out;
}

void MusicRowCovers::requestMosaic(const std::string& key, const std::vector<Part>& parts, int priority) {
    if (key.empty() || parts.empty() || parts.size() > 4) return;
    for (const Part& p : parts) {
        if (musicRowCoverKey(p.cover).empty()) return;
    }
    shared_->ask(key, parts.front().cover, priority, -1, parts);
}

void MusicRowCovers::Shared::ask(const std::string& key, const std::string& path, int priority, int source,
                                 const std::vector<Part>& parts) {
    Shared& s = *this;
    std::lock_guard<std::mutex> lk(s.mutex);
    Shared::Entry& e = s.entries[key];
    e.lastUse = ++s.useTick;
    if (e.state != 0) return;
    if (e.path.empty()) {
        e.path = path;
        e.source = source;
        e.parts = parts;
    }
    const auto now = std::chrono::steady_clock::now();
    // Every view asks each frame: the most urgent of the recent asks counts (a row on view in one view and
    // far down in another is made as the row on view).
    constexpr auto kPriorityHold = std::chrono::milliseconds(500);
    const bool recent = e.asked != std::chrono::steady_clock::time_point{} && now - e.asked < kPriorityHold;
    e.priority = recent ? std::min(e.priority, priority) : priority;
    e.asked = now;
    s.cv.notify_one();
}

bool MusicRowCovers::get(const std::string& key, std::vector<uint8_t>& out) {
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    const auto it = s.entries.find(key);
    if (it == s.entries.end() || it->second.state != 1) return false;
    it->second.lastUse = ++s.useTick;
    out = it->second.rgba;
    return true;
}

int MusicRowCovers::state(const std::string& key) {
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    const auto it = s.entries.find(key);
    return it == s.entries.end() ? 0 : it->second.state;
}

void MusicRowCovers::clear() {
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    s.entries.clear();
    ++s.clearGen;
}

void MusicRowCovers::clearAll() {
    clear();
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    s.wipeDisk = !s.opt.diskDir.empty();
    s.cv.notify_all();
}

int MusicRowCovers::pendingForTest() {
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    int n = 0;
    for (const auto& kv : s.entries) n += kv.second.state == 0 ? 1 : 0;
    return n;
}

void MusicRowCovers::Shared::pruneLocked() {
    // Pending requests nobody renewed go first (they cost nothing to forget), then the least recently used.
    const auto now = std::chrono::steady_clock::now();
    for (auto it = entries.begin(); it != entries.end();) {
        if (it->second.state == 0 && now - it->second.asked > std::chrono::seconds(10)) it = entries.erase(it);
        else ++it;
    }
    while (entries.size() > opt.maxKept) {
        auto oldest = entries.begin();
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->second.lastUse < oldest->second.lastUse) oldest = it;
        }
        entries.erase(oldest);
    }
}

namespace {
// The pictures on disk (Options::diskDir): "<hash of the key>.cover", a short header and the RGB pixels.
constexpr char kCoverMagic[8] = {'P', 'V', 'R', 'C', 'O', 'V', '1', '\n'};

std::string coverFile(const std::string& dir, const std::string& key) {
    auto fnv = [&](uint64_t h) {
        for (const char c : key) {
            h ^= static_cast<uint8_t>(c);
            h *= 1099511628211ULL;
        }
        return static_cast<unsigned long long>(h);
    };
    char buf[48];
    std::snprintf(buf, sizeof(buf), "/%016llx%016llx.cover", fnv(14695981039346656037ULL), fnv(0x9E3779B97F4A7C15ULL));
    return dir + buf;
}

bool readCoverFile(const std::string& file, int size, std::vector<uint8_t>& rgba) {
    std::ifstream in(file, std::ios::binary);
    char magic[sizeof(kCoverMagic)] = {};
    if (!in.read(magic, sizeof(magic)) || std::memcmp(magic, kCoverMagic, sizeof(magic)) != 0) return false;
    const std::size_t n = static_cast<std::size_t>(size) * static_cast<std::size_t>(size);
    std::vector<uint8_t> rgb(n * 3);
    if (!in.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size())) || in.get() != EOF) return false;
    rgba.resize(n * 4);
    for (std::size_t i = 0; i < n; ++i) {
        rgba[i * 4] = rgb[i * 3];
        rgba[i * 4 + 1] = rgb[i * 3 + 1];
        rgba[i * 4 + 2] = rgb[i * 3 + 2];
        rgba[i * 4 + 3] = 255;
    }
    return true;
}

void writeCoverFile(const std::string& file, const std::vector<uint8_t>& rgba) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(file).parent_path(), ec);
    std::vector<uint8_t> rgb(rgba.size() / 4 * 3);
    for (std::size_t i = 0; i < rgba.size() / 4; ++i) std::memcpy(&rgb[i * 3], &rgba[i * 4], 3);
    const std::string part = file + ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out.write(kCoverMagic, sizeof(kCoverMagic));
        out.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
        if (!out.flush()) {
            out.close();
            std::filesystem::remove(part, ec);
            return;
        }
    }
    std::filesystem::rename(part, file, ec);
    if (ec) std::filesystem::remove(part, ec);
}

// Keeps the newest `keep` pictures (0 = none); only this cache's own files are touched.
void pruneCoverFiles(const std::string& dir, std::size_t keep) {
    std::error_code ec;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string ext = it->path().extension().string();
        if (ext != ".cover" && ext != ".part") continue;
        std::error_code e2;
        files.emplace_back(it->last_write_time(e2), it->path());
    }
    if (files.size() <= keep) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = keep; i < files.size(); ++i) std::filesystem::remove(files[i].second, ec);
}
}  // namespace

void MusicRowCovers::Shared::run(const std::shared_ptr<Shared>& self) {
    Shared& s = *self;
    const std::string diskDir = s.opt.diskDir;
    const int size = s.opt.size;
    std::size_t written = 0;
    if (!diskDir.empty()) pruneCoverFiles(diskDir, s.opt.maxDiskFiles);
    constexpr auto kFresh = std::chrono::seconds(3);  // a request older than this: the row went off view
    std::unique_lock<std::mutex> lk(s.mutex);
    while (!s.quit) {
        if (std::exchange(s.wipeDisk, false)) {
            lk.unlock();
            pruneCoverFiles(diskDir, 0);
            lk.lock();
            continue;
        }
        s.pruneLocked();
        // The most urgent fresh request whose retry time has come (equal priority: the newest).
        const auto now = std::chrono::steady_clock::now();
        std::string key;
        const Entry* pick = nullptr;
        auto nextWake = now + std::chrono::seconds(1);
        for (const auto& kv : s.entries) {
            const Entry& e = kv.second;
            if (e.state != 0 || now - e.asked > kFresh) continue;
            if (e.retryAfter > now) {
                nextWake = std::min(nextWake, e.retryAfter);
                continue;
            }
            if (!pick || e.priority < pick->priority || (e.priority == pick->priority && e.asked > pick->asked)) {
                pick = &e;
                key = kv.first;
            }
        }
        if (!pick) {
            s.cv.wait_until(lk, nextWake);
            continue;
        }
        // (One picture, or the four of a mosaic: read one after the other, each by the rules for its address.)
        std::vector<Part> parts = pick->parts;
        const bool mosaic = !parts.empty();
        const std::string path = pick->path;
        const uint64_t gen = s.clearGen;
        const bool remote = isRemotePath(path);
        const Source source = pick->source >= 0 ? static_cast<Source>(pick->source) : !remote ? Source::Any : (key == path ? Source::Embedded : Source::FolderFile);
        const Loader loader = s.loader;
        const WaitRule wait = s.wait;
        // Made before: no reading of the music (and no waiting for a share).
        if (!diskDir.empty() && !pick->diskTried) {
            s.entries[key].diskTried = true;
            lk.unlock();
            std::vector<uint8_t> kept;
            const bool have = readCoverFile(coverFile(diskDir, key), size, kept);
            lk.lock();
            const auto it = s.entries.find(key);
            if (have && s.clearGen == gen && it != s.entries.end()) {
                it->second.state = 1;
                it->second.rgba = std::move(kept);
            }
            continue;
        }
        // A share busy with playback: put back for a moment, never waited on here (the other requests, local
        // covers among them, are served meanwhile).
        if (!mosaic) parts.push_back({path, false});
        if (wait && std::any_of(parts.begin(), parts.end(), [&](const Part& p) { return isRemotePath(p.cover) && wait(p.cover); })) {
            s.entries[key].retryAfter = now + std::chrono::milliseconds(1500);
            continue;
        }
        lk.unlock();

        auto stale = [&]() {  // (takes the lock)
            std::lock_guard<std::mutex> g(s.mutex);
            const auto it = s.entries.find(key);
            return s.quit || s.clearGen != gen || it == s.entries.end() ||
                   std::chrono::steady_clock::now() - it->second.asked > kFresh;
        };
        bool gaveUp = false;
        std::vector<uint8_t> thumb;
        bool ok = false, interrupted = false;
        const int edge = mosaic ? size / 2 : size;
        if (mosaic) {
            // (A quarter without a picture: the panels' dark.)
            thumb.resize(static_cast<std::size_t>(size) * size * 4);
            for (std::size_t i = 0; i < thumb.size(); i += 4) {
                thumb[i] = 26;
                thumb[i + 1] = 30;
                thumb[i + 2] = 38;
                thumb[i + 3] = 255;
            }
        }
        for (std::size_t n = 0; n < parts.size() && !gaveUp && !interrupted; ++n) {
            const std::string& file = parts[n].cover;
            const bool onShare = isRemotePath(file);
            gaveUp = onShare && SmbCredentialsManager::instance().loginBlocked(file);
            if (gaveUp) break;
            // Asked from inside the lookup's own reads: never the wait rule there (those reads count as
            // network activity themselves, so the lookup would cancel itself forever). Only a stream
            // that opens, seeks or runs low meanwhile cuts it short. (Remembered: its cushion may be back before the
            // loader asks again why it ended, and a cut lookup must never count as "no picture".)
            bool cut = false;
            auto cancelled = [&]() {
                if (onShare && !netplay::backgroundMayRead()) cut = true;
                return cut || stale();
            };
            // Between the steps: the full wait rule.
            auto mayUseNetwork = [&]() { return !cut && !stale() && !(onShare && wait && wait(file)); };
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            const Source from = mosaic ? (parts[n].coverIsTrack ? Source::Embedded : Source::Picture) : source;
            if (!(loader && loader(file, from, rgba, w, h, cancelled, mayUseNetwork, &interrupted) && w > 0 && h > 0 &&
                  rgba.size() >= static_cast<std::size_t>(w) * h * 4)) {
                interrupted = interrupted || cut;
                continue;
            }
            ok = true;
            if (!mosaic) {
                squareCoverThumb(rgba.data(), w, h, size, s.opt.radius, thumb);
                continue;
            }
            std::vector<uint8_t> quarter;
            squareCoverThumb(rgba.data(), w, h, edge, 0.0f, quarter);
            const std::size_t x0 = n % 2 ? static_cast<std::size_t>(size - edge) : 0;
            const std::size_t y0 = n / 2 ? static_cast<std::size_t>(size - edge) : 0;
            for (std::size_t y = 0; y < static_cast<std::size_t>(edge); ++y) {
                std::memcpy(&thumb[((y0 + y) * static_cast<std::size_t>(size) + x0) * 4], &quarter[y * static_cast<std::size_t>(edge) * 4],
                            static_cast<std::size_t>(edge) * 4);
            }
        }
        if (gaveUp || interrupted) ok = false;  // (a mosaic is kept complete or not at all)
        if (ok && !diskDir.empty()) {
            if (++written % 64 == 0) pruneCoverFiles(diskDir, s.opt.maxDiskFiles);
            writeCoverFile(coverFile(diskDir, key), thumb);
        }

        lk.lock();
        if (s.quit) break;
        if (s.clearGen != gen) continue;
        const auto it = s.entries.find(key);
        if (it == s.entries.end()) continue;
        Entry& e = it->second;
        if (ok) {
            e.state = 1;
            e.rgba = std::move(thumb);
        } else if (gaveUp || interrupted) {
            // Not an answer: asked again (while on view) after a pause.
            e.retryAfter = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        } else {
            // A share folder without a cover file: its rows ask per track (keyFor), never this folder's
            // first track's embedded picture for all of them.
            e.state = source == Source::FolderFile ? 3 : 2;
        }
    }
    if (s.wipeDisk) pruneCoverFiles(diskDir, 0);
}

}  // namespace pixelvr
