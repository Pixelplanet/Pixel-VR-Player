#pragma once
// Audio files: embedded cover art and the "now playing" card shown on the
// screen (and as the file browser thumbnail) instead of video.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct AVFormatContext;
struct AVCodecParameters;

namespace pixelvr {

// Music view layout on a screen, in its model units (the screen spans x
// -1.6..1.6, y -0.9..0.9): the cover sits in the left column; the renderer
// draws the track info, buttons and queue around it.
namespace music {
constexpr float kCoverCx = -0.80f;
constexpr float kCoverCy = 0.25f;
constexpr float kCoverHalf = 0.48f;
}  // namespace music

struct AudioTags {
    std::string title;
    std::string artist;
    std::string album;
    double duration = 0.0;  // seconds, 0 if unknown
    // For the library index (app/music_index); 0 / empty / false when the file does not say.
    std::string albumArtist;
    int track = 0;
    int disc = 0;
    int year = 0;
    bool compilation = false;    // the "part of a compilation" flag (TCMP / cpil / COMPILATION)
    bool embeddedCover = false;  // the file carries a cover picture
};
// Tags of an opened file (format metadata, else the audio stream's: Ogg/Opus).
void readAudioTags(AVFormatContext* fmt, AudioTags& out);
// Opens `path` just for its tags; false if it can't be read.
bool probeAudioTags(const std::string& path, AudioTags& out);
// The same for the library index, which remembers the answer: says why there are none. Only a file that
// was read and holds no sound is NoAudio; a disk that fails, or no memory or file handles left, is
// ReadError (nothing is known about the file then).
enum class AudioProbe { Ok, NoAudio, ReadError };
AudioProbe probeAudioFile(const std::string& path, AudioTags& out);
// Opens a remote share URI (`smb://`, `sftp://`, `dav://`, `davs://`) with small reads just for its tags.
// Serialized across callers; aborts early when `cancelled()` returns true (setting `*interrupted = true`).
bool probeRemoteAudioTags(const std::string& uri, AudioTags& out,
                          const std::function<bool()>& cancelled = {},
                          bool* interrupted = nullptr);

// The embedded cover of a track (queue row covers, R2): a local file directly, a share URI with small
// reads like probeRemoteAudioTags (serialized with it; `cancelled` is asked while reading, and
// `*interrupted` says it stopped it). False when the file has none or could not be read. Worker only.
bool probeTrackCoverArt(const std::string& path, std::vector<uint8_t>& rgba, int& width, int& height,
                        const std::function<bool()>& cancelled = {}, bool* interrupted = nullptr);

// True for a stream that is only a still image attached to the file (MP3 /
// FLAC / M4A cover art), which FFmpeg lists as a video stream.
bool isAttachedPicture(const AVFormatContext* fmt, int streamIndex);

// Technical format of an audio stream, read from its codec parameters (MU1
// stage 6 "now playing" format line).
struct AudioStreamFormat {
    std::string codec;      // display name ("FLAC", "MP3", "AAC", ...)
    bool lossless = false;
    int sampleRate = 0;     // Hz, 0 = unknown
    int channels = 0;       // 0 = unknown
    int bitsPerSample = 0;  // 0 = unknown
    long long bitRate = 0;  // bit/s, 0 = unknown
};

// The format line under the track title: "FLAC · 24-bit / 96 kHz · Stereo",
// "MP3 · 320 kbps · Stereo". Lossless streams show bit depth / sample rate,
// lossy ones the bitrate; unknown values are left out, and the line is empty
// when nothing is known. Pure (headless-tested).
std::string formatAudioStreamLine(const AudioStreamFormat& f);

// Fills the format from an audio stream's codec parameters (FFmpeg side).
AudioStreamFormat audioStreamFormatFromCodecpar(const AVCodecParameters* par);

// Embedded lyrics text (ID3 USLT -> "lyrics-<lang>", Vorbis LYRICS /
// UNSYNCEDLYRICS, ...): FFmpeg's metadata keys, matched case-insensitively on
// the format and its streams. False when the file carries none. SYLT is not
// exposed by FFmpeg and cannot be read this way.
bool readEmbeddedLyrics(AVFormatContext* fmt, std::string& out);

// Decodes an image file (a folder cover.jpg ...) to RGBA, at most 1024 px wide.
// Local paths directly; smb:// sftp:// dav(s):// through the remote layer with
// small reads (`cancelled` is asked while reading). Worker thread only.
bool decodeImageFile(const std::string& path, std::vector<uint8_t>& rgba, int& width, int& height,
                     const std::function<bool()>& cancelled = {});

// Index of the real video stream (cover art excluded), or -1 for audio files.
int findVideoStream(AVFormatContext* fmt);

// Decodes the file's embedded cover art to RGBA; false if there is none.
bool decodeCoverArt(AVFormatContext* fmt, std::vector<uint8_t>& rgba, int& width, int& height);

// The box the cover fits into on a (thumbnail) card, in its middle: shares of the card's width and height. A
// square cover fills the height: the Now Playing strips cut that square out of the card.
constexpr float kAudioCardBoxW = 0.86f;
constexpr float kAudioCardBoxH = 0.80f;

// Renders the card: the cover over a blurred, darkened copy of itself, or a
// music-note placeholder when `cover` is empty. RGBA, w x h. `musicLayout`
// (a music screen's backdrop, R5): only the blurred, darkened cover (or a plain
// dark gradient without a note): the music view draws the cover itself, as its
// own image (MediaEngine::takeCoverPicture). Else centred: thumbnails.
void composeAudioCard(const std::vector<uint8_t>& cover, int coverW, int coverH, int w, int h,
                      std::vector<uint8_t>& out, bool musicLayout = false);

// The cover scaled down (never up) so its longer side is at most maxSide px, its own shape kept. False
// (and `out` empty) when `cover` is empty.
bool scaleCoverPicture(const std::vector<uint8_t>& cover, int coverW, int coverH, int maxSide,
                       std::vector<uint8_t>& out, int& w, int& h);

}  // namespace pixelvr
