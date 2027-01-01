#pragma once

#include "gfx/vulkan_renderer.hpp"
#include "xr/passthrough_blend.hpp"
#include "xr/xr_context.hpp"
#include "xr/render_model.hpp"

#ifdef PIXELVR_HAVE_MEDIA
#include "app/clip_engine.hpp"
#include "app/music_index.hpp"
#include "app/music_library_view.hpp"
#include "app/music_playlists.hpp"
#include "app/music_row_covers.hpp"
#include "media/lyrics_online.hpp"
#include "media/media_engine.hpp"
#ifdef PIXELVR_ENABLE_DEPTH3D
#include "media/depth3d.hpp"
#include "media/depth3d_still.hpp"
#endif
#include "media/scrub_preview.hpp"
#include "media/subtitle_sources.hpp"
#endif
#include "util/stall_watchdog.hpp"

#ifdef PIXELVR_HAVE_FREETYPE
#include "ui/browser.hpp"
#include "ui/downloads_model.hpp"
#include "ui/thumbnail_cache.hpp"
#endif

#include "ui/settings_menu.hpp"
#include "ui/laser_focus.hpp"
#include "app/playback_memory.hpp"
#include "app/browser_host.hpp"
#include "app/chromium_installer.hpp"
#include "app/music_queue.hpp"
#include "app/playlist_store.hpp"
#include "app/filmstrip.hpp"
#include "app/folder_media.hpp"
#include "app/frame_step_repeat.hpp"
#include "app/look_around.hpp"
#include "app/picture_job.hpp"
#include "app/picture_orientation.hpp"
#include "app/screen_join.hpp"
#include "app/slideshow.hpp"
#include "plugins/plugin_host.hpp"
#include "plugins/plugin_repo.hpp"
#include "media/letterbox.hpp"
#include "net/smb_credentials.hpp"
#include "util/one_euro.hpp"
#include "util/power_monitor.hpp"
#include "xr/vr_app_manifest.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <functional>
#include <future>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace pixelvr {

// Owns the top-level objects and runs the frame loop. Later phases add the
// scene, UI, and media sources here.
class App {
public:
    App();
    ~App();
    bool init(const std::string& mediaPath = "");
    int run();
    void requestExit() { exitRequested_ = true; }
    // pixelvr --bench <script>: run a fixed sequence of steps (see App::updateBench) with the Power
    // Log on, then quit. Set before run().
    void setBenchScript(const std::string& path) { benchScriptPath_ = path; }

private:
    friend struct MusicAppTest;
    friend struct Depth3DAppTest;

    // Declaration order matters for teardown: the XR session (xr_) must be
    // destroyed before the Vulkan device (renderer_), so renderer_ is declared
    // first and therefore destroyed last.
    VulkanRenderer renderer_;
    XrContext xr_;
    RenderModelSystem renderModels_;
    bool exitRequested_ = false;
    std::chrono::steady_clock::time_point closeT0_{};  // run() has ended: the members are taken down now (~App logs)

    // Transport HUD auto-hide timer.
    std::chrono::steady_clock::time_point uiUntil_{};
    // Frame timing for continuous seek (F4).
    std::chrono::steady_clock::time_point lastFrameTime_{};

    // Controller activity: auto-hide the laser, models and controls when the
    // user holds the controllers still for a few seconds.
    std::chrono::steady_clock::time_point lastControllerActivity_{};
    float activityAnchorPos_[2][3] = {{0, 0, 0}, {0, 0, 0}};
    float activityAnchorOrient_[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    bool activityAnchorValid_[2] = {false, false};
    bool seekStepArmed_ = true;  // right-stick +/-30s debounce
    bool navArmed_ = true;       // menu nav: armed for the next stick press
    std::chrono::steady_clock::time_point navNextRepeat_{};  // nav auto-repeat
    bool navArmedX_ = true;      // horizontal grid nav
    std::chrono::steady_clock::time_point navNextRepeatX_{};
    bool scrubbing_ = false;     // dragging the timeline / stick-scrubbing
    double scrubTarget_ = 0.0;   // pending scrub position (seconds)
    int scrubClipSlot_ = -1;          // a slideshow clip's timeline drag: the screen and the clip
    uint32_t scrubClipSerial_ = 0;    // (ScreenState::picClipSerial) it started on
    // Web screens only: after a scrub commits, the bar keeps showing the target
    // until the page reports a time near it (its time trails the seek). Any other
    // seek clears it (curSeek / curSeekRelative). -1 = no hold.
    double scrubHoldPos_ = -1.0;
    int scrubHoldScreen_ = -1;
    std::chrono::steady_clock::time_point scrubHoldUntil_{};
    std::chrono::steady_clock::time_point perfLastLog_{};
    int perfFrames_ = 0;
    uint64_t perfLastDecoded_ = 0;

    // Place the screen in front of the user on the first valid head pose.
    bool didInitialRecenter_ = false;
    bool controllerModelLoaded_[2] = {false, false};  // glTF model uploaded per hand
    // Local grip->render-model-space correction per hand so each model sits
    // exactly where the runtime renders it.
    bool modelCorrValid_[2] = {false, false};
    float modelCorrPos_[2][3] = {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}};
    float modelCorrQuat_[2][4] = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}};
    // Background download status line: shown while active and briefly after a
    // download finishes (so success/failure is visible with the browser closed).
    std::chrono::steady_clock::time_point downloadToast_{};
    std::string downloadToastText_;
    // Pending folder-download confirmation (SMB): uri + display name.
    std::string pendingDlName_;
    // Folder download waiting for its answer in the shared confirm dialog (action menu page 2).
    bool confirmFolderDl_ = false;
    // The Delete question for an SMB folder: the folder is checked for links first (Browser::
    // startDeleteCheck); the text follows the check each frame, Yes waits for it, closing cancels it.
    bool confirmNetDelete_ = false;
    std::string netDeleteLabel_;
    // The shared two-button dialog with any question: `onYes` runs when the first button is chosen,
    // `onNo` when it is cancelled (B, the second button, or the dialog going away unseen).
    // Asked from another dialog, its Cancel (and B) goes back to that dialog.
    void askConfirm(const std::string& title, const std::string& text, const std::string& yesLabel,
                    std::function<void()> onYes, const std::string& noLabel = "Cancel",
                    std::function<void()> onNo = nullptr);
    std::function<void()> confirmYes_;
    std::function<void()> confirmNo_;
    // A Choice page's answer callback (-1: cancelled) and the frame serial it was shown at (the same
    // unseen-answer guard as a Confirm page's).
    std::function<void(int)> choicePicked_;
    uint64_t choiceShownSerial_ = 0;
    // Frame serials against a question answering itself unseen: a dialog shown earlier in the same
    // frame loop iteration (a decoder gave up in updateStalls, before the input phase) must not be
    // answered by the press that this frame still delivers.
    uint64_t inputFrameSerial_ = 0;
    uint64_t confirmShownSerial_ = 0;
    void askShortcutDelete(int idx);  // Settings > Files & Web > Shortcuts: asks, then deletes
    // Settings: a choice whose options do not fit its card opens this dialog (menupage::SettingPicker);
    // the pick is applied like a click on that option (settingsPickedAct_, the settings input block).
    void openSettingPicker();
    SettingsMenu::Action settingPickerRowAction_ = SettingsMenu::Action::None;
    SettingsMenu::Action settingsPickedAct_ = SettingsMenu::Action::None;
    void askPluginDelete(int idx);    // Settings > Plugins & Logs: asks, then removes the plugin
    std::string folderDlPath_;
    bool downloadsWindow_ = false;  // downloads list window toggled from the bar
    bool dlWasActive_ = false;      // edge detect: auto-open the window on start
    bool hudDismissed_ = false;     // manually dismissed player controls / HUD
    std::chrono::steady_clock::time_point hudDismissTime_{}; // timestamp of manual dismissal
    void dismissHud(const XrInputState& in, std::chrono::steady_clock::time_point nowT);
    // Low-pass smoothed model pose per hand (the raw hand pose jitters; the
    // system's own controller model is visibly smoothed).
    bool modelSmoothInit_[2] = {false, false};
    float modelSmoothPos_[2][3] = {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}};
    float modelSmoothQuat_[2][4] = {{0.0f, 0.0f, 0.0f, 1.0f},
                                    {0.0f, 0.0f, 0.0f, 1.0f}};

    // Debug statistics (recomputed a few times per second).
    std::chrono::steady_clock::time_point lastStatsUpdate_{};
    int statsFrameAccum_ = 0;
    uint64_t statsLastDecoded_ = 0;
    double decFpsEma_ = 0.0;  // smoothed decode fps (the raw window is bursty)
    unsigned long long cpuPrevIdle_ = 0;
    unsigned long long cpuPrevTotal_ = 0;
    std::vector<std::string> statsLines_;
    void updateStats();

    // "Free Decoder": Steam's web helper held the hardware decoder, the user agreed to end it.
    // The helper is ended on a background thread (it can take a second); then the video reopens
    // where it was, now with the hardware decoder.
    struct DecoderFree {
        std::shared_ptr<std::atomic<int>> state;  // 0 running, 1 freed, 2 failed
        int slot = 0;
        std::string path;
    };
    std::optional<DecoderFree> decoderFree_;
    std::string decoderFreeAskedPath_;   // asked / freed for this file: not again right after
    std::chrono::steady_clock::time_point decoderFreeAskedAt_{};
    // `refused`: nothing can be shown (the decoder gave up) - the text says the video cannot play
    // until the decoder is free; otherwise it would only stutter (software decoding).
    void askFreeDecoder(int slot, bool refused);
    void pollDecoderFree();
    // Focus: the user's own shift of the two eye pictures (grip + stick up / down in a 3D 180 / 360
    // video; degrees, + = the picture farther). Reset per video. The stick Y read while the grip
    // is held (the vault combo gate clears the sticks, so it is kept before that).
    float manualFocusDeg_ = 0.0f;
    float focusStickY_ = 0.0f;
    static constexpr float kFocusGripValue = 0.3f;  // a light grip press (analog value) counts
    bool focusGripHeld_ = false;                    // (for the "Focus grip released" log line)
    float focusGripMaxStick_ = 0.0f;
    float focusGripStartDeg_ = 0.0f;
    static constexpr float kManualFocusMinDeg = -6.0f;
    static constexpr float kManualFocusMaxDeg = 20.0f;
    void updateStereoShift();  // applies manualFocusDeg_ (only for a stereo 3D 180 / 360 video on slot 0)
    int64_t colorFormat_ = 0;
#ifdef PIXELVR_ENABLE_DEPTH3D
    bool depth3dPreferVulkan_ = false;
    bool depth3dModelPresent_ = false;
    bool depth3dLoadFailed_ = false;
    bool depth3dPanelOpen_ = false;        // dock tuning panel, opened from the 3D pill gear
    std::string depth3dPanelMediaPath_;
    int depth3dTuningDragSlider_ = -1;     // active dragged slider (-1 = none)
    bool depth3dTuningDragDirty_ = false;  // true while a drag changed a slider (saved on release)
    Depth3DModelStamp depth3dModelStamp_{};
    Depth3DModelStamp depth3dFailedStamp_{};
    std::chrono::steady_clock::time_point depth3dLastModelCheck_{};
    std::string depth3dModelParam_;
    std::string depth3dUserModelParam_;    // where the user's own model would be
    bool depth3dModelSeen_ = false;        // the files were there at some time in this run
    Depth3DScreenOwnership depth3dOwnership_{};
#ifdef PIXELVR_HAVE_MEDIA
    std::unique_ptr<Depth3DWorker> depth3dWorker_;
#endif
    uint64_t depth3dPerfCount_ = 0;
    double depth3dPerfDepthMs_ = 0.0;
    double depth3dPerfUploadMs_ = 0.0;
    void refreshDepth3dModelStatus(std::chrono::steady_clock::time_point now, bool force = false);
    bool depth3dEffectiveEnabled() const;
    Depth3DParams depth3dEffectiveParams() const;
    bool depth3dModelUsable() const;
    // The user's own model is in use, or was until its files went away. (Never there: no model at all.)
    bool depth3dUserModelInUse() const { return depth3dModelSeen_ && depth3dModelParam_ == depth3dUserModelParam_; }
    bool depth3dEligibleForScreen(int slot) const;
    bool depth3dReopeningScreen(int slot) const;
    // A slideshow that showed a clip in 3D keeps the worker while a picture is up or the next slide loads.
    bool depth3dHeldBySlideshow(int slot) const;
    // The last frame of a slideshow's clip is still on show, its engine is gone (the next slide loads, or the
    // clip's decoder gave up): the frame stays as it is, in 3D or not.
    bool depth3dClipFrameHeld(int slot) const;
    void resetDepth3DInput(int slot);
    void releaseIneligibleDepth3DOwner();
    bool updateDepth3DScreen(int slot, float dt, const Depth3DParams& params);
    bool depth3dDockToggleActive() const;
    void toggleDepth3D();
    void syncDepth3DPreference();
    // What the dock's 3D pill works on: None = no pill, Still = this picture (its own setting), Clip = a video.
    Depth3DSlide depth3dDockMode(int slot) const;
    void toggleDepth3DPictures();
    void toggleDepth3DPanel();
    std::string depth3dPanelMedia() const;  // what the tuning panel was opened for (it closes with it)
#ifdef PIXELVR_HAVE_MEDIA
    bool ensureDepth3DWorker();             // false: the model does not load
    void depth3dNoteSeek(int slot, const MediaEngine& engine);
    void depth3dFeedEngine(int slot, MediaEngine& engine, const Depth3DParams& params,
                           std::chrono::steady_clock::time_point now);
    void depth3dTakeMap(int slot, float smoothing);
    void depth3dSubmitFrame(int slot, std::chrono::steady_clock::time_point now);
    std::shared_ptr<const Nv12Frame> depth3dNextInput(int slot);  // null: the frame on show was sent already
    void depth3dDropHeldFrame(int slot);                          // once it cannot be shown again
