#pragma once

#include "media/cover_art.hpp"
#include "media/hdr_tone.hpp"
#include "media/lyrics.hpp"
#include "media/stereo_detect.hpp"
#include "util/chapter.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#ifdef PIXELVR_HAVE_MEDIA
extern "C" {
#include <libavcodec/codec_id.h>
}
struct AVCodec;
#endif

namespace pixelvr {

class RemoteFile;
// Opens a file on a network share (smb://, sftp://, dav(s)://) for reading: its own connection, as
// playback uses. Null on failure (`err` says why). `smallReads`: see remoteOpen (thumbnails);
// beside a playing network stream an SMB server then gets only 1.5 s to answer, unless the user waits for the file.
std::unique_ptr<RemoteFile> openRemoteMedia(const std::string& path, std::string& err, bool smallReads = false,
                                            std::function<bool()> cancelled = {}, bool userWaits = false);
class EditFs;
// A file system for writing on an SMB share (app/picture_orientation_writer.cpp): its own libsmbclient
// context, the SMB lock taken per call. Null without SMB support, or when the share's login is missing /
// refused. `interrupted` is asked between pieces of work.
std::unique_ptr<EditFs> makeSmbEditFs(const std::string& uri, std::function<bool()> interrupted);
struct RemoteEntry;
// Lists a network folder (smb:// on its own connection, as above; sftp:// dav(s):// through remoteList),
// with sizes and dates, under the same login rules. False on failure (`err` says why). For background
// work: a short SMB timeout, and `cancelled` (optional) is asked before it starts and between entries;
// then it ends with err == kRemoteListCancelled.
// Hidden entries are marked (RemoteEntry::hidden: SMB by the server's hidden attribute, else a leading dot), not left out.
inline constexpr const char* kRemoteListCancelled = "cancelled";
bool listRemoteFolder(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
                      const std::function<bool()>& cancelled = {});
// Many folders one after the other (Play Folder looking into the subfolders of a share): the same as
// listRemoteFolder, but the SMB connection is made once and kept until this object goes, instead of
// one connect (and login) per folder. One thread at a time (it is a worker's object); sftp / dav(s)
// folders go through remoteList as before.
class RemoteFolderLister {
public:
    RemoteFolderLister();
    ~RemoteFolderLister();
    RemoteFolderLister(const RemoteFolderLister&) = delete;
    RemoteFolderLister& operator=(const RemoteFolderLister&) = delete;
    bool list(const std::string& uri, std::vector<RemoteEntry>& out, std::string& err,
              const std::function<bool()>& cancelled = {});
    int listings() const;  // folders asked for so far (tests)
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#ifdef PIXELVR_HAVE_MEDIA
// The software decoder for `id`: never a hardware wrapper (v4l2m2m and the like), and dav1d for AV1
// (FFmpeg's own "av1" decoder only drives hardware accelerators). Independent of the order FFmpeg
// registers its decoders in, which the bundled av1_v4l2m2m could change. Null when there is none.
// Scrub preview, letterbox detection and thumbnails use it so they never take a hardware session.
const AVCodec* softwareDecoderFor(AVCodecID id);
// The decoder has the dmabuf patch's drm_prime option (zero-copy dma-buf output, the bundled FFmpeg).
bool decoderHasDrmPrime(const AVCodec* dec);
#endif

// A decoded video frame in NV12 (8-bit luma plane + interleaved CbCr). YUV->RGB
// conversion happens on the GPU. `serial` increases monotonically so consumers
// can detect new frames without copying.
struct VideoFrame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> y;   // luma plane, width * height
    std::vector<uint8_t> uv;  // interleaved CbCr, width * (height / 2)
    int colorspace = 1;       // AVColorSpace (1 = BT.709)
    bool fullRange = false;   // JPEG/full-range luma
    HdrInfo hdr;              // HDR tags (docs/HDR_TO_SDR.md); default none: never converted
    double pts = 0.0;         // presentation time in seconds
    uint64_t serial = 0;      // 0 = no frame yet
    int64_t ptsTicks = std::numeric_limits<int64_t>::min();  // native video-stream timestamp, when known
};

// A decoded frame delivered as a zero-copy DMA-BUF handle (the V4L2 decoder's
// AV_PIX_FMT_DRM_PRIME output). The consumer takes ownership of `fd` and must
// import it into Vulkan or close it. Handles NV12 (8-bit) and P010 (10-bit).
struct DrmVideoFrame {
    int width = 0;              // coded/padded buffer dimensions
    int height = 0;
    int fd = -1;               // dma-buf file descriptor (owned by the consumer)
    uint32_t fourcc = 0;       // DRM fourcc ('NV12', 'P010')
    uint64_t modifier = 0;     // DRM format modifier
    int64_t size = 0;          // buffer size in bytes
    int offset[2] = {0, 0};    // per-plane byte offset (luma, chroma)
    int pitch[2] = {0, 0};     // per-plane row pitch
    int crop[4] = {0, 0, 0, 0};  // left, top, right, bottom padding
    int colorspace = 1;
    bool fullRange = false;
    HdrInfo hdr;             // HDR tags (docs/HDR_TO_SDR.md); default none: never converted
    double pts = 0.0;
    uint64_t serial = 0;
    int64_t ptsTicks = std::numeric_limits<int64_t>::min();
    bool ownMemory = false;    // our copy (DmabufCopier), not one of the decoder's capture buffers
    // Holds a reference to the decoder's AVFrame so the V4L2 capture buffer is
    // not re-queued (overwritten) while the GPU still samples this dma-buf.
    std::shared_ptr<void> keepAlive;
};

// Gapless music (docs/MUSIC_PLAYER.md, stage 4): how MediaEngine::prepareNext opens the next track.
struct NextTrackOptions {
    double maxDurationSec = 0.0;  // > 0: a track this long (or of unknown length) is Declined
    // Runs on the engine's worker thread (PlaybackMemory::fingerprintOf), never on the caller's.
    std::function<std::string(const std::string&)> fingerprint;
};

// Opens a media file and decodes its video stream on a background thread,
// publishing the most recent frame for the renderer to sample.
//
// Phase 2 baseline: software decode (libavcodec) + swscale to RGBA, paced to the
// stream's presentation timestamps. Hardware decode (Vulkan Video / V4L2) is
// layered in behind this same interface during the Phase 1 decode spike.
class MediaEngine {
public:
    MediaEngine();
    ~MediaEngine();

