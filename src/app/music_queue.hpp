#pragma once
// Music playlist of one screen: the audio files of the folder a track was
// opened from, in folder order, with shuffle / repeat and the next / previous
// logic. Tags (title, artist, duration) are read in the background.

#include "gfx/ui_tokens.hpp"
#include "media/cover_art.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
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
    void setRepeat(Repeat r);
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

// Converts persisted integer repeat mode (0=Off, 1=All, 2=One) to MusicQueue::Repeat.
inline MusicQueue::Repeat musicRepeatFromInt(int v) {
    if (v == 1) return MusicQueue::Repeat::All;
    if (v == 2) return MusicQueue::Repeat::One;
    return MusicQueue::Repeat::Off;
}

// Pure descriptor of dock buttons/pills when a music screen is selected (MU1 stage 2).
struct MusicDockInfo {
    bool active = false;
    bool seekIconsAreTrackSkip = false;
    std::string seekBackTip;
    std::string seekFwdTip;
    bool repeatVisible = false;
    bool repeatLit = false;
    std::string repeatLabel;
    std::string repeatTip;
    bool shuffleVisible = false;
    bool shuffleLit = false;
    std::string shuffleLabel;
    bool middleRightVisible = false;  // right-middle pill hidden until stage 5
};

inline MusicDockInfo describeMusicDock(bool active, bool shuffle, MusicQueue::Repeat repeat) {
    MusicDockInfo info;
    if (!active) return info;
    info.active = true;
    info.seekIconsAreTrackSkip = true;
    info.seekBackTip = "Previous track";
    info.seekFwdTip = "Next track";
    info.repeatVisible = true;
    info.repeatLit = (repeat != MusicQueue::Repeat::Off);
    switch (repeat) {
        case MusicQueue::Repeat::All:
            info.repeatLabel = "Repeat: All";
            info.repeatTip = "Repeat this track";
            break;
        case MusicQueue::Repeat::One:
            info.repeatLabel = "Repeat: One";
            info.repeatTip = "Turn repeat off";
            break;
        case MusicQueue::Repeat::Off:
        default:
            info.repeatLabel = "Repeat: Off";
            info.repeatTip = "Repeat all tracks";
            break;
    }
    info.shuffleVisible = true;
    info.shuffleLit = shuffle;
    info.shuffleLabel = shuffle ? "Shuffle: On" : "Shuffle: Off";
    info.middleRightVisible = false;
    return info;
}

// Previous-track rule shared by dock |< and bumper tap: back within the first 3 s goes to the
// previous track, else restarts the current track at 0.
constexpr double kMusicPreviousRestartSec = 3.0;

struct MusicPreviousPlan {
    enum class Action { None, RestartTrack, PlayTrack };
    Action action = Action::None;
    int trackIndex = -1;
};

inline MusicPreviousPlan planMusicPrevious(double positionSec, int currentIndex, int previousIndex,
                                           bool networkPaused = false) {
    if (networkPaused) {
        if (previousIndex >= 0) return {MusicPreviousPlan::Action::PlayTrack, previousIndex};
        return {MusicPreviousPlan::Action::None, -1};
    }
    if (positionSec <= kMusicPreviousRestartSec && previousIndex >= 0 && previousIndex != currentIndex) {
        return {MusicPreviousPlan::Action::PlayTrack, previousIndex};
    }
    if (currentIndex >= 0) return {MusicPreviousPlan::Action::RestartTrack, currentIndex};
    return {MusicPreviousPlan::Action::None, -1};
}

// Tap-vs-hold gate for bumpers: a bumper tap fires on release only if it was not held too long,
// no stick moved off-centre, and no menu/other bumper blocked it while held or at release.
struct BumperTapGate {
    bool down = false;
    bool spoiled = false;
    bool update(bool held, bool tapEdge, bool blocked) {
        if (held) {
            if (!down) {
                down = true;
                spoiled = false;
            }
            if (blocked) spoiled = true;
            return false;
        }
        const bool fire = tapEdge && !blocked && !(down && spoiled);
        down = false;
        spoiled = false;
        return fire;
    }
};

// Whether thumbstick Y should scroll the hovered music queue panel instead of passing through
// to flat-screen distance/resize. When either bumper is held or a bumper shift is still latched
// until the sticks return to centre, the stick must reach the resize handler even while the
// laser rests on the queue panel.
inline bool musicQueueScrollTakesStick(bool hoveringQueue, float thumbstickY, bool previousHeld,
                                       bool nextHeld, bool panShiftLatched) {
    if (!hoveringQueue) return false;
    if (previousHeld || nextHeld || panShiftLatched) return false;
    return std::fabs(thumbstickY) > 0.3f;
}

