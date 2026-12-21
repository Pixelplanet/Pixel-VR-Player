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
// The title an online lyrics lookup (LRCLIB) may send for a track: its title tag, else the title a playlist
// gives it (#EXTINF); never the file name, which MusicQueue::Track::title falls back to (a file name is not
// a title and can carry personal data). Empty: no lookup for the track. Pure.
inline std::string musicOnlineLyricsTitle(const std::string& tagTitle, const std::string& playlistTitle) {
    auto blank = [](const std::string& v) {
        for (char c : v) {
            if (static_cast<unsigned char>(c) > ' ') return false;
        }
        return true;
    };
    if (!blank(tagTitle)) return tagTitle;
    if (!blank(playlistTitle)) return playlistTitle;
    return {};
}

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
    // Moves the row at `from` so it ends up at `to` (drag and drop); false when either is out of range or
    // they are equal. Keeps the current track and, with Shuffle on, the shuffled play order.
    bool moveTrackTo(int from, int to);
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
// A music screen's "Minimize" pill (back to the side panel): the top bar's right end (R5).
constexpr int kMusicHitMinimize = 100005;
// R4 / R5 (docs/concepts/MUSIC_PLAYER_REDESIGN.md): the maximized screen's "Up next" card (opens the Queue
// tab), the lyrics' "Current line" pill (back to the sounding line), the panel's lyric footer seek bar, and a
// Queue / Lyrics segment that cannot open (the screen is too small or far: the Now Playing view is forced).
constexpr int kMusicHitUpNext = 100007;
constexpr int kMusicHitLyricsFollow = 100008;
constexpr int kMusicHitLyricsSeek = 100009;
constexpr int kMusicHitTabUnavailable = 100023;
// Online lyrics (LRCLIB, owner request 2026-12-21): an empty Lyrics tab's "Search online" button.
constexpr int kMusicHitLyricsOnline = 100024;
// The side panel's tabs and controls; a maximized screen's Now Playing view uses the same transport / timeline ids.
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
constexpr int kMusicHitEditBase = 200000;  // 3 ids per absolute queue row: move up, move down, remove
inline int musicQueueEditHit(int row, int action) { return kMusicHitEditBase + row * 3 + action; }
// The queue list's "Played" bar (fold / unfold) and each row's grip (trigger down there lifts the row
// for a drag); grips sit above every edit id.
constexpr int kMusicHitPlayedBar = 100006;
constexpr int kMusicHitGripBase = 1000000;
inline int musicQueueGripHit(int row) { return kMusicHitGripBase + row; }
inline bool decodeMusicQueueGripHit(int hit, int& row) {
    if (hit < kMusicHitGripBase) return false;
    row = hit - kMusicHitGripBase;
    return true;
}
// Row edit buttons (Full layout): up, down, remove at the row's right end, shown on the row under the laser.
constexpr float kMusicRowEditHalfW = 0.046f;
constexpr float kMusicRowEditPitch = 0.100f;
constexpr float kMusicRowEditReserve = 3.0f * kMusicRowEditPitch + 0.030f;  // room the title gives up on that row
inline float musicRowEditButtonX(float rowCx, float rowHw, int action) {
    return rowCx + rowHw - 0.020f - kMusicRowEditHalfW - static_cast<float>(2 - action) * kMusicRowEditPitch;
}
inline bool decodeMusicQueueEditHit(int hit, int& row, int& action) {
    if (hit < kMusicHitEditBase || hit >= kMusicHitGripBase) return false;
    const int v = hit - kMusicHitEditBase;
    row = v / 3;
    action = v % 3;
    return true;
}

// ---- The queue list (docs/concepts/MUSIC_PLAYER_REDESIGN.md R2 / R3), one look for the side panel (metres)
// and the music screen (its model units). Items top to bottom: the "Played · N" bar (folded by default: owner
// 2026-12-21 decision 4; unfolded the played rows follow it, dimmed), the taller Now Playing row, the
// "Next up" header and the rows after the current one; with only the current track an "empty" block instead.
// Rows keep the queue's (edit) order; the scroll unit is one item. Pure: tested headless (music_test).
enum class MusicQueueItemKind { PlayedBar, PlayedRow, NowRow, NextHeader, Row, Empty };
struct MusicQueueItem {
    MusicQueueItemKind kind = MusicQueueItemKind::Empty;
    int index = -1;  // queue row (PlayedRow, NowRow, Row), else -1
};
struct MusicQueueState {
    int count = 0;
    int current = -1;
    bool playedFolded = true;
    int firstItem = 0;  // scroll: the item at the top of the view
};
inline bool musicQueueHasNow(const MusicQueueState& s) { return s.current >= 0 && s.current < s.count; }
inline bool musicQueueItemIsRow(MusicQueueItemKind k) {
    return k == MusicQueueItemKind::PlayedRow || k == MusicQueueItemKind::NowRow || k == MusicQueueItemKind::Row;
}
inline int musicQueueItemCount(const MusicQueueState& s) {
    if (s.count <= 0) return 0;
    if (!musicQueueHasNow(s)) return 1 + s.count;  // (no current track: "Next up" and every row)
    const int played = s.current;
    const int next = s.count - s.current - 1;
    return (played > 0 ? 1 + (s.playedFolded ? 0 : played) : 0) + 1 + (next > 0 ? 1 + next : 1);
}
// The Now Playing row's item, -1 without a current track.
inline int musicQueueNowItem(const MusicQueueState& s) {
    if (!musicQueueHasNow(s)) return -1;
    return s.current > 0 ? 1 + (s.playedFolded ? 0 : s.current) : 0;
}
inline MusicQueueItem musicQueueItemAt(const MusicQueueState& s, int item) {
    using K = MusicQueueItemKind;
    if (item < 0 || item >= musicQueueItemCount(s)) return {K::Empty, -1};
    if (!musicQueueHasNow(s)) return item == 0 ? MusicQueueItem{K::NextHeader, -1} : MusicQueueItem{K::Row, item - 1};
    const int nowItem = musicQueueNowItem(s);
    if (item < nowItem) return item == 0 ? MusicQueueItem{K::PlayedBar, -1} : MusicQueueItem{K::PlayedRow, item - 1};
    if (item == nowItem) return {K::NowRow, s.current};
    if (s.current == s.count - 1) return {K::Empty, -1};
    if (item == nowItem + 1) return {K::NextHeader, -1};
    return {K::Row, s.current + (item - nowItem - 1)};
}
// The scroll after the Played bar is folded / unfolded (`foldedNow`): the items on view stay where they were
// (the bar itself is item 0; a played row at the top when folding gives way to the bar).
inline int musicQueueFirstAfterFold(const MusicQueueState& before, bool foldedNow) {
    if (!musicQueueHasNow(before) || before.current <= 0 || before.playedFolded == foldedNow ||
        before.firstItem <= 0) {
        return std::max(0, before.firstItem);
    }
    if (!foldedNow) return before.firstItem + before.current;           // the played rows come in above
    if (before.firstItem <= before.current) return 0;                   // a played row was at the top
    return before.firstItem - before.current;
}

struct MusicQueueLayout {
    bool valid = false;
    bool compact = false;    // one-line rows (title only; the screen when it is small or far)
    float minTarget = 0.0f;  // the smallest target here (1.6 degrees), same units
    float left = 0.0f, right = 0.0f;        // the rows' x span
    float viewTop = 0.0f, viewBottom = 0.0f;  // the list viewport
    float itemGap = 0.0f;                   // left between drawn items (inside each item's height)
    float playedH = 0.0f, nowH = 0.0f, headerH = 0.0f, rowH = 0.0f, emptyH = 0.0f;
    // Row columns: the grip (drag handle) at the left edge, the cover, the text, the time / edit buttons.
    float gripL = 0.0f, gripR = 0.0f;
    float coverCx = 0.0f, coverHalf = 0.0f, nowCoverCx = 0.0f, nowCoverHalf = 0.0f;
    float textL = 0.0f, nowTextL = 0.0f, timeR = 0.0f;
    // Line heights.
    float titleH = 0.0f, artistH = 0.0f, captionH = 0.0f, nameH = 0.0f, infoH = 0.0f, labelH = 0.0f;
    // Up, down, remove on the row under the laser (squares of half size editHalf).
    float editHalf = 0.0f;
    float editX[3] = {0.0f, 0.0f, 0.0f};
    float scrollX = 0.0f, scrollHw = 0.0f;
    // The source line above the list: playlist icon, name, "9 tracks · 39 min" + Edited, the Shuffle chip.
    float sourceIconX = 0.0f, sourceIconHalf = 0.0f, sourceTextL = 0.0f, sourceNameY = 0.0f, sourceInfoY = 0.0f;
    float chipCx = 0.0f, chipY = 0.0f, chipHw = 0.0f, chipHh = 0.0f;
    // Footer: Save / Save as new... (or the drag hint).
    float footerDivY = 0.0f, footerY = 0.0f, footerHh = 0.0f;
    float saveL = 0.0f, saveR = 0.0f, saveNewL = 0.0f, saveNewR = 0.0f;
    // Drag and drop: the lifted row sits this much above the laser; within edgeScroll of the view's top /
    // bottom the list scrolls.
    float dragLift = 0.0f, edgeScroll = 0.0f;