#endif
    // Still pictures (docs/2D_TO_3D_PROTOTYPE.md, "Pictures"): one map each, made on the depth worker.
    Depth3DStillCache pictureDepthMaps_;
    uint64_t pictureDepthJob_ = 0;       // id of the map being made (0 = none)
    uint64_t pictureDepthJobs_ = 0;
    std::string pictureDepthJobKey_;
    int pictureDepthIdleFrames_ = 0;     // frames since the worker went idle without a map for that job
    static std::string pictureDepthKey(const std::string& path, const DecodedPicture& picture);
    void updatePictureDepth(float dt);
    void forgetPictureDepth();
#endif
    // Menu nav stick auto-repeat: -1/+1 to step (initial press + hold), else 0.
    int navStep(float axisY, std::chrono::steady_clock::time_point now);
    int navStepX(float axisX, std::chrono::steady_clock::time_point now);
    // Up / down hold: when the current hold began, and whether the last step was its first one
    // (the file list leaves for the rail / header only on a fresh press, and pages through after 1.5 s).
    std::chrono::steady_clock::time_point navHoldStart_{};
    bool navLastStepFirst_ = false;
    bool navHeldLong(std::chrono::steady_clock::time_point now) const {
        return !navArmed_ && now - navHoldStart_ >= std::chrono::milliseconds(1500);
    }
    // Laser or buttons: who moves the highlight in lists right now ("last input wins").
    LaserFocus laserFocus_;
    uint64_t laserFocusPageKey_ = 0;  // which page / dialog / folder was up last frame (a new one holds the focus)
    std::string laserFocusLocation_;
    void updateLaserFocus(const XrInputState& in);
    StickOwner hubStick_;  // the hub's or the music panel's beside it

    // Button navigation feedback (app/hub_nav.cpp), the same on every menu screen without each
    // screen doing anything: a light tick when a D-pad / stick step moved the focus, a short double
    // tick when it hit the end, and for A the click ring on the focused element plus one standard
    // tick. Screens only have to step with navStep / navStepX and keep their selection in the
    // renderer (see VulkanRenderer::focusedElementCentre).
    bool navStepFired_ = false;  // navStep / navStepX stepped this frame
    std::vector<int> navBefore_;  // the focus before this frame's menu input
    bool navEndTickPending_ = false;
    std::chrono::steady_clock::time_point navEndTickAt_{};
    std::vector<int> navFocusSnapshot() const;
    int navHand() const;          // the hand the ticks go to: the laser hand (one controller: that one)
    void navFocusTick();          // a focus move (hover strength, only with Rumble in Menus on)
    void navEndTick();            // a step at the end of a list (two short ticks)
    void navActivateTick();       // A / trigger acted on something
    // At the start of the menu input: the press ring (laser target or focused element) and tick.
    void navFeedbackBegin(const XrInputState& in, std::chrono::steady_clock::time_point now);
    // After the menu input: the focus tick / end tick for this frame's steps.
    void navFeedbackEnd();

    // Hub focus zones: the rail and (Files) the header row, reached with the D-pad / stick at the
    // content's edge (Left in the first column = rail, Up in the top row = header), Up / Down /
    // Left / Right inside them, A presses, Right / Down / B go back into the content. The page
    // decides where its edge is (moveBrowserFocus, SettingsMenu's section list) and then calls
    // hubNavLeaveContent. Settings' section list is that page's part of the rail: the hub's rail
    // focus hands over to it when it reaches a section entry.
    static constexpr int kNavEdgeNone = 0, kNavEdgeLeft = 1, kNavEdgeUp = 2;
    void hubNavLeaveContent(int edge);
    void takeSettingsRailExit();  // a step off Settings' section list: onto the hub's tabs / Lock Vault
    int hubNavZone_ = 0;     // VulkanRenderer::kNavContent / kNavRail / kNavHeader / kNavCrumb
    int hubNavId_ = -1;      // rail hover id, header button id or crumb index
    int hubNavHoverSeen_ = -1;   // the laser's rail item last frame (a new one moves the focus)
    int hubNavPage_ = -1;        // the tab shown last frame (0 Files, 1 Downloads, 2 Settings)
    // The rail / header used this frame's stick: navStep / navStepX give the content nothing (and
    // keep their repeat state, so a held push does not step again at once). Cleared each frame.
    bool navStickOwned_ = false;
    int headerPress_ = -1;   // A on a header button this frame (read where the laser's clicks are)
    int crumbPress_ = -1;    // ... on a path part
    std::vector<int> railNavItems() const;    // rail hover ids top to bottom
    std::vector<int> headerNavItems() const;  // Files header button ids left to right
    int railEntryId() const;                  // where the focus lands on the rail
    // Moves the focus between zones and inside the rail / header; returns the rail item A pressed
    // (-1 = none). Consumes the stick while the focus is outside the content.
    int updateHubNav(XrInputState& in, std::chrono::steady_clock::time_point now, int sbHover, bool hubActive);
    bool hubNavBack(XrInputState& in);  // B with the focus on the rail / header: back into the content

    // Downloads tab with buttons: a focused row (D-pad / stick up / down, the laser moving onto a
    // row), A = its main action, Y = its Options menu. A folder's row opens its files (Right / the
    // arrow, Left closes). Stopping a transfer asks first.
    int dlFocus_ = -1;            // index into the rows given to the renderer
    std::string dlFocusUri_;      // ... and which job that is (indexes move when jobs go)
    std::string dlFocusRel_;      // ... and which file (empty: the job's own row)
    int dlFocusPos_ = 0;          // its place in the shown list (kept when the row goes)
    int dlHoverSeen_ = -1;
    bool dlScrollDrag_ = false;   // trigger held after grabbing the list's scrollbar
    float dlScrollGrab_ = 0.0f;   // where on the thumb it was grabbed (from the laser to the thumb's place)
    float dlWheelAccum_ = 0.0f;   // the stick over the list: rows scrolled so far, the part under one
    std::chrono::steady_clock::time_point dlWheelAt_{};
    std::set<uint64_t> dlExpanded_;  // the open folder jobs (by job id; pruned to the live jobs)
    std::vector<dlmodel::Row> dlRows_;  // the rows passed to the renderer, in the same order
    std::vector<std::string> dlFooterBtns_;  // the footer buttons as built (a click reads them by label)
    uint64_t dlMenuJobId_ = 0;       // the job the Options menu was opened for (0: none)
    std::string dlMenuRel_;       // ... and the file (empty: the job's own row)
    void updateDownloadsNav(XrInputState& in, std::chrono::steady_clock::time_point now, int sbHover);
    bool fileRowHasControls(const dlmodel::Row& r) const;  // a file of the running download that can be paused, resumed or stopped
    void downloadPrimaryAction(int row, XrInputState& in);  // Play / Pause / Retry / a file's pause
    void toggleDownloadExpanded(uint64_t jobId);          // a folder row's arrow / Right / Left
    void setDlFocusRow(int row);  // the focused row, with its identity (job uri, file rel)
    bool downloadsNavHorizontal(int dx);  // Right opens a folder's files, Left closes them; true = used
    void openFinishedDownload(int job, XrInputState& in);
    // `path` is still being downloaded (or is a plain copy in the vault's download folder): not
    // played or opened; a short notice says why (naming no file). True when refused.
    bool refuseUnfinishedDownload(const std::string& path);
    void openDownloadMenu();
    void chooseDownloadMenu(const std::string& opt, XrInputState& in);
    void askStopDownload();       // the running transfer: asks, then stops it (its part is deleted)
    // A question with three or more answers (a plain list page; B / the X / closing it = Cancel,
    // reported as -1). `focused` is the answer highlighted at once (Cancel, so a stray press is safe).
    void askChoice(const std::string& title, const std::string& text, std::vector<std::string> options,
                   int focused, std::function<void(int)> onPicked);
    void cancelChoice();          // the Choice page's Cancel, wherever it was asked
    // The rail's power button: asks before closing; while downloads run it offers to close once
    // they are finished (closeWhenDone_, the hub's note, cancelled from the note or the button).
    void askClosePlayer();
    void beginClose();       // closes the player: a running download stops first, the frames go on meanwhile
    bool closing_ = false;   // beginClose() was called: input and download news are ignored
    std::chrono::steady_clock::time_point closingAt_{};
    void requestCloseNow();  // Close Now: finished files stay (a vault download's are stored first)
    bool closeWhenDone_ = false;  // close the player when the downloads are finished
    // Close Now while a vault download's finished files are still being encrypted into the vault:
    // the close waits for that (closeWhenDone_ then, with this note), so they are not lost.
    bool closeWhenStored_ = false;
    uint64_t closeFailMark_ = 0;  // the failure serial the pending close was asked at (only newer failures stop it)
    bool mediaPlayingNow() const;  // a video on a screen or music: the close asks once more first
    void performVaultLock();
    // Closes the current clip and returns the renderer to flat/mono so the hub
    // panel stops behaving as if 180/360 content were still playing.
    void closeMedia(int slot = -1);
    // Plex Web hand-off: the page's play request plays the original file on
    // the same slot; stopping, closing or finishing it brings the page back.
    void startPlexPlay(int slot, const BrowserHost::PlexPlay& play);
    // Plex / Jellyfin hand-off: first wait (off the frame loop) until the server sends bytes.
    void beginWebPlay(int slot, const BrowserHost::PlexPlay& play);
    struct PendingWebPlay {
        int slot = 0;
        BrowserHost::PlexPlay play;
        std::shared_ptr<std::atomic<int>> state;  // 0 waiting, 1 the server answered, 2 it failed
        std::chrono::steady_clock::time_point since;
    };
    std::vector<PendingWebPlay> pendingWebPlays_;
    bool pluginScrubbing_ = false;  // scrubbing right now (told to plugins)
    // Per screen: the name reported to plugins (an encrypted vault file's real name, read once per
    // load from inside the file). Cleared on every load and close, so a renamed file is read afresh.
    std::string pluginNamePath_[VulkanRenderer::kMaxVideoSlots];
    std::string pluginNameReal_[VulkanRenderer::kMaxVideoSlots];
    int plexAudioStream_ = -1;  // the page's audio track for the hand-off being loaded
    int shortcutDragFrom_ = -1;  // settings row of the shortcut being dragged (list page)
    int shortcutDragTo_ = -1;    // the row it would land on
    int colorDragZone_ = -1;     // colour picker: the square / hue strip being dragged (-1 = none)
    void updateColorPicker(XrInputState& in);  // the laser on the colour picker page
    // Settings with the buttons alone (stick / D-pad, A): returns true when Left / Right changed a
    // value; `act` is that row's action, which the caller applies like a click.
    bool settingsButtons(XrInputState& in, std::chrono::steady_clock::time_point nowT, SettingsMenu::Action& act);
    bool returnFromPlex(int slot);  // false when the slot is not playing a Plex hand-off
    bool updatePlexPlayback(int slot);  // true once it ended and the page is back
    bool plexLoading_ = false;
    // Stores the current clip's position in playbackMemory_ (never for vault files).
    void rememberPlaybackPosition(int slot = -1);
    VulkanRenderer::ActionMenuData actionMenu_{};
    void openActionMenu();
    // Move / Copy: the user opens the target folder in the normal browser and confirms there ("Move
    // here"). Also used to choose the download folder from Settings ("Other...").
    struct PickState {
        enum class Kind { None, Move, Copy, DownloadDir, MusicLibraryRoot };
        Kind kind = Kind::None;
        std::string srcPath, srcLabel;
        bool srcIsDir = false;
        std::vector<std::string> sidecars;  // matching files that travel with a video
    } pick_;
    bool picking() const { return pick_.kind != PickState::Kind::None; }
    void startPick(PickState::Kind kind, const Browser::Entry& e);
    void startDownloadDirPick();
    void startMusicFolderPick();  // Music > Folders > Add Folder
    void startVaultMove(bool lockWhenDone = false);  // Settings > Vault > Vault Location: to / from the SD card (FileOps relocation)
    void cancelPick(bool backToSettings = true);
    void confirmPick();
    std::string pickReason() const;  // why the open folder can't take it ("" = it can)
    // Options (Y) while choosing a folder: Move here / New folder / Stop moving, the confirm row first.
    void openPickMenu();
    // The file grid, by buttons: A opens / plays the focused entry; the stick / D-pad moves the focus
    // (rows keep their column and stop at its ends, List view pages with left / right, a long hold
    // pages through). Returns kNavEdgeLeft / kNavEdgeUp when a fresh press went past the first
    // column (List view: Left with the list's top in view) or the top row: the rail / header next.
    void activateBrowserFocus();
    int moveBrowserFocus(int dx, int dy, std::chrono::steady_clock::time_point now, bool fresh);
    void openNewFolderKeyboard(const XrInputState& in);
    bool browserScrollDrag_ = false;  // trigger held after grabbing the file list's scrollbar
    // The controller button an action is bound to right now ("A", "Trigger", "Bumpers"), from the
    // live SteamVR bindings; the action's own name when it is not bound to a button we can name.
    std::string buttonName(InputAction a) const;
    // Footer hint (button + what it does), the empty / loading message and the position readout.
    void publishBrowserGuide();
    std::vector<std::string> sidecarPatterns() const;
    // Footer notices in the browser (results, warnings): they outlive the folder rescans that follow.
    std::string hubNotice_;
    bool hubNoticeWarn_ = false;
    bool hubNoticePrivate_ = false;  // names a vault item: dropped when the vault locks
    std::chrono::steady_clock::time_point hubNoticeUntil_{};
    void showNotice(const std::string& text, bool warn = false, bool priv = false, double seconds = 6.0);
    void updateBrowserFooter(std::chrono::steady_clock::time_point now);
    void drainFileOps();
    std::string pendingActionPath_;  // the row Rename / Delete was opened for (the list may change meanwhile)
    // The format menu opened from a file's menu in the browser applies to THAT file (stored for its
    // next play), not to whatever is playing. Empty = opened from the dock: the playing screen.
    std::string formatMenuPath_;
    bool formatStoredOnly_ = false;
    void chooseFormat(int projection, int stereo, const LensShape& lens = LensShape{});
    bool formatMenuPlaying() const;     // that file is on the selected screen
    // ... and the Fisheye row can act on it at once: only on the main screen (extra screens stay
    // flat, applyFormat refuses them), so there the row reads and stores the remembered entry.
    bool formatMenuFisheyeLive() const;
    int fisheyeLayoutFor(const std::string& path);  // the 3D layout of a file the Fisheye row cannot act on at once
    int formatMenuSwap();               // its eyes swapped: 0 / 1, -1 = not 3D (no such row)
    // The Fisheye row's state: the angle it shows (0 = Off), -1 = no such row (a vault file from Files).
    int formatMenuFisheye();
    void refreshFormatMenu();           // the menu's rows
    void chooseFormatRow(const std::string& opt);
    // Real names of encrypted files shown as a folder's preview (read once, dropped on lock): the
    // random file name must never be searched for format hints ("3d" is two hex digits).
    std::unordered_map<std::string, std::string> badgeNameCache_;
    bool confirmEditorDelete_ = false;  // the same confirmation, opened from the share editor's Delete
    bool confirmShareDelete_ = false;  // the delete confirmation (page 2) is for a saved network share
    void deleteShareEntry(const std::string& path);  // removes a saved share and its login
    // Options > Delete on a file / folder inside a network share, after its question: checked again
    // (still that row, nothing playing from it), then deleted by the browser in the background.
    void deleteNetworkEntry(const std::string& path);
    std::string networkDeletePath_;  // the one running (its result goes to the music library too)
    std::chrono::steady_clock::time_point smbDeleteArmedUntil_{};  // share editor: Delete asks once more
    bool vaultCardSeen_ = false;     // the SD card with the vault was in while unlocked

    struct SmbModalState {
        bool active = false;
        bool isNew = true;
        std::string origHost;
        std::string origShare;
        std::string origProtocol = "smb";
        int origPort = 0;
        std::string protocol = "smb";  // smb | sftp | dav | davs
        std::string port;              // digits; empty = the protocol's default
        std::string host;
        std::string share;             // the start folder for sftp / dav
        bool anon = false;
        std::string user;
        std::string pass;
        std::string workgroup = "WORKGROUP";
        std::string label;
        bool savePass = true;          // off: the password is not written to the file (asked when opened)
        // A vault share (the switch is shown only while the vault is unlocked); origVault: it was one
        // when the form opened.
        bool vault = false;
        bool origVault = false;
        enum class Field { None, Host, Share, User, Pass, Workgroup, Port, Label } editingField = Field::None;
    } smbModal_{};

    // Sign-in dialog (page ShareLogin): a share asked for a login when a folder in it was opened.
    // Sign In reads the folder again with the typed login (in memory); only once that worked is it
    // kept as the switch says. The password is wiped when the dialog closes.
    struct ShareLoginState {
        bool active = false;
        std::string uri;  // the folder that asked
        SmbCredentialsManager::LoginTarget target;
        std::string user;
        std::string pass;
        bool savePass = true;
        bool busy = false;          // Sign In pressed: waiting for the folder to be read again
        unsigned waitSerial = 0;    // the browser's scan count when it was pressed
        std::string message;        // the header line (which share, and why it asks)
        std::string playAfter;      // asked by a video that could not open: played once signed in
        bool resumeBackgroundMusic = false;  // asked by the side panel's music: retried once signed in
        bool keepHub = false;                // ... started from the open main menu: that stays
        int resumeMusicScreen = -1;  // ... by the music screen the library started music on
        bool fromMusic = false;     // asked on the Music tab: Files goes back to `filesWere` afterwards
        std::string filesWere;
        enum class Field { None, User, Pass } editingField = Field::None;
    } shareLogin_{};
    void openShareLogin(const std::string& uri, bool refused);
    void updateShareLoginMenu();
    void openShareLoginField(int id, bool chain);
    void navigateShareLogin(int dx, int dy, bool fresh);
    void submitShareLogin();
    void closeShareLogin(bool cancelled);
    void pollShareLogin();  // each frame: a folder that asks for a login, the result of Sign In
    void openSmbModal(bool isNew, const std::string& smbPath = "");
    void updateSmbModalMenu();
    void saveSmbModal(bool confirmed = false);  // confirmed: a saved password may go into the normal list
    // A share became a vault share: what was remembered about it in the open goes (resume points,
    // letterbox results, bookmarks on disk, an SFTP host key).
    void scrubShareTraces(const SmbShare& s);
    // Playlists that are private now: whatever plays from one goes on without its name and link.
    void unlinkPlaylists(const std::function<bool(const std::string&)>& isPrivate);
    void deleteSmbModal();

    std::function<void(const std::string&)> kbOnDone_;
    std::function<void()> kbOnCancel_;
    // In-app keyboard (text entry for SMB fields and rename). Replaces the
    // SteamVR system keyboard, which needed undocumented compositor hooks and
    // could leave SteamVR holding controller focus.
    struct TextEntry {
        bool active = false;
        std::string prompt;
        std::string text;
        std::size_t cursor = 0;  // byte offset (UTF-8 aware moves)
        bool password = false;
        bool reveal = false;  // password shown in clear ("Show" on the keyboard)
        bool shift = false;
        bool symbols = false;
        bool capsLock = false;            // Shift pressed twice: stays on until pressed again
        std::string enterLabel = "Done";  // the key that finishes: "Done", "Rename", "Next", "Enter" (web)
        int peekStart = -1;               // password: the character just typed, shown in clear
        int peekLen = 0;
    } textEntry_;
    void commitKeyboard();
    void cancelKeyboard();
    void moveTextCursor(int delta);
    void pressKeyboardKey(int key);
    // Hold-to-repeat for keyboard keys (cursor arrows, Delete) and the stick:
    // first repeat after a pause, then faster the longer it is held.
    struct KeyRepeat {
        int key = -1;  // keyboard key index being held, or -1
        int stickDir = 0;  // thumbstick direction being held, or 0
        std::chrono::steady_clock::time_point start{};
        std::chrono::steady_clock::time_point next{};
    } kbRepeat_;
    bool kbFieldDrag_ = false;  // trigger held after clicking into the text field
    static std::chrono::milliseconds repeatInterval(std::chrono::steady_clock::duration held);
    void openKeyboard(const std::string& prompt,
                      const std::string& initialText,
                      bool isPassword,
                      const XrInputState& in,
                      std::function<void(const std::string&)> onDone,
                      std::function<void()> onCancel = nullptr);

    // --- Dialogs with buttons alone: one step back, the share form, the keyboard's key focus ---
    // A dialog page opened from another one (Format / Delete from File Actions, a question from the
    // share form): B, Cancel, the X and a click beside it go back to that page.
    struct MenuParent {
        VulkanRenderer::ActionMenuData data;
        int childPage = -1;      // the page it was left for
        std::string actionPath;  // pendingActionPath_ of that page
        // A Confirm page parent keeps its whole question state too: a question can stack over it
        // (the decoder question, asked while another dialog is open), and going back must restore
        // the question it interrupted - its answer callbacks above all, or the restored dialog's
        // "yes" would fall through to whatever the Confirm page's default branch does.
        std::function<void()> confirmYes;
        std::function<void()> confirmNo;
        std::function<void(int)> choicePicked;  // a Choice page parent keeps its question too
        uint64_t confirmShownSerial = 0;
        bool confirmFolderDl = false;
        bool confirmNetDelete = false;
        bool confirmShareDelete = false;
        bool confirmEditorDelete = false;
    };
    std::vector<MenuParent> menuStack_;
    void pushMenuParent(int childPage);   // before actionMenu_ turns into childPage
    bool restoreMenuParent(int childPage);  // back to the page childPage was opened from; false = none
    bool menuBack();      // B / Y / the X / a click outside: one step back (a root page closes)
    void cancelConfirm(); // the two-button question's Cancel, wherever it was asked
    // Share form: Cancel / B / X; with anything changed it asks first ("Discard Changes?").
    void closeShareEditor(bool ask);
    bool smbModalChanged() const;
    SmbModalState smbModalOpened_{};  // the form as it opened
    void openSmbField(int id, bool chain);  // the keyboard for field `id`; chain: Enter goes on to the next
    int smbChainNext(int id) const;         // the next field of the chain after `id`, -1 = none
    bool smbChain_ = false;                 // the open keyboard's Enter means "Next"
    float smbNavX_ = 0.0f;                  // share form: the column the stick keeps while going up / down
    void navigateShareEditor(int dx, int dy, bool fresh);
    void navigatePicker(int dx, int dy, bool fresh);
    void navigateArrange(int dx, int dy);
    void stepListSelection(int dy, bool fresh);  // list pages: wraps on a fresh press, stops while held
    int pickerLastTile_ = -1;   // "Play on which screen?": the tile Up returns to from Cancel
    int arrangeColumnSel_ = 0;  // Arrange: the preset / toggle Left returns to
    bool navLastFresh_ = false; // the last navStep / navStepX step was a fresh press (not the repeat)
    // In-app keyboard with buttons: the stick / D-pad move a key focus, A types it, X deletes,
    // Y finishes. The laser takes the focus over once it moves onto another key.
    int kbFocus_ = -1;
    bool kbNavOwns_ = false;
    int kbNavHoverKey_ = -1;    // the key under the laser when the stick last moved the focus
    bool kbRevealSession_ = false;  // "Show" on a password stays chosen for this session (not web fields)
    std::chrono::steady_clock::time_point kbPeekUntil_{};
    static int keyboardKeyWithCode(int code);
    // Notices as a pill on the panel, whatever page shows (fades in and out).
    std::chrono::steady_clock::time_point hubNoticeSince_{};
    void updateNoticeToast(std::chrono::steady_clock::time_point now);

    // The turns the user made to pictures, kept for good (app/picture_orientation.hpp). Declared before the
    // thumbnail cache, whose workers ask it: the cache goes first.
    PictureOrientationService orientation_;
    // The orientation the player wrote into a picture file this session: a decode that read the file just
    // before the write would otherwise take the old tag for the file's own (never a vault picture: those
    // are never written). Memory only.
    std::unordered_map<std::string, int> writtenExif_;
    int fileOwnExif(const std::string& path, int decoded) const;  // writtenExif_, else what the decode read
