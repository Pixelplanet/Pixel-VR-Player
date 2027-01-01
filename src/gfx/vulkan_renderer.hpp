#pragma once

#include "app/music_library_view.hpp"
#include "app/music_queue.hpp"
#include "gfx/hub_rail.hpp"
#include "gfx/screen_picker_layout.hpp"
#include "gfx/stats_layer.hpp"
#include "gfx/text_atlas.hpp"
#include "media/depth3d.hpp"
#include "media/hdr_tone.hpp"
#include "ui/button_labels.hpp"
#include "ui/settings_layout.hpp"
#include "ui/settings_picker.hpp"
#include "ui/ui_colors.hpp"
#include "util/chapter.hpp"
#include "util/lens_shape.hpp"
#include "util/math.hpp"
#include "xr/openxr_headers.hpp"
#include "xr/xr_context.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pixelvr {

// Pages of the action menu (ActionMenuData::page). The numbers are part of nothing outside the code.
namespace menupage {
enum : int {
    Main = 0,          // File Actions
    MoveTo = 1,        // (old fixed destinations list; plain list page)
    DownloadJob = 1,   // a download's Options menu (the Downloads tab): the same plain list page
    Confirm = 2,       // two buttons: delete, share delete, folder download
    ShareLogin = 3,    // sign in to a share that asked for a login (user name, password, save switch)
    ShareEditor = 4,   // network share form
    Format = 5,        // Change 3D / VR Format (and every page from here on is a plain list unless named)
    ScreenPicker = 6,  // "Play on which screen?"
    Arrange = 8,       // Arrange Screens
    Chromium = 9,      // install the browser engine
    VrQuestion = 10,   // "play as VR?"
    Tracks = 11,       // audio / video tracks
    FolderPlay = 12,   // "Play Folder" on a folder: pictures & clips, or videos? (a plain list page)
    PlaylistPicker = 13, // Add to Playlist
    PlaylistSaveFailed = 14,
    Library = 16,      // Options in the Music tab
    SettingPicker = 15,  // a Settings choice whose options do not fit its card: one row per option + its explanation
    Choice = 17,       // a question with three or more answers (Keep / Delete / Cancel): a plain list
};
// The pages drawn and pointed at as a plain list of rows (every new list page belongs here, or it
// opens as an empty box).
inline bool isPlainList(int page) {
    return page == Main || page == MoveTo || page == Format || page == Tracks || page == Chromium ||
           page == VrQuestion || page == FolderPlay || page == PlaylistPicker || page == PlaylistSaveFailed ||
           page == Library || page == Choice;
}
}  // namespace menupage

struct DrmVideoFrame;
struct GltfMesh;

// Owns the Vulkan device (created through OpenXR) and the per-eye render
// resources. For Phase 0/1 it draws a pose-anchored test triangle into each eye
// swapchain image; later phases render the video projection meshes here.
class VulkanRenderer {
    friend struct MusicAppTest;
    friend struct Depth3DAppTest;
public:
    VulkanRenderer() = default;
    ~VulkanRenderer();

    VulkanRenderer(const VulkanRenderer&) = delete;
    VulkanRenderer& operator=(const VulkanRenderer&) = delete;

    // Creates the Vulkan instance, physical device, logical device, and queue
    // via the OpenXR XR_KHR_vulkan_enable2 helpers on `xr`.
    // Starts building the UI font atlases on worker threads (CPU only, about a
    // second each), so they are ready by the time the session starts. Call it
    // first thing; initText() waits for them (or builds them itself).
    void prebuildFonts();
    bool createDevice(XrContext& xr);

    // The graphics binding to pass to XrContext::createSession.
    const XrGraphicsBindingVulkan2KHR& graphicsBinding() const { return binding_; }

    // Picks a preferred color format from the runtime-supported list.
    int64_t chooseColorFormat(const std::vector<int64_t>& runtimeFormats) const;

    // Builds the render pass, pipeline, image views, and framebuffers for the
    // provided per-eye swapchains.
    bool createRenderResources(const std::vector<ViewSwapchain>& swapchains);

    // Recreates the MSAA target, depth target, image views, and framebuffers
    // when swapchains are recreated or dynamically resized for supersampling.
    bool recreateSwapchainTargets(const std::vector<ViewSwapchain>& swapchains);

    void waitIdle() const;

    // Records and submits the draw for one eye. Invoked by XrContext::renderFrame.
    void renderView(uint32_t viewIndex, uint32_t imageIndex, const XrView& view,
                    const ViewSwapchain& swapchain);

    // Composition layers: the panel UI (hub, dock, modals, keyboard) and the
    // flat video / browser screens are drawn once into their own swapchains
    // and the compositor places them in the world as quads / cylinders, so
    // they stay sharp at any eye-buffer resolution (and video is downsampled
    // with a proper filter). Call after createRenderResources; the eye passes
    // then skip what the layers show.
    bool createLayerResources(XrContext& xr, int64_t colorFormat);
    void setUiLayerEnabled(bool on) { uiLayerEnabled_ = on; }
    bool uiLayerLive() const { return uiLayerEnabled_ && uiLayerReady_; }
    // XrContext::renderFrame callbacks: the UI layer before the eye passes
    // (its GPU work overlaps them), the screen and cursor layers after (they
    // need this frame's screen poses).
    void renderLayersBefore(XrContext& xr, const XrView* views, uint32_t viewCount,
                            std::vector<CompositionLayer>& out);
    void renderLayersAfter(XrContext& xr, const XrView* views, uint32_t viewCount,
                           std::vector<CompositionLayer>& out);

    // Uploads a decoded NV12 frame (luma + interleaved chroma) into the video
    // textures, creating or resizing them as needed. Safe to call once per frame.
    // `hdr`: the frame's HDR tags (docs/HDR_TO_SDR.md); an HDR frame is resolved to SDR
    // into the resolve image at the end of the upload, and its readers then sample that.
    // Default none: never converted (every SDR caller keeps today's path).
    void updateVideoTexture(int width, int height, const uint8_t* y,
                            const uint8_t* uv, int colorspace, bool fullRange,
                            int slot = 0, const HdrInfo& hdr = HdrInfo{});

    // Imports a decoded DMA-BUF frame (drm_prime) as a YCbCr image sampled
    // through a VkSamplerYcbcrConversion, replacing the CPU NV12 upload. Resolves
    // ownership of frame.fd (imports it into Vulkan or closes it) and clears it.
    void updateVideoDmabuf(DrmVideoFrame& frame, int slot = 0);
    // Test hook (tools/hdr_render_test.cpp), never called by the player: a P010 frame
    // uploaded from CPU memory stands in for the decoder's dma-buf, so the hardware path
    // (the YCbCr sampler resolve and the direct 180/360 sphere) runs on any Vulkan device
    // with sampler YCbCr conversion (PIXELVR_P010_TEST=1 before createDevice). `y` and
    // `uv` hold P010 words, the 10 bits in the high bits of each uint16, uv interleaved.
    bool updateVideoP010Test(int width, int height, const uint16_t* y, const uint16_t* uv,
                             int colorspace, bool fullRange, int slot, const HdrInfo& hdr);
    // Test hooks (tools/hdr_render_test.cpp), never called by the player: the slot's HDR curve
    // objects, to check they survive a software detour on the same screen (they must: the HDR
    // pipelines built on their set layout and immutable sampler live on).
    VkImage hdrCurveImageForTest(int slot) const { return videoSlots_[slot].hdrCurveImage; }
    VkDescriptorSetLayout hdrCurveSetLayoutForTest(int slot) const { return videoSlots_[slot].hdrCurveSetLayout; }
    // Releases the imported dma-buf frame and the decoder's capture-buffer ref
    // while keeping the resolved image on screen; call before the decoder seeks
    // or a new clip opens so the hardware decoder can reclaim its buffers.
    // keepPicture (seeking): a 180/360 frame drawn straight from the decoder
    // is first copied, so it stays on screen until the next frame arrives.
    void releaseVideoFrame(int slot = 0, bool keepPicture = false);
    // Video slots: slot 0 is the main screen (also 360/180); slots 1..2 are the
    // extra flat screens of multi-screen mode.
    static constexpr int kMaxVideoSlots = 3;
    bool hasVideo(int slot = 0) const { return videoSlots_[slot].hasVideo; }
    void clearVideo(int slot = 0) {
        videoSlots_[slot].hasVideo = false;
        clearVideoDepth(slot);
    }

    // 2D-to-3D GPU depth parallax: uploads a normalized 512x288 depth map
    // (0 = far, 65535 = near) asynchronously without blocking the XR frame thread,
    // and smoothly cross-fades between previous and new depth maps over several
    // XR frames (snapping on scene cuts).
    void setVideoDepthConfig(int slot, bool enabled, const Depth3DParams& params);
    bool updateVideoDepth(int slot, int width, int height, const uint16_t* depth16,
                          bool sceneCut, double* uploadMsOut = nullptr);
    void advanceVideoDepth(int slot, float dt);
    void clearVideoDepth(int slot);
    // The same for a still picture (setPictureSlot): one map per picture, in the picture's own shape. While it is
    // on the screen layer holds a view per eye, also before the map is there (both flat then), so nothing is
    // rebuilt when the depth eases in. A new picture (updateWebFrame) drops the map of the one before.
    // `atOnce`: no ease-in (the map was ready before the picture was shown).
    void setPictureDepthConfig(int slot, bool enabled, const Depth3DParams& params);
    bool updatePictureDepth(int slot, int width, int height, const uint16_t* depth16, bool atOnce);
    void advancePictureDepth(int slot, float dt);
    void clearPictureDepth(int slot);
    bool pictureDepthShown(int slot) const {
        return slot >= 0 && slot < kMaxVideoSlots && pictureDepth_[slot].state.hasMap;
    }
    // Async 512x288 RGBA readback from the hardware-decoded resolve target for
    // the depth worker, keeping zero-copy hardware decode active.
    void setDepthGrabWanted(int slot, bool wanted);
    void discardDepthGrab(int slot);
    bool takeDepthGrab(int slot, std::vector<uint8_t>& rgbaOut, uint64_t& serialOut);

    enum class ProjectionMode { Flat, Equirect360, Equirect180 };
    enum class StereoMode { Mono, SideBySide, TopBottom };
    void setProjectionMode(ProjectionMode mode) { projectionMode_ = mode; }
    ProjectionMode projectionMode() const { return projectionMode_; }
    // The lens of an immersive (180 family) video: equirectangular by default, or a fisheye circle of
    // hAngle degrees across the eye's width. Meaningful only with Equirect180; the other modes ignore it.
    void setLensShape(const LensShape& lens) { lensShape_ = lens; }
    const LensShape& lensShape() const { return lensShape_; }
    void setStereoMode(StereoMode mode) { stereoMode_ = mode; }
    // 360/180 viewpoint: zoom (>1 = content farther) and vertical tilt (radians).
    void adjustSphereZoom(float delta) {
        sphereZoom_ += delta;
        if (sphereZoom_ < 0.5f) sphereZoom_ = 0.5f;
        if (sphereZoom_ > 2.5f) sphereZoom_ = 2.5f;
    }
    void adjustSpherePitch(float delta) {
        spherePitch_ += delta;
        if (spherePitch_ < -0.6f) spherePitch_ = -0.6f;
        if (spherePitch_ > 0.6f) spherePitch_ = 0.6f;
    }
    void setSphereZoom(float z) { sphereZoom_ = z; }
    void setSpherePitch(float p) { spherePitch_ = p; }
    void adjustSphereYaw(float deltaRadians) {
        sphereYawOffset_ += deltaRadians;
        while (sphereYawOffset_ > 3.14159265f) sphereYawOffset_ -= 6.28318530f;
        while (sphereYawOffset_ < -3.14159265f) sphereYawOffset_ += 6.28318530f;
    }
    void setSphereYawOffset(float y) { sphereYawOffset_ = y; }
    float sphereZoom() const { return sphereZoom_; }
    float spherePitch() const { return spherePitch_; }
    float sphereYawOffset() const { return sphereYawOffset_; }
    // This screen's video has its two views stored the wrong way round (never for views made by 2D to 3D).
    void setSwapEyes(int slot, bool on) {
        if (slot >= 0 && slot < kMaxVideoSlots) swapEyes_[slot] = on;
    }

    // Focus (grip + stick): per-eye longitude shift, left eye +radians/2, right
    // -radians/2 (positive = picture farther); applied only to stereo 180/360 spheres.
    void setStereoFocusOffset(float radians) { stereoFocusOffset_ = radians; }

    // Multi-screen placement. Slots 1..2 are extra flat screens and are drawn
    // only while `active`; slot 0 (the main screen) follows the recenter pose
    // unless its placement is `active` (the user moved it).
    struct ScreenPlacement {
        bool active = false;
        float center[3] = {0.0f, 0.0f, -3.0f};  // app space, metres
        float yaw = 0.0f;                         // same convention as screenYaw
        float pitch = 0.0f;
        float roll = 0.0f;                        // tilted layouts: screens turn with the wall
        float scale = 1.0f;                       // 1 = the default 3.2 m wide screen
        float curvature = 0.0f;
        StereoMode stereo = StereoMode::Mono;     // slot 0 uses setStereoMode()
    };
    void setScreenPlacement(int slot, const ScreenPlacement& p) {
        if (slot >= 0 && slot < kMaxVideoSlots) screenPlacements_[slot] = p;
    }
    const ScreenPlacement& screenPlacement(int slot) const { return screenPlacements_[slot]; }
    // Arrange menu (action menu page 8): the poses the draft layout would give
    // each screen, built around the view (pivot / yaw / pitch), drawn as a live
    // preview. `preset` = highlighted list entry, `snap` = Snap edges toggle.
    void setArrangePreview(const ScreenPlacement pl[kMaxVideoSlots], const float pivot[3], float yaw,
                           float pitch, int preset, bool snap) {
        for (int i = 0; i < kMaxVideoSlots; ++i) arrangePreview_[i] = pl[i];
        for (int k = 0; k < 3; ++k) arrangePivot_[k] = pivot[k];
        arrangeYaw_ = yaw;
        arrangePitch_ = pitch;
        arrangePreset_ = preset;
        arrangeSnap_ = snap;
    }
    // "Play on which screen?" (page 6): true = show the screens as arranged
    // (preview set with setArrangePreview) instead of a row of tiles.
    void setPickerSpatial(bool spatial) { pickerSpatial_ = spatial; }
    // Multi-screen mode: outlines + "selected" highlight; ambilight follows the
    // selected screen.
    // Video screen under the laser (multi-screen mode, no UI in the way), or -1.
    int pointerScreen() const { return pointerScreen_; }
    // Screen slots ordered left-to-right as they sit around the viewer (for the
    // "play on which screen?" picker tiles).
    void screenOrderLeftToRight(int out[kMaxVideoSlots]) const;
    // World-space point where the laser hits that screen.
    const float* pointerScreenHit() const { return pointerHit_; }
    void setMultiScreen(bool active, int selectedSlot) {
        multiScreenActive_ = active;
        selectedScreen_ = (selectedSlot >= 0 && selectedSlot < kMaxVideoSlots) ? selectedSlot : 0;
    }
    void setDrawModels(bool on) { drawModels_ = on; }

    // Debug statistics overlay (FPS, decode, system load). Drawn head-locked: as its own layers over the
    // screens while a screen is a layer (renderStatsLayer), else in the eye buffers.
    void setStats(bool visible, const std::vector<std::string>& lines);

    // Background download status line, drawn head-locked near the bottom edge so
    // downloads are visible after the browser panel is closed.