    MediaEngine(const MediaEngine&) = delete;
    MediaEngine& operator=(const MediaEngine&) = delete;

    bool open(const std::string& path, bool startPaused = false);
    // Why the last open() failed, for the user (e.g. "no decoder for av1"); also why playback stopped
    // (decoderFailed) or ended early (eof() with this set: "the file ends early ..."). Empty otherwise.
    std::string lastError() const;
    // The video decoder gave up while playing: a hardware session the firmware would not start (or
    // that stopped), after one retry with fewer buffers and, at sizes software keeps up with, software.
    // Nothing is read or shown meanwhile (no CPU, no log flood); lastError() says why, and
    // hardwareBlockedBy() who else holds the decoder. A seek retries it, at most every few seconds.
    bool decoderFailed() const;
    // Counts decoder changes while playing (a stopped hardware session retried, replaced by software,
    // given up or retried after a seek): when it changes, codecName(), hardwareBlockedBy() and
    // decoderFailed() are worth reading again.
    uint32_t decoderChanges() const;
    // Routes FFmpeg's own messages through the log (filtered, repeats counted, at most 50 lines a
    // second). Done by the first MediaEngine; call it earlier when FFmpeg is used before that.
    static void installFfmpegLog();
    // Clear or trigger an open() abort flag so a background open() can be cancelled.
    void resetAbort();
    void abortOpen();
    // Drops a running open() (begun with resetAbort()) as long as it has not reached the hardware decoder, else false
    // and it goes on: see decoder_policy::OpenClaim. Then as after abortOpen().
    bool withdrawOpen();
    void close();