#ifdef PIXELVR_HAVE_FREETYPE
    Browser browser_;
    ThumbnailCache thumbnailCache_;
#endif

    // Controller actions (buttons are assigned in SteamVR, see XrContext).
    void closeHub();                // hub, its menus, dialogs and the keyboard
    bool hubIsOpen() const;         // any of its pages
    void cycleHubTab(int dir);      // Previous / Next: the rail's main tabs, wrapping
    void selectNextScreen(int dir); // Next / Previous Screen (multi-screen)
    void musicPrevious(int slot);   // previous track / restart track (< 3 s vs > 3 s)
    void musicNext(int slot);
    bool isMusicScreen(int slot) const;
    bool canMinimizeMusic(int slot) const;
    void updateMusicDock();
    // Background music plays and no screen is open: the dock plays the background queue (its Stop,
    // |< >|, Play, Repeat, Shuffle, volume and timeline act on it; the middle-right pill is "Maximize").
    bool musicOnlyDock() const;
    // A dock click in the music-only dock (Stop, |< >|, Play, Repeat, Shuffle, Maximize, volume): true
    // when handled; Main Menu, Hide UI and Curve go the usual way.
    bool musicOnlyDockClick(VulkanRenderer::CtrlButton cb);
    // Music on `slot` (-1: the selected screen, then another one is selected) goes to the side panel.
    bool minimizeMusic(int slot = -1);
    // A video, picture or web page is about to take `slot`: music there moves to the side panel and plays
    // on, with a short notice. False (nothing done): no music there, or it cannot go there (a vault queue,
    // other music in the panel, the Music switch off) and is replaced like anything else.
    bool yieldMusicScreen(int slot);
    bool opensAsMusic(const std::string& path) const;  // a song or a playlist file
    std::string hlsStream_;  // the last playlist file that was read and is an HLS video after all
    bool restoreBackgroundMusic();
    // Why restoreBackgroundMusic() would refuse now (empty: it would not), as musicMaximizeRefusedText.
    std::string musicMaximizeRefusal() const;
    // restoreBackgroundMusic(), or the reason it did not as a notice where the user looks (the side
    // panel, the dock's hint and the hub toast): never silent.
    bool maximizeBackgroundMusic();
    void stopBackgroundMusic();
    void toggleBackgroundMusicPause();
    bool playBackgroundTrack(int queueIndex);
    void updateBackgroundMusicPolicy();
    void updateMusicPanel();        // the music side panel's view / state / cover (every frame)
    // Stage S3: music the user opens plays as background music with the side panel popped out (D1). No
    // screen is touched (a video keeps playing, nothing flashes). `list` / `playFolder`: a Play Folder
    // queue (planMusicOpenQueue); empty: just that file. False: nothing playable (a notice says why).
    bool openMusicInPanel(const std::string& path, const std::vector<std::string>& list, bool playFolder,
                          bool keepHub = false, const MusicSource& source = {});
    // Routes a music file / folder / playlist the user opened (musicOpenRoute): true when it was taken
    // (into the side panel, or onto the music screen that plays); false: open it the usual way.
    bool openMusicRouted(const std::string& path);
    void pollPanelPlaylistOpen();   // the frame loop: a playlist read for the panel is back
    // The music UI state (MusicUiState) and its transitions (planMusicUiTransition).
    MusicUiState musicUiState() const;
    void applyMusicUiEvent(MusicUiEvent event);
    // The queue Add to Queue / Play Next go to: the selected music screen's, else the background
    // music's (kBackgroundMusicSlot), else -1.
    int musicQueueTargetSlot() const;
    // Adds tracks to a music queue (a screen's or the background's); the background refuses private
    // tracks. True when added.
    bool addTracksToMusicQueue(int slot, const std::vector<std::string>& tracks, bool playNext, bool folder);
    bool handleMusicPanelClick(int hitId, const XrInputState& in);
    // R5: a click on a maximized music screen's own controls (top bar, Now Playing, the timelines, Up next,
    // Current line). False: not one of them (the queue list goes through the music view's click handling).
    bool handleMusicScreenClick(int slot, int hitId);
    void cycleAudioTrack();         // the dock's Audio button
    void openFormatMenu();          // the dock's Format button (page 5)
    void openFormatMenuFor(const std::string& path, const std::string& label);  // Files: that file's
    // The dock's Audio button: a list of the file's audio tracks (and video tracks when it has
    // several) to pick from directly (page 11). The bound "Audio Track" action still cycles.
    void openTracksMenu();
    struct TrackRow {
        bool audio = true;
        int index = -1;  // stream index within the container
        bool subtitle = false;  // a subtitle row (index -1 = off): no reload
        bool unusable = false;  // a picture subtitle track: listed so people see why it can't be picked
        std::string help;       // what this row is, in a sentence (shown under the title while it is selected)
        bool openFormat = false;  // opens the 3D / VR Format menu (always reachable on video screens)
    };
    std::vector<TrackRow> trackRows_;
    void downloadFocusedEntry();    // network entry: download (a folder asks first)
    void refreshControlsInfo();     // Settings > Controllers > Buttons: live bindings
    bool buttonsPageShown_ = false;
    uint32_t bindingsGenSeen_ = 0;
    std::chrono::steady_clock::time_point lastControlsReadT_{};  // Buttons pages: ~1 Hz re-read
    bool controlsWarn_ = false;  // an essential action is unbound (warning hint)
    bool controlsNoticePending_ = false;  // old in-app button choices were reset
    // Floating button labels (Show Controls / Settings > Button Labels): each
    // action's bound source paths, re-read when the bindings change (and every
    // few seconds while shown); the cards follow the context every frame.
    std::vector<std::vector<std::string>> labelSources_;
    bool labelSourcesRead_ = false;
    uint32_t labelSourcesGen_ = 0;
    std::chrono::steady_clock::time_point labelSourcesReadT_{};
    std::string labelMappingLogged_;  // last logged button -> action mapping
    // laserOnWeb: the laser is on a web page this frame (the page takes B and the stick).
    void updateButtonLabels(std::chrono::steady_clock::time_point nowT, bool laserOnWeb);
    // Playback D-pad hold-to-repeat: 1 up, 2 down, 3 left, 4 right, 0 none.
    int dpadRepeatDir_ = 0;
    std::chrono::steady_clock::time_point dpadNextRepeat_{};
    // Frame step on a paused video (docs/FRAME_STEP.md): the dock's seek buttons step one frame, a hold
    // repeats (one step pending at most). frameStepMode_: what the dock shows, set with it once a frame;
    // a click follows what was shown. Notes ("can't step") show on the timecode plate for 2 s.
    FrameStepRepeat frameStepRepeat_;
    bool frameStepMode_ = false;
    bool frameStepWasBusy_ = false;
    std::chrono::steady_clock::time_point frameStepBusySince_{};
    int frameStepLastStatus_ = 0;
    int frameStepNoteSlot_ = -1;
    std::string frameStepNote_;
    std::chrono::steady_clock::time_point frameStepNoteUntil_{};
    bool frameStepDockActive();
    // Issues the latched / held steps; dockUp: the dock is shown and takes the laser.
    void updateFrameStepHold(const XrInputState& in, std::chrono::steady_clock::time_point nowT, bool dockUp);
    void updateFrameStepDock(std::chrono::steady_clock::time_point nowT);
    // Live scrub (docs/FRAME_STEP.md): while the timeline is dragged or the stick scrubs a local video,
    // its screen shows the keyframe near the scrub position, one preview per second scrubbed at most.
    // liveScrubSlot_: the screen whose engine holds the scrub (-1: none).
    int liveScrubSlot_ = -1;
    LiveScrubThrottle liveScrub_;
    // Ends the live scrub: an exact seek to `target` on its screen (still the selected one) and play
    // on if it played before; a negative target (dropped scrub) goes back to where it began. False
    // when no live scrub ran (the caller seeks as usual).
    bool finishLiveScrub(double target);

    SettingsMenu settings_;
    PlaybackMemory playbackMemory_;  // resume position + format override per file
    PlaylistStore playlistStore_;
    std::future<std::vector<PlaylistStore::LibraryEntry>> playlistNames_;
    struct PlaylistQueueTarget {
        int slot = -1;
        uint64_t generation = 0;
    };
    struct PlaylistSave {
        PlaylistStore::SaveResult result;
        std::string sourcePath;
        std::vector<PlaylistEntry> entries;
        PlaylistQueueTarget target;
        bool newFile = false;
        std::string sourceKey;
    };
    std::future<PlaylistSave> playlistSave_;
    struct LinkedPlaylist {
        std::string path;
        std::string name;
        std::string sourceKey;
        std::vector<PlaylistEntry> savedEntries;
        std::optional<uint64_t> checkedRevision;
        bool edited = false;
        PlaylistFileMetadata metadata{};
    };
    struct PlaylistSaveFallback {
        PlaylistQueueTarget target;
        std::string message;
        std::vector<PlaylistEntry> entries;
    };
    std::optional<PlaylistSaveFallback> playlistSaveFallback_;
    enum class PlaylistLibraryAction { AddLink, RemoveLink, RenameFile, DeleteFile, PruneLinks };
    struct PlaylistLibraryChange {
        PlaylistLibraryAction action;
        PlaylistStore::LinkResult result;
        std::string path;
        std::string newPath;
        std::string newKey;
    };
    std::future<PlaylistLibraryChange> playlistLibraryChange_;
    std::vector<std::string> pathsToPruneFromPlaylistLinks_;
    bool prunePlaylistLinks_ = false;
    std::chrono::steady_clock::time_point lastPlaybackRemember_{};

    // Multi-screen: one player per video slot (slot 0 = main screen, also used
    // for 360/180; slots 1..2 = extra flat screens). Everything that used to act
    // on "the" video acts on the selected screen via cur().
    enum class MediaOpenResult { Pending, Opened, Failed, PlaylistReady };
    // The song a playlist file starts with: its row when it was chosen, and its path (the file may have changed).
    struct PlaylistStart {
        int row = 0;
        std::string path;
    };
    struct PlaylistOpen {
        std::atomic<bool> cancelled{false};
        std::vector<PlaylistEntry> entries;
        std::string error;
        std::string sourcePath;
        std::string sourceKey;
        bool canWriteBack = false;
        PlaylistFileMetadata metadata;
        PlaylistStart start;
        int startRow() const;  // where `start` is in the entries that were read
    };
    struct ScreenState {
#ifdef PIXELVR_HAVE_MEDIA
        MediaEngine engine;
        VideoFrame frame;
        DrmVideoFrame drmFrame;
#ifdef PIXELVR_ENABLE_DEPTH3D
        uint64_t depth3dLastSubmittedSerial = 0;
        std::chrono::steady_clock::time_point depth3dLastSubmitAt{};
        std::vector<uint8_t> depth3dGrabRgba;
        // The last software frame handed to the depth worker: while it is still the one on show it can be sent
        // again (3D switched off and on over a held picture).
        std::shared_ptr<const Nv12Frame> depth3dHeldFrame;
        bool depth3dWasSeekPending = false;
#endif
#endif
        bool open = false;
        bool opening = false;       // MediaEngine::open() is running on openThread
        std::thread openThread;
        std::atomic<MediaOpenResult> openState{MediaOpenResult::Pending};
        // A cancelled open whose thread is still inside the network library (an SMB connect or
        // read can't be interrupted): it is left to finish on its own, never joined on the frame
        // thread. Until then the engine belongs to that thread; a new load for this screen waits.
        bool openAbandoned = false;
        std::atomic<bool> openThreadDone{true};
        bool hasDeferredLoad = false;
        std::string deferredPath;
        bool deferredFromQueue = false;
        bool deferredPlaylistStep = false;  // (a step within the screen's folder playlist)
        bool hasDeferredPlex = false;          // a Plex / Jellyfin hand-off waiting for the engine
        BrowserHost::PlexPlay deferredPlex{};
        std::chrono::steady_clock::time_point openStartedAt{};
        bool openFromQueue = false;
        bool openSameFile = false;
        bool openPlaylistStep = false;  // a step within the screen's folder playlist: leaves the UI alone
        bool openImmersive = false;  // what was known before opening says 180 / 360 (looksImmersive)
        bool openPlex = false;
        BrowserHost::PlexPlay openPlexPlay{};
        double openSeekPos = -1.0;  // >= 0: explicit seek after open (switchTracks / applyFormat)
        bool openStartPaused = false;
        int openQueueTries = 0;
        std::string path;    // for resume and reloading on a track change
        std::shared_ptr<PlaylistOpen> playlistOpen;
        std::shared_ptr<LinkedPlaylist> linkedPlaylist;
        MusicSource musicSource;  // the album / playlist its queue was started from (Recently played)
        bool musicLibraryStart = false;  // just started from the Music tab: that tab says what goes wrong
        bool muted = false;  // user mute (the audio mode may mute it as well)
        int projection = 0;  // 0 flat, 1 360, 2 180 (extra screens: always 0)
        int stereo = 0;      // 0 mono, 1 SBS, 2 TB
        LensShape lens;      // the lens of an immersive format (projection 2): equirect or a fisheye angle
        LensShape fileSpan;  // the span the file itself states for an equirect picture (plain 180 when it says nothing)
        bool swapEyes = false;  // this file's two views are stored the wrong way round
        bool fileSwapped = false;  // ... as the file itself says (its metadata)
        bool web = false;    // shows the web browser instead of a video
        bool webSuspended = false;  // its BrowserHost is alive, paused behind a natively playing (Plex) video
        std::chrono::steady_clock::time_point plexReportAt{};
        std::string plexService;        // "plex" or "jellyfin" (told to plugins)
        bool plexEpisode = false;       // a TV episode: the next one is asked for when it ends
        std::vector<BrowserHost::PlexPlay::Marker> plexMarkers;  // intro / credits of what plays (Skip pill)
        int subtitleChoice = -1;        // the subtitle track picked for this file (kept across a track reload)
        bool subtitleLogged = false;    // the first shown line of this choice was logged
        bool subtitleAuto = false;      // nothing chosen for this file: the preferred-subtitles setting decides
#ifdef PIXELVR_HAVE_MEDIA
        // Subtitle files found for this file outside of it (network share, vault, media server): kept
        // to be added again when the file is reopened for a track switch. Memory only.
        std::vector<SubtitleSource> extraSubs;
#endif
        uint64_t subLookupSerial = 0;   // which lookup's answer this screen waits for
        int subWantedServerId = -1;     // the server's external subtitle chosen on the page, until it has arrived
        int subWantedIndex = -1;        // a remembered by-hand external track, until the lookup has added it
        bool plexAwaitingNext = false;  // ended, waiting for the next episode's hand-off
        bool plexNavManual = false;     // ... asked for with the screen's arrow (keeps playing if there is none)
        std::chrono::steady_clock::time_point plexNextSince{};
        float volume = 1.0f; // this screen's own volume (on top of the system volume)
#ifdef PIXELVR_HAVE_MEDIA
        MusicQueue queue;    // audio files: single track or Play Folder queue
#endif
        MusicQueueScrollState musicScroll;  // (R2: `first` is the queue list's top item)
        bool musicPlayedFolded = true;      // R2: the played rows fold into one bar (decision 4; not saved)
        bool musicScreen = false;         // keeps music view and cover frame across queued track opens
        bool musicNetworkPaused = false;  // paused on a share network/login error instead of skipping
        bool musicHeldPaused = false;     // cached paused state while the next track opens
        // Pause reasons shared with the watchdog, guarded by screenPlaybackMutex_.
        bool musicPausedForVideo = false;
        bool musicKeepUserPause = false;  // background track opened by Next / Previous while the user had paused
        bool musicPausedForHeadset = false;
        std::string musicPauseMessage;    // share error shown beside the failed row
        // Gapless playback (stage 4): the queue row whose track the engine opens ahead
        // (MediaEngine::prepareNext), by index and path (rows are renumbered by edits).
        struct GaplessArm {
            int index = -1;
            std::string path;
            bool refused = false;  // prepareNext said no: left to the normal open
            std::chrono::steady_clock::time_point lastPrepare{};
            std::chrono::steady_clock::time_point lastPlan{};  // (planned ~10 times a second, not every frame)
        } gapless;
#ifdef PIXELVR_HAVE_MEDIA
        AudioTags musicTags;              // cached tags of the active/last track while opening or paused
        // MU1 stage 6 (now playing): the format line, the lyrics and the Queue / Lyrics tab.
        std::string musicFormatLine;      // cached format line while the next track opens
        LyricsData musicLyrics;           // frame-thread copy of the engine's lyrics
        uint64_t musicLyricsSerial = 0;   // last engine lyrics serial taken
        std::vector<std::string> musicLyricLines;  // plain lyrics pre-split into lines
        bool musicLyricsTab = false;      // the queue panel shows the Lyrics tab
        // R5: the tab a maximized music screen shows (MusicPanelTab; musicLyricsTab follows it) and its
        // big cover (the engine's picture, kept to upload again after the view moved slot).
        int musicTab = kMusicOpenTab;
        uint64_t musicCoverSerial = 0;
        std::vector<uint8_t> musicCoverRgba;
        int musicCoverW = 0, musicCoverH = 0;
        // Manual lyric scroll in lines. Plain: the top line. Synced: the offset from the
        // sounding line to the line held at the panel centre (negative = earlier lines;
        // stick up scrolls back, as in the queue and the plain tab).
        int musicLyricsScroll = 0;
        // The playback position the synced lyrics follow: the engine's while it holds the track,
        // kept while the next track opens (the cached lyrics stay where they were).
        double musicLyricsPos = 0.0;
        // The sent lyric window's key and serial: the serial changes only when the window
        // changes, and keys the renderer's word-wrap cache (with the panel width and scale). It
        // is taken from one app-wide counter (nextMusicLyricViewSerial), never per state: the
        // cache is per screen slot and states move between slots (minimize / restore), so a
        // per-state count could repeat another track's serial in that slot.
        uint64_t musicLyricViewSerial = 0;
        uint64_t musicLyricKeyContent = 0;
        int musicLyricKeyFirst = -1;
        int musicLyricKeyFocus = -1;
        int musicLyricKeyActive = -2;
        // Online lyrics (LRCLIB, owner request 2026-12-21) for the track the engine holds when it has
        // none of its own: the track it is for (its path; a change cancels the lookup), the state shown
        // (MusicView::lyricsOnline: 0 not allowed, 1 offer, 2 searching, 3 none, 4 instrumental, 5 failed,
        // 6 found), whether the running lookup was the user's (Search online) and when the track was first
        // seen (an automatic lookup waits a few seconds: a late .lrc on a share comes first, and skipping
        // through tracks sends nothing). musicLyricsFromOnline: sc.musicLyrics holds musicOnlineLyrics.
        std::string musicOnlinePath;
        int musicOnlineState = 0;
        bool musicOnlineManual = false;
        bool musicOnlineCacheChecked = false;
        bool musicOnlineAutoTried = false;
        uint64_t musicOnlineToken = 0;
        std::chrono::steady_clock::time_point musicOnlineSince{};
        LyricsData musicOnlineLyrics;
        bool musicLyricsFromOnline = false;
        uint64_t musicLyricsOnlineGen = 0;  // bumped when online lyrics are put in (the lyric view key)
        // (States 7 cache check, 8 the track has no artist tag (no lookup), 9 Try another match found no
        // other, 10 a cached entry of an older matcher is checked again while its lyrics show.)
        OnlineLyricsQuery musicOnlineQuery;  // the last online request's query (the nudge, Wrong lyrics)
        int musicOnlineNudgeMs = 0;          // the found lyrics' nudge (from their cache entry)
        bool musicOnlineRecheck = false;     // ... found by an older matcher (checked again once)
        bool musicOnlineAnother = false;     // the running lookup is "Try another match"
        // ... and the lyrics it replaces: put back when LRCLIB has no other match (or cannot be reached).
        LyricsData musicOnlinePrevLyrics;
        int musicOnlinePrevNudgeMs = 0;
        // Smooth synced lyrics (lyrics plan 2026-12-21; music_queue.hpp LyricScrollState): the view's state,
        // the stick's pending lines (+ = later lines), a "Current line" / reset request, the frame clock, the
        // last lyric time (held over a gapless change's frame), the lines' start times and empty lines (built
        // once per content), the content serial (an app-wide counter: the wrap cache's key).
        LyricScrollState musicLyricScrollState;
        float musicLyricStick = 0.0f;
        bool musicLyricFollowReq = false;
        std::chrono::steady_clock::time_point musicLyricLastFrame{};
        double musicLyricLastHeard = 0.0;
        std::vector<double> musicLyricTimes;
        std::vector<char> musicLyricEmpty;
        uint64_t musicLyricTimesKey = ~0ull;
        uint64_t musicLyricContentSerial = 0;
        // The timing nudge of the lyrics shown (ms, + = the lines come later; online: kept in their cache
        // entry; the track's own: a nudge file named by a hash of its path, never for private / vault
        // tracks), the tools row, and the own lyrics' nudge load (its channel is the slot).
        int musicLyricsNudgeMs = 0;
        bool musicLyricsToolsOpen = false;
        std::string musicOwnNudgePath;  // the track whose own lyrics' nudge is kept ("" = none: not stored)
        bool musicOwnNudgeWanted = false;
        uint64_t musicOwnNudgeToken = 0;
#endif
        // "Play Folder" on music: carried from loadMedia into finishLoadMedia once open() finishes.
        bool openMusicFolder = false;
        std::vector<std::string> openMusicList;
        std::string fingerprint;     // file identity for the playback memory
        bool formatPending = false;  // 3D layout still to come from the picture check
        std::chrono::steady_clock::time_point formatAskedAt{};  // a share's video: its thumbnail was last asked for
        float letterbox = 0.0f;      // black bars left out (share of the height, top and bottom each)
        bool letterboxPending = false;  // the measurement is still running
        bool formatByHand = false;   // the viewer's remembered choice applies
        // The videos of the folder this file was opened from, in the file browser's order: a bumper tap
        // steps to the previous / next one. Memory only; emptied when the screen closes.
        std::vector<std::string> folderVideos;
        // "Play Folder" on a video: folderVideos is a playlist (flat and 180 / 360 mixed), so at a video's
        // end the next one starts (docs/PICTURE_VIEWER.md). Off for a file opened on its own.
        bool videoPlaylist = false;
        // A playlist step that waits for the video playing now to have been open a moment (App::
        // playPlaylistItem: the Iris decoder does not survive sessions opened and closed in quick
        // succession), and when that video's open ended. Memory only.
        std::string stepPath;
        std::chrono::steady_clock::time_point openedAt{};
        bool loop = false;  // Loop (dock): the video starts again at its end until turned off
        // Stalled stream: neither a new frame nor a moving clock for a while although it plays.
        uint64_t stallFrames = 0;
        double stallPos = -1.0;
        std::chrono::steady_clock::time_point stallSince{};
        bool stalled = false;
        // MediaEngine::decoderChanges() last seen (a retry, a switch to software or giving up),
        // and whether an early end ("the file ends early") was already reported.
        uint32_t seenDecoderChanges = 0;
        bool earlyEndShown = false;
        // Music queue: tracks skipped because they can't be played, said once the next one plays.
        int skippedTracks = 0;
        std::string skippedNote;
        // Picture screen (open = true, web = false, engine closed): see app_picture.cpp.
        bool picture = false;
        SlideshowController show;                 // the folder's pictures, the current one, the timing
        PictureStepQueue picSteps;                // Previous / Next presses not applied yet (they add up)
        // A folder listing read from the local disk on a worker because the browser is not showing
        // that folder: the picture opens at once and the list fills in when the worker returns.
        struct PictureListJob {
            std::atomic<bool> done{false};
            std::vector<std::string> list;
            bool finished() const { return done.load(std::memory_order_acquire); }
        };
        std::shared_ptr<PictureListJob> picListJob;
        std::string picListPath;                  // the picture the listing was started for
        std::shared_ptr<PictureJob> picJob;       // a decode / turn in flight (current picture)
        std::shared_ptr<PictureJob> picNextJob;   // the next picture, decoded ahead while a slideshow plays
        std::shared_ptr<DecodedPicture> pic;      // the picture on show (all frames of a GIF)
        std::shared_ptr<DecodedPicture> picNext;  // its successor, ready to show (still only)
        std::string picNextPath;
        bool picLoaded = false;                   // `pic` is on the screen (timers run only then)
        int picFrameUp = -1;                      // the frame last handed to the renderer
        std::string picName;                      // shown name (decrypted in the vault)
        std::string picLoadingName;
        bool picFirst = true;                     // nothing has been shown on this screen yet
        std::chrono::steady_clock::time_point picShownAt{};
        float picAspect = 16.0f / 9.0f;
#ifdef PIXELVR_ENABLE_DEPTH3D
        Depth3DSlide picDepth = Depth3DSlide::None;  // the slide on show (it stays while the next one loads)
        bool picDepthClipShown = false;           // a clip was on show since the slideshow opened
        bool picDepthNew = false;                 // the picture was uploaded this frame: a ready map shows at once
        std::string picDepthKey;                  // names the map of the picture on show
#endif
        int picFileExif = 1;                      // what the picture's file itself reads as (a written turn is then the file's)
#ifdef PIXELVR_HAVE_MEDIA
        // A .webm clip in the slideshow plays on its own MediaEngine (app_picture.cpp, docs/PICTURE_VIEWER.md
        // 6.4): the screen shows video while it plays, the dock stays the picture's.
        bool picClip = false;             // the slide on show is a clip
        bool picClipReady = false;        // its first frame is on the screen (the slideshow's timers run)
        bool picClipEofSeen = false;      // its end was handled (no repeat while the engine still says eof)
        uint32_t picClipSerial = 0;       // changes with every clip started / stopped (timeline drags)
        uint32_t picClipEmptySerial = 0;  // the clip whose frame with an empty corner was logged (once each)
        int picClipSeekPending = 0;       // frames left in which an end is not taken (a timeline seek in flight)
        bool picClipUserPaused = false;   // the user paused the slideshow on this clip: the clip holds too
        bool picClipHeld = false;         // ... and that pause is applied to its engine
        bool picClipLookHeld = false;     // looking around stopped its engine (it goes on afterwards)
        // The clip's own engine (app/clip_engine.hpp): open() on a worker, close() on the reaper. The
        // frame thread never opens, closes or joins one, so a step / an end of clip cannot stall the view.
        ClipEngineSession<MediaEngine> clip;
        std::string picClipPendingPath;   // a clip slide waiting for an abandoned open to let go
        double picClipDuration = 0.0;     // seconds (0 = unknown), for the dock
        bool deferredAfterClipOpen = false;  // a video load waiting for a clip's open (pollMediaOpens starts it)
#endif
    };
    // The final slot is a non-rendered home for a minimized music session. Keeping
    // ScreenState intact preserves its decoder, queue, and gapless preparation.
    static constexpr int kBackgroundMusicSlot = VulkanRenderer::kMaxVideoSlots;
    struct ScreenSlots {
        struct Iterator {
            std::unique_ptr<ScreenState>* p = nullptr;
            ScreenState& operator*() const { return **p; }
            Iterator& operator++() { ++p; return *this; }
            bool operator!=(const Iterator& o) const { return p != o.p; }
        };
        std::unique_ptr<ScreenState> items[VulkanRenderer::kMaxVideoSlots + 1];
        ScreenSlots() {
            for (auto& item : items) item = std::make_unique<ScreenState>();
        }
        ScreenState& operator[](int i) { return *items[i]; }
        const ScreenState& operator[](int i) const { return *items[i]; }
        void swap(int a, int b) { items[a].swap(items[b]); }
        std::unique_ptr<ScreenState> replace(int i, std::unique_ptr<ScreenState> state) {
            return std::exchange(items[i], std::move(state));
        }
        Iterator begin() { return {items}; }
        Iterator end() { return {items + VulkanRenderer::kMaxVideoSlots}; }
    };
    ScreenSlots screens_;
    // The frame thread owns the slots. Hold this lock when moving a state or
    // accessing it from the watchdog, and when changing music's pause reasons.
    std::mutex screenPlaybackMutex_;
    int backgroundRestoreSlot_ = -1;
    std::string miniCoverPath_;
    uint64_t miniCoverRevision_ = 0;
    std::chrono::steady_clock::time_point nextMiniCoverPoll_{};
    // The music side panel (stage S2) for the background music, right of the dock: open by default
    // (a Minimize opens it; the strip's panel button and the panel's Close / Maximize change it), fades with
    // the dock unless pinned. Its pin is saved (music_panel_pin); new music starts on the Queue tab.
    bool musicPanelOpen_ = true;
    bool musicPanelPinned_ = false;
    // A refusal shown on the panel itself (why its Maximize did nothing), until musicPanelNoticeUntil_.
    std::string musicPanelNotice_;
    bool musicPanelNoticeWarn_ = true;
    std::chrono::steady_clock::time_point musicPanelNoticeUntil_{};
    int musicPanelTab_ = kMusicOpenTab;  // MusicPanelTab
    bool musicPanelSeeking_ = false;   // trigger held on its progress bar (seeks on release)
    float musicPanelSeekFrac_ = 0.0f;
    bool musicPanelSeekLyrics_ = false;  // ... on the Lyrics tab's footer bar
    // R5: a timeline drag on a maximized music screen (-1: none; seeks on release).
    int musicScreenSeekSlot_ = -1;
    float musicScreenSeekFrac_ = 0.0f;
    // A volume bar drag on a maximized music screen's Now Playing tab (-1: none).
    int musicScreenVolumeSlot_ = -1;
    bool musicPanelVolumeDrag_ = false;  // trigger held on its volume bar
    // The dock strip's seek bar (background music): trigger held on it, the seek lands on release.
    bool stripSeeking_ = false;
    bool stripSeekAtHub_ = false;  // (dragged on the hub's strip, not the dock's)
    float stripSeekFrac_ = 0.0f;
    // A playlist file opened for the side panel, read on a worker (pollPanelPlaylistOpen takes it).
    struct PanelPlaylistOpen {
        std::shared_ptr<PlaylistOpen> playlist;
        std::atomic<bool> done{false};
        bool hls = false;  // an HLS stream after all: it opens on a screen
        std::string path;  // as the user opened it
        bool keepHub = false;  // started from the Music tab
        int slot = -1;  // the music screen it replaces the queue of (-1: the side panel)
        bool panelLibrary = false;  // ... or from the side panel's Library, which stays on it
    };
    std::shared_ptr<PanelPlaylistOpen> panelPlaylistOpen_;
    void readPlaylistForPanel(const std::string& path, const PlaylistStart& start, bool keepHub, int slot = -1);
    static bool readMusicPlaylist(const std::string& path, PlaylistOpen& playlist);  // (on a worker)
    // A playlist file's tracks (read on a worker by openMusicRouted) as the background queue.
    bool openPlaylistInPanel(const std::shared_ptr<PlaylistOpen>& playlist, bool keepHub = false);
    // The background queue's first open came from the user (a share login missing then asks for it).
    bool backgroundFirstOpen_ = false;
    uint64_t backgroundQueueCheckedGen_ = 0;  // the queue's editRevision last checked for private tracks
    // Its big cover (MediaEngine::takeCoverRgba of the background engine).
    int selectedScreen_ = 0;
    ScreenState& cur() { return screens_[selectedScreen_]; }
    // The screen state the dock's transport acts on: the background music's in a music-only dock, else
    // the selected screen's. Only for the dock paths (cur() stays the selected screen everywhere else).
    ScreenState& dockState();
    // The music-only dock's buttons and sticks (false: there is a screen, or nothing to do). Pad: 1 up, 2 down
    // (volume), 3 left, 4 right (10 s). Step: the left stick, 30 s a push. Track: a bumper tap.
    bool musicOnlyDockSeek(double seconds);
    bool musicOnlyDockPad(int dir);
    bool musicOnlyDockStep(float lx, float ly, bool bumperShift);
    bool musicOnlyDockTrack(int dir);
    bool multiScreenEnabled() const;
    bool slotActive(int slot) const {
        if (slot == kBackgroundMusicSlot) return false;
        return screens_[slot].open || screens_[slot].opening || screens_[slot].musicNetworkPaused;
    }
    int openScreenCount() const;
    int freeScreenSlot() const;  // first unused extra slot, or -1
    void selectScreen(int slot);
    // Applies a projection/stereo format to the selected screen (renderer +
    // settings mirror). Extra screens accept flat formats only.
    bool applyFormat(int projection, int stereo, const LensShape& lens = LensShape{});
    // Default placement for a new extra screen: beside the open ones (left for
    // screen 2, right for screen 3) so it never lands behind another screen.
    void placeNewScreen(int slot);
    VulkanRenderer::ScreenPlacement newScreenPlacement(int slot) const;  // where placeNewScreen puts it
    // Recenter the view; in multi-screen mode the whole arrangement moves along.
    void recenterView(const XrInputState& in);
    // Rough check that another stream fits the hardware decoder budget.
    bool decoderBudgetAllows(const std::string& path) const;
    // What is left of that budget for a paused screen's hardware frame steps while other screens decode on
    // the hardware (MediaEngine::setStepDecodeBudget); 0 when none does (no pacing).
    double stepDecodeBudget(int slot) const;
    // "Play on which screen?" picker with live preview tiles.
    void openPlayTargetMenu(const std::string& path);
    // Gives a screen an explicit placement (the main screen starts from its
    // recenter-anchored pose) so it can be moved or resized freely.
    void ensureScreenPlacement(int slot);
    // Unlocked screens can be grabbed with the laser (hold trigger) and dragged.
    bool screensUnlocked_ = false;
    // Numbers on the screens while they are unlocked: on when unlocking (which screen is which while
    // moving them), and the dock's numbers button switches them for that time. Locked: the saved setting.
    bool numbersWhileUnlocked_ = true;
    // Single-screen mode: the screen was dragged somewhere by hand (it is always movable there, no
    // lock button). Recenter or closing the video puts it back in front.
    bool singleMoved_ = false;
    float grabOffset_[3] = {0.0f, 0.0f, 0.0f};  // screen centre minus grab point
    void startGrabbingScreen(int slot, const XrInputState& in);
    float grabStart_[3] = {0.0f, 0.0f, 0.0f};  // grabbed screen centre at grab start
    float grabStartScale_ = 1.0f;
    // Single-screen drag: what to go back to when the trigger is let go without a real move (a click).
    VulkanRenderer::ScreenPlacement grabStartPlacement_{};
    bool grabStartSingleMoved_ = false;
    // What Settings had for the screen when it was dragged: a change there puts it back in front.
    float singleSnap_[3] = {0.0f, 0.0f, 0.0f};
    // Screen arrangements. A layout (preset + which screen sits in which
    // position + snap / style) becomes screen poses in computeArrangement(),
    // which feeds both the Arrange menu's live preview and the real screens.
    enum class ArrangePreset { SideBySide, TwoBelowOneAbove, Stacked, Cinema };
    struct Arrangement {
        ArrangePreset preset = ArrangePreset::SideBySide;
        std::vector<int> order;  // position -> screen slot
        bool alone = false;       // one screen only, which is bigger than two or three
        float aloneScale = 1.0f;  // its size, for the shape of what it shows (kept while the next video loads)
        bool snap = true;        // edge on edge (no gap)
        bool flat = false;       // one flat wall instead of curving around the viewer
        float yaw = 0.0f;        // view the layout is built around
        float pitch = 0.0f;
        float dist = 3.0f;
        float scale = 1.0f;      // group size (snapped screens resize together)
        float curvature = 0.0f;  // shared by all screens of the layout
    };
    void computeArrangement(const Arrangement& a,
                            VulkanRenderer::ScreenPlacement out[VulkanRenderer::kMaxVideoSlots]) const;
    void applyArrangement(const Arrangement& a);
    // A slideshow's picture screen: a layout keeps room for its progress bar (also on a clip or while paused, so
    // the screens under it never move).
    bool wantsProgressBarRoom(int slot) const;
    bool progressBarRoom_[VulkanRenderer::kMaxVideoSlots] = {};  // as the main loop saw it last
    bool inArrangement(int slot) const;
    bool groupedScreen(int slot) const { return arrangementActive_ && arrangement_.snap && inArrangement(slot); }
    // A new / closed screen joins / leaves the arrangement in use.
    void joinArrangement(int slot);
    // The size of a screen on its own, for what it shows (screen_join::kFitAlone; web pages and the music player: 1).
    float loneScreenScale(int slot) const;
    // Single-screen mode: the main screen gets that size, with what was changed by hand on top (`reset`: without,
    // and at the distance from Settings).
    void applyScreenSize(bool reset);
    float mainFitScale_ = 1.0f;  // ... as last applied
    // A layout of one screen. `newContent`: it shows something else now.
    void fitLoneScreen(Arrangement& a, bool newContent) const;
    void refitLoneScreen();
    void fitScreenToPicture(int slot);  // its shape changed: format, black bars, the next slide
    void scaleLayout(float k, float most);  // by hand
    // How `slot` would join the screens on show (app/screen_join.hpp: a third screen makes the standard
    // "two below, one above", the new one on top, unless the user chose three in a row), and that plan
    // as a layout. joinArrangement applies it; the screen picker previews the very same one.
    screen_join::JoinInput joinInput(int slot) const;
    Arrangement plannedArrangement(const screen_join::JoinPlan& plan) const;
    bool rowOfThreeChosen_ = false;  // Side by side was applied with three screens
    void leaveArrangement(int slot);
    // Re-anchors the whole (snapped) arrangement so `slot` lands on `target`.
    void moveArrangementTo(int slot, const float target[3]);
    bool arrangementActive_ = false;  // the last applied layout is still in place
    // Screens start as an edge-to-edge side-by-side wall (or the last layout
    // chosen) until the user drags one out of an unsnapped layout.
    bool arrangementBroken_ = false;
    Arrangement arrangement_;
    // Arrange menu (action menu page 8): presets on the left, live preview of
    // the draft on the right (swap arrows between neighbours), snap / style, Apply.
    void openArrangeMenu();
    void selectArrangePreset(ArrangePreset preset);
    void refreshArrangeMenu();
    Arrangement arrangeDraft_;
    std::vector<ArrangePreset> arrangePresets_;  // presets listed in the menu
    float screenEyeAspect(int slot) const;  // per-eye width / height of a screen's video
    // Browser 'play' entry point: asks where to play when screens are in use.
    void playFromBrowser(const std::string& path);
    void playOnScreenFromBrowser(const std::string& path);  // (playFromBrowser past the music routing)
    ScreenState& freshBackgroundMusic();  // stage S3: the background slot ready for a new queue
    // ... and its first track playing, the panel popped out. keepHub: started from the hub's Music tab, which
    // stays open (the panel shows when the hub closes).
    bool startBackgroundQueue(int index, bool keepHub = false);
    bool looksImmersive(const std::string& path);  // 180/360, judged before opening it
    // The file browser's "Play Folder": every file of the entry's kind group in this folder, in the
    // browser's sort order, starting at this one (pictures / GIFs / .webm in the slideshow, flat videos
    // as a playlist that advances at each end). Not offered for 180 / 360 videos. A video in a folder that
    // has subfolders is played from a worker's listing of them: the movie of each "movie folder" (a folder
    // holding exactly one flat video, folder_media.hpp) is in the playlist too.
    void playFolder(const std::string& path);
    std::string pendingPlayFolderPath_;  // the loadMedia that starts a Play Folder video playlist
    // Its playlist's videos, when the folder's own listing was read on a worker (Play Folder on a folder
    // card): noteFolderVideos takes these instead of listing the folder again.
    std::vector<std::string> pendingPlayFolderList_;
    // "Play Folder" on a FOLDER card (docs/PICTURE_VIEWER.md 10.1): the folder's own listing is read on
    // a worker (a share's over the network, a vault's decrypted there), then its pictures & clips play as
    // the slideshow or its flat videos (and the movie of each movie folder in it) as a playlist; a
    // folder with both asks which. A card that is itself a movie folder plays the playlist of the folder
    // it lies in, starting with its movie. The same worker serves Play Folder on a video file whose folder
    // has subfolders. Nothing is listed on the frame thread; the browser's rows are copied at the click.
    struct FolderPlayJob {
        enum class Purpose { Play, AddToPlaylist, PlayNext, AddToQueue };
        std::atomic<bool> done{false};
        std::atomic<bool> cancelled{false};
        std::string dir;  // the folder card, or the video file, it was started on (never logged)
        // What the worker found (written before done): the slideshow and playlist, where the playlist
        // starts, and a share's size / date per file (the filmstrip's only key for a network thumbnail:
        // the browser lists the parent folder, not the folder the movies are in).
        PlayFolderPlan plan;
        Purpose purpose = Purpose::Play;
        int queueSlot = -1;
        bool finished() const { return done.load(std::memory_order_acquire); }
    };
    std::shared_ptr<FolderPlayJob> folderPlayJob_;
    // How far Play Folder looks into subfolders for movie folders (folders listed; the rest are left
    // out) and for how long in all; the folder it was chosen on is always listed first. A share's
    // listings are network round trips, the disk's are cheap.
    static constexpr int kPlayFolderShareDirs = 200;
    static constexpr int kPlayFolderLocalDirs = 2000;
    static constexpr int kPlayFolderSeconds = 20;
    // A playlist step waits until the video playing now has been open this long (App::playPlaylistItem).
    static constexpr std::chrono::milliseconds kPlaylistStepGap{1500};
    static constexpr int kPlayFolderGraceSeconds = 5;  // seconds after the deadline at which one listing still running is stopped
    void playFolderCard(const std::string& dir, FolderPlayJob::Purpose purpose = FolderPlayJob::Purpose::Play,
                        int queueSlot = -1);   // starts the worker listing
    // The worker for both (a folder card, or a video file when `req.file` is set): runs planPlayFolder
    // with the real listers (local disk, vault, shares) and stops when cancelled or the vault locks.
    void startFolderPlayJob(const PlayFolderRequest& req, const std::string& anchor, const std::string& notice,
                            FolderPlayJob::Purpose purpose = FolderPlayJob::Purpose::Play, int queueSlot = -1);
    // The browser's rows of `folder` as FolderMediaEntry (folders with `dir`), in the order shown; false
    // when the browser is not showing that folder. Copied on the frame thread: workers never touch it.
    bool browsedFolderRows(const std::string& folder, std::vector<FolderMediaEntry>& rows) const;
    void pollFolderPlay();                         // the frame loop: acts when the listing is back
    // A video playlist, from `start` (empty: the first one). A start that is not in the list plays with
    // the playlist the browser would make.
    void startFolderVideos(const std::vector<std::string>& videos, const std::string& start = std::string());
    void startFolderPictures(const std::string& first, const std::vector<std::string>& list);  // the slideshow (asks the screen)
    void startFolderMusic(const std::vector<std::string>& tracks, const std::string& start = std::string());
    void openPlaylistPicker(const std::vector<std::string>& tracks);
    void choosePlaylistPicker(int chosen, const XrInputState& in);
    void choosePlaylistSaveFallback(bool saveAsNew, const XrInputState& in);
    bool canStartPlaylistSave();
    bool playlistQueueStillOpen(PlaylistQueueTarget target) const;
    void openSavePlaylistAsNew(PlaylistQueueTarget target, const XrInputState& in);
    void savePlaylistAsNew(std::string name, std::vector<PlaylistEntry> entries, PlaylistQueueTarget target);
    void appendToLibraryPlaylist(PlaylistStore::LibraryEntry item, const std::vector<std::string>& tracks);
    void changePlaylistLibrary(PlaylistLibraryAction action, std::string path, std::string newName = {});
    void saveLinkedPlaylist(int slot, const std::shared_ptr<LinkedPlaylist>& link,
                            const std::vector<std::string>& append = {});
    void pollPlaylistOperations();
    bool pendingPictureFolder_ = false;              // "Play on which screen?" is for Play Folder's pictures
    void clearPendingPlayFolder() {                  // no Play Folder waits for a screen any more (also its names)
        pendingPlayFolderPath_.clear();
        pendingPlayFolderList_.clear();
        pendingPictureFolder_ = false;
        pendingPicturePath_.clear();
        pendingPictureList_.clear();
    }
    std::string pendingPicturePath_;                 // (the first one)
    std::vector<std::string> pendingPictureList_;    // (the folder's list when it was read on a worker; else empty)
    std::string folderPlayDir_;                    // the folder the "which group?" question is about
    std::vector<std::string> folderPlayPictures_;
    std::vector<std::string> folderPlayVideos_;
    std::vector<char> folderPlayVideoVr_;  // per video: 180 / 360 (the question's "Only Flat / VR" rows)
    std::vector<std::string> folderPlayAudio_;
    // A remote folder played from its own card: path -> (size, mtime) from that listing, for the
    // slideshow's filmstrip thumbnails (which the browser's listing of the parent cannot key).
    std::unordered_map<std::string, std::pair<long long, long long>> folderPlayThumbKeys_;
    int movingScreen_ = -1;  // screen being placed with the laser, or -1
    // Web browser screen (proof of concept): the pvr-browser helper's page on a
    // floating screen; the laser acts as the mouse.
    // Browser screens live on screen slots like videos (placement, arrangement,
    // close); each has its own Chromium window. "web://" is the pseudo path the
    // screen picker uses for "open a browser here".
    static constexpr const char* kWebPath = "web://";
    BrowserHost webHosts_[VulkanRenderer::kMaxVideoSlots];
    // Plugins (docs/concepts/PLUGIN_SYSTEM_SPEC.md): fed one snapshot of the
    // screens per frame; the Plex title stands in for the tokenised URL.
    PluginHost plugins_;
    PluginRepo pluginRepo_;
    LetterboxDetector letterboxDetector_;
    void applyLetterbox(int slot);
    void applyPictureLayout(int slot, int stereo);  // the picture check's answer, come after the file opened
    std::string plexTitles_[VulkanRenderer::kMaxVideoSlots];
    std::string plexFiles_[VulkanRenderer::kMaxVideoSlots];  // server file names (plugins match scripts by them)
    void updatePlugins();
    void installPlugin(const std::string& file);  // a .pvrplugin chosen in the file browser
    int webMouseSlot_ = -1;      // browser screen the press / hover belongs to
    bool webMouseDown_ = false;
    bool webDragging_ = false;   // moved past the click slop while pressed
    float webMouseX_ = 0.0f;     // smoothed laser position, page pixels
    float webMouseY_ = 0.0f;
    float webDownX_ = 0.0f;      // where the press started
    float webDownY_ = 0.0f;
    bool webHoverValid_ = false;
    float webWheelAccum_ = 0.0f;
    // The stick belongs to the page: latched while held, and shortly after the
    // laser leaves a web screen (no screen push from a slipped hit test).
    OneEuroPose aimFilter_[2];  // laser smoothing per hand (L1)
    bool volumeDragging_ = false;  // trigger held after a click on the volume bar
    // The dock stays up while the laser rests on it (it fades 3 s after the laser leaves); a laser
    // resting there untouched lets it go after a while all the same.
    int dockHoverKey_ = -2;
    std::chrono::steady_clock::time_point dockHoverSince_{};
    // Bumper taps on a flat video (no skip pill): previous (-1) / next (+1) episode of a Plex / Jellyfin
    // show, or the previous / next video of the folder. False when a tap means nothing there.
    bool stepVideo(int slot, int dir);
    // Plays `target` of screen `slot`'s Play Folder list (the bumpers, the filmstrip, a video's end): after a
    // short wait when the current video has only just opened; a 180 / 360 one moves the playlist to the
    // main screen, and with other screens open asks first (it plays alone).
    std::string vrQuestionText(int from = -1) const;
    void playPlaylistItem(int slot, const std::string& target);
    bool otherScreensOpen(int slot) const;  // a screen other than `slot` is open or opening
    // What that tap does right now, for the button label ("" = nothing).
    std::string bumperTapText(int dir);
    // The skip pill's text for a screen ("Skip Intro" / "Skip Credits"), or "".
    const char* skipPillLabel(int slot);
    void noteFolderVideos(int slot, const std::string& path);  // fills ScreenState::folderVideos

    // ---- Picture screens (app_picture.cpp) ----
    // Opens a picture file on a screen (the folder's other pictures become its slideshow). `slot` < 0: the
    // selected screen (or the main one without multi-screen).
    // `presetList`: the folder's items already read (Play Folder on a folder card, whose folder the
    // browser is not showing): used as the slideshow's list instead of listing the folder again.
    void openPicture(const std::string& path, int slot, bool startPlaying = false,
                     const std::vector<std::string>* presetList = nullptr);
    void closePicture(int slot);                  // frees everything of a picture screen (closeMedia calls it)
    void updatePictures(float dt);                // every frame: finished decodes, slideshow timing, GIF frames
    void startPictureLoad(int slot);              // decode the slideshow's current picture
    void pictureStep(int slot, int dir);          // previous (-1) / next (+1), queued, wrapping
    void pumpPictureSteps(int slot);              // applies the queued presses (they add up)
    // The thumbnail filmstrip above the dock (docs/PICTURE_VIEWER.md section 10): builds the visible
    // window for a picture slideshow or a "Play Folder" video playlist and feeds the thumbnails.
    void updateFilmstrip(int slot);
    void filmstripSelect(int slot, int item);     // a thumbnail selected: show that item (folder index)
    // Press / release / drag on the strip; `stick` = the push that is the strip's (FilmstripStick).
    void filmstripInput(int slot, XrInputState& in, float stick);
    FilmstripRow filmstrip_;                      // the row of the strip on show (app/filmstrip.hpp)
    int filmstripSlot_ = -1;                      // which screen's folder it belongs to
    std::unordered_map<std::string, float> filmstripAspects_;  // picture shapes seen (key -> width / height)
    bool filmstripPressed_ = false;               // the trigger went down on the strip
    bool filmstripMoved_ = false;                 // ... and moved (a drag, not a click)
    float filmstripPressX_ = 0.0f;
    float filmstripLastX_ = 0.0f;
    FilmstripStick filmstripStick_;  // whether a stick push is the strip's or the video's
    int filmstripStickDir_ = 0;  // the stick's strip-scroll latch (one slide per push)
    std::chrono::steady_clock::time_point filmstripTickAt_{};  // the strip's last frame (its glide's time step)
    std::chrono::steady_clock::time_point filmstripAheadAt_{};  // when the items beyond the edges are asked for again
    void pictureToggleSlideshow(int slot);
    void pictureTurn(int slot, int quarterTurnsCw);
    void pictureShowLoaded(int slot);             // hands the decoded picture to the renderer
    void pictureFailed(int slot, const PictureJob& job);
    void pictureDock(int slot, bool selected);    // dock texts for the selected picture screen
    void pictureCycleInterval();
    void pictureToggleLoop();  // the dock's Loop pill: GIFs & Clips play once / loop (the setting)
    void pictureApplySettings(int slot);
