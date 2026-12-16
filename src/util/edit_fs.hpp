#pragma once
// What the picture orientation writer needs of a file system, so one careful algorithm
// (app/picture_orientation_writer.cpp) serves a local disk, an SMB share and an SFTP server. Each backend
// maps its own errors to EditError (never the server's text: it may name the share).

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace pixelvr {

enum class EditError {
    None,
    ReadOnly,  // no permission / read-only file system or share
    Gone,      // not there (any more)
    Exists,    // the temp name is taken
    Login,     // the share wants a (new) login
    Network,   // the server cannot be reached / the connection dropped
    Unsupported,
    Failed,    // anything else
};

// A file open for reading and writing at any offset.
class EditFile {
public:
    virtual ~EditFile() = default;
    virtual bool stat(int64_t& size, int64_t& mtime) = 0;           // mtime in seconds
    virtual int pread(uint8_t* buf, int n, int64_t offset) = 0;     // bytes read (0 = end), < 0 error
    virtual bool pwrite(const uint8_t* buf, int n, int64_t offset) = 0;  // all or nothing
    virtual bool sync() = 0;
    virtual bool close() = 0;  // false: a delayed write error
    virtual EditError lastError() const { return EditError::Failed; }
};

class EditFs {
public:
    virtual ~EditFs() = default;
    // The file `name` for reading and writing (it must exist).
    virtual std::unique_ptr<EditFile> openExisting(const std::string& name, EditError& err) = 0;
    // A new file `name` (never over an existing one), with the permission bits of `modeLike` where the
    // backend has them.
    virtual std::unique_ptr<EditFile> createNew(const std::string& name, EditFile& modeLike, EditError& err) = 0;
    // A name for a temporary copy next to `name`: hidden, never taken (the browsers skip ".pvtmp").
    virtual std::string tempNameFor(const std::string& name) = 0;
    // `from` replaces `to`.
    virtual bool replace(const std::string& from, const std::string& to, EditError& err) = 0;
    // Used by whole-file writes when the server does not allow a replacement rename.
    virtual bool resizeExisting(const std::string&, EditFile&, int64_t) { return false; }
    virtual void remove(const std::string& name) = 0;
    // Sets the modification time (seconds) of the file at `name`; false where the backend cannot.
    virtual bool setMtime(const std::string& name, int64_t mtime) = 0;
    // Called between pieces of work: true = stop now (a network video started, the vault locked).
    virtual bool interrupted() { return false; }
    // After a durable replace (a folder sync on a local disk).
    virtual void syncParentOf(const std::string&) {}
    // After a failed replace(): the hidden name the original file was left under (it could not be put
    // back), empty when nothing is stranded. The new copy is then not to be deleted either.
    virtual std::string strandedOriginal() const { return {}; }
};

// `from` replaces `to` on a server whose rename does not replace: the old file steps aside, the new one
// goes in, the old one goes. (`rename(a, b, err)` and `remove(name)` are the backend's own.) If the second
// rename fails (the connection dropped between the two), the old file is put back, tried a few times; when
// that fails too nothing is deleted and `stranded` is set to where the original is: a copy of it (and the
// new file) stay on the server, never lost.
template <class Rename, class Remove>
bool replaceViaAside(Rename&& rename, Remove&& remove, const std::string& from, const std::string& to,
                     const std::string& aside, EditError& err, std::string& stranded, int tries = 3,
                     int pauseMs = 700) {
    stranded.clear();
    if (!rename(to, aside, err)) return false;  // (nothing moved)
    EditError second = EditError::None;
    if (rename(from, to, second)) {
        remove(aside);
        return true;
    }
    err = second;
    for (int i = 0; i < tries; ++i) {
        if (i > 0 && pauseMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(pauseMs));
        EditError again = EditError::None;
        if (rename(aside, to, again)) return false;  // the original is back where it was
        if (again == EditError::Exists) break;       // something is at `to` now: never put over it
    }
    stranded = aside;
    return false;
}


enum class OrientationWrite {
    Written,    // the file now reads as the target
    NoChange,   // it already did
    Refused,    // not a JPEG we can edit safely (the player keeps the orientation itself)
    ReadOnly,   // no permission / read-only: keep it in the player, do not try again
    Changed,    // the file is not what was recorded (size / date / ETag / bytes): nothing written
    Busy,       // a network video is open or the job was interrupted: try again later
    Network,    // the server could not be reached: try again later
    Login,      // the share wants a login: try again later
    Failed,     // anything else: keep it in the player
};

struct OrientationWriteResult {
    OrientationWrite status = OrientationWrite::Failed;
    int64_t size = -1;   // the file's size and date after a write (the listing's size / date, seconds)
    int64_t mtime = -1;
    // Failed with the original left under a hidden name (the connection dropped while it was replaced):
    // that name, for the log. Empty otherwise.
    std::string stranded;
};

}  // namespace pixelvr