    int width() const;
    int height() const;
    // Width of one pixel relative to its height (the file's sample aspect ratio; 1 = square).
    // The picture is shown width() * pixelAspect() wide: 1920x720 with 2:3 pixels is 16:9.
    float pixelAspect() const;
    double duration() const;  // seconds; 0 if unknown
    double frameRate() const;  // source frames per second; 0 if unknown (FS3D: per eye)
    // The video stream's first timestamp in seconds (MPEG-TS / camera .MTS often start ~1.4 s in);
    // Frame numbers count from here: the first picture's place in position()'s time (a few hundredths of a
    // second in many files). 0 if unknown or audio only.
    double videoStartTime() const;
    // Where the file's own clock stands at its first picture (0 for ordinary files). Every time here counts from
    // that picture; only positions saved before version 1.31 are on the file's clock.
    double ownClockStart() const;
    // Frame-sequential 3D: -1 = detect (default), 0 = never, 1 = always (needs >= 40 fps); applies at
    // the next open(). frameSequential(): the open file is paired into SBS frames.
    void setFrameSequentialMode(int mode);
    // A video of at most this many pixels (width x height) is decoded in software, never on the hardware
    // decoder; 0 (default): the usual choice. Applies at the next open(). The picture slideshow's clips
    // use it: stepping through clips opens and closes a decoder session every few seconds, and doing
    // that on the Iris V4L2 decoder has crashed the headset's kernel (a bad page map in the munmap of a
    // capture buffer, which froze the whole system), while a short webm decodes easily in software.
    void setSoftwareDecodeUpTo(long long pixels);
    bool frameSequential() const;
    std::string codecName() const;   // decoder name + (hw)/(sw)
    // Non-empty when the hardware decoder was refused while another process
    // held it ("steamwebhelper (3079)"): playback is in software because of it
    // (or, with decoderFailed(), there is no picture because of it).
    std::string hardwareBlockedBy() const;
    // Who else has the hardware decoder open. steamHelper: a child process of Steam's web helper
    // (its GPU process decodes the videos in Steam's menus), ours to end and restarted by Steam.
    struct DecoderHolder {
        int pid = 0;
        std::string comm;
        bool steamHelper = false;
    };
    static std::vector<DecoderHolder> decoderHolderList();
    // Ends the Steam web helper processes holding the decoder (SIGTERM, SIGKILL after 1 s) and
    // waits up to timeoutMs until none of them has it open. Only on the user's request; blocks:
    // never call it on the render thread. True when no Steam helper holds the decoder any more.
    static bool freeDecoderFromSteam(int timeoutMs = 3000);
    uint64_t decodedFrames() const;  // total frames decoded since open
    uint64_t lateFrames() const;     // decoded but skipped: too late to show
    uint64_t clockWaits() const;     // times the clock waited for lagging video

    // Copies the newest decoded frame into `out` when it is newer than
    // out.serial. Returns true if `out` was updated. Thread-safe; call every
    // render frame with the same VideoFrame instance.
    bool latestFrame(VideoFrame& out);
    // Let a new renderer slot upload the current audio cover again.
    void requestAudioCard();

    // True when presentation takes the zero-copy DMA-BUF path. A paused software
    // step uses latestFrame() while the hardware playback session stays open.
    bool drmActive() const;

    // Moves the newest DMA-BUF frame into `out` (transferring `fd` ownership)
    // when newer than out.serial. Returns true if updated. The caller must
    // import or close out.fd.
    bool latestDrmFrame(DrmVideoFrame& out);

    bool eof() const;

    // Playback control. Pausing holds the last decoded frame and stops audio.
    void setPaused(bool paused);
    void togglePause();
    bool paused() const;

