#pragma once
// Music playlist of one screen: the audio files of the folder a track was
// opened from, in folder order, with shuffle / repeat and the next / previous
// logic. Tags (title, artist, duration) are read in the background.

#include "app/playlist_store.hpp"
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

// Background music and videos (owner decision D4, 2026-12-20): a video with sound no longer pauses the
// music; only the user pauses or stops it. Headset removal still pauses (Pause on Removal). A
// `pausedForVideo` left over from an older pause (a restored session) is simply resumed.
enum class BackgroundPlaybackEvent { Tick, VideoPaused, VideoClosed, HeadsetOff, HeadsetOn };
struct BackgroundMusicPolicyState {
    bool paused = false;
    bool pausedForVideo = false;
    bool pausedForHeadset = false;
};
bool musicCanMinimize(const std::vector<std::string>& paths);
// Tracks the background (side panel) queue takes through Add to Queue / Play Next: none private
// (the vault never reaches the strip or the panel), and at least one.
bool musicBackgroundQueueAccepts(const std::vector<std::string>& paths);
BackgroundMusicPolicyState updateBackgroundMusicPolicy(BackgroundMusicPolicyState state,
                                                        BackgroundPlaybackEvent event);
int musicRestoreSlot(int preferredSlot, const std::vector<bool>& occupied);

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
        std::string playlistTitle;
        std::optional<std::string> playlistLength;
    };
    enum class Repeat { Off, All, One };

    MusicQueue() = default;
    ~MusicQueue();
    MusicQueue(const MusicQueue&) = delete;
    MusicQueue& operator=(const MusicQueue&) = delete;

    // Replaces the queue; `current` is the track playing now. If `currentTags` is given,
    // those tags are applied immediately to `current` without waiting for background probing.
    // For a new playlist, defer probing until its first playable track has opened.
    enum class Probe { Start, Defer };
    void set(const std::vector<std::string>& paths, int current, const AudioTags* currentTags = nullptr,
             Probe probe = Probe::Start);
    void setPlaylist(const std::vector<PlaylistEntry>& entries);
    void startProbe();
    void updateTrackTags(int index, const std::string& path, const AudioTags& tags);
    void clear();
    bool empty() const;
    int size() const;
    int current() const;
    void setCurrent(int index);
    bool moveTrack(int index, int delta);
    bool removeTrack(int index);
    void addTracks(const std::vector<std::string>& paths, bool playNext = false);
    std::vector<std::string> paths() const;  // playback order
    // The editable row order and file metadata are independent of Shuffle and audio tags.
    std::vector<PlaylistEntry> playlistEntries() const;
    bool matchesPlaylist(const std::vector<PlaylistEntry>& entries) const;
    void clearPlsFields();  // after saving this queue to a new M3U8
    uint64_t editRevision() const;
    uint64_t generation() const;
    Track track(int index) const;  // copy; safe while tags are being read
    double totalDuration() const;  // of the tracks read so far

    // Index to play after / before the current one in play order, or -1.
    // `finished` = the current track ended by itself (Repeat::One replays it).
    int next(bool finished) const;
    int previous() const;
    // The first row with `path` after the current one in play order (wrapping, the current row
    // last), or -1.
    int findAfterCurrent(const std::string& path) const;

    bool shuffle() const;
    void setShuffle(bool on);
    Repeat repeat() const;
    void setRepeat(Repeat r);
    void cycleRepeat();  // Off -> All -> One -> Off

private:
    struct QueuedTrack : Track {
        PlaylistEntryMetadata metadata{};
    };

    struct Shared {
        mutable std::mutex mutex;
        std::vector<QueuedTrack> tracks;
        std::vector<int> order;  // play order (indices into tracks)
        int current = -1;
        bool shuffle = false;
        Repeat repeat = Repeat::Off;
        uint64_t generation = 0;
        uint64_t editRevision = 0;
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
    return info;
}

// Background music and the dock (docs/concepts/MUSIC_PANEL_CONCEPT.md, stage S1). With no screen open
// the whole dock plays the background queue (the music-only dock: Repeat, |< || >|, Shuffle, volume,
// timeline, "Maximize"); with a screen open the dock is that screen's and the Now Playing strip at its
// bottom carries the music's own |< || >|.
struct MusicStripMode {
    bool strip = false;           // the strip shows at the dock's bottom
    bool musicOnlyDock = false;   // the dock's transport is the background music's
    bool stripTransport = false;  // the strip shows |< || >|
};
inline MusicStripMode musicStripMode(bool backgroundQueued, int activeScreens) {
    MusicStripMode m;
    if (!backgroundQueued) return m;
    m.strip = true;
    m.musicOnlyDock = activeScreens <= 0;
    m.stripTransport = !m.musicOnlyDock;
    return m;
}

// Music UI states and transitions (docs/concepts/MUSIC_PANEL_CONCEPT.md, stage S3). None: no music.
// Strip: background music, the panel pushed back into the dock's Now Playing strip (A). Panel: the
// side panel popped out (B, how background music always opens: D1). Screen: the music on a screen
// (C; vault music only ever plays there). Pure, headless-tested.
enum class MusicUiState { None, Strip, Panel, Screen };
enum class MusicUiEvent {
    OpenMusic,       // a music file / folder / playlist opened (not private)
    OpenVaultMusic,  // vault music: always on a screen
    ArrowTab,        // the strip's arrow tab (or its cover / title)
    Maximize,        // the panel's / dock's Maximize: onto a screen
    Minimize,        // the music screen's Minimize
    Close,           // Stop / Close: the music ends
    HubOpened,
    HubClosed,
    VideoStarted,    // (D4: the music and the panel stay as they are)
    VideoStopped,
    DockFaded,
    DockShown,
};
struct MusicUiTransition {
    MusicUiState state = MusicUiState::None;
    bool panelVisible = false;  // the side panel shows after the event
    bool animate = false;       // the drawer slides (out or back in); else it snaps
};
inline MusicUiTransition planMusicUiTransition(MusicUiState state, MusicUiEvent event, bool pinned) {
    using S = MusicUiState;
    using E = MusicUiEvent;
    MusicUiTransition t;
    t.state = state;
    bool shown = true;  // (the hub / the dock fading hide a panel that is out)
    switch (event) {
        case E::OpenMusic:
            // Music on a screen keeps its screen (the screen's queue is replaced); else the panel.
            t.state = state == S::Screen ? S::Screen : S::Panel;
            t.animate = state == S::None || state == S::Strip;
            break;
        case E::OpenVaultMusic: t.state = S::Screen; break;
        case E::ArrowTab:
            if (state == S::Strip) t.state = S::Panel;
            else if (state == S::Panel) t.state = S::Strip;
            t.animate = t.state != state;
            break;
        case E::Maximize:
            if (state == S::Strip || state == S::Panel) t.state = S::Screen;
            break;
        case E::Minimize:
            if (state == S::Screen) {
                t.state = S::Panel;
                t.animate = true;
            }
            break;
        case E::Close: t.state = S::None; break;
        case E::HubOpened: shown = false; break;
        case E::HubClosed:
        case E::DockShown:
        case E::VideoStarted:
        case E::VideoStopped: break;
        case E::DockFaded: shown = pinned; break;
    }
    t.panelVisible = t.state == S::Panel && shown;
    return t;
}

// Where a music file / folder / playlist opened by the user goes (stage S3). Panel: the background
// queue with the side panel popped out (no screen is touched). Screen: onto the music screen that
// already plays (`musicScreenSlot`, its queue is replaced: concept 11.2). Normal: the usual screen
// open (not music, a vault file, or a stream URL).
struct MusicOpenRoute {
    enum class Kind { Normal, Panel, PanelPlaylist, Screen };
    Kind kind = Kind::Normal;
    int slot = -1;  // Screen: the music screen
};
inline MusicOpenRoute musicOpenRoute(bool audioFile, bool playlistFile, bool privatePath, bool httpUrl,
                                     int musicScreenSlot) {
    MusicOpenRoute r;
    if ((!audioFile && !playlistFile) || privatePath || (playlistFile && httpUrl)) return r;
    if (musicScreenSlot >= 0) {
        r.kind = MusicOpenRoute::Kind::Screen;
        r.slot = musicScreenSlot;
        return r;
    }
    r.kind = audioFile ? MusicOpenRoute::Kind::Panel : MusicOpenRoute::Kind::PanelPlaylist;
    return r;
}

