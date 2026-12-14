#include "app/picture_orientation_writer.hpp"

#include "app/vault_crypto.hpp"
#include "media/jpeg_orientation.hpp"
#include "media/media_engine.hpp"
#include "media/picture_decoder.hpp"
#include "net/remote_fs.hpp"
#include "net/smb_credentials.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pixelvr {

namespace {

constexpr int kChunk = 256 * 1024;

OrientationWrite statusFor(EditError e) {
    switch (e) {
        case EditError::ReadOnly: return OrientationWrite::ReadOnly;
        case EditError::Login: return OrientationWrite::Login;
        case EditError::Network: return OrientationWrite::Network;
        case EditError::Gone: return OrientationWrite::Changed;  // (gone or renamed meanwhile)
        default: return OrientationWrite::Failed;
    }
}

OrientationWriteResult result(OrientationWrite s, int64_t size = -1, int64_t mtime = -1) {
    OrientationWriteResult r;
    r.status = s;
    r.size = size;
    r.mtime = mtime;
    return r;
}

// Reads exactly n bytes at `offset` (false: short or failed).
bool readFully(EditFile& f, uint8_t* buf, std::size_t n, int64_t offset) {
    std::size_t done = 0;
    while (done < n) {
        const int got = f.pread(buf + done, static_cast<int>(std::min<std::size_t>(n - done, kChunk)),
                                offset + static_cast<int64_t>(done));
        if (got <= 0) return false;
        done += static_cast<std::size_t>(got);
    }
    return true;
}

}  // namespace

OrientationWriteResult writeJpegOrientation(EditFs& fs, const std::string& name, int target, int64_t expectSize,
                                            int64_t expectMtime, bool keepMtime) {
    EditError err = EditError::None;
    std::unique_ptr<EditFile> in = fs.openExisting(name, err);
    if (!in) return result(statusFor(err));
    int64_t size = -1, mtime = -1;
    if (!in->stat(size, mtime)) return result(OrientationWrite::Failed);
    // What was turned is what is there: the size and date recorded when the picture was turned.
    if ((expectSize >= 0 && size != expectSize) || (expectMtime >= 0 && mtime != expectMtime)) {
        return result(OrientationWrite::Changed);
    }
    if (size < 4 || static_cast<uint64_t>(size) > kMaxPictureFileBytes) return result(OrientationWrite::Refused);
    if (fs.interrupted()) return result(OrientationWrite::Busy);

    std::vector<uint8_t> head(static_cast<std::size_t>(std::min<int64_t>(size, kJpegPlanHeaderBytes)));
    if (!readFully(*in, head.data(), head.size(), 0)) return result(OrientationWrite::Network);
    const JpegOrientationPlan plan = planJpegOrientation(head.data(), head.size(), target);
    if (plan.kind == JpegOrientationPlan::Kind::Refuse) return result(OrientationWrite::Refused, size, mtime);
    if (plan.kind == JpegOrientationPlan::Kind::NoChange) return result(OrientationWrite::NoChange, size, mtime);

    // The bytes to be replaced are read once more right before the write: they are what the plan was made from.
    std::vector<uint8_t> old(plan.oldLen);
    if (plan.oldLen > 0 && (!readFully(*in, old.data(), old.size(), static_cast<int64_t>(plan.offset)) ||
                            !std::equal(old.begin(), old.end(), head.begin() + static_cast<long>(plan.offset)))) {
        return result(OrientationWrite::Changed);
    }

    if (plan.sameLength()) {
        // The tag only: ten bytes in place. (A failed write leaves at worst a tag the reader does not
        // understand, which reads as "no orientation": the player then keeps its own memory of the turn.)
        // Stopped (a network video started) since the checks above: not written now.
        if (fs.interrupted()) return result(OrientationWrite::Busy);
        if (!in->pwrite(plan.replacement.data(), static_cast<int>(plan.replacement.size()),
                        static_cast<int64_t>(plan.offset))) {
            return result(statusFor(in->lastError()));
        }
        if (!in->sync()) return result(statusFor(in->lastError()));
        int64_t size2 = -1, mtime2 = -1;
        in->stat(size2, mtime2);
        if (!in->close()) return result(OrientationWrite::Failed);
        if (keepMtime && fs.setMtime(name, mtime)) mtime2 = mtime;
        return result(OrientationWrite::Written, size2 >= 0 ? size2 : size, mtime2);
    }

    // The segment changes size: a new file next to the old one (the header with the change, then the old
    // bytes from there on), checked, then renamed over it. Nothing is left behind when it fails.
    const std::string tmp = fs.tempNameFor(name);
    std::unique_ptr<EditFile> out = fs.createNew(tmp, *in, err);
    if (!out) return result(statusFor(err));
    OrientationWrite fail = OrientationWrite::Failed;
    auto abandon = [&](OrientationWrite why) {
        if (out) out->close();
        out.reset();
        fs.remove(tmp);
        return result(why);
    };
    int64_t at = 0;
    auto put = [&](const uint8_t* p, std::size_t n) {
        while (n > 0) {
            const int piece = static_cast<int>(std::min<std::size_t>(n, kChunk));
            if (!out->pwrite(p, piece, at)) {
                fail = statusFor(out->lastError());
                return false;
            }
            p += piece;
            n -= static_cast<std::size_t>(piece);
            at += piece;
        }
        return true;
    };
    if (!put(head.data(), plan.offset) || !put(plan.replacement.data(), plan.replacement.size())) return abandon(fail);
    // The rest of the file: what the header read already holds, then the file itself in pieces.
    const std::size_t resumeAt = plan.offset + plan.oldLen;
    if (resumeAt < head.size() && !put(head.data() + resumeAt, head.size() - resumeAt)) return abandon(fail);
    std::vector<uint8_t> buf(kChunk);
    for (int64_t pos = static_cast<int64_t>(std::max(head.size(), resumeAt)); pos < size;) {
        if (fs.interrupted()) return abandon(OrientationWrite::Busy);
        const int want = static_cast<int>(std::min<int64_t>(kChunk, size - pos));
        const int got = in->pread(buf.data(), want, pos);
        if (got <= 0) return abandon(OrientationWrite::Network);
        if (!put(buf.data(), static_cast<std::size_t>(got))) return abandon(fail);
        pos += got;
    }
    if (at != size - static_cast<int64_t>(plan.oldLen) + static_cast<int64_t>(plan.replacement.size())) {
        return abandon(OrientationWrite::Failed);
    }
    if (!out->sync()) return abandon(statusFor(out->lastError()));
    if (!out->close()) {
        out.reset();
        fs.remove(tmp);
        return result(OrientationWrite::Failed);
    }
    out.reset();
    // Unchanged while the copy was made?
    int64_t size2 = -1, mtime2 = -1;
    if (!in->stat(size2, mtime2) || size2 != size || mtime2 != mtime) {
        fs.remove(tmp);
        return result(OrientationWrite::Changed);
    }
    in->close();  // (an SMB server will not rename over a file that is still open)
    in.reset();
    const bool kept = keepMtime && fs.setMtime(tmp, mtime);
    if (fs.interrupted()) {
        fs.remove(tmp);
        return result(OrientationWrite::Busy);
    }
    if (!fs.replace(tmp, name, err)) {
        const std::string stranded = fs.strandedOriginal();
        if (!stranded.empty()) {
            // The connection dropped between the two renames and the original could not be put back: it
            // stays where it is, and so does the new copy (nothing is deleted; both are whole files).
            OrientationWriteResult r = result(OrientationWrite::Failed);
            r.stranded = stranded;
            return r;
        }
        fs.remove(tmp);
        return result(statusFor(err));
    }
    fs.syncParentOf(name);
    return result(OrientationWrite::Written, at, kept ? mtime : -1);
}