    float itemH(MusicQueueItemKind k) const {
        switch (k) {
            case MusicQueueItemKind::PlayedBar: return playedH;
            case MusicQueueItemKind::NowRow: return nowH;
            case MusicQueueItemKind::NextHeader: return headerH;
            case MusicQueueItemKind::Empty: return emptyH;
            default: return rowH;
        }
    }
    float viewH() const { return viewTop - viewBottom; }
    float editLeft() const { return editX[0] - editHalf; }
};

struct MusicQueuePlaced {
    MusicQueueItemKind kind = MusicQueueItemKind::Empty;
    int index = -1;  // queue row, -1 for the bar / header / empty block
    int item = 0;
    float cy = 0.0f;
    float hh = 0.0f;  // drawn half height (the item gap left out)
};
// The items that fit wholly in the view from s.firstItem down.
inline std::vector<MusicQueuePlaced> placeMusicQueue(const MusicQueueLayout& L, const MusicQueueState& s) {
    std::vector<MusicQueuePlaced> out;
    if (!L.valid) return out;
    const int n = musicQueueItemCount(s);
    float y = L.viewTop;
    for (int i = std::max(0, s.firstItem); i < n; ++i) {
        const MusicQueueItem it = musicQueueItemAt(s, i);
        const float h = L.itemH(it.kind);
        if (y - h < L.viewBottom - 1e-4f) break;
        out.push_back({it.kind, it.index, i, y - 0.5f * h, 0.5f * (h - L.itemGap)});
        y -= h;
    }
    return out;
}
// The last useful scroll: the end of the list fills the view.
inline int musicQueueMaxFirstItem(const MusicQueueLayout& L, const MusicQueueState& s) {
    const int n = musicQueueItemCount(s);
    if (n <= 0 || !L.valid) return 0;
    float h = 0.0f;
    int first = n;
    for (int i = n - 1; i >= 0; --i) {
        h += L.itemH(musicQueueItemAt(s, i).kind);
        if (h > L.viewH() + 1e-4f) break;
        first = i;
    }
    return std::max(0, std::min(first, n - 1));
}
inline int clampMusicQueueFirstItem(const MusicQueueLayout& L, const MusicQueueState& s) {
    return std::clamp(s.firstItem, 0, musicQueueMaxFirstItem(L, s));
}
// The scroll that shows the Now Playing row (with the item above it: the Played bar or the row before).
inline int followMusicQueueNow(const MusicQueueLayout& L, MusicQueueState s) {
    s.firstItem = clampMusicQueueFirstItem(L, s);
    const int nowItem = musicQueueNowItem(s);
    if (nowItem < 0) return s.firstItem;
    for (const MusicQueuePlaced& p : placeMusicQueue(L, s)) {
        if (p.item == nowItem) return s.firstItem;
    }
    s.firstItem = std::max(0, nowItem - 1);
    return clampMusicQueueFirstItem(L, s);
}
// What the laser at (x, y) is on: a row (its queue index), its grip (musicQueueGripHit), one of its edit
// buttons (musicQueueEditHit), the Played bar, Save / Save as new (linked: the queue is a saved playlist,
// else only Save as new), or kMusicHitList anywhere else on the list.
inline int hitTestMusicQueue(const MusicQueueLayout& L, const MusicQueueState& s, float x, float y, bool linked) {
    if (!L.valid) return kMusicHitNone;
    if (std::fabs(y - L.footerY) <= L.footerHh) {
        if (x >= L.saveNewL && x <= L.saveNewR) return kMusicHitSaveNewPlaylist;
        if (linked && x >= L.saveL && x <= L.saveR) return kMusicHitSavePlaylist;
        return kMusicHitList;
    }
    if (x < L.left || x > L.right || y > L.viewTop || y < L.viewBottom) return kMusicHitList;
    for (const MusicQueuePlaced& p : placeMusicQueue(L, s)) {
        if (std::fabs(y - p.cy) > p.hh + 0.5f * L.itemGap) continue;
        if (p.kind == MusicQueueItemKind::PlayedBar) return kMusicHitPlayedBar;
        if (!musicQueueItemIsRow(p.kind)) return kMusicHitList;
        if (x <= L.gripR) return musicQueueGripHit(p.index);
        for (int a = 0; a < 3; ++a) {
            if (std::fabs(x - L.editX[a]) <= L.editHalf && std::fabs(y - p.cy) <= L.editHalf) {
                return musicQueueEditHit(p.index, a);
            }
        }
        return p.index;
    }
    return kMusicHitList;
}

// Drag and drop: the gap the dragged row would land in (before queue row `gap`, 0..count) for the laser
// at height y, and whether y is near the view's top (-1) / bottom (+1) edge (the list scrolls).
struct MusicQueueDrop {
    int gap = -1;
    int edge = 0;
};
inline MusicQueueDrop musicQueueDropAt(const MusicQueueLayout& L, const MusicQueueState& s, float y) {
    MusicQueueDrop d;
    if (!L.valid || s.count <= 0) return d;
    if (y > L.viewTop - L.edgeScroll) d.edge = -1;
    else if (y < L.viewBottom + L.edgeScroll) d.edge = 1;
    int lastRow = -1;
    for (const MusicQueuePlaced& p : placeMusicQueue(L, s)) {
        if (musicQueueItemIsRow(p.kind)) {
            if (y >= p.cy) {
                d.gap = p.index;
                return d;
            }
            lastRow = p.index;
        } else if (y >= p.cy - p.hh - 0.5f * L.itemGap) {
            switch (p.kind) {
                case MusicQueueItemKind::PlayedBar: d.gap = s.playedFolded ? s.current : 0; return d;
                case MusicQueueItemKind::NextHeader: d.gap = musicQueueHasNow(s) ? s.current + 1 : 0; return d;
                default: d.gap = s.count; return d;  // (the empty block after the last row)
            }
        }
    }
    d.gap = lastRow >= 0 ? lastRow + 1 : s.count;
    return d;
}
// The row's index after a drop into `gap` (MusicQueue::moveTrackTo's `to`); equal to `from`: no move.
inline int musicQueueDropTarget(int from, int gap, int count) {
    if (from < 0 || gap < 0 || count <= 0) return from;
    const int to = gap > from ? gap - 1 : gap;
    return std::clamp(to, 0, count - 1);
}

