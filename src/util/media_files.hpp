#pragma once
// File-name checks for what the player opens.

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string>

namespace pixelvr {

inline bool hasExtension(const std::string& name, std::initializer_list<const char*> exts) {
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* e : exts) {
        const std::size_t n = std::char_traits<char>::length(e);
        if (lower.size() >= n && lower.compare(lower.size() - n, n, e) == 0) return true;
    }
    return false;
}

inline bool isAudioFile(const std::string& name) {
    return hasExtension(name, {".mp3", ".flac", ".m4a", ".aac", ".ogg", ".oga", ".opus", ".wav", ".wma", ".alac",
                               ".aiff", ".aif", ".ape", ".mka"});
}

inline bool isGifFile(const std::string& name) {
    return hasExtension(name, {".gif"});
}

// WebM video clips that a picture slideshow plays like an animated GIF (docs/PICTURE_VIEWER.md 6.4).
// Outside a slideshow they are ordinary videos (isVideoFile also has .webm).
inline bool isWebClipFile(const std::string& name) {
    return hasExtension(name, {".webm"});
}

inline bool isPictureFile(const std::string& name) {
    return hasExtension(name, {".jpg", ".jpeg", ".png", ".gif", ".webp", ".avif", ".heic", ".heif"});
}

inline bool isVideoFile(const std::string& name) {
    return hasExtension(name, {".mp4", ".mkv", ".mov", ".webm", ".m4v", ".avi", ".ts", ".m2ts",
                               ".wmv", ".flv", ".mpg", ".m3u8",
                               // older containers FFmpeg reads just as well
                               ".divx", ".xvid", ".mpeg", ".mpe", ".vob", ".mts", ".asf",
                               ".3gp", ".ogv", ".f4v"});
}

inline bool isPlaylistFile(const std::string& name) {
    return hasExtension(name, {".m3u", ".m3u8", ".pls"});
}

// A video of a folder's Play Folder playlist: isVideoFile without the playlist files. isVideoFile keeps
// .m3u8 (HLS streams, the browser), but an album folder's "Album.m3u8" is a list of its own tracks: as
// a "video" it made a music-only folder ask "Play Videos" / "Play Music" (both played the music).
inline bool isFolderVideoFile(const std::string& name) {
    return isVideoFile(name) && !isPlaylistFile(name);
}

// Anything the player opens: videos, pictures, and audio files (shown with cover art).
inline bool isPlayableFile(const std::string& name) {
    return isAudioFile(name) || isPictureFile(name) || isVideoFile(name) || isPlaylistFile(name);
}

// The file browser's "Play Folder" groups (docs/PICTURE_VIEWER.md, docs/MUSIC_PLAYER.md): pictures, GIFs
// and .webm clips join the picture slideshow; other videos join a video playlist (flat and 180 / 360 alike);
// audio files join a music queue.
enum class FolderPlayKind { None, Pictures, Videos, Audio };
// A playlist file (.m3u / .m3u8 / .pls) is no group of its folder: opening it plays its list.
inline FolderPlayKind folderPlayKind(const std::string& name) {
    if (isPictureFile(name) || isWebClipFile(name)) return FolderPlayKind::Pictures;
    if (isFolderVideoFile(name)) return FolderPlayKind::Videos;
    if (isAudioFile(name)) return FolderPlayKind::Audio;
    return FolderPlayKind::None;
}

}  // namespace pixelvr