    // Paused, seekable video only. Accept one step at a time and complete it when
    // the consumer takes the requested frame. An FS3D pair counts as one frame. While one runs, a second in the
    // same direction is refused; one in the other direction replaces it (from the picture still shown).
    // (Where it is decoded: see stepUsesHardware below.)
    bool stepForward();
    bool stepBackward();
    enum class FrameStepStatus { Idle, Busy, Stepped, Failed, ResumeFailed };
    struct FrameStepState {
        bool available = false;
        FrameStepStatus status = FrameStepStatus::Idle;
        double position = 0.0;
        int direction = 0;
        // A held button should wait this long from step to step: 100 ms, more while the pictures that are left
        // have to last until the next ones are decoded (step_stock::holdIntervalMs).
        double holdIntervalMs = 100.0;
    };
    FrameStepState frameStepState() const;
    // Where the steps are decoded (decoder_policy::stepHwRefusal, chosen at a pause's first step): on the
    // screen's own hardware session when it has one ("step mode": forward by feeding on, backward by
    // feeding the GOP again from its keyframe; nothing opened, closed, flushed or drained), otherwise on the
    // software step decoder (backward) and the playback decoder (forward). Both keep the pictures around the
    // shown one (step_stock.hpp: a memory budget) and decode the next stretch before they run out; all of it
    // goes with the pause. Any trouble on the session hands the step
    // to the software decoder and keeps the file off hardware steps for the run. Step mode ends with Play,
    // a seek, a scrub or close. Play goes on with the same session from the stepped picture when the
    // session stands there (decoder_policy::stepResumeRefusal): no seek, no new session, the first new
    // picture is the next one. Otherwise it seeks to the stepped picture, as after software steps.
    bool stepUsesHardware() const;  // the current pause steps on the hardware session
    // Tests (tools/frame_step_test): 0 = choose (default), 1 = hardware only (a step the session cannot
    // make fails instead of going to software), 2 = software only (as before 2026-12-21). From the next pause.
    void setStepPathMode(int mode);
    // Tests: the next hardware step that jumps to a keyframe hands the step over right after reading it
    // (as an open-GOP keyframe does), so tools/frame_step_test can check Play after a handover.
    void forceStepHandOverForTest(bool on);
    // Hardware steps since open(), for the test tool and the log.
    struct StepStats {
        bool hardware = false;  // the current (or last) pause stepped on the hardware session
        int steps = 0;          // hardware steps answered
        int windowHits = 0;     // answered from the window, no decoding
        int scans = 0;          // jumps back to a keyframe that a step waited for
        int refills = 0;        // jumps made ahead of the steps
        int stock = 0;          // pictures held after the last step, the most so far, and the most memory of our own
        int stockPeak = 0;
        int64_t stockPeakBytes = 0;
        int fed = 0;            // packets fed to the session by the steps
        int stale = 0;          // pictures from before a jump, dropped
        int pushes = 0;         // keyframe copies sent at the file's end
        int edges = 0;          // no picture there (first / last): "can't step"
        int handedOver = 0;     // steps handed to the software decoder
        double maxScanMs = 0.0; // the slowest step that decoded, as waited for
        int playsInPlace = 0;   // Play after hardware steps that went on with the same session
        int playsBySeek = 0;    // ... and that had to seek to the shown picture (a new session)
        std::string playWhy;    // why the last one had to
        std::string why;        // why the last pause did not step on the session (empty: it did)
        struct Software {       // this pause's software step decoder
            int hits = 0, scans = 0, refills = 0, stock = 0, stockPeak = 0;
            int64_t stockPeakBytes = 0;
        } software;
    };
    StepStats stepStats() const;
    // Multi-screen pacing: what is left of the hardware decode budget (pixels per second) while other
    // screens play; 0 = no other screen decodes (no pacing). The app sets it before each step.
    void setStepDecodeBudget(double pxPerSec);
    // Hardware decoder sessions this engine opened (open and every reopen), for tests.
    uint32_t decoderOpenCount() const;

