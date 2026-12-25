#pragma once
// Music playlist of one screen: the audio files of the folder a track was
// opened from, in folder order, with shuffle / repeat and the next / previous
// logic. Tags (title, artist, duration) are read in the background.

#include "app/music_library_switch.hpp"
#include "app/playlist_store.hpp"
#include "gfx/ui_tokens.hpp"
#include "media/cover_art.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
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

// How an untagged track's file name reads as a title (MAXIMIZED_PLAYER_REWORK 5): an audio extension goes,
// underscores become spaces, runs of spaces collapse, the ends are trimmed. Nothing left: the
// name as it was. Pure.
inline std::string musicDisplayTitle(const std::string& name) {
    std::string s = name;
    const std::size_t dot = s.find_last_of('.');
    if (dot != std::string::npos && dot > 0 && s.size() - dot <= 6) {
        std::string ext = s.substr(dot + 1);
        for (char& c : ext) c = static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
        static const char* const kAudio[] = {"mp3", "flac", "m4a", "aac", "ogg", "oga", "opus", "wav", "wma",
                                             "aif", "aiff", "ape", "wv", "mka", "dsf", "dff", "alac", "mp2"};
        for (const char* a : kAudio) {
            if (ext == a) {
                s.resize(dot);
                break;
            }
        }
    }
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '_' || c == '\t') c = ' ';
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
        out.push_back(c);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? name : out;
}
// The title a queue track shows: its tag (or playlist) title as it is; the file name (MusicQueue::Track::title's
// fallback: the name without its extension) through musicDisplayTitle.
inline std::string musicTrackDisplayTitle(const std::string& title, const std::string& path) {
    const std::size_t slash = path.find_last_of('/');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    const std::size_t dot = name.find_last_of('.');
    const std::string stem = (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
    return (!title.empty() && (title == stem || title == name)) ? musicDisplayTitle(title) : title;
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
    ArrowTab,        // the strip's panel button (or its cover / title)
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
    bool shown = true;  // (the dock fading hides a panel that is out)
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
        case E::HubOpened: break;  // (it stands beside the hub, at once)
        case E::HubClosed: t.animate = state == S::Panel; break;  // (it slides out again beside the dock)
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

// The music screen's / side panel's hit ids (MusicQueueLayout, the maximized screen, the side panel).
constexpr int kMusicMaxQueueRows = 9;  // (the queue rows a view sends at most around its scroll)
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
// Lyrics tools (lyrics plan 2026-12-21): the round button left of the Synced chip opens a row with the timing
// nudge (-, the value: back to 0, +) and, for lyrics from LRCLIB, "Wrong lyrics": Try another / Remove.
constexpr int kMusicHitLyricsTools = 100040;
constexpr int kMusicHitLyricsNudgeMinus = 100041;
constexpr int kMusicHitLyricsNudgePlus = 100042;
constexpr int kMusicHitLyricsAnother = 100043;
constexpr int kMusicHitLyricsRemove = 100044;
constexpr int kMusicHitLyricsNudgeReset = 100045;
// What the tools show (hit tests and drawing agree on it): a bit mask.
constexpr int kLyricsToolsButton = 1;  // the round button (synced lyrics, or lyrics from LRCLIB)
constexpr int kLyricsToolsOpen = 2;    // the row is open
constexpr int kLyricsToolsNudge = 4;   // the nudge controls (synced lyrics)
constexpr int kLyricsToolsWrong = 8;   // Try another / Remove (lyrics from LRCLIB)
// The side panel's tabs and controls; a maximized screen's Now Playing view uses the same transport / timeline ids.
// (Library: the panel's only, a screen has the first three.)
enum class MusicPanelTab { Now = 0, Queue = 1, Lyrics = 2, Library = 3 };
constexpr int kMusicPanelTabs = 4;
// The tabs the panel has: Library, the last one, only with the music library.
inline int musicPanelTabCount() { return musicLibraryAvailable() ? kMusicPanelTabs : kMusicPanelTabs - 1; }
// The tab a screen shows for music that leaves the panel (Maximize).
inline int musicScreenTabFor(int panelTab) {
    return panelTab == static_cast<int>(MusicPanelTab::Library) ? static_cast<int>(MusicPanelTab::Queue)
                                                                : std::clamp(panelTab, 0, 2);
}
// Music the user opens starts on this tab, in the panel and on a screen (owner 2026-12-22: the lyrics left open
// for the last music were the first thing seen again). The tab then stays for that music: track changes,
// Minimize / Maximize and pushing the panel in and out keep it. Not saved.
constexpr int kMusicOpenTab = static_cast<int>(MusicPanelTab::Queue);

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
constexpr int kMusicHitPanelTabLibrary = 100023;
constexpr int kMusicPanelTabIds[kMusicPanelTabs] = {kMusicHitPanelTabNow, kMusicHitPanelTabQueue, kMusicHitPanelTabLyrics,
                                                    kMusicHitPanelTabLibrary};
constexpr const char* kMusicPanelTabNames[kMusicPanelTabs] = {"Now Playing", "Queue", "Lyrics", "Library"};
// The word under tab `i`'s icon in a row of `tabs` (next to Library the first one is short: four words fit).
inline const char* musicPanelTabLabel(int i, int tabs) {
    return i == 0 && tabs >= kMusicPanelTabs ? "Playing" : kMusicPanelTabNames[i];
}
// The Library tab's page (app/music_library_view: musiclib::Hit), above every id of the queue.
constexpr int kMusicHitLibraryBase = 10000000;
inline bool decodeMusicLibraryHit(int hit, int& id) {
    if (hit < kMusicHitLibraryBase) return false;
    id = hit - kMusicHitLibraryBase;
    return true;
}
constexpr int kMusicHitEditBase = 200000;  // 3 ids per absolute queue row: move up, move down, remove
inline int musicQueueEditHit(int row, int action) { return kMusicHitEditBase + row * 3 + action; }
// The queue list's "Played" bar (fold / unfold) and each row's grip (trigger down there lifts the row
// for a drag); grips sit above every edit id.
constexpr int kMusicHitPlayedBar = 100006;
constexpr int kMusicHitGripBase = 1000000;
inline int musicQueueGripHit(int row) { return kMusicHitGripBase + row; }
inline bool decodeMusicQueueGripHit(int hit, int& row) {
    if (hit < kMusicHitGripBase || hit >= kMusicHitLibraryBase) return false;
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
    // A maximized screen (MAXIMIZED_PLAYER_REWORK 4.3): `iconSave`: the source line is one row (name · info)
    // with Save / Save as new... as round icon buttons at its right end (footerY / footerHh / save* describe
    // them; there is no footer); `shuffleChip`: the source line shows the Shuffle chip; `endBlockMinH` > 0:
    // with at least this much left under the last row an "End of the queue" block fills it.
    bool iconSave = false;
    bool shuffleChip = true;
    float endBlockMinH = 0.0f;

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
    // The drag handle on the row under the laser: a box that fills its column and the row (half height `rowHh`),
    // and the dots in it (half width; 1.5 times as tall).
    float gripBoxHw() const { return 0.46f * (gripR - gripL); }
    float gripBoxHh(float rowHh) const { return 0.90f * rowHh; }
    float gripDotsHw() const { return 0.28f * (gripR - gripL); }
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

// A rectangle in a layout's units (x right, y up).
struct MusicBox {
    float l = 0.0f, r = 0.0f, top = 0.0f, bottom = 0.0f;
    float w() const { return r - l; }
    float h() const { return top - bottom; }
};
// How a maximized screen's queue is laid out (MAXIMIZED_PLAYER_REWORK 4.3): `compact` one-line rows,
// `iconSave` the one-row source line with round Save / Save as new... buttons instead of the footer.
struct MusicQueueFlags {
    bool compact = false;
    bool iconSave = false;
};

// A maximized music screen's queue (its model units) in `box`: the side panel's queue at the screen's body
// line height `ell` (MAXIMIZED_PLAYER_REWORK 4.3: rows 2.45 ell, Now row 3.33 ell, Played bar 1.57 ell, ...);
// every target at least `minTarget` (1.6 degrees on this screen from this distance). The scrollbar sits just
// right of the box.
inline MusicQueueLayout computeMusicQueueLayout(const MusicBox& box, float ell, float minTarget, MusicQueueFlags f) {
    MusicQueueLayout L;
    L.valid = true;
    L.compact = f.compact;
    L.iconSave = f.iconSave;
    L.shuffleChip = !f.iconSave;
    L.minTarget = minTarget;
    const float e = ell;
    L.titleH = e;
    L.artistH = 0.87f * e;
    L.captionH = 0.75f * e;
    L.nameH = e;
    L.infoH = 0.73f * e;
    L.labelH = 0.90f * e;
    L.left = box.l;
    L.right = box.r;
    L.scrollHw = std::max(0.004f, 0.08f * e);
    L.scrollX = box.r + 0.028f;
    L.itemGap = 0.17f * e;
    L.sourceIconHalf = 0.55f * e;
    L.sourceIconX = L.left + 0.55f * e;
    L.sourceTextL = L.left + 1.7f * e;
    if (f.iconSave) {
        // One row: icon, "Name · 7 tracks · 29 min", the two round buttons at the right end.
        const float r = std::max(0.85f * e, 0.5f * minTarget + 0.004f);
        L.footerHh = r;
        L.footerY = box.top - r;
        L.sourceNameY = L.sourceInfoY = L.footerY;
        L.saveNewR = L.right;
        L.saveNewL = L.right - 2.0f * r;
        L.saveR = L.saveNewL - 0.45f * e;
        L.saveL = L.saveR - 2.0f * r;
        L.chipHw = 0.0f;
        L.chipHh = r;
        L.chipCx = L.saveL - 0.2f * e;  // (no chip: the name ends here)
        L.chipY = L.footerY;
        L.viewTop = L.footerY - r - 0.2f * e;
        L.footerDivY = box.bottom;
        L.viewBottom = box.bottom;
    } else {
        L.sourceNameY = box.top - 0.15f * e - 0.5f * L.nameH;
        L.sourceInfoY = L.sourceNameY - 0.5f * L.nameH - 0.15f * e - 0.5f * L.infoH;
        L.chipHh = std::max(0.62f * e, 0.5f * L.infoH + 0.25f * e);
        L.chipHw = 1.9f * e;
        L.chipCx = L.right - L.chipHw - 0.1f * e;
        L.chipY = 0.5f * (L.sourceNameY + L.sourceInfoY);
        L.viewTop = L.sourceInfoY - 0.5f * L.infoH - 0.35f * e;
        L.footerHh = std::max(0.85f * e, 0.5f * minTarget + 0.004f);
        L.footerY = box.bottom + L.footerHh;
        L.footerDivY = L.footerY + L.footerHh + 0.35f * e;
        L.viewBottom = L.footerDivY + 0.2f * e;
        // Save 5.3 ell, Save as new... 7.3 ell; wider when the buttons are taller than 1.7 ell (the icon and the
        // padding grow with the height, the label keeps its room).
        L.saveL = L.left;
        L.saveR = L.left + std::max(5.3f * e, 3.3f * e + 2.3f * L.footerHh);
        L.saveNewL = L.saveR + 0.4f * e;
        L.saveNewR = L.saveNewL + std::max(7.3f * e, 5.9f * e + 2.3f * L.footerHh);
    }
    L.playedH = std::max(1.57f * e, minTarget + L.itemGap);
    L.headerH = 1.29f * e;
    if (f.compact) {
        L.rowH = std::max(1.6f * e, minTarget + L.itemGap);
        L.nowH = std::max(L.captionH + L.titleH + 0.3f * e, minTarget + L.itemGap);
    } else {
        L.rowH = std::max(2.45f * e, minTarget + L.itemGap);
        L.nowH = 3.33f * e;
    }
    L.emptyH = std::max(5.0f * e, L.titleH + 2.0f * L.captionH + 2.8f * e);
    L.gripL = L.left;
    L.gripR = L.left + std::max(1.5f * e, minTarget);
    L.coverHalf = 0.5f * (L.rowH - 0.5f * e);
    L.coverCx = L.gripR + 0.2f * e + L.coverHalf;
    L.nowCoverHalf = 0.5f * (L.nowH - 0.7f * e);
    L.nowCoverCx = L.gripR + 0.2f * e + L.nowCoverHalf;
    L.textL = L.coverCx + L.coverHalf + 0.4f * e;
    L.nowTextL = L.nowCoverCx + L.nowCoverHalf + 0.4f * e;
    L.timeR = L.right - 0.3f * e;
    L.editHalf = std::min(std::max(0.78f * e, 0.5f * minTarget + 0.002f), 0.5f * (L.rowH - L.itemGap));
    L.editX[2] = L.right - 0.3f * e - L.editHalf;
    L.editX[1] = L.editX[2] - 2.0f * L.editHalf - 0.35f * e;
    L.editX[0] = L.editX[1] - 2.0f * L.editHalf - 0.35f * e;
    L.dragLift = 0.5f * e;
    L.edgeScroll = 1.5f * e;
    L.endBlockMinH = 2.6f * e;
    return L;
}
// The rows that fit in the view under a Played bar, the Now Playing row and the "Next up" header.
inline int musicQueueRowsFit(const MusicQueueLayout& L) {
    if (!L.valid || L.rowH <= 0.0f) return 0;
    const float room = L.viewH() - L.playedH - L.nowH - L.headerH;
    return room <= 0.0f ? 0 : static_cast<int>(std::floor((room + 1e-4f) / L.rowH));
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
    // The track line (title, artist) above the lines: the side panel. A maximized screen shows the track in its
    // Now column / player bar instead: its status line has the lyrics' source and the chip only.
    bool trackLine = true;
    float footDivY = 0.0f, footY = 0.0f, playX = 0.0f, playR = 0.0f, playHitR = 0.0f;
    float barL = 0.0f, barR = 0.0f, barHh = 0.0f, barHitHh = 0.0f, knobR = 0.0f, timesR = 0.0f, timesH = 0.0f;
    // The tools (kMusicHitLyricsTools ...): the round button left of the chip, and the row it opens under the
    // track line (a second row for Try another / Remove when one does not fit them at a big Text Size). While
    // it is open the lines' area starts under it (musicLyricsWithTools).
    float toolCx = 0.0f, toolY = 0.0f, toolR = 0.0f, toolHitR = 0.0f;
    float rowY = 0.0f, rowHh = 0.0f, rowLabelH = 0.0f;
    float minusCx = 0.0f, plusCx = 0.0f, stepHw = 0.0f, valueCx = 0.0f, valueHw = 0.0f;
    float wrongY = 0.0f, anotherCx = 0.0f, anotherHw = 0.0f, removeCx = 0.0f, removeHw = 0.0f;
    bool wrongOwnRow = false;
    float openAreaTop = 0.0f, openFocusY = 0.0f;       // with the nudge row only
    float openAreaTopWrong = 0.0f, openFocusYWrong = 0.0f;  // with Try another / Remove too
};

// The tools button and row (shared by the panel and the screen layouts). `focusAbove`: how far above the
// area's middle the line is held, as a share of the area's height.
inline void placeMusicLyricsTools(MusicLyricsLayout& L, float focusAbove) {
    const float gap = 0.35f * L.chipHh;
    L.toolR = L.chipHh;
    L.toolHitR = std::max(L.toolR, 0.5f * L.minTarget + 0.001f);
    L.toolCx = L.chipCx - L.chipHw - gap - L.toolHitR;
    L.toolY = L.chipY;
    L.rowLabelH = L.pillLabelH;
    L.rowHh = L.pillHh;
    L.rowY = L.areaTop - L.rowHh;
    const float g = 0.4f * L.rowHh;
    L.stepHw = L.rowHh;
    L.valueHw = 2.0f * L.rowLabelH + 0.3f * L.rowHh;
    L.minusCx = L.left + L.stepHw;
    L.valueCx = L.minusCx + L.stepHw + g + L.valueHw;
    L.plusCx = L.valueCx + L.valueHw + g + L.stepHw;
    const float nudgeR = L.plusCx + L.stepHw;
    // Try another / Remove at the row's right end, or on a row of their own (centred) when they would
    // have to shrink there.
    const float anotherW = 0.5f * 5.6f * L.rowLabelH + 0.7f * L.rowHh;
    const float removeW = 0.5f * 3.7f * L.rowLabelH + 0.7f * L.rowHh;
    const float roomRight = L.right - (nudgeR + 1.5f * g);
    const float need = 2.0f * (anotherW + removeW) + g;
    L.wrongOwnRow = need > roomRight;
    float sc = 1.0f;
    if (L.wrongOwnRow) sc = std::min(1.0f, (L.right - L.left) / need);
    L.anotherHw = anotherW * sc;
    L.removeHw = removeW * sc;
    if (L.wrongOwnRow) {
        L.wrongY = L.rowY - 2.0f * L.rowHh - g;
        const float total = 2.0f * (L.anotherHw + L.removeHw) + g;
        const float x0 = L.cx - 0.5f * total;
        L.anotherCx = x0 + L.anotherHw;
        L.removeCx = x0 + 2.0f * L.anotherHw + g + L.removeHw;
    } else {
        L.wrongY = L.rowY;
        L.removeCx = L.right - L.removeHw;
        L.anotherCx = L.removeCx - L.removeHw - g - L.anotherHw;
    }
    const float below = 0.6f * L.rowHh;
    L.openAreaTop = L.rowY - L.rowHh - below;
    L.openAreaTopWrong = L.wrongY - L.rowHh - below;
    auto focusFor = [&](float top) { return 0.5f * (top + L.areaBottom) + focusAbove * (top - L.areaBottom); };
    L.openFocusY = focusFor(L.openAreaTop);
    L.openFocusYWrong = focusFor(L.openAreaTopWrong);
}

// The layout the lines use with the tools row open (`tools`: the kLyricsTools* mask): the area and the
// stick's body start under the row, the line is held lower.
inline MusicLyricsLayout musicLyricsWithTools(const MusicLyricsLayout& L, int tools) {
    if (!(tools & kLyricsToolsOpen)) return L;
    MusicLyricsLayout o = L;
    const bool wrongRow = (tools & kLyricsToolsWrong) && L.wrongOwnRow;
    o.areaTop = wrongRow ? L.openAreaTopWrong : L.openAreaTop;
    o.bodyTop = std::min(L.bodyTop, o.areaTop + 0.010f);
    o.focusY = wrongRow ? L.openFocusYWrong : L.openFocusY;
    return o;
}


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
    placeMusicLyricsTools(L, 0.0f);
    return L;
}

// A maximized screen's lyrics (its model units) in `box` (MAXIMIZED_PLAYER_REWORK 4.4): no track line (the
// Now column / player bar shows the track), a status line at the top (the source, the tools button, the
// Synced / Plain chip), the lines centred with the sounding one held 40 % from the area's top (more of what
// comes next shows), sizes in the body line height `ell`, targets >= minTarget.
inline MusicLyricsLayout computeMusicLyricsLayout(const MusicBox& box, float ell, float minTarget) {
    MusicLyricsLayout L;
    L.valid = true;
    L.trackLine = false;
    const float e = ell;
    L.minTarget = minTarget;
    L.left = box.l;
    L.right = box.r;
    L.cx = 0.5f * (L.left + L.right);
    L.titleH = 0.0f;
    L.artistH = 0.73f * e;  // (the source label at the status line's left of the chip)
    L.chipLabelH = 0.70f * e;
    L.chipHh = std::max(0.60f * e, 0.5f * L.chipLabelH + 0.25f * e);
    L.chipHw = 0.5f * (1.0f * e + 2.9f * L.chipLabelH);
    L.chipCx = L.right - L.chipHw;
    // (The tools button left of the chip takes at least minTarget: the line is that tall.)
    const float statusHh = std::max(L.chipHh, 0.5f * minTarget + 0.001f);
    L.chipY = box.top - statusHh;
    L.titleY = L.artistY = L.chipY;
    L.bodyTop = L.chipY - statusHh - 0.1f * e;
    L.bodyBottom = box.bottom;
    L.areaTop = L.chipY - statusHh - 0.3f * e;
    L.areaBottom = box.bottom + 0.2f * e;
    L.fade = 1.5f * e;
    L.lineH = 1.10f * e;
    L.curH = 1.45f * e;
    L.pitch = 2.0f * e;
    L.wrapPitch = 1.35f * e;
    L.focusY = L.areaTop - 0.40f * (L.areaTop - L.areaBottom);
    L.pillLabelH = 0.75f * e;
    L.pillHh = std::max(0.5f * minTarget + 0.004f, 0.5f * L.pillLabelH + 0.35f * e);
    L.pillHw = std::min(0.5f * (L.right - L.left), 0.5f * (1.3f * e + 6.2f * L.pillLabelH));
    L.pillCx = L.cx;
    L.pillY = L.areaBottom + L.pillHh;
    L.emptyTitleH = e;
    L.emptyHintH = 0.75f * e;
    L.footer = false;
    placeMusicLyricsOnline(L);
    placeMusicLyricsTools(L, 0.10f);
    return L;
}

// What the laser at (x, y) is on in the lyrics: the footer's play / pause and seek bar (panel), the "Current
// line" pill (only while `followShown`), the empty tab's "Search online" button (only while `onlineShown`),
// kMusicHitList on the lyric body (the stick scrolls it), else none.
inline int hitTestMusicLyrics(const MusicLyricsLayout& L, float x, float y, bool followShown,
                              bool onlineShown = false, int tools = 0) {
    if (!L.valid) return kMusicHitNone;
    // The tools (kLyricsTools*): the round button, then the open row's buttons.
    if ((tools & kLyricsToolsButton) && std::fabs(x - L.toolCx) <= L.toolHitR && std::fabs(y - L.toolY) <= L.toolHitR) {
        return kMusicHitLyricsTools;
    }
    if ((tools & kLyricsToolsButton) && (tools & kLyricsToolsOpen)) {
        if ((tools & kLyricsToolsNudge) && std::fabs(y - L.rowY) <= L.rowHh) {
            if (std::fabs(x - L.minusCx) <= L.stepHw) return kMusicHitLyricsNudgeMinus;
            if (std::fabs(x - L.plusCx) <= L.stepHw) return kMusicHitLyricsNudgePlus;
            if (std::fabs(x - L.valueCx) <= L.valueHw) return kMusicHitLyricsNudgeReset;
        }
        if ((tools & kLyricsToolsWrong) && std::fabs(y - L.wrongY) <= L.rowHh) {
            if (std::fabs(x - L.anotherCx) <= L.anotherHw) return kMusicHitLyricsAnother;
            if (std::fabs(x - L.removeCx) <= L.removeHw) return kMusicHitLyricsRemove;
        }
    }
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
    const float bodyTop = musicLyricsWithTools(L, tools).bodyTop;
    if (y <= bodyTop && y >= L.bodyBottom && x >= L.left - 0.040f && x <= L.right + 0.040f) return kMusicHitList;
    return kMusicHitNone;
}
inline float musicLyricsSeekAt(const MusicLyricsLayout& L, float x) {
    return L.barR > L.barL ? std::clamp((x - L.barL) / (L.barR - L.barL), 0.0f, 1.0f) : 0.0f;
}

/// ---- The maximized music screen (docs/concepts/MAXIMIZED_PLAYER_REWORK.md, 2026-12-21; model units x -1.6..1.6,
// y -0.9..0.9, the audio card is always 16:9) ----
// One glass sheet over the blurred cover in the side panel's look: a header (the segmented tabs, "Playing from",
// the Minimize pill), then the tab's body laid out from both edges (the header from the top, the controls from
// the bottom; the cover, the list and the lyrics take what is left: no dead band at any size). Every size is a
// multiple of `ell` (the body line height on this screen: Text Size and the screen's size / distance act only
// through it), every target at least `minTarget` (1.6 degrees). The structure comes from N = 1.8 / ell, how many
// body lines fit the screen's height: Wide (N >= 24), Medium (15..24), Small (8.5..15), Tiny (below).

constexpr float kMusicScreenModelW = 3.2f;
constexpr float kMusicScreenModelH = 1.8f;
constexpr float kMusicMinBodyAngleDeg = 0.92f;   // multiplied by clamped uiTextScale (1.104 deg at 120%)
constexpr float kMusicLayoutHysteresis = 0.08f;  // 8% restore margin prevents flip-flopping on resize
constexpr float kMusicClassWideN = 24.0f;
constexpr float kMusicClassMediumN = 15.0f;
constexpr float kMusicClassSmallN = 8.5f;
constexpr float kMusicSheetHw = 1.55f;
constexpr float kMusicSheetHh = 0.85f;
constexpr float kMusicSheetRadius = 0.060f;
constexpr float kMusicBodyL = -1.50f;
constexpr float kMusicBodyR = 1.48f;
constexpr float kMusicBodyBottom = -0.80f;

enum class MusicScreenClass { Wide = 0, Medium = 1, Small = 2, Tiny = 3 };

inline MusicScreenClass musicScreenClassAt(float n) {
    if (n >= kMusicClassWideN) return MusicScreenClass::Wide;
    if (n >= kMusicClassMediumN) return MusicScreenClass::Medium;
    if (n >= kMusicClassSmallN) return MusicScreenClass::Small;
    return MusicScreenClass::Tiny;
}
// The class for body line height `ell`; with `prev` a roomier class than the last one needs N 8 % past its
// threshold (a smaller one is taken at once).
inline MusicScreenClass musicScreenClassFor(float ell, const MusicScreenClass* prev = nullptr) {
    const float n = kMusicScreenModelH / std::max(ell, 1e-4f);
    MusicScreenClass c = musicScreenClassAt(n);
    if (prev && static_cast<int>(c) < static_cast<int>(*prev)) {
        c = musicScreenClassAt(n / (1.0f + kMusicLayoutHysteresis));
        if (static_cast<int>(c) > static_cast<int>(*prev)) c = *prev;
    }
    return c;
}

// A row of round transport buttons: Repeat, |<, Play / Pause, >|, Shuffle (`toggles` false: the middle three).
struct MusicTransportLayout {
    bool valid = false;
    bool toggles = true;
    float y = 0.0f, dotY = 0.0f;  // dotY: a lit toggle's dot
    float x[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float r[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    float hitR[5] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    bool shown(int i) const { return valid && (toggles || (i >= 1 && i <= 3)); }
    float left() const { return toggles ? x[0] - hitR[0] : x[1] - hitR[1]; }
    float right() const { return toggles ? x[4] + hitR[4] : x[3] + hitR[3]; }
};
// Diameters in ell (Play, |< >|, toggles), each at least minTarget + 0.008; centred on cx, never wider than
// 2 * maxHalfW (the pitch, then the buttons shrink, never below minTarget).
inline MusicTransportLayout placeMusicTransport(float cx, float y, float ell, float minTarget, float playD, float skipD,
                                                float togD, float pitchMin, bool toggles, float maxHalfW) {
    MusicTransportLayout T;
    T.valid = true;
    T.toggles = toggles;
    T.y = y;
    const float floorR = 0.5f * minTarget + 0.004f;
    const float d[5] = {togD, skipD, playD, skipD, togD};
    for (int i = 0; i < 5; ++i) {
        T.r[i] = std::max(0.5f * d[i] * ell, floorR);
        T.hitR[i] = T.r[i] + 0.08f * ell;
    }
    auto pitchFor = [&](float want) { return std::max(want, T.hitR[2] + T.hitR[1] + 0.05f * ell); };
    auto width = [&](float p) { return toggles ? 4.0f * p + 2.0f * T.hitR[0] : 2.0f * p + 2.0f * T.hitR[1]; };
    float pitch = pitchFor(std::max(pitchMin, T.r[2] + T.r[1] + 0.25f * ell));
    if (width(pitch) > 2.0f * maxHalfW) pitch = pitchFor(0.0f);
    for (int pass = 0; pass < 6 && width(pitch) > 2.0f * maxHalfW; ++pass) {
        const float k = 0.97f * 2.0f * maxHalfW / width(pitch);
        for (int i = 0; i < 5; ++i) {
            T.r[i] = std::max(0.5f * minTarget, T.r[i] * k);
            T.hitR[i] = std::max(T.r[i] + 0.02f * ell, T.hitR[i] * k);
        }
        pitch = pitchFor(0.0f);
    }
    for (int i = 0; i < 5; ++i) T.x[i] = cx + static_cast<float>(i - 2) * pitch;
    T.dotY = y - T.r[0] - 0.25f * ell;
    return T;
}

// A timeline (track, knob always shown, hit band) and its times: under both ends (timesMode 0), at the track's
// ends at its height (1), or "1:48 / 4:12" right-aligned at timesR, in timesR - timesL at most (2).
struct MusicTimelineLayout {
    bool valid = false;
    float l = 0.0f, r = 0.0f, y = 0.0f, hh = 0.0f, knobR = 0.0f, hitHh = 0.0f;
    float timesY = 0.0f, timesH = 0.0f, timesL = 0.0f, timesR = 0.0f;
    int timesMode = 0;
    float hitTop() const { return y + std::max(hitHh, knobR); }
    float hitBottom() const { return y - std::max(hitHh, knobR); }
};
// timesMode 1: a status message is drawn centred above the track at this baseline centre, one times line
// high; its top edge (the text block stays over it).
inline float musicTimelineStatusY(const MusicTimelineLayout& T) { return T.y + 1.1f * T.timesH; }
inline float musicTimelineStatusTop(const MusicTimelineLayout& T) { return musicTimelineStatusY(T) + 0.5f * T.timesH; }
inline MusicTimelineLayout makeMusicTimeline(float l, float r, float y, float ell, float minTarget, float hitMinEll) {
    MusicTimelineLayout T;
    T.valid = true;
    T.l = l;
    T.r = r;
    T.y = y;
    T.hh = 0.10f * ell;
    T.knobR = 0.37f * ell;
    T.hitHh = std::max(hitMinEll * ell, 0.5f * minTarget);
    T.timesH = 0.80f * ell;
    T.timesL = l;
    T.timesR = r;
    return T;
}

// The Now Playing tab's text block (left-aligned, from the cover's top down). The renderer stacks it with
// placeMusicNowText: lines without text are left out, a long title takes a second line while it fits.
struct MusicNowTextLayout {
    float l = 0.0f, r = 0.0f, top = 0.0f, limit = 0.0f;  // the block starts at `top`, never ends below `limit`
    float capH = 0.0f, titleH = 0.0f, artistH = 0.0f, albumH = 0.0f, chipLabelH = 0.0f, chipHh = 0.0f;
    float gCap = 0.0f, gTitleLine = 0.0f, gArtist = 0.0f, gAlbum = 0.0f, gChip = 0.0f;
    bool caption = false, album = false, chip = false, wrap = false;  // what the class (and the room) allow
    bool artistLine = true;  // false: the room holds the title only (a tiny far screen at a big Text Size)
    float titleScale = 1.0f;  // < 1: even the short block needed the title smaller (never below the body line)
};
struct MusicNowTextPlaced {
    bool caption = false, artist = false, album = false, chip = false;
    int titleLines = 1;
    float capY = 0.0f, titleY[2] = {0.0f, 0.0f}, artistY = 0.0f, albumY = 0.0f, chipY = 0.0f;
    float titleH = 0.0f;
    float bottom = 0.0f;  // the block's lowest edge
};
// `titleLines`: how many lines the title needs at its size (1 or 2); has*: which lines have text. The album
// leaves first, then the title's second line, the caption, the chip.
inline MusicNowTextPlaced placeMusicNowText(const MusicNowTextLayout& T, int titleLines, bool hasArtist,
                                            bool hasAlbum, bool hasChip, bool hasCaption = true) {
    MusicNowTextPlaced P;
    P.titleH = T.titleH * T.titleScale;
    P.caption = T.caption && hasCaption;
    P.artist = hasArtist && T.artistLine;
    P.chip = T.chip && hasChip;
    P.titleLines = 1;
    auto height = [&](bool cap, int lines, bool album, bool chip) {
        float h = 0.0f;
        if (cap) h += T.capH + T.gCap;
        h += static_cast<float>(lines) * P.titleH + static_cast<float>(lines - 1) * T.gTitleLine;
        if (P.artist) h += T.gArtist + T.artistH;
        if (album) h += T.gAlbum + T.albumH;
        if (chip) h += T.gChip + 2.0f * T.chipHh;
        return h;
    };
    const float room = T.top - T.limit + 1e-5f;
    if (height(P.caption, 1, false, P.chip) > room) P.caption = false;
    if (height(P.caption, 1, false, P.chip) > room) P.chip = false;
    if (T.wrap && titleLines >= 2 && height(P.caption, 2, false, P.chip) <= room) P.titleLines = 2;
    P.album = T.album && hasAlbum && height(P.caption, P.titleLines, true, P.chip) <= room;
    float y = T.top;
    if (P.caption) {
        P.capY = y - 0.5f * T.capH;
        y -= T.capH + T.gCap;
    }
    for (int i = 0; i < P.titleLines; ++i) {
        if (i > 0) y -= T.gTitleLine;
        P.titleY[i] = y - 0.5f * P.titleH;
        y -= P.titleH;
    }
    if (P.artist) {
        y -= T.gArtist;
        P.artistY = y - 0.5f * T.artistH;
        y -= T.artistH;
    }
    if (P.album) {
        y -= T.gAlbum;
        P.albumY = y - 0.5f * T.albumH;
        y -= T.albumH;
    }
    if (P.chip) {
        y -= T.gChip;
        P.chipY = y - T.chipHh;
        y -= 2.0f * T.chipHh;
    }
    P.bottom = y;
    return P;
}

// The Now column of Queue / Lyrics (Wide / Medium): the side panel's Now Playing narrowed. From the bottom:
// transport, times, timeline (fixed: they are targets), then the format chip, the artist, the title and the
// cover in what is left (placeMusicNowColumn: lines without text are left out). `compactHead`: the cover
// would be smaller than 0.40, so a small cover sits left of the title / artist at the column's top.
struct MusicNowColumnLayout {
    float l = 0.0f, r = 0.0f, cx = 0.0f;
    float top = 0.0f, base = 0.0f;  // the room for cover and text: base (above the timeline) .. top
    float titleH = 0.0f, artistH = 0.0f, chipLabelH = 0.0f, chipHh = 0.0f;
    float gChip = 0.0f, gArtist = 0.0f, gTitleLine = 0.0f, gCover = 0.0f;
    float coverMaxHalf = 0.0f;
    bool chip = false, compactHead = false;
    float headHalf = 0.0f;  // the compact head's cover half side
};
struct MusicNowColumnPlaced {
    bool artist = false, chip = false, centred = true;
    int titleLines = 1;
    float coverCx = 0.0f, coverCy = 0.0f, coverHalf = 0.0f;
    float textL = 0.0f, textR = 0.0f;  // the text's span (centred on the column unless compact)
    float titleY[2] = {0.0f, 0.0f}, artistY = 0.0f, chipY = 0.0f;
};
inline MusicNowColumnPlaced placeMusicNowColumn(const MusicNowColumnLayout& C, int titleLines, bool hasArtist,
                                                bool hasChip) {
    MusicNowColumnPlaced P;
    P.artist = hasArtist;
    P.chip = C.chip && hasChip;
    float y = C.base;
    if (P.chip) {
        P.chipY = y + C.chipHh;
        y += 2.0f * C.chipHh + C.gChip;
    }
    if (C.compactHead) {
        // The head row at the top: the cover left, the title (one line) and the artist right of it.
        P.centred = false;
        const float textH = C.titleH + (P.artist ? C.gArtist + C.artistH : 0.0f);
        const float rowH = std::max(2.0f * C.headHalf, textH);
        const float cy = C.top - 0.5f * rowH;
        P.coverHalf = C.headHalf;
        P.coverCx = C.l + C.headHalf;
        P.coverCy = cy;
        P.textL = C.l + 2.0f * C.headHalf + 0.4f * C.titleH;
        P.textR = C.r;
        P.titleY[0] = cy + 0.5f * textH - 0.5f * C.titleH;
        P.artistY = P.titleY[0] - 0.5f * C.titleH - C.gArtist - 0.5f * C.artistH;
        return P;
    }
    P.textL = C.l;
    P.textR = C.r;
    if (P.artist) {
        P.artistY = y + 0.5f * C.artistH;
        y += C.artistH + C.gArtist;
    }
    // The title: two lines while the cover keeps at least 0.40.
    const float one = C.titleH, two = 2.0f * C.titleH + C.gTitleLine;
    P.titleLines = (titleLines >= 2 && C.top - (y + two + C.gCover) >= 0.40f) ? 2 : 1;
    const float th = P.titleLines == 2 ? two : one;
    P.titleY[0] = y + th - 0.5f * C.titleH;
    P.titleY[1] = y + 0.5f * C.titleH;
    y += th + C.gCover;
    const float side = std::max(0.05f, std::min(2.0f * C.coverMaxHalf, C.top - y));
    P.coverHalf = 0.5f * side;
    P.coverCx = C.cx;
    P.coverCy = 0.5f * (C.top + y);
    return P;
}

struct MusicScreenLayout {
    bool valid = false;
    MusicScreenClass cls = MusicScreenClass::Wide;
    float ell = 0.0f, minTarget = 0.0f;
    // Header: the segmented tabs, "Playing from" (fromShown), the Minimize pill (an icon button in Small).
    float barY = 0.0f, barHh = 0.0f, tabLabelH = 0.0f, tabInset = 0.0f, tabLabelPad = 0.0f;
    float tabL[3] = {0.0f, 0.0f, 0.0f}, tabR[3] = {0.0f, 0.0f, 0.0f};
    bool tabShort = false;  // Small / Tiny: the first segment reads "Now" (the three fit the narrower well)
    float tabIconH = 0.0f, tabIconW = 0.0f;  // the icon beside each word and the room it takes (0: no room for icons)
    bool minIconOnly = false;
    float minCx = 0.0f, minHw = 0.0f, minLabelH = 0.0f, minIconH = 0.0f, minPad = 0.0f;
    bool fromShown = false;
    float fromL = 0.0f, fromR = 0.0f, fromCapH = 0.0f, fromNameH = 0.0f;
    float divY = 0.0f;
    float bodyTop = 0.0f, bodyBottom = kMusicBodyBottom;
    // Now Playing: the cover left, the text block, the timeline, the transport, volume, Up next.
    float npCoverCx = 0.0f, npCoverCy = 0.0f, npCoverHalf = 0.0f;  // npCoverHalf 0: no cover (npCramped)
    // The controls' column (timeline, transport, volume, Up next). `npCramped` (a tiny, far screen): no cover;
    // the title / artist and the times ("1:48 / 4:12", timeline timesMode 3) left of the controls.
    float npCtlL = 0.0f, npCtlR = 0.0f;
    bool npCramped = false;
    MusicNowTextLayout npText;
    MusicTimelineLayout npTl;
    MusicTransportLayout npTr;
    bool npVolume = false;
    float volY = 0.0f, volHitHh = 0.0f, muteL = 0.0f, muteR = 0.0f, volBarL = 0.0f, volBarR = 0.0f;
    float volTrackHh = 0.0f, volPctR = 0.0f, volPctH = 0.0f, speakerH = 0.0f;
    bool npUpNext = false;
    float upL = 0.0f, upR = 0.0f, upTop = 0.0f, upBottom = 0.0f, upCoverCx = 0.0f, upCoverHalf = 0.0f;
    float upTextL = 0.0f, upCapH = 0.0f, upTitleH = 0.0f, upSubH = 0.0f, upChevX = 0.0f, upChevH = 0.0f;
    // Queue / Lyrics: the Now column and a divider (Wide / Medium), or the player bar (Small); the content box.
    bool column = false;
    float colDivX = 0.0f, colDivTop = 0.0f, colDivBottom = 0.0f;
    MusicNowColumnLayout col;
    MusicTimelineLayout colTl;
    MusicTransportLayout colTr;
    bool playerBar = false;
    float pbTop = 0.0f, pbBottom = 0.0f, pbCy = 0.0f, pbCoverCx = 0.0f, pbCoverHalf = 0.0f;
    float pbTextL = 0.0f, pbTextR = 0.0f, pbTitleY = 0.0f, pbTitleH = 0.0f, pbArtistY = 0.0f, pbArtistH = 0.0f;
    MusicTimelineLayout pbTl;
    MusicTransportLayout pbTr;
    MusicBox content;
    MusicQueueLayout queue;
    MusicLyricsLayout lyrics;

    float tabCx(int i) const { return 0.5f * (tabL[i] + tabR[i]); }
    float minL() const { return minCx - minHw; }
    // The timeline and transport a tab shows (Now Playing; Queue / Lyrics: the column's or the player bar's).
    const MusicTimelineLayout& timeline(bool nowTab) const { return nowTab ? npTl : column ? colTl : pbTl; }
    const MusicTransportLayout& transport(bool nowTab) const { return nowTab ? npTr : column ? colTr : pbTr; }
};

// The whole screen for body line height `ell` and minimum target `minTarget` (model units) in class `cls`.
inline MusicScreenLayout computeMusicScreenLayout(float ell, float minTarget, MusicScreenClass cls) {
    MusicScreenLayout S;
    S.valid = true;
    S.cls = cls;
    S.ell = ell;
    S.minTarget = minTarget;
    const float e = ell;
    const bool small = cls == MusicScreenClass::Small || cls == MusicScreenClass::Tiny;
    const bool wide = cls == MusicScreenClass::Wide;

    // ---- Header ----
    S.barHh = std::max(small ? 0.9f * e : 1.1f * e, 0.5f * minTarget + 0.004f);
    S.barY = kMusicSheetHh - 0.035f - S.barHh;
    S.tabLabelH = 0.9f * e;
    S.tabInset = std::max(0.004f, 0.1f * e);
    S.tabShort = small;
    S.tabLabelPad = small ? 0.6f * e : 1.2f * e;
    S.minIconOnly = small;
    S.minLabelH = 0.9f * e;
    S.minIconH = 0.95f * e;
    S.minPad = 1.1f * e;
    // icon, a gap, "Minimize" (4.4 label heights in the heading face), the side paddings; Small: a round button.
    S.minHw = S.minIconOnly ? S.barHh : 0.5f * (2.0f * S.minPad + S.minIconH + 0.45f * e + 4.4f * S.minLabelH);
    S.minCx = 1.50f - S.minHw;
    {
        // Label widths in label heights (heading face: "Now Playing" / "Now", "Queue", "Lyrics") plus the
        // segment's padding; Tiny far screens may still be too narrow: the segments shrink, the renderer the
        // labels.
        const float chars[3] = {small ? 2.3f : 5.6f, 2.9f, 3.0f};
        const float pad = small ? 1.3f * e : 2.0f * e;
        const float room = (S.minL() - 0.6f * e) - kMusicBodyL;
        float w[3], sum = 0.0f;
        for (int i = 0; i < 3; ++i) {
            w[i] = chars[i] * S.tabLabelH + pad;
            sum += w[i];
        }
        const float iconH = 1.05f * e, iconW = iconH + 0.35f * e;
        if (sum + 3.0f * iconW <= room) {
            S.tabIconH = iconH;
            S.tabIconW = iconW;
            for (float& v : w) v += iconW;
            sum += 3.0f * iconW;
        }
        const float k = sum > room ? room / sum : 1.0f;
        float x = kMusicBodyL;
        for (int i = 0; i < 3; ++i) {
            S.tabL[i] = x;
            x += w[i] * k;
            S.tabR[i] = x;
        }
    }
    S.fromCapH = 0.75f * e;
    S.fromNameH = 0.9f * e;
    S.fromL = S.tabR[2] + 0.6f * e;
    S.fromR = S.minL() - 0.6f * e;
    S.fromShown = !small && S.fromR - S.fromL >= 9.0f * e;
    S.divY = S.barY - S.barHh - 0.030f;
    S.bodyTop = S.divY - 0.030f;
    S.bodyBottom = kMusicBodyBottom;
    const float bT = S.bodyTop, bB = S.bodyBottom;

    // ---- Now Playing ----
    {
        float c = (bT - bB) - (small ? 0.02f : 0.06f);
        // The column keeps 13 ell (at most 1.70) and always the transport row at its smallest (Small / Tiny far
        // screens: the minimum target, not the text, sets its width).
        const MusicTransportLayout trMin = placeMusicTransport(0.0f, 0.0f, e, minTarget, small ? 2.0f : 3.2f,
                                                               small ? 1.6f : 2.2f, small ? 1.5f : 1.9f, 0.0f, true,
                                                               0.0f);
        const float minColW = std::max(std::min(13.0f * e, 1.70f), trMin.right() - trMin.left() + 0.02f);
        c = std::max(0.20f, std::min(c, (kMusicBodyR - kMusicBodyL) - 0.16f - minColW));
        S.npCoverHalf = 0.5f * c;
        S.npCoverCx = kMusicBodyL + S.npCoverHalf;
        S.npCoverCy = 0.5f * (bT + bB);
        float l = kMusicBodyL + c + 0.16f;
        const float r = kMusicBodyR;
        // (The column spans the body's height; the cover is centred on it.)
        const float colTop = bT - 0.03f, colBottom = bB + 0.01f;
        MusicNowTextLayout& T = S.npText;
        T.l = l;
        T.r = r;
        T.top = colTop;
        T.capH = 0.75f * e;
        T.titleH = (wide ? 2.0f : 1.5f) * e;
        T.artistH = (wide ? 1.25f : 1.0f) * e;
        T.albumH = 1.0f * e;
        T.chipLabelH = 0.75f * e;
        T.chipHh = 0.625f * e;
        T.gCap = 0.5f * e;
        T.gTitleLine = 0.12f * T.titleH;
        T.gArtist = 0.35f * e;
        T.gAlbum = 0.3f * e;
        T.gChip = 0.6f * e;
        T.caption = wide;
        T.album = wide;
        T.chip = !small;
        T.wrap = true;
        bool upNext = wide, volume = !small;
        float pd = small ? 2.6f : 3.2f, sd = small ? 1.9f : 2.2f, td = small ? 1.7f : 1.9f;
        float pitchMin = small ? 2.6f * e : 3.3f * e;
        float tlGap = 1.0f;  // (the space over the timeline and between the rows, in ell; tighter when cramped)
        // The controls from the bottom up: Up next, volume, transport, times, timeline.
        auto build = [&](bool withUp, bool withVol) {
            float y = colBottom;
            if (withUp) {
                S.upBottom = y;
                S.upTop = y + std::max(3.6f * e, minTarget + 0.02f);
                y = S.upTop + 1.2f * e;
            }
            if (withVol) {
                S.volHitHh = std::max(0.7f * e, 0.5f * minTarget);
                S.volY = y + S.volHitHh;
                y = S.volY + S.volHitHh + 0.8f * e;
            }
            // (cramped: |< Play >| only; Repeat / Shuffle stay on the dock)
            const bool toggles = !S.npCramped;
            const float maxHalfW = 0.5f * (r - l);
            MusicTransportLayout tr = placeMusicTransport(0.5f * (l + r), 0.0f, e, minTarget, pd, sd, td, pitchMin,
                                                          toggles, maxHalfW);
            const float trY = y + (toggles ? std::max(tr.hitR[2], tr.r[0] + 0.5f * e) : tr.hitR[2]);
            tr = placeMusicTransport(0.5f * (l + r), trY, e, minTarget, pd, sd, td, pitchMin, toggles, maxHalfW);
            MusicTimelineLayout tl;
            if (S.npCramped) {
                // The timeline over the transport across the column; the times sit left of it, in the text's room.
                tl = makeMusicTimeline(l, r, 0.0f, e, minTarget, 0.5f);
                tl.y = trY + tr.hitR[2] + std::max(tl.hitHh, tl.knobR) + 0.1f * e;
                tl.timesMode = 3;
                tl.timesL = kMusicBodyL;
                tl.timesR = l - 0.16f;
                tl.timesY = colBottom + 0.5f * tl.timesH;
                S.npTr = tr;
                S.npTl = tl;
                return colBottom + tl.timesH + 0.35f * e;
            }
            if (small) {
                // Small: the times at the track's ends ("1:48 ---o--- 4:12"), the row just over the buttons.
                tl = makeMusicTimeline(l + 3.0f * e, r - 3.0f * e, 0.0f, e, minTarget, 0.8f * tlGap);
                tl.y = trY + tr.hitR[2] + std::max(tl.hitHh, tl.knobR) + 0.1f * e;
                tl.timesMode = 1;
                tl.timesL = l;
                tl.timesR = r;
                tl.timesY = tl.y;
            } else {
                tl = makeMusicTimeline(l, r, 0.0f, e, minTarget, 0.8f);
                tl.timesY = trY + tr.r[2] + 1.0f * e + 0.5f * tl.timesH;
                tl.y = tl.timesY + 0.5f * tl.timesH + 0.4f * e + tl.knobR;
                tl.y = std::max(tl.y, trY + tr.hitR[2] + tl.hitHh + 0.05f * e);
            }
            S.npTr = tr;
            S.npTl = tl;
            // The text block's lowest edge: over the timeline's hit band; cramped (tlGap < 1), over its knob (the
            // band, invisible, may then reach under the artist line: nothing else is a target there). Small /
            // Tiny (times at the track's ends): also over a status line ("Waiting for the network..."), drawn
            // above the track (drawTimelineRow).
            float limit = tlGap < 1.0f ? tl.y + tl.knobR + 0.35f * e : tl.hitTop() + 0.6f * e;
            if (tl.timesMode == 1) limit = std::max(limit, musicTimelineStatusTop(tl) + 0.12f * e);
            return limit;
        };
        // The short block (one title line, artist; the caption and chip while the class has them) must fit:
        // the caption leaves first, then Up next, the volume, the chip; then the title shrinks (to 80 %).
        auto shortH = [&] {
            float h = T.titleH * T.titleScale + (T.artistLine ? T.gArtist + T.artistH : 0.0f);
            if (T.caption) h += T.capH + T.gCap;
            if (T.chip) h += T.gChip + 2.0f * T.chipHh;
            return h;
        };
        T.limit = build(upNext, volume);
        if (T.top - shortH() < T.limit) T.caption = false;
        if (T.top - shortH() < T.limit && upNext) {
            upNext = false;
            T.limit = build(upNext, volume);
        }
        if (T.top - shortH() < T.limit && volume) {
            volume = false;
            T.limit = build(upNext, volume);
        }
        if (T.top - shortH() < T.limit) T.chip = false;
        if (T.top - shortH() < T.limit && small) {
            // Small / Tiny: smaller buttons (never under the minimum target), a tighter timeline.
            pd = 2.0f;
            sd = 1.6f;
            td = 1.5f;
            pitchMin = 2.1f * e;
            tlGap = 0.6f;
            T.limit = build(upNext, volume);
        }
        auto fitTitle = [&] {
            const float rest = T.artistLine ? T.gArtist + T.artistH : 0.0f;
            const float k = (T.top - T.limit - rest) / std::max(1e-4f, T.titleH);
            // (never below the body line: 80 %, Small / Tiny 1 / 1.5)
            T.titleScale = std::clamp(k, std::max(0.80f * (small ? 1.25f / 1.5f : 1.0f), e / T.titleH), 1.0f);
        };
        if (T.top - shortH() < T.limit) fitTitle();
        if (T.top - shortH() < T.limit) {
            T.artistLine = false;
            fitTitle();
        }
        // Still too tight, or the timeline between its times too short: no cover; the text and the times take
        // its place left of the controls, which get the column's full height.
        const bool shortTl = S.npTl.timesMode == 1 && S.npTl.r - S.npTl.l < 3.0f * e;
        if (small && (T.top - shortH() < T.limit - 1e-5f || shortTl)) {
            S.npCramped = true;
            S.npCoverHalf = 0.0f;
            pd = sd = td = 0.0f;  // (the buttons at the minimum target)
            pitchMin = 0.0f;
            // The controls' column only as wide as |< Play >| needs: the rest is the text's.
            const MusicTransportLayout tr3 = placeMusicTransport(0.0f, 0.0f, e, minTarget, pd, sd, td, pitchMin, false,
                                                                 0.0f);
            l = std::max(l - 0.5f, r - std::max(tr3.right() - tr3.left() + 0.02f, 6.0f * e));
            l = std::min(l, r - (tr3.right() - tr3.left()) - 0.02f);
            T.l = kMusicBodyL;
            T.r = l - 0.16f;
            T.artistLine = true;
            T.titleScale = 1.0f;
            T.limit = build(false, false);
            if (T.top - shortH() < T.limit) fitTitle();
            if (T.top - shortH() < T.limit) {
                T.artistLine = false;
                fitTitle();
            }
        }
        S.npCtlL = l;
        S.npCtlR = r;
        S.npUpNext = upNext;
        S.npVolume = volume;
        if (volume) {
            S.speakerH = 0.95f * e;
            S.muteL = l;
            S.muteR = l + std::max(1.4f * e, minTarget);
            S.volBarL = l + std::max(1.6f * e, minTarget + 0.2f * e);
            S.volBarR = r - 2.6f * e;
            S.volTrackHh = 0.10f * e;
            S.volPctR = r;
            S.volPctH = 0.80f * e;
        }
        if (upNext) {
            S.upL = l;
            S.upR = r;
            S.upCoverHalf = 1.3f * e;
            S.upCoverCx = l + 0.5f * e + S.upCoverHalf;
            S.upTextL = S.upCoverCx + S.upCoverHalf + 0.6f * e;
            S.upCapH = 0.70f * e;
            S.upTitleH = 1.0f * e;
            S.upSubH = 0.80f * e;
            S.upChevH = 0.40f * e;
            S.upChevX = r - 0.8f * e;
        }
    }

    // ---- Queue / Lyrics ----
    S.column = !small;
    S.playerBar = small;
    if (S.column) {
        const float wL = std::clamp(11.6f * e, 1.08f, 1.40f);
        const float l = kMusicBodyL, r = kMusicBodyL + wL, cx = 0.5f * (l + r);
        S.colDivX = r + 0.06f;
        S.colDivTop = bT - 0.02f;
        S.colDivBottom = bB + 0.02f;
        S.content = {r + 0.12f, kMusicBodyR, bT, bB};
        const MusicTransportLayout tr0 =
            placeMusicTransport(cx, 0.0f, e, minTarget, 2.6f, 1.9f, 1.7f, 2.5f * e, true, 0.5f * wL);
        const float trY = bB + std::max(tr0.hitR[2] + 0.1f * e, tr0.r[0] + 0.55f * e);
        S.colTr = placeMusicTransport(cx, trY, e, minTarget, 2.6f, 1.9f, 1.7f, 2.5f * e, true, 0.5f * wL);
        MusicTimelineLayout tl = makeMusicTimeline(l + 0.04f, r - 0.04f, 0.0f, e, minTarget, 0.8f);
        tl.timesY = trY + S.colTr.r[2] + 0.7f * e + 0.5f * tl.timesH;
        tl.y = tl.timesY + 0.5f * tl.timesH + 0.4f * e + tl.knobR;
        tl.y = std::max(tl.y, trY + S.colTr.hitR[2] + tl.hitHh + 0.05f * e);
        S.colTl = tl;
        MusicNowColumnLayout& C = S.col;
        C.l = l;
        C.r = r;
        C.cx = cx;
        C.top = bT - 0.02f;
        C.base = tl.hitTop() + 0.3f * e;
        C.titleH = 1.5f * e;
        C.artistH = 1.05f * e;
        C.chipLabelH = 0.70f * e;
        C.chipHh = 0.55f * e;
        C.gChip = 0.45f * e;
        C.gArtist = 0.3f * e;
        C.gTitleLine = 0.12f * C.titleH;
        C.gCover = 0.6f * e;
        C.coverMaxHalf = 0.5f * (wL - 0.10f);
        C.headHalf = 1.3f * e;
        C.chip = true;
        auto coverSide = [&] {
            float y = C.base;
            if (C.chip) y += 2.0f * C.chipHh + C.gChip;
            y += C.artistH + C.gArtist + C.titleH + C.gCover;
            return C.top - y;
        };
        // Drop order: the chip, then the cover becomes the compact head (the chip back while it fits).
        if (coverSide() < 0.40f) C.chip = false;
        if (coverSide() < 0.40f) {
            C.compactHead = true;
            const float headH = std::max(2.0f * C.headHalf, C.titleH + C.gArtist + C.artistH);
            C.chip = C.top - headH - 0.4f * e >= C.base + 2.0f * C.chipHh;
        }
    } else {
        // Small: the list / lyrics full width above a player bar (cover, title / artist, |< Play >|, the times;
        // the timeline along its top edge).
        const MusicTransportLayout tr0 = placeMusicTransport(0.0f, 0.0f, e, minTarget, 1.9f, 1.6f, 1.6f, 0.0f, false, 1.5f);
        const float pbH = std::max(2.2f * e, 2.0f * tr0.hitR[2] + 0.2f * e);
        S.pbBottom = bB;
        S.pbTop = bB + pbH;
        S.pbCy = 0.5f * (S.pbTop + S.pbBottom);
        const float timesW = 4.6f * 0.8f * e;
        const float pitch = tr0.x[3] - tr0.x[2];
        const float cx = std::min(0.55f, kMusicBodyR - timesW - 0.5f * e - pitch - tr0.hitR[3]);
        S.pbTr = placeMusicTransport(cx, S.pbCy, e, minTarget, 1.9f, 1.6f, 1.6f, 0.0f, false, 1.5f);
        S.pbCoverHalf = 1.0f * e;
        S.pbCoverCx = kMusicBodyL + S.pbCoverHalf;
        S.pbTextL = S.pbCoverCx + S.pbCoverHalf + 0.5f * e;
        S.pbTextR = std::min(S.pbTextL + 1.05f, S.pbTr.left() - 0.4f * e);
        S.pbTitleH = 0.95f * e;
        S.pbArtistH = 0.75f * e;
        const float th = S.pbTitleH + 0.25f * e + S.pbArtistH;
        S.pbTitleY = S.pbCy + 0.5f * th - 0.5f * S.pbTitleH;
        S.pbArtistY = S.pbCy - 0.5f * th + 0.5f * S.pbArtistH;
        MusicTimelineLayout tl = makeMusicTimeline(kMusicBodyL, kMusicBodyR, 0.0f, e, minTarget, 0.5f);
        tl.y = std::max(S.pbTop, S.pbTr.y + S.pbTr.hitR[2]) + std::max(tl.hitHh, tl.knobR);
        tl.timesMode = 2;
        tl.timesY = S.pbCy;
        tl.timesL = S.pbTr.right() + 0.3f * e;  // (the room: never into the >| button's hit circle)
        tl.timesR = kMusicBodyR;
        S.pbTl = tl;
        S.content = {kMusicBodyL, kMusicBodyR, bT, tl.hitTop() + 0.15f * e};
    }
    {
        MusicQueueFlags f;
        f.compact = small;
        f.iconSave = small;
        S.queue = computeMusicQueueLayout(S.content, e, minTarget, f);
        if (!small && musicQueueRowsFit(S.queue) < 4) {
            // Medium: one-line rows when two-line rows give fewer than 4; the one-row source line with icon
            // Save buttons when even those give fewer than 4.
            f.compact = true;
            S.queue = computeMusicQueueLayout(S.content, e, minTarget, f);
            if (musicQueueRowsFit(S.queue) < 4) {
                f.iconSave = true;
                S.queue = computeMusicQueueLayout(S.content, e, minTarget, f);
            }
        }
    }
    S.lyrics = computeMusicLyricsLayout(S.content, e, minTarget);
    return S;
}

// Whether a layout's Queue / Lyrics tabs are useful: Wide / Medium show at least 4 queue items (the Played bar,
// the Now row, "Next up", rows), Small 2, from the scroll that shows the Now row; the lyrics hold the sounding
// line and one more with the Current line pill under them.
inline bool musicScreenListsFit(const MusicScreenLayout& S) {
    if (!S.valid || S.cls == MusicScreenClass::Tiny) return false;
    const int need = S.cls == MusicScreenClass::Small ? 2 : 4;
    MusicQueueState q{20, 3, true, 0};
    q.firstItem = followMusicQueueNow(S.queue, q);
    if (static_cast<int>(placeMusicQueue(S.queue, q).size()) < need) return false;
    const MusicLyricsLayout& L = S.lyrics;
    return L.valid && L.areaTop - L.areaBottom >= L.curH + L.pitch + 2.0f * L.pillHh;
}

// The class for line height `ell` and minimum target `minT`: musicScreenClassFor, then the class must also hold
// its lists (large 1.6 degree targets against small text take room the line count does not see): one that does
// not is passed over for the next smaller one; one roomier than the last frame's `prev` must hold them 8 % past
// (hysteresis).
inline MusicScreenClass musicScreenClassFitted(float ell, float minT, const MusicScreenClass* prev = nullptr) {
    MusicScreenClass c = musicScreenClassFor(ell, prev);
    while (c != MusicScreenClass::Tiny) {
        const float k = (prev && static_cast<int>(c) < static_cast<int>(*prev)) ? 1.0f + kMusicLayoutHysteresis : 1.0f;
        if (musicScreenListsFit(computeMusicScreenLayout(ell * k, minT * k, c))) break;
        c = static_cast<MusicScreenClass>(static_cast<int>(c) + 1);
    }
    return c;
}

// The last layout's class (hysteresis between frames).
struct MusicViewAdaptiveState {
    MusicScreenClass cls = MusicScreenClass::Wide;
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

// A music screen's layout from its real height, the head's distance and the Text Size: the body line height
// ell = max(2 x kTextBody x ts / 1.2, the angle kMusicMinBodyAngleDeg x ts), the minimum target (1.6 degrees),
// the class (with hysteresis against `prev`) and the screen layout.
struct MusicViewLayout {
    MusicScreenClass cls = MusicScreenClass::Wide;
    float minBodyAngleDeg = 0.0f;
    float effectiveBodyH = 0.0f;  // ell
    float minTarget = 0.0f;
    MusicQueueLayout queue;  // = scr.queue (the App's scroll follows it)
    MusicScreenLayout scr;

    MusicViewAdaptiveState adaptiveState() const { return {cls, true}; }
};

inline MusicViewLayout computeMusicViewLayout(float screenHeightM, float distanceM, float uiTextScale,
                                              const MusicViewAdaptiveState* prev = nullptr) {
    MusicViewLayout l;
    const float ts = std::clamp(uiTextScale, 0.85f, 1.75f);
    const float hM = std::max(screenHeightM, 0.05f);
    const float dM = std::max(distanceM, 0.25f);
    l.minBodyAngleDeg = kMusicMinBodyAngleDeg * ts;
    l.effectiveBodyH = std::max(2.0f * uitok::kTextBody * ts / 1.20f,
                                musicAngleDegToModelHeight(l.minBodyAngleDeg, hM, dM));
    l.minTarget = musicAngleDegToModelHeight(1.6f, hM, dM);
    const MusicScreenClass* pc = (prev && prev->valid) ? &prev->cls : nullptr;
    l.cls = musicScreenClassFitted(l.effectiveBodyH, l.minTarget, pc);
    l.scr = computeMusicScreenLayout(l.effectiveBodyH, l.minTarget, l.cls);
    l.queue = l.scr.queue;
    return l;
}

inline MusicViewLayout computeMusicViewLayout(float uiTextScale) {
    return computeMusicViewLayout(kMusicScreenModelH, 3.0f, uiTextScale, nullptr);
}

// The tab a music screen shows: the chosen one, or Now Playing while the screen is too small / far (Tiny).
inline MusicPanelTab musicScreenShownTab(const MusicViewLayout& ml, MusicPanelTab tab) {
    return ml.cls == MusicScreenClass::Tiny ? MusicPanelTab::Now : tab;
}

// The small covers a maximized music screen draws on the tab it shows: the queue rows in view on Queue, the
// Up next card's on Now Playing, none on Lyrics.
struct MusicScreenRowCovers {
    std::vector<int> rows;  // queue rows
    bool upNext = false;
};
inline MusicScreenRowCovers musicScreenRowCovers(const MusicViewLayout& ml, MusicPanelTab tab, const MusicQueueState& s,
                                                 bool hasUpNext) {
    MusicScreenRowCovers out;
    const MusicPanelTab shown = musicScreenShownTab(ml, tab);
    if (shown == MusicPanelTab::Now) out.upNext = hasUpNext && ml.scr.npUpNext;
    if (shown != MusicPanelTab::Queue) return out;
    for (const MusicQueuePlaced& p : placeMusicQueue(ml.scr.queue, s)) {
        if (musicQueueItemIsRow(p.kind)) out.rows.push_back(p.index);
    }
    return out;
}

// What the laser at (mx, my) (model units) is on on a maximized music screen showing `tab`: the header's tabs
// (kMusicHitPanelTabNow / kMusicHitTabQueue / kMusicHitTabLyrics; kMusicHitTabUnavailable for a segment that
// cannot open) and its Minimize button (only when `canMinimize`); the tab's transport (kMusicHitPanelRepeat ..
// kMusicHitPanelShuffle; the player bar has |< Play >| only) and timeline (kMusicHitPanelProgress); on Now
// Playing the volume (kMusicHitPanelMute / kMusicHitPanelVolume) and the Up next card (when `hasUpNext`: the
// card is drawn); on Queue / Lyrics the content (the queue list, or the lyrics with the Current line pill while
// `lyricsFollow`; kMusicHitList elsewhere in it). kMusicHitNone elsewhere.
inline int hitTestMusicScreen(const MusicViewLayout& ml, float mx, float my, const MusicQueueState& s, bool linked,
                              MusicPanelTab tab, bool canMinimize, bool lyricsFollow,
                              bool lyricsOnline = false, bool hasUpNext = true, int lyricsTools = 0) {
    const MusicScreenLayout& S = ml.scr;
    if (!S.valid) return kMusicHitNone;
    if (std::fabs(my - S.barY) <= S.barHh) {
        const int ids[3] = {kMusicHitPanelTabNow, kMusicHitTabQueue, kMusicHitTabLyrics};
        for (int i = 0; i < 3; ++i) {
            if (mx >= S.tabL[i] && mx <= S.tabR[i]) {
                return (i > 0 && ml.cls == MusicScreenClass::Tiny) ? kMusicHitTabUnavailable : ids[i];
            }
        }
        if (canMinimize && std::fabs(mx - S.minCx) <= S.minHw) return kMusicHitMinimize;
        return kMusicHitNone;
    }
    const MusicPanelTab shown = musicScreenShownTab(ml, tab);
    const bool nowTab = shown == MusicPanelTab::Now;
    {
        const MusicTransportLayout& T = S.transport(nowTab);
        const int ids[5] = {kMusicHitPanelRepeat, kMusicHitPanelPrevious, kMusicHitPanelPlay, kMusicHitPanelNext,
                            kMusicHitPanelShuffle};
        for (int i = 0; i < 5; ++i) {
            if (T.shown(i) && std::fabs(mx - T.x[i]) <= T.hitR[i] && std::fabs(my - T.y) <= T.hitR[i]) return ids[i];
        }
        const MusicTimelineLayout& tl = S.timeline(nowTab);
        const float pad = 0.5f * tl.knobR;
        if (tl.valid && my <= tl.hitTop() && my >= tl.hitBottom() && mx >= tl.l - pad && mx <= tl.r + pad) {
            return kMusicHitPanelProgress;
        }
    }
    if (nowTab) {
        if (S.npVolume && std::fabs(my - S.volY) <= S.volHitHh) {
            if (mx >= S.muteL - 0.01f && mx < S.muteR) return kMusicHitPanelMute;
            if (mx >= S.muteR && mx <= S.volBarR + 0.3f * S.ell) return kMusicHitPanelVolume;
        }
        // (Only while the card is drawn: none on the last track with Repeat off.)
        if (S.npUpNext && hasUpNext && mx >= S.upL && mx <= S.upR && my >= S.upBottom && my <= S.upTop) {
            return kMusicHitUpNext;
        }
        return kMusicHitNone;
    }
    const MusicBox& c = S.content;
    if (mx < c.l - 0.02f || mx > c.r + 0.05f || my > c.top || my < c.bottom) return kMusicHitNone;
    const int id = shown == MusicPanelTab::Queue ? hitTestMusicQueue(S.queue, s, mx, my, linked)
                                                 : hitTestMusicLyrics(S.lyrics, mx, my, lyricsFollow, lyricsOnline,
                                                                      lyricsTools);
    return id == kMusicHitNone ? kMusicHitList : id;
}
// 0..1 along the timeline a screen showing `tab` has, at model x.
inline float musicScreenProgressAt(const MusicViewLayout& ml, MusicPanelTab tab, float mx) {
    const MusicTimelineLayout& tl = ml.scr.timeline(musicScreenShownTab(ml, tab) == MusicPanelTab::Now);
    return tl.r > tl.l ? std::clamp((mx - tl.l) / (tl.r - tl.l), 0.0f, 1.0f) : 0.0f;
}
// 0..1 along the Now Playing tab's volume bar at model x.
inline float musicScreenVolumeAt(const MusicViewLayout& ml, float mx) {
    const MusicScreenLayout& S = ml.scr;
    return S.volBarR > S.volBarL ? std::clamp((mx - S.volBarL) / (S.volBarR - S.volBarL), 0.0f, 1.0f) : 0.0f;
}

// ---- The music side panel (docs/concepts/MUSIC_PANEL_CONCEPT.md stage S2) ----
// Background music's panel right of the dock, in its own UI layer: a header with its tabs (Now
// Playing, Queue, Lyrics and, with the music library, Library) and Pin / Maximize / Close, then the tab's body. Sizes are panel-local metres
// (origin = the panel's centre, y up); the Queue / Lyrics tabs draw the queue list and the lyrics in the
// screen's look (computeMusicQueuePanelLayout, computeMusicLyricsPanelLayout).

constexpr float kMusicPanelHalfW = 0.32f;        // (gfx/dock_layout.hpp: kMusicPanelW / 2)
constexpr float kMusicPanelHalfH = 0.46f;        // (kMusicPanelH / 2)

struct MusicPanelLayout {
    float hw = kMusicPanelHalfW;
    float hh = kMusicPanelHalfH;
    // Header (R1 / R2): one segmented tab well (the hit areas touch, the segments are drawn tabGap inset), then
    // Keep visible (the pin) / Maximize / Close, a divider under it. Every tab has its icon with its word under
    // it (owner 2026-12-23: icons alone were hard to tell apart), as wide as its word asks for.
    float headerY = 0.401f;
    float tabHh = 0.043f;
    float tabHitPad = 0.004f;
    float tabWellL = -0.306f, tabWellR = 0.116f;
    int tabs = 0;  // how many of them are used (musicPanelTabCount)
    float tabL[kMusicPanelTabs] = {};
    float tabR[kMusicPanelTabs] = {};
    float tabGap = 0.003f;
    float tabIconHs = uitok::kIconM;  // half the icon's size
    float tabIconY = 0.0f, tabLabelY = 0.0f;
    float tabLabelPad = 0.010f;
    float tabLabelH = 0.0f;  // line height of the tab labels (shrunk to fit by the renderer)
    float headerBtnX[3] = {0.151f, 0.213f, 0.275f};  // Keep visible, Maximize, Close
    float headerBtnR = 0.028f;
    float headerBtnHitR = 0.031f;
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

// The side panel's notice pill in up to two lines: split after "reason: " (the advice capitalized as a
// sentence of its own), so "All 3 screens are in use: close one ..." reads at panel size without shrinking.
inline std::vector<std::string> musicPanelNoticeLines(const std::string& text) {
    const std::size_t c = text.find(": ");
    if (c == std::string::npos || c == 0 || c + 2 >= text.size()) return {text};
    std::string second = text.substr(c + 2);
    if (second[0] >= 'a' && second[0] <= 'z') second[0] = static_cast<char>(second[0] - 'a' + 'A');
    return {text.substr(0, c), second};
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
    // (The rows a step under the panel's other text: the column is narrow, long titles were cut off early.)
    L.titleH = uitok::kTextSecondary * ts;
    L.artistH = uitok::kTextCaption * ts;
    L.captionH = uitok::kTextCaption * ts;
    L.nameH = uitok::kTextBody * ts;
    L.infoH = uitok::kTextCaption * ts;
    L.labelH = uitok::kTextBody * ts;
    L.left = -0.304f;
    L.right = 0.304f;
    L.scrollX = 0.312f;
    L.scrollHw = 0.0025f;
    // The source line under the header (whose tab well ends at y 0.358, its divider at 0.351).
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

// The whole panel at a Text Size (the panel is a fixed physical size: `distanceM`, the Menu Distance, does not
// change it).
inline MusicPanelLayout computeMusicPanelLayout(float distanceM, float uiTextScale, int tabs = musicPanelTabCount()) {
    (void)distanceM;
    MusicPanelLayout p;
    const float ts = std::clamp(uiTextScale, 0.85f, 1.75f);
    p.tabs = std::clamp(tabs, 1, kMusicPanelTabs);
    // (Caption, capped at the 140 % size: the words have to fit their tabs, ui_color_test.)
    p.tabLabelH = uitok::kTextCaption * std::min(ts, 1.40f);
    {
        // The words' widths in label heights (heading face) with their padding; what is left of the well, or
        // missing, is shared out.
        const float chars[kMusicPanelTabs] = {p.tabs >= kMusicPanelTabs ? 3.4f : 5.6f, 2.9f, 3.0f, 3.2f};
        const float pad = p.tabLabelPad + 2.0f * p.tabGap;
        float words = 0.0f;
        for (int i = 0; i < p.tabs; ++i) words += chars[i] * p.tabLabelH;
        const float n = static_cast<float>(p.tabs);
        const float room = p.tabWellR - p.tabWellL - n * pad;
        const float k = std::min(1.0f, room / words);
        const float extra = std::max(0.0f, room - words) / n;
        float x = p.tabWellL;
        for (int i = 0; i < p.tabs; ++i) {
            p.tabL[i] = x;
            x += chars[i] * p.tabLabelH * k + pad + extra;
            p.tabR[i] = x;
        }
    }
    {
        // Icon over word, together centred in the tab (the word's letters fill some 0.8 of its line).
        const float word = 0.8f * p.tabLabelH, gapY = 0.005f;
        const float top = p.headerY + 0.5f * (2.0f * p.tabIconHs + gapY + word);
        p.tabIconY = top - p.tabIconHs;
        p.tabLabelY = top - 2.0f * p.tabIconHs - gapY - 0.5f * word;
    }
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
    p.queue = computeMusicQueuePanelLayout(ts);
    p.lyrics = computeMusicLyricsPanelLayout(ts, p.dividerY, p.hh);
    return p;
}

// What the laser at panel-local (px, py) metres is on. Queue: the queue list (hitTestMusicQueue with the
// queue's state); Lyrics: the lyric body in model units; `linked`: the queue is a saved playlist.
// Returns kMusicHitNone outside the panel, kMusicHitPanelBody on its bare surface.
inline int hitTestMusicPanel(const MusicPanelLayout& p, MusicPanelTab tab, float px, float py,
                             const MusicQueueState& queue, bool linked, bool lyricsFollow = false,
                             bool lyricsOnline = false, int lyricsTools = 0) {
    if (std::fabs(px) > p.hw || std::fabs(py) > p.hh) return kMusicHitNone;
    // Header: tabs (their hit areas touch), then the round buttons.
    if (std::fabs(py - p.headerY) <= p.tabHh + p.tabHitPad) {
        for (int i = 0; i < p.tabs; ++i) {
            if (px >= p.tabL[i] && px <= p.tabR[i]) return kMusicPanelTabIds[i];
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
        const int id = hitTestMusicLyrics(p.lyrics, px, py, lyricsFollow, lyricsOnline, lyricsTools);
        return id == kMusicHitNone ? kMusicHitPanelBody : id;
    }
    if (tab == MusicPanelTab::Library) return kMusicHitPanelBody;  // (its page knows: musiclib::Frame::hitAt)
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

// ---- Smooth synced lyrics (lyrics plan 2026-12-21, section 3) ----
// The view is a pure function of the lyric time t (seconds): the fractional line index P(t) held at the
// eye position (line k centred at P = k). Each line's move is centred on its start, lasts
// D_k = clamp(0.6 (t_k - t_k-1), 0.18, 0.55) s (lyricMoveDuration) and eases with smootherstep (no speed jump at either end), so
// a pause freezes it mid-move, a frame drop cannot make it jump, and nothing needs resetting. Pure: tested
// headless (music_test).
constexpr double kLyricMoveMin = 0.18, kLyricMoveMax = 0.55;
constexpr double kLyricEmphLead = 0.08, kLyricEmphFade = 0.22;  // the highlight: from 80 ms before a line, 220 ms
constexpr float kLyricStickLinesPerSec = 7.0f;                   // the stick at full tilt (free view)
constexpr double kLyricAutoReturnSec = 8.0;                      // a free view goes back to the song after this
constexpr double kLyricGapDotsSec = 4.0;                         // an empty timed line this long shows dots
constexpr float kLyricJumpLines = 1.5f;                          // a bigger change in one frame is a jump
constexpr double kLyricTimeJumpSec = 0.1;                        // ... as is the lyric time moving this much
                                                                 // more (or less) than the frame time
constexpr float kLyricJumpCap = 3.0f;                            // ... which slides in over at most 3 lines
constexpr double kLyricFadeInSec = 0.2;                          // new lyrics fade in (no slide)

inline double lyricSmootherstep(double u) {
    u = std::clamp(u, 0.0, 1.0);
    return u * u * u * (u * (6.0 * u - 15.0) + 10.0);
}
inline double lyricSmoothstep(double x) {
    x = std::clamp(x, 0.0, 1.0);
    return x * x * (3.0 - 2.0 * x);
}
// Line k's move duration (k = 0: the shortest): clamp(0.6 gap before, 0.18, 0.55), and never longer than
// the gaps on either side, so two moves never overlap (the plan's formula alone would let a long gap
// followed by a very short one overlap, a jump in the view).
inline double lyricMoveDuration(const std::vector<double>& times, int k) {
    const int n = static_cast<int>(times.size());
    if (k <= 0 || k >= n) return kLyricMoveMin;
    const double before = times[static_cast<std::size_t>(k)] - times[static_cast<std::size_t>(k - 1)];
    double d = std::clamp(0.6 * before, kLyricMoveMin, kLyricMoveMax);
    d = std::min(d, before);
    if (k + 1 < n) d = std::min(d, times[static_cast<std::size_t>(k + 1)] - times[static_cast<std::size_t>(k)]);
    return std::max(d, 1e-3);
}
// P(t): 0 before the first move, n - 1 after the last; continuous and never decreasing in t.
inline double lyricScrollTarget(const std::vector<double>& times, double t) {
    const int n = static_cast<int>(times.size());
    if (n <= 1) return 0.0;
    // The last line k >= 1 whose move has started (s_k = t_k - D_k / 2 <= t). The moves never overlap
    // (lyricMoveDuration keeps each within the gaps around it), so the s_k increase: a binary search.
    int lo = 1, hi = n - 1, k = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const double sk = times[static_cast<std::size_t>(mid)] - 0.5 * lyricMoveDuration(times, mid);
        if (sk <= t) {
            k = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    if (k == 0) return 0.0;
    const double d = lyricMoveDuration(times, k);
    const double sk = times[static_cast<std::size_t>(k)] - 0.5 * d;
    return static_cast<double>(k - 1) + lyricSmootherstep((t - sk) / d);
}
// Whether a move is running at t (0 < u < 1 for some line).
inline bool lyricScrollMoving(const std::vector<double>& times, double t) {
    const double p = lyricScrollTarget(times, t);
    const double f = p - std::floor(p);
    return f > 1e-6 && f < 1.0 - 1e-6;
}
// The highlight's rise for line k at t: 0 -> 1 from kLyricEmphLead before its start over kLyricEmphFade.
inline double lyricEmphasisIn(const std::vector<double>& times, int k, double t) {
    if (k < 0 || k >= static_cast<int>(times.size())) return 0.0;
    return lyricSmoothstep((t - (times[static_cast<std::size_t>(k)] - kLyricEmphLead)) / kLyricEmphFade);
}
// Line k's emphasis (0..1): it rises with its singing and hands over to the next line as that one rises.
// The sum over all lines is <= 1. `empty` (optional, per line: an empty timed line, an instrumental break)
// passes such a line's emphasis back to the line before it at half strength, so the eye keeps its place.
inline float lyricEmphasis(const std::vector<double>& times, int k, double t, const std::vector<char>* empty = nullptr) {
    const int n = static_cast<int>(times.size());
    auto own = [&](int j) { return lyricEmphasisIn(times, j, t) * (1.0 - lyricEmphasisIn(times, j + 1, t)); };
    if (k < 0 || k >= n) return 0.0f;
    auto isEmpty = [&](int j) { return empty && j >= 0 && j < static_cast<int>(empty->size()) && (*empty)[static_cast<std::size_t>(j)]; };
    if (isEmpty(k)) return 0.0f;
    double e = own(k);
    if (k + 1 < n && isEmpty(k + 1)) e += 0.5 * own(k + 1);
    return static_cast<float>(std::clamp(e, 0.0, 1.0));
}
// Whether any highlight is fading at t (a line's rise is under way).
inline bool lyricEmphasisFading(const std::vector<double>& times, double t) {
    const int n = static_cast<int>(times.size());
    if (n == 0) return false;
    // The line whose rise window holds t: the last k with t_k - lead <= t.
    auto it = std::upper_bound(times.begin(), times.end(), t + kLyricEmphLead);
    const int k = static_cast<int>(it - times.begin()) - 1;
    if (k < 0) return false;
    const double x = (t - (times[static_cast<std::size_t>(k)] - kLyricEmphLead)) / kLyricEmphFade;
    return x > 0.0 && x < 1.0;
}
// The brightness of a line `dist` lines (fractional) from the held one: today's steps {1, .72, .46, .28, .16}
// interpolated.
inline float lyricFadeAt(float dist) {
    static constexpr float kFade[5] = {1.0f, 0.72f, 0.46f, 0.28f, 0.16f};
    dist = std::fabs(dist);
    if (dist >= 4.0f) return kFade[4];
    const int i = static_cast<int>(dist);
    const float f = dist - static_cast<float>(i);
    return kFade[i] + (kFade[std::min(i + 1, 4)] - kFade[i]) * f;
}

// A critically damped spring offset (lines) laid over P(t) after a jump (a seek, the Current line pill, a
// clock re-sync): no overshoot; omega 18 rad/s, so a capped 3-line jump is within 0.02 line after 0.4 s
// (the plan's omega 14 needs 0.51 s for that). step() is the exact solution for dt.
struct LyricSpring {
    float o = 0.0f, v = 0.0f;
    static constexpr float kOmega = 18.0f;
    void step(float dt) {
        dt = std::clamp(dt, 0.0f, 0.1f);
        const float e = std::exp(-kOmega * dt);
        const float c = v + kOmega * o;
        const float no = (o + c * dt) * e;
        const float nv = (v - kOmega * c * dt) * e;
        o = no;
        v = nv;
        if (std::fabs(o) < 0.002f && std::fabs(v) < 0.01f) o = v = 0.0f;
    }
    // The view was at `from` and must now show `to`: it slides there (from at most kLyricJumpCap lines away).
    void kick(float from, float to) { o = std::clamp(from - to, -kLyricJumpCap, kLyricJumpCap); }
    bool settled() const { return o == 0.0f && v == 0.0f; }
};

// The per-view state of the smooth lyrics (the App keeps one per music view).
struct LyricScrollState {
    uint64_t content = 0;  // the lyrics it was made for (0: none yet)
    bool init = false;
    float lastP = 0.0f;
    float displayed = 0.0f;
    LyricSpring spring;
    bool free = false;      // the user scrolled away: the view holds `anchor`, the song does not move it
    float anchor = 0.0f;
    double sinceStick = 0.0;  // counted only while the lyric time moves (a paused song keeps the free view)
    double fade = 1.0;      // the fade-in's progress (0..1)
    double lastT = 0.0;     // the last frame's lyric time
};
struct LyricScrollFrame {
    float displayed = 0.0f;  // the fractional line held at the eye position
    float alpha = 1.0f;      // the block's fade-in
    bool pill = false;       // the "Current line" pill shows
    bool animating = false;  // something moves (the side panel redraws this frame)
};
// One frame of the smooth lyrics: `times` the lines' starts, `t` the lyric time, `dt` the frame time,
// `content` the lyrics' identity (a change starts again with a fade-in), `stickLines` how far the stick
// moved the view this frame (+ = later lines), `follow` the Current line pill (or a reset) was asked for.
inline LyricScrollFrame stepLyricScroll(LyricScrollState& s, const std::vector<double>& times, double t, double dt,
                                        uint64_t content, float stickLines, bool follow) {
    LyricScrollFrame f;
    const int n = static_cast<int>(times.size());
    const float maxLine = static_cast<float>(std::max(0, n - 1));
    const float P = static_cast<float>(lyricScrollTarget(times, t));
    const double frameDt = std::max(0.0, dt);
    dt = std::clamp(dt, 0.0, 0.1);
    if (!s.init || s.content != content) {
        s = LyricScrollState{};
        s.init = true;
        s.content = content;
        s.fade = 0.0;
        s.lastP = P;
        s.displayed = P;
        s.lastT = t;
    }
    // A step of the lyric time that playback does not explain (a seek, a timing nudge, a clock re-sync, a
    // hitch): the view slides over it, however small (a nudge near a line start moves P a whole line).
    const double tStep = t - s.lastT;
    const bool timeJump = std::fabs(tStep - frameDt) > kLyricTimeJumpSec && std::fabs(tStep) > 1e-9;
    const bool timeMoves = std::fabs(tStep) > 1e-9;
    const bool fading = s.fade < 1.0;
    s.fade = std::min(1.0, s.fade + dt / kLyricFadeInSec);
    bool input = false;
    if (stickLines != 0.0f && n > 0) {
        if (!s.free) {
            s.free = true;
            s.anchor = s.displayed;
            s.spring = {};
        }
        s.anchor = std::clamp(s.anchor + stickLines, 0.0f, maxLine);
        s.sinceStick = 0.0;
        input = true;
    }
    if (s.free) {
        if (timeMoves) s.sinceStick += dt;
        if (follow || s.sinceStick >= kLyricAutoReturnSec) {
            s.free = false;
            s.spring = {};
            s.spring.kick(s.anchor, P);
        }
    }
    if (s.free) {
        s.displayed = s.anchor;
    } else {
        if ((timeJump && P != s.lastP) || std::fabs(P - s.lastP) > kLyricJumpLines) {
            // A jump: one short slide from where the view was (none while new lyrics fade in).
            if (fading) s.spring = {};
            else s.spring.kick(s.displayed, P);
        }
        s.spring.step(static_cast<float>(dt));
        s.displayed = std::clamp(P + s.spring.o, 0.0f, maxLine);
    }
    s.lastP = P;
    s.lastT = t;
    f.displayed = s.displayed;
    f.alpha = static_cast<float>(lyricSmoothstep(s.fade));
    f.pill = s.free && std::fabs(s.anchor - P) > 0.5f;
    f.animating = fading || input || !s.spring.settled() || (!s.free && lyricScrollMoving(times, t)) ||
                  lyricEmphasisFading(times, t);
    return f;
}

// The timing nudge's steps (lyrics plan 2.3): +-0.5 s a press, +-10 s at most; + = the lines come later.
constexpr int kLyricNudgeStepMs = 500;
inline int lyricNudgeAfter(int nudgeMs, int steps) {
    return std::clamp(nudgeMs + steps * kLyricNudgeStepMs, -10000, 10000);
}
// "+0.5 s", "-1.0 s", "0.0 s".
inline std::string lyricNudgeLabel(int nudgeMs) {
    const int a = std::abs(nudgeMs);
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%s%d.%d s", nudgeMs > 0 ? "+" : nudgeMs < 0 ? "-" : "", a / 1000, (a % 1000) / 100);
    return buf;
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
