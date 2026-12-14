#pragma once
// Writes a picture's orientation into a JPEG file, losslessly, on a worker thread: the EXIF Orientation
// tag is edited in place or the Exif segment rewritten / added (media/jpeg_orientation.hpp); the scan bytes
// are never touched. Local disk, SMB, SFTP and WebDAV. Used for the player's "turn picture" memory
// (app/picture_orientation.hpp); a refusal there falls back to the player's own store.

#include "util/edit_fs.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace pixelvr {

// The algorithm itself, on any file system. `expectSize` / `expectMtime` (-1 = not known) are what the
// player recorded when the picture was turned: another size or date means somebody changed the file.
// `keepMtime`: put the old modification time back after the write (where the backend can).
OrientationWriteResult writeJpegOrientation(EditFs& fs, const std::string& name, int target, int64_t expectSize,
                                            int64_t expectMtime, bool keepMtime = true);

// A path as the player knows it: local, smb://, sftp://, dav://, davs://. Blocks: worker thread only.
// `interrupted` is asked between pieces of work (true = stop and report Busy). A network address is
// never written while a network video is open (Busy).
OrientationWriteResult writePictureOrientation(const std::string& path, int target, int64_t expectSize,
                                               int64_t expectMtime, const std::function<bool()>& interrupted = {});

// The local file system backend (exposed for tests).
std::unique_ptr<EditFs> makeLocalEditFs(const std::function<bool()>& interrupted = {});

}  // namespace pixelvr
