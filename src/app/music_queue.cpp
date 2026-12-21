#include "app/music_queue.hpp"

#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "media/cover_art.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"
#include "util/media_files.hpp"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <random>
#include <thread>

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

bool musicRemoteProbeShouldWait(const std::string& uri, bool busy, int openStreams) {
    return busy || (hasPrefix(uri, "smb://") && openStreams > 0);
}

bool musicRemoteProbeShouldWait(const std::string& uri) {
    return musicRemoteProbeShouldWait(uri, netplay::busy(), netplay::openStreams());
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
        error == kRemoteNotFoundError ||
        error == "no permission to open this file on the share" ||
        isRemotePermissionError(error) ||
        error == "the file is no longer on the share") {
        return MusicOpenFailure::Skip;
    }
    return MusicOpenFailure::PauseNetwork;
}

bool musicCanMinimize(const std::vector<std::string>& paths) {
    if (paths.empty()) return false;
    for (const std::string& path : paths) {
        if (path.empty() || VaultManager::isPrivatePath(path) || path.find(".pvrv") != std::string::npos) return false;
    }
    return true;
}

bool musicBackgroundQueueAccepts(const std::vector<std::string>& paths) { return musicCanMinimize(paths); }

BackgroundMusicPolicyState updateBackgroundMusicPolicy(BackgroundMusicPolicyState state,
                                                        BackgroundPlaybackEvent event) {
    switch (event) {
        case BackgroundPlaybackEvent::HeadsetOff:
            state.paused = true;
            state.pausedForHeadset = true;
            state.pausedForVideo = false;
            break;
        case BackgroundPlaybackEvent::HeadsetOn:
            // Deliberately stay paused, matching video playback after removal.
            state.paused = true;
            break;
        case BackgroundPlaybackEvent::VideoPaused:
        case BackgroundPlaybackEvent::VideoClosed:
        case BackgroundPlaybackEvent::Tick:
            // (D4: a video never pauses the music; only a pause left over from before is resumed.)
            if (state.pausedForHeadset) {
                state.paused = true;
            } else if (state.pausedForVideo) {
                state.paused = false;
                state.pausedForVideo = false;
            }
            break;
    }
    return state;
}

int musicRestoreSlot(int preferredSlot, const std::vector<bool>& occupied) {
    if (preferredSlot >= 0 && preferredSlot < static_cast<int>(occupied.size()) && !occupied[preferredSlot]) {
        return preferredSlot;
    }
    for (int i = 0; i < static_cast<int>(occupied.size()); ++i) if (!occupied[i]) return i;
    return -1;
}

MusicOpenQueuePlan planMusicOpenQueue(const std::string& path, bool fromQueue, int existingIndex,
                                      bool openMusicFolder, const std::vector<std::string>& openMusicList) {
    MusicOpenQueuePlan plan;
    if (fromQueue && existingIndex >= 0) {
        plan.action = MusicOpenQueuePlan::Action::UpdateExisting;
        plan.current = existingIndex;
        return plan;
    }
    if (openMusicFolder) {
        const auto it = std::find(openMusicList.begin(), openMusicList.end(), path);
        if (!openMusicList.empty() && it != openMusicList.end()) {
            plan.action = MusicOpenQueuePlan::Action::SetList;
            plan.tracks = openMusicList;
            plan.current = static_cast<int>(it - openMusicList.begin());
            return plan;
        }
        plan.action = MusicOpenQueuePlan::Action::BuildFromFolder;
        return plan;
    }
    plan.action = MusicOpenQueuePlan::Action::SetList;
    plan.tracks = {path};
    plan.current = 0;
    return plan;
}

MusicQueue::~MusicQueue() { stopProbe(); }

void MusicQueue::stopProbe() {
    if (probeStop_) {
        probeStop_->store(true, std::memory_order_release);
        probeStop_.reset();
    }
}

void MusicQueue::updateTrackTags(int index, const std::string& path, const AudioTags& tags) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (index < 0 || index >= static_cast<int>(state_->tracks.size())) return;
    if (state_->tracks[static_cast<size_t>(index)].path != path) return;
    for (Track& t : state_->tracks) if (t.path == path) {
        if (!tags.title.empty()) t.title = tags.title;
        t.artist = tags.artist;
        if (tags.duration > 0.0) t.duration = tags.duration;
        t.probed = true;
    }
}