// The music screen's queue (its model units) inside the screen's queue panel (x panelCx +- panelHw, y up to
// `topY` under its Queue / Lyrics tabs, down to panelBottom). The spec's sizes at 120 % / 3 m (rows 0.128,
// edit buttons 0.10, grip 0.09), scaled up with the body text (bodyH) and so that every target stays at least
// `minTarget` (1.6 degrees on this screen from this distance). `compact`: one-line rows.
inline MusicQueueLayout computeMusicQueueScreenLayout(float panelCx, float panelHw, float topY, float panelBottom,
                                                      float bodyH, float minTarget, bool compact) {
    MusicQueueLayout L;
    L.valid = true;
    L.compact = compact;
    L.minTarget = minTarget;
    const float u = std::clamp(std::max(bodyH / 0.060f, minTarget / 0.084f), 0.75f, 2.5f);
    L.titleH = bodyH;
    L.artistH = 0.80f * bodyH;
    L.captionH = std::max(0.040f * u, 0.70f * bodyH);
    L.nameH = 1.10f * bodyH;
    L.infoH = 0.75f * bodyH;
    L.labelH = 0.95f * bodyH;
    L.left = panelCx - panelHw + 0.035f;
    L.right = panelCx + panelHw - 0.045f;
    L.scrollX = panelCx + panelHw - 0.022f;
    L.scrollHw = 0.005f;
    L.sourceIconHalf = 0.030f * u;
    L.sourceIconX = L.left + 0.035f * u;
    L.sourceTextL = L.left + 0.090f * u;
    L.sourceNameY = topY - 0.022f * u - 0.5f * L.nameH;
    L.sourceInfoY = L.sourceNameY - 0.5f * L.nameH - 0.008f * u - 0.5f * L.infoH;
    L.chipHh = std::max(0.034f * u, 0.5f * L.infoH + 0.012f * u);
    L.chipHw = 0.11f * u;
    L.chipCx = L.right - L.chipHw - 0.01f;
    L.chipY = 0.5f * (L.sourceNameY + L.sourceInfoY);
    L.viewTop = L.sourceInfoY - 0.5f * L.infoH - 0.022f * u;
    L.footerHh = std::max(0.055f * u, 0.5f * L.labelH + 0.022f * u);
    L.footerY = panelBottom + 0.030f + L.footerHh;
    L.footerDivY = L.footerY + L.footerHh + 0.020f * u;
    L.viewBottom = L.footerDivY + 0.012f * u;
    L.saveL = L.left;
    L.saveR = L.left + 0.38f * u;
    L.saveNewL = L.saveR + 0.03f * u;
    L.saveNewR = L.saveNewL + 0.50f * u;
    L.itemGap = 0.010f * u;
    L.playedH = std::max({0.090f * u, L.captionH + 0.045f * u, minTarget + L.itemGap});
    L.headerH = std::max(0.075f * u, L.captionH + 0.035f * u);
    if (compact) {
        L.rowH = std::max(0.100f * u, L.titleH + 0.035f * u);
        L.nowH = std::max(0.130f * u, L.captionH + L.titleH + 0.045f * u);
    } else {
        L.rowH = std::max(0.128f * u, L.titleH + L.artistH + 0.030f * u);
        L.nowH = std::max(0.190f * u, L.captionH + L.titleH + L.artistH + 0.050f * u);
    }
    L.emptyH = std::max(0.300f * u, L.titleH + 2.0f * L.captionH + 0.160f * u);
    L.gripL = L.left;
    L.gripR = L.left + 0.090f * u;
    L.coverHalf = std::clamp(0.5f * L.rowH - 0.012f * u, 0.035f * u, 0.0525f * u);
    L.coverCx = L.gripR + 0.012f * u + L.coverHalf;
    L.nowCoverHalf = std::clamp(0.5f * L.nowH - 0.020f * u, 0.050f * u, 0.075f * u);
    L.nowCoverCx = L.gripR + 0.012f * u + L.nowCoverHalf;
    L.textL = L.coverCx + L.coverHalf + 0.040f * u;
    L.nowTextL = L.nowCoverCx + L.nowCoverHalf + 0.040f * u;
    L.timeR = L.right - 0.030f * u;
    L.editHalf = std::min(0.050f * u, 0.5f * L.rowH - 0.004f * u);
    L.editX[2] = L.right - 0.030f * u - L.editHalf;
    L.editX[1] = L.editX[2] - 2.0f * L.editHalf - 0.040f * u;
    L.editX[0] = L.editX[1] - 2.0f * L.editHalf - 0.015f * u;
    L.dragLift = 0.030f * u;
    L.edgeScroll = 0.090f * u;
    return L;
}

// ---- Lyrics (R4), one look for the side panel (metres) and a maximized screen's card (model units): the
// track line with a Synced / Plain chip, the lines centred with the sounding one held at focusY (bigger,
// heading face, glow), the others fading by distance and at the area's top / bottom edge, a "Current line"
// pill while the user has scrolled away, and (panel only) a footer mini player: play / pause, a seek bar,
// the times. Pure: tested headless (music_test).
constexpr int kMusicLyricsEmptyHintLines = 3;  // the empty state's hint wraps to at most this many lines
struct MusicLyricsLayout {
    bool valid = false;
    float minTarget = 0.0f;
    float left = 0.0f, right = 0.0f, cx = 0.0f;
    float titleY = 0.0f, titleH = 0.0f, artistY = 0.0f, artistH = 0.0f;  // the track line
    float chipCx = 0.0f, chipY = 0.0f, chipHw = 0.0f, chipHh = 0.0f, chipLabelH = 0.0f;
    float bodyTop = 0.0f, bodyBottom = 0.0f;  // the stick scrolls the lyrics while the laser is in here
    float areaTop = 0.0f, areaBottom = 0.0f, fade = 0.0f;
    float lineH = 0.0f, curH = 0.0f, pitch = 0.0f, wrapPitch = 0.0f, focusY = 0.0f;
    float pillCx = 0.0f, pillY = 0.0f, pillHw = 0.0f, pillHh = 0.0f, pillLabelH = 0.0f;
    float emptyTitleH = 0.0f, emptyHintH = 0.0f;
    // An empty tab's "Search online" button (online lyrics): where the Current line pill sits (the two never
    // show together: the pill needs lyrics, the button their absence), a little wider for its label.
    float onlineCx = 0.0f, onlineY = 0.0f, onlineHw = 0.0f, onlineHh = 0.0f, onlineLabelH = 0.0f;
    // The empty state's block (icon, message, up to kMusicLyricsEmptyHintLines hint lines) is centred on
    // emptyMid: the area's middle, or above it when the button is shown (emptyMidOnline).
    float emptyMid = 0.0f, emptyMidOnline = 0.0f;
    bool footer = false;
    float footDivY = 0.0f, footY = 0.0f, playX = 0.0f, playR = 0.0f, playHitR = 0.0f;
    float barL = 0.0f, barR = 0.0f, barHh = 0.0f, barHitHh = 0.0f, knobR = 0.0f, timesR = 0.0f, timesH = 0.0f;
};


// The "Search online" button and the empty state's centre (shared by the panel and the screen layouts).
inline void placeMusicLyricsOnline(MusicLyricsLayout& L) {
    L.onlineLabelH = L.pillLabelH;
    L.onlineHh = L.pillHh;
    L.onlineHw = std::min(0.5f * (L.right - L.left), L.pillHw + 0.5f * 0.8f * L.onlineLabelH);
    L.onlineCx = L.pillCx;
    L.onlineY = L.pillY;
    L.emptyMid = 0.5f * (L.areaTop + L.areaBottom);
    // The block reaches 2.05 title heights above its centre (the icon's top) and 1.1 title heights plus
    // the hint lines below it; with the button it ends one gap above the button's top.
    const float below = 1.1f * L.emptyTitleH + (kMusicLyricsEmptyHintLines - 1) * 1.45f * L.emptyHintH +
                        0.6f * L.emptyHintH;
    const float floorY = L.onlineY + L.onlineHh + 0.35f * L.onlineHh;
    L.emptyMidOnline = std::max(L.emptyMid, floorY + below);
}