#ifdef PIXELVR_HAVE_MEDIA
    // A .webm slide in a picture slideshow (app_picture.cpp): opened and played on the screen's video
    // engine, with the slideshow's timing on top of it.
    void startPictureClip(int slot, const std::string& path);  // open it on the clip's own engine
    void stopPictureClip(int slot, bool keepLastFrame);        // stop playback / cancel an open
    bool reapPictureClipOpen(int slot, bool* openOk);          // join a finished open; false while it runs
    bool startPendingPictureClip(int slot);                    // the slide waiting for an abandoned open starts
    void pictureClipOpened(int slot);                          // its engine is open: timing, audio, aspect
    // The clip failed to open (`network`: the share, not the file) or its decoder gave up mid-clip:
    // skip or pause like a picture.
    void pictureClipFailed(int slot, bool network);
    // A picture screen's .webm clip whose open() thread still owns the engine: its fields are not safe
    // to read on the frame thread yet (the video path keeps sc.open false until its open is joined).
    bool clipEngineOpening(const ScreenState& sc) const;
    // The slideshow clip on show whose timeline can be used (open, showing frames, a known length), else
    // null. Frame thread only; never kept across frames.
    MediaEngine* clipTimelineEngine(int slot);
#endif
    void pictureForgetPrivate();                  // vault locked: no vault name or turn stays
    void pictureOrientationUpdate();              // every frame: the vault store, finished writes of a turn
    // A picture on a share as the browser (or Play Folder) listed it: size and date, which key its thumbnail
    // and its remembered turn. False when it is not listed (a local file: the worker looks).
    bool pictureListedStamp(const std::string& path, long long& size, long long& mtime) const;
    // The remembered turn of a picture, with the listed size and date where it has them (0 = none).
    int pictureRememberedOrientation(const std::string& path);
    // A picture's turn changed (turned, written into the file, dropped): its thumbnails are made again.
    void pictureOrientationChanged(const std::string& path);
    void updateStalls(std::chrono::steady_clock::time_point now);  // "Buffering..." on a stalled stream
    bool webStickLatched_ = false;
    std::chrono::steady_clock::time_point webStickUntil_{};
    // YouTube / Browser tabs: pick a screen (or use the main one) for `url`;
    // `kiosk` = just the page (YouTube), else a full browser with toolbar.
    void openWebScreen(const std::string& url, bool kiosk, bool forceIncognito = false);
    // Opens `url` on `slot`; a browser of the same kind already there opens it
    // in a new tab (kiosk: navigates).
    void loadWeb(int slot, const std::string& url, bool kiosk, bool forceIncognito = false);
    std::string pendingWebUrl_;  // page waiting for the "play where?" choice
    bool pendingWebKiosk_ = false;
    bool pendingWebIncognito_ = false;
    // In-app keyboard typing straight into a browser screen's focused field
    // (-1 = the keyboard edits its own text as usual).
    int kbWebSlot_ = -1;
    void openWebKeyboard(int slot, const BrowserHost::FocusEvent* field, const XrInputState& in);
    void webCaretTo(std::size_t byteOffset);  // move the page caret along with ours
    // Dock transport for the selected screen: its video, or on a browser
    // screen the page's main video (media bridge).
    bool curPaused();
    double curPosition();
    // Timeline [curTimelineStart, curDuration] in media time; 0 duration = no
    // timeline (nothing playing, a livestream without rewind).
    double curDuration();
    double curTimelineStart();  // livestreams: oldest point to rewind to
    int curLive();              // 0 = not live, 1 = live but behind, 2 = at the live edge
    void curTogglePause();
    void curSeek(double t);
    bool webSeekBlocked() const;  // ad playing on a streaming page
    void curSeekRelative(double d);
    float movingDistance_ = 3.0f;
    std::string pendingPlayPath_;  // file waiting for the "play where?" choice
    std::vector<std::string> pendingPlaylistTracks_;
    std::vector<PlaylistStore::LibraryEntry> pendingPlaylistItems_;
    std::shared_ptr<LinkedPlaylist> pendingThisPlaylist_;
    int pendingThisPlaylistSlot_ = -1;