    // Live scrub (docs/FRAME_STEP.md): real pictures on the screen while the timeline is dragged or
    // the stick scrubs. Seekable video only (not audio-only, not live / HLS / DASH). beginScrub()
    // holds playback (the sound stops) and remembers whether it was playing; paused() keeps reporting
    // the state from before. scrubPreview() asks for the first picture of the keyframe at or before
    // `seconds`, decoded on the separate software step decoder: the playback decoder (hardware or
    // not) is neither flushed nor reopened. One at a time: false while one runs (scrubPreviewBusy()),
    // while a seek is pending or outside a scrub. endScrub() seeks exactly to `seconds` (negative:
    // back to where the scrub began) and plays on if it was playing before beginScrub().
    //
    // Where the previews are decoded is chosen per gesture (decoder_policy::scrubHwRefusal): on the
    // screen's own hardware session when it has one (keyframes only, no flush, no reopen: the session
    // idles while the scrub holds playback, and the release seek reopens it as before), otherwise on
    // the software step decoder. Any trouble on the hardware session (an error, POLLERR, a keyframe
    // that does not come out) hands the rest of the gesture, and the file's later gestures in this run,
    // to the software decoder. `rest`: the position has stopped moving; the software decoder may
    // then decode on from the keyframe towards it (a moving request shows the keyframe only).
    bool beginScrub();
    bool scrubbing() const;
    bool scrubPreview(double seconds, bool rest = false);
    bool scrubPreviewBusy() const;
    bool scrubPreviewFailed() const;  // the last preview found no picture (the same keyframe is no failure)
    void endScrub(double seconds);
    // This gesture's previews come from the hardware session (false: the software decoder, or no scrub).
    bool scrubUsesHardware() const;
    // Tests (tools/frame_step_test): 0 = choose (default), 1 = hardware only (no software fallback: a
    // preview the session cannot make fails), 2 = software only. Applies from the next beginScrub().
    void setScrubPathMode(int mode);
    // The current (or last) gesture's previews, for the test tool and the log.
    struct ScrubStats {
        bool hardware = false;
        int previews = 0;       // pictures delivered
        int same = 0;           // nothing new (the same keyframe)
        int failed = 0;
        int stale = 0;          // hardware: pictures from before the request, dropped
        int pushes = 0;         // hardware: keyframes sent again to push the picture out
        int handedOver = 0;     // hardware: previews handed to the software decoder
        double sumMs = 0.0;     // request to picture, summed over `previews`
        double maxMs = 0.0;
        std::string why;        // why the software decoder serves this gesture (empty: hardware)
    };
    ScrubStats scrubStats() const;
    // Mute keeps decoding and the audio clock running but outputs silence
    // (multi-screen: only one screen is usually audible).
    void setMuted(bool muted);
    bool muted() const;
    // This screen's own volume (0..1), applied on top of the system volume.
    void setVolume(float volume);

    // Audio files (no video stream): the screen shows a still cover card.
    bool audioOnly() const;
    // 3D / VR layout from the container's metadata (unknown = -1).
    FormatHint formatHint() const;
    // Dolby Vision without a compatible base layer (profile 5 / 10): the picture is not converted
    // and its colours are wrong; the app says so once (docs/HDR_TO_SDR.md section 7).
    bool dolbyVisionNoBaseLayer() const;
    // The stream's HDR tags at open (docs/HDR_TO_SDR.md section 6; the SEI scan may have corrected
    // the transfer). The frames carry their own (hdrFrameTags); this is for the file as a whole.
    HdrInfo hdrTags() const;
    // The file's chapters (MKV / MP4), sorted by start; empty when it has none.
    const ChapterList& chapters() const;
    const AudioTags& audioTags() const;  // title / artist / album (audio files)
    // The "now playing" format line of the open audio stream ("FLAC · 24-bit / 96 kHz ·
    // Stereo", "MP3 · 320 kbps · Stereo"); empty when unknown (MU1 stage 6).
    std::string audioFormatLine() const;
    // Lyrics of the open audio track (embedded tags, a sidecar .lrc, or a share
    // lookup that finished late). Frame thread: when they changed since `seen`
    // was last updated, copies them into `out`, updates `seen`, and returns true.
    // Empty when the track has none (MU1 stage 6).
    bool takeLyrics(uint64_t& seen, LyricsData& out);
    // The open audio track's cover as RGBA (its own shape, the longer side at most kCoverPictureMax px; the
    // same picture the "now playing" card is composed from: embedded art or the folder's cover file). Frame
    // thread: when it changed since `seen`, copies it into `rgba` / `width` / `height` (empty: no cover),
    // updates `seen` and returns true (R5: the music views draw the cover as their own image).
    static constexpr int kCoverPictureMax = 640;
    bool takeCoverPicture(uint64_t& seen, std::vector<uint8_t>& rgba, int& width, int& height);