    // Repositions the flat screen in front of the given head pose (headForward is
    // a world-space direction); the current viewing distance is kept.
    void recenterScreen(const float headPos[3], const float headForward[3]);
    const float* screenPivot() const { return screenPivot_; }
    float screenYaw() const { return screenYaw_; }
    float recenterPitch() const { return recenterPitch_; }
    float screenDistance() const { return screenDistance_; }
    const float* screenForward() const { return screenForward_; }
    // Moves the flat screen farther (positive) or nearer (negative), clamped.
    void adjustScreenDistance(float delta);
    // Size of the single (unplaced) main screen: 1 = 3.2 m wide. Distance and size are independent.
    float mainScreenScale() const { return mainScreenScale_; }
    // Power Saving rendering (the default): flat eye pass without MSAA, video converted at the size
    // its screen shows. Only the bench switches it (`render quality|power`); a PIXELVR_FLAT_MSAA /
    // PIXELVR_RESOLVE_HALF env var wins.
    void setPowerSavingRender(bool on) {
        if (renderModeForced_) return;
        flatSingleSample_ = on;
        resolveHalf_ = on;
    }
    bool powerSavingRender() const { return flatSingleSample_ && resolveHalf_; }
    // Settings > Screens > Soften Highlights: a shoulder on the brightest values in the
    // video shaders (range.z = 1 + 2 while on; every other shader only tests range.z > 0.5).
    void setSoftHighlights(bool on) {
        if (softHighlights_ == on) return;
        softHighlights_ = on;
        for (int s = 0; s < kMaxVideoSlots; ++s) {
            videoSlots_[s].range[2] = rangeFlag();
            ++frameSerial_[s];  // a paused screen's layer is copied again with the new curve
        }
    }
    float rangeFlag() const { return softHighlights_ ? 3.0f : 1.0f; }
    // Settings > Screens > Fix HDR Colors / HDR Brightness (docs/HDR_TO_SDR.md): whether HDR frames
    // are converted, and the gain the curves are built with. The conversion runs once per video
    // frame in the resolve, so a change applies to the next frame presented (while playing, within
    // one frame); a held picture (a paused film) is re-resolved here at once. Called from the
    // frame loop (App::run), the same thread that presents and renders.
    void setHdrConversion(bool on, float gain);
    void setMainScreenScale(float s) { mainScreenScale_ = std::clamp(s, 0.35f, 4.0f); }
    // Render-target pixels per radian at the centre of the view (for a screen shown pixel for pixel).
    float eyePixelsPerRadian() const { return eyePxPerRad_; }
    void setScreenDistance(float d) { screenDistance_ = d < 1.0f ? 1.0f : (d > 10.0f ? 10.0f : d); }
    // Parametric curvature for cinema screen: 0.0 = flat plane, 1.0 = full cylinder wrap.
    void setScreenCurvature(float c) { screenCurvature_ = c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c); }
    float screenCurvature() const { return screenCurvature_; }
    void adjustScreenCurvature(float delta) {
        setScreenCurvature(screenCurvature_ + delta);
    }


    // Transport HUD: progress in [0,1]. Drawn head-locked when visible.
    void setTransport(bool visible, float progress, bool paused,
                      double elapsedSec = 0.0, double durationSec = 0.0) {
        transportVisible_ = visible;
        transportProgress_ = progress;
        transportPaused_ = paused;
        transportElapsed_ = elapsedSec;
        transportDuration_ = durationSec;
    }
    // The VOLUME pill: the selected screen's volume (0..1) and mute.
    void setVolumeDisplay(float volume, bool muted) {
        volumeDisplay_ = volume;
        volumeMuted_ = muted;
    }

    // Music view, drawn on a screen that plays an audio file: track info beside
    // the cover (part of the video frame), and the queue on the right (controls live on the dock).
    // Rows hold only the visible window of the queue.
    struct MusicView {
        bool active = false;
        std::string title;
        std::string artist;
        std::string album;
        std::string formatLine;  // MU1 stage 6: "FLAC · 24-bit / 96 kHz · Stereo" (empty: hidden)
        std::string playlistName;
        bool playlistEdited = false;
        std::string queueInfo;  // e.g. "12 tracks  ·  48 min"
        struct Row {
            std::string title;
            std::string artist;
            std::string duration;
            bool current = false;
            std::string coverKey;  // R2: the row cover's key (musicRowCoverKey; empty: the note tile)
        };
        std::vector<Row> rows;
        int first = 0;   // queue index of rows[0]
        int count = 0;   // whole queue
        // R2 / R3 (docs/concepts/MUSIC_PLAYER_REDESIGN.md): the queue list's state (MusicQueueState).
        int current = -1;          // the track playing (the Now Playing row)
        bool playedFolded = true;  // the rows before it fold into the "Played" bar
        bool shuffle = false;      // display only (the Shuffle chip, "NEXT UP - SHUFFLED")
        int nextIndex = -1;        // the row that plays next (its NEXT badge with Shuffle on)
        int firstItem = 0;         // the item at the top of the list (scroll)
        std::string nowTimes;      // "1:48 / 4:12" on the Now Playing row
        bool saving = false;       // a Save is running (its button shows a busy dot)
        int dragRow = -1;          // R3: the row lifted by the laser (-1: no drag)
        Row dragData;              // its text and cover (it may be scrolled out of `rows`)
        bool paused = false;
        // MU1 stage 6 (decision 4): the Lyrics tab in the queue panel.
        bool lyricsTab = false;
        bool lyricsAvailable = false;
        bool lyricsSynced = false;
        std::vector<std::string> lyricRows;  // the visible window of lines
        int lyricFirst = 0;                  // absolute line index of lyricRows[0]
        int lyricCount = 0;                  // all lines
        int lyricActive = -1;                // absolute index of the line sounding now
        int lyricFocus = -1;                 // synced: absolute line held at the panel centre
                                             // (the sounding line plus the manual scroll offset)
        uint64_t lyricSerial = 0;            // bumped when the window above changes (wrap cache key)
        // A music screen: its "Minimize" button (back to the side panel) shows (kMusicHitMinimize).
        bool canMinimize = false;
        // R4 / R5 (docs/concepts/MUSIC_PLAYER_REDESIGN.md): the tab a screen shows (MusicPanelTab; the side
        // panel's comes with MusicPanel::tab), the position for its timelines (seconds; duration 0: unknown;
        // `seeking`: elapsed is where a timeline drag is), Repeat (0 Off, 1 All, 2 One), the scrolled-away
        // lyrics (their "Current line" pill), a network pause's message, and the "Up next" card's track.
        int tab = 1;
        double elapsed = 0.0;
        double duration = 0.0;
        bool seeking = false;
        int repeat = 0;
        bool lyricScrolled = false;
        std::string status;
        bool hasUpNext = false;
        Row upNext;
        // The big cover's key (the track's path; updateMusicCover uploads its picture under it).
        std::string coverKey;
        // Online lyrics (LRCLIB, owner request 2026-12-21) for a track without lyrics of its own: 0 nothing
        // (no lookup allowed: vault / private / no title), 1 the "Search online" button, 2 searching, 3 none
        // found online, 4 instrumental, 5 the lookup failed (the button again). `lyricsFromOnline`: the shown
        // lyrics came from LRCLIB (the "Lyrics from LRCLIB" source line).
        int lyricsOnline = 0;
        bool lyricsLookupOn = false;  // Settings > Look Up Lyrics Online (off: the empty tab says where it is)
        bool lyricsFromOnline = false;
        // Smooth synced lyrics (lyrics plan 2026-12-21): the fractional absolute line held at the eye position
        // (it glides between lines), each sent row's emphasis (0..1, parallel to lyricRows: size, face, glow
        // and brightness cross-fade with it), the block's fade-in, the lyrics' identity (the per-line wrap
        // cache's key), an instrumental break's dots (its absolute line, fill 0..1). lyricsOnline 8: online
        // lookups need an artist tag; 9: "Try another match" found no other.
        float lyricDisplayed = 0.0f;
        std::vector<float> lyricEmph;
        float lyricAlpha = 1.0f;
        uint64_t lyricContent = 0;
        int lyricGapLine = -1;
        float lyricGapFill = 0.0f;
        // The tools button and row (pixelvr::kLyricsTools* mask) and the timing nudge they show.
        int lyricsTools = 0;
        int lyricsNudgeMs = 0;
        // A maximized screen's Now Playing volume row: this screen's volume / mute.
        float volume = 1.0f;
        bool muted = false;
    };
    // Whether an empty Lyrics tab shows its "Search online" button (hit tests and drawing agree on it).
    static bool musicLyricsOnlineShown(const MusicView& mv) {
        return mv.active && !mv.lyricsAvailable && (mv.lyricsOnline == 1 || mv.lyricsOnline == 5);
    }
    static constexpr int kMusicRows = kMusicMaxQueueRows;
    // musicHover() ids besides queue indices (0..count-1).
    enum MusicHit {
        kMusicNone = kMusicHitNone,
        kMusicList = kMusicHitList,
        kMusicSavePlaylist = pixelvr::kMusicHitSavePlaylist,
        kMusicSaveNewPlaylist = pixelvr::kMusicHitSaveNewPlaylist,
        kMusicTabQueue = pixelvr::kMusicHitTabQueue,
        kMusicTabLyrics = pixelvr::kMusicHitTabLyrics,
        kMusicMinimize = pixelvr::kMusicHitMinimize,
        kMusicTabNow = pixelvr::kMusicHitPanelTabNow,
        kMusicUpNext = pixelvr::kMusicHitUpNext,
        kMusicLyricsFollow = pixelvr::kMusicHitLyricsFollow,
        kMusicLyricsSeek = pixelvr::kMusicHitLyricsSeek,
        kMusicLyricsOnline = pixelvr::kMusicHitLyricsOnline,
        kMusicLyricsTools = pixelvr::kMusicHitLyricsTools,
        kMusicLyricsNudgeMinus = pixelvr::kMusicHitLyricsNudgeMinus,
        kMusicLyricsNudgePlus = pixelvr::kMusicHitLyricsNudgePlus,
        kMusicLyricsNudgeReset = pixelvr::kMusicHitLyricsNudgeReset,
        kMusicLyricsAnother = pixelvr::kMusicHitLyricsAnother,
        kMusicLyricsRemove = pixelvr::kMusicHitLyricsRemove,
        kMusicTabUnavailable = pixelvr::kMusicHitTabUnavailable,
        kMusicPlayedBar = pixelvr::kMusicHitPlayedBar
    };
    // The background music's side panel (docs/concepts/MUSIC_PANEL_CONCEPT.md stage S2) takes the view
    // slot after the screens: setMusicView(kMusicPanelViewSlot, ...) fills its Queue / Lyrics body and its
    // Now Playing text, musicHover() reports this slot while the laser is on the panel.
    static constexpr int kMusicPanelViewSlot = kMaxVideoSlots;
    void setMusicView(int slot, const MusicView& view) {
        if (slot >= 0 && slot <= kMusicPanelViewSlot) {
            musicViews_[slot] = view;
            if (!view.active) musicAdaptive_[slot] = {};
        }
    }
    // A screen's music layout as last drawn (valid with musicLayoutValid).
    const MusicViewLayout& musicLayout(int slot) const {
        return musicLayouts_[std::clamp(slot, 0, static_cast<int>(kMusicPanelViewSlot))];
    }
    bool musicLayoutValid(int slot) const {
        return slot >= 0 && slot <= kMusicPanelViewSlot && musicAdaptive_[slot].valid;
    }
    // R2: the queue list's layout on a screen / the panel as last drawn (nullptr: none yet, or hidden).
    const MusicQueueLayout* musicQueueLayout(int slot) const {
        if (slot < 0 || slot > kMusicPanelViewSlot || !musicQueueLayouts_[slot].valid) return nullptr;
        if (slot < kMaxVideoSlots && !musicAdaptive_[slot].valid) return nullptr;
        return &musicQueueLayouts_[slot];
    }
    // R2: a queue row's cover thumbnail (MusicRowCovers' square RGBA), kept with the filmstrip's thumbnails
    // (same slots, same deferred freeing); `key` is MusicView::Row::coverKey.
    // False when no slot was free (every slot is on view now, or still copying): the App waits a moment.
    // `onView` false: a cover made ready ahead (a row outside the list's view). It never takes the slot of
    // another cover that a view still wants, so more wanted covers than slots do not push each other out.
    bool updateMusicRowCover(const std::string& key, const uint8_t* rgba, int width, int height, bool onView = true);
    // A view still wants this cover (each frame, for every row it sends).
    void keepMusicRowCover(const std::string& key);
    bool musicRowCoverReady(const std::string& key) const { return stripThumbFind(musicRowCoverThumbKey(key)) >= 0; }
    // R3: drag and drop in the queue. The App lifts row `row` of the view `slot` (-1: none); while it is set
    // the laser's place on that list is turned into a drop gap (before queue row `gap`) and an edge-scroll
    // direction (-1 up, +1 down); `inside` is false while the laser is off that list.
    void setMusicDrag(int slot, int row) {
        musicDragSlot_ = row >= 0 ? slot : -1;
        musicDragRow_ = row;
        if (row < 0) {
            musicDragGap_ = -1;
            musicDragEdge_ = 0;
            musicDragInside_ = false;
        }
    }
    bool musicDragTarget(int slot, int& gap, int& edge) const {
        gap = musicDragGap_;
        edge = musicDragEdge_;
        return musicDragSlot_ == slot && musicDragInside_;
    }
    // What the laser points at on a music view (and on which screen, or kMusicPanelViewSlot: the panel).
    int musicHover(int& slot) const {
        slot = musicHoverSlot_;
        return musicHoverId_;
    }
    // The side panel's state (the App owns it; the text and the queue come with setMusicView above).
    struct MusicPanel {
        bool open = false;     // popped out (the strip's panel button is lit)
        // The App lets it show beside the dock now (no UI hidden by hand, dialog, move). Beside the hub it
        // shows whenever music plays.
        bool visible = false;
        bool pinned = false;   // stays while the dock fades
        int tab = 0;           // MusicPanelTab
        bool paused = false;
        double elapsed = 0.0;  // seconds; duration 0 = not known
        double duration = 0.0;
        float volume = 1.0f;
        bool muted = false;
        int repeat = 0;        // MusicQueue::Repeat as int (0 Off, 1 All, 2 One)
        bool shuffle = false;
        std::string cover;     // the track's path (the cover thumbnail's key)
        std::string status;    // a network pause's message (replaces the times)
        // A refusal / result for a click on the panel (e.g. why Maximize did nothing) as a pill under the
        // header (the hub's toast is not on screen beside the dock).
        std::string notice;
        bool noticeWarn = false;
    };
    void setMusicPanel(const MusicPanel& p);
    // True while the panel is on screen (its layer or the eye-pass fallback draws it).
    bool musicPanelShown() const { return musicPanelDrawn_; }
    // It stands beside the hub (else beside the dock), as last drawn.
    bool musicPanelBesideHub() const { return musicPanelAtHub_; }
    // The laser is on the panel (it takes the ray); x across it in panel-local metres for a bar drag.
    bool musicPanelFocused() const { return musicHoverSlot_ == kMusicPanelViewSlot; }
    float musicPanelPointerX() const { return musicPanelPointerX_; }
    // The panel's layout as last drawn (the App maps a bar drag with it).
    const MusicPanelLayout& musicPanelLayout() const { return musicPanelLayout_; }
    // R5: a music view's big cover (the playing track's picture from MediaEngine::takeCoverPicture, any
    // shape: drawn centre-cropped to a square), for a screen (0..kMaxVideoSlots-1) or the side panel
    // (kMusicPanelViewSlot). `key`: MusicView::coverKey; until it matches, the note tile shows.
    void updateMusicCover(int viewSlot, const std::string& key, const uint8_t* rgba, int width, int height,
                          uint64_t serial);
    void clearMusicCover(int viewSlot);
    bool musicCoverReady(int viewSlot, const std::string& key) const {
        const int ts = musicCoverThumbSlot(viewSlot);
        return ts >= 0 && cardThumbs_[ts].ready && cardThumbs_[ts].path == key;
    }
    // Where the laser is across a music screen (model units, x -1.6..1.6) for a timeline drag.
    float musicScreenPointerX() const { return musicScreenPointerX_; }

    // Livestream: 0 = no, 1 = live but behind, 2 = at the live edge. The
    // timeline's right end is then live and the readout shows "LIVE".
    void setTransportLive(int live) { transportLive_ = live; }
    // Chapters of the selected screen's video: marks on the timeline, the
    // current chapter's title above it, the hovered one's in the scrub bubble.
    void setTransportChapters(const ChapterList& chapters) { transportChapters_ = chapters; }
    // Plugins: a heat strip above the timeline (equal-width bins across the
    // whole duration, heat 0..1, < 0 = no data; empty hides it) and one live
    // gauge pill above the dock (value < 0 hides it).
    void setTransportHeat(std::vector<float> bins) { transportHeat_ = std::move(bins); }
    void setHeatStyle(int style) { heatStyle_ = style; }  // 0 = bars, 1 = smooth line graph
    void setPluginGauge(const std::string& label, float value) {
        pluginGaugeLabel_ = label;
        pluginGaugeValue_ = value;
    }
    // True when the pointer is over the clickable total/remaining time readout.
    bool pointerOnTimeToggle() const { return pointerOnTimeToggle_; }
    void toggleTimeDisplay() { timeShowRemaining_ = !timeShowRemaining_; }

    struct BrowserItem {
        std::string name;
        std::string path;
        std::string detail;
        std::string tag;
        std::string durationTag;
        std::string sizeTag;
        std::string resolutionTag;
        std::string codecTag;
        std::string previewPath;
        bool isDir = false;
        bool isVideo = false;
        bool isBack = false;
    };

    struct DownloadItem {
        std::string label;
        int state = 0;          // 0=active, 1=done, 2=failed, 3=stopped, 4=queued
        float progress = 0.0f;  // 0.0 to 1.0
        std::string detail;
        bool paused = false;    // active job is paused
        // The list is flat rows: a job's own row (file = -1), then its files' rows while the folder
        // is open. `job` is the job's index in the app's list, `file` the file's index in the job.
        int job = -1;
        int file = -1;
        int jobState = -1;      // the job's state (a file row follows its job under the filter)
        bool expandable = false;  // a folder whose file list is known: the arrow opens it
        bool expanded = false;
        int fileState = -1;     // -1: a job row; else a kDlFile... value below
        bool fileButtons = false;  // a file row's small Pause / Resume and Stop buttons
        bool canRetry = false;     // a stopped/failed job row draws its Retry button only when the
                                   // job can be retried (dlmodel::jobRetryable: not one whose files
                                   // were stored in the vault)
    };
    // A file row's state (Browser::kFile...): what its row says and which buttons it shows.
    enum : int {
        kDlFileWaiting = 0, kDlFileActive = 1, kDlFilePaused = 2,
        kDlFileDone = 3, kDlFileStopped = 4, kDlFileFailed = 5,
    };

    // File browser overlay: rich spatial card grid + sidebar navigation
    void setBrowserItems(bool visible, const std::string& title,
                         const std::vector<BrowserItem>& items, int selected,
                         const std::string& status);
    void setBrowser(bool visible, const std::string& title,
                    const std::vector<std::string>& rows, int selected,
                    const std::string& status);
    // `version` changes whenever the picture under `path` is a newer one (a folder card's mosaic fills
    // in as its members arrive); an unchanged path with a new version is uploaded again.
    void updateCardThumbnail(int slot, const std::string& path, const uint8_t* rgba, int width, int height,
                             uint64_t version = 0);
    // Drops the picture of `path` from a card slot (the picture went away, e.g. its folder is empty):
    // the card draws its icon instead. A slot holding another path is left alone.
    void clearCardThumbnail(int slot, const std::string& path);
    void clearCardThumbnails();
    // The hub's Music tab (app/music_library_view.hpp): `frame` is everything on view with its place, drawn
    // and pointed at as it is; hidden while !frame.visible. setMusicTab: whether the rail has the tab.
    void setMusicTab(bool shown);
    void setMusicLibrary(musiclib::Frame frame);
    // The side panel's Library tab, the same way (musicHover reports kMusicHitLibraryBase + musiclib::Hit).
    void setMusicPanelLibrary(musiclib::Frame frame) { musicPanelLib_ = std::move(frame); }
    // What the laser is on there (musiclib::Hit; -1 = nothing). Its header row and path are reported by
    // browserPageBtnHovered() / browserCrumbHovered(), its scrollbar by browserScrollbarHovered().
    int musicLibraryHovered() const { return musicLibHovered_; }
    // An album cover (square RGBA) for a cover slot (musiclib::Element::coverSlot: the Music tab's, then the side
    // panel's Library's, which can be on view together), and whether it is there already.
    void updateLibraryCover(int slot, const std::string& key, const uint8_t* rgba, int size);
    bool libraryCoverShown(int slot, const std::string& key) const;
    // Web browser screens: a slot marked as web shows its pvr-browser page
    // instead of video, with the slot's usual placement.
    void setWebSlot(int slot, bool web) {
        if (slot >= 0 && slot < kMaxVideoSlots) webSlots_[slot] = web;
    }
    void updateWebFrame(int slot, const uint8_t* rgba, int width, int height);
    // Picture screens: a slot that shows a still / animated picture instead of video. It rides on the web
    // screen path (an RGBA texture uploaded when it changes) but is shaped like a video screen (the
    // picture's own aspect at the usual height), drawn edge to edge without the page card's rounded
    // corners, and never takes the laser as a web page would. Turning it off frees the texture.
    void setPictureSlot(int slot, bool on);
    // 2D-to-3D can be switched on (its model is there): screens it can run on get an image with room for both
    // views from the start, so switching it does not replace the image.
    void setDepth3dAvailable(bool on) { depth3dAvailable_ = on; }
    // Frees a picture slot's still texture while the screen goes on showing a clip from the video path
    // (a .webm slide): the video is drawn once no web texture covers it. The flags stay; the next still
    // makes the texture again.
    void releasePictureTexture(int slot);
    // The slideshow shows its next slide from now on: a log line says whether its layer was replaced for it. (For a
    // report of a flash between two slides.)
    void noteSlide(int slot);
    bool slideNoted(int slot) const { return slideNoted_[slot]; }  // not logged yet
    bool pictureSlot(int slot) const { return slot >= 0 && slot < kMaxVideoSlots && pictureSlots_[slot]; }
    // width / height of the picture on that slot (16:9 until one has been uploaded).
    float pictureAspect(int slot) const {
        if (slot < 0 || slot >= kMaxVideoSlots || !pictureSlots_[slot]) return 16.0f / 9.0f;
        if (webTex_[slot].width > 0 && webTex_[slot].height > 0) {
            return static_cast<float>(webTex_[slot].width) / static_cast<float>(webTex_[slot].height);
        }
        // A .webm clip in the slideshow: the screen shows video on a picture slot, so its shape is the clip's.
        if (videoSlots_[slot].hasVideo && videoSlots_[slot].videoAspect > 0.0f) return videoSlots_[slot].videoAspect;
        return 16.0f / 9.0f;
    }
    // The dock for a picture screen: no timeline; the file name, "12 / 48" and the picture's details are
    // shown in its top groove, and the left / right pills carry picture actions (see setHudLabels).
    struct PictureDock {
        bool active = false;
        std::string name;     // file name (elided to fit)
        std::string counter;  // "12 / 48"
        std::string info;     // "4032x3024  90 deg" or "Loading..."
        bool rotateEnabled = true;
        // A slideshow clip with a known length: the groove shows the video timeline (setTransport's
        // progress / times, dragged like a video's) with only the counter beside it.
        bool timeline = false;
    };
    void setPictureDock(const PictureDock& d);
    // The dock for a music screen: SeekBack/SeekFwd become Previous/Next track,
    // Recenter becomes Repeat (Off/All/One), FormatToggle becomes Shuffle, and
    // AudioToggle is the Minimize pill when the selected music queue is eligible.
    struct MusicDock {
        bool active = false;
        bool repeatLit = false;
        bool shuffleLit = false;
        bool middleRightVisible = false;
        // Background music with no screen open (the music-only dock): the dock plays the background
        // queue and its middle-right pill is "Maximize" (brings the music screen back), always shown.
        bool background = false;
        std::string repeatLabel;
        std::string repeatTip;
        std::string seekBackTip;
        std::string seekFwdTip;
    };
    void setMusicDock(const MusicDock& d);
    // Background music: the hub's and the dock's Now Playing strip (their bottom rows, gfx/hub_strip.hpp and
    // gfx/dock_layout.hpp).
    struct MiniPlayer {
        bool active = false;
        bool paused = false;
        std::string title;
        std::string artist;
        std::string cover;
        double elapsed = 0.0;        // seconds (the strip's progress line and "1:48 / 4:12")
        double duration = 0.0;       // 0 = not known (no line, no time)
        bool showTransport = false;  // |< || >| on the strip: a screen is open (the dock is that screen's)
        bool panelOpen = false;      // the side panel is popped out (the strip's panel button is lit)
        bool seeking = false;        // the strip's seek bar is dragged (elapsed is the dragged place)
        std::string status;          // replaces the artist line (a network pause's message)
    };
    static constexpr int kMiniPlayerPrevious = 100;
    static constexpr int kMiniPlayerPlayPause = 101;
    static constexpr int kMiniPlayerNext = 102;
    static constexpr int kMiniPlayerClose = 104;  // Stop (the hub's strip only)
    // The strips' panel button (the dock's cover / title zone too): pops the side panel out / in. 100..102 are
    // both strips' |< || >|.
    static constexpr int kMusicStripArrow = 105;
    // The strip's seek bar (gfx/dock_layout.hpp kStripSeek): a click seeks there, a drag on release.
    static constexpr int kMusicStripSeek = 106;
    // The strip the laser can reach is the hub's (the hub is open), not the dock's.
    bool musicStripAtHub() const { return hubPanelVisible(); }
    // Where the laser is along that strip's seek bar (0..1, clamped), while it is anywhere on the panel's
    // plane (a drag may leave the bar). False: the laser is not on the panel plane.
    bool musicStripSeekFracAtPointer(float& frac) const;
    void setMiniPlayer(const MiniPlayer& player) { miniPlayer_ = player; }
    void updateMiniPlayerCover(const std::string& path, const uint8_t* rgba, int width, int height,
                               uint64_t version);
    void clearMiniPlayerCover();
    bool miniPlayerFocused() const { return pointerButton_ >= kMiniPlayerPrevious && pointerButton_ <= kMusicStripSeek; }
    // The free left pill (where Recenter was) on a video screen's dock: "Loop: Off" / "Loop: On".
    // `available` false hides it (no video, a web page, music, a picture screen).
    void setLoopPill(bool available, bool on);
    // The thumbnail filmstrip above the dock (docs/PICTURE_VIEWER.md section 10): for a picture
    // slideshow and for a "Play Folder" video playlist. The app keeps the row (app/filmstrip.hpp: each
    // item as wide as its picture, the same gap between all) and hands over the items in view with their
    // places; the renderer draws them cut at the strip's edges and says what the laser is on.
    // (Mirrored in gfx/dock_layout.hpp, static_asserted in vulkan_renderer.cpp.)
    static constexpr int kFilmstripCells = 7;            // the strip is as wide as this many 16:9 cells
    static constexpr float kFilmstripPitch = 0.206f;    // a 16:9 cell plus the gap
    static constexpr float kFilmstripCellW = 0.194f;    // a 16:9 cell (the widest any item is)
    static constexpr float kFilmstripCellH = 0.109f;    // (the tallest)
    static constexpr float kFilmstripGap = kFilmstripPitch - kFilmstripCellW;
    static constexpr float kFilmstripStripW = kFilmstripCells * kFilmstripPitch - kFilmstripGap;
    // Items handed over at most (the strip full of the narrowest ones, plus one beyond each edge).
    static constexpr int kFilmstripMaxItems = 36;
    // Thumbnails are kept per item (by key), not per cell: when the strip slides, an item shows the
    // texture it already has, so nothing is uploaded again (a laser drag stays steady, no flicker).
    // (+ R2: the music queue's row covers share these slots, keys "mrc:...")
    static constexpr int kMusicRowCoverSlots = 20;
    static constexpr int kStripThumbSlots = kFilmstripMaxItems + 4 + kMusicRowCoverSlots;
    // The size an item takes for its picture's shape (width / height; 0 = not known yet: a 16:9 cell).
    static void filmstripCellHalfSize(float aspect, float& hw, float& hh) {
        hw = 0.5f * kFilmstripCellW;
        hh = 0.5f * kFilmstripCellH;
        if (aspect <= 0.0f) return;
        if (aspect < hw / hh) hw = std::max(0.25f * hw, hh * aspect);
        else hh = std::max(0.25f * hh, hw / aspect);
    }
    struct FilmstripItem {
        bool hasThumb = false;  // the app may show a thumbnail for this key (its texture: by key)
        bool current = false;   // the item on the screen
        bool clip = false;      // a .webm / video (a Play icon when there is no thumbnail)
        std::string key;        // the thumbnail's identity (path or path+size for network entries)
        int index = 0;          // its place in the folder
        float x = 0.0f;         // its centre on the strip (panel metres, 0 = the strip's centre)
        float hw = 0.0f, hh = 0.0f;  // its half size
    };
    struct Filmstrip {
        bool active = false;
        int count = 0;          // items in the folder
        int current = 0;        // index of the item on the screen
        float halfW = 0.0f;     // the strip's half width: an item is drawn only inside it (cut at the edges)
        bool showReturn = false;  // the "back to the current one" button at the strip's right end
        std::vector<FilmstripItem> items;  // the items in view (and next to it), left to right
    };
    void setFilmstrip(const Filmstrip& f);
    bool filmstripActive() const { return filmstrip_.active && !filmstrip_.items.empty(); }
    // `mips`: with a mip chain, for pictures drawn far smaller than they are.
    // `ahead`: see updateMusicRowCover (onView false).
    void updateFilmstripThumbnail(const std::string& key, const uint8_t* rgba, int width, int height,
                                  bool mips = false, bool ahead = false);
    bool filmstripThumbnailReady(const std::string& key) const { return stripThumbFind(key) >= 0; }
    // The cell's thumbnail goes (the picture was turned: the next updateFilmstrip asks for and uploads the
    // new one). Never waits: the image is retired like any other (releaseStripThumb).
    void dropFilmstripThumbnail(const std::string& key) { releaseStripThumb(stripThumbFind(key)); }
    // The picture shape of an uploaded thumbnail (width / height), 0 when it has none (yet).
    float filmstripThumbAspect(const std::string& key) const {
        const int i = stripThumbFind(key);
        return i >= 0 ? stripThumbs_[i].contentAspect : 0.0f;
    }
    bool pointerOnFilmstrip() const { return pointerOnFilmstrip_; }
    int filmstripHoverItem() const { return filmstripHoverItem_; }  // folder index, -1 = none
    bool filmstripReturnHover() const { return filmstripReturnHover_; }  // on "back to the current one"
    float filmstripPointerX() const { return filmstripPointerX_; }  // panel metres, the drag's input
    // Laser position on a web screen (u right, v down, 0..1) and which slot;
    // false when the laser is not on one.
    bool webPointer(int& slot, float& u, float& v) const {
        slot = webPointerSlot_;
        u = webPointerU_;
        v = webPointerV_;
        return webPointerSlot_ >= 0;
    }
    // Timeline hover preview image (RGBA), shown above the scrub time bubble.
    void updateScrubPreview(const uint8_t* rgba, int width, int height, double seconds);
    // Hides the timeline thumbnail (kept for later) while a live scrub shows the pictures on the screen.
    void setScrubPreviewHidden(bool hidden) { scrubPreviewHidden_ = hidden; }
    void clearScrubPreview();
    int browserFirst() const { return browserFirst_; }
    void setBrowserFirst(int first) { browserFirst_ = first < 0 ? 0 : first; }
    int browserSidebarHovered() const { return browserSidebarHovered_; }
    int browserPageBtnHovered() const { return browserPageBtnHovered_; }
    // Folder path levels (root first); the pointer reports which level it is on.
    void setBrowserCrumbs(std::vector<std::string> labels) { browserCrumbs_ = std::move(labels); }
    int browserCrumbHovered() const { return browserCrumbHovered_; }
    // Settings header path: the section each part leads to (-1 = none); the hovered part's section.
    void setSettingsCrumbTargets(std::vector<int> t) { settingsCrumbTargets_ = std::move(t); }
    int settingsCrumbHovered() const { return settingsCrumbHovered_; }
    // The hub's close button (top right, all tabs).
    bool hubCloseHovered() const { return hubCloseHovered_; }
    int pointerHand() const { return pointerHand_; }
    void setBrowserQuickFilter(int f) { browserQuickFilter_ = f; }
    int browserQuickFilter() const { return browserQuickFilter_; }
    void setDownloadsFilter(int f) {
        downloadsFilter_ = f;
        downloadsFirst_ = 0;
    }
    // Downloads list: the rows that fit are shown; the stick scrolls through the rest.
    void scrollDownloads(int delta);
    // How far it can be scrolled (0: every row is on the panel), and whether the laser points at the
    // list or its scrollbar (the stick then scrolls it like a wheel).
    int downloadMaxFirst() const;
    bool downloadsListPointed() const { return downloadsListPointed_; }
    // Its scrollbar is a laser target: hovered, where the laser is along the thumb's way (0 = top,
    // 1 = bottom; also past its ends while a drag goes on; false while off the panel), where the thumb
    // is, and whether the laser is on the thumb itself (a drag then keeps its hold on it).
    bool downloadsScrollbarHovered() const { return downloadsScrollHovered_; }
    bool downloadsScrollbarPointer(float& frac) const;
    float downloadsScrollPos() const;
    bool downloadsScrollbarOnThumb() const;
    void setDownloadsScrollDragged(bool dragged) { downloadsScrollDragged_ = dragged; }
    void scrollDownloadsTo(float frac);
    // The first and the last row on the panel (row indexes); false while there is none.
    bool downloadsVisibleRows(int& first, int& last) const;
    int downloadsFilter() const { return downloadsFilter_; }
    void setActiveDownloadCount(int c) { activeDownloadCount_ = c; }

    // Button navigation (D-pad / stick, A) -------------------------------------------------------
    // Where the button focus is on the hub besides the page's own selection: a rail item (id = a
    // rail hover id: 0..2 tabs, 3.. sections, 9 Lock Vault, 10.. shortcuts, 20.. their Incog badge),
    // a Files header button (id = header button id) or a Files path part (id = crumb index). It is
    // drawn as a glow with an accent rim; zone kNavContent draws nothing (the page shows its own).
    static constexpr int kNavContent = 0, kNavRail = 1, kNavHeader = 2, kNavCrumb = 3;
    void setHubNavFocus(int zone, int id) {
        hubNavZone_ = zone;
        hubNavId_ = id;
    }
    // The rail as the laser sees it: shortcut tabs (and whether one has an Incog badge), the section
    // tabs of the page shown (Files places, Downloads filters, Settings sections) and the one in use
    // (-1 = none).
    int railShortcutCount() const { return static_cast<int>(railShortcuts_.size()); }
    bool railShortcutHasIncog(int sc) const {
        return sc >= 0 && sc < static_cast<int>(railShortcuts_.size()) && !railShortcuts_[sc].kiosk;
    }
    int railSubCount() const;
    int railActiveSub() const;
    // Files header: of the header button ids given, the one drawn closest above the selected card
    // (Up from the top row lands there). -1 when the list is empty.
    int headerButtonAbove(const std::vector<int>& ids) const;
    // Files header: the path parts that can be clicked (crumb indexes, root first).
    std::vector<int> browserCrumbLevels() const {
        std::vector<int> out;
        for (const CrumbHit& c : browserCrumbHits_) out.push_back(c.index);
        return out;
    }
    // Downloads: the rows the filter lets through, in list order (indexes into the rows given with
    // setDownloads). The focused one (-1 = none) gets the selection look and is scrolled into view
    // when it changes.
    std::vector<int> downloadsShownJobs() const;
    void setDownloadsFocus(int job);
    // The expand arrow of the hovered folder row (its row index), or -1.
    int downloadsArrowHovered() const { return downloadsArrowHovered_; }
    // "The player closes when the downloads are finished": the note (on every hub page) and the
    // mark on the rail's power button. The note's text: empty = no note.
    void setClosePending(bool pending) { closePending_ = pending; }
    bool closePending() const { return closePending_; }
    void setCloseNote(const std::string& text) { closeNote_ = text; }
    const std::string& closeNote() const { return closeNote_; }
    // The laser is on something on the panel that a press acts on (a card, row, button, rail item...).
    bool laserOnPanelTarget() const;
    // Centre (panel metres) of what a button press acts on now: the dialog's highlighted option, the
    // focused rail item / header button / path part, the focused download, the selected settings row
    // or the selected file card. False when nothing focused is on the panel.
    bool focusedElementCentre(float& x, float& y) const;
    // The click ring a laser press draws (notifyPress), drawn on the focused element instead: the
    // feedback for A when the laser is not on what A acts on. False when nothing is focused.
    bool notifyFocusPress() {
        float x = 0.0f, y = 0.0f;
        if (!focusedElementCentre(x, y)) return false;
        pressAnim_ = 1.0f;
        pressPos_[0] = x;
        pressPos_[1] = y;
        pressDockBtn_ = -1;
        return true;
    }
    void setSettingsSection(int s) { settingsSection_ = s; }
    void setVaultUnlocked(bool u);
    bool vaultUnlocked() const { return vaultUnlocked_; }
    void setPointerSuppressed(bool s) { pointerSuppressed_ = s; }
    bool pointerSuppressed() const { return pointerSuppressed_; }
    static void noteDepth3dTextScale(float textScale);  // the 3D settings panel's height follows Text Size
    uint64_t ycbcrRebuildCount() const { return ycbcrRebuildCount_; }
    // textRgb / accentRgb: the theme's colours as 0xRRGGBB (too dark ones are brightened).
    void setUiAppearance(float textScale, uint32_t textRgb, uint32_t accentRgb,
                         float uiDistance) {
        uiTextScale_ = textScale;
        noteDepth3dTextScale(textScale);
        uicolor::toFloat(uicolor::usable(false, textRgb), themeTextRgb_);
        uicolor::toFloat(uicolor::usable(true, accentRgb), themeAccentRgb_);
        uiDistance_ = uiDistance;
    }
    // The theme's accent / text colour (RGBA, alpha 1): every place that draws in them reads these.
    const float* themeAccentColor() const { return themeAccentRgb_; }
    const float* themeTextColor() const { return themeTextRgb_; }
    // Colour picker page (Settings > Menus > Text Color / Accent Color), drawn in place of
    // the settings rows. target: 0 = text, 1 = accent, -1 = not shown. h, s, v: where its markers
    // are. adjusted: that spot is too dark, the UI uses a brightened colour. dragZone: the square
    // or the hue strip is being dragged (-1 = neither).
    static constexpr int kColorPickerSquare = 5;  // zones 0..4 are the suggested colours
    static constexpr int kColorPickerHue = 6;
    static constexpr int kColorPickerReset = 7;
    static constexpr int kColorPickerBack = 8;
    void setColorPicker(int target, float h, float s, float v, bool adjusted, int dragZone) {
        colorPickerTarget_ = target;
        colorPickerHsv_[0] = h;
        colorPickerHsv_[1] = s;
        colorPickerHsv_[2] = v;
        colorPickerAdjusted_ = adjusted;
        colorPickerDrag_ = dragZone;
    }
    // The picker control under the laser (a zone above), or -1.
    int colorPickerZone() const { return colorPickerZone_; }
    // Where the laser is along a dragged control, 0..1, also when it has slid off it: the square
    // gives a = saturation (left to right) and b = brightness (bottom to top), the hue strip
    // a = hue (top to bottom). False while the laser is not on the panel.
    bool colorPickerPointer(int zone, float& a, float& b) const;
    // A browser screen keeps the 16:9 width and grows taller by its toolbar:
    // the factor its height has over a video screen of the same scale (1 when
    // the slot shows no page yet).
    float webScreenHeightFactor(int slot) const {
        if (slot < 0 || slot >= kMaxVideoSlots || !webSlots_[slot] || pictureSlots_[slot] || !webTex_[slot].initialized ||
            webTex_[slot].width <= 0 || webTex_[slot].height <= 0) {
            return 1.0f;
        }
        return (16.0f / 9.0f) * static_cast<float>(webTex_[slot].height) / static_cast<float>(webTex_[slot].width);
    }
    // The web shortcuts shown as main tabs on the hub's rail (0..4).
    struct RailShortcut {
        std::string name;
        bool kiosk = true;   // Play icon (streaming page) vs. Globe (full browser)
    };
    void setRailShortcuts(const std::vector<RailShortcut>& shortcuts);
    // Multi-screen: glow around every screen, else only around the selected one.
    void setAmbilightAllScreens(bool all) { ambilightAllScreens_ = all; }
    // The room around the screens: the scene's clear colour (premultiplied RGBA). Alpha 1 = solid; below
    // it the runtime shows the camera picture there (xr/passthrough_blend.hpp), and Frosted / Glass
    // menus get a darker backing.
    void setRoomColor(const float rgba[4]) {
        for (int k = 0; k < 4; ++k) clearColor_[k] = rgba[k];
    }
    // Looking around (passthrough::Output::look / ::scene). Above 0 every screen is drawn into the eye
    // picture instead of its own layer, all of it at `scene`'s opacity.
    void setLookAround(float look, float scene) { look_ = look, lookScene_ = scene; }
    // A few words in front of the viewer for a moment (only drawn while looking around).
    void showLookHint(const std::string& text);
    void setAmbilightIntensity(float intensity) {
        ambilightIntensity_ = intensity < 0.0f ? 0.0f : (intensity > 1.0f ? 1.0f : intensity);
    }
    float ambilightIntensity() const { return ambilightIntensity_; }
    // The UI theme's accent / text colour as "rrggbb" (for the browser toolbar).
    std::string themeHex(bool accent) const {
        const float* c = accent ? themeAccentRgb_ : themeTextRgb_;
        char b[8];
        std::snprintf(b, sizeof(b), "%02x%02x%02x", static_cast<int>(std::clamp(c[0], 0.0f, 1.0f) * 255.0f + 0.5f),
                      static_cast<int>(std::clamp(c[1], 0.0f, 1.0f) * 255.0f + 0.5f),
                      static_cast<int>(std::clamp(c[2], 0.0f, 1.0f) * 255.0f + 0.5f));
        return b;
    }
    // How far the glow reaches from the screen's edge, in screen heights.
    void setAmbilightReach(float reach) { ambilightReach_ = std::clamp(reach, 0.08f, 0.46f); }

    enum class BrowserViewMode : int {
        BigCards = 0,    // 3x2, 6 per page (Large cards with full 16:9 thumbnail)
        MiniCards = 1,   // 4x3, 12 per page (Compact cards with 16:9 thumbnail)
        CompactList = 2  // 1x8, 8 per page (Single-column detailed configurable list view)
    };
    void setBrowserViewMode(BrowserViewMode mode) { browserViewMode_ = mode; }
    BrowserViewMode browserViewMode() const { return browserViewMode_; }
    void setBrowserBookmarked(bool isCurrentBookmarked) { browserBookmarked_ = isCurrentBookmarked; }
    void setBrowserCanCreateFolder(bool can) { browserCanCreateFolder_ = can; }
    // Move / Copy: choosing the target folder. Replaces Sort / View / Bookmark in the header row with
    // "Moving X..." and [Move here] [Cancel] (ids 7 / 8 of browserPageBtnHovered()).
    struct BrowserPickBar {
        bool active = false;
        std::string text;          // "Moving 8 Mile.mkv..."
        std::string confirmLabel;  // "Move here" / "Copy here" / "Use this folder"
        bool canConfirm = false;
    };
    void setBrowserPickBar(const BrowserPickBar& b) { browserPick_ = b; }
    // Footer of the Files tab: what the buttons do here, drawn as key caps ("A" + "Play").
    struct BrowserHint {
        std::string key;     // the bound button's name ("A", "Trigger", "Bumpers")
        std::string action;  // what it does here ("Play", "Up", "Options")
    };
    void setBrowserHints(std::vector<BrowserHint> hints) { browserHints_ = std::move(hints); }
    // A message in the middle of the content area: an empty folder / Bookmarks / Network list, or
    // a folder still opening (loading: no cards are drawn, the title gets three pulsing dots).
    void setBrowserMessage(const std::string& title, const std::string& line, bool loading) {
        browserMsgTitle_ = title;
        browserMsgLine_ = line;
        browserLoading_ = loading;
    }
    // "13-18 of 500" at the right end of the header row (empty = none).
    void setBrowserReadout(const std::string& text) { browserReadout_ = text; }
    // The file list's scrollbar is a laser target: hovered, and where the laser is along it
    // (0 = top, 1 = bottom; also past its ends while a drag goes on). False while off the panel.
    bool browserScrollbarHovered() const { return browserScrollHovered_; }
    bool browserScrollbarPointer(float& frac) const {
        frac = browserScrollFrac_;
        return browserScrollFracValid_;
    }
    // Scrolls the file list so the thumb sits at `frac` of the track; returns the new first entry.
    int scrollBrowserTo(float frac);
    // Where the laser is on the hub panel (panel metres); false when it is not on the panel.
    bool pointerOnPanel(float& x, float& y) const {
        x = pointerPanel_[0];
        y = pointerPanel_[1];
        return pointerActive_ && pointerOnPanel_;
    }
    // Footer message that outlives folder scans (progress, results, warnings); empty = browser status.
    void setBrowserNotice(const std::string& text, bool warn) {
        browserNotice_ = text;
        browserNoticeWarn_ = warn;
    }
    bool browserIsBookmarked() const { return browserBookmarked_; }
    void setListColumnVisibility(bool showFormat, bool showRes, bool showSize, bool showDuration) {
        listShowFormat_ = showFormat;
        listShowRes_ = showRes;
        listShowSize_ = showSize;
        listShowDuration_ = showDuration;
    }

    struct KeyboardModalData {
        bool visible = false;
        std::string prompt;
        std::string text;
        bool isPassword = false;
        int cursorPos = 0;
        bool hasTransform = false;
        float transform[3][4]{};
        bool revealToggle = false;  // password field: "Show" / "Hide" pill in the field
        bool revealed = false;      // password currently shown in clear
        bool shift = false;    // in-app keyboard: next letter upper-case
        bool symbols = false;  // in-app keyboard: symbols page
        bool capsLock = false;      // Shift pressed twice: upper-case until pressed again
        int focusKey = -1;          // key moved to with the stick / D-pad (A types it), -1 = none shown
        std::string enterLabel = "Done";  // what the key that finishes the entry does
        bool finishPill = false;    // "Done" pill on the prompt line (while Enter means "Next")
        int peekStart = -1;         // password: the character just typed, shown in clear (byte range)
        int peekLen = 0;
    };
    // Key focus, commit key, caps lock, "Done" pill and password peek of the in-app keyboard.
    void setKeyboardExtras(int focusKey, const std::string& enterLabel, bool capsLock, bool finishPill,
                           int peekStart, int peekLen) {
        keyboardModal_.focusKey = focusKey;
        keyboardModal_.enterLabel = enterLabel;
        keyboardModal_.capsLock = capsLock;
        keyboardModal_.finishPill = finishPill;
        keyboardModal_.peekStart = peekStart;
        keyboardModal_.peekLen = peekLen;
    }
    // Key focus moves (stick / D-pad): the key next to `index` in direction (dx, dy), wrapping at
    // the row ends; up / down go to the nearest key of the row above / below. The prompt-line
    // pills are left out (B cancels).
    static int keyboardKeyNeighbour(int index, int dx, int dy);
    // Where the key focus starts: the key that finishes the entry for a pre-filled text, else "g".
    static int keyboardKeyStart(bool prefilled);
    void setKeyboardModes(bool shift, bool symbols) {
        keyboardModal_.shift = shift;
        keyboardModal_.symbols = symbols;
    }
    // Index into the in-app keyboard layout under the pointer, or -1.
    int keyboardKeyHovered() const { return keyboardKeyHovered_; }
    // Password fields: the "Show" / "Hide" pill. isPassword stays the field kind,
    // `revealed` draws the text in clear.
    void setKeyboardReveal(bool toggle, bool revealed) {
        keyboardModal_.revealToggle = toggle;
        keyboardModal_.revealed = revealed;
    }
    bool keyboardRevealHovered() const { return keyboardRevealHovered_; }
    // True while the pointer is over the keyboard's text field.
    bool keyboardFieldHovered() const { return keyboardFieldHovered_; }
    // Byte offset of the caret position nearest to where the pointer hits the
    // text field (from the last drawn frame), or -1 when not over the field.
    int keyboardCursorAtPointer() const;
    // Code / character a key index produces (see hub::keyboardKeys); used by the app.
    static int keyboardKeyCode(int index);
    static std::string keyboardKeyText(int index, bool shift, bool symbols);  // UTF-8
    static void setKeyboardLayout(int layout);  // 0 US, 1 German, 2 UK, 3 French, 4 Nordic
    void setKeyboardModal(bool visible, const std::string& prompt,
                          const std::string& text, bool isPassword = false,
                          const float* transform = nullptr,
                          int cursorPos = -1) {
        keyboardModal_.visible = visible;
        keyboardModal_.prompt = prompt;
        keyboardModal_.text = text;
        keyboardModal_.isPassword = isPassword;
        keyboardModal_.cursorPos = (cursorPos >= 0) ? cursorPos : static_cast<int>(text.size());
        if (transform && visible) {
            std::memcpy(keyboardModal_.transform, transform, sizeof(keyboardModal_.transform));
            keyboardModal_.hasTransform = true;
        } else {
            keyboardModal_.hasTransform = false;
        }
    }
    const KeyboardModalData& keyboardModal() const { return keyboardModal_; }

    void setUiFollowMode(int mode) { uiFollowMode_ = mode; }
    // Main panel curvature: 0 = flat, 1 = wraps around the viewer at the panel
    // distance; values in between bend more gently.
    // Panel surface opacity (1 = solid, lower = more see-through glass).
    void setUiOpacity(float o) { uiOpacity_ = o < 0.3f ? 0.3f : (o > 1.0f ? 1.0f : o); }
    // 0 = Solid (opaque), 1 = Frosted (blurred screens behind), 2 = Glass (see-through).
    void setPanelStyle(int s) { panelStyle_ = s < 0 ? 0 : (s > 2 ? 2 : s); }
    void setPanelCurve(float amount) { panelCurve_ = amount < 0.0f ? 0.0f : (amount > 1.0f ? 1.0f : amount); }
    // The file browser's sort order: 0 = Name, 1 = Newest, 2 = Largest; reversed = Z-A / Oldest / Smallest.
    void setBrowserSort(int mode, bool reversed) {
        browserSortMode_ = ((mode % 3) + 3) % 3;
        browserSortRev_ = reversed;
    }
    int uiFollowMode() const { return uiFollowMode_; }

    bool pointerActive() const { return pointerActive_; }

    // Downloads overlay: modern glassmorphic window with job cards
    void setDownloads(bool visible, const std::string& title,
                      const std::vector<std::string>& rows,
                      const std::string& status,
                      const std::vector<std::string>& buttons = {},
                      const std::vector<DownloadItem>& jobs = {}) {
        downloadsVisible_ = visible;
        downloadsTitle_ = title;
        downloadsRows_ = rows;
        downloadsStatus_ = status;
        downloadsButtons_ = buttons;  // content-sized buttons along the bottom
        downloadJobs_ = jobs;
    }
    // The downloads-window list row / button under the pointer, or -1.
    int downloadsHovered() const { return downloadsHovered_; }
    int downloadsButtonHovered() const { return downloadsBtnHovered_; }
    // Per-job button on the hovered download card: 0 = pause/resume (Play when
    // finished), 1 = cancel/remove; -1 when the pointer is elsewhere.
    int downloadsJobButtonHovered() const { return downloadsJobBtnHovered_; }

    // File Action Submenu (opened by button Y in file browser)
    struct ActionMenuData {
        bool visible = false;
        int page = 0;  // a menupage:: value
        std::string title;
        std::string subtitle;
        std::vector<std::string> options;
        // Tracks page: per option 0 = plain, 1 = audio, 2 = subtitle, 3 = video; +16 = the one in use.
        std::vector<int> optionKinds;
        int selectedOption = -1;
        int editingRow = -1;
        int cursorPos = 0;
        // File Options (page Main): a thin line above this row (-1 = none), and a dim line under
        // the rows ("B: Close"; empty = none).
        int dividerBefore = -1;
        std::string footer;
        std::string error;    // share editor / sign-in: why Save / Sign In did not work (footer line), "" = none
        int errorField = -1;  // the field it is about (red rim), -1 = none
        // SettingPicker: per option its explanation (wrapped in full under the option's name); the
        // option in use has optionKinds[i] & 16. The subtitle is the setting's own explanation.
        std::vector<std::string> optionNotes;
        // ScreenPicker: per screen slot, where "Add" opens it ("(opens above screens 1 and 2)") and the
        // short form for when that does not fit ("(on top)"); pickerAddBlocked: no decoder capacity is
        // left (the new screen's tile is dimmed and its caption says so).
        std::vector<std::string> pickerWhere;
        std::vector<std::string> pickerWhereBrief;
        // Per screen slot, what choosing it does when it is not just "Replace screen N" (music on it),
        // and the short form under a small tile.
        std::vector<std::string> pickerReplace;
        std::vector<std::string> pickerReplaceBrief;
        bool pickerAddBlocked = false;
    };
    // SettingPicker: the "more above / below" bars while its options scroll (actionMenuBtnHovered).
    static constexpr int kPickerScrollUp = 900, kPickerScrollDown = 901;
    // Text width on the panel (metres) at the Settings value size (role 0, Secondary) or Caption
    // (role 1) for a Text Size, in the face the UI draws that size with; 0 before the fonts load.
    float settingsTextWidth(int role, float textScale, const std::string& s) const;

    void setActionMenu(const ActionMenuData& data);
    // The SettingPicker dialog's layout at the Text Size in use (keeps the selected row in view).
    settings_picker::PickerLayout settingPickerLayout() const;
    const ActionMenuData& actionMenu() const { return actionMenu_; }
    int actionMenuBtnHovered() const { return actionMenuBtnHovered_; }
    // The laser is on the dialog's panel (a click there, off its rows / buttons, does nothing).
    bool actionMenuInside() const { return actionMenuInside_; }
    // The laser is on the dialog's close X (top-right corner; the share editor reports its own as 8).
    bool actionMenuCloseHovered() const { return actionMenuCloseHovered_; }
    // "Play on which screen?": the slots shown as choices in reading order as drawn (rows top first, each
    // left to right).
    std::vector<int> pickerChoicesLeftToRight() const;
    // Up (dy < 0) / Down (dy > 0) from screen tile `slot`: the nearest tile in the row above / below,
    // screen_picker::kBelow past the bottom row (Cancel), screen_picker::kNone where there is none.
    int pickerVerticalStep(int slot, int dy) const;
    // The spatial picker's fitted tiles (slot ids and panel rects) as last drawn.
    void pickerTileRects(std::vector<int>& ids, std::vector<screen_picker::Rect>& rects) const;
    // Arrange Screens: the swap arrows drawn in the preview (hover ids, kSwapIdBase + a * 3 + b).
    int arrangeSwapCount() const { return arrangeArrowCount_; }
    int arrangeSwapId(int k) const {
        return (k >= 0 && k < arrangeArrowCount_) ? 100 + arrangeArrows_[k].slotA * 3 + arrangeArrows_[k].slotB : -1;
    }
    // A short message on the panel (results, refusals), whatever page shows: a pill near the
    // bottom edge. `alpha` fades it in and out; empty text = none.
    void setPanelToast(const std::string& text, bool warn, float alpha) {
        panelToast_ = text;
        panelToastWarn_ = warn;
        panelToastAlpha_ = alpha;
    }
    int actionMenuKeyHovered() const { return actionMenuKeyHovered_; }
    void setBrowserNetwork(bool onNet) { browserOnNetwork_ = onNet; }

    // Tracked controllers: aim poses used to draw pointer rays, controller
    // models and the UI cursor. Index 0 = left, 1 = right. Call once per frame,
    // after setBrowser, so the pointer can be raycast against the current panel.
    struct ControllerVis {
        bool active = false;
        float position[3] = {0.0f, 0.0f, 0.0f};
        float orientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        // Grip pose (controller body) for the render model; the aim pose above
        // drives the pointer ray and UI cursor.
        bool gripActive = false;
        float gripPosition[3] = {0.0f, 0.0f, 0.0f};
        float gripOrientation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        // The grip pose above is the runtime's render-model space (corrected),
        // not the raw grip: SteamVR's json component frames apply as they are.
        bool modelSpace = false;
    };
    void setControllers(const ControllerVis& left, const ControllerVis& right);

    // Floating button labels: `cards` say what each button does right now (see
    // ui/button_labels); they are drawn next to the buttons of the controller
    // models while `shown`, fading in / out. Call once per frame.
    void setButtonLabels(bool shown, std::vector<ButtonLabelCard> cards);

    // Replaces the procedural controller geometry with the runtime-provided glTF
    // render model (parsed from the GLB bytes) for hand (0 = left, 1 = right).
    bool loadControllerModel(int hand, const std::vector<uint8_t>& glb);
    bool loadControllerModel(const std::vector<uint8_t>& glb) {
        return loadControllerModel(1, glb);
    }

    // Per-node animated transforms from xrGetRenderModelStateEXT, matched to
    // submeshes by node name (drives button-press motion on the model).
    struct NodeStateVis {
        std::string name;
        float pos[3] = {0.0f, 0.0f, 0.0f};
        float quat[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        bool visible = true;
    };
    void setControllerNodeStates(int hand, const std::vector<NodeStateVis>& states);
    void setControllerNodeStates(const std::vector<NodeStateVis>& states) {
        setControllerNodeStates(1, states);
    }

    enum class UiShape : int {
        RoundedBox = 0,
        Play = 1,
        Pause = 2,
        SeekBack = 3,
        SeekFwd = 4,
        Files = 5,
        Settings = 6,
        Recenter = 7,
        Cursor = 8,
        Close = 9,
        Checkmark = 10,
        Stop = 11,
        Download = 12,
        List = 13,
        GlowRing = 14,
        Speaker = 15,
        Headset = 16,
        CurvedDisplay = 17,
        Chevron = 18,
        Home = 19,
        SoftGlow = 20,  // smooth halo / shadow around a rounded box
        Star = 21,
        Lock = 22,
        Sort = 23,       // three bars of decreasing length
        SpeakerMuted = 26,  // speaker with a cross
        Move = 27,          // four-way arrows
        Unlocked = 28,      // open padlock
        Layout = 29,        // three screens: two below, one above
        ScreenNumber = 30,  // a screen with a "1" (screen numbers toggle)
        SwapH = 31,         // double-headed arrow, horizontal
        SwapV = 32,         // double-headed arrow, vertical
        Globe = 33,         // web: circle with meridian + parallels
        Backspace = 34,     // key pointing left with a cross
        Shuffle = 35,
        SkipBack = 36,      // previous track
        SkipFwd = 37,       // next track
        Repeat = 38,
        AudioFollow = 39,   // speaker with an arrow: audio follows the selection
        FlatBox = 40,       // rounded box in its flat colours (no top light, no rim light)
        HideDock = 41,      // chevron down onto a bar: hide the player controls
        UpArrow = 42,       // arrow up: an update is available
        HueStrip = 43,      // colour picker: rounded box filled with all hues, top to bottom
        SatValSquare = 44,  // colour picker: rounded box, saturation left to right, brightness bottom to top
        RotateCw = 45,      // turn a picture clockwise (open ring with an arrow head)
        RotateCcw = 46,     // ... anticlockwise
        ChevronUp = 47,     // queue row: move up
        ChevronDown = 48,   // queue row: move down
        Minus = 49,         // queue row: remove
        FrameBack = 50,     // frame step back (a film frame with a triangle pointing left)
        FrameFwd = 51,      // frame step forward
        Pin = 52,           // a push pin, upright (the music panel stays while the dock fades)
        Maximize = 53,      // four corners pointing out (music: show on a screen)
        Minimize = 54,      // four corners pointing in (music screen: back to the side panel)
        Grip = 55,          // queue row drag handle: two columns of three dots
        Save = 56,          // a floppy disk (Save / Save as new...)
        QueueAdd = 57,      // three lines with a plus (the empty queue's hint)
        Note = 58,          // two beamed music notes (a queue cover without a picture)
        Disc = 59,          // a record (Albums)
        Clock = 60,         // Recent
        Person = 61,        // Artists
        More = 62,          // three dots in a row (Options)
        Search = 63,        // a magnifying glass
        Lyrics = 64,        // four centred lines
        Window = 65,        // a window with a rail (the hub: "Full Library")
        PlayQueue = 70,     // a list whose first line plays (the music's Queue tab)
        Microphone = 71,    // a hand microphone (the Lyrics tab)
        Books = 72,         // books on a shelf (the Library tab)
        Power = 73,         // a power symbol (the hub rail's Close Player button)
        GlassPanel = 25, // rounded box with bevel + eye-dependent reflection sheen
    };

    // The browser row currently under the pointer, or -1 if none.
    int pointerRow() const { return pointerRow_; }
    int browserHovered() const { return browserHovered_; }
    void scrollBrowser(int deltaRows);

    // Updates just the highlighted browser row (used by the pointer each frame).
    void setBrowserSelected(int index) { browserSelected_ = index; }

    enum class CtrlButton {
        SeekBack = 0,
        PlayPause,
        SeekFwd,
        Stop,
        Files,         // "HUB": opens the file browser / downloads / settings
        FormatToggle,
        AudioToggle,
        ScreenToggle,
        Recenter,      // recenter screen/view from HUD
        HideHud,       // immediately hide player controls
        ScreenAudioFollow,  // multi-screen row: audio follows the selected screen
        ScreenLock,    // multi-screen row: unlock / lock all screens for grabbing
        ScreenNumbers, // multi-screen row: show / hide a number on each screen
        ScreenLayout,  // multi-screen row: arrange screens with a preset
        ScreenClose,   // multi-screen row: close the selected screen
        Volume,        // left pill: this screen's volume (bar = click / drag / stick, icon = mute)
        Count
    };
    // Multi-screen row under the dock (shown while Multiple Screens is on and a
    // video plays): which screen the dock controls and its mute state.
    void setScreenControls(bool visible, int screenNumber, bool muted, bool unlocked, bool numbers) {
        screenControlsVisible_ = visible;
        screenControlsNumber_ = screenNumber;
        screenControlsMuted_ = muted;
        screensUnlocked_ = unlocked;
        screenNumbersOn_ = numbers;
    }
    void setControlBar(bool visible) { controlBarVisible_ = visible; }
    // A trigger / A press this frame: click feedback where the laser is on the panel.
    void notifyPress() {
        if (!pointerActive_ || !pointerOnPanel_) return;
        pressAnim_ = 1.0f;
        pressPos_[0] = pointerPanel_[0];
        pressPos_[1] = pointerPanel_[1];
        pressDockBtn_ = pointerButton_;
    }
    // A one-line glass pill just above the dock (e.g. how to leave a hand-off).
    // `seconds` count down only while the dock is visible; it hides while the
    // scrub bubble shows.
    // On-screen messages and episode navigation, drawn into the screen layer itself (no
    // head-locked floating text): a title pill at the top that fades after `seconds`, and
    // previous / next arrows at the screen's edges while the laser is on an episode screen.
    // `warn`: a problem (it can't play, skipped, software decoding): an amber rim instead of the plain one.
    // The pill wraps a long text at words to two lines instead of shrinking it.
    void setScreenTitle(int slot, const std::string& text, float seconds, bool warn = false);
    // The button the skip pill names ("RB", "A", ...; empty: no tag).
    void setSkipTag(const std::string& tag) { skipTag_ = tag; }
    // The selected screen is waiting for data: the dock's Play button pulses.
    void setTransportStalled(bool stalled) { transportStalled_ = stalled; }
    // Frame step on a paused video (docs/FRAME_STEP.md): `active` turns the seek buttons into frame
    // back / forward and shows the timecode plate under Play. `busy`: a step has been running for a
    // while (its button's icon dims); `note`: "can't step" for a moment (replaces the frame number).
    struct FrameStepDockView {
        bool active = false;
        std::string timecode;
        std::string frameLabel;
        std::string note;
        bool busy = false;
        int busyDir = 0;
    };
    void setFrameStepDock(FrameStepDockView v) { frameStepDock_ = std::move(v); }
    // Hover tooltips for the three right-hand dock pills (what a click does).
    void setHudTips(const std::string& format, const std::string& audio, const std::string& screen) {
        hudTipFormat_ = format;
        hudTipAudio_ = audio;
        hudTipScreen_ = screen;
    }
    // What the laser is on in the dock, for keeping it up while aimed at: -2 = not the dock, -1 = its
    // plate, a CtrlButton, 100 + a twentieth of the timeline, or 200 = the time readout.
    int dockHoverKey() const {
        // The music side panel keeps the dock up like the dock itself (it fades with it).
        if (pointerActive_ && musicHoverSlot_ == kMusicPanelViewSlot) {
            return 1000 + (musicHoverId_ >= kMusicHitList ? musicHoverId_ - kMusicHitList : 500 + musicHoverId_ % 100);
        }
        if (!pointerActive_ || !pointerOnDock_) return -2;
        if (pointerOnTimeline_) return 100 + static_cast<int>(pointerScrub_ * 20.0f);
        if (pointerOnTimeToggle_) return 200;
#ifdef PIXELVR_ENABLE_DEPTH3D
        if (depth3dGearHovered_) return 201;
        if (depth3dTuningHit_.onReset) return 300;
        if (depth3dTuningHit_.slider >= 0) {
            return 310 + depth3dTuningHit_.slider * 16 + std::max(0, depth3dTuningHit_.step);
        }
        if (depth3dTuningHit_.onPanel) return 299;
#endif
        return pointerButton_;
    }
#ifdef PIXELVR_ENABLE_DEPTH3D
    // User-facing 3D settings panel attached above the dock.
    void setDepth3dTuningPanel(bool visible, const Depth3DParams& params, int draggingSlider = -1) {
        depth3dTuningVisible_ = visible;
        depth3dTuningParams_ = depth3dClampParams(params);
        depth3dTuningDragSlider_ = draggingSlider;
    }
    bool depth3dTuningVisible() const { return depth3dTuningVisible_; }
    Depth3DTuningHit depth3dTuningHit() const { return depth3dTuningHit_; }
    int depth3dTuningDragStep(int sliderIdx) const;
    bool depth3dGearHovered() const { return depth3dGearHovered_; }
#endif
    // Letterbox bars to leave out (share of the picture height at the top and at the bottom each, per
    // eye view). Applied to flat screens shown as compositor layers: the layer shows only the picture
    // and the screen takes its shape.
    // Width of one video pixel relative to its height (1 = square): the screen takes the display shape.
    void setPixelAspect(int slot, float aspect) {
        if (slot < 0 || slot >= kMaxVideoSlots || !(aspect > 0.0f)) return;
        VideoSlot& v = videoSlots_[slot];
        v.videoAspect = v.videoAspect / v.pixelAspect * aspect;
        v.pixelAspect = aspect;
    }
    void setLetterbox(int slot, float frac) {
        if (slot >= 0 && slot < kMaxVideoSlots) letterbox_[slot] = std::clamp(frac, 0.0f, 0.3f);
    }
    float letterboxFor(int slot) const {
        // (Not tied to screenLayerLive_: that is reset at the start of each frame, before the screen's
        // shape is worked out, so the shape and the copy disagreed.)
        if (slot < 0 || slot >= kMaxVideoSlots || musicViews_[slot].active) return 0.0f;
        if (slot == 0 && projectionMode_ != ProjectionMode::Flat) return 0.0f;
        return letterbox_[slot];
    }
    void setScreenNav(int slot, bool on) {
        if (slot >= 0 && slot < kMaxVideoSlots) screenOverlay_[slot].nav = on;
    }
    void setScreenRotate(int slot, bool on) {
        if (slot >= 0 && slot < kMaxVideoSlots) screenOverlay_[slot].rotate = on;
    }
    // A running slideshow's progress towards the next picture (0..1) as a thin bar under the picture;
    // < 0 hides it. Drawn in the eye pass every frame, never baked into the screen's layer (a moving
    // bar would re-copy the whole layer image each frame).
    // kProgressBarRoom: its greatest height, in metres on a screen of scale 1 (1.8 m high).
    static constexpr float kProgressBarRoom = 0.011f;
    void setScreenProgress(int slot, float progress) {
        if (slot >= 0 && slot < kMaxVideoSlots) screenProgress_[slot] = progress;
    }
    // The laser is on a picture's turn button: side 0 = anticlockwise (lower left), 1 = clockwise.
    bool screenRotateHit(int& slot, int& side) const {
        if (screenNavSlot_ < 0 || screenRotateHover_ < 0) return false;
        slot = screenNavSlot_;
        side = screenRotateHover_;
        return true;
    }
    // Subtitle lines for a flat screen ('\n' between lines), drawn at the bottom of the picture.
    // A picture subtitle (Blu-ray / DVD) for that screen, placed on the subtitle track's canvas;
    // id 0 = none. The pixels (RGBA, straight alpha) are only read when the id is a new one.
    void setScreenSubtitlePicture(int slot, uint64_t id, const uint8_t* rgba, int w, int h, int x, int y, int canvasW,
                                  int canvasH);
    void setScreenSubtitle(int slot, const std::string& text) {
        if (slot >= 0 && slot < kMaxVideoSlots) screenOverlay_[slot].subs = text;
    }
    // A pill at the screen's lower right ("Skip Intro", "Skip Credits"); empty = none.
    void setScreenSkip(int slot, const std::string& label) {
        if (slot >= 0 && slot < kMaxVideoSlots) screenOverlay_[slot].skip = label;
    }
    // The laser is on that pill.
    bool screenSkipHit(int& slot) const {
        if (screenSkipSlot_ < 0) return false;
        slot = screenSkipSlot_;
        return true;
    }
    // The laser is on the previous (side 0) or next (side 1) arrow of an episode screen.
    bool screenNavHit(int& slot, int& side) const {
        if (screenNavSlot_ < 0 || screenNavHover_ < 0) return false;
        slot = screenNavSlot_;
        side = screenNavHover_;
        return true;
    }
    void setDockHint(const std::string& text, float seconds) {
        dockHintText_ = text;
        dockHintLeft_ = seconds;
    }
    void setAudioFollow(bool on) { audioFollow_ = on; }
    // Perf log: milliseconds spent waiting for the GPU (a view's previous use)
    // and in renderView overall since the last call; then reset.
    void takePerfTimes(double& gpuWaitMs, double& viewCpuMs) {
        gpuWaitMs = perfGpuWaitMs_;
        viewCpuMs = perfViewMs_;
        perfGpuWaitMs_ = perfViewMs_ = 0.0;
    }
    // GPU time per rendered frame (timestamp queries, read back a few frames
    // later without waiting), in milliseconds: both eye passes, the controller
    // models layer, the UI panel layer (+ beam / cursor layers) and the video
    // work (screen-layer copies, YCbCr resolve + mip chain, CPU-path uploads).
    // `frames` = frames averaged (0: nothing measured, or no timestamp support).
    // Eye-pass state over the same frames: how many eye passes ran with MSAA
    // or single-sampled, and how many drew the visibility mask.
    struct GpuTimes {
        double eye = 0.0, models = 0.0, ui = 0.0, video = 0.0, total = 0.0;
        int frames = 0;
        int eyePasses = 0, msaaPasses = 0, maskPasses = 0;
    };
    bool gpuTimingSupported() const { return tsPool_ != VK_NULL_HANDLE; }
    // Angle in degrees between the view direction and the direction to a flat screen's centre, as
    // last drawn (-1: the slot has no flat screen in the scene). The power log uses it to show that
    // a measured screen was in view.
    float screenOffAxisDeg(int slot, const float headPos[3], const float headFwd[3]) const {
        if (slot < 0 || slot >= kMaxVideoSlots || !screenHit_[slot].valid) return -1.0f;
        const float* c = screenHit_[slot].center;
        const float d[3] = {c[0] - headPos[0], c[1] - headPos[1], c[2] - headPos[2]};
        const float dl = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        const float fl = std::sqrt(headFwd[0] * headFwd[0] + headFwd[1] * headFwd[1] + headFwd[2] * headFwd[2]);
        if (dl <= 1e-4f || fl <= 1e-4f) return -1.0f;
        const float cs = (d[0] * headFwd[0] + d[1] * headFwd[1] + d[2] * headFwd[2]) / (dl * fl);
        return std::acos(std::clamp(cs, -1.0f, 1.0f)) * 57.29578f;
    }
    // Samples the last eye pass really used (1 = single-sampled: 360/180, and flat unless PIXELVR_FLAT_MSAA=1).
    int lastEyeSamples() const { return lastEyeSingle_ ? 1 : static_cast<int>(sampleCount_); }
    // The PERF window's averages since the last call; resets them.
    GpuTimes takeGpuTimes();
    // Rolling average over about the last half second (the stats overlay).
    const GpuTimes& gpuTimesRecent() const { return tsRecent_; }
    // The eye pass's MSAA sample count (1 = no MSAA).
    int eyeMsaaSamples() const { return static_cast<int>(sampleCount_); }
    bool controlBarVisible() const { return controlBarVisible_; }
    void setHudLabels(const std::string& format, const std::string& audio,
                      const std::string& screen, bool formatEnabled = true,
                      bool audioEnabled = true, bool formatActive = false,
                      bool formatDepth3d = false) {
        hudFormat_ = format;
        hudAudio_ = audio;
        hudScreen_ = screen;
        hudFormatEnabled_ = formatEnabled;
        hudAudioEnabled_ = audioEnabled;
        hudFormatActive_ = formatActive;
        hudFormatDepth3d_ = formatDepth3d;
    }

    // Per-hand laser pointer toggle (grip full press). Only one controller has
    // an active laser pointer at any time. When a hand enables its laser, the
    // other hand's laser is turned off.
    void setLaserOn(int hand, bool on) {
        if (hand >= 0 && hand < 2) {
            laserOn_[hand] = on;
            if (on) laserOn_[1 - hand] = false;
        }
    }
    bool laserOn(int hand) const {
        return (hand >= 0 && hand < 2) ? laserOn_[hand] : false;
    }

    // The control-bar button currently under the pointer, or -1 if none.
    int pointerButton() const { return pointerButton_; }
    // Volume pill: the level (0..1) under the laser on its bar, or -1 when the
    // laser is not over the bar. `drag` keeps following past the bar's ends.
    float volumeLevelAtPointer(bool drag) const;
    // True when the pointer is over the draggable timeline; pointerScrub() is
    // then the target position in [0,1].
    bool pointerOnTimeline() const { return pointerOnTimeline_; }
    float pointerScrub() const { return pointerScrub_; }

    // Badge on the control-bar Downloads button: a count while downloading, or a
    // green tick once all downloads are done (drives the on-button indicator).
    void setDownloadsBadge(bool active, bool allDone, bool failed = false) {
        downloadsActive_ = active;
        downloadsAllDone_ = allDone;
        downloadsFailed_ = failed;
    }

    // One settings row or card. `kind` mirrors SettingsMenu::Kind: 0 choice (stepped
    // slider), 1 toggle (switch), 2 action (chevron), 3 binding (the unlock combination: like an
    // action), 4 colour (swatch), 5 option (checkmark when active), 6 segmented
    // (every option shown as a pill; `options` holds the labels).
    struct SettingsRowVis {
        std::string label;
        std::string value;
        int kind = 2;
        int steps = 0;
        int stepIdx = 0;
        bool enabled = true;
        std::vector<std::string> options;  // choice (slider): each step's name, shown while the laser aims at it
        std::string reason;                // a disabled row: why it is off, drawn instead of its value / control
        std::string group;                 // its heading: the page is rows in groups (ui/settings_layout.hpp)
    };
    static constexpr int kSettingsKindSegmented = 6;
    static constexpr int kSettingsKindReadOnly = 11;  // a table line (the Buttons pages): no control, no hover
    // Rail hover id of the 7th section of Files / Settings, + 1 the 8th (3..8 are 0..5, 9 is Lock Vault).
    static constexpr int kSettingsRail7HoverId = 30;
    // Settings with buttons: the rail entry of the page shown, the one marked while the focus is on
    // the section list (-1: the focus is on the page, its selected row is drawn like a hovered one),
    // and the colour picker control with the focus (-1 none).
    void setSettingsFocus(int railPos, int railFocusPos, int pickerFocus) {
        settingsRailPos_ = railPos;
        settingsRailFocus_ = railFocusPos;
        colorPickerFocus_ = pickerFocus;
    }
    // Last input wins (the app's LaserFocus): false while the stick / D-pad own the focus. Then the
    // Settings row / colour picker control the buttons selected stays drawn as the focus even with a
    // beam resting on another one (A acts on the selected one).
    void setLaserOwnsFocus(bool owns) { laserOwnsFocus_ = owns; }
    // Dialog pages (compact): a run of paragraph rows is one text panel (stepIdx 1 = heading line);
    // button rows sit side by side below it (stepIdx 1 = the main, accent-coloured button).
    static constexpr int kSettingsKindParagraph = 9;
    static constexpr int kSettingsKindButton = 10;
    static constexpr int kSettingsKindPluginLine = 8;  // a plugin list line (stepIdx: on; steps: remove armed)
    static constexpr int kSettingsKindShortcut = 7;  // a shortcut list line (stepIdx: on; steps: delete armed)

    // Settings overlay panel (re-uses panel & pointer interaction)
    // Dense cards (7 rows of 2) for long list pages such as the shortcut list.
    void setSettingsCompact(bool on) { settingsCompact_ = on; }
    // Shortcut list: the line being dragged and where it would land (-1 = no drag).
    void setSettingsDrag(int from, int to) {
        if (settingsDragFrom_ >= 0 && from < 0) {  // dropped: the line lands from where it was held
            listLandIdx_ = settingsDragTo_ >= 0 ? settingsDragTo_ : settingsDragFrom_;
            listLandPending_ = true;
        }
        if (from >= 0 && settingsDragFrom_ < 0) listDragInit_ = true;
        settingsDragFrom_ = from;
        settingsDragTo_ = to;
    }
    void setSettings(bool visible, const std::string& title,
                     const std::vector<SettingsRowVis>& rows, int selected,
                     const std::string& status);
    bool settingsVisible() const { return settingsVisible_; }
    int settingsRow() const { return settingsRow_; }
    int settingsHovered() const { return settingsHovered_; }
    // Segment of a segmented settings row under the pointer, or -1.
    int settingsSegmentHovered() const { return settingsSegmentHovered_; }
    void setSettingsSelected(int index) { settingsSelected_ = index; }
    // Header pager (< n / m >) for paged settings (the Buttons pages); pages <= 1 hides it.
    void setSettingsPager(int page, int pages) {
        settingsPage_ = page;
        settingsPages_ = pages;
    }
    // Pager arrow under the pointer: 0 = previous page, 1 = next page, -1 none.
    int settingsPagerHovered() const { return settingsPagerHovered_; }
    // A button in the settings header (e.g. "Install plugins"); "" hides it.
    void setSettingsHeaderButton(const std::string& label) { settingsHeaderButton_ = label; }
    bool settingsHeaderButtonHovered() const { return settingsHeaderHovered_; }
    // The status line is a warning (drawn in the warning colour).
    void setSettingsStatusWarn(bool warn) { settingsStatusWarn_ = warn; }

    VkDevice device() const { return device_; }

private:
    bool createRenderPass(VkFormat format, VkSampleCountFlagBits samples, VkRenderPass& out);
    VkSampleCountFlagBits chooseSampleCount() const;
    bool createMsaaTarget(int32_t width, int32_t height);
    bool createDepthTarget(int32_t width, int32_t height, VkSampleCountFlagBits samples, VkImage& image,
                           VkDeviceMemory& memory, VkImageView& view);
    void destroyDepthTarget(VkImage& image, VkDeviceMemory& memory, VkImageView& view);
    bool initText();
    bool uploadFontAtlas(const FontAtlas& atlas, VkImage& image, VkDeviceMemory& memory,
                         VkImageView& view);
    bool createSamplerAndDescriptors();
    bool createPipelines();
    bool buildPipeline(const std::string& vertName, const std::string& fragName,
                       VkPipelineLayout layout, VkPipeline& out, bool blend = false,
                       VkRenderPass pass = VK_NULL_HANDLE,
                       VkSampleCountFlagBits samples =
                           VK_SAMPLE_COUNT_FLAG_BITS_MAX_ENUM,
                       const VkPipelineVertexInputStateCreateInfo* vertexInput = nullptr,
                       VkColorComponentFlags writeMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
                       bool fade = false,  // fade: multiplies the target by the source alpha
                       // Depth test (never write) with this compare op; MAX_ENUM = no test.
                       VkCompareOp depthCompare = VK_COMPARE_OP_MAX_ENUM,
                       bool under = false);  // under: draws behind what the target holds (premultiplied)
    struct VideoSlot;
    // --- Single-sampled eye pass (360/180) -------------------------------
    // In immersive projection the eye pass renders straight into the
    // swapchain image (renderPass1x_: 1x colour + 1x depth, no MSAA target,
    // no resolve) with 1x variants of every pipeline that pass can bind.
    // Flat mode keeps renderPass_ (MSAA); the controller models layer uses
    // renderPass1x_ and these pipelines too (supersampled instead).
    bool createSingleSamplePipelines();          // core set (startup)
    bool createYcbcrSingleSample(VideoSlot& v);  // a video slot's sphere / quad
    // Picks this frame's eye-pass variant (builds missing YCbCr 1x pipelines
    // first); true = single-sampled.
    bool wantSingleSampleEye();
    // The 1x depth target, framebuffers and every non-YCbCr 1x pipeline the
    // eye pass may bind exist (shared by wantSingleSampleEye and the startup log).
    bool singleSamplePipelinesReady() const;
    // The pipeline to bind in the current eye pass for `p` (its 1x variant
    // while eyeSingleSample_; else `p`).
    VkPipeline eyePipeline(VkPipeline p) const;
    // Model pipeline for `pass` / `samples` (renderPass_ or renderPass1x_).
    bool buildModelPipeline(VkRenderPass pass, VkSampleCountFlagBits samples, VkPipeline& out);
    // --- Visibility mask (XR_KHR_visibility_mask) -------------------------
    bool buildMaskPipeline(VkRenderPass pass, VkSampleCountFlagBits samples, VkPipeline& out);
    void updateVisibilityMask(XrContext& xr, const XrView* views, uint32_t viewCount);
    void destroyVisibilityMask();
    // --- GPU timestamps ---------------------------------------------------
    void createTimestampPool();
    void gpuTimerNewFrame();
    // A begin / end timestamp pair (outside render passes) in `cb`; begin
    // returns the pair index or -1 (timing off / no free pair).
    int gpuTimerBegin(VkCommandBuffer cb, int pair);
    void gpuTimerEnd(VkCommandBuffer cb, int pair);
    int gpuTimerBeginVideo(VkCommandBuffer cb);   // next free video pair
    bool createVideoResources(VideoSlot& v, int width, int height);
    void destroyVideoResources(VideoSlot& v);
    bool createDepthDummy();
    void destroyDepthDummy();
    bool createDepthResources(VideoSlot& v, int width, int height);
    void destroyDepthResources(VideoSlot& v);
    bool createDepthGrabResources(VideoSlot& v);
    void destroyDepthGrabResources(VideoSlot& v);
    void writeDepthDescriptors(VideoSlot& v);
    bool depth3dAvailable_ = false;           // setDepth3dAvailable()
    bool depth3dEligibleSlot(int slot) const;  // flat, mono, no still / page / music player
    bool depth3dActive(int slot) const;
    bool depth3dPending(int slot) const;    // asked for, the map / fade-in not there yet
    bool depth3dSideBySide(int slot) const;  // active or pending: the layer is cut in two
    void fillDepthPush(int slot, float extra[4], float& rangeW) const;
    bool createYcbcrPipeline(VideoSlot& v, uint32_t fourcc, int colorspace, bool fullRange);
    void destroyYcbcr(VideoSlot& v);
    // (Re)builds the conversion + pipelines when the format or colour metadata changed.
    bool ensureYcbcrPipeline(VideoSlot& v, uint32_t fourcc, int colorspace, bool fullRange);
    // The tail of updateVideoDmabuf once the frame's image, memory and view exist (the P010
    // test hook reaches the same code with an uploaded image): the HDR tags, the crop, the
    // direct 180/360 draw or the resolve, the retirement of the previous frame. `acquired`:
    // the image is already shader-readable (the hook's upload; a decoder frame is not).
    void presentVideoImage(VideoSlot& v, int slot, int width, int height, const int crop[4],
                           VkImage image, VkDeviceMemory memory, VkImageView view,
                           std::shared_ptr<void> keepAlive, const HdrInfo& hdr, bool acquired);
    // HDR to SDR (docs/HDR_TO_SDR.md sections 3-4): the four 1D curves as one 1024x1
    // R16G16B16A16_SFLOAT texture in the slot (set 1 of the HDR pipelines), rebuilt when the
    // frame's tags or the brightness change; and the HDR pipelines (built when the first HDR
    // frame needs them, destroyed with destroyYcbcr). The curves outlive destroyYcbcr: the
    // software path resolves through them too.
    bool ensureHdrCurves(VideoSlot& v);
    bool ensureHdrPipelines(VideoSlot& v);
    void destroyHdrCurves(VideoSlot& v);
    // The software HDR resolve (docs/HDR_TO_SDR.md section 5): everything the pass needs,
    // and the recording of the pass itself (into the upload command buffer, after the
    // plane uploads).
    bool ensureSwHdrResolve(VideoSlot& v, int width, int height, bool wantMips);
    void recordSwHdrResolve(VkCommandBuffer cmd, VideoSlot& v);
    // The readers of the resolved RGBA picture (resolve set + sampler, the quad / sphere /
    // glow / glass pipelines) and the resolve render pass, without a dma-buf: the software
    // HDR path resolves into the same target (docs/HDR_TO_SDR.md section 5). Called by
    // createYcbcrPipeline and by the software HDR resolve.
    bool ensureResolveReaders(VideoSlot& v);
    // `mips`: a full mip chain (flat screens shown small); 180/360 needs none.
    bool createResolveTarget(VideoSlot& v, int width, int height, bool mips = true);
    void destroyRetiredFrames(VideoSlot& v, std::size_t keep);  // oldest first, down to `keep`
    void destroyResolveTarget(VideoSlot& v);
    bool createModelPipeline();
    // Content-sized layout for the downloads-window buttons (centered, along the
    // bottom). Fills centre-x and half-width per button.
    void downloadsButtonLayout(std::vector<float>& cx,
                               std::vector<float>& halfW) const;
    bool importDmabufImage(VideoSlot& v, const DrmVideoFrame& frame, VkImage& image,
                           VkDeviceMemory& memory, VkImageView& view,
                           bool& fdConsumed);
    // `acquireOnly`: just hand the decoder's frame to the GPU (direct 180/360).
    void resolveFrame(VideoSlot& v, VkImage importedImage, bool acquireOnly = false, bool acquired = false);
    void updatePointer();
    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const;
    VkShaderModule loadShaderModule(const std::string& filename);

    struct ViewTargets {
        int32_t width = 0;
        int32_t height = 0;
        std::vector<VkImageView> imageViews;
        std::vector<VkFramebuffer> framebuffers;
        // Eye targets only: renderPass1x_ framebuffers (swapchain image + 1x depth).
        std::vector<VkFramebuffer> framebuffers1x;
    };

    // One UI-layer pass: which image, the pixel sub-rect drawn, and the
    // panel-space window (metres) that maps onto it.
    struct UiLayerPass {
        uint32_t imageIndex = 0;
        int32_t px = 0, py = 0, pw = 0, ph = 0;
        float cx = 0.0f, cy = 0.0f, hw = 1.0f, hh = 1.0f;
        float headPos[3] = {0.0f, 0.0f, 0.0f};
        // The music side panel's own layer (musicPanelSwapchain_): the window is in panel-local metres
        // (origin = the panel's centre) and the pass draws only the panel.
        bool musicPanel = false;
        // >= 0: a maximized music player into that screen's own layer image (renderMusicScreenLayer): the
        // window is the screen in its model units (3.2 x 1.8), the pass draws its backdrop and the player.
        int musicScreen = -1;
        float fade = 1.0f;  // its content's opacity (fade in / out with the dock)
    };
    // Shared body of renderView (eye pass, layer == nullptr) and renderUiLayer.
    void recordView(uint32_t viewIndex, uint32_t imageIndex, const XrView& view,
                    const UiLayerPass* layer);
    bool panelPassOwnsUi(bool layerPass) const { return layerPass == uiLayerLive(); }
    float panelBendRadius(float panelDist) const {
        const bool curved = panelCurve_ > 0.01f && !(uiLayerLive() && !uiLayerCylinder_);
        return curved ? panelDist / panelCurve_ : 0.0f;
    }
    bool uiLayerEnabled_ = true;
    bool uiLayerReady_ = false;
    bool uiLayerCylinder_ = false;   // runtime can bend the layer (else it stays flat)
    VkRenderPass uiLayerPass_ = VK_NULL_HANDLE;
    ViewSwapchain uiSwapchain_;
    bool createLayerTargets(const ViewSwapchain& sc, ViewTargets& out);
    void destroyLayerTargets(ViewTargets& t);
    // A flat screen shown as a composition layer: the video / page is copied
    // into a swapchain sized to its angular size (so the compositor never
    // minifies it much), re-done whenever a new frame arrives.
    struct ScreenLayer {
        ViewSwapchain sc;
        ViewTargets targets;
        uint64_t drawnSerial = 0;   // frameSerial_ last copied
        int drawnBadge = -1;        // screen number drawn into it (0 = none)
        int drawnOverlay = -1;      // on-screen title / episode arrows drawn into it
        bool web = false;
        bool picture3d = false;     // a still picture with a view per eye, side by side
        int wantW = 0;              // texels wanted across ONE view (angular size), for the resolve size
        bool halfResolve = false;   // the video is converted at half size for this layer
        // A screen keeps ONE swapchain across slide changes, flat <-> 3D and across shapes: a capacity
        // that holds the sizes it has needed so far (with room for the two views of 2D-to-3D where that can
        // be switched on). The content draws into the sub-rect contentW x contentH at the image's top-left and submits exactly
        // that rect as imageRect; the copy clears the whole image first, so everything outside the
        // rect is defined too (also after a larger slide was in the same image). Grown only when the
        // content really needs more; a picture screen's is freed when it stops being one.
        int32_t contentW = 0, contentH = 0;
        bool content3d = false;     // contentW is two views side by side made by 2D-to-3D
        // The rect the last recorded copy drew - submitted as imageRect, so the compositor never
        // samples outside what was drawn - and how it is cut into views. hasImage: any copy has been
        // recorded into this swapchain at all; until then the layer is not submitted (a fresh
        // swapchain's images are undefined until drawn).
        int32_t shownW = 0, shownH = 0;
        StereoMode shownStereo = StereoMode::Mono;
        bool shown3d = false;       // (the views were made by 2D-to-3D: never swapped)
        bool hasImage = false;
        // A maximized music player's image: what it shows (musicScreenContentKey), the part of the image
        // it fills. The compositor filters without mips, so the image follows the screen's angular size
        // (a UI drawn straight into the eye buffers, or minified far, shimmers).
        std::string musicKey;
        int32_t musicW = 0, musicH = 0;
        int32_t musicShownW = 0, musicShownH = 0;  // the part its last drawn image fills: what is submitted
        bool musicFailed = false;   // no swapchain: the player stays in the eye passes
    };
    ScreenLayer screenLayers_[kMaxVideoSlots];
    bool screenLayerLive_[kMaxVideoSlots] = {};   // eye passes skip these screens
    float letterbox_[kMaxVideoSlots] = {};        // setLetterbox()
    uint64_t frameSerial_[kMaxVideoSlots] = {};   // bumps with every new video / page frame
    // The slideshow progress bar under a picture screen shown as a layer: its own small layer per screen
    // (placed and bent like the screen's), so the compositor draws it as sharp as the screen. Redrawn only
    // when the filled length (in texels) or the colour changes. The eye-pass drawing is the fallback.
    static constexpr int kBarLayerW = 4096;  // (wide: the round ends stay crisp on a panorama)
    static constexpr int kBarLayerH = 16;
    // The rows of it that are used: about one per display pixel. (Twice as many shimmer: the compositor takes
    // one bilinear sample per pixel, and the bar is only some three pixels high.)
    static constexpr int kBarLayerRows = 8;
    struct BarLayer {
        ViewSwapchain sc;
        ViewTargets targets;
        long long drawnKey = -1;
    };
    BarLayer barLayers_[kMaxVideoSlots];
    float barHalfH_[kMaxVideoSlots] = {};  // the bars' half height now (progressBarHalfH)
    bool slideNoted_[kMaxVideoSlots] = {};                    // noteSlide(), and the layer from before it
    XrSwapchain slideLayerBefore_[kMaxVideoSlots] = {};
    ViewSwapchain cursorSwapchain_;                // pointer cursor over layer screens
    ViewTargets cursorTargets_;
    // The laser beam as a thin billboard layer: the compositor depth-sorts
    // layers, so it is hidden behind panels and visible in front of them
    // (drawn into the eye buffers it would always be behind every layer).
    ViewSwapchain beamSwapchain_;
    ViewTargets beamTargets_;
    bool beamDrawn_ = false;
    float beamRgb_[3] = {0.0f, 0.0f, 0.0f};  // the accent colour it was drawn in
    // The controller models (and button labels) as two world-space quad
    // layers, one per eye (eye visibility left / right), submitted after the
    // screen and UI layers (under the beam and cursor): in the eye buffers
    // they are composited first, so every layer screen covered them, and
    // SteamVR composites a further projection layer under the quad layers
    // too. Each eye's image is rendered exactly like that eye's view (its
    // pose and asymmetric FOV), and its quad is that view's image plane at
    // the content's depth (renderLayersAfter: modelLayerDist_, from the
    // controllers' / cards' depth range, clamped to kModelLayerMinDist ..
    // kModelLayerMaxDist and smoothed), so it shows the same pixels and is
    // reprojected as world-locked content at about the right distance. One
    // swapchain per eye, supersampled: kModelLayerSupersample x the eye
    // buffer's linear size (capped at kModelLayerMaxSide, never below the eye
    // size), rendered single-sampled (the compositor's downsampling is the
    // anti-aliasing and sharpens the labels' small text) at that full density
    // whatever the adaptive eye scale, with modelLayerPass_ (renderPass1x_, or
    // renderPass_ on a device without MSAA), its own 1x depth target
    // (modelDepth*_, swapchain-sized, shared by both eyes) cleared
    // transparent, and the 1x pipeline variants (modelLayerSingle_). Used
    // only while the models may be seen and a screen or the UI is a layer;
    // otherwise they stay in the eye buffers.
    static constexpr float kModelLayerDist = 0.5f;  // start / fallback distance
    static constexpr float kModelLayerMinDist = 0.2f;
    static constexpr float kModelLayerMaxDist = 1.5f;
    static constexpr float kModelLayerSupersample = 1.5f;
    static constexpr int32_t kModelLayerMaxSide = 4096;
    float modelLayerDist_ = kModelLayerDist;           // smoothed quad distance (metres)
    std::chrono::steady_clock::time_point modelLayerDistT_{};
    ViewSwapchain modelSwapchains_[2];
    ViewTargets modelTargets_[2];
    VkRenderPass modelLayerPass_ = VK_NULL_HANDLE;   // not owned (renderPass1x_ / renderPass_)
    bool modelLayerSingle_ = false;                  // bind the 1x variants (eyePipeline)
    VkImage modelDepthImage_ = VK_NULL_HANDLE;
    VkDeviceMemory modelDepthMemory_ = VK_NULL_HANDLE;
    VkImageView modelDepthView_ = VK_NULL_HANDLE;
    bool modelLayerReady_ = false;      // swapchains + framebuffers exist
    bool modelLayerThisFrame_ = false;  // decided by the first eye pass
    bool modelsInView_ = true;          // an active model may be seen (renderLayersBefore)
    // True when a bounding sphere around an active controller's model reaches
    // into either view's frustum (cheap: no layer when the hands are out of view).
    bool controllerModelsInView(const XrView* views, uint32_t viewCount) const;
    bool createModelLayerTargets(const ViewSwapchain& sc, ViewTargets& out);
    // Records the controller models for one view into commandBuffer_ (inside
    // an eye or models-layer pass, model pipeline bound).
    void drawControllerModels(const XrView& view);
    // The part of a view the models layer has to cover: the tangent-space
    // bounds (x right, y up) of the controller models, button-label cards,
    // leader lines and rings as this view sees them, clipped to its FOV.
    // False when none of it is in the view. Pieces reaching past the near
    // plane are clipped to it. nearD / farD (optional): the depth range of
    // that content along the view axis (metres, near-plane clipped).
    struct TanRect {
        float l = 0.0f, r = 0.0f, d = 0.0f, u = 0.0f;
    };
    bool modelLayerBounds(const XrView& view, TanRect& out, float* nearD = nullptr, float* farD = nullptr) const;

    // Button labels (setButtonLabels). Laid out once per frame in world space
    // (renderLayersBefore), then drawn per view after the models, in the same
    // pass: the models layer, else the eye buffers. Cards billboard toward the
    // head and follow the (smoothed) model pose. Leader lines and button dots
    // are depth-tested against the models (hidden behind the controller),
    // the cards and their text are not.
    struct LabelCardDraw {
        int hand = 1;
        math::Vec3 centre, right, up, normal;  // billboard frame (shared per hand)
        float hw = 0.0f, hh = 0.0f;            // half-size, metres
        math::Vec3 edge, tip;                  // leader line: card edge -> the button's edge / ring
        // The ring around the part (world): centre, plane normal, the long
        // axis in that plane, and the half-sizes along / across it (equal for
        // a circle; a capsule round the pill-shaped menu / view button).
        bool ring = false;
        math::Vec3 ringCentre, ringNormal, ringAxis;
        float ringHW = 0.0f, ringHH = 0.0f;
        bool leader = false;
        float alpha = 1.0f;
        std::vector<std::string> lines;
    };
    std::vector<ButtonLabelCard> buttonLabels_;
    bool buttonLabelsShown_ = false;
    float buttonLabelFade_[2] = {0.0f, 0.0f};
    // 0..1: the cards go from kLabelCardCol's alpha to kLabelCardOpaqueA while
    // the selected screen shows 3D (SBS / TB) or a 360/180 video is shown.
    float labelCardOpaque_ = 0.0f;
    // Render-target pixels per eye-buffer pixel while drawButtonLabels draws
    // into the supersampled models layer (1 elsewhere): scales the text's stem
    // thickening (kLabelTextStemPx, eye pixels) so its weight is unchanged.
    float labelPxScale_ = 1.0f;
    // The viewport (pixels) of the pass drawButtonLabels / drawScreenOverlay record into (uiShapeParam).
    float uiViewportW_ = 1024.0f, uiViewportH_ = 1024.0f;
    std::chrono::steady_clock::time_point buttonLabelFadeT_{};
    std::vector<LabelCardDraw> labelDraws_;
    // Button positions in the model's space, by component key (labelComponentKey):
    // bounding-box centres of the glTF nodes, else SteamVR's json frames.
    struct LabelAnchor {
        std::string key;
        math::Vec3 centre;
        math::Vec3 half;   // half size of the bounding box
        int submesh = -1;  // first submesh of the node (its animated pose)
        std::string nodeName;
    };
    std::vector<LabelAnchor> modelAnchors_[2];
    struct LabelJson {
        bool tried = false;
        bool compared = false;  // glTF vs json logged for the current mesh
        std::vector<SteamVrComponent> components;
        bool haveGrip = false;
        SteamVrComponent grip;  // openxr_grip, for a model drawn at the raw grip pose
        bool haveAim = false;
        SteamVrComponent aim;   // openxr_aim, for a model drawn at the aim pose (grip inactive)
    };
    LabelJson labelJson_[2];
    void layoutButtonLabels(const XrView* views, uint32_t viewCount);
    // Records the laid-out labels for one view (inside an eye or models-layer pass);
    // glyph instances are appended at `glyphCount` in `glyphs` / `glyphBuf`.
    void drawButtonLabels(const XrView& view, void* glyphs, VkBuffer glyphBuf, uint32_t& glyphCount);
    // `half` (optional): the part's bounding-box half size (a few mm for a
    // json frame); `rot`: the node's animated turn in model space.
    // `animated` false: the part at rest (no press / tilt), for the layout frame.
    bool labelAnchor(int hand, const std::string& component, math::Vec3& out, math::Vec3* half = nullptr,
                     math::Quat* rot = nullptr, bool animated = true);
    float labelTextWidth(const FontAtlas& font, float scale, const std::string& s) const;
    // badge: 0 = none, else the screen number (+10 when it is the selected one);
    // glyphCursor: next free glyph instance in pass slot 3 (shared by the copies).
    // `rectW/rectH`: the sub-rect of the image this copy draws into (a picture screen's content rect
    // in its capacity image; 0: the whole image). The whole image is cleared either way.
    void recordScreenCopy(int slot, const ScreenLayer& L, uint32_t imageIndex, int badge, uint32_t& glyphCursor,
                          int32_t rectW = 0, int32_t rectH = 0);
    VkPipeline uiPipelineLayer_ = VK_NULL_HANDLE;
    // Writes alpha only (no blend): stamps alpha = coverage over a glass panel
    // so the layer is opaque there. SteamVR shows the layers underneath only
    // where a layer's alpha is exactly zero, so partial alpha has to stay
    // confined to anti-aliased edges.
    VkPipeline uiPipelineLayerAlpha_ = VK_NULL_HANDLE;
    // Scales the whole layer image by the source alpha (closing fade-out).
    VkPipeline uiPipelineLayerFade_ = VK_NULL_HANDLE;
    VkPipeline textPipelineLayer_ = VK_NULL_HANDLE;
    VkPipeline thumbPipelineLayer_ = VK_NULL_HANDLE;
    VkPipeline pipelineLayer_ = VK_NULL_HANDLE;   // NV12 video quad (screen picker preview)
    // Frosted-glass backdrop: the blurred video behind a panel (layer pass only).
    VkPipelineLayout glassPipelineLayout_ = VK_NULL_HANDLE;  // NV12 textures + GlassPush
    VkPipeline glassPipelineLayer_ = VK_NULL_HANDLE;
    // Glow around browser screens (page texture in the text descriptor layout).
    VkPipelineLayout ambilightWebLayout_ = VK_NULL_HANDLE;
    VkPipeline ambilightWebPipeline_ = VK_NULL_HANDLE;
    bool ambilightWebTried_ = false;
    bool ambilightAllScreens_ = true;
    // The same over browser pages (RGBA in the text descriptor layout).
    VkPipelineLayout glassWebLayout_ = VK_NULL_HANDLE;
    VkPipeline glassPipelineWebLayer_ = VK_NULL_HANDLE;
    bool glassWebTried_ = false;
    bool glassPushOk_ = false;  // the device takes GlassPush (> 128 bytes)
    ViewTargets uiLayerTargets_;
    // This frame's UI layer, recorded before the eye passes and submitted after
    // the screen layers (see renderLayersBefore).
    CompositionLayer uiLayer_{};
    bool uiLayerPending_ = false;
    // The music side panel's own layer (stage S2): right of the dock or the hub, recorded in renderLayersBefore
    // and submitted right after uiLayer_. Redrawn only when its content changes (musicPanelKey_);
    // otherwise the last released image is shown again. Without it (no layers, or its swapchain
    // failed) the eye passes draw the panel.
    static constexpr int kMusicPanelLayerW = 1024;
    static constexpr int kMusicPanelLayerH = 1280;
    ViewSwapchain musicPanelSwapchain_;
    ViewTargets musicPanelTargets_;
    bool musicPanelLayerReady_ = false;
    CompositionLayer musicPanelLayer_{};
    bool musicPanelLayerPending_ = false;
    bool musicPanelImageValid_ = false;  // an image was released since the swapchain was made
    std::string musicPanelKey_;          // what the last released image shows (empty: nothing)
    MusicPanel musicPanel_;
    musiclib::Frame musicPanelLib_;
    MusicPanelLayout musicPanelLayout_ = computeMusicPanelLayout(1.9f, 1.2f);
    float musicPanelAnim_ = 0.0f;     // 0 = pushed in, 1 = popped out (the drawer slides from the dock / the hub)
    float musicPanelEase_ = 0.0f;     // ... eased: how far the drawer is out (the strip button's icon follows it)
    bool musicPanelSlideIn_ = true;   // the next time it may show beside the dock it slides out (after the hub / a dialog / no music)
    bool musicPanelAtHub_ = false;    // it stands beside the hub (also while that closes), else beside the dock
    bool musicPanelBehind_ = false;   // a dialog / the keyboard is up over the hub: drawn behind a scrim, no laser
    bool musicPanelMusic_ = false;    // there was music in the last frame
    float musicPanelAlpha_ = 0.0f;    // fades with the dock (pinned: stays)
    bool musicPanelDrawn_ = false;    // on screen this frame (hit tests)
    bool musicPanelOnEye_ = false;    // the eye passes draw it this frame (no layer)
    float musicPanelPointerX_ = 0.0f;
    float musicPanelPointerY_ = 0.0f;
    std::chrono::steady_clock::time_point musicPanelAnimT_{};
    // The panel's visible window this frame (panel-local metres, the drawer's reveal applied) and its
    // centre in panel space; set by updateMusicPanelState().
    float musicPanelCx_ = 0.0f, musicPanelCy_ = 0.0f;
    float musicPanelVisL_ = 0.0f;  // left edge of the revealed part, panel-local
    void updateMusicPanelState();
    std::string musicPanelContentKey() const;
    std::string musicPanelBackdropKey(const math::Mat4& base, float bendR, const float headPos[3]) const;
    float miniCoverHalfU_ = 0.5f;  // the strips' cover: half its share of the thumbnail card's width
    void appendMusicBodyKey(std::string& k, const MusicView& mv) const;
    std::string musicScreenContentKey(int slot) const;
    // The maximized player of a music screen into its own layer image (redrawn only when it changed); false:
    // nothing to show. The pass is submitted, not waited for.
    bool renderMusicScreenLayer(XrContext& xr, int slot, const XrView* views, uint32_t viewCount);
    void touchMusicRowCovers(int slot);
    void renderMusicPanelLayer(XrContext& xr, const XrView* views, uint32_t viewCount);
    // The performance overlay's own layers (gfx/stats_layer.hpp): its image, redrawn only when the text
    // changes, shown by one head-locked quad per eye over everything else. Nothing of it exists while the
    // overlay is off. Not used (the eye passes draw the text, as before) without a layer screen, while the
    // hub / a dialog is up (it covers the text), or when the frame has no two layers to spare.
    void renderStatsLayer(XrContext& xr);
    void submitStatsLayer(std::vector<CompositionLayer>& out);
    bool statsLayerWanted();
    bool hubOrDialogUp() const;
    int layersThisFrame() const;  // at most, the projection layer included (after the first eye pass)
    bool statsTextBold() const;
    ViewSwapchain statsSwapchain_;
    ViewTargets statsTargets_;
    stats::Window statsWindow_;           // what the last released image shows
    std::vector<std::string> statsDrawn_; // ... its text (empty: no image yet)
    bool statsDrawnBold_ = false;
    XrPosef statsEyes_[2]{};              // the eyes in head space, this frame
    bool statsLayerReady_ = false;        // image and eye poses are there this frame
    bool statsOnLayer_ = false;           // decided by the first eye pass
    bool statsLayerFailed_ = false;       // no swapchain: tried again when the overlay is switched on again
    bool statsNoRoomLogged_ = false;
    uint32_t maxLayers_ = 0;              // the runtime's limit
    int statsOthers_ = 0;                 // the frame's other layers, as counted for it (log, test)
    // The panel pose (flat quad at its centre) for the eye-pass fallback / the layer.
    math::Mat4 musicPanelPose(const math::Mat4& base, float bendR, float cx, float cy) const;

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex_ = 0;
    VkQueue queue_ = VK_NULL_HANDLE;

    XrGraphicsBindingVulkan2KHR binding_{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};

    VkFormat colorFormat_ = VK_FORMAT_UNDEFINED;
    VkSampleCountFlagBits sampleCount_ = VK_SAMPLE_COUNT_1_BIT;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkPipeline ambilightPipeline_ = VK_NULL_HANDLE;
    VkPipeline ambilightPipeline1x_ = VK_NULL_HANDLE;     // 1x variants for the single-sampled eye pass (on first use)
    VkPipeline ambilightWebPipeline1x_ = VK_NULL_HANDLE;
    bool ambilight1xTried_ = false, ambilightWeb1xTried_ = false;
    VkPipelineLayout spherePipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline spherePipeline_ = VK_NULL_HANDLE;
    VkPipelineLayout uiPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline uiPipeline_ = VK_NULL_HANDLE;
    // uiPipeline_ with a depth test (no depth write) against the controller
    // models: the button labels' leader lines and dots (renderPass_ only).
    VkPipeline uiPipelineDepth_ = VK_NULL_HANDLE;

    float ambilightIntensity_ = 0.55f;
    float ambilightReach_ = 0.46f;
    float mainScreenScale_ = 1.0f;
    float eyePxPerRad_ = 0.0f;
    float themeAccentRgb_[4] = {0.25f, 0.78f, 1.0f, 1.0f};  // RGBA (alpha stays 1)
    float themeTextRgb_[4] = {0.97f, 0.98f, 1.0f, 1.0f};
    // The accent colour in 18 bits, for cache keys of things drawn in it.
    int themeAccentKey() const {
        const uint32_t c = uicolor::fromFloat(themeAccentRgb_);
        return static_cast<int>(((c >> 18) & 0x3F) << 12 | ((c >> 10) & 0x3F) << 6 | ((c >> 2) & 0x3F));
    }
    int colorPickerTarget_ = -1;
    float colorPickerHsv_[3] = {0.0f, 0.0f, 1.0f};
    bool colorPickerAdjusted_ = false;
    int colorPickerDrag_ = -1;
    int colorPickerZone_ = -1;
    int colorPickerFocus_ = -1;  // the control with the button focus
    int settingsRailPos_ = 0;    // the Settings rail entry of the page shown
    int settingsRailFocus_ = -1; // the rail entry marked by the buttons (-1: the focus is on the page)
    bool laserOwnsFocus_ = true; // setLaserOwnsFocus
    float colorPickerPtr_[2] = {0.0f, 0.0f};  // the laser on the panel (panel units)
    bool colorPickerPtrValid_ = false;
    void colorPickerHitTest(float hx, float hy);

    ProjectionMode projectionMode_ = ProjectionMode::Flat;
    LensShape lensShape_;
    StereoMode stereoMode_ = StereoMode::Mono;
    bool swapEyes_[kMaxVideoSlots] = {};
    bool drawModels_ = false;

    bool statsVisible_ = false;
    std::vector<std::string> statsLines_;

    // Downloads overlay (list of jobs).
    bool downloadsVisible_ = false;
    std::string downloadsTitle_;
    std::vector<std::string> downloadsRows_;
    std::string downloadsStatus_;
    bool downloadsActive_ = false;
    bool downloadsAllDone_ = false;
    bool downloadsFailed_ = false;
    std::vector<std::string> downloadsButtons_;
    std::vector<DownloadItem> downloadJobs_;
    int downloadsBtnHovered_ = -1;
    int downloadsHovered_ = -1;
    int downloadsArrowHovered_ = -1;  // the expand arrow of this row (an index into downloadJobs_)
    bool closePending_ = false;       // the player closes when the downloads are finished
    std::string closeNote_;           // the pending-close note's text (empty: no note)
    // The pending-close note is drawn now: a line under the PIXEL VR name, which no page uses.
    bool closeNoteShown() const { return !closeNote_.empty() && !keyboardModal_.visible; }
    // Whether the row `i` of downloadJobs_ is listed under the current downloads filter (a file row
    // follows its job's state).
    bool downloadRowVisible(int i) const {
        const DownloadItem& it = downloadJobs_[static_cast<std::size_t>(i)];
        return downloadJobVisible(it.jobState >= 0 ? it.jobState : it.state);
    }
    // One visible row of the Downloads list (downloadRowsShown): its item index and its card.
    struct DownloadRowVis {
        int row = -1;
        float cx = 0.0f, cy = 0.0f, hw = 0.0f, hh = 0.0f;
    };
    // The rows the filter lets through, from downloadsFirst_, that fit on the panel, with their
    // rects. Shared by the drawing and the laser's hit-test, so they cannot disagree.
    void downloadRowsShown(std::vector<DownloadRowVis>& out) const;
    int downloadsShownCount() const;
    int downloadsJobBtnHovered_ = -1;
    // Whether a job with `state` is listed under the current downloads filter
    // (0 = all, 1 = active/paused/queued, 2 = completed).
    bool downloadJobVisible(int state) const {
        if (downloadsFilter_ == 1) return state == 0 || state == 3 || state == 4;
        if (downloadsFilter_ == 2) return state == 1;
        return true;
    }

    // Action menu state
    ActionMenuData actionMenu_{};
    int actionMenuBtnHovered_ = -1;
    bool actionMenuInside_ = false;
    bool actionMenuCloseHovered_ = false;
    std::string panelToast_;
    bool panelToastWarn_ = false;
    float panelToastAlpha_ = 0.0f;
    int actionMenuKeyHovered_ = -1;
    int keyboardKeyHovered_ = -1;
    bool keyboardFieldHovered_ = false;
    float keyboardFieldHitX_ = 0.0f;  // panel-space x of the pointer on the field
    // Caret stops of the drawn text field: (panel x, byte offset), left to right.
    std::vector<std::pair<float, int>> kbCaretStops_;
    bool browserOnNetwork_ = false;

    // Flat-screen placement in the app reference space (updated by recenter and
    // thumbstick distance control).
    float screenPivot_[3] = {0.0f, 0.0f, 0.0f};
    float screenForward_[3] = {0.0f, 0.0f, -1.0f};
    float screenYaw_ = 0.0f;
    float recenterPitch_ = 0.0f;  // head pitch at recenter (screen/controls tilt)
    float sphereYaw_ = 0.0f;  // recenter longitude offset for 360/180 content
    float sphereYawOffset_ = 0.0f;  // 360/180 horizontal pan offset (radians)
    float spherePitch_ = 0.0f;  // 360/180 viewpoint tilt (radians)
    float sphereZoom_ = 1.0f;   // 360/180 FOV scale (>1 pushes content farther)

    // The sphere draw's choice for a video slot (which pipeline / set, or
    // nothing this frame).
    struct SphereVideoPath {
        bool draw = false;      // false: the sphere shows nothing this frame
        bool direct = false;    // straight from the decoder's frame (Y'CbCr sampler)
        bool resolved = false;  // the resolved RGBA copy (else the CPU luma / chroma textures)
        bool hdr = false;       // direct, converted to SDR in the shader (set 1 = the curves)
        VkPipeline pipe = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    static bool videoResolved(const VideoSlot& v);  // draws from the resolved RGBA copy
    SphereVideoPath sphereVideoPath(const VideoSlot& v) const;
    float stereoFocusOffset_ = 0.0f;  // radians: range.w of a stereo sphere push
    float screenDistance_ = 3.0f;
    float screenCurvature_ = 0.0f;  // 0.0 = flat plane (default), 1.0 = deep cinema curve

    // Transport HUD state.
    bool transportVisible_ = false;
    float transportProgress_ = 0.0f;
    bool transportPaused_ = false;
    double transportElapsed_ = 0.0;   // seconds played
    double transportDuration_ = 0.0;  // seconds total
    bool timeShowRemaining_ = false;  // right readout shows time-left vs. total
    bool pointerOnTimeToggle_ = false;
    int transportLive_ = 0;
    ChapterList transportChapters_;
    float volumeDisplay_ = 1.0f;
    bool volumeMuted_ = false;
    MusicView musicViews_[kMaxVideoSlots + 1];         // + the side panel (kMusicPanelViewSlot)
    MusicQueueLayout musicQueueLayouts_[kMaxVideoSlots + 1];  // R2: the queue list as last drawn
    // R3: the queue drag (setMusicDrag) and where the laser puts it (worked out by the hit test).
    int musicDragSlot_ = -1;
    int musicDragRow_ = -1;
    int musicDragGap_ = -1;
    int musicDragEdge_ = 0;
    bool musicDragInside_ = false;
    float musicDragY_ = 0.0f;  // the laser's height on that list (its units)
    static std::string musicRowCoverThumbKey(const std::string& key) { return "mrc:" + key; }
    MusicViewLayout musicLayouts_[kMaxVideoSlots + 1];
    MusicViewAdaptiveState musicAdaptive_[kMaxVideoSlots + 1];
    // The head distance each screen's layout was made for: held until it has changed by a few percent, or the
    // layout (and with it the layer's image) would change with every small head movement.
    float musicLayoutDist_[kMaxVideoSlots] = {};
    // MU1 stage 6: the word-wrapped lyric lines, cached per slot and per line keyed by (content, width,
    // scale) so the wrap (a binary search with a substring per step) runs once per line, not per eye per
    // frame or per window move.
    struct LyricWrapCache {
        uint64_t content = 0;  // MusicView::lyricContent
        float maxW = 0.0f;
        float scale = 0.0f;
        bool synced = false;
        std::vector<std::vector<std::string>> lines;  // per absolute line: its wrapped rows (once `done`)
        std::vector<char> done;
    };
    LyricWrapCache lyricWrapCache_[kMaxVideoSlots + 1];  // per window: the screens, then the panel
    float headPos_[3] = {0.0f, 0.0f, 0.0f};
    bool headPosValid_ = false;
    int musicHoverSlot_ = -1;
    struct ScreenOverlay {
        std::string title;
        std::chrono::steady_clock::time_point shownAt{}, until{};
        bool nav = false;  // an episode: previous / next arrows while the laser is on it
        bool rotate = false;  // a picture: turn buttons in the lower corners while the laser is on it
        std::string skip;  // "Skip Intro" / "Skip Credits" pill at the lower right (empty: none)
        std::string subs;  // subtitle lines
        bool warn = false;  // the title is a problem (amber rim), not a plain title
    };
    std::string skipTag_ = "RB";  // the button named on the skip pill (empty: none)
    bool transportStalled_ = false;  // the selected screen waits for data (the Play button pulses)
    FrameStepDockView frameStepDock_;
    bool pointerOnDock_ = false;     // the laser is on the dock (a button, the timeline, the plate)
    // Hover tooltips of the three right-hand dock pills (format, tracks, screen); empty = none.
    std::string hudTipFormat_, hudTipAudio_, hudTipScreen_;
    // The dock tooltip text for a button ("" = none).
    std::string dockTooltip(int button) const;
    // A dock tooltip shows in the row above the dock (flank pills, the time readout), not inside it.
    // Shared by the drawing and the UI layer's window, so the window reaches up to it.
    bool dockTipAbove() const;
    // The title pill at the top of a screen: wrapped at words to two lines at full size.
    void drawScreenTitlePill(int slot, float ax, float alpha, const math::Mat4& ortho, uint32_t& glyphCursor);
    int screenSkipSlot_ = -1;  // the screen whose skip pill the laser is on
    ScreenOverlay screenOverlay_[kMaxVideoSlots];
    int screenNavSlot_ = -1;   // the episode screen the laser is on
    int screenNavHover_ = -1;  // 0 = previous arrow, 1 = next arrow
    int screenRotateHover_ = -1;  // 0 = turn left button, 1 = turn right button (on screenNavSlot_)
    float screenTitleAlpha(int slot) const;
    int screenOverlayKey(int slot) const;
    void drawCopyText(const std::string& utf8, float cx, float cy, float h, float maxW, const float color[4], float ax,
                      const math::Mat4& ortho, uint32_t& glyphCursor);
    void drawScreenOverlay(int slot, float ax, const math::Mat4& ortho, uint32_t& glyphCursor, int eye = 0,
                           int stereo = 0);  // stereo: 0 mono, 1 side by side, 2 top / bottom
    // Where drawScreenOverlay draws: a screen's own image (3, its glyph buffer) or an eye picture (0 / 1),
    // there bent like the screen.
    int overlayGlyphs_ = 3;
    float overlayBend_ = 0.0f;
    enum class OverlayPipe { Ui, Text, Thumb };
    VkPipeline overlayPipe(OverlayPipe p) const;
    int musicHoverId_ = kMusicNone;
    std::string hudFormat_ = "2D Flat";
    std::string hudAudio_ = "Audio";
    std::string hudScreen_ = "Curved";
    bool hudFormatEnabled_ = true;
    bool hudAudioEnabled_ = true;
    bool audioPillEnabled() const {
        return musicDock_.active ? musicDock_.middleRightVisible : hudAudioEnabled_;
    }
    bool hudFormatActive_ = false;
    bool hudFormatDepth3d_ = false;
#ifdef PIXELVR_ENABLE_DEPTH3D
    bool depth3dTuningVisible_ = false;
    Depth3DParams depth3dTuningParams_{};
    int depth3dTuningDragSlider_ = -1;
    Depth3DTuningHit depth3dTuningHit_{};
    bool depth3dTuningPtrValid_ = false;
    float depth3dTuningPtrX_ = 0.0f;
    bool depth3dGearHovered_ = false;
#endif
    float sphereFollowYaw_ = 0.0f;
    bool sphereFollowInit_ = false;
    // 360 / 180: the subtitle of the main video floats below the view centre, 2 m away, and follows
    // the head lazily. Placed once per frame (updateSphereSubtitle), drawn by both eye passes.
    struct SphereSubtitle {
        bool on = false;       // something to draw this frame
        bool picture = false;  // the subtitle picture; otherwise the text lines
        math::Mat4 model;      // the quad's centre and facing (its local x / y are metres)
        float w = 0.0f, h = 0.0f;                 // size of the quad, metres
        float uv[4] = {0.0f, 0.0f, 1.0f, 1.0f};   // part of the picture shown: u0, v0, u1, v1
        std::string text;                         // the text the lines below were wrapped from
        std::vector<std::string> lines;
        std::vector<float> lineW;                 // width of each line, metres
        bool seeded = false;                      // the three angles below hold a place
        float yaw = 0.0f, pitch = 0.0f;           // direction it follows the head with (radians)
        float elev = 0.0f;                        // elevation of the quad's centre (radians)
        std::chrono::steady_clock::time_point lastT{};
    };
    SphereSubtitle sphereSub_;
    void updateSphereSubtitle(const XrView* views, uint32_t viewCount);
    void drawSphereSubtitlePicture(const math::Mat4& viewProj);

    struct CardThumbnail {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        std::string path;
        uint64_t version = 0;
        bool ready = false;
        // Filmstrip only: the part of the thumbnail that is picture (u0, v0, u1, v1; the rest is the
        // transparent canvas a portrait / square / very wide thumbnail is centred on), so the cell takes
        // the picture's own shape; and when it was last drawn (the slot reused first is the oldest).
        float content[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        float contentAspect = 0.0f;  // its width / height in pixels (0: unknown, the plain cell shape)
        uint64_t lastUse = 0;
        // R2 row covers ("mrc:" keys): when a music view last drew it. Drawn within kRowCoverDrawnHold: on
        // view, never evicted (only the rows actually drawn count, not the whole window the App sends).
        std::chrono::steady_clock::time_point drawnAt{};
        std::chrono::steady_clock::time_point wantedAt{};  // ... and when a view last asked for it, drawn or not
        // Filmstrip cells only: each cell owns its upload command buffer, fence and staging buffer, so
        // its thumbnail is submitted and not waited for (the frame thread never stalls on the GPU; a
        // cell still copying is simply retried on a later frame). The card path leaves these empty.
        VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
        VkFence uploadFence = VK_NULL_HANDLE;
        VkBuffer uploadStaging = VK_NULL_HANDLE;
        VkDeviceMemory uploadStagingMemory = VK_NULL_HANDLE;
        VkDeviceSize uploadStagingSize = 0;
        bool uploadPending = false;
    };
    // First the file browser's cards (12) or the Music tab's covers, then the timeline's scrub preview.
    static constexpr int kCardThumbSlots = musiclib::kCoverSlots;
    static constexpr int kScrubThumbSlot = kCardThumbSlots;
    static constexpr int kSubPicThumbSlot = kScrubThumbSlot + 1;  // + screen slot: that screen's subtitle picture
    static constexpr int kMiniPlayerThumbSlot = kSubPicThumbSlot + kMaxVideoSlots;
    static constexpr int kMusicPanelCoverSlot = kMiniPlayerThumbSlot + 1;  // the side panel's big cover
    static constexpr int kMusicScreenCoverSlot = kMusicPanelCoverSlot + 1;  // + screen: a music screen's cover
    static constexpr int kPanelLibraryThumbSlot = kMusicScreenCoverSlot + kMaxVideoSlots;  // + the side panel's Library's covers
    CardThumbnail cardThumbs_[kPanelLibraryThumbSlot + kCardThumbSlots];
    static constexpr int libraryThumbSlot(int coverSlot) {
        if (coverSlot < 0 || coverSlot >= 2 * kCardThumbSlots) return -1;
        return coverSlot < kCardThumbSlots ? coverSlot : kPanelLibraryThumbSlot + coverSlot - kCardThumbSlots;
    }
    int musicCoverThumbSlot(int viewSlot) const {
        if (viewSlot == kMusicPanelViewSlot) return kMusicPanelCoverSlot;
        return viewSlot >= 0 && viewSlot < kMaxVideoSlots ? kMusicScreenCoverSlot + viewSlot : -1;
    }
    // Each big cover's size (for the square crop) and its mean colour (the glow behind it).
    int musicCoverW_[kMaxVideoSlots + 1] = {};
    int musicCoverH_[kMaxVideoSlots + 1] = {};
    float musicCoverTint_[kMaxVideoSlots + 1][3] = {};
    float musicScreenPointerX_ = 0.0f;
    struct SubPicture {
        uint64_t id = 0;  // 0 = none
        int canvasW = 0, canvasH = 0, x = 0, y = 0, w = 0, h = 0;
        // A 3D subtitle track: the picture has one copy in each half of the canvas, side by side (1)
        // or one above the other (2), with a clear band at the canvas's middle. On a screen with that
        // 3D layout each eye gets its own copy.
        int twoHalves = 0;
    };
    SubPicture subPictures_[kMaxVideoSlots];
    void releaseThumbSlot(int slot);
    bool uploadThumbTexture(CardThumbnail& t, const std::string& path, const uint8_t* rgba, int width, int height,
                            uint64_t version = 0, bool mips = false);
    void releaseWebTexture(int slot);
    struct WebTexture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        void* stagingPtr = nullptr;
        VkDescriptorSet set = VK_NULL_HANDLE;
        int width = 0;
        int height = 0;
        uint32_t mipLevels = 1;    // full chain: a small browser screen minifies cleanly
        bool initialized = false;  // image has been written once (layout is shader-read)
        // The picture / web upload path never blocks the frame thread for the whole device: each
        // texture owns its upload command buffer and fence, and the previous upload (normally long
        // finished) is the only thing a new upload waits for.
        VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
        VkFence uploadFence = VK_NULL_HANDLE;
        bool uploadPending = false;
    };
    WebTexture webTex_[kMaxVideoSlots];
    // A texture image replaced (size change) or released is kept this many device frames, then
    // destroyed once every view submission has finished; the frame thread never waits on a device idle
    // for it. (Images the GPU may still sample are never destroyed under it.)
    struct RetiredWeb {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;  // the old descriptor set (freed with its view)
    };
    std::vector<RetiredWeb> retiredWeb_;
    // A video slot's NV12 textures / depth maps and the descriptor set that points at them, replaced
    // on a size change: kept until every view submission has finished (reapRetiredWeb), so a slide
    // change never idles the device. A set in use is never rewritten: the slot gets a fresh one, and
    // the old set goes with the textures it pointed at.
    struct RetiredVideo {
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkImage lumaImage = VK_NULL_HANDLE, chromaImage = VK_NULL_HANDLE;
        VkDeviceMemory lumaMemory = VK_NULL_HANDLE, chromaMemory = VK_NULL_HANDLE;
        VkImageView lumaView = VK_NULL_HANDLE, chromaView = VK_NULL_HANDLE;
        VkImage depthImage[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkDeviceMemory depthMemory[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkImageView depthView[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    };
    std::vector<RetiredVideo> retiredVideo_;
    void retireVideoTextures(VideoSlot& v);  // moves the NV12 textures + set out of the slot
    void retireVideoDepth(VideoSlot& v);     // moves the depth maps + set out of the slot
    bool freshVideoDescriptorSet(VideoSlot& v);  // allocates v.descriptorSet when it is null
    void writeVideoTextureDescriptors(VideoSlot& v);  // bindings 0/1 (luma / chroma) into the set
    // A replaced picture-screen layer swapchain's targets (framebuffers + image views over the old
    // swapchain's images): destroyed a frame before the swapchain handle itself goes (XrContext
    // retires handles for RetiredSwapchains<XrSwapchain>::kKeepFrames frames), swept in
    // renderLayersAfter. Counted from 1 so the targets always go first.
    struct RetiredLayerTargets {
        ViewTargets targets;
        int frames = 1;
    };
    std::vector<RetiredLayerTargets> retiredLayerTargets_;
    void retireLayerTargets(ViewTargets& t);
    void sweepRetiredLayerTargets();
    XrContext* xr_ = nullptr;  // set by createLayerResources; retires layer swapchains outside the render callbacks
    // A filmstrip cell's image whose upload was still on the GPU when the cell was released: the image
    // and the staging buffer it is copied from are freed once that upload's fence signals (and no view
    // submission is still drawing it), never by waiting on the frame thread.
    struct RetiredThumb {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
    };
    std::vector<RetiredThumb> retiredThumbs_;
    // 2D to 3D of a still picture: its depth map and the descriptor set that pairs it with the picture.
    struct PictureDepth {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        Depth3DSlotState state;
    };
    PictureDepth pictureDepth_[kMaxVideoSlots];
    VkDescriptorSetLayout picture3dSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout picture3dLayout_ = VK_NULL_HANDLE;
    VkPipeline picture3dPipelineLayer_ = VK_NULL_HANDLE;
    VkPipeline picture3dPipeline_ = VK_NULL_HANDLE;    // eye buffers (no screen layer)
    VkPipeline picture3dPipeline1x_ = VK_NULL_HANDLE;
    bool picture3dTried_ = false;
    bool createPicture3dPipelines();     // on the first use
    void drawPicture3d(int slot, VkPipeline pipeline, const math::Mat4& mvp, int eye, float curvature);
    void retirePictureDepth(int slot);   // the GPU objects go once the GPU is done with them
    bool pictureStereo(int slot) const;  // the screen layer of this picture has a view per eye
    void retireWebImage(int slot);   // moves the image + view out of the slot (the staging stays)
    void reapRetiredWeb();           // destroys retired images once all views are done
    void reapStripUpload(CardThumbnail& t);  // clears a filmstrip cell's upload flag once its fence signals
    void destroyWebUpload(WebTexture& t);  // waits t's own fence, destroys its command buffer + fence
    bool webSlots_[kMaxVideoSlots] = {};
    bool pictureSlots_[kMaxVideoSlots] = {};
    float screenProgress_[kMaxVideoSlots] = {-1.0f, -1.0f, -1.0f};  // (setScreenProgress)  // (also set in webSlots_: they share the texture path)
    PictureDock pictureDock_;
    MusicDock musicDock_;
    MiniPlayer miniPlayer_;
    bool loopPillOn_ = false;           // the video screen's Loop is on (setLoopPill)
    Filmstrip filmstrip_;
    CardThumbnail stripThumbs_[kStripThumbSlots];
    uint64_t stripThumbTick_ = 0;  // counts drawn frames (CardThumbnail::lastUse)
    int stripThumbFind(const std::string& key) const;
    int pickStripThumbSlot(bool ahead);
    int filmstripHoverItem_ = -1;      // the item under the laser (folder index)
    bool filmstripReturnHover_ = false;  // the laser is on the "back to the current one" button
    float filmstripPointerX_ = 0.0f;   // the laser's panel x on the strip
    bool pointerOnFilmstrip_ = false;
    void releaseStripThumb(int slot);
    int webPointerSlot_ = -1;
    float webPointerU_ = 0.0f;
    float webPointerV_ = 0.0f;
    float cardHoverAnim_[musiclib::kCoverSlots]{};
    // Motion: eased 0..1 states advanced once per frame (the layer pass, or
    // the first eye when the UI is drawn in-scene).
    float hubOpenAnim_ = 0.0f;                    // hub / modal scale-in
    float dockOpenAnim_ = 0.0f;                   // dock slide-in from below
    std::vector<float> transportHeat_;            // plugin heat bins over the timeline
    int heatStyle_ = 0;
    std::string pluginGaugeLabel_;
    float pluginGaugeValue_ = -1.0f;
    float pluginGaugeAlpha_ = 0.0f;               // fade 0..1
    std::string dockHintText_;
    float dockHintLeft_ = 0.0f;                   // seconds of dock time still to show it
    float dockHintAlpha_ = 0.0f;                  // fade 0..1
    float dockHoverAnim_[32]{};                   // per transport button
    float railHoverAnim_[16]{};                   // per rail main tab
    // Click feedback (notifyPress): a ring spreading from the press point on
    // the panel and a short dip of the pressed dock button.
    float pressAnim_ = 0.0f;                      // 1 at the press, falls to 0
    float pressPos_[2] = {0.0f, 0.0f};
    int pressDockBtn_ = -1;
    // Closing animation (layer only): the panel the app just closed keeps being
    // drawn from its last visible flags while it scales and fades out.
    struct PanelFlags {
        bool browser = false, music = false, settings = false, downloads = false;
        bool actionMenu = false, keyboard = false, controlBar = false;
        bool hub() const { return browser || music || settings || downloads; }
        bool hubOrDialog() const { return hub() || actionMenu || keyboard; }
    };
    PanelFlags shownFlags_{};   // last frame's
    PanelFlags ghostFlags_{};   // what is closing
    float closeAnim_ = 0.0f;    // 1 -> 0 while it closes
    bool closingHub_ = false;   // hub / dialog (else the dock)
    PanelFlags currentPanelFlags() const;
    void applyPanelFlags(const PanelFlags& f);
    bool hubGhostStarts(const PanelFlags& now) const;  // the hub / dialog went away: its closing animation starts
    std::chrono::steady_clock::time_point animLastT_{};
    VkPipeline thumbPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool thumbPool_ = VK_NULL_HANDLE;
    BrowserViewMode browserViewMode_ = BrowserViewMode::BigCards;
    bool browserBookmarked_ = false;
    bool browserCanCreateFolder_ = false;
    BrowserPickBar browserPick_;
    std::string browserNotice_;
    bool browserNoticeWarn_ = false;
    std::vector<BrowserHint> browserHints_;
    std::string browserMsgTitle_, browserMsgLine_;
    bool browserLoading_ = false;
    std::string browserReadout_;
    bool browserScrollHovered_ = false;
    bool downloadsScrollHovered_ = false, downloadsScrollDragged_ = false, downloadsListPointed_ = false;
    bool downloadsScrollYValid_ = false;
    float downloadsScrollY_ = 0.0f;  // the laser's height on the panel, for a drag of the Downloads scrollbar
    float browserScrollFrac_ = 0.0f;
    bool browserScrollFracValid_ = false;
    bool keyboardRevealHovered_ = false;  // header "New folder" button shown
    KeyboardModalData keyboardModal_{};
    int uiFollowMode_ = 0; // 0 = World Lock (Default, zero drift/tilt), 1 = Smooth Gaze Follow
    float panelCurve_ = 0.0f;
    float uiOpacity_ = 1.0f;
    int panelStyle_ = 1;
    int browserSortMode_ = 0;
    bool browserSortRev_ = false;
    bool listShowFormat_ = true;
    bool listShowRes_ = true;
    bool listShowSize_ = true;
    bool listShowDuration_ = true;

    // Text rendering (FreeType glyph atlas) + file browser overlay.
    std::future<std::pair<FontAtlas, std::string>> fontFuture_, fontBoldFuture_;
    FontAtlas fontAtlas_;
    VkImage fontImage_ = VK_NULL_HANDLE;
    VkDeviceMemory fontMemory_ = VK_NULL_HANDLE;
    VkImageView fontView_ = VK_NULL_HANDLE;
    VkSampler fontSampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout textSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool textPool_ = VK_NULL_HANDLE;
    VkDescriptorSet textSet_ = VK_NULL_HANDLE;
    // Heading weight (Inter SemiBold when bundled); textSetBold_ == textSet_
    // when no bold font could be loaded.
    FontAtlas fontAtlasBold_;
    VkImage fontImageBold_ = VK_NULL_HANDLE;
    VkDeviceMemory fontMemoryBold_ = VK_NULL_HANDLE;
    VkImageView fontViewBold_ = VK_NULL_HANDLE;
    VkDescriptorSet textSetBold_ = VK_NULL_HANDLE;
    VkPipelineLayout textPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline textPipeline_ = VK_NULL_HANDLE;
    // Depth-tested text (button label cards behind a controller are hidden by it); best effort.
    VkPipeline textPipelineDepth_ = VK_NULL_HANDLE;
    VkPipeline textPipelineDepth1x_ = VK_NULL_HANDLE;
    bool textReady_ = false;
    // Per-pass glyph instance buffers (host-visible, persistently mapped): text
    // is appended during renderView and drawn in a few instanced batches.
    // [0], [1] = eyes, [2] = UI layer pass.
    static constexpr int kRenderPasses = 6;   // + [3] = screen / cursor layer copies, [4] = the music panel layer,
                                              //   [5] = a maximized music player's layer
    VkBuffer glyphBuffer_[kRenderPasses] = {};
    VkDeviceMemory glyphMemory_[kRenderPasses] = {};
    void* glyphMapped_[kRenderPasses] = {};

    bool browserVisible_ = false;
    std::string browserTitle_;
    std::string browserStatus_;
    int browserSelected_ = 0;
    int browserHovered_ = -1;  // pointer hover target (independent of scroll)
    int browserFirst_ = 0;     // scroll offset for visible window
    std::vector<BrowserItem> browserItems_;
    int browserSidebarHovered_ = -1;
    int browserPageBtnHovered_ = -1;
    bool musicLibVisible_ = false;
    musiclib::Frame musicLib_;
    int musicLibHovered_ = -1;
    bool hubPanelVisible() const { return currentPanelFlags().hub(); }
    // 0 = Files, 1 = Downloads, 2 = Settings, 3 = Music.
    int hubPage() const { return settingsVisible_ ? 2 : downloadsVisible_ ? 1 : musicLibVisible_ ? 3 : 0; }
    std::vector<std::string> browserCrumbs_;
    int browserCrumbHovered_ = -1;
    struct CrumbHit { float x0, x1; int index; };
    std::vector<CrumbHit> browserCrumbHits_;  // from the last drawn frame
    std::vector<CrumbHit> settingsCrumbHits_;  // index = target section
    std::vector<int> settingsCrumbTargets_;
    int settingsCrumbHovered_ = -1;
    bool hubCloseHovered_ = false;
    int browserQuickFilter_ = 0;  // 0=Local, 1=Videos, 2=Music, 3=SMB, 4=Downloads, 5=Bookmarks, 6=Vault
    int downloadsFilter_ = 0;  // 0=All, 1=Active, 2=Completed
    int downloadsFirst_ = 0;   // first shown job among those the filter lets through
    int downloadsFocus_ = -1;  // button focus: job index (-1 = none), see setDownloadsFocus
    int hubNavZone_ = 0;       // see setHubNavFocus
    int hubNavId_ = -1;
    int activeDownloadCount_ = 0;
    int settingsSection_ = 0;
    float uiTextScale_ = 1.20f;
    float uiDistance_ = 1.9f;
    std::vector<RailShortcut> railShortcuts_ = {{"YouTube", true}, {"Browser", false}};

    // Settings panel overlay
    bool settingsVisible_ = false;
    std::string settingsTitle_;
    std::string settingsStatus_;
    std::vector<SettingsRowVis> settingsRows_;
    settings_layout::Page settingsGroups_;  // the page's rows in groups (empty: cards, a list, the colour picker)
    bool settingsCompact_ = false;
    int settingsDragFrom_ = -1;
    int settingsDragTo_ = -1;
    // List page animation: each line's offset from its slot, the dragged line's height.
    std::vector<float> listAnimY_;
    float listDragY_ = 0.0f;
    float listPointerY_ = 0.0f;
    bool listDragInit_ = false;
    bool listLandPending_ = false;
    int listLandIdx_ = -1;
    std::chrono::steady_clock::time_point listAnimAt_{};
    float listLineY(int r, int layoutN) const;
    // A dialog button's rectangle (buttons share one row), or false for other rows.
    bool dialogButtonRect(int r, int layoutN, float& cx, float& cy, float& hw, float& hh) const;
    // A paragraph row's text line (tight spacing) and the panel around its run, or false for other rows.
    bool paragraphLine(int r, int layoutN, float& y, float& top, float& bottom) const;
    void advanceListAnim(int total, int layoutN);
    int settingsSelected_ = 0;
    mutable int pickerScroll_ = 0;  // SettingPicker: first option shown
    // Status line wrap (settings_picker::fitStatus), kept while text and Text Size stay the same.
    std::string statusFitText_;
    float statusFitScale_ = 0.0f;
    settings_picker::StatusFit statusFit_;
    int settingsHovered_ = -1;
    int settingsSegmentHovered_ = -1;
    int settingsRow_ = -1;
    int settingsPage_ = -1;
    int settingsPages_ = 0;
    int settingsPagerHovered_ = -1;
    std::string settingsHeaderButton_;
    bool settingsHeaderHovered_ = false;
    bool settingsStatusWarn_ = false;
    // Row count the card layout is sized for: paged settings keep the dense
    // layout on a short last page, so cards don't change size when paging.
    int settingsLayoutRows() const {
        const int n = static_cast<int>(settingsRows_.size());
        return (settingsPages_ > 1 && n < 9) ? 9 : n;
    }

    // Tracked controllers + pointer (raycast against UI panels).
    ControllerVis controllers_[2];
    bool pointerActive_ = false;
    int pointerRow_ = -1;
    int pointerHand_ = -1;
    // Whether each hand's laser pointer is on. Only one controller has an active
    // laser pointer at any time. Defaults to right controller active, left off.
    bool laserOn_[2] = {false, true};
    float pointerHit_[3] = {0.0f, 0.0f, 0.0f};
    // Hit in panel-local metres when the pointer is on the UI panel (the
    // cursor is then drawn into the UI layer rather than into the eye buffers).
    bool pointerOnPanel_ = false;
    float pointerPanel_[2] = {0.0f, 0.0f};
    bool controlBarVisible_ = false;
    bool vaultUnlocked_ = false;
    bool pointerSuppressed_ = false;
    int pointerButton_ = -1;
    bool pointerOnTimeline_ = false;
    bool scrubPreviewHidden_ = false;  // setScrubPreviewHidden
    float pointerScrub_ = 0.0f;

    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    // One command buffer + fence per pass (two eyes + the UI layer) so the CPU
    // can record the next pass while the GPU renders the previous one;
    // commandBuffer_ is the one being recorded.
    VkCommandBuffer commandBuffer_ = VK_NULL_HANDLE;
    VkCommandBuffer viewCommandBuffers_[kRenderPasses] = {};
    VkFence viewFences_[kRenderPasses] = {};
    bool viewFenceInFlight_[kRenderPasses] = {};

    // Video texture sampling: descriptor set + sampler shared by both eyes.
    VkDescriptorSetLayout descriptorSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;

    // NV12 video textures (luma R8 full-res + chroma RG8 half-res) and staging.

    // YUV->RGB coefficients + luma range/scale, derived from the frame metadata.


    // All GPU state of one playing video: CPU NV12 upload textures, the zero-copy
    // dma-buf import with its YCbCr conversion + pipelines, and the mipmapped
    // RGBA resolve target the video pipelines sample.
    struct VideoSlot {
        VkDescriptorSet descriptorSet = VK_NULL_HANDLE;  // CPU NV12 path

        // NV12 video textures (luma R8 full-res + chroma RG8 half-res) and staging.
        VkImage lumaImage = VK_NULL_HANDLE;
        VkDeviceMemory lumaMemory = VK_NULL_HANDLE;
        VkImageView lumaView = VK_NULL_HANDLE;
        VkImage chromaImage = VK_NULL_HANDLE;
        VkDeviceMemory chromaMemory = VK_NULL_HANDLE;
        VkImageView chromaView = VK_NULL_HANDLE;
        int videoWidth = 0;
        int videoHeight = 0;
        uint32_t lumaMipLevels = 1;
        uint32_t chromaMipLevels = 1;
        bool videoLayoutInitialized = false;
        bool hasVideo = false;
        float videoAspect = 16.0f / 9.0f;  // as shown: pixels wide / high, times pixelAspect
        float pixelAspect = 1.0f;          // setPixelAspect()

        // YUV->RGB coefficients + luma range/scale, derived from the frame metadata.
        float conversion[4] = {1.402f, -0.344f, -0.714f, 1.772f};
        float range[4] = {16.0f / 255.0f, 255.0f / 219.0f, 1.0f, 0.0f};

        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkDeviceSize stagingSize = 0;
        void* stagingMapped = nullptr;

        // Zero-copy dma-buf video: a YCbCr conversion + immutable sampler baked into
        // its own descriptor set layout and pipelines, rebuilt when the frame format
        // or colour metadata changes. The imported image is single-buffered and
        // retired on the next import.
        VkSamplerYcbcrConversion ycbcrConversion = VK_NULL_HANDLE;
        VkSampler ycbcrSampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout ycbcrSetLayout = VK_NULL_HANDLE;
        VkDescriptorPool ycbcrPool = VK_NULL_HANDLE;
        VkDescriptorSet ycbcrSet = VK_NULL_HANDLE;
        VkPipelineLayout ycbcrQuadLayout = VK_NULL_HANDLE;
        VkPipeline ycbcrQuadPipeline = VK_NULL_HANDLE;
        VkPipeline ycbcrQuadPipelineLayer = VK_NULL_HANDLE;  // UI layer pass variant
        VkPipelineLayout glassLayout = VK_NULL_HANDLE;        // resolve set + GlassPush
        VkPipeline glassPipelineLayer = VK_NULL_HANDLE;       // frosted-glass backdrop
        VkPipeline ycbcrAmbilightPipeline = VK_NULL_HANDLE;
        VkPipeline ycbcrAmbilightPipeline1x = VK_NULL_HANDLE;  // single-sampled eye pass (built on first use)
        bool ycbcrAmbilight1xTried = false;
        VkPipelineLayout ycbcrSphereLayout = VK_NULL_HANDLE;
        VkPipeline ycbcrSpherePipeline = VK_NULL_HANDLE;
        VkFormat ycbcrFormat = VK_FORMAT_UNDEFINED;
        uint32_t ycbcrKeyFourcc = 0;
        int ycbcrKeyColorspace = -1;
        bool ycbcrKeyFullRange = false;
        VkImage drmImage = VK_NULL_HANDLE;
        VkDeviceMemory drmMemory = VK_NULL_HANDLE;
        VkImageView drmView = VK_NULL_HANDLE;
        std::shared_ptr<void> drmKeepAlive;  // decoder frame ref for the live image
        bool usingDmabuf = false;
        float drmUvScaleX = 1.0f;  // visible/coded, applied to UVs to drop padding
        float drmUvScaleY = 1.0f;

        // Minification mip chain: the imported YCbCr frame is resolved into this
        // RGBA image (with mipmaps) each frame, then sampled trilinearly.
        VkRenderPass resolvePass = VK_NULL_HANDLE;
        VkPipelineLayout resolveLayout = VK_NULL_HANDLE;
        VkPipeline resolvePipeline = VK_NULL_HANDLE;
        VkSampler resolveSampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout resolveSetLayout = VK_NULL_HANDLE;
        VkDescriptorPool resolvePool = VK_NULL_HANDLE;
        VkDescriptorSet resolveSet = VK_NULL_HANDLE;
        VkImage resolveImage = VK_NULL_HANDLE;
        VkDeviceMemory resolveMemory = VK_NULL_HANDLE;
        VkImageView resolveView = VK_NULL_HANDLE;        // all mips (sampled)
        VkImageView resolveTargetView = VK_NULL_HANDLE;  // mip 0 (render target)
        VkFramebuffer resolveFbo = VK_NULL_HANDLE;
        // The resolve image holds the current picture (a hardware frame converted into it,
        // or a software HDR frame resolved there): readers bind the resolve set. An SDR
        // software frame clears it again (docs/HDR_TO_SDR.md section 5).
        bool resolveHolds = false;
        int resolveW = 0;
        int resolveH = 0;
        uint32_t resolveMips = 1;
        int importW = 0;   // coded size of the held decoder frame (drmImage), for a re-conversion
        int importH = 0;
        // The resolve runs asynchronously on its own command buffer: the next
        // one waits for this fence (long done by then), the render thread never.
        VkCommandBuffer resolveCmd = VK_NULL_HANDLE;
        VkFence resolveFence = VK_NULL_HANDLE;
        bool resolvePending = false;
        // 180/360 draws straight from the decoder's frame (no resolve): one
        // descriptor set per recent frame, and the frames that rendering in
        // flight may still sample (destroyed a few frames later).
        static constexpr int kDirectRing = 4;
        VkDescriptorSet directSets[kDirectRing] = {};
        int directIdx = 0;
        bool directActive = false;
        bool directMode = false;    // the clip is drawn straight from the decoder (180/360)
        int directW = 0, directH = 0;  // its frame size
        VkPipelineLayout ycbcrSphereDirectLayout = VK_NULL_HANDLE;
        VkPipeline ycbcrSphereDirectPipeline = VK_NULL_HANDLE;

        // HDR to SDR (docs/HDR_TO_SDR.md): the held frame's tags and whether this frame is
        // converted (its tags say PQ / HLG and the setting allows it). The curves and the HDR
        // pipelines below are built on the first converted frame.
        HdrInfo hdr;
        bool hdrConvert = false;
        HdrInfo hdrCurvesKey;      // what the curve texture holds
        float hdrCurvesGain = -1.0f;  // -1: dirty (rebuild on the next converted frame)
        bool hdrCurvesUploaded = false;  // the curve image has held curves once (barrier old layout)
        VkImage hdrCurveImage = VK_NULL_HANDLE;
        VkDeviceMemory hdrCurveMemory = VK_NULL_HANDLE;
        VkImageView hdrCurveView = VK_NULL_HANDLE;
        VkSampler hdrCurveSampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout hdrCurveSetLayout = VK_NULL_HANDLE;
        VkDescriptorPool hdrCurvePool = VK_NULL_HANDLE;
        VkDescriptorSet hdrCurveSet = VK_NULL_HANDLE;
        VkPipelineLayout resolveHdrLayout = VK_NULL_HANDLE;
        VkPipeline resolveHdrPipeline = VK_NULL_HANDLE;
        // The software path's HDR resolve: luma + chroma (the slot's own set) -> the resolve
        // image, converted through the curves (docs/HDR_TO_SDR.md section 5).
        VkPipelineLayout resolveHdrNv12Layout = VK_NULL_HANDLE;
        VkPipeline resolveHdrNv12Pipeline = VK_NULL_HANDLE;
        VkPipelineLayout sphereDirectHdrLayout = VK_NULL_HANDLE;
        VkPipeline sphereDirectHdrPipeline = VK_NULL_HANDLE;
        VkPipeline sphereDirectHdrPipeline1x = VK_NULL_HANDLE;
        // Single-sampled eye pass (renderPass1x_) variants, built when 360/180
        // needs them; ycbcr1xTried: built (or failed) for the current set.
        VkPipeline ycbcrQuadPipeline1x = VK_NULL_HANDLE;
        VkPipeline ycbcrSpherePipeline1x = VK_NULL_HANDLE;
        VkPipeline ycbcrSphereDirectPipeline1x = VK_NULL_HANDLE;
        bool ycbcr1xTried = false;
        struct RetiredFrame {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            std::shared_ptr<void> keepAlive;  // the decoder's buffer
        };
        std::deque<RetiredFrame> retired;

        // 2D-to-3D ping-pong depth textures (512x288 R16_UNORM / R8_UNORM) +
        // async upload command buffer/fence (no frame-thread waits).
        VkImage depthImages[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkDeviceMemory depthMemories[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkImageView depthViews[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        bool depthLayoutInit[2] = {false, false};
        int depthW = 0;
        int depthH = 0;
        VkBuffer depthStagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory depthStagingMemory = VK_NULL_HANDLE;
        VkDeviceSize depthStagingSize = 0;
        void* depthStagingMapped = nullptr;
        VkCommandBuffer depthUploadCmd = VK_NULL_HANDLE;
        VkFence depthUploadFence = VK_NULL_HANDLE;
        bool depthUploadPending = false;
        Depth3DSlotState depthState{};
        std::chrono::steady_clock::time_point depthLastUploadAt{};

        // Async 512x288 RGBA GPU readback from resolveImage for HW-decoded 2D-to-3D.
        VkImage depthGrabImage = VK_NULL_HANDLE;
        VkDeviceMemory depthGrabImageMemory = VK_NULL_HANDLE;
        VkBuffer depthGrabBuffer = VK_NULL_HANDLE;
        VkDeviceMemory depthGrabBufferMemory = VK_NULL_HANDLE;
        bool depthGrabCoherent = false;
        void* depthGrabMapped = nullptr;
        bool depthGrabWanted = false;
        bool depthGrabInFlight = false;
        bool depthGrabReady = false;
        uint64_t depthGrabSerial = 0;
    };
    VkSampler depthSampler_ = VK_NULL_HANDLE;
    VkFormat depthTexFormat_ = VK_FORMAT_R8_UNORM;
    VkImage depthDummyImage_ = VK_NULL_HANDLE;
    VkDeviceMemory depthDummyMemory_ = VK_NULL_HANDLE;
    VkImageView depthDummyView_ = VK_NULL_HANDLE;
    VideoSlot videoSlots_[kMaxVideoSlots];
    ScreenPlacement screenPlacements_[kMaxVideoSlots];
    ScreenPlacement arrangePreview_[kMaxVideoSlots];
    int screenDrawOrder_[kMaxVideoSlots] = {0, 1, 2};  // far to near, shared by both eyes
    float arrangePivot_[3] = {0.0f, 0.0f, 0.0f};
    float arrangeYaw_ = 0.0f;
    float arrangePitch_ = 0.0f;
    int arrangePreset_ = -1;
    bool arrangeSnap_ = true;
    // Swap arrows between neighbouring screens in the arrange preview (panel
    // coords, refreshed while drawing; hit-tested on the next frame).
    struct SwapArrow {
        float x = 0.0f;
        float y = 0.0f;
        bool vertical = false;
        int slotA = 0;
        int slotB = 0;
    };
    SwapArrow arrangeArrows_[4];
    int arrangeArrowCount_ = 0;
    // Preview tile outlines (x0, x1, y0, y1 in panel coords) for hit-testing.
    float arrangeTileRect_[kMaxVideoSlots][4] = {};
    bool arrangeTileValid_[kMaxVideoSlots] = {};
    bool pickerSpatial_ = false;  // screen picker shows the arranged screens
    bool multiScreenActive_ = false;
    int selectedScreen_ = 0;
    int pointerScreen_ = -1;
    bool screenControlsVisible_ = false;
    bool audioFollow_ = false;
    double perfGpuWaitMs_ = 0.0;
    double perfViewMs_ = 0.0;
    int screenControlsNumber_ = 1;
    bool screenControlsMuted_ = false;
    bool screensUnlocked_ = false;  // screens can be grabbed with the laser
    bool screenNumbersOn_ = false;  // a number on each screen (multi-screen)
    // Last drawn flat-screen geometry per slot (for laser hit-testing): centre,
    // yaw/pitch and half-size in metres; valid only while the slot is drawn.
    struct ScreenHitInfo {
        bool valid = false;
        float center[3] = {0.0f, 0.0f, 0.0f};
        float yaw = 0.0f;
        float pitch = 0.0f;
        float roll = 0.0f;
        float halfW = 0.0f;   // half the (arc) width
        float halfH = 0.0f;
        float bendR = 0.0f;   // curved screens: radius of the arc (0 = flat)
    };
    ScreenHitInfo screenHit_[kMaxVideoSlots];

    uint64_t ycbcrRebuildCount_ = 0;

    VkCommandBuffer uploadCmd_ = VK_NULL_HANDLE;
    VkFence uploadFence_ = VK_NULL_HANDLE;

    std::vector<ViewTargets> viewTargets_;
    // This frame's eye render size (adaptive resolution: the sub-rect of the
    // eye images from their top-left; XrContext submits the same rect).
    int32_t eyeRenderW_ = 0;
    int32_t eyeRenderH_ = 0;

    // Shared multisampled color target, resolved into each eye's swapchain image.
    VkImage msaaImage_ = VK_NULL_HANDLE;
    VkDeviceMemory msaaMemory_ = VK_NULL_HANDLE;
    VkImageView msaaView_ = VK_NULL_HANDLE;

    // Shared depth buffer, reused across eyes (they render sequentially). Gives
    // the 3D controller models correct self-occlusion instead of showing through.
    VkImage depthImage_ = VK_NULL_HANDLE;
    VkDeviceMemory depthMemory_ = VK_NULL_HANDLE;
    VkImageView depthView_ = VK_NULL_HANDLE;
    VkFormat depthFormat_ = VK_FORMAT_D32_SFLOAT;

    // Single-sampled eye pass (360/180): render pass, its 1x depth target
    // (sized like depthImage_) and the 1x pipeline variants. All null when
    // the device has no MSAA (renderPass_ is single-sampled already).
    VkRenderPass renderPass1x_ = VK_NULL_HANDLE;
    VkImage depth1xImage_ = VK_NULL_HANDLE;
    VkDeviceMemory depth1xMemory_ = VK_NULL_HANDLE;
    VkImageView depth1xView_ = VK_NULL_HANDLE;
    VkPipeline pipeline1x_ = VK_NULL_HANDLE;
    VkPipeline spherePipeline1x_ = VK_NULL_HANDLE;
    VkPipeline uiPipeline1x_ = VK_NULL_HANDLE;
    VkPipeline uiPipelineDepth1x_ = VK_NULL_HANDLE;
    VkPipeline textPipeline1x_ = VK_NULL_HANDLE;
    VkPipeline thumbPipeline1x_ = VK_NULL_HANDLE;
    VkPipeline modelPipeline1x_ = VK_NULL_HANDLE;
    bool singleSampleEyeOff_ = false;   // PIXELVR_SPHERE_MSAA=1: keep MSAA in 360/180
    bool flatSingleSample_ = true;      // no MSAA in flat mode either (PIXELVR_FLAT_MSAA=1: MSAA)
    bool resolveHalf_ = true;           // video converted at the screen's size (PIXELVR_RESOLVE_HALF=0: full)
    bool softHighlights_ = false;       // Soften Highlights (see setSoftHighlights)
    // HDR to SDR (docs/HDR_TO_SDR.md section 8): "Fix HDR Colors" and the brightness gain
    // (0.75 / 1 / 1.5). The setting itself is wired in step 6; frames convert when their tags
    // say PQ / HLG and hdrEnabled_ is on.
    bool hdrEnabled_ = true;
    float hdrGain_ = 1.0f;
    bool renderModeForced_ = false;     // one of those env vars is set: the bench `render` command is ignored
    bool eyeSingleSample_ = false;      // the eye pass being recorded is single-sampled
    bool singleSampleLogged_ = false;
    bool lastEyeSingle_ = false;        // logged on change

    // Visibility mask: per view, the hidden-area triangles (z = -1 plane of
    // the view, i.e. tangents) in one host-visible buffer (vertices, then
    // 32-bit indices), drawn at depth 0 (near) first in every eye pass so the
    // depth test (VK_COMPARE_OP_LESS) of the video / sphere / glow pipelines
    // and the models rejects those pixels early. Colour there is written black.
    VkPipelineLayout maskLayout_ = VK_NULL_HANDLE;
    VkPipeline maskPipeline_ = VK_NULL_HANDLE;    // renderPass_
    VkPipeline maskPipeline1x_ = VK_NULL_HANDLE;  // renderPass1x_
    struct MaskMesh {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize indexOffset = 0;
        uint32_t indexCount = 0;
    };
    MaskMesh maskMeshes_[2];
    uint32_t maskGeneration_ = 0;       // XrContext::visibilityMaskGeneration() uploaded
    bool maskOff_ = false;              // PIXELVR_VISMASK=0

    // GPU timestamps: kTsFrames frames in flight, each with kTsPairs begin /
    // end pairs (see the pair ids in vulkan_renderer.cpp); a frame's slot is
    // read (no wait) just before it is reused, kTsFrames frames later.
    static constexpr int kTsFrames = 4;
    static constexpr int kTsPairs = 13;
    VkQueryPool tsPool_ = VK_NULL_HANDLE;
    double tsPeriodNs_ = 1.0;
    uint64_t tsMask_ = ~0ull;
    int tsFrame_ = 0;
    bool tsWritten_[kTsFrames][kTsPairs] = {};
    int tsVideoUsed_[kTsFrames] = {};
    GpuTimes tsAccum_;                  // PERF window (takeGpuTimes); pass counts too
    GpuTimes tsRecentAccum_;            // overlay window
    GpuTimes tsRecent_;

    float clearColor_[4] = {0.02f, 0.02f, 0.05f, 1.0f};
    // Looking around (setLookAround).
    static constexpr float kLookHintTextH = 0.045f, kLookHintDist = 1.3f;  // metres
    static constexpr int kLookHintMs = 4000;
    float look_ = 0.0f, lookScene_ = 1.0f;
    std::string lookHint_;
    std::chrono::steady_clock::time_point lookHintFrom_{}, lookHintUntil_{};
    bool lookHintPlaced_ = false;
    math::Mat4 lookHintModel_{};
    VkPipeline lookVeilPipeline_ = VK_NULL_HANDLE, lookUnderPipeline_ = VK_NULL_HANDLE;
    VkPipeline lookVeilPipeline1x_ = VK_NULL_HANDLE, lookUnderPipeline1x_ = VK_NULL_HANDLE;
    bool lookDrawn() const;
    float lookHintAlpha() const;
    void placeLookHint(const XrView* views, uint32_t viewCount);
    bool dmabufCapable_ = false;
    bool queueFamilyForeign_ = false;
    PFN_vkGetMemoryFdPropertiesKHR getMemoryFdProperties_ = nullptr;

    // Zero-copy dma-buf video: a YCbCr conversion + immutable sampler baked into
    // its own descriptor set layout and pipelines, rebuilt when the frame format
    // or colour metadata changes. The imported image is single-buffered and
    // retired on the next import (renderView has waited on its fence by then).

    // Minification mip chain: the imported YCbCr frame is resolved into this RGBA
    // image (with mipmaps) each frame, then sampled trilinearly by the video
    // pipelines so 4K content doesn't shimmer when shown on a small screen.

    // Lit, textured 3D controller render models. The glTF geometry is loaded
    // separately for left (0) and right (1) hands into handModels_[2].
    // Drawn with the depth buffer so near parts occlude far ones.
    VkPipelineLayout modelLayout_ = VK_NULL_HANDLE;
    VkPipeline modelPipeline_ = VK_NULL_HANDLE;

    // Procedural capsule fallback buffers (used before glTF is fetched)
    VkBuffer capsuleVertexBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory capsuleVertexMemory_ = VK_NULL_HANDLE;
    VkBuffer capsuleIndexBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory capsuleIndexMemory_ = VK_NULL_HANDLE;
    uint32_t capsuleIndexCount_ = 0;

    struct ModelTexture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    struct ModelSubmesh {
        uint32_t firstIndex = 0;
        uint32_t indexCount = 0;
        VkDescriptorSet set = VK_NULL_HANDLE;  // base-color texture descriptor
        float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        std::string nodeName;  // matched to an animated render-model node state
    };
    struct HandModel {
        VkBuffer vertexBuffer = VK_NULL_HANDLE;
        VkDeviceMemory vertexMemory = VK_NULL_HANDLE;
        VkBuffer indexBuffer = VK_NULL_HANDLE;
        VkDeviceMemory indexMemory = VK_NULL_HANDLE;
        uint32_t indexCount = 0;
        VkIndexType indexType = VK_INDEX_TYPE_UINT32;
        std::vector<ModelTexture> textures;
        std::vector<ModelSubmesh> submeshes;
        std::vector<NodeStateVis> nodeStates;
        // Model-space bounding box of all its vertices (models-layer bounds).
        math::Vec3 boundsLo{0.0f, 0.0f, 0.0f};
        math::Vec3 boundsHi{0.0f, 0.0f, 0.0f};
        bool boundsValid = false;
        bool ready = false;
    };
    HandModel handModels_[2];  // 0 = left, 1 = right

    VkDescriptorSetLayout modelSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool modelDescPool_ = VK_NULL_HANDLE;
    VkSampler modelSampler_ = VK_NULL_HANDLE;
    ModelTexture modelWhite_;  // 1x1 white fallback for untextured submeshes

    void destroyHandModel(HandModel& hm);
    bool uploadHandMesh(int hand, const GltfMesh& mesh, bool mirrored = false);
    bool createModelTexture(const uint8_t* rgba, int width, int height,
                            ModelTexture& out);
};

} // namespace pixelvr
