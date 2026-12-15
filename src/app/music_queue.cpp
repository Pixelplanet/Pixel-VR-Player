#include "app/music_queue.hpp"

#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "media/cover_art.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"

#include <algorithm>
#include <chrono>
#include <random>

namespace pixelvr {

namespace {
std::string fileTitle(const std::string& path) {
    std::string name = path.substr(path.find_last_of('/') + 1);
    const size_t dot = name.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
}

bool startsWith(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}
}  // namespace

std::vector<int> musicProbeOrder(int count, int current) {
    std::vector<int> order;
    if (count <= 0) return order;
    order.reserve(static_cast<size_t>(count));
    const int c = std::clamp(current, 0, count - 1);
    order.push_back(c);
    for (int d = 1; d < count; ++d) {
        if (c + d < count) order.push_back(c + d);
        if (c - d >= 0) order.push_back(c - d);
    }
    return order;
}

MusicOpenFailure classifyMusicOpenFailure(const std::string& path, const std::string& error) {
    if (error == "cancelled") return MusicOpenFailure::Cancelled;
    if (!isRemotePath(path)) return MusicOpenFailure::Skip;
    if (isRemoteLoginError(error) ||
        error.find("(open the share in Files to sign in)") != std::string::npos ||
        (error.find("not accepted") != std::string::npos && error.find("password") != std::string::npos)) {
        return MusicOpenFailure::PauseLogin;
    }
    if (error == "the file could not be opened" ||
        error == "unknown or damaged file format" ||
        error == "no video or audio in the file" ||
        startsWith(error, "no decoder for ") ||
        startsWith(error, "cannot decode ") ||
        error == "no audio output available" ||
        error == "not found" ||
        error == "no permission to open this file on the share" ||
        isRemotePermissionError(error) ||
        error == "the file is no longer on the share") {
        return MusicOpenFailure::Skip;
    }
    return MusicOpenFailure::PauseNetwork;
}

MusicQueue::~MusicQueue() { stopProbe(); }

void MusicQueue::stopProbe() {
    stopProbe_.store(true);
    if (probe_.joinable()) probe_.join();
    stopProbe_.store(false);
}

void MusicQueue::updateTrackTags(int index, const std::string& path, const AudioTags& tags) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index < 0 || index >= static_cast<int>(tracks_.size())) return;
    Track& t = tracks_[static_cast<size_t>(index)];
    if (t.path != path) return;
    if (!tags.title.empty()) t.title = tags.title;
    t.artist = tags.artist;
    if (tags.duration > 0.0) t.duration = tags.duration;
    t.probed = true;
}

void MusicQueue::set(const std::vector<std::string>& paths, int current, const AudioTags* currentTags) {
    stopProbe();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tracks_.clear();
        for (const std::string& p : paths) tracks_.push_back({p, fileTitle(p), {}, 0.0, false});
        current_ = tracks_.empty() ? -1 : std::clamp(current, 0, static_cast<int>(tracks_.size()) - 1);
        if (currentTags != nullptr && current_ >= 0) {
            Track& t = tracks_[static_cast<size_t>(current_)];
            if (!currentTags->title.empty()) t.title = currentTags->title;
            t.artist = currentTags->artist;
            if (currentTags->duration > 0.0) t.duration = currentTags->duration;
            t.probed = true;
        }
        rebuildOrder();
    }
    // Tags in the background, starting with the current track's neighbours.
    probe_ = std::thread([this, paths, current] {
        const std::vector<int> todo = musicProbeOrder(static_cast<int>(paths.size()), current);
        bool usedSftp = false;
        for (int i : todo) {
            if (stopProbe_.load()) break;
            const std::string& p = paths[static_cast<size_t>(i)];
            if (p.empty() || VaultManager::isPrivatePath(p) || vaultcrypto::hasExtension(p)) continue;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (i >= static_cast<int>(tracks_.size()) || tracks_[static_cast<size_t>(i)].path != p) break;
                if (tracks_[static_cast<size_t>(i)].probed) continue;
            }
            AudioTags tags;
            bool ok = false;
            if (p[0] == '/') {
                ok = probeAudioTags(p, tags);
            } else if (isRemotePath(p)) {
                if (hasPrefix(p, "sftp://")) usedSftp = true;
                for (int attempt = 0; attempt < 20 && !stopProbe_.load(); ++attempt) {
                    while (netplay::busy() && !stopProbe_.load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    if (stopProbe_.load()) break;
                    if (SmbCredentialsManager::instance().loginBlocked(p)) break;
                    bool interrupted = false;
                    ok = probeRemoteAudioTags(
                        p, tags, [this] { return stopProbe_.load() || netplay::busy(); }, &interrupted);
                    if (ok || !interrupted) break;
                    for (int s = 0; s < 3 && !stopProbe_.load(); ++s) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
            }
            if (!ok) continue;
            std::lock_guard<std::mutex> lock(mutex_);
            if (i >= static_cast<int>(tracks_.size()) || tracks_[static_cast<size_t>(i)].path != p) break;
            Track& t = tracks_[static_cast<size_t>(i)];
            if (!tags.title.empty()) t.title = tags.title;
            t.artist = tags.artist;
            if (tags.duration > 0.0) t.duration = tags.duration;
            t.probed = true;
        }
        if (usedSftp && !stopProbe_.load()) remoteDropIdleConns();
    });
}