    // Seeking (thread-safe; applied on the decode thread). Seeks are frame
    // accurate: the decoder runs from the keyframe before the target and drops
    // the video and audio before it, so playback resumes at the target itself.
    void seek(double seconds);        // absolute, clamped to [0, duration]
    void seekRelative(double delta);  // relative to position() (a pending target counts)
    // Current playback time in seconds, from the file's first picture on, also when the file's own clock
    // starts elsewhere (a TV recording). From seek() until the first frame at the
    // target is shown this is the target, so it never flicks back meanwhile.
    double position() const;
    // A seek has not shown its first frame at the target yet (the picture is still the old one).
    bool seekPending() const;
    // Synced lyrics (lyrics plan 2026-12-21): the time heard now. Audio files while they play: continuous
    // between audio chunks (no per-chunk stairs) and less the measured output latency the clock does not
    // cover (Bluetooth: ~0.15-0.3 s); else position() (less that latency for audio files). Video A/V sync
    // does not use it.
    double heardPosition() const;
    // The measured output latency the audio clock does not cover, seconds (0: unknown / not measured).
    double audioOutputSkew() const;
    // A gapless change is heard but not taken yet (takeTrackChange): position() is in the next track's time.
    bool trackChangeAudible() const;

    // Seek/close release handshake: before flushing, the decode thread asks the
    // renderer to free held dma-buf frames so the V4L2 decoder can reclaim its
    // capture buffers. The render loop polls needsFrameRelease() and calls
    // confirmFrameRelease() once it has released them.
    bool needsFrameRelease() const;
    void confirmFrameRelease();

