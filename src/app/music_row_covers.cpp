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
#include <mutex>
#include <thread>
#include <unordered_map>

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
    return netplay::backgroundShareLookupShouldWait(uri, netplay::busy(), netplay::openStreams());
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
        int state = 0;              // 0 pending, 1 ready, 2 none, 3 share folder without a cover file
        std::vector<uint8_t> rgba;  // kSize x kSize when ready
        int priority = 0;           // lower first (the lowest asked within kPriorityHold)
        std::chrono::steady_clock::time_point asked{};
        std::chrono::steady_clock::time_point retryAfter{};
        uint64_t lastUse = 0;
    };
    Loader loader;
    WaitRule wait;
    std::mutex mutex;
    std::condition_variable cv;
    std::unordered_map<std::string, Entry> entries;
    uint64_t useTick = 0;
    uint64_t clearGen = 0;  // bumped by clear(): a lookup running across it keeps nothing
    bool quit = false;

    void pruneLocked();
    static void run(const std::shared_ptr<Shared>& self);
};

MusicRowCovers::MusicRowCovers() : MusicRowCovers(&MusicRowCovers::loadTrackCover, &shareLookupShouldWait) {}

MusicRowCovers::MusicRowCovers(Loader loader, WaitRule wait) : shared_(std::make_shared<Shared>()) {
    shared_->loader = std::move(loader);
    shared_->wait = std::move(wait);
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

void MusicRowCovers::request(const std::string& key, const std::string& path, int priority) {
    if (key.empty() || path.empty()) return;
    Shared& s = *shared_;
    std::lock_guard<std::mutex> lk(s.mutex);
    Shared::Entry& e = s.entries[key];
    e.lastUse = ++s.useTick;
    if (e.state != 0) return;
    if (e.path.empty()) e.path = path;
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
    while (entries.size() > kMaxKept) {
        auto oldest = entries.begin();
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->second.lastUse < oldest->second.lastUse) oldest = it;
        }
        entries.erase(oldest);
    }
}

void MusicRowCovers::Shared::run(const std::shared_ptr<Shared>& self) {
    Shared& s = *self;
    constexpr auto kFresh = std::chrono::seconds(3);  // a request older than this: the row went off view
    std::unique_lock<std::mutex> lk(s.mutex);
    while (!s.quit) {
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
        const std::string path = pick->path;
        const uint64_t gen = s.clearGen;
        const bool remote = isRemotePath(path);
        const bool smb = path.rfind("smb://", 0) == 0;
        const Source source = !remote ? Source::Any : (key == path ? Source::Embedded : Source::FolderFile);
        const Loader loader = s.loader;
        const WaitRule wait = s.wait;
        // A share busy with playback: put back for a moment, never waited on here (the other requests, local
        // covers among them, are served meanwhile).
        if (remote && wait && wait(path)) {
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
        bool gaveUp = remote && SmbCredentialsManager::instance().loginBlocked(path);
        std::vector<uint8_t> rgba, thumb;
        int w = 0, h = 0;
        bool ok = false, interrupted = false;
        if (!gaveUp) {
            // Asked from inside the lookup's own reads: never the wait rule there (those reads count as
            // network activity themselves, so the lookup would cancel itself forever). Only an SMB stream
            // opening meanwhile (playback needs the SMB lock) cuts it short.
            auto cancelled = [&]() { return stale() || (smb && netplay::openStreams() > 0); };
            // Between the steps: the full wait rule.
            auto mayUseNetwork = [&]() { return !stale() && !(remote && wait && wait(path)); };
            ok = loader && loader(path, source, rgba, w, h, cancelled, mayUseNetwork, &interrupted) && w > 0 &&
                 h > 0 && rgba.size() >= static_cast<std::size_t>(w) * h * 4;
            if (ok) squareCoverThumb(rgba.data(), w, h, kSize, 0.10f, thumb);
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
}

}  // namespace pixelvr
