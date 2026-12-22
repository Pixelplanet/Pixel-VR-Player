#include "app/music_playlists.hpp"

#include "app/playlist_store.hpp"
#include "app/vault_manager.hpp"
#include "net/remote_fs.hpp"
#include "util/media_files.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pixelvr {

namespace {

std::string stemOf(const std::string& path) {
    std::string name = path.substr(path.find_last_of('/') + 1);
    const std::size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}

// A playlist or song that must not show anywhere (a name in the vault, or a link that leads there).
bool isPrivate(const std::string& path) {
    if (VaultManager::isPrivatePath(path) || playlistContainsVaultPath({path})) return true;
    if (path.empty() || path[0] != '/') return false;
    std::error_code ec;
    const std::filesystem::path real = std::filesystem::canonical(path, ec);
    return !ec && real.string() != path && VaultManager::isPrivatePath(real.string());
}

void checkSongs(std::vector<PlaylistSong>& songs, const std::function<bool()>& stop) {
    for (PlaylistSong& s : songs) {
        if (stop()) return;
        struct stat st {};
        if (!s.path.empty() && s.path[0] == '/') s.missing = ::stat(s.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode);
    }
}

}  // namespace

uint64_t playlistId(const std::string& path) {
    uint64_t h = 14695981039346656037ULL;
    for (const char c : playlistPathKey(path)) {
        h ^= static_cast<uint8_t>(c);
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

const PlaylistInfo* PlaylistTable::find(uint64_t id) const {
    const auto it = std::find_if(lists.begin(), lists.end(), [&](const PlaylistInfo& p) { return p.id == id; });
    return it == lists.end() ? nullptr : &*it;
}

struct MusicPlaylists::Shared {
    struct Known {  // what was read before, by path
        long long size = -1, mtimeNs = 0;
        bool ok = false, hls = false;
        std::vector<PlaylistSong> songs;
    };
    Options opt;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<const PlaylistTable> table = std::make_shared<PlaylistTable>();
    std::vector<std::string> alsoRead;
    bool wanted = false, forget = false, started = false, busy = false;
    std::atomic<uint64_t> generation{0};  // a newer request: the running look ends
    std::atomic<bool> quit{false};

    void ask(std::vector<std::string> also, bool dropAll);
    static void run(const std::shared_ptr<Shared>& self);
    void look(uint64_t gen, const std::vector<std::string>& also, std::unordered_map<std::string, Known>& known);
};

MusicPlaylists::MusicPlaylists() : MusicPlaylists(Options{}) {}

MusicPlaylists::MusicPlaylists(Options options) : shared_(std::make_shared<Shared>()) {
    shared_->opt = std::move(options);
    if (!shared_->opt.mustWait) {
        shared_->opt.mustWait = [](const std::string& uri) {
            return netplay::backgroundShareLookupShouldWait(uri, netplay::busy(), netplay::openStreams());
        };
    }
}

MusicPlaylists::~MusicPlaylists() {
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        shared_->quit = true;
        ++shared_->generation;
    }
    shared_->cv.notify_all();
}

void MusicPlaylists::Shared::ask(std::vector<std::string> also, bool dropAll) {
    std::lock_guard<std::mutex> lk(mutex);
    alsoRead = std::move(also);
    wanted = true;
    if (dropAll) {
        forget = true;
        table = std::make_shared<PlaylistTable>();
    }
    ++generation;
    cv.notify_all();
}

void MusicPlaylists::refresh(std::vector<std::string> alsoRead) {
    shared_->ask(std::move(alsoRead), false);
    std::lock_guard<std::mutex> lk(shared_->mutex);
    if (std::exchange(shared_->started, true)) return;
    std::thread([s = shared_] { Shared::run(s); }).detach();
}

void MusicPlaylists::reset(std::vector<std::string> alsoRead) {
    bool started = false;
    {
        std::lock_guard<std::mutex> lk(shared_->mutex);
        started = shared_->started;
    }
    if (started) shared_->ask(std::move(alsoRead), true);  // (else nothing has been read: nothing to drop)
}

void MusicPlaylists::cancel() {
    std::lock_guard<std::mutex> lk(shared_->mutex);
    shared_->wanted = false;
    ++shared_->generation;
    shared_->cv.notify_all();
}

std::shared_ptr<const PlaylistTable> MusicPlaylists::table() const {
    std::lock_guard<std::mutex> lk(shared_->mutex);
    return shared_->table;
}

bool MusicPlaylists::waitIdleForTest(std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lk(shared_->mutex);
    return shared_->cv.wait_for(lk, timeout, [&] { return !shared_->wanted && !shared_->busy; });
}

void MusicPlaylists::Shared::run(const std::shared_ptr<Shared>& self) {
    Shared& s = *self;
    std::unordered_map<std::string, Known> known;
    std::unique_lock<std::mutex> lk(s.mutex);
    while (true) {
        s.cv.wait(lk, [&] { return s.quit || s.wanted; });
        if (s.quit) return;
        s.wanted = false;
        s.busy = true;
        if (std::exchange(s.forget, false)) known.clear();
        const uint64_t gen = s.generation;
        const std::vector<std::string> also = s.alsoRead;
        lk.unlock();
        s.look(gen, also, known);
        lk.lock();
        s.busy = false;
        s.cv.notify_all();
    }
}

void MusicPlaylists::Shared::look(uint64_t gen, const std::vector<std::string>& also,
                                  std::unordered_map<std::string, Known>& known) {
    const auto stop = [&] { return quit || generation != gen; };
    const auto publish = [&](const std::vector<PlaylistInfo>& lists) {
        auto next = std::make_shared<PlaylistTable>();
        next->loaded = true;
        next->lists = lists;
        std::lock_guard<std::mutex> lk(mutex);
        // (Asked under the lock: what became private meanwhile must not come back.)
        if (generation != gen || (table->loaded && table->lists == next->lists)) return;
        table = std::move(next);
    };
    // The rows the player would queue, as App::readMusicPlaylist filters them.
    const auto read = [&](const std::string& path, std::vector<PlaylistSong>& songs, bool& hls) {
        const ParsedPlaylist parsed = readPlaylistFile(path, stop);
        hls = parsed.hls;
        if (hls) return true;
        if (!parsed.ok) return false;
        for (const PlaylistEntry& e : parsed.entries) {
            const std::string name = e.path.substr(0, isHttpUrl(e.path) ? e.path.find_first_of("?#") : std::string::npos);
            if (playlistContainsVaultPath({e.path}) || VaultManager::isPrivatePath(e.path) || !isAudioFile(name)) continue;
            PlaylistSong song;
            song.path = e.path;
            song.title = e.title.empty() ? stemOf(name) : e.title;
            if (e.length) song.length = std::max(0.0, std::strtod(e.length->c_str(), nullptr));
            songs.push_back(std::move(song));
        }
        return true;
    };

    const PlaylistStore store(opt.root);
    std::vector<PlaylistInfo> lists;
    const auto add = [&](const std::string& path, bool linked, bool listed) {
        if (path.empty() || isPrivate(path)) return;
        const uint64_t id = playlistId(path);
        if (std::any_of(lists.begin(), lists.end(), [&](const PlaylistInfo& p) { return p.id == id; })) return;
        PlaylistInfo p;
        p.id = id;
        p.path = path;
        p.name = stemOf(path);
        p.linked = linked;
        p.listed = listed;
        lists.push_back(std::move(p));
    };
    for (const PlaylistStore::LibraryEntry& e : store.library(false, stop)) add(e.path, e.linked, true);
    for (const std::string& path : also) add(path, false, false);
    if (stop()) return;

    for (PlaylistInfo& p : lists) {
        if (isRemotePath(p.path)) {
            const auto it = known.find(p.path);
            p.pending = it == known.end();
            if (!p.pending) {
                p.available = it->second.ok;
                p.hls = it->second.hls;
                p.songs = it->second.songs;
            }
            continue;
        }
        struct stat st {};
        if (::stat(p.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            p.available = false;
            known.erase(p.path);
            continue;
        }
        p.modified = static_cast<int64_t>(st.st_mtime);
        const long long stamp = static_cast<long long>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
        Known& k = known[p.path];
        if (!k.ok || k.size != static_cast<long long>(st.st_size) || k.mtimeNs != stamp) {
            k.songs.clear();
            k.ok = read(p.path, k.songs, k.hls);
            if (stop()) {
                known.erase(p.path);
                return;
            }
            k.size = static_cast<long long>(st.st_size);
            k.mtimeNs = stamp;
        }
        checkSongs(k.songs, stop);
        p.available = k.ok;
        p.hls = k.hls;
        p.songs = k.songs;
    }
    if (stop()) return;
    publish(lists);

    for (PlaylistInfo& p : lists) {
        if (!isRemotePath(p.path)) continue;
        while (opt.mustWait && opt.mustWait(p.path)) {
            std::unique_lock<std::mutex> lk(mutex);
            if (cv.wait_for(lk, std::chrono::milliseconds(700), stop)) return;
        }
        std::vector<PlaylistSong> songs;
        bool hls = false;
        const bool ok = read(p.path, songs, hls);
        if (stop()) return;
        checkSongs(songs, stop);
        Known& k = known[p.path];
        k.ok = ok;
        if (ok) {  // (not reachable now: what was in it stays known)
            k.songs = std::move(songs);
            k.hls = hls;
        }
        p.pending = false;
        p.available = ok;
        p.hls = k.hls;
        p.songs = k.songs;
        publish(lists);
    }
}

}  // namespace pixelvr