void MusicQueue::clear() {
    stopProbe();
    std::lock_guard<std::mutex> lock(mutex_);
    tracks_.clear();
    order_.clear();
    current_ = -1;
}

bool MusicQueue::empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tracks_.empty();
}

int MusicQueue::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<int>(tracks_.size());
}

int MusicQueue::current() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_;
}

void MusicQueue::setCurrent(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= 0 && index < static_cast<int>(tracks_.size())) current_ = index;
}

int MusicQueue::indexOf(const std::string& path) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < tracks_.size(); ++i) {
        if (tracks_[i].path == path) return static_cast<int>(i);
    }
    return -1;
}

MusicQueue::Track MusicQueue::track(int index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return (index >= 0 && index < static_cast<int>(tracks_.size())) ? tracks_[static_cast<size_t>(index)] : Track{};
}

double MusicQueue::totalDuration() const {
    std::lock_guard<std::mutex> lock(mutex_);
    double sum = 0.0;
    for (const Track& t : tracks_) sum += t.duration;
    return sum;
}

int MusicQueue::next(bool finished) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tracks_.empty() || current_ < 0) return -1;
    if (finished && repeat_ == Repeat::One) return current_;
    const auto it = std::find(order_.begin(), order_.end(), current_);
    const size_t pos = static_cast<size_t>(it - order_.begin());
    if (pos + 1 < order_.size()) return order_[pos + 1];
    return repeat_ == Repeat::Off ? -1 : order_.front();
}

int MusicQueue::previous() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tracks_.empty() || current_ < 0) return -1;
    const auto it = std::find(order_.begin(), order_.end(), current_);
    const size_t pos = static_cast<size_t>(it - order_.begin());
    if (pos > 0 && pos < order_.size()) return order_[pos - 1];
    return repeat_ == Repeat::Off ? current_ : order_.back();
}

bool MusicQueue::shuffle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shuffle_;
}

void MusicQueue::setShuffle(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    shuffle_ = on;
    rebuildOrder();
}

MusicQueue::Repeat MusicQueue::repeat() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return repeat_;
}

void MusicQueue::cycleRepeat() {
    std::lock_guard<std::mutex> lock(mutex_);
    repeat_ = repeat_ == Repeat::Off ? Repeat::All : (repeat_ == Repeat::All ? Repeat::One : Repeat::Off);
}

void MusicQueue::rebuildOrder() {
    order_.resize(tracks_.size());
    std::iota(order_.begin(), order_.end(), 0);
    if (!shuffle_ || order_.empty()) return;
    // Shuffled: the current track first, the rest in random order after it.
    static std::mt19937 rng{std::random_device{}()};
    std::shuffle(order_.begin(), order_.end(), rng);
    const auto it = std::find(order_.begin(), order_.end(), current_);
    if (it != order_.end()) std::iter_swap(order_.begin(), it);
}

}  // namespace pixelvr