// The side panel's saved tab (settings.conf music_panel_tab = now | queue | lyrics).
inline const char* musicPanelTabKey(int tab) {
    return tab == 1 ? "queue" : tab == 2 ? "lyrics" : "now";
}
inline int musicPanelTabFromKey(const std::string& key) {
    return key == "queue" ? 1 : key == "lyrics" ? 2 : 0;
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

// Gapless playback (stage 4, docs/MUSIC_PLAYER.md): when the frame loop asks the engine to open the
// next track ahead (MediaEngine::prepareNext). Pure, headless-tested.
constexpr double kGaplessLeadSec = 15.0;             // arm this long before the end
constexpr double kGaplessMaxTrackSec = 20.0 * 60.0;  // longer tracks keep their resume position (cold path)
constexpr double kGaplessMinPrepareGapSec = 0.25;    // between two Prepare starts (queue edits in a burst)
constexpr double kGaplessKeepOutsideSec = 30.0;      // a seek back further than this from the end drops the arm

// Whether a screen may play its queue gaplessly at all, and whether `nextPath` may be opened ahead.
struct GaplessConditions {
    bool screenReady = false;     // open, not opening, no abandoned open, a music screen, not web / Plex
    bool networkPaused = false;   // the queue paused on a share error
    bool deferredLoad = false;    // a load waits for the engine
    bool bench = false;           // a bench script runs
    double duration = 0.0;        // the playing track's length
    bool currentPrivate = false;  // the playing track is a vault / private path
    bool nextPrivate = false;     // ... the next one (VaultManager, .pvrv, vault share)
    bool nextLoginBlocked = false;
    bool nextUnfinished = false;  // a download still being written
};
// Local files and smb:// sftp:// dav(s):// shares with an audio extension (no http, no playlists).
bool gaplessPathOk(const std::string& path);
bool gaplessEligible(const GaplessConditions& c, const std::string& nextPath);

struct GaplessArmInput {
    bool eligible = false;
    bool committed = false;        // the engine already switched to armedPath (not yet taken by the app)
    double position = 0.0;
    double duration = 0.0;
    int nextIndex = -1;            // queue.next(true)
    std::string nextPath;
    int armedIndex = -1;           // what this screen armed (empty path: nothing)
    std::string armedPath;
    bool engineHasArmed = false;   // the engine holds armedPath (Preparing / Ready / Failed / Declined)
    double sinceLastPrepareSec = 1e9;
};
struct GaplessArmPlan {
    enum class Action { None, Keep, Prepare, Cancel };
    Action action = Action::None;
    int index = -1;
};
GaplessArmPlan planGaplessArm(const GaplessArmInput& in);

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

// Pure adaptive layout metrics for the music view (in screen model units: x -1.6..1.6,
// y -0.9..0.9). Enforces a minimum readable visual angle for body text from the screen's real
// height and head distance, simplifying in order with hysteresis as space tightens:
//   Full (9..5 two-line rows + album) -> CompactQueue (5..4 single-line rows, no row artist/album)
//   -> CoverOnly (queue hidden, large cover + title + artist across the screen).
constexpr float kMusicScreenModelW = 3.2f;
constexpr float kMusicScreenModelH = 1.8f;
constexpr float kMusicMinBodyAngleDeg = 0.92f;   // multiplied by clamped uiTextScale (1.104 deg at 120%)
constexpr float kMusicLayoutHysteresis = 0.08f;  // 8% restore margin prevents flip-flopping on resize
constexpr int kMusicMaxQueueRows = 9;
constexpr int kMusicMinFullRows = 5;
constexpr int kMusicMaxCompactRows = 5;
constexpr int kMusicMinCompactRows = 4;
constexpr int kMusicHitNone = -1;
constexpr int kMusicHitList = 100000;
constexpr int kMusicHitSavePlaylist = 100001;
constexpr int kMusicHitSaveNewPlaylist = 100002;
// MU1 stage 6 (decision 4): Queue / Lyrics are tabs in the screen's queue panel.
constexpr int kMusicHitTabQueue = 100003;
constexpr int kMusicHitTabLyrics = 100004;
// A music screen's "Minimize" button (back to the side panel): top-left, above the cover.
constexpr int kMusicHitMinimize = 100005;
constexpr int kMusicHitEditBase = 200000;  // 3 ids per absolute queue row: move up, move down, remove
inline int musicQueueEditHit(int row, int action) { return kMusicHitEditBase + row * 3 + action; }
// Row edit buttons (Full layout): up, down, remove at the row's right end, shown on the row under the laser.
constexpr float kMusicRowEditHalfW = 0.046f;
constexpr float kMusicRowEditPitch = 0.100f;
constexpr float kMusicRowEditReserve = 3.0f * kMusicRowEditPitch + 0.030f;  // room the title gives up on that row
inline float musicRowEditButtonX(float rowCx, float rowHw, int action) {
    return rowCx + rowHw - 0.020f - kMusicRowEditHalfW - static_cast<float>(2 - action) * kMusicRowEditPitch;
}
inline bool decodeMusicQueueEditHit(int hit, int& row, int& action) {
    if (hit < kMusicHitEditBase) return false;
    const int v = hit - kMusicHitEditBase;
    row = v / 3;
    action = v % 3;
    return true;
}

enum class MusicViewMode { Full, CompactQueue, CoverOnly };

struct MusicViewAdaptiveState {
    MusicViewMode mode = MusicViewMode::Full;
    int visibleRows = kMusicMaxQueueRows;
    bool valid = false;
};

inline float musicModelHeightToAngleDeg(float modelH, float screenHeightM, float distanceM) {
    const float hM = std::max(screenHeightM, 0.05f);
    const float dM = std::max(distanceM, 0.25f);
    const float worldH = std::max(0.0f, modelH) * (hM / kMusicScreenModelH);
    return 2.0f * std::atan(0.5f * worldH / dM) * 57.2957795f;
}

inline float musicAngleDegToModelHeight(float angleDeg, float screenHeightM, float distanceM) {
    const float hM = std::max(screenHeightM, 0.05f);
    const float dM = std::max(distanceM, 0.25f);
    const float worldH = 2.0f * dM * std::tan(0.5f * std::max(0.0f, angleDeg) * 0.0174532925f);
    return worldH * (kMusicScreenModelH / hM);
}

// Effective viewing distance in metres from `headPos` to a screen (flat or curved cylinder of
// radius `bendR` wrapping toward `+nAxis` as in quad.vert / ui.vert).
inline float musicScreenEffectiveDistance(const float headPos[3], const float center[3], const float xAxis[3],
                                          const float nAxis[3], float halfW, float bendR) {
    auto distTo = [&](float px, float py, float pz) {
        const float dx = px - headPos[0];
        const float dy = py - headPos[1];
        const float dz = pz - headPos[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    if (bendR <= 1e-4f || halfW <= 1e-4f) {
        return std::max(0.25f, distTo(center[0], center[1], center[2]));
    }
    float sum = 0.0f;
    for (float sign : {-0.5f, 0.5f}) {
        const float a = (sign * halfW) / bendR;
        const float lx = bendR * std::sin(a);
        const float lz = bendR * (1.0f - std::cos(a));
        sum += distTo(center[0] + xAxis[0] * lx + nAxis[0] * lz,
                      center[1] + xAxis[1] * lx + nAxis[1] * lz,
                      center[2] + xAxis[2] * lx + nAxis[2] * lz);
    }
    return std::max(0.25f, 0.5f * sum);
}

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
    // MU1 stage 6: the panel header keeps at least this much width for its text between the
    // Queue / Lyrics tabs and the Save buttons; the tabs never get narrower than kTabMinW.
    static constexpr float kHeaderTextMinW = 0.30f;
    static constexpr float kTabMinW = 0.15f;

    MusicViewMode mode = MusicViewMode::Full;
    bool showQueuePanel = true;
    bool showAlbum = true;
    bool showRowArtist = true;
    bool showRowNumber = true;
    bool showRowDuration = true;
    bool infoCentered = true;
    bool allowTitleWrap = false;
    int visibleRows = kMusicMaxQueueRows;

    float panelCx = kPanelCx;
    float panelCy = kPanelCy;
    float panelHw = kPanelHw;
    float panelHh = kPanelHh;
    float rowsTop = kRowsTop;
    float rowH = kRowH;
    float rowHalfH = kRowHalfH;
    float rowIconHalf = 0.022f;
    float rowNumOffX = 0.055f;
    float rowNumMaxW = 0.08f;
    float rowTextLeftOff = 0.11f;

    float infoCx = kInfoCx;
    float infoMaxW = kInfoMaxW;
    float infoTitleY = 0.0f;
    float infoArtistY = 0.0f;
    float infoAlbumY = 0.0f;
    float infoSingleTitleY = 0.0f;
    float infoTitleLine1Y = 0.0f;
    float infoTitleLine2Y = 0.0f;
    float infoArtistWrapY = 0.0f;
    float infoSingleLine1Y = 0.0f;
    float infoSingleLine2Y = 0.0f;
    float infoTitleH = 0.0f;
    float infoArtistH = 0.0f;
    float infoAlbumH = 0.0f;
    // MU1 stage 6: the format line under the track info (showFormat: it fits; the text itself is
    // hidden when unknown).
    bool showFormat = false;
    float infoFormatY = 0.0f;
    float infoFormatH = 0.0f;
    // MU1 stage 6 (decision 4): the Queue / Lyrics tabs in the panel header.
    float tabY = 0.0f;
    float tabHalfH = 0.0f;
    float tabW = 0.0f;
    float tabQueueCx = 0.0f;
    float tabLyricsCx = 0.0f;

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

    float minBodyAngleDeg = 0.0f;
    float effectiveBodyH = 0.0f;

    MusicViewAdaptiveState adaptiveState() const { return {mode, visibleRows, true}; }

    bool rowRect(int i, float& cx, float& cy, float& hw, float& hh) const {
        if (!showQueuePanel || i < 0 || i >= visibleRows) return false;
        cx = panelCx;
        cy = rowsTop - rowH * (static_cast<float>(i) + 0.5f);
        hw = panelHw - 0.04f;
        hh = rowHalfH;
        return true;
    }

    // Both actions share the header row in Full and CompactQueue.
    float saveNewWidth() const { return std::clamp(5.5f * headerInfoH, 0.34f, 0.52f); }
    float saveWidth() const { return std::clamp(2.4f * headerInfoH, 0.15f, 0.21f); }
    float saveRight() const { return panelCx + panelHw - 0.035f; }
    float saveHalfHeight() const { return std::clamp(0.55f * headerInfoH, 0.034f, 0.055f); }
    float saveNewLeft() const { return saveRight() - saveNewWidth(); }
    float saveLeft() const { return saveNewLeft() - 0.025f - saveWidth(); }
};

inline MusicViewLayout computeMusicViewLayout(float screenHeightM, float distanceM, float uiTextScale,
                                              const MusicViewAdaptiveState* prev = nullptr) {
    MusicViewLayout l;
    const float tScale = std::clamp(uiTextScale, 0.85f, 1.75f);
    const float s = tScale / 1.20f;
    const float hM = std::max(screenHeightM, 0.05f);
    const float dM = std::max(distanceM, 0.25f);

    const float minBodyDeg = kMusicMinBodyAngleDeg * tScale;
    const float baseBodyH = 2.0f * uitok::kTextBody * s;
    const float reqBodyH = musicAngleDegToModelHeight(minBodyDeg, hM, dM);
    const float bodyH = std::max(baseBodyH, reqBodyH);
    l.minBodyAngleDeg = minBodyDeg;
    l.effectiveBodyH = bodyH;

    constexpr float kPanelTop = MusicViewLayout::kPanelCy + MusicViewLayout::kPanelHh;  // 0.82
    constexpr float kRowsBottom = -0.76f;
    constexpr float kCoverBottom = music::kCoverCy - music::kCoverHalf;  // -0.23
    constexpr float kLeftTop = kCoverBottom - 0.050f;                    // -0.28
    constexpr float kLeftBottom = -0.84f;
    constexpr float kLeftAvailH = kLeftTop - kLeftBottom;  // 0.56

    auto headerYFor = [&](float b) {
        return std::min(MusicViewLayout::kHeaderY, kPanelTop - 0.040f - 0.5f * b);
    };
    auto rowsTopFor = [&](float b) {
        return std::min(MusicViewLayout::kRowsTop, headerYFor(b) - 0.5f * b - 0.045f);
    };
    auto rowsAvailFor = [&](float b) {
        return std::max(0.0f, rowsTopFor(b) - kRowsBottom);
    };
    auto fullRowArtistFor = [&](float b) { return 0.75f * b; };
    auto fullRowGapFor = [&](float b) { return std::max(0.008f, 0.13f * b); };
    auto fullRowPadFor = [&](float b) { return std::max(0.024f, 0.35f * b); };
    auto minFullRowFor = [&](float b) {
        return b + fullRowArtistFor(b) + fullRowGapFor(b) + fullRowPadFor(b);
    };
    auto minCompactRowFor = [&](float b) {
        return std::max(0.150f, 2.05f * b);
    };
    // MU1 stage 6 (decision 4): the Queue / Lyrics tabs at the left of the panel header (after
    // headerY / headerTitleH / headerInfoH are set). The header text (playlist title, queue info,
    // lyrics status) runs from the tabs to the Save buttons; the tabs narrow so that at least
    // kHeaderTextMinW stays for it with both Save buttons shown, at every Text Size.
    auto placeTabs = [&]() {
        l.tabY = l.headerY;
        l.tabHalfH = l.saveHalfHeight();
        const float tabLeft = l.panelCx - l.panelHw + 0.06f;
        const float textRight = l.saveLeft() - 0.035f;  // the header text's right end (linked)
        // tabLeft + 2 * tabW + 0.02 (gap) + 0.03 (text inset) + kHeaderTextMinW <= textRight
        const float roomW = 0.5f * (textRight - MusicViewLayout::kHeaderTextMinW - 0.05f - tabLeft);
        l.tabW = std::max(MusicViewLayout::kTabMinW,
                          std::min(std::clamp(2.9f * l.headerTitleH, 0.22f, 0.34f), roomW));
        l.tabQueueCx = tabLeft + 0.5f * l.tabW;
        l.tabLyricsCx = l.tabQueueCx + l.tabW + 0.02f;
    };

    auto fullFits = [&](float b) {
        const int rowsFit = static_cast<int>(std::floor(rowsAvailFor(b) / minFullRowFor(b)));
        if (rowsFit < kMusicMinFullRows) return false;
        const float tH = std::max(0.088f * s, 1.20f * b);
        const float aH = std::max(0.074f * s, 1.05f * b);
        const float alH = std::max(0.062f * s, 1.00f * b);
        return (tH + aH + alH + 2.0f * 0.018f) <= kLeftAvailH;
    };
    auto compactFits = [&](float b) {
        const int rowsFit = static_cast<int>(std::floor(rowsAvailFor(b) / minCompactRowFor(b)));
        if (rowsFit < kMusicMinCompactRows) return false;
        const float tH = std::max(0.088f * s, 1.18f * b);
        const float aH = std::max(0.074f * s, 1.00f * b);
        return (tH + aH + 0.024f) <= kLeftAvailH;
    };

    const float hystBodyH = bodyH * (1.0f + kMusicLayoutHysteresis);
    if (!prev || !prev->valid) {
        if (fullFits(bodyH)) l.mode = MusicViewMode::Full;
        else if (compactFits(bodyH)) l.mode = MusicViewMode::CompactQueue;
        else l.mode = MusicViewMode::CoverOnly;
    } else if (prev->mode == MusicViewMode::Full) {
        if (fullFits(bodyH)) l.mode = MusicViewMode::Full;
        else if (compactFits(bodyH)) l.mode = MusicViewMode::CompactQueue;
        else l.mode = MusicViewMode::CoverOnly;
    } else if (prev->mode == MusicViewMode::CompactQueue) {
        if (fullFits(hystBodyH)) l.mode = MusicViewMode::Full;
        else if (compactFits(bodyH)) l.mode = MusicViewMode::CompactQueue;
        else l.mode = MusicViewMode::CoverOnly;
    } else {
        if (fullFits(hystBodyH)) l.mode = MusicViewMode::Full;
        else if (compactFits(hystBodyH)) l.mode = MusicViewMode::CompactQueue;
        else l.mode = MusicViewMode::CoverOnly;
    }

    auto applyRowCount = [&](int minRows, int maxRows, float minRowH, float availH) {
        const int maxFit = std::clamp(static_cast<int>(std::floor(availH / minRowH)), minRows, maxRows);
        if (prev && prev->valid && prev->mode == l.mode) {
            const int growFit = std::clamp(
                static_cast<int>(std::floor(availH / (minRowH * (1.0f + kMusicLayoutHysteresis)))), minRows, maxRows);
            const int prevRows = std::clamp(prev->visibleRows, minRows, maxRows);
            if (maxFit < prevRows) l.visibleRows = maxFit;
            else if (growFit > prevRows) l.visibleRows = growFit;
            else l.visibleRows = prevRows;
        } else {
            l.visibleRows = maxFit;
        }
    };

    if (l.mode == MusicViewMode::Full) {
        l.showQueuePanel = true;
        l.showAlbum = true;
        l.showRowArtist = true;
        l.showRowNumber = true;
        l.showRowDuration = true;
        l.infoCentered = true;
        l.allowTitleWrap = false;

        l.headerY = headerYFor(bodyH);
        l.rowsTop = rowsTopFor(bodyH);
        const float avail = rowsAvailFor(bodyH);
        const float minRow = minFullRowFor(bodyH);
        applyRowCount(kMusicMinFullRows, kMusicMaxQueueRows, minRow, avail);

        l.rowH = avail / static_cast<float>(l.visibleRows);
        const float rowGap = std::clamp(0.08f * l.rowH, 0.012f, 0.024f);
        l.rowHalfH = 0.5f * (l.rowH - rowGap);

        const float rawTitleH = bodyH;
        const float rawArtistH = fullRowArtistFor(bodyH);
        const float lineGap = fullRowGapFor(bodyH);
        const float maxTwoLineH = std::max(0.04f, 2.0f * l.rowHalfH - 0.012f - lineGap);
        const float fit = std::min(1.0f, maxTwoLineH / (rawTitleH + rawArtistH));
        l.rowTitleH = rawTitleH * fit;
        l.rowArtistH = rawArtistH * fit;
        l.rowSingleTitleH = std::min(l.rowHalfH * 1.6f, std::max(bodyH, 1.05f * bodyH));
        l.rowTitleOffY = 0.5f * (l.rowArtistH + lineGap);
        l.rowArtistOffY = -0.5f * (l.rowTitleH + lineGap);

        l.rowDurH = std::min(l.rowHalfH * 1.6f, std::max(2.0f * uitok::kTextSecondary * s, 0.85f * bodyH));
        l.rowNumH = std::min(l.rowHalfH * 1.5f, std::max(2.0f * uitok::kTextCaption * s, 0.75f * bodyH));
        l.rowIconHalf = std::clamp(0.36f * l.rowTitleH, 0.022f, std::min(0.044f, l.rowHalfH * 0.65f));
        l.rowNumMaxW = std::clamp(1.75f * l.rowNumH, 0.08f, 0.17f);
        const float leadSpan = std::max(2.0f * l.rowIconHalf, l.rowNumMaxW);
        l.rowNumOffX = 0.020f + 0.5f * leadSpan;
        l.rowTextLeftOff = l.rowNumOffX + 0.5f * leadSpan + 0.022f;
        l.rowMaxDurW = std::clamp(4.4f * l.rowDurH, 0.24f, 0.44f);

        l.headerTitleH = bodyH;
        l.headerInfoH = std::max(2.0f * uitok::kTextSecondary * s, 0.85f * bodyH);
        l.headerTitleMaxW = std::clamp(l.headerTitleH * 5.0f, 0.42f, 0.62f);
        l.headerInfoMaxW = std::max(0.45f, 2.0f * l.panelHw - 0.12f - l.headerTitleMaxW - 0.05f);

        float titleH = std::max(0.088f * s, 1.20f * bodyH);
        float artistH = std::max(0.074f * s, 1.05f * bodyH);
        float albumH = std::max(0.062f * s, 1.00f * bodyH);
        float gap = std::clamp(0.036f * (bodyH / 0.060f), 0.018f, 0.042f);
        if (titleH + artistH + albumH + 2.0f * gap > kLeftAvailH) {
            gap = std::max(0.018f, 0.5f * (kLeftAvailH - (titleH + artistH + albumH)));
        }
        const float totalH = titleH + artistH + albumH + 2.0f * gap;
        if (totalH > kLeftAvailH) {
            const float lf = kLeftAvailH / totalH;
            titleH *= lf;
            artistH *= lf;
            albumH *= lf;
            gap *= lf;
        }
        l.infoTitleH = titleH;
        l.infoArtistH = artistH;
        l.infoAlbumH = albumH;
        const float padTop = std::min(0.020f, 0.5f * std::max(0.0f, kLeftAvailH - (titleH + artistH + albumH + 2.0f * gap)));
        const float topY = kLeftTop - padTop;
        l.infoTitleY = topY - 0.5f * titleH;
        l.infoArtistY = l.infoTitleY - 0.5f * titleH - gap - 0.5f * artistH;
        l.infoAlbumY = l.infoArtistY - 0.5f * artistH - gap - 0.5f * albumH;
        // MU1 stage 6: the format line under the album, in the space the stack leaves.
        const float desiredFormatH = std::max(0.052f * s, 0.85f * bodyH);
        const float stackBottom = l.infoAlbumY - 0.5f * albumH;
        const float room = stackBottom - kLeftBottom;
        if (room >= gap + 0.6f * desiredFormatH) {
            l.showFormat = true;
            l.infoFormatH = std::min(desiredFormatH, room - gap);
            l.infoFormatY = stackBottom - gap - 0.5f * l.infoFormatH;
        }
        // MU1 stage 6 (decision 4): the Queue / Lyrics tabs in the panel header.
        placeTabs();
    } else if (l.mode == MusicViewMode::CompactQueue) {
        l.showQueuePanel = true;
        l.showAlbum = false;
        l.showRowArtist = false;
        l.showRowNumber = true;
        l.showRowDuration = true;
        l.infoCentered = true;
        l.allowTitleWrap = false;

        l.headerY = headerYFor(bodyH);
        l.rowsTop = rowsTopFor(bodyH);
        const float avail = rowsAvailFor(bodyH);
        const float minRow = minCompactRowFor(bodyH);
        applyRowCount(kMusicMinCompactRows, kMusicMaxCompactRows, minRow, avail);

        l.rowH = avail / static_cast<float>(l.visibleRows);
        const float rowGap = std::clamp(0.08f * l.rowH, 0.014f, 0.028f);
        l.rowHalfH = 0.5f * (l.rowH - rowGap);

        l.rowSingleTitleH = std::min(l.rowHalfH * 1.65f, bodyH);
        l.rowTitleH = l.rowSingleTitleH;
        l.rowArtistH = 0.0f;
        l.rowTitleOffY = 0.0f;
        l.rowArtistOffY = 0.0f;

        l.rowDurH = std::min(l.rowHalfH * 1.55f, std::max(2.0f * uitok::kTextSecondary * s, 0.82f * bodyH));
        l.rowNumH = std::min(l.rowHalfH * 1.45f, std::max(2.0f * uitok::kTextCaption * s, 0.72f * bodyH));
        l.rowIconHalf = std::clamp(0.35f * bodyH, 0.024f, std::min(0.048f, l.rowHalfH * 0.65f));
        l.rowNumMaxW = std::clamp(1.70f * l.rowNumH, 0.09f, 0.19f);
        const float leadSpan = std::max(2.0f * l.rowIconHalf, l.rowNumMaxW);
        l.rowNumOffX = 0.020f + 0.5f * leadSpan;
        l.rowTextLeftOff = l.rowNumOffX + 0.5f * leadSpan + 0.022f;
        l.rowMaxDurW = std::clamp(4.2f * l.rowDurH, 0.26f, 0.46f);
        const float rowInnerW = 2.0f * (l.panelHw - 0.04f);
        if (rowInnerW - l.rowTextLeftOff - l.rowMaxDurW - 0.08f < 0.72f) {
            l.showRowDuration = false;
        }

        l.headerTitleH = bodyH;
        l.headerInfoH = std::max(2.0f * uitok::kTextSecondary * s, 0.82f * bodyH);
        l.headerTitleMaxW = std::clamp(l.headerTitleH * 4.5f, 0.42f, 0.72f);
        l.headerInfoMaxW = std::max(0.36f, 2.0f * l.panelHw - 0.12f - l.headerTitleMaxW - 0.05f);

        float titleH = std::max(0.088f * s, 1.18f * bodyH);
        float artistH = std::max(0.074f * s, 1.00f * bodyH);
        float gap = std::clamp(0.036f * (bodyH / 0.060f), 0.024f, 0.052f);
        if (titleH + artistH + gap > kLeftAvailH) {
            gap = std::max(0.020f, kLeftAvailH - (titleH + artistH));
        }
        const float totalH = titleH + artistH + gap;
        if (totalH > kLeftAvailH) {
            const float lf = kLeftAvailH / totalH;
            titleH *= lf;
            artistH *= lf;
            gap *= lf;
        }
        l.infoTitleH = titleH;
        l.infoArtistH = artistH;
        l.infoAlbumH = 0.0f;
        // MU1 stage 6: the format line joins the centred block when it fits.
        const float desiredFormatH = std::max(0.052f * s, 0.85f * bodyH);
        float formatH = 0.0f;
        if (titleH + artistH + 2.0f * gap + desiredFormatH <= kLeftAvailH) formatH = desiredFormatH;
        const float centerY = 0.5f * (kLeftTop + kLeftBottom);
        const float usedH = titleH + artistH + gap + (formatH > 0.0f ? gap + formatH : 0.0f);
        const float topY = centerY + 0.5f * usedH;
        l.infoTitleY = topY - 0.5f * titleH;
        l.infoArtistY = l.infoTitleY - 0.5f * titleH - gap - 0.5f * artistH;
        l.infoAlbumY = l.infoArtistY;
        if (formatH > 0.0f) {
            l.showFormat = true;
            l.infoFormatH = formatH;
            l.infoFormatY = l.infoArtistY - 0.5f * artistH - gap - 0.5f * formatH;
        }
        // MU1 stage 6 (decision 4): the Queue / Lyrics tabs in the panel header.
        placeTabs();
    } else {
        l.showQueuePanel = false;
        l.showAlbum = false;
        l.showRowArtist = false;
        l.showRowNumber = false;
        l.showRowDuration = false;
        l.infoCentered = false;
        l.visibleRows = 0;

        // Cover sits at x: -1.28..-0.32, y: -0.23..+0.73; place Title + Artist large on the right half.
        l.infoCx = -0.20f;
        l.infoMaxW = 1.70f;
        constexpr float kAreaTop = 0.80f;
        constexpr float kAreaBot = -0.80f;
        constexpr float kAreaAvail = kAreaTop - kAreaBot;  // 1.60

        float titleH = std::max(0.22f * s, 1.22f * bodyH);
        float artistH = std::max(0.18f * s, 1.00f * bodyH);
        float gap = std::clamp(0.32f * artistH, 0.045f, 0.14f);
        if (titleH + artistH + gap > kAreaAvail) {
            gap = std::max(0.04f, kAreaAvail - (titleH + artistH));
        }
        if (titleH + artistH + gap > kAreaAvail) {
            const float lf = kAreaAvail / (titleH + artistH + gap);
            titleH *= lf;
            artistH *= lf;
            gap *= lf;
        }
        l.infoTitleH = titleH;
        l.infoArtistH = artistH;
        l.infoAlbumH = 0.0f;

        const float blockH = titleH + artistH + gap;
        const float blockCy = std::clamp(0.18f, kAreaBot + 0.5f * blockH, kAreaTop - 0.5f * blockH);
        l.infoTitleY = blockCy + 0.5f * (artistH + gap);
        l.infoArtistY = blockCy - 0.5f * (titleH + gap);
        l.infoAlbumY = l.infoArtistY;
        l.infoSingleTitleY = std::clamp(0.22f, kAreaBot + 0.5f * titleH, kAreaTop - 0.5f * titleH);

        const float wrapGap = std::clamp(0.18f * titleH, 0.025f, 0.065f);
        const float wrapBlockH = 2.0f * titleH + wrapGap + gap + artistH;
        if (wrapBlockH <= kAreaAvail) {
            l.allowTitleWrap = true;
            const float wCy = std::clamp(0.18f, kAreaBot + 0.5f * wrapBlockH, kAreaTop - 0.5f * wrapBlockH);
            l.infoTitleLine1Y = wCy + 0.5f * wrapBlockH - 0.5f * titleH;
            l.infoTitleLine2Y = l.infoTitleLine1Y - titleH - wrapGap;
            l.infoArtistWrapY = wCy - 0.5f * wrapBlockH + 0.5f * artistH;

            const float singleBlockH = 2.0f * titleH + wrapGap;
            const float sCy = std::clamp(0.22f, kAreaBot + 0.5f * singleBlockH, kAreaTop - 0.5f * singleBlockH);
            l.infoSingleLine1Y = sCy + 0.5f * (titleH + wrapGap);
            l.infoSingleLine2Y = sCy - 0.5f * (titleH + wrapGap);
        } else {
            l.allowTitleWrap = false;
        }
        // MU1 stage 6: the format line under the artist, when the area leaves room.
        const float desiredFormatH = std::max(0.060f * s, 0.90f * bodyH);
        const float artistY = l.allowTitleWrap ? l.infoArtistWrapY : l.infoArtistY;
        const float artistBottom = artistY - 0.5f * l.infoArtistH;
        if (artistBottom - 0.03f - desiredFormatH >= kAreaBot) {
            l.showFormat = true;
            l.infoFormatH = desiredFormatH;
            l.infoFormatY = artistBottom - 0.03f - 0.5f * desiredFormatH;
        }
    }
    return l;
}

inline MusicViewLayout computeMusicViewLayout(float uiTextScale) {
    return computeMusicViewLayout(kMusicScreenModelH, 3.0f, uiTextScale, nullptr);
}

// The music screen's Minimize button (model units): a pill with the Minimize icon and its label in the
// free band above the cover (the cover spans y -0.23..0.73), left of the queue panel and of the big title
// of the cover-only layout. Shown while the music may go back to the side panel (App::canMinimizeMusic).
constexpr float kMusicMinimizeCx = -1.36f;
constexpr float kMusicMinimizeCy = 0.815f;
constexpr float kMusicMinimizeHw = 0.20f;
constexpr float kMusicMinimizeHh = 0.052f;
constexpr float kMusicMinimizeHitPad = 0.010f;
inline bool musicMinimizeButtonHit(float mx, float my) {
    return std::fabs(mx - kMusicMinimizeCx) <= kMusicMinimizeHw + kMusicMinimizeHitPad &&
           std::fabs(my - kMusicMinimizeCy) <= kMusicMinimizeHh + kMusicMinimizeHitPad;
}
static_assert(kMusicMinimizeCy - kMusicMinimizeHh - kMusicMinimizeHitPad > music::kCoverCy + music::kCoverHalf,
              "the music screen's Minimize button reaches the cover");
static_assert(kMusicMinimizeCy + kMusicMinimizeHh + kMusicMinimizeHitPad < 0.5f * kMusicScreenModelH &&
                  kMusicMinimizeCx - kMusicMinimizeHw - kMusicMinimizeHitPad > -0.5f * kMusicScreenModelW,
              "the music screen's Minimize button leaves the screen");
static_assert(kMusicMinimizeCx + kMusicMinimizeHw + kMusicMinimizeHitPad <
                  MusicViewLayout::kPanelCx - MusicViewLayout::kPanelHw,
              "the music screen's Minimize button reaches the queue panel");
static_assert(kMusicMinimizeCx + kMusicMinimizeHw + kMusicMinimizeHitPad < -0.20f - 0.5f * 1.70f,
              "the music screen's Minimize button reaches the cover-only title");

// Hit test in screen model coordinates (x -1.6..1.6, y -0.9..0.9) matching the layout drawn.
// `lyricsTab`: the panel shows the Lyrics tab (MU1 stage 6) — the queue rows and the save
// buttons belong to the Queue tab and are not hit then; the tabs stay active.
inline int hitTestMusicView(const MusicViewLayout& ml, float mx, float my, int first, int rowCount,
                            bool linked = false, bool lyricsTab = false) {
    if (!ml.showQueuePanel || ml.visibleRows <= 0) return kMusicHitNone;
    if (std::fabs(mx - ml.panelCx) > ml.panelHw || std::fabs(my - ml.panelCy) > ml.panelHh) {
        return kMusicHitNone;
    }
    if (ml.tabW > 0.0f && std::fabs(my - ml.tabY) <= ml.tabHalfH) {
        if (std::fabs(mx - ml.tabQueueCx) <= 0.5f * ml.tabW) return kMusicHitTabQueue;
        if (std::fabs(mx - ml.tabLyricsCx) <= 0.5f * ml.tabW) return kMusicHitTabLyrics;
    }
    if (lyricsTab) return kMusicHitList;
    if (std::fabs(my - ml.headerY) <= ml.saveHalfHeight()) {
        if (mx >= ml.saveNewLeft() && mx <= ml.saveRight()) return kMusicHitSaveNewPlaylist;
        if (linked && mx >= ml.saveLeft() && mx <= ml.saveLeft() + ml.saveWidth()) return kMusicHitSavePlaylist;
    }
    const int rows = std::min(ml.visibleRows, std::max(0, rowCount));
    for (int i = 0; i < rows; ++i) {
        float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
        if (!ml.rowRect(i, cx, cy, hw, hh) || std::fabs(mx - cx) > hw + 0.003f ||
            std::fabs(my - cy) > hh + 0.003f) continue;
        if (ml.mode == MusicViewMode::Full && mx >= cx + hw - kMusicRowEditReserve) {
            for (int a = 0; a < 3; ++a) if (std::fabs(mx - musicRowEditButtonX(cx, hw, a)) <= kMusicRowEditHalfW)
                return musicQueueEditHit(first + i, a);
        }
            return first + i;
    }
    return kMusicHitList;
}

// ---- The music side panel (docs/concepts/MUSIC_PANEL_CONCEPT.md stage S2) ----
// Background music's panel right of the dock, in its own UI layer: a header with three tabs (Now
// Playing, Queue, Lyrics) and Pin / Maximize / Close, then the tab's body. Sizes are panel-local metres
// (origin = the panel's centre, y up); the Queue / Lyrics body reuses the music screen's queue panel
// (MusicViewLayout, hitTestMusicView) in its model units, kMusicPanelUnit metres each.
enum class MusicPanelTab { Now = 0, Queue = 1, Lyrics = 2 };

constexpr int kMusicHitPanelTabNow = 100010;
constexpr int kMusicHitPanelTabQueue = kMusicHitTabQueue;    // (the screen's own tab ids)
constexpr int kMusicHitPanelTabLyrics = kMusicHitTabLyrics;
constexpr int kMusicHitPanelPin = 100011;
constexpr int kMusicHitPanelMaximize = 100012;
constexpr int kMusicHitPanelClose = 100013;
constexpr int kMusicHitPanelRepeat = 100014;
constexpr int kMusicHitPanelPrevious = 100015;
constexpr int kMusicHitPanelPlay = 100016;
constexpr int kMusicHitPanelNext = 100017;
constexpr int kMusicHitPanelShuffle = 100018;
constexpr int kMusicHitPanelProgress = 100019;
constexpr int kMusicHitPanelVolume = 100020;
constexpr int kMusicHitPanelMute = 100021;
constexpr int kMusicHitPanelBody = 100022;  // the panel's surface (catches the laser, does nothing)
inline bool musicPanelHitIsControl(int id) { return id >= kMusicHitPanelTabNow && id < kMusicHitPanelBody; }

constexpr float kMusicPanelUnit = 0.5f;          // metres per music-view model unit (Queue / Lyrics body)
constexpr float kMusicPanelHalfW = 0.32f;        // (gfx/dock_layout.hpp: kMusicPanelW / 2)
constexpr float kMusicPanelHalfH = 0.46f;        // (kMusicPanelH / 2)
constexpr float kMusicPanelScreenH = kMusicScreenModelH * kMusicPanelUnit;  // 0.90 m: "screen" height of the body

struct MusicPanelLayout {
    float hw = kMusicPanelHalfW;
    float hh = kMusicPanelHalfH;
    // Header: the three tabs (left to right: Now Playing, Queue, Lyrics) and Pin / Maximize / Close.
    float headerY = 0.410f;
    float tabHh = 0.028f;
    float tabHitPad = 0.006f;
    float tabL[3] = {-0.300f, -0.135f, -0.015f};
    float tabR[3] = {-0.135f, -0.015f, 0.105f};
    float tabGap = 0.004f;        // drawn inset on each side (the hit areas touch)
    float tabLabelH = 0.0f;       // line height of the tab labels (shrunk to fit by the renderer)
    float headerBtnX[3] = {0.145f, 0.209f, 0.273f};  // Pin, Maximize, Close
    float headerBtnR = 0.027f;
    float headerBtnHitR = 0.032f;
    // Now Playing: cover, then title / artist / album / format centred under it.
    float coverCy = 0.205f;
    float coverHalf = 0.150f;
    float infoW = 0.56f;
    float titleY = 0.0f, artistY = 0.0f, albumY = 0.0f, formatY = 0.0f;
    float titleH = 0.0f, artistH = 0.0f, albumH = 0.0f, formatH = 0.0f;  // 0 = the line is left out
    // Progress bar (draggable) and the times under it.
    float progressY = -0.150f;
    float progressHw = 0.270f;
    float progressHh = 0.005f;
    float progressHitHh = 0.025f;
    float timesY = -0.180f;
    float timesH = 0.0f;
    // Repeat, |<, Play, >|, Shuffle.
    float transportY = -0.262f;
    float transportX[5] = {-0.220f, -0.110f, 0.0f, 0.110f, 0.220f};
    float transportR = 0.036f;
    float transportHitR = 0.042f;
    float playR = 0.056f;
    float playHitR = 0.062f;
    // Volume: the speaker (mute) at the left end, then the bar.
    float volumeY = -0.385f;
    float volumeHw = 0.270f;
    float volumeHh = 0.030f;     // hit band half-height
    float volumeTrackHh = 0.005f;
    float muteW = 0.065f;
    float volumeBarL() const { return -volumeHw + muteW + 0.010f; }
    float volumeBarR() const { return volumeHw; }
    // Queue / Lyrics body in model units (x 0 at the panel centre): computeMusicPanelLayout.
    MusicViewLayout list;

    float tabCx(int i) const { return 0.5f * (tabL[i] + tabR[i]); }
    float tabHw(int i) const { return 0.5f * (tabR[i] - tabL[i]) - tabGap; }
    float coverBottom() const { return coverCy - coverHalf; }
};

// Why the side panel's Maximize could not put the music on a screen (App::restoreBackgroundMusic said
// no): the music stays in the panel, playing, and every open screen stays as it is.
inline std::string musicMaximizeRefusedText(bool opening, bool multiScreen, int screens) {
    if (opening) return "The track is still opening";
    if (!multiScreen) return "Close the video first to show the music on a screen";
    return "All " + std::to_string(screens) + " screens are in use: close one to show the music on a screen";
}

// Line height (metres) of the side panel's header tooltips ("Keep visible", "Show the music on a screen").
inline float musicPanelTipSize(float uiTextScale) {
    return uitok::kTextCaption * std::clamp(uiTextScale, 0.85f, 1.40f);
}

// Model units of the panel's queue body (x 0 = the panel's centre).
constexpr float kMusicPanelListCx = 0.0f;
constexpr float kMusicPanelListHw = 0.60f;
constexpr float kMusicPanelListCy = -0.07f;
constexpr float kMusicPanelListHh = 0.82f;
constexpr float kMusicPanelListHeaderY = 0.68f;
constexpr float kMusicPanelListRowsTop = 0.62f;

// The queue body: the music screen's row look (two-line rows while they fit, else one line) at the
// panel's size, body text at least kMusicMinBodyAngleDeg x Text Size from `distanceM`. Never CoverOnly
// (the Now Playing tab is the panel's "cover" view): at least kMusicMinCompactRows rows.
inline MusicViewLayout computeMusicPanelList(float distanceM, float uiTextScale,
                                             const MusicViewAdaptiveState* prev = nullptr) {
    MusicViewLayout l;
    const float tScale = std::clamp(uiTextScale, 0.85f, 1.75f);
    const float s = tScale / 1.20f;
    const float minBodyDeg = kMusicMinBodyAngleDeg * tScale;
    const float bodyH = std::max(2.0f * uitok::kTextBody * s,
                                 musicAngleDegToModelHeight(minBodyDeg, kMusicPanelScreenH, distanceM));
    l.minBodyAngleDeg = minBodyDeg;
    l.effectiveBodyH = bodyH;
    l.panelCx = kMusicPanelListCx;
    l.panelHw = kMusicPanelListHw;
    l.panelCy = kMusicPanelListCy;
    l.panelHh = kMusicPanelListHh;
    l.headerY = kMusicPanelListHeaderY;
    l.rowsTop = kMusicPanelListRowsTop;
    l.tabW = 0.0f;  // the panel header has the tabs
    l.showQueuePanel = true;
    l.showAlbum = false;
    l.infoCentered = true;
    l.showFormat = false;
    l.headerTitleH = std::min(bodyH, 0.085f);
    // The Save buttons' height follows headerInfoH (saveHalfHeight caps at 0.055): the header row fits
    // between the panel header (0.764) and the rows (0.62) at every Text Size.
    l.headerInfoH = std::min(std::max(2.0f * uitok::kTextSecondary * s, 0.82f * bodyH), 0.085f);
    l.headerTitleMaxW = 0.50f;
    l.headerInfoMaxW = 0.50f;
    const float avail = l.rowsTop - (l.panelCy - l.panelHh) - 0.04f;  // 1.47
    const float fullRow = bodyH + 0.75f * bodyH + std::max(0.008f, 0.13f * bodyH) + std::max(0.024f, 0.35f * bodyH);
    const float compactRow = std::max(0.150f, 2.05f * bodyH);
    auto fullRowsAt = [&](float b) {
        const float r = b + 0.75f * b + std::max(0.008f, 0.13f * b) + std::max(0.024f, 0.35f * b);
        return static_cast<int>(std::floor(avail / r));
    };
    const bool wasCompact = prev && prev->valid && prev->mode != MusicViewMode::Full;
    const bool full = fullRowsAt(wasCompact ? bodyH * (1.0f + kMusicLayoutHysteresis) : bodyH) >= kMusicMinFullRows;
    l.mode = full ? MusicViewMode::Full : MusicViewMode::CompactQueue;
    const float minRow = full ? fullRow : compactRow;
    const int maxRows = full ? kMusicMaxQueueRows : kMusicMaxCompactRows;
    const int minRows = full ? kMusicMinFullRows : kMusicMinCompactRows;
    l.visibleRows = std::clamp(static_cast<int>(std::floor(avail / minRow)), minRows, maxRows);
    if (prev && prev->valid && prev->mode == l.mode && prev->visibleRows > l.visibleRows) {
        // Growing back needs the hysteresis margin; shrinking happens at once.
    } else if (prev && prev->valid && prev->mode == l.mode && prev->visibleRows < l.visibleRows) {
        const int growFit = std::clamp(static_cast<int>(std::floor(avail / (minRow * (1.0f + kMusicLayoutHysteresis)))),
                                       minRows, maxRows);
        l.visibleRows = std::max(prev->visibleRows, growFit);
    }
    l.rowH = avail / static_cast<float>(l.visibleRows);
    if (full) {
        const float rowGap = std::clamp(0.08f * l.rowH, 0.012f, 0.024f);
        l.rowHalfH = 0.5f * (l.rowH - rowGap);
        const float lineGap = std::max(0.008f, 0.13f * bodyH);
        const float maxTwoLineH = std::max(0.04f, 2.0f * l.rowHalfH - 0.012f - lineGap);
        const float fit = std::min(1.0f, maxTwoLineH / (1.75f * bodyH));
        l.rowTitleH = bodyH * fit;
        l.rowArtistH = 0.75f * bodyH * fit;
        l.rowSingleTitleH = std::min(l.rowHalfH * 1.6f, bodyH);
        l.rowTitleOffY = 0.5f * (l.rowArtistH + lineGap);
        l.rowArtistOffY = -0.5f * (l.rowTitleH + lineGap);
        l.showRowArtist = true;
        l.rowDurH = std::min(l.rowHalfH * 1.6f, std::max(2.0f * uitok::kTextSecondary * s, 0.85f * bodyH));
        l.rowNumH = std::min(l.rowHalfH * 1.5f, std::max(2.0f * uitok::kTextCaption * s, 0.75f * bodyH));
        l.rowIconHalf = std::clamp(0.36f * l.rowTitleH, 0.022f, std::min(0.044f, l.rowHalfH * 0.65f));
        l.rowNumMaxW = std::clamp(1.75f * l.rowNumH, 0.08f, 0.17f);
        l.rowMaxDurW = std::clamp(4.4f * l.rowDurH, 0.24f, 0.36f);
    } else {
        const float rowGap = std::clamp(0.08f * l.rowH, 0.014f, 0.028f);
        l.rowHalfH = 0.5f * (l.rowH - rowGap);
        l.rowSingleTitleH = std::min(l.rowHalfH * 1.65f, bodyH);
        l.rowTitleH = l.rowSingleTitleH;
        l.rowArtistH = 0.0f;
        l.rowTitleOffY = 0.0f;
        l.rowArtistOffY = 0.0f;
        l.showRowArtist = false;
        l.rowDurH = std::min(l.rowHalfH * 1.55f, std::max(2.0f * uitok::kTextSecondary * s, 0.82f * bodyH));
        l.rowNumH = std::min(l.rowHalfH * 1.45f, std::max(2.0f * uitok::kTextCaption * s, 0.72f * bodyH));
        l.rowIconHalf = std::clamp(0.35f * bodyH, 0.024f, std::min(0.048f, l.rowHalfH * 0.65f));
        l.rowNumMaxW = std::clamp(1.70f * l.rowNumH, 0.09f, 0.19f);
        l.rowMaxDurW = std::clamp(4.2f * l.rowDurH, 0.26f, 0.36f);
    }
    l.showRowNumber = true;
    const float leadSpan = std::max(2.0f * l.rowIconHalf, l.rowNumMaxW);
    l.rowNumOffX = 0.020f + 0.5f * leadSpan;
    l.rowTextLeftOff = l.rowNumOffX + 0.5f * leadSpan + 0.022f;
    // The panel is narrow: the duration goes when it would leave the title less than 0.40 units.
    const float rowInnerW = 2.0f * (l.panelHw - 0.04f);
    l.showRowDuration = rowInnerW - l.rowTextLeftOff - l.rowMaxDurW - 0.075f >= 0.40f;
    return l;
}

// The whole panel at a Menu Distance and Text Size. `prev`: the queue body's last state (hysteresis).
inline MusicPanelLayout computeMusicPanelLayout(float distanceM, float uiTextScale,
                                                const MusicViewAdaptiveState* prev = nullptr) {
    MusicPanelLayout p;
    const float ts = std::clamp(uiTextScale, 0.85f, 1.75f);
    // (Capped at the 140 % size: the three tabs share 0.40 m beside Pin / Maximize / Close.)
    p.tabLabelH = uitok::kTextCaption * std::min(ts, 1.40f);
    // Now Playing: the text stack is fixed above the progress bar; the cover takes the room left
    // between it and the header (at most 0.30 m; it shrinks at large Text Sizes, never the text).
    p.titleH = uitok::kTextTitle * ts;
    p.artistH = uitok::kTextBody * ts;
    p.albumH = uitok::kTextSecondary * ts;
    p.formatH = uitok::kTextCaption * ts;
    p.timesH = uitok::kTextCaption * ts;
    const float gap = 0.006f * ts;
    const float coverTop = p.headerY - p.tabHh - 0.022f;               // 0.360
    const float textBottom = p.progressY + p.progressHitHh + 0.008f;  // -0.117
    constexpr float kCoverMin = 0.090f;                                  // half-size
    auto stackH = [&]() {
        float h = p.titleH + p.artistH;
        int lines = 2;
        if (p.albumH > 0.0f) { h += p.albumH; ++lines; }
        if (p.formatH > 0.0f) { h += p.formatH; ++lines; }
        return h + gap * static_cast<float>(lines - 1);
    };
    // Lines leave in this order when even the smallest cover would not fit: format, then album.
    if (coverTop - (textBottom + stackH() + 0.012f) < 2.0f * kCoverMin) p.formatH = 0.0f;
    if (coverTop - (textBottom + stackH() + 0.012f) < 2.0f * kCoverMin) p.albumH = 0.0f;
    const float textTopMax = coverTop - 2.0f * kCoverMin - 0.012f;
    const float coverRoom = coverTop - (textBottom + stackH()) - 0.012f;
    p.coverHalf = std::clamp(0.5f * coverRoom, kCoverMin, 0.150f);
    p.coverCy = coverTop - p.coverHalf;
    float y = std::min(p.coverBottom() - 0.012f, textTopMax);
    y = std::max(y, textBottom + stackH());  // (never into the progress bar)
    p.titleY = y - 0.5f * p.titleH;
    y -= p.titleH + gap;
    p.artistY = y - 0.5f * p.artistH;
    y -= p.artistH + gap;
    if (p.albumH > 0.0f) {
        p.albumY = y - 0.5f * p.albumH;
        y -= p.albumH + gap;
    }
    if (p.formatH > 0.0f) p.formatY = y - 0.5f * p.formatH;
    p.list = computeMusicPanelList(distanceM, ts, prev);
    return p;
}

// What the laser at panel-local (px, py) metres is on. Queue / Lyrics hit the queue body in model units
// (hitTestMusicView); `first` / `rowCount`: the rows sent; `linked`: the queue is a saved playlist.
// Returns kMusicHitNone outside the panel, kMusicHitPanelBody on its bare surface.
inline int hitTestMusicPanel(const MusicPanelLayout& p, MusicPanelTab tab, float px, float py, int first,
                             int rowCount, bool linked) {
    if (std::fabs(px) > p.hw || std::fabs(py) > p.hh) return kMusicHitNone;
    // Header: tabs (their hit areas touch), then the round buttons.
    if (std::fabs(py - p.headerY) <= p.tabHh + p.tabHitPad) {
        const int ids[3] = {kMusicHitPanelTabNow, kMusicHitPanelTabQueue, kMusicHitPanelTabLyrics};
        for (int i = 0; i < 3; ++i) {
            if (px >= p.tabL[i] && px <= p.tabR[i]) return ids[i];
        }
    }
    {
        const int ids[3] = {kMusicHitPanelPin, kMusicHitPanelMaximize, kMusicHitPanelClose};
        for (int i = 0; i < 3; ++i) {
            if (std::fabs(px - p.headerBtnX[i]) <= p.headerBtnHitR && std::fabs(py - p.headerY) <= p.headerBtnHitR) {
                return ids[i];
            }
        }
    }
    if (tab != MusicPanelTab::Now) {
        const int id = hitTestMusicView(p.list, px / kMusicPanelUnit, py / kMusicPanelUnit, first, rowCount, linked,
                                        tab == MusicPanelTab::Lyrics);
        return id == kMusicHitNone ? kMusicHitPanelBody : id;
    }
    {
        const int ids[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                            kMusicHitPanelShuffle};
        for (int i = 0; i < 5; ++i) {
            const float r = i == 2 ? p.playHitR : p.transportHitR;
            if (std::fabs(px - p.transportX[i]) <= r && std::fabs(py - p.transportY) <= r) return ids[i];
        }
    }
    if (std::fabs(py - p.progressY) <= p.progressHitHh && std::fabs(px) <= p.progressHw + 0.010f) {
        return kMusicHitPanelProgress;
    }
    if (std::fabs(py - p.volumeY) <= p.volumeHh) {
        if (px >= -p.volumeHw - 0.010f && px < p.volumeBarL() - 0.005f) return kMusicHitPanelMute;
        if (px >= p.volumeBarL() - 0.005f && px <= p.volumeBarR() + 0.010f) return kMusicHitPanelVolume;
    }
    return kMusicHitPanelBody;
}

// 0..1 along the progress bar / the volume bar at panel-local x.
inline float musicPanelProgressAt(const MusicPanelLayout& p, float px) {
    return std::clamp((px + p.progressHw) / (2.0f * p.progressHw), 0.0f, 1.0f);
}
inline float musicPanelVolumeAt(const MusicPanelLayout& p, float px) {
    return std::clamp((px - p.volumeBarL()) / (p.volumeBarR() - p.volumeBarL()), 0.0f, 1.0f);
}

inline int clampMusicQueueScroll(int first, int count, int visibleRows) {
    if (count <= 0) return 0;
    if (visibleRows <= 0) return std::clamp(first, 0, count - 1);
    return std::clamp(first, 0, std::max(0, count - visibleRows));
}

inline int followMusicQueueTrack(int first, int current, int count, int visibleRows) {
    if (count <= 0 || current < 0) return 0;
    if (visibleRows <= 0) return clampMusicQueueScroll(first, count, 0);
    if (current < first || current >= first + visibleRows) {
        first = std::max(0, current - std::min(2, visibleRows / 2));
    }
    return clampMusicQueueScroll(first, count, visibleRows);
}

// MU1 stage 6: the synced-lyrics window sent to the renderer. `scroll` is the manual offset in
// lines from the sounding line (stick up = earlier lines, as in the queue and the plain tab);
// the line held at the panel centre is `focus` (the sounding line plus the offset, clamped to
// the song), and the window is built around it — so a scroll can never move the sent rows out
// of the panel, and the start / end of a long song are reachable. Pure: tested headless.
inline void syncedLyricWindow(int total, int active, int scroll, int& first, int& last, int& focus) {
    if (total <= 0) {
        first = last = focus = 0;
        return;
    }
    focus = std::clamp((active >= 0 ? active : 0) + scroll, 0, total - 1);
    first = std::clamp(focus - 12, 0, total - 1);
    last = std::min(total, first + 40);
}

// MU1 stage 6: the synced-lyrics scroll offset after `steps` stick steps (positive = stick up =
// earlier lines), clamped to the offsets that still move the focused line (focus = active +
// scroll stays in 0..total-1), so the offset cannot build up past the first / last line and
// leave a dead zone on the stick. Pure: tested headless.
inline int syncedLyricScrollAfter(int total, int active, int scroll, int steps) {
    if (total <= 0) return 0;
    const int a = std::clamp(active, 0, total - 1);
    return std::clamp(scroll - steps, -a, total - 1 - a);
}

struct MusicQueueScrollState {
    int first = 0;
    int lastVisibleRows = -1;     // -1 = no valid adaptive layout observed yet
    bool revealPending = false;   // reveal active track once layout is valid with visibleRows > 0
};

inline int syncMusicQueueScroll(MusicQueueScrollState& s, int current, int count,
                                int visibleRows, bool layoutValid) {
    if (count <= 0) {
        s.first = 0;
        s.lastVisibleRows = layoutValid ? visibleRows : -1;
        s.revealPending = false;
        return 0;
    }
    if (!layoutValid) {
        if (s.revealPending && current >= 0) {
            // Best-effort initial window until the first rendered frame reports real visibleRows;
            // keep revealPending set so the first valid layout refines it.
            s.first = followMusicQueueTrack(s.first, current, count, kMusicMaxQueueRows);
        } else {
            s.first = clampMusicQueueScroll(s.first, count, kMusicMaxQueueRows);
        }
        s.lastVisibleRows = -1;
        return s.first;
    }

    const int prevRows = s.lastVisibleRows;
    const bool wasVisible = (prevRows > 0 && current >= 0 &&
                             current >= s.first && current < s.first + prevRows);

    if (visibleRows <= 0) {
        // CoverOnly: queue is hidden. Keep revealPending set across track changes while hidden,
        // and arm it if the active track was visible before hiding so returning rows reveal it.
        if (wasVisible) s.revealPending = true;
        s.first = clampMusicQueueScroll(s.first, count, 0);
        s.lastVisibleRows = 0;
        return s.first;
    }

    const bool shrunkOffscreen = (prevRows > visibleRows && wasVisible &&
                                  (current < s.first || current >= s.first + visibleRows));
    if (s.revealPending || shrunkOffscreen) {
        s.first = followMusicQueueTrack(s.first, current, count, visibleRows);
        s.revealPending = false;
    } else {
        s.first = clampMusicQueueScroll(s.first, count, visibleRows);
    }
    s.lastVisibleRows = visibleRows;
    return s.first;
}

}  // namespace pixelvr