// ---- local disk ------------------------------------------------------------------------------------------

namespace {

EditError errnoToEdit(int e) {
    if (e == EACCES || e == EPERM || e == EROFS) return EditError::ReadOnly;
    if (e == ENOENT || e == ENOTDIR) return EditError::Gone;
    if (e == EEXIST) return EditError::Exists;
    return EditError::Failed;
}

class LocalEditFile : public EditFile {
public:
    explicit LocalEditFile(int fd) : fd_(fd) {}
    ~LocalEditFile() override { if (fd_ >= 0) ::close(fd_); }
    bool stat(int64_t& size, int64_t& mtime) override {
        struct stat st{};
        if (::fstat(fd_, &st) != 0) return false;
        size = static_cast<int64_t>(st.st_size);
        mtime = static_cast<int64_t>(st.st_mtim.tv_sec);
        st_ = st;
        return true;
    }
    int pread(uint8_t* buf, int n, int64_t offset) override {
        for (;;) {
            const ssize_t got = ::pread(fd_, buf, static_cast<std::size_t>(n), static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            return static_cast<int>(got);
        }
    }
    bool pwrite(const uint8_t* buf, int n, int64_t offset) override {
        while (n > 0) {
            const ssize_t put = ::pwrite(fd_, buf, static_cast<std::size_t>(n), static_cast<off_t>(offset));
            if (put < 0 && errno == EINTR) continue;
            if (put <= 0) {
                err_ = errnoToEdit(errno);
                return false;
            }
            buf += put;
            n -= static_cast<int>(put);
            offset += put;
        }
        return true;
    }
    bool sync() override {
        if (::fsync(fd_) != 0) {
            err_ = errnoToEdit(errno);
            return false;
        }
        return true;
    }
    bool close() override {
        const int fd = fd_;
        fd_ = -1;
        return fd < 0 || ::close(fd) == 0;
    }
    EditError lastError() const override { return err_; }
    int fd() const { return fd_; }
    const struct stat& lastStat() const { return st_; }

private:
    int fd_;
    struct stat st_{};
    EditError err_ = EditError::Failed;
};

class LocalEditFs : public EditFs {
public:
    explicit LocalEditFs(std::function<bool()> interrupted) : interrupted_(std::move(interrupted)) {}
    std::unique_ptr<EditFile> openExisting(const std::string& name, EditError& err) override {
        const int fd = ::open(name.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            err = errnoToEdit(errno);
            return nullptr;
        }
        auto f = std::make_unique<LocalEditFile>(fd);
        int64_t s, m;
        f->stat(s, m);
        // Not a regular file (a device, a pipe): never written.
        if (!S_ISREG(f->lastStat().st_mode)) {
            err = EditError::Failed;
            return nullptr;
        }
        stamps_[name] = f->lastStat().st_mtim;  // (the date to the nanosecond, for putting it back)
        return f;
    }
    std::unique_ptr<EditFile> createNew(const std::string& name, EditFile& modeLike, EditError& err) override {
        const struct stat& st = static_cast<LocalEditFile&>(modeLike).lastStat();
        const int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, (st.st_mode & 0777) | 0600);
        if (fd < 0) {
            err = errnoToEdit(errno);
            return nullptr;
        }
        // The same permissions whatever the umask says; the same owner where we may.
        (void)::fchmod(fd, st.st_mode & 07777);
        (void)::fchown(fd, st.st_uid, st.st_gid);
        stamps_[name] = st.st_mtim;
        return std::make_unique<LocalEditFile>(fd);
    }
    std::string tempNameFor(const std::string& name) override {
        static unsigned seq = 0;
        const std::size_t slash = name.find_last_of('/');
        const std::string dir = slash == std::string::npos ? std::string() : name.substr(0, slash + 1);
        const std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
        char tag[40];
        std::snprintf(tag, sizeof tag, "%x%x", static_cast<unsigned>(::getpid()), ++seq);
        return dir + "." + base + "." + tag + ".pvtmp";
    }
    bool replace(const std::string& from, const std::string& to, EditError& err) override {
        if (::rename(from.c_str(), to.c_str()) == 0) return true;
        err = errnoToEdit(errno);
        return false;
    }
    void remove(const std::string& name) override { ::unlink(name.c_str()); }
    bool setMtime(const std::string& name, int64_t mtime) override {
        struct timespec ts[2];
        ts[0].tv_sec = 0;
        ts[0].tv_nsec = UTIME_OMIT;  // (the access time stays)
        const auto it = stamps_.find(name);
        if (it != stamps_.end() && static_cast<int64_t>(it->second.tv_sec) == mtime) ts[1] = it->second;
        else ts[1] = {static_cast<time_t>(mtime), 0};
        return ::utimensat(AT_FDCWD, name.c_str(), ts, 0) == 0;
    }
    bool interrupted() override { return interrupted_ && interrupted_(); }
    void syncParentOf(const std::string& name) override {
        const std::size_t slash = name.find_last_of('/');
        vaultcrypto::fsyncDir(slash == std::string::npos ? std::string(".") : (slash == 0 ? "/" : name.substr(0, slash)));
    }

private:
    std::function<bool()> interrupted_;
    std::map<std::string, struct timespec> stamps_;
};

}  // namespace