void MusicQueue::set(const std::vector<std::string>& paths, int current, const AudioTags* currentTags, Probe probe) {
    stopProbe();
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->generation;
        ++state_->editRevision;
        state_->tracks.clear();
        for (const std::string& p : paths) state_->tracks.push_back({{p, fileTitle(p), {}, 0.0, false, {}, {}}});
        state_->current = state_->tracks.empty() ? -1 : std::clamp(current, 0, static_cast<int>(state_->tracks.size()) - 1);
        if (currentTags != nullptr && state_->current >= 0) {
            Track& t = state_->tracks[static_cast<size_t>(state_->current)];
            if (!currentTags->title.empty()) t.title = currentTags->title;
            t.artist = currentTags->artist;
            if (currentTags->duration > 0.0) t.duration = currentTags->duration;
            t.probed = true;
        }
        state_->rebuildOrderLocked();
    }
    if (probe == Probe::Start) startProbe();
}

void MusicQueue::setPlaylist(const std::vector<PlaylistEntry>& entries) {
    std::vector<std::string> paths;
    paths.reserve(entries.size());
    for (const PlaylistEntry& entry : entries) paths.push_back(entry.path);
    set(paths, 0, nullptr, Probe::Defer);
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (size_t i = 0; i < entries.size(); ++i) {
        QueuedTrack& track = state_->tracks[i];
        track.playlistTitle = entries[i].title;
        track.playlistLength = entries[i].length;
        track.metadata = entries[i].metadata;
        if (!track.playlistTitle.empty()) track.title = track.playlistTitle;
    }
}

void MusicQueue::startProbe() {
    if (probeStop_) return;
    uint64_t gen;
    int current;
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        gen = state_->generation;
        current = state_->current;
        paths.reserve(state_->tracks.size());
        bool needProbe = false;
        for (const Track& t : state_->tracks) {
            paths.push_back(t.path);
            if (!t.probed && !t.path.empty()) needProbe = true;
        }
        if (!needProbe) return;
    }

    auto stop = std::make_shared<std::atomic<bool>>(false);
    probeStop_ = stop;
    std::weak_ptr<Shared> weakState = state_;

    // Tags in the background, starting with the current track's neighbours.
    // Detached with generation + weak state so set()/clear()/destructor never stall the frame thread.
    std::thread([weakState, stop, gen, paths = std::move(paths), current] {
        const std::vector<int> todo = musicProbeOrder(static_cast<int>(paths.size()), current);
        bool usedSftp = false;
        for (int i : todo) {
            if (stop->load(std::memory_order_acquire)) break;
            const std::string& p = paths[static_cast<size_t>(i)];
            if (p.empty() || VaultManager::isPrivatePath(p) || vaultcrypto::hasExtension(p)) continue;
            {
                std::shared_ptr<Shared> st = weakState.lock();
                if (!st) break;
                std::lock_guard<std::mutex> lock(st->mutex);
                if (st->generation != gen) break;
                const bool needsTag = std::any_of(st->tracks.begin(), st->tracks.end(), [&p](const Track& t) {
                    return t.path == p && !t.probed;
                });
                if (!needsTag) continue;
            }
            AudioTags tags;
            bool ok = false;
            if (p[0] == '/') {
                ok = probeAudioTags(p, tags);
            } else if (isRemotePath(p)) {
                if (hasPrefix(p, "sftp://")) usedSftp = true;
                auto yieldNow = [&p] { return musicRemoteProbeShouldWait(p); };
                for (int attempt = 0; attempt < 20 && !stop->load(std::memory_order_acquire); ++attempt) {
                    while (yieldNow() && !stop->load(std::memory_order_acquire)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                    if (stop->load(std::memory_order_acquire)) break;
                    if (SmbCredentialsManager::instance().loginBlocked(p)) break;
                    bool interrupted = false;
                    ok = probeRemoteAudioTags(
                        p, tags, [&] { return stop->load(std::memory_order_acquire) || yieldNow(); }, &interrupted);
                    if (ok || !interrupted) break;
                    for (int s = 0; s < 3 && !stop->load(std::memory_order_acquire); ++s) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
            }
            if (!ok) continue;
            std::shared_ptr<Shared> st = weakState.lock();
            if (!st || stop->load(std::memory_order_acquire)) break;
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->generation != gen) break;
            for (Track& t : st->tracks) if (t.path == p) {
                if (!tags.title.empty()) t.title = tags.title;
                t.artist = tags.artist;
                if (tags.duration > 0.0) t.duration = tags.duration;
                t.probed = true;
            }
        }
        if (usedSftp && !stop->load(std::memory_order_acquire)) remoteDropIdleConns();
    }).detach();
}