// The side panel's Lyrics tab (panel-local metres, under the header divider at `dividerY`).
inline MusicLyricsLayout computeMusicLyricsPanelLayout(float uiTextScale, float dividerY, float panelHh) {
    MusicLyricsLayout L;
    L.valid = true;
    const float ts = std::clamp(uiTextScale, 0.85f, 1.75f);
    L.minTarget = 0.053f;
    L.left = -0.290f;
    L.right = 0.290f;
    L.cx = 0.0f;
    L.titleH = uitok::kTextSecondary * ts;
    L.artistH = uitok::kTextCaption * ts;
    L.titleY = dividerY - 0.016f - 0.5f * L.titleH;
    L.artistY = L.titleY - 0.5f * L.titleH - 0.004f - 0.5f * L.artistH;
    L.chipLabelH = uitok::kTextCaption * ts;
    L.chipHh = std::max(0.018f, 0.5f * L.chipLabelH + 0.007f);
    L.chipHw = 0.5f * (0.036f + 2.9f * L.chipLabelH);
    L.chipCx = 0.300f - L.chipHw;
    L.chipY = 0.5f * (L.titleY + L.artistY);
    // Footer: play / pause, the seek bar, "1:48 / 4:12" right-aligned.
    L.footer = true;
    L.playR = 0.030f;
    L.playHitR = 0.032f;
    L.playX = -0.266f;
    L.footY = -panelHh + 0.020f + L.playHitR;
    L.footDivY = L.footY + L.playHitR + 0.012f;
    L.timesH = uitok::kTextCaption * ts;
    L.timesR = 0.296f;
    L.barL = L.playX + L.playHitR + 0.020f;
    L.barR = std::max(L.barL + 0.12f, L.timesR - 5.6f * L.timesH - 0.020f);
    L.barHh = 0.004f;
    L.barHitHh = 0.028f;
    L.knobR = 0.011f;
    // The lines.
    L.bodyTop = L.artistY - 0.5f * L.artistH - 0.004f;
    L.bodyBottom = L.footDivY;
    L.areaTop = L.artistY - 0.5f * L.artistH - 0.014f;
    L.areaBottom = L.footDivY + 0.010f;
    L.fade = 0.070f;
    L.lineH = uitok::kTextBody * ts;
    L.curH = 1.25f * L.lineH;
    L.pitch = (0.064f / 0.030f) * L.lineH;
    L.wrapPitch = (0.044f / 0.030f) * L.lineH;
    L.focusY = 0.5f * (L.areaTop + L.areaBottom);
    L.pillLabelH = uitok::kTextCaption * ts;
    L.pillHh = std::max(0.5f * L.minTarget + 0.001f, 0.5f * L.pillLabelH + 0.012f);
    L.pillHw = 0.5f * (0.050f + 6.2f * L.pillLabelH);
    L.pillCx = 0.0f;
    L.pillY = L.areaBottom + 0.008f + L.pillHh;
    L.emptyTitleH = uitok::kTextBody * ts;
    L.emptyHintH = uitok::kTextCaption * ts;
    placeMusicLyricsOnline(L);
    return L;
}

// A maximized screen's Lyrics card (its model units): the card's rect, body text bodyH, targets >= minTarget.
inline MusicLyricsLayout computeMusicLyricsScreenLayout(float cardL, float cardR, float cardTop, float cardBottom,
                                                        float bodyH, float minTarget) {
    MusicLyricsLayout L;
    L.valid = true;
    const float t = std::clamp(bodyH / 0.060f, 0.70f, 2.40f);
    const float g = std::clamp(std::max(t, minTarget / 0.084f), 0.85f, 2.40f);
    L.minTarget = minTarget;
    L.left = cardL + 0.070f;
    L.right = cardR - 0.070f;
    L.cx = 0.5f * (L.left + L.right);
    L.titleH = 1.10f * bodyH;
    L.artistH = 0.75f * bodyH;
    L.titleY = cardTop - 0.045f * g - 0.5f * L.titleH;
    L.artistY = L.titleY - 0.5f * L.titleH - 0.012f * t - 0.5f * L.artistH;
    L.chipLabelH = 0.70f * bodyH;
    L.chipHh = std::max(0.036f * g, 0.5f * L.chipLabelH + 0.014f * t);
    L.chipHw = 0.5f * (0.060f * t + 2.9f * L.chipLabelH);
    L.chipCx = L.right - L.chipHw;
    L.chipY = 0.5f * (L.titleY + L.artistY);
    L.bodyTop = L.artistY - 0.5f * L.artistH - 0.010f;
    L.bodyBottom = cardBottom + 0.010f;
    L.areaTop = L.artistY - 0.5f * L.artistH - 0.030f * t;
    L.areaBottom = cardBottom + 0.050f * g;
    L.fade = 0.090f * t;
    L.lineH = 1.05f * bodyH;
    L.curH = 1.35f * bodyH;
    L.pitch = 2.0f * L.lineH;
    L.wrapPitch = 1.35f * L.lineH;
    // Held a little above the middle: more of what comes next shows.
    L.focusY = 0.5f * (L.areaTop + L.areaBottom) + 0.12f * (L.areaTop - L.areaBottom);
    L.pillLabelH = 0.75f * bodyH;
    L.pillHh = std::max(0.5f * minTarget + 0.004f, 0.5f * L.pillLabelH + 0.022f * t);
    L.pillHw = 0.5f * (0.080f * t + 6.2f * L.pillLabelH);
    L.pillCx = L.cx;
    L.pillY = L.areaBottom + 0.010f + L.pillHh;
    L.emptyTitleH = bodyH;
    L.emptyHintH = 0.75f * bodyH;
    L.footer = false;
    placeMusicLyricsOnline(L);
    return L;
}

// What the laser at (x, y) is on in the lyrics: the footer's play / pause and seek bar (panel), the "Current
// line" pill (only while `followShown`), the empty tab's "Search online" button (only while `onlineShown`),
// kMusicHitList on the lyric body (the stick scrolls it), else none.
inline int hitTestMusicLyrics(const MusicLyricsLayout& L, float x, float y, bool followShown,
                              bool onlineShown = false) {
    if (!L.valid) return kMusicHitNone;
    if (L.footer) {
        if (std::fabs(x - L.playX) <= L.playHitR && std::fabs(y - L.footY) <= L.playHitR) return kMusicHitPanelPlay;
        if (std::fabs(y - L.footY) <= L.barHitHh && x >= L.barL - 0.010f && x <= L.barR + 0.010f) {
            return kMusicHitLyricsSeek;
        }
    }
    if (followShown && std::fabs(x - L.pillCx) <= L.pillHw && std::fabs(y - L.pillY) <= L.pillHh) {
        return kMusicHitLyricsFollow;
    }
    if (onlineShown && std::fabs(x - L.onlineCx) <= L.onlineHw && std::fabs(y - L.onlineY) <= L.onlineHh) {
        return kMusicHitLyricsOnline;
    }
    if (y <= L.bodyTop && y >= L.bodyBottom && x >= L.left - 0.040f && x <= L.right + 0.040f) return kMusicHitList;
    return kMusicHitNone;
}
inline float musicLyricsSeekAt(const MusicLyricsLayout& L, float x) {
    return L.barR > L.barL ? std::clamp((x - L.barL) / (L.barR - L.barL), 0.0f, 1.0f) : 0.0f;
}

