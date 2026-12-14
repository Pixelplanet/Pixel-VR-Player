#pragma once
// What the picture orientation writer needs of a file system, so one careful algorithm
// (app/picture_orientation_writer.cpp) serves a local disk, an SMB share and an SFTP server. Each backend
// maps its own errors to EditError (never the server's text: it may name the share).

#include <cstdint>
#include <memory>
#include <string>

namespace pixelvr {

enum class EditError {
    None,
    ReadOnly,  // no permission / read-only file system or share
    Gone,      // not there (any more)
    Exists,    // the temp name is taken
    Login,     // the share wants a (new) login
    Network,   // the server cannot be reached / the connection dropped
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
    virtual void remove(const std::string& name) = 0;
    // Sets the modification time (seconds) of the file at `name`; false where the backend cannot.
    virtual bool setMtime(const std::string& name, int64_t mtime) = 0;
    // Called between pieces of work: true = stop now (a network video started, the vault locked).
    virtual bool interrupted() { return false; }
    // After a durable replace (a folder sync on a local disk).
    virtual void syncParentOf(const std::string&) {}
};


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
};

}  // namespace pixelvr