void MusicQueue::clear() {
    stopProbe();
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->generation;
    ++state_->editRevision;
    state_->tracks.clear();
    state_->order.clear();
    state_->current = -1;
}

bool MusicQueue::empty() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->tracks.empty();
}

int MusicQueue::size() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return static_cast<int>(state_->tracks.size());
}

int MusicQueue::current() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->current;
}

void MusicQueue::setCurrent(int index) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (index >= 0 && index < static_cast<int>(state_->tracks.size())) state_->current = index;
}

bool MusicQueue::moveTrack(int index, int delta) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const int target = index + delta;
    if (index < 0 || target < 0 || index >= static_cast<int>(state_->tracks.size()) || target >= static_cast<int>(state_->tracks.size())) return false;
    std::swap(state_->tracks[static_cast<size_t>(index)], state_->tracks[static_cast<size_t>(target)]);
    for (int& item : state_->order) {
        if (item == index) item = target;
        else if (item == target) item = index;
    }
    if (!state_->shuffle) {
        std::iota(state_->order.begin(), state_->order.end(), 0);
    }
    if (state_->current == index) state_->current = target;
    else if (state_->current == target) state_->current = index;
    ++state_->editRevision;
    return true;
}

// Drag and drop (R3): the row at `from` is lifted out and put back at `to` (its index afterwards); the rows
// between shift by one. Unlike moveTrack (a swap with the neighbour) a long move keeps the order of the
// rows it passes. The play order follows the rows when Shuffle is off; with Shuffle on the shuffled play
// order is kept (only the row numbers it refers to change). `current` stays on the same track.
bool MusicQueue::moveTrackTo(int from, int to) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const int n = static_cast<int>(state_->tracks.size());
    if (from < 0 || to < 0 || from >= n || to >= n || from == to) return false;
    auto remap = [from, to](int i) {
        if (i == from) return to;
        if (from < to && i > from && i <= to) return i - 1;
        if (to < from && i >= to && i < from) return i + 1;
        return i;
    };
    QueuedTrack moving = std::move(state_->tracks[static_cast<size_t>(from)]);
    state_->tracks.erase(state_->tracks.begin() + from);
    state_->tracks.insert(state_->tracks.begin() + to, std::move(moving));
    for (int& item : state_->order) item = remap(item);
    if (!state_->shuffle) std::iota(state_->order.begin(), state_->order.end(), 0);
    if (state_->current >= 0) state_->current = remap(state_->current);
    ++state_->editRevision;
    return true;
}

bool MusicQueue::removeTrack(int index) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (index < 0 || index >= static_cast<int>(state_->tracks.size())) return false;
    int nextCurrent = state_->current;
    if (state_->current == index && state_->tracks.size() > 1) {
        const auto it = std::find(state_->order.begin(), state_->order.end(), index);
        const int pos = it == state_->order.end() ? 0 : static_cast<int>(it - state_->order.begin());
        if (pos + 1 < static_cast<int>(state_->order.size())) nextCurrent = state_->order[static_cast<size_t>(pos + 1)];
        else if (pos > 0) nextCurrent = state_->order[static_cast<size_t>(pos - 1)];
    }
    state_->tracks.erase(state_->tracks.begin() + index);
    state_->order.erase(std::remove(state_->order.begin(), state_->order.end(), index), state_->order.end());
    for (int& item : state_->order) if (item > index) --item;
    if (state_->tracks.empty()) state_->current = -1;
    else {
        if (nextCurrent > index) --nextCurrent;
        state_->current = nextCurrent;
    }
    ++state_->editRevision;
    return true;
}