#ifdef PIXELVR_HAVE_MEDIA
    ScrubPreview scrubPreview_;  // timeline hover keyframe preview (selected screen)
    // `fromQueue`: the music queue picked this track (it starts from the top,
    // keeps the queue, and leaves open menus alone).
    // `playlistStep`: a step within the screen's "Play Folder" playlist (bumper, filmstrip, the end of
    // a video: App::playPlaylistItem) - it keeps that screen's playlist (folder_media.hpp).
    // `reload`: the file playing is re-opened where it was (a track / format change, the decoder-free
    // reopen) - not the same file opened again from the browser, which ends its folder playlist.
    void loadMedia(const std::string& path, int slot = -1, bool fromQueue = false, bool playlistStep = false,
                   bool reload = false);
    void cancelPendingOpen(int slot, bool wait = false);  // wait: join even a stuck open (exit only)
    bool startingDeferredLoad_ = false;  // the UI part of loadMedia already ran when it was requested
    // Tap-vs-hold gates for the bumpers: counted on release, and only when the bumper was not
    // used as a shift meanwhile (held long, a stick moved, the other bumper held, or a menu open).
    BumperTapGate nextTapGate_;
    BumperTapGate prevTapGate_;
    // The right stick's gesture: 0 none, 1 up / down (distance, size, zoom), 2 left / right (scrub).
    // The other direction needs a firm push until the stick is back in the middle.
    int stickAxis_ = 0;
    bool panShiftLatched_ = false;       // 360/180: bumper + stick pan lasts until the sticks are centred
    void finishLoadMedia(int slot, const std::string& playlistError);
    // Subtitles from outside the file (media/subtitle_sources.hpp): asked for when a file has opened,
    // added to the screen's track list when the worker has them.
    SubtitleFinder subtitleFinder_;
    void startSubtitleLookup(int slot, const BrowserHost::PlexPlay* play);
    void pollSubtitleLookups();
    void addFoundSubtitles(int slot);
    void pollMediaOpens(std::chrono::steady_clock::time_point now);
    void buildMusicQueue(int slot, const std::string& path, const AudioTags* currentTags = nullptr);  // Play Folder on an audio file
    // Empties `slot` for new content, keeping its place in the screen layout.
    void clearSlotKeepLayout(int slot);
    void applyAudioFollow();  // audio-follow on: only the selected screen is heard
    bool lastLoadFailed_ = false;  // the hub stays open to show why
    // Short head-locked notice (e.g. software decoding because another process
    // holds the hardware decoder), shown until noticeUntil_.
    std::string notice_;
    std::chrono::steady_clock::time_point noticeUntil_{};
    std::string chapterKey_;       // whose chapters the timeline shows
    // Chromium missing: the install dialog (action menu page 9), and the
    // browser screen to open once it is installed.
    ChromiumInstaller chromiumInstaller_;
    int installWebSlot_ = -1;
    std::string installWebUrl_;
    bool installWebKiosk_ = false;
    void showChromiumDialog();  // (re)builds page 9 for the installer's state
    // Perf log accumulators (milliseconds since the last PERF line).
    double perfFeedMs_ = 0.0;
    double perfFrameMs_ = 0.0;
    double perfViewCpuMs_ = 0.0;
    uint64_t perfLastLate_ = 0;
    uint64_t perfLastWaits_ = 0;
    // 5-second video smoothness + 2D-to-3D PERF window (logged both with and without 2D3D).
    std::chrono::steady_clock::time_point perf5sAt_{};
    uint64_t perf5sLastLate_ = 0;
    uint64_t perf5sLastWaits_ = 0;
    uint64_t perf5sLastDecoded_ = 0;
    uint64_t perf5sPresented_ = 0;
    int perf5sLastSlot_ = -1;
    void playQueueTrack(int slot, int index);
