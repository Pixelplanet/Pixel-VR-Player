#pragma once
// Music playlist of one screen: the audio files of the folder a track was
// opened from, in folder order, with shuffle / repeat and the next / previous
// logic. Tags (title, artist, duration) are read in the background.

#include "media/cover_art.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace pixelvr {

// Probe order around `current`: current track first, then neighbours alternating outward
// (current+1, current-1, current+2, current-2, ...). Pure, headless-tested.
std::vector<int> musicProbeOrder(int count, int current);

// True when a remote tag probe for `uri` must pause/yield so playback is not starved or
// blocked on the SMB lock (smb:// waits whenever any network stream is open, even paused).
bool musicRemoteProbeShouldWait(const std::string& uri, bool busy, int openStreams);
bool musicRemoteProbeShouldWait(const std::string& uri);

// Outcome when opening a queued track fails (headless-tested).
enum class MusicOpenFailure { Skip, PauseNetwork, PauseLogin, Cancelled };
MusicOpenFailure classifyMusicOpenFailure(const std::string& path, const std::string& error);

// Queue update decision when an audio file finishes opening in App::finishLoadMedia (headless-tested).
struct MusicOpenQueuePlan {
    enum class Action { UpdateExisting, SetList, BuildFromFolder };
    Action action = Action::SetList;
    std::vector<std::string> tracks;
    int current = 0;
};
MusicOpenQueuePlan planMusicOpenQueue(const std::string& path, bool fromQueue, int existingIndex,
                                      bool openMusicFolder, const std::vector<std::string>& openMusicList);

class MusicQueue {
public:
    struct Track {
        std::string path;
        std::string title;   // tag, else the file name
        std::string artist;  // tag, may be empty
        double duration = 0.0;
        bool probed = false;
    };
    enum class Repeat { Off, All, One };

    MusicQueue() = default;
    ~MusicQueue();
    MusicQueue(const MusicQueue&) = delete;
    MusicQueue& operator=(const MusicQueue&) = delete;

    // Replaces the queue; `current` is the track playing now. If `currentTags` is given,
    // those tags are applied immediately to `current` without waiting for background probing.
    void set(const std::vector<std::string>& paths, int current, const AudioTags* currentTags = nullptr);
    void updateTrackTags(int index, const std::string& path, const AudioTags& tags);
    void clear();
    bool empty() const;
    int size() const;
    int current() const;
    void setCurrent(int index);
    int indexOf(const std::string& path) const;
    Track track(int index) const;  // copy; safe while tags are being read
    double totalDuration() const;  // of the tracks read so far

    // Index to play after / before the current one in play order, or -1.
    // `finished` = the current track ended by itself (Repeat::One replays it).
    int next(bool finished) const;
    int previous() const;

    bool shuffle() const;
    void setShuffle(bool on);
    Repeat repeat() const;
    void cycleRepeat();  // Off -> All -> One -> Off

private:
    struct Shared {
        mutable std::mutex mutex;
        std::vector<Track> tracks;
        std::vector<int> order;  // play order (indices into tracks)
        int current = -1;
        bool shuffle = false;
        Repeat repeat = Repeat::Off;
        uint64_t generation = 0;
        void rebuildOrderLocked();
    };

    void stopProbe();

    // Shared with detached background probe workers so set()/clear()/~MusicQueue() never block
    // the XR frame thread waiting on network timeouts.
    std::shared_ptr<Shared> state_ = std::make_shared<Shared>();
    std::shared_ptr<std::atomic<bool>> probeStop_;
};

}  // namespace pixelvr