std::unique_ptr<EditFs> makeLocalEditFs(const std::function<bool()>& interrupted) {
    return std::make_unique<LocalEditFs>(interrupted);
}

OrientationWriteResult writePictureOrientation(const std::string& path, int target, int64_t expectSize,
                                               int64_t expectMtime, const std::function<bool()>& interrupted) {
    if (path.empty() || target < 1 || target > 8) return result(OrientationWrite::Refused);
    if (isRemotePath(path)) {
        // Never while a network video plays (the connection, or the SMB lock, is its): later.
        if (netplay::openStreams() != 0) return result(OrientationWrite::Busy);
        if (SmbCredentialsManager::instance().loginBlocked(path)) return result(OrientationWrite::Login);
        auto stopNow = [interrupted] { return netplay::openStreams() != 0 || (interrupted && interrupted()); };
        if (hasPrefix(path, "smb://")) {
            std::unique_ptr<EditFs> fs = makeSmbEditFs(path, stopNow);
            if (!fs) return result(OrientationWrite::Failed);
            return writeJpegOrientation(*fs, path, target, expectSize, expectMtime);
        }
        if (hasPrefix(path, "sftp://")) {
            EditError why = EditError::Failed;
            std::unique_ptr<EditFs> fs = makeSftpEditFs(path, stopNow, why);
            if (!fs) return result(statusFor(why));
            return writeJpegOrientation(*fs, path, target, expectSize, expectMtime);
        }
        return writeDavJpegOrientation(path, target, expectSize, expectMtime, stopNow);
    }
    // A plain file the vault has not taken (an encrypted one is never written), at its real place: a
    // link is followed, so the link itself is not replaced by a copy.
    if (path[0] != '/' || vaultcrypto::isEncrypted(path)) return result(OrientationWrite::Refused);
    char real[PATH_MAX];
    const std::string where = ::realpath(path.c_str(), real) != nullptr ? std::string(real) : path;
    std::unique_ptr<EditFs> fs = makeLocalEditFs(interrupted);
    return writeJpegOrientation(*fs, where, target, expectSize, expectMtime);
}

}  // namespace pixelvr