void MusicQueue::addTracks(const std::vector<std::string>& paths, bool playNext) {
    if (paths.empty()) return;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        int trackInsert = static_cast<int>(state_->tracks.size());
        int orderInsert = static_cast<int>(state_->order.size());
        if (playNext && state_->current >= 0) {
            const auto it = std::find(state_->order.begin(), state_->order.end(), state_->current);
            if (it != state_->order.end()) {
                orderInsert = static_cast<int>(it - state_->order.begin()) + 1;
                trackInsert = state_->current + 1;
            }
        }
        for (int& item : state_->order) if (item >= trackInsert) item += static_cast<int>(paths.size());
        state_->tracks.insert(state_->tracks.begin() + trackInsert, paths.size(), QueuedTrack{});
        for (size_t n = 0; n < paths.size(); ++n) {
            const auto& p = paths[n];
            state_->tracks[static_cast<size_t>(trackInsert) + n] = {{p, fileTitle(p), {}, 0.0, false, {}, {}}};
        }
        for (size_t n = 0; n < paths.size(); ++n)
            state_->order.insert(state_->order.begin() + std::min(orderInsert + static_cast<int>(n), static_cast<int>(state_->order.size())),
                                 trackInsert + static_cast<int>(n));
        ++state_->editRevision;
        gen = state_->generation;
    }
    std::weak_ptr<Shared> weakState = state_;
    std::thread([weakState, paths, gen] {
        bool usedSftp = false;
        for (const std::string& p : paths) {
            std::shared_ptr<Shared> st = weakState.lock();
            if (!st) break;
            {
                std::lock_guard<std::mutex> lock(st->mutex);
                if (st->generation != gen) break;
            }
            if (p.empty() || VaultManager::isPrivatePath(p) || vaultcrypto::hasExtension(p)) continue;
            AudioTags tags;
            bool ok = false;
            if (p[0] == '/') ok = probeAudioTags(p, tags);
            else if (isRemotePath(p)) {
                if (startsWith(p, "sftp://")) usedSftp = true;
                auto yieldNow = [&p] { return musicRemoteProbeShouldWait(p); };
                for (int attempt = 0; attempt < 20; ++attempt) {
                    while (yieldNow()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                        st = weakState.lock();
                        if (!st) break;
                        std::lock_guard<std::mutex> lock(st->mutex);
                        if (st->generation != gen) break;
                    }
                    if (!st) break;
                    {
                        std::lock_guard<std::mutex> lock(st->mutex);
                        if (st->generation != gen) break;
                    }
                    if (SmbCredentialsManager::instance().loginBlocked(p)) break;
                    bool interrupted = false;
                    ok = probeRemoteAudioTags(p, tags, [&] {
                        if (yieldNow()) return true;
                        auto current = weakState.lock();
                        if (!current) return true;
                        std::lock_guard<std::mutex> lock(current->mutex);
                        return current->generation != gen;
                    }, &interrupted);
                    if (ok || !interrupted) break;
                    for (int s = 0; s < 3; ++s) std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
            if (!ok) continue;
            st = weakState.lock();
            if (!st) break;
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->generation != gen) break;
            for (Track& live : st->tracks) if (live.path == p) {
                if (!tags.title.empty()) live.title = tags.title;
                live.artist = tags.artist;
                if (tags.duration > 0.0) live.duration = tags.duration;
                live.probed = true;
            }
        }
        if (usedSftp) remoteDropIdleConns();
    }).detach();
}

std::vector<std::string> MusicQueue::paths() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<std::string> out; out.reserve(state_->tracks.size());
    for (int index : state_->order) if (index >= 0 && index < static_cast<int>(state_->tracks.size()))
        out.push_back(state_->tracks[static_cast<size_t>(index)].path);
    return out;
}

std::vector<PlaylistEntry> MusicQueue::playlistEntries() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<PlaylistEntry> entries;
    entries.reserve(state_->tracks.size());
    for (const auto& track : state_->tracks)
        entries.push_back({track.path, track.playlistTitle, track.playlistLength, track.metadata});
    return entries;
}

bool MusicQueue::matchesPlaylist(const std::vector<PlaylistEntry>& entries) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return std::equal(state_->tracks.begin(), state_->tracks.end(), entries.begin(), entries.end(),
                      [](const QueuedTrack& track, const PlaylistEntry& entry) {
        return track.path == entry.path && track.playlistTitle == entry.title &&
               track.playlistLength == entry.length && track.metadata == entry.metadata;
    });
}

void MusicQueue::clearPlsFields() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (auto& track : state_->tracks) track.metadata.plsFields.clear();
    ++state_->editRevision;
}

uint64_t MusicQueue::editRevision() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->editRevision;
}

uint64_t MusicQueue::generation() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->generation;
}

MusicQueue::Track MusicQueue::track(int index) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (index >= 0 && index < static_cast<int>(state_->tracks.size()))
        return state_->tracks[static_cast<size_t>(index)];
    return {};
}

double MusicQueue::totalDuration() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    double sum = 0.0;
    for (const Track& t : state_->tracks) sum += t.duration;
    return sum;
}

int MusicQueue::next(bool finished) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->tracks.empty() || state_->current < 0) return -1;
    if (finished && state_->repeat == Repeat::One) return state_->current;
    const auto it = std::find(state_->order.begin(), state_->order.end(), state_->current);
    const size_t pos = static_cast<size_t>(it - state_->order.begin());
    if (pos + 1 < state_->order.size()) return state_->order[pos + 1];
    return state_->repeat == Repeat::Off ? -1 : state_->order.front();
}

