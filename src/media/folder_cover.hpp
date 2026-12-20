#pragma once
// Folder cover artwork fallback for music tracks (MU1 stage 6): when a track
// has no embedded cover, the first of cover.jpg / folder.jpg / front.jpg /
// cover.png / album.jpg (matched case-insensitively) in the track's folder is
// used instead. Local folders and smb:// sftp:// dav(s):// shares (through the
// remote file layer); the folder listing is cached per session, so a missing
// file is looked up once per folder, not every track or frame. Private / vault
// paths and http(s) are refused. Worker threads only.

#include <functional>
#include <string>

namespace pixelvr {

// The cover image file for `trackPath`, or empty when the folder has none (or
// the path is refused). `cancelled` aborts a remote lookup (nothing cached then).
std::string folderCoverPath(const std::string& trackPath,
                            const std::function<bool()>& cancelled = {});

// Test hook: drops the session cache (shared with the .lrc lookup).
void clearFolderCoverCache();

}  // namespace pixelvr