#ifdef PIXELVR_HAVE_MEDIA
    // Gapless music: arms the engine's next track near the end, takes the engine's track change
    // (onGaplessAdvance: queue, tags, view; no loadMedia), else the normal next-track open at eof.
    void updateGapless(int slot);
    void onGaplessAdvance(int slot, const MediaEngine::TrackChange& tc);
    // The audio part of finishLoadMedia that a gapless change repeats: tags, the queue row, the view.
    void applyMusicTrackInfo(int slot, const std::string& path, int queueIndex);
#endif
    void updateMusicView(int slot);
    float musicScrollAccum_ = 0.0f;
    // The music library (docs/MUSIC_PLAYER.md stage 7; app_music_library.cpp). The index runs while Settings >
    // Playback > Background Music is on, in a build that has the library (app/music_library_switch.hpp).
    MusicIndex musicIndex_;
    bool musicIndexStarted_ = false;
    bool musicLeftoversGone_ = false;  // without the library: an earlier build's files were looked for
    bool musicIndexOn_ = false;  // the setting as last applied
    void updateMusicIndex();     // init and every frame: starts it, or stops its scan when it was turned off
    // Files or folders that went into the vault or were deleted: the index (and, into the vault, the album
    // cover cache) forgets them. Also while the library is off: what it kept from before must go.
    void musicForget(const std::vector<std::string>& paths, bool intoVault);
    void musicPurgePrivate();    // a share became a vault share, or the vault moved
    void noteMusicPlayed(int slot);  // a track of `slot` started: Recently played
    // Album covers for the library's cards: 256 px, also kept on disk (hashed names, never private paths).
    MusicRowCovers musicCovers_{albumCoverOptions()};
    // The playlists' songs, read on a worker, for the tab's Playlists and Recent.
    MusicPlaylists musicPlaylists_;
    bool musicPlaylistsHistory_ = false;  // the history's playlists have been asked for
    void refreshMusicPlaylists(bool forgetAll = false);
    // The hub's Music tab. It lies over the Files tab as Downloads does: the browser stays open under it.
    bool musicLibraryOpen_ = false;
    bool musicLibraryVisited_ = false;  // opened once already (it comes back as it was left)
    bool musicSectionUndecided_ = false;  // the very first time: Playlists, or Recent when there are none
    musiclib::View musicLibraryView_;
    musiclib::Frame musicLibraryFrame_;  // as published this frame
    // The side panel's Library tab: the same pages, small.
    musiclib::View musicPanelView_{musiclib::View::Panel};
    musiclib::Frame musicPanelFrame_;
    bool musicPanelViewVisited_ = false;
    bool musicPanelSectionUndecided_ = false;
    float musicPanelScrollHeld_ = 0.0f;  // seconds the stick has been scrolling it
    // While a click on the panel's Library is handled: subjects, starts and notices are the panel's.
    bool libraryInPanel_ = false;
    musiclib::View& libraryView() { return libraryInPanel_ ? musicPanelView_ : musicLibraryView_; }
    const musiclib::View& libraryView() const { return libraryInPanel_ ? musicPanelView_ : musicLibraryView_; }
    void openPanelLibrary();       // the panel's tab was clicked
    void publishPanelLibrary();    // every frame, after publishMusicLibrary
    void openFullLibrary();        // the hub's Music tab, where the panel's Library is
    musiclib::FrameInput libraryFrameInput(int musicSlot) const;
    void feedLibraryCovers(const musiclib::Frame& frame);
    int libraryStartScreen() const;  // the music screen whose queue a start replaces, -1: the side panel
    void updateMusicSwitch();      // every frame: with Music off no background music is left
    bool musicTabShown() const;    // the hub shows the Music tab
    void openMusicTab();
    void rescanMusicSometimes();
    void openMusicSection(musiclib::Section s);
    void publishMusicLibrary();    // every frame: its page for the renderer, or hidden
    void updateMusicLibraryNav(XrInputState& in, std::chrono::steady_clock::time_point now, int sbHover, bool laserActs,
                               bool& interacted);
    bool musicLibraryBack();       // B: false on a section's own page
    void activateMusicHit(int hit);
    // What Options and the page's own buttons are about: ids and paths, they outlive a new snapshot.
    struct LibrarySubject {
        musiclib::Subject kind = musiclib::Subject::Nothing;
        uint64_t id = 0;    // album / artist / playlist (also a playlist song's)
        std::string path;   // song, library folder
        int at = 0;         // a playlist song's row
        bool ownPage = false;
    };
    enum class LibraryStart { Song, Play, Shuffle };
    // Songs of the library as the new queue. `clicked`: the song to start with (Song).
    bool playLibraryTracks(const std::vector<uint32_t>& tracks, int clicked, LibraryStart how, const MusicSource& source);
    bool startScreenQueue(int slot, const std::vector<std::string>& paths, int at, const MusicSource& source);  // on a music screen
    void playLibrarySubject(const LibrarySubject& s, LibraryStart how);  // all of an album / artist, or one song
    // A playlist file, from song `clicked` (Song). Its file is read again, so the queue can be saved back.
    bool playLibraryPlaylist(uint64_t id, int clicked, LibraryStart how);
    void supersedeMusicOpens();  // the newest thing the user opened: nothing still being read replaces it
    bool addLibraryPathsToQueue(const std::vector<std::string>& paths, bool playNext);
    LibrarySubject musicMenuSubject_;
    LibrarySubject librarySubjectOfPage() const;
    LibrarySubject librarySubjectOfItem(int item) const;
    std::vector<uint32_t> librarySubjectTracks(const LibrarySubject& s) const;
    std::vector<std::string> librarySubjectPaths(const LibrarySubject& s) const;  // what of it can be played now
    MusicSource librarySubjectSource(const LibrarySubject& s) const;
    static std::string musicPlaceName(const std::string& path);  // FrameInput::placeName
    // Library folders: Files' and the tab's Add / Remove, and Try Again / Sign In of what cannot be reached.
    bool addMusicFolder(const std::string& path);
    void removeMusicFolder(const std::string& path);
    void retryMusicFolder(const std::string& path);
    void retryMusicPage();
    std::string musicFolderReason(const std::string& path) const;  // why it can't be one ("" = it can)
    void openLibraryMenu(const LibrarySubject& s);
    void chooseLibraryMenu(const std::string& opt, XrInputState& in);
    void showInFiles(const musiclib::FilesPlace& place);
    std::chrono::steady_clock::time_point musicRescanAt_{};  // the Music tab looks for new files again from here on
    static MusicRowCovers::Options albumCoverOptions();
    MusicSource pendingMusicSource_;      // what the next loadMedia(pendingMusicSourcePath_) was started from
    PlaylistStart pendingPlaylistStart_;  // and for a playlist: where it starts
    std::string pendingMusicSourcePath_;
    void clearPendingMusicSource() {
        pendingMusicSourcePath_.clear();
        pendingMusicSource_ = {};
        pendingPlaylistStart_ = {};
    }
    MusicRowCovers musicRowCovers_;  // R2: the queue rows' cover thumbnails (worker; shares paced)
    // R2: the renderer had no thumbnail slot free for a row cover: no copy / upload is tried before this.
    std::chrono::steady_clock::time_point musicRowCoverRefusedUntil_{};
    std::chrono::steady_clock::time_point musicRowCoverAheadRefusedUntil_{};  // the same, for rows not on view
    // Online lyrics (LRCLIB): one worker for every music view (a channel per view slot), opt-in.
    OnlineLyrics onlineLyrics_{defaultOnlineLyricsCacheDir()};
    uint64_t onlineLyricsTokens_ = 0;
    void updateOnlineLyrics(int slot, const std::string& path, const std::string& artist, const std::string& title,
                            const std::string& album, double duration, bool engineHolds);
    void searchLyricsOnline(int slot);  // the empty Lyrics tab's "Search online" button
    // The Lyrics tab's tools (lyrics plan 2026-12-21): the round button (open / close the row), the timing
    // nudge (- / + / back to 0) and "Wrong lyrics" (Try another match / Remove) for lyrics from LRCLIB.
    void lyricsToolAction(int slot, int hitId);
    // A music ScreenState moved between slots `a` and `b` (Minimize / Maximize swap them): the lookups ran on
    // the old slots' channels, so they are cancelled and a lookup that was running is asked again.
    void onlineLyricsSlotsSwapped(int a, int b);
    // R3: a queue row lifted by the laser (drag and drop): the view's slot (a screen or the panel's),
    // the row, its track (a queue change under the drag ends it) and the edge scroll's pace.
    int musicDragSlot_ = -1;
    int musicDragRow_ = -1;
    std::string musicDragPath_;
    std::chrono::steady_clock::time_point musicDragNextScroll_{};
    void endMusicDrag();
    void switchTracks(bool byLanguage);  // reload current media at its position
    // Preferred subtitles (Settings > Playback): the track the setting picks for what is open
    // on `slot` (-1: none), and the note shown on the screen when it switched one on.
    int preferredSubtitleTrack(int slot);
    void noteAutoSubtitle(int slot, int track);