    // --- Track selection (multiple audio/video streams + language) --------
    struct StreamInfo {
        int index = -1;        // stream index within the container
        std::string label;     // human-readable (codec + channels/size + lang)
        std::string language;  // ISO-639 code from metadata, or empty
        bool usable = true;    // subtitles: false when FFmpeg has no decoder for the track's format
        // Subtitles: what the track is for (from the file's flags, else its title).
        enum : int { kForced = 1, kHearingImpaired = 2, kCommentary = 4, kFromFile = 8, kFromServer = 16 };
        int flags = 0;
        std::string title;     // the track's own name in the file, or the sidecar's file name
        int entries = -1;      // subtitles: how many lines the track has, when the file says so
    };
    std::vector<StreamInfo> videoStreams() const;
    std::vector<StreamInfo> audioStreams() const;
    // Subtitles: the file's own tracks (index = container stream; text and picture formats) and subtitle
    // files next to a local file (.srt .ass .ssa .vtt .sup .idx; index >= kExternalSubtitleBase).
    static constexpr int kExternalSubtitleBase = 10000;
    std::vector<StreamInfo> subtitleStreams() const;
    // A subtitle file found somewhere else after open() (a network share, the vault, a media server) and
    // already read whole: `fileName`'s extension says how to read it (.srt .ass .ssa .vtt .sup; its name
    // is never logged). `info` gives label, language, flags and title. Returns the track's index in
    // subtitleStreams() (>= kExternalSubtitleBase), or -1 (a format that cannot be read from memory, or
    // the list is full). Call it from the thread that reads the track list, after open() has returned.
    int addSubtitleData(const StreamInfo& info, const std::string& fileName, std::shared_ptr<const std::string> data);
    // -1 = off. Takes effect at once; what is on at that moment is fetched from the file in the background.
    void setSubtitleStream(int index);
    int subtitleStream() const;
    // The lines to show at `seconds` ('\n' between lines; empty: nothing right now). False: subtitles off.
    // A text track that libass draws comes as a picture instead (subtitlePictureAt) and gives no lines
    // here, unless evenIfDrawn asks for the plain text all the same.
    bool subtitleAt(double seconds, std::string& out, bool evenIfDrawn = false) const;
    // Picture subtitles (Blu-ray PGS, DVD, DVB): the picture to show at `seconds`, else null. Its place is
    // given on the track's own canvas (1920x1080 for a Blu-ray, whatever the video was cropped to).
    struct SubtitlePicture {
        uint64_t id = 0;               // changes with the picture
        int canvasW = 0, canvasH = 0;
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> rgba;     // w * h * 4, straight alpha
    };
    // Text tracks (with libass built in) come the same way: drawn on a canvas of the shape given to
    // setSubtitleFrame, by a worker thread, so the answer can be one display frame behind.
    // wait: until the picture for this very moment is drawn (headless checks).
    std::shared_ptr<const SubtitlePicture> subtitlePictureAt(double seconds, bool wait = false) const;
    // The visible picture's shape in pixels (black bars that are cut off left out): text subtitles are
    // laid out inside it. 1920 x 1080 until told otherwise.
    void setSubtitleFrame(int width, int height);
    int currentVideoStream() const;  // container index in use, or -1
    int currentAudioStream() const;  // container index in use, or -1
    // Applied on the next open(): force a container stream index (-1 = auto), or
    // auto-pick the audio track whose metadata language matches.
    void setPreferredVideoStream(int containerIndex);
    void setPreferredAudioStream(int containerIndex);
    void setPreferredAudioLanguage(const std::string& isoLang);

    // --- Gapless music (audio files only; docs/MUSIC_PLAYER.md, stage 4) -------------------------
    // The next track is opened on the engine's own worker thread while this one plays. At this
    // track's real end the decode thread continues with it on the same audio output (no new
    // PulseAudio stream, no prebuffer gap, no dropped tail); eof() is then never set.
    // prepareNext: non-blocking (it only hands a job to the worker); false = refused (not an audio
    // file playing, a vault / private path, http(s), or a change already committed). A second call
    // replaces the first. cancelNext: non-blocking; once the change is Committed it asks the decode
    // thread to undo it, which happens while some of the old track's sound is still queued (state
    // None afterwards), else the change goes ahead and takeTrackChange follows.
    enum class NextState { None, Preparing, Ready, Failed, Declined, Committed };
    bool prepareNext(const std::string& path, const NextTrackOptions& opts);
    void cancelNext();
    NextState nextState(std::string* path = nullptr) const;
    // Frame thread: true once per change, after the next track's first sample was heard. It swaps
    // in the new track's tags, duration, chapters, track list and cover card (a few moves), so
    // audioTags() / duration() follow from then on.
    struct TrackChange {
        std::string path;
        std::string fingerprint;
    };
    bool takeTrackChange(TrackChange& out);
#ifdef PIXELVR_HAVE_PULSE
    // Tests: the sound goes to `sink` (interleaved S16 stereo, 48 kHz) instead of PulseAudio, still
    // in real time. Set before open(); applies to every open() after it.
    void setAudioSinkForTest(std::function<void(const int16_t*, size_t frames)> sink);
    static inline std::function<void(const int16_t*, size_t frames)> newEngineSinkForTest;  // what new engines start with
#endif

private:
    bool requestFrameStep(int direction);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pixelvr