// ---- The maximized music screen (R5; model units x -1.6..1.6, y -0.9..0.9) ----
// A top bar with the three tabs as one segmented well (left) and the labelled "Minimize" pill (right, only
// while the music may go back to the side panel: never for vault music). Now Playing is the focus view: the
// big cover left; right of it the track, its timeline, its own transport row (owner 2026-12-21 decision 3:
// Repeat, |<, Play / Pause, >|, Shuffle) and an "Up next" card. Queue and Lyrics put a smaller cover with the
// track and its timeline in a left column and the panel's queue / lyrics on a glass card at the right.
// Text grows with the body text (t = bodyH / 0.060, the size at Text Size 120 % from 3 m), targets with
// g = max(t, 1.6 degrees here / 0.084); what does not fit leaves (format chip, album, caption, Up next), then
// the text block shrinks.
struct MusicScreenLayout {
    bool valid = false;
    float t = 1.0f, g = 1.0f, minTarget = 0.0f, bodyH = 0.0f;
    // Top bar.
    float barY = 0.0f, barHh = 0.0f, tabLabelH = 0.0f;
    float tabL[3] = {0.0f, 0.0f, 0.0f}, tabR[3] = {0.0f, 0.0f, 0.0f};
    float minCx = 0.0f, minHw = 0.0f, minLabelH = 0.0f;
    // Timelines (both views): track half height, knob radius, hit band; the times under them.
    float tlHh = 0.0f, tlKnobR = 0.0f, tlHitHh = 0.0f, timesH = 0.0f;
    // Queue / Lyrics: the glass card, the cover column.
    float cardL = 0.0f, cardR = 0.0f, cardTop = 0.0f, cardBottom = 0.0f, cardRadius = 0.0f;
    float colCx = 0.0f, colW = 0.0f, colCoverCy = 0.0f, colCoverHalf = 0.0f;
    float colTitleY = 0.0f, colTitleH = 0.0f, colArtistY = 0.0f, colArtistH = 0.0f;
    float colAlbumY = 0.0f, colAlbumH = 0.0f, colChipY = 0.0f, colChipHh = 0.0f, colFormatH = 0.0f;  // 0: left out
    float colTlL = 0.0f, colTlR = 0.0f, colTlY = 0.0f, colTimesY = 0.0f;
    // Now Playing.
    float nowCoverCx = 0.0f, nowCoverCy = 0.0f, nowCoverHalf = 0.0f;
    float nowL = 0.0f, nowR = 0.0f;
    float nowCapY = 0.0f, nowCapH = 0.0f, nowTitleY = 0.0f, nowTitleH = 0.0f, nowArtistY = 0.0f, nowArtistH = 0.0f;
    float nowAlbumY = 0.0f, nowAlbumH = 0.0f, nowChipY = 0.0f, nowChipHh = 0.0f, nowFormatH = 0.0f;  // 0: left out
    float nowTlY = 0.0f, nowTimesY = 0.0f;
    float trY = 0.0f;
    float trX[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float trR[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float trHitR[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    bool upNext = false;
    float upL = 0.0f, upR = 0.0f, upTop = 0.0f, upBottom = 0.0f, upCoverCx = 0.0f, upCoverHalf = 0.0f, upTextL = 0.0f;
    float upCapH = 0.0f, upTitleH = 0.0f, upSubH = 0.0f;
    MusicQueueLayout queue;
    MusicLyricsLayout lyrics;

    float tabCx(int i) const { return 0.5f * (tabL[i] + tabR[i]); }
    float minL() const { return minCx - minHw; }
};

inline MusicScreenLayout computeMusicScreenLayout(float bodyH, float minTarget, bool compactQueue) {
    MusicScreenLayout S;
    S.valid = true;
    S.bodyH = bodyH;
    S.minTarget = minTarget;
    const float t = std::clamp(bodyH / 0.060f, 0.70f, 2.40f);
    const float g = std::clamp(std::max(t, minTarget / 0.084f), 0.85f, 2.40f);
    S.t = t;
    S.g = g;
    const float top = 0.5f * kMusicScreenModelH;
    // Top bar: the tab well from x -1.495, the Minimize pill ending at x 1.50.
    S.barHh = std::max(0.055f * g, 0.5f * minTarget + 0.004f);
    S.barY = top - 0.055f - S.barHh;
    S.tabLabelH = bodyH;
    S.minLabelH = bodyH;
    S.minHw = 0.5f * (0.080f * g + 1.2f * S.barHh + 4.4f * S.minLabelH);
    S.minCx = 1.50f - S.minHw;
    {
        const float base[3] = {0.40f, 0.30f, 0.29f};
        const float chars[3] = {5.6f, 2.9f, 3.0f};  // label widths in label heights (Now Playing, Queue, Lyrics)
        float w[3], sum = 0.0f;
        for (int i = 0; i < 3; ++i) {
            w[i] = std::max(base[i], chars[i] * S.tabLabelH + 0.10f * g);
            sum += w[i];
        }
        const float room = (S.minL() - 0.08f) - (-1.495f);
        const float k = sum > room ? room / sum : 1.0f;  // (the renderer shrinks the labels to fit)
        float x = -1.495f;
        for (int i = 0; i < 3; ++i) {
            S.tabL[i] = x;
            x += w[i] * k;
            S.tabR[i] = x;
        }
    }
    const float contentTop = S.barY - S.barHh - 0.035f * g;
    S.tlHh = 0.006f * g;
    S.tlKnobR = 0.022f * g;
    S.tlHitHh = std::max(0.050f * g, 0.5f * minTarget + 0.005f);
    S.timesH = 0.85f * bodyH;

    // Queue / Lyrics: the card and what is on it.
    S.cardL = -0.12f;
    S.cardR = 1.54f;
    S.cardTop = std::min(0.70f, contentTop);
    S.cardBottom = -0.86f;
    S.cardRadius = 0.050f;
    S.queue = computeMusicQueueScreenLayout(0.5f * (S.cardL + S.cardR), 0.5f * (S.cardR - S.cardL), S.cardTop - 0.02f,
                                            S.cardBottom, bodyH, minTarget, compactQueue);
    S.lyrics = computeMusicLyricsScreenLayout(S.cardL, S.cardR, S.cardTop, S.cardBottom, bodyH, minTarget);
    // The cover column: cover, title / artist / album / format centred under it, the timeline at the bottom.
    S.colCx = -0.80f;
    S.colW = 1.16f;
    S.colTlL = -1.38f;
    S.colTlR = -0.22f;
    S.colTimesY = -0.78f + 0.5f * S.timesH;
    S.colTlY = S.colTimesY + 0.5f * S.timesH + 0.035f * g;
    {
        const float limit = S.colTlY + S.tlHitHh + 0.020f * g;
        const float coverTop = std::min(0.62f, contentTop - 0.02f);
        float titleH = 0.090f * t, artistH = 0.064f * t, albumH = 0.050f * t, formatH = 0.042f * t;
        float gc = 0.035f * t, gl = 0.016f * t;
        constexpr float kCoverMin = 0.16f;
        auto chipHh = [&] { return formatH > 0.0f ? 0.5f * formatH + 0.012f * t : 0.0f; };
        auto stackH = [&] {
            float h = titleH + gl + artistH;
            if (albumH > 0.0f) h += gl + albumH;
            if (formatH > 0.0f) h += 1.5f * gl + 2.0f * chipHh();
            return h;
        };
        auto room = [&] { return coverTop - gc - limit - stackH(); };
        if (room() < 2.0f * kCoverMin) formatH = 0.0f;
        if (room() < 2.0f * kCoverMin) albumH = 0.0f;
        if (room() < 2.0f * kCoverMin) {
            const float k = std::max(0.25f, (coverTop - limit - 2.0f * kCoverMin) / (stackH() + gc));
            titleH *= k;
            artistH *= k;
            gc *= k;
            gl *= k;
        }
        S.colCoverHalf = std::clamp(0.5f * room(), 0.05f, 0.42f);
        S.colCoverCy = coverTop - S.colCoverHalf;
        float y = S.colCoverCy - S.colCoverHalf - gc;
        S.colTitleH = titleH;
        S.colTitleY = y - 0.5f * titleH;
        y -= titleH + gl;
        S.colArtistH = artistH;
        S.colArtistY = y - 0.5f * artistH;
        y -= artistH;
        S.colAlbumH = albumH;
        if (albumH > 0.0f) {
            y -= gl;
            S.colAlbumY = y - 0.5f * albumH;
            y -= albumH;
        }
        S.colFormatH = formatH;
        if (formatH > 0.0f) {
            y -= 1.5f * gl;
            S.colChipHh = chipHh();
            S.colChipY = y - S.colChipHh;
        }
    }

    // Now Playing: the big cover (its right edge at x -0.16) and the right column.
    {
        const float coverTop = std::min(0.62f, contentTop - 0.02f);
        S.nowCoverHalf = std::min(0.62f, 0.5f * (coverTop + 0.62f));
        S.nowCoverCy = coverTop - S.nowCoverHalf;
        S.nowCoverCx = -0.16f - S.nowCoverHalf;
    }
    S.nowL = 0.08f;
    S.nowR = 1.50f;
    const float nowCx = 0.5f * (S.nowL + S.nowR);
    bool wideRow = false;
    const float playR = std::max(0.085f * g, 0.5f * minTarget + 0.012f);
    const float btnR = std::max(0.060f * g, 0.5f * minTarget + 0.004f);
    const float smallR = std::max(0.054f * g, 0.5f * minTarget + 0.002f);
    for (int i = 0; i < 5; ++i) {
        S.trR[i] = i == 2 ? playR : (i == 1 || i == 3) ? btnR : smallR;
        S.trHitR[i] = S.trR[i] + 0.008f * g;
    }
    {
        // The row's room: from just left of the text column to the screen's edge. When the buttons at their
        // size would not fit (a small screen at a large Text Size), they shrink, never below the minimum target.
        float roomL = S.nowL - 0.02f, roomR = 1.58f;
        auto need = [&] {
            return 4.0f * (S.trHitR[2] + S.trHitR[1] + 0.015f * g) + S.trHitR[0] + S.trHitR[4];
        };
        for (int pass = 0; pass < 4 && need() > roomR - roomL; ++pass) {
            const float k = 0.98f * (roomR - roomL) / need();
            for (int i = 0; i < 5; ++i) {
                const float floorR = 0.5f * minTarget + (i == 2 ? 0.006f : 0.0f);
                S.trR[i] = std::max(floorR, S.trR[i] * k);
                S.trHitR[i] = std::max(S.trR[i] + 0.004f * g, 0.5f * minTarget);
            }
        }
        // Still too wide (a tiny far screen): the row spans the screen under the cover.
        if (need() > roomR - roomL) {
            wideRow = true;
            roomL = -1.55f;
            roomR = 1.55f;
        }
        const float spMin = S.trHitR[2] + S.trHitR[1] + (wideRow ? 0.0f : 0.015f * g);
        const float spMax = wideRow ? 0.25f * (roomR - roomL - 2.0f * S.trHitR[0]) : 0.5f * (0.5f * (S.nowR - S.nowL) - S.trHitR[0]);
        const float sp = std::max(spMin, std::min(0.24f * g, spMax));
        const float cx = wideRow ? 0.0f : std::clamp(nowCx, roomL + 2.0f * sp + S.trHitR[0], std::max(roomL + 2.0f * sp + S.trHitR[0],
                                                                                    roomR - 2.0f * sp - S.trHitR[4]));
        for (int i = 0; i < 5; ++i) S.trX[i] = cx + static_cast<float>(i - 2) * sp;
    }
    S.upCoverHalf = 0.12f * t;
    const float upH = std::max(2.0f * S.upCoverHalf + 0.080f * g, minTarget + 0.02f);
    const float yTop = std::min(0.53f, contentTop - 0.10f * g);
    float capH = 0.050f * t, titleH = 0.135f * t, artistH = 0.080f * t, albumH = 0.058f * t, formatH = 0.050f * t;
    float gCap = 0.045f * t, gTitle = 0.035f * t, gArtist = 0.025f * t, gAlbum = 0.035f * t;
    bool up = true;
    auto chipHh = [&] { return 0.5f * formatH + 0.018f * t; };
    auto stackH = [&] {
        float h = 0.0f;
        if (capH > 0.0f) h += capH + gCap;
        h += titleH + gTitle + artistH;
        if (albumH > 0.0f) h += gArtist + albumH;
        if (formatH > 0.0f) h += gAlbum + 2.0f * chipHh();
        return h;
    };
    auto limitY = [&] {
        const float base = up ? -0.80f + upH + 0.050f * g : -0.80f;
        const float trY = base + S.trHitR[2];
        const float timesY = trY + S.trHitR[2] + 0.020f * g + 0.5f * S.timesH;
        const float tlY = timesY + 0.5f * S.timesH + 0.035f * g;
        return tlY + S.tlHitHh + 0.030f * g;
    };
    auto fits = [&] { return yTop - stackH() >= limitY(); };
    if (!fits()) formatH = 0.0f;
    if (!fits()) albumH = 0.0f;
    if (!fits()) capH = 0.0f;
    if (!fits()) up = false;
    if (!fits()) {
        const float k = std::max(0.25f, (yTop - limitY()) / std::max(0.01f, stackH()));
        titleH *= k;
        artistH *= k;
        gTitle *= k;
    }
    S.upNext = up;
    S.upL = S.nowL;
    S.upR = S.nowR;
    S.upBottom = -0.80f;
    S.upTop = up ? S.upBottom + upH : S.upBottom;
    S.upCoverCx = S.upL + 0.040f * g + S.upCoverHalf;
    S.upTextL = S.upCoverCx + S.upCoverHalf + 0.050f * t;
    S.upCapH = 0.042f * t;
    S.upTitleH = 0.070f * t;
    S.upSubH = 0.055f * t;
    S.trY = (up ? S.upTop + 0.050f * g : -0.80f) + S.trHitR[2];
    S.nowTimesY = S.trY + S.trHitR[2] + 0.020f * g + 0.5f * S.timesH;
    S.nowTlY = S.nowTimesY + 0.5f * S.timesH + 0.035f * g;
    float y = yTop;
    S.nowCapH = capH;
    if (capH > 0.0f) {
        S.nowCapY = y - 0.5f * capH;
        y -= capH + gCap;
    }
    S.nowTitleH = titleH;
    S.nowTitleY = y - 0.5f * titleH;
    y -= titleH + gTitle;
    S.nowArtistH = artistH;
    S.nowArtistY = y - 0.5f * artistH;
    y -= artistH;
    S.nowAlbumH = albumH;
    if (albumH > 0.0f) {
        y -= gArtist;
        S.nowAlbumY = y - 0.5f * albumH;
        y -= albumH;
    }
    S.nowFormatH = formatH;
    if (formatH > 0.0f) {
        y -= gAlbum;
        S.nowChipHh = chipHh();
        S.nowChipY = y - S.nowChipHh;
    }
    if (wideRow) {
        // The cover keeps its top and ends above the row.
        const float coverTop = S.nowCoverCy + S.nowCoverHalf;
        const float bottom = S.trY + S.trHitR[2] + 0.03f * g;
        S.nowCoverHalf = std::max(0.05f, std::min(S.nowCoverHalf, 0.5f * (coverTop - bottom)));
        S.nowCoverCy = coverTop - S.nowCoverHalf;
        S.nowCoverCx = -0.16f - S.nowCoverHalf;
    }
    return S;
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
    // R2: the queue list drawn on the screen's card (Full: two-line rows, CompactQueue: one-line rows; invalid in
    // CoverOnly). The row grid above (visibleRows, rowRect), the info block and the header tabs (tabW ...) are
    // the stage-6 screen's; they only decide the adaptive mode now. What is drawn is `scr` (R5).
    MusicQueueLayout queue;
    MusicScreenLayout scr;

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
    // The smallest target on this screen from here (1.6 degrees, the VR minimum).
    const float minTarget = musicAngleDegToModelHeight(1.6f, hM, dM);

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
        l.scr = computeMusicScreenLayout(bodyH, minTarget, false);
        l.queue = l.scr.queue;  // (R5: on the screen's glass card)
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
        l.scr = computeMusicScreenLayout(bodyH, minTarget, true);
        l.queue = l.scr.queue;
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
        // R5: the screen shows the Now Playing view only (its Queue / Lyrics segments cannot open).
        l.scr = computeMusicScreenLayout(bodyH, minTarget, true);
    }
    return l;
}

inline MusicViewLayout computeMusicViewLayout(float uiTextScale) {
    return computeMusicViewLayout(kMusicScreenModelH, 3.0f, uiTextScale, nullptr);
}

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

// The tab a music screen shows: the chosen one, or Now Playing while the screen is too small / far for the
// queue (CoverOnly).
inline MusicPanelTab musicScreenShownTab(const MusicViewLayout& ml, MusicPanelTab tab) {
    return ml.mode == MusicViewMode::CoverOnly ? MusicPanelTab::Now : tab;
}

// R5: what the laser at (mx, my) (model units) is on on a maximized music screen showing `tab`: the top bar's
// tabs (kMusicHitPanelTabNow / kMusicHitTabQueue / kMusicHitTabLyrics; kMusicHitTabUnavailable for a segment
// that cannot open) and its Minimize pill (only when `canMinimize`); on Now Playing the transport
// (kMusicHitPanelRepeat .. kMusicHitPanelShuffle), the timeline (kMusicHitPanelProgress) and the Up next card
// (when `hasUpNext`: the card is drawn);
// on Queue / Lyrics the column's timeline and the card (the queue list, or the lyrics with the Current line
// pill while `lyricsFollow`). kMusicHitNone elsewhere.
inline int hitTestMusicScreen(const MusicViewLayout& ml, float mx, float my, const MusicQueueState& s, bool linked,
                              MusicPanelTab tab, bool canMinimize, bool lyricsFollow,
                              bool lyricsOnline = false, bool hasUpNext = true) {
    const MusicScreenLayout& S = ml.scr;
    if (!S.valid) return kMusicHitNone;
    if (std::fabs(my - S.barY) <= S.barHh) {
        const int ids[3] = {kMusicHitPanelTabNow, kMusicHitTabQueue, kMusicHitTabLyrics};
        for (int i = 0; i < 3; ++i) {
            if (mx >= S.tabL[i] && mx <= S.tabR[i]) {
                return (i > 0 && ml.mode == MusicViewMode::CoverOnly) ? kMusicHitTabUnavailable : ids[i];
            }
        }
        if (canMinimize && std::fabs(mx - S.minCx) <= S.minHw) return kMusicHitMinimize;
        return kMusicHitNone;
    }
    const MusicPanelTab shown = musicScreenShownTab(ml, tab);
    if (shown == MusicPanelTab::Now) {
        const int ids[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                            kMusicHitPanelShuffle};
        for (int i = 0; i < 5; ++i) {
            if (std::fabs(mx - S.trX[i]) <= S.trHitR[i] && std::fabs(my - S.trY) <= S.trHitR[i]) return ids[i];
        }
        if (std::fabs(my - S.nowTlY) <= S.tlHitHh && mx >= S.nowL - 0.02f && mx <= S.nowR + 0.02f) {
            return kMusicHitPanelProgress;
        }
        // (Only while the card is drawn: none on the last track with Repeat off.)
        if (S.upNext && hasUpNext && mx >= S.upL && mx <= S.upR && my >= S.upBottom && my <= S.upTop) return kMusicHitUpNext;
        return kMusicHitNone;
    }
    if (std::fabs(my - S.colTlY) <= S.tlHitHh && mx >= S.colTlL - 0.02f && mx <= S.colTlR + 0.02f) {
        return kMusicHitPanelProgress;
    }
    if (mx < S.cardL || mx > S.cardR || my > S.cardTop || my < S.cardBottom) return kMusicHitNone;
    const int id = shown == MusicPanelTab::Queue ? hitTestMusicQueue(S.queue, s, mx, my, linked)
                                                 : hitTestMusicLyrics(S.lyrics, mx, my, lyricsFollow, lyricsOnline);
    return id == kMusicHitNone ? kMusicHitList : id;
}
// 0..1 along the timeline a screen showing `tab` has, at model x.
inline float musicScreenProgressAt(const MusicViewLayout& ml, MusicPanelTab tab, float mx) {
    const MusicScreenLayout& S = ml.scr;
    const bool now = musicScreenShownTab(ml, tab) == MusicPanelTab::Now;
    const float l = now ? S.nowL : S.colTlL, r = now ? S.nowR : S.colTlR;
    return r > l ? std::clamp((mx - l) / (r - l), 0.0f, 1.0f) : 0.0f;
}

// ---- The music side panel (docs/concepts/MUSIC_PANEL_CONCEPT.md stage S2) ----
// Background music's panel right of the dock, in its own UI layer: a header with three tabs (Now
// Playing, Queue, Lyrics) and Pin / Maximize / Close, then the tab's body. Sizes are panel-local metres
// (origin = the panel's centre, y up); the Queue / Lyrics body reuses the music screen's queue panel
// (MusicViewLayout, hitTestMusicView) in its model units, kMusicPanelUnit metres each.

constexpr float kMusicPanelUnit = 0.5f;          // metres per music-view model unit (Queue / Lyrics body)
constexpr float kMusicPanelHalfW = 0.32f;        // (gfx/dock_layout.hpp: kMusicPanelW / 2)
constexpr float kMusicPanelHalfH = 0.46f;        // (kMusicPanelH / 2)
constexpr float kMusicPanelScreenH = kMusicScreenModelH * kMusicPanelUnit;  // 0.90 m: "screen" height of the body

struct MusicPanelLayout {
    float hw = kMusicPanelHalfW;
    float hh = kMusicPanelHalfH;
    // Header (R1 / R2): one segmented tab well (Now Playing, Queue, Lyrics; the hit areas touch, the
    // segments are drawn tabGap inset), then Keep visible (the pin) / Maximize / Close, a divider under it.
    float headerY = 0.400f;
    float tabHh = 0.034f;
    float tabHitPad = 0.004f;
    float tabWellL = -0.300f, tabWellR = 0.080f;
    // (The concept's split -0.296 / -0.134 / -0.027 / 0.076 left "Queue" / "Lyrics" too little room at
    // 140 % Text Size: the well is split in the old tabs' proportions instead.)
    float tabL[3] = {-0.296f, -0.143f, -0.0315f};
    float tabR[3] = {-0.143f, -0.0315f, 0.080f};
    float tabGap = 0.003f;
    float tabLabelH = 0.0f;  // line height of the tab labels (shrunk to fit by the renderer)
    float headerBtnX[3] = {0.122f, 0.196f, 0.270f};  // Keep visible, Maximize, Close
    float headerBtnR = 0.030f;
    float headerBtnHitR = 0.034f;
    float dividerY = 0.351f;
    // Now Playing (R1): the cover (with a glow in its colour), then title / artist / album and the format chip
    // centred under it.
    float coverCy = 0.180f;
    float coverHalf = 0.150f;
    float infoW = 0.56f;
    float titleY = 0.0f, artistY = 0.0f, albumY = 0.0f, formatY = 0.0f;
    float titleH = 0.0f, artistH = 0.0f, albumH = 0.0f, formatH = 0.0f;  // 0 = the line is left out
    float formatChipHh = 0.0f;
    // The timeline (draggable, its knob always shown) and the times under it.
    float progressY = -0.160f;
    float progressHw = 0.270f;
    float progressHh = 0.004f;
    float progressHitHh = 0.028f;
    float knobR = 0.011f;
    float timesY = -0.192f;
    float timesH = 0.0f;
    // Repeat, |<, Play (the accent hero), >|, Shuffle; a lit toggle has a dot under it.
    float transportY = -0.270f;
    float transportX[5] = {-0.220f, -0.112f, 0.0f, 0.112f, 0.220f};
    float transportR = 0.034f;  // Repeat / Shuffle
    float transportHitR = 0.038f;
    float skipR = 0.040f;  // |< / >| (ghost buttons)
    float skipHitR = 0.046f;
    float playR = 0.058f;
    float playHitR = 0.062f;
    float litDotY = -0.316f;
    float btnR(int i) const { return i == 2 ? playR : (i == 1 || i == 3) ? skipR : transportR; }
    float btnHitR(int i) const { return i == 2 ? playHitR : (i == 1 || i == 3) ? skipHitR : transportHitR; }
    // Volume: the speaker (mute) at the left, the bar, the percentage right-aligned at volumeHw.
    float volumeY = -0.385f;
    float volumeHw = 0.296f;
    float volumeHh = 0.028f;  // hit band half-height
    float volumeTrackHh = 0.004f;
    float muteW = 0.076f;     // the speaker's hit square: -volumeHw .. -volumeHw + muteW
    float volBarL = -0.215f, volBarR = 0.205f;
    float volPctH = 0.0f;
    float volumeBarL() const { return volBarL; }
    float volumeBarR() const { return volBarR; }
    // The stage-6 queue / lyrics body in model units (x 0 at the panel centre): only its adaptive state is
    // kept (computeMusicPanelList); the tabs draw `queue` and `lyrics`.
    MusicViewLayout list;
    // R2: the Queue tab's list in panel metres.
    MusicQueueLayout queue;
    // R4: the Lyrics tab in panel metres.
    MusicLyricsLayout lyrics;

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

// The side panel's queue (panel-local metres, origin = the panel's centre; 0.64 x 0.92 m): the spec's
// numbers at Text Size 100 %, text and rows growing with it (the viewport scrolls). Targets >= 5.3 cm
// (1.6 degrees at 1.9 m).
inline MusicQueueLayout computeMusicQueuePanelLayout(float uiTextScale) {
    MusicQueueLayout L;
    L.valid = true;
    const float ts = std::clamp(uiTextScale, 0.85f, 1.75f);
    L.minTarget = 0.053f;
    L.titleH = uitok::kTextBody * ts;
    L.artistH = uitok::kTextSecondary * ts;
    L.captionH = uitok::kTextCaption * ts;
    L.nameH = uitok::kTextBody * ts;
    L.infoH = uitok::kTextCaption * ts;
    L.labelH = uitok::kTextBody * ts;
    L.left = -0.304f;
    L.right = 0.304f;
    L.scrollX = 0.312f;
    L.scrollHw = 0.0025f;
    // The source line under the header (whose tab well ends at y 0.366, its divider at 0.351).
    L.sourceNameY = 0.333f - 0.5f * L.nameH;
    L.sourceInfoY = L.sourceNameY - 0.5f * L.nameH - 0.004f - 0.5f * L.infoH;
    L.sourceIconX = -0.285f;
    L.sourceIconHalf = 0.016f;
    L.sourceTextL = -0.258f;
    L.chipHh = std::max(0.018f, 0.5f * L.infoH + 0.008f);
    L.chipHw = 0.055f;
    L.chipCx = L.right - L.chipHw - 0.002f;
    L.chipY = 0.5f * (L.sourceNameY + L.sourceInfoY);
    L.viewTop = L.sourceInfoY - 0.5f * L.infoH - 0.012f;
    // Footer: Save / Save as new... at the panel's bottom.
    L.footerHh = std::max(0.030f, 0.5f * L.labelH + 0.012f);
    L.footerY = -kMusicPanelHalfH + 0.020f + L.footerHh;
    L.footerDivY = L.footerY + L.footerHh + 0.010f;
    L.viewBottom = L.footerDivY + 0.008f;
    L.saveL = -0.300f;
    L.saveR = -0.110f;
    L.saveNewL = -0.098f;
    L.saveNewR = 0.150f;
    L.itemGap = 0.006f;
    L.playedH = std::max({0.056f, L.captionH + 0.030f, L.minTarget + L.itemGap});
    L.nowH = std::max(0.112f, L.captionH + L.titleH + L.artistH + 0.026f);
    L.headerH = std::max(0.044f, L.captionH + 0.020f);
    L.rowH = std::max(0.077f, L.titleH + L.artistH + 0.022f);
    L.emptyH = std::max(0.200f, L.titleH + 2.0f * L.captionH + 0.110f);
    L.gripL = L.left;
    L.gripR = L.left + 0.054f;
    L.coverHalf = std::clamp(0.5f * L.rowH - 0.0085f, 0.030f, 0.042f);
    L.coverCx = L.gripR + 0.006f + L.coverHalf;
    L.nowCoverHalf = std::clamp(0.5f * L.nowH - 0.014f, 0.042f, 0.060f);
    L.nowCoverCx = L.gripR + 0.006f + L.nowCoverHalf;
    L.textL = L.coverCx + L.coverHalf + 0.014f;
    L.nowTextL = L.nowCoverCx + L.nowCoverHalf + 0.016f;
    L.timeR = 0.292f;
    L.editHalf = 0.028f;
    L.editX[0] = 0.140f;
    L.editX[1] = 0.204f;
    L.editX[2] = 0.268f;
    L.dragLift = 0.020f;
    L.edgeScroll = 0.060f;
    return L;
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
    // (Caption, capped at the 140 % size: the three segments share 0.38 m beside the header buttons; at
    // caption x 1.1 "Now Playing" had to shrink below 75 % at 140 % Text Size, ui_color_test.)
    p.tabLabelH = uitok::kTextCaption * std::min(ts, 1.40f);
    // Now Playing: the text stack is fixed above the timeline; the cover takes the room left between it
    // and the header (at most 0.30 m; it shrinks at large Text Sizes, never the text).
    p.titleH = uitok::kTextTitle * ts;
    p.artistH = uitok::kTextBody * ts;
    p.albumH = uitok::kTextSecondary * ts;
    p.formatH = uitok::kTextCaption * ts;
    p.formatChipHh = std::max(0.017f, 0.5f * p.formatH + 0.006f);
    p.timesH = uitok::kTextCaption * ts;
    p.timesY = p.progressY - 0.021f - 0.5f * p.timesH;
    p.volPctH = uitok::kTextCaption * ts;
    p.volBarR = p.volumeHw - 3.4f * p.volPctH - 0.016f;
    const float gap = 0.005f * ts;
    const float coverTop = p.dividerY - 0.021f;                       // 0.330
    const float textBottom = p.progressY + p.progressHitHh + 0.002f;  // -0.130
    constexpr float kCoverMin = 0.090f;                               // half-size
    auto stackH = [&]() {
        float h = p.titleH + p.artistH + gap;
        if (p.albumH > 0.0f) h += p.albumH + gap;
        if (p.formatH > 0.0f) h += 2.0f * p.formatChipHh + gap;
        return h;
    };
    // Lines leave in this order when even the smallest cover would not fit: format, then album.
    if (coverTop - (textBottom + stackH() + 0.020f) < 2.0f * kCoverMin) p.formatH = 0.0f;
    if (coverTop - (textBottom + stackH() + 0.020f) < 2.0f * kCoverMin) p.albumH = 0.0f;
    const float coverRoom = coverTop - (textBottom + stackH()) - 0.020f;
    p.coverHalf = std::clamp(0.5f * coverRoom, kCoverMin, 0.150f);
    p.coverCy = coverTop - p.coverHalf;
    float y = p.coverBottom() - 0.020f;
    y = std::max(y, textBottom + stackH());  // (never into the timeline)
    p.titleY = y - 0.5f * p.titleH;
    y -= p.titleH + gap;
    p.artistY = y - 0.5f * p.artistH;
    y -= p.artistH + gap;
    if (p.albumH > 0.0f) {
        p.albumY = y - 0.5f * p.albumH;
        y -= p.albumH + gap;
    }
    if (p.formatH > 0.0f) p.formatY = y - p.formatChipHh;
    p.list = computeMusicPanelList(distanceM, ts, prev);
    p.queue = computeMusicQueuePanelLayout(ts);
    p.lyrics = computeMusicLyricsPanelLayout(ts, p.dividerY, p.hh);
    return p;
}

// What the laser at panel-local (px, py) metres is on. Queue: the queue list (hitTestMusicQueue with the
// queue's state); Lyrics: the lyric body in model units; `linked`: the queue is a saved playlist.
// Returns kMusicHitNone outside the panel, kMusicHitPanelBody on its bare surface.
inline int hitTestMusicPanel(const MusicPanelLayout& p, MusicPanelTab tab, float px, float py,
                             const MusicQueueState& queue, bool linked, bool lyricsFollow = false,
                             bool lyricsOnline = false) {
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
    if (tab == MusicPanelTab::Queue) {
        // The list's own area (source line to footer, out to the scrollbar) is the list; the panel's rim
        // around it is the bare panel.
        const MusicQueueLayout& q = p.queue;
        if (px < q.left - 0.006f || px > q.scrollX + q.scrollHw + 0.006f || py < q.footerY - q.footerHh ||
            py > q.sourceNameY + 0.5f * q.nameH + 0.012f) {
            return kMusicHitPanelBody;
        }
        const int id = hitTestMusicQueue(q, queue, px, py, linked);
        return id == kMusicHitNone ? kMusicHitPanelBody : id;
    }
    if (tab == MusicPanelTab::Lyrics) {
        const int id = hitTestMusicLyrics(p.lyrics, px, py, lyricsFollow, lyricsOnline);
        return id == kMusicHitNone ? kMusicHitPanelBody : id;
    }
    {
        const int ids[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                            kMusicHitPanelShuffle};
        for (int i = 0; i < 5; ++i) {
            const float r = p.btnHitR(i);
            if (std::fabs(px - p.transportX[i]) <= r && std::fabs(py - p.transportY) <= r) return ids[i];
        }
    }
    if (std::fabs(py - p.progressY) <= p.progressHitHh && std::fabs(px) <= p.progressHw + 0.010f) {
        return kMusicHitPanelProgress;
    }
    if (std::fabs(py - p.volumeY) <= p.volumeHh) {
        if (px >= -p.volumeHw - 0.010f && px < -p.volumeHw + p.muteW) return kMusicHitPanelMute;
        if (px >= -p.volumeHw + p.muteW && px <= p.volumeBarR() + 0.010f) return kMusicHitPanelVolume;
    }
    return kMusicHitPanelBody;
}

// 0..1 along the timeline (on Lyrics: the footer's seek bar) / the volume bar at panel-local x.
inline float musicPanelProgressAt(const MusicPanelLayout& p, float px, bool lyricsBar = false) {
    if (lyricsBar) return musicLyricsSeekAt(p.lyrics, px);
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

// The App's scroll state each frame: revealPending (a track change) shows the Now Playing row once a
// valid layout is known; otherwise the scroll is only clamped. Without a layout (the queue not drawn yet,
// or hidden) the request is kept.
inline int syncMusicQueueItemScroll(MusicQueueScrollState& st, const MusicQueueLayout* L, MusicQueueState s) {
    if (s.count <= 0) {
        st.first = 0;
        st.revealPending = false;
        return 0;
    }
    if (!L || !L->valid) {
        st.first = std::clamp(st.first, 0, std::max(0, musicQueueItemCount(s) - 1));
        return st.first;
    }
    s.firstItem = st.first;
    if (st.revealPending) {
        st.first = followMusicQueueNow(*L, s);
        st.revealPending = false;
    } else {
        st.first = clampMusicQueueFirstItem(*L, s);
    }
    return st.first;
}

}  // namespace pixelvr