#endif

    // Picture work on the frame thread (app_picture.cpp, also without the media engine): the texture
    // upload (the big still copy + mip chain that used to stall the view) and the folder listing when a
    // picture opens. Window totals + the current frame's, so a slow frame can say which step took it.
    double perfUploadMs_ = 0.0;
    uint64_t perfUploads_ = 0;
    double perfListMs_ = 0.0;
    double perfFrameUploadMs_ = 0.0;
    int perfFrameUploads_ = 0;
    double perfFrameListMs_ = 0.0;
    uint64_t perfSlowFrames_ = 0;
    double perfWorstFrameMs_ = 0.0;
    // Hands a decoded picture (or an animated frame) to the renderer and times it for the PERF lines.
    void uploadPictureFrame(int slot, const uint8_t* rgba, int width, int height);

    std::atomic<bool> watchdogRunning_{false};
    std::thread watchdogThread_;
    std::atomic<int64_t> lastFrameHeartbeatMs_{0};
    // The frame loop's own stack when it stops: a hang we cannot reproduce here (docs section 10.5).
    StallWatchdog stallWatchdog_;
    std::atomic<bool> pendingAutoLock_{false};
    std::atomic<bool> pauseOnRemoval_{true};  // settings mirrors for the watchdog thread
    // What each screen shows, for the watchdog thread: 0 none, 1 media, 2 web, 3 picture slideshow clip
    // (a playing .webm has sound, so headset removal must pause its engine like a video's).
    std::atomic<int> screenKind_[VulkanRenderer::kMaxVideoSlots] = {};
    void pauseMediaForAbsence();
    // The watchdog paused playback because the headset was removed (pause-on-removal): the picture
    // slideshow holds its advance until the headset is worn again and the engines start again.
    std::atomic<bool> playbackPausedForAbsence_{false};
    // Counts the user's returns (the watchdog, on every return; any thread may read it). The frame thread
    // compares it with absenceReturnSeen_ and gives each running slideshow picture a whole interval again,
    // as it does after a gap of more than 1.5 s without frames (frameGapResume_): the runtime stops the
    // frame loop while the headset is off, and a picture must not switch the moment the user looks again.
    std::atomic<uint32_t> absenceReturnSerial_{0};
    uint32_t absenceReturnSeen_ = 0;
    bool frameGapResume_ = false;
    std::atomic<bool> pauseLivestreams_{false};
    std::chrono::steady_clock::time_point lastGripFullRelease_{};
    void watchdogLoop();

    // Power log (Settings > Power Log) and the stats overlay's watts: the monitor samples once a
    // second on its own thread; the frame loop hands it the app's state once a second.
    PowerMonitor power_;
    std::chrono::steady_clock::time_point powerStateLast_{};
    int powerFrames_ = 0;
    bool powerLogFailed_ = false;  // the CSV could not be opened: no retry until the setting is toggled
    void updatePowerLog(std::chrono::steady_clock::time_point now);
    std::string powerStateRow(double renderFps);

    passthrough::Blend passthroughBlend_;  // fades the room in and out (updated once a frame)
    // The real room on a button (Options during playback): app/look_around.hpp decides, this carries it out.
    // `raw`: the input as it was read; `gated`: the vault combo owns the buttons; `in`: what the rest gets.
    look::LookAround look_;
    void updateLookAround(const XrInputState& raw, bool gated, std::chrono::steady_clock::time_point now,
                          XrInputState& in);
    look::Source lookSource(int i);
    bool lookWebHeld_[VulkanRenderer::kMaxVideoSlots] = {};  // this page was told to hold its media
    static void quietForLook(XrInputState& in);
    // Slideshows and their clips stand still: the headset is off (pause-on-removal), or looking around.
    bool picturesHeld() const {
        return playbackPausedForAbsence_.load(std::memory_order_relaxed) || look_.holding();
    }
    // Benchmark mode (pixelvr --bench): the script's lines, the next one to run, the step being
    // measured (the power log's "bench" column) and what the runner waits for.
    std::string benchScriptPath_;
    bool benchActive_ = false;
    std::vector<std::string> benchLines_;
    size_t benchPc_ = 0;
    std::string benchStep_;
    std::chrono::steady_clock::time_point benchUntil_{};
    int benchWaitSlot_ = -1;              // an "open" still running on this slot
    std::chrono::steady_clock::time_point benchWaitDeadline_{};
    int benchWantProj_ = -1, benchWantStereo_ = -1;  // format to apply once it is open (-1: as detected)
    bool benchSizeSet_ = false;  // a "size" command ran: steps keep the scripted screen sizes
    bool startBench();
    void updateBench(std::chrono::steady_clock::time_point now);
};

} // namespace pixelvr