// Pure layout metrics for the music view (in screen model units: x -1.6..1.6, y -0.9..0.9),
// scaled by uiTextScale_ and clamped so text never overflows its cover column or queue panel.
struct MusicViewLayout {
    static constexpr float kPanelCx = 0.73f;
    static constexpr float kPanelCy = 0.0f;
    static constexpr float kPanelHw = 0.79f;
    static constexpr float kPanelHh = 0.82f;
    static constexpr float kHeaderY = 0.715f;
    static constexpr float kRowsTop = 0.62f;
    static constexpr float kRowH = 0.150f;
    static constexpr float kRowHalfH = kRowH * 0.5f - 0.006f;
    static constexpr float kInfoCx = music::kCoverCx;
    static constexpr float kInfoMaxW = 1.28f;

    float infoCx = kInfoCx;
    float infoMaxW = kInfoMaxW;
    float infoTitleY = 0.0f;
    float infoArtistY = 0.0f;
    float infoAlbumY = 0.0f;
    float infoTitleH = 0.0f;
    float infoArtistH = 0.0f;
    float infoAlbumH = 0.0f;

    float headerY = kHeaderY;
    float headerTitleH = 0.0f;
    float headerInfoH = 0.0f;
    float headerTitleMaxW = 0.48f;
    float headerInfoMaxW = 0.90f;

    float rowSingleTitleH = 0.0f;
    float rowTitleH = 0.0f;
    float rowArtistH = 0.0f;
    float rowTitleOffY = 0.0f;
    float rowArtistOffY = 0.0f;
    float rowDurH = 0.0f;
    float rowNumH = 0.0f;
    float rowMaxDurW = 0.24f;
};

inline MusicViewLayout computeMusicViewLayout(float uiTextScale) {
    MusicViewLayout l;
    const float tScale = std::clamp(uiTextScale, 0.85f, 1.75f);
    const float s = tScale / 1.20f;

    // Left column below the cover: expanded into the space freed by removing on-screen transport buttons.
    constexpr float kCoverBottom = music::kCoverCy - music::kCoverHalf;  // -0.23
    constexpr float kTopY = kCoverBottom - 0.060f;                        // -0.29
    constexpr float kBottomLimit = -0.82f;
    constexpr float kAvailH = kTopY - kBottomLimit;  // 0.53

    float titleH = 0.088f * s;
    float artistH = 0.074f * s;
    float albumH = 0.062f * s;
    float gap = std::clamp(0.036f * s, 0.026f, 0.044f);
    const float totalH = titleH + artistH + albumH + 2.0f * gap;
    if (totalH > kAvailH) {
        const float fit = kAvailH / totalH;
        titleH *= fit;
        artistH *= fit;
        albumH *= fit;
        gap *= fit;
    }
    l.infoTitleH = titleH;
    l.infoArtistH = artistH;
    l.infoAlbumH = albumH;
    l.infoTitleY = kTopY - 0.5f * titleH;
    l.infoArtistY = l.infoTitleY - 0.5f * titleH - gap - 0.5f * artistH;
    l.infoAlbumY = l.infoArtistY - 0.5f * artistH - gap - 0.5f * albumH;

    // Queue panel header.
    l.headerTitleH = std::min(0.110f, 2.0f * uitok::kTextBody * s);
    l.headerInfoH = std::min(0.100f, 2.0f * uitok::kTextSecondary * s);

    // Queue rows: keep two-line rows comfortably inside [-kRowHalfH, +kRowHalfH].
    l.rowSingleTitleH = std::min(0.108f, 2.0f * uitok::kTextBody * s);
    const float rawTitleH = 2.0f * uitok::kTextBody * s;
    const float rawArtistH = 2.0f * uitok::kTextCaption * s;
    constexpr float kRowLineGap = 0.008f;
    constexpr float kMaxTwoLineH = 2.0f * MusicViewLayout::kRowHalfH - 0.014f - kRowLineGap;  // 0.116
    const float k = std::min(1.0f, kMaxTwoLineH / (rawTitleH + rawArtistH));
    l.rowTitleH = rawTitleH * k;
    l.rowArtistH = rawArtistH * k;
    l.rowTitleOffY = 0.5f * (l.rowArtistH + kRowLineGap);
    l.rowArtistOffY = -0.5f * (l.rowTitleH + kRowLineGap);
    l.rowDurH = std::min(0.092f, 2.0f * uitok::kTextSecondary * s);
    l.rowNumH = std::min(0.080f, 2.0f * uitok::kTextCaption * s);
    return l;
}

}  // namespace pixelvr