int MusicQueue::findAfterCurrent(const std::string& path) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const int n = static_cast<int>(state_->order.size());
    if (n == 0 || path.empty()) return -1;
    const auto it = std::find(state_->order.begin(), state_->order.end(), state_->current);
    const int pos = it != state_->order.end() ? static_cast<int>(it - state_->order.begin()) : -1;
    for (int k = 1; k <= n; ++k) {
        const int idx = state_->order[static_cast<size_t>((pos + k + n) % n)];
        if (idx >= 0 && idx < static_cast<int>(state_->tracks.size()) && state_->tracks[static_cast<size_t>(idx)].path == path) {
            return idx;
        }
    }
    return -1;
}

int MusicQueue::previous() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->tracks.empty() || state_->current < 0) return -1;
    const auto it = std::find(state_->order.begin(), state_->order.end(), state_->current);
    const size_t pos = static_cast<size_t>(it - state_->order.begin());
    if (pos > 0 && pos < state_->order.size()) return state_->order[pos - 1];
    return state_->repeat == Repeat::Off ? state_->current : state_->order.back();
}

bool MusicQueue::shuffle() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->shuffle;
}

void MusicQueue::setShuffle(bool on) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->shuffle = on;
    state_->rebuildOrderLocked();
}

MusicQueue::Repeat MusicQueue::repeat() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->repeat;
}

void MusicQueue::setRepeat(Repeat r) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->repeat = r;
}

void MusicQueue::cycleRepeat() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->repeat =
        state_->repeat == Repeat::Off ? Repeat::All : (state_->repeat == Repeat::All ? Repeat::One : Repeat::Off);
}

void MusicQueue::Shared::rebuildOrderLocked() {
    order.resize(tracks.size());
    std::iota(order.begin(), order.end(), 0);
    if (!shuffle || order.empty()) return;
    // Shuffled: the current track first, the rest in random order after it.
    static std::mt19937 rng{std::random_device{}()};
    std::shuffle(order.begin(), order.end(), rng);
    const auto it = std::find(order.begin(), order.end(), current);
    if (it != order.end()) std::iter_swap(order.begin(), it);
}

bool gaplessPathOk(const std::string& path) {
    if (path.empty() || !isAudioFile(path)) return false;
    if (path[0] == '/') return true;
    for (const char* scheme : {"smb://", "sftp://", "dav://", "davs://"}) {
        if (path.rfind(scheme, 0) == 0) return true;
    }
    return false;
}

bool gaplessEligible(const GaplessConditions& c, const std::string& nextPath) {
    return c.screenReady && !c.networkPaused && !c.deferredLoad && !c.bench && c.duration > 0.0 &&
           c.duration < kGaplessMaxTrackSec && !c.currentPrivate && !c.nextPrivate && !c.nextLoginBlocked &&
           !c.nextUnfinished && gaplessPathOk(nextPath);
}

GaplessArmPlan planGaplessArm(const GaplessArmInput& in) {
    using A = GaplessArmPlan::Action;
    const bool armed = !in.armedPath.empty();
    const bool samePath = armed && in.armedPath == in.nextPath;
    if (in.committed) {
        // The engine switched already (not heard yet): keep it while it is still what comes next,
        // else undo it (cancelNext un-commits while none of it was played).
        if (in.eligible && in.nextIndex >= 0 && samePath) return {A::Keep, in.nextIndex};
        return {A::Cancel, -1};
    }
    if (!in.eligible || in.nextIndex < 0 || in.nextPath.empty()) {
        return armed ? GaplessArmPlan{A::Cancel, -1} : GaplessArmPlan{A::None, -1};
    }
    const double left = in.duration - in.position;
    const bool inWindow = in.duration > 0.0 && left <= kGaplessLeadSec;
    if (!inWindow) {
        // A seek back out of the window keeps the arm for a while (a small step back), not for the
        // rest of a long track: a prepared share track holds a read-ahead and a netplay stream.
        const bool farOut = in.duration > 0.0 && left > kGaplessKeepOutsideSec;
        return (armed && (!samePath || farOut)) ? GaplessArmPlan{A::Cancel, -1} : GaplessArmPlan{A::None, -1};
    }
    // (Failed / Declined stay as they are: the normal open at the end says why.)
    if (samePath && in.engineHasArmed) return {A::Keep, in.nextIndex};
    if (in.sinceLastPrepareSec < kGaplessMinPrepareGapSec) return {A::None, -1};
    return {A::Prepare, in.nextIndex};
}

}  // namespace pixelvr
