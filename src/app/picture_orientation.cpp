#include "app/picture_orientation.hpp"

#include "app/picture_orientation_writer.hpp"
#include "app/vault_crypto.hpp"
#include "app/vault_manager.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include <sys/stat.h>

namespace pixelvr {

namespace {

int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
long long unixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
constexpr const char* kVaultMagic = "PVOR1\n";  // first line of the vault store's plain text (a wrong key shows)
constexpr int kSaveDelayMs = 300;  // changes are saved this long after the first of a burst

bool isJpegName(const std::string& path) {
    const std::size_t dot = path.rfind('.');
    if (dot == std::string::npos || path.size() - dot > 6) return false;
    std::string ext;
    for (std::size_t i = dot + 1; i < path.size(); ++i) ext += static_cast<char>(std::tolower(static_cast<unsigned char>(path[i])));
    return ext == "jpg" || ext == "jpeg" || ext == "jpe" || ext == "jfif";
}

bool plainKey(const std::string& s) { return !s.empty() && s.find('\t') == std::string::npos && s.find('\n') == std::string::npos; }

bool writeFileAtomic(const std::string& path, const std::string& data) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
    fs::rename(tmp, path, ec);  // atomic replace
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

}  // namespace

PictureOrientationService::PictureOrientationService(std::string publicFile, std::string vaultFile)
    : publicFile_(std::move(publicFile)), vaultFile_(std::move(vaultFile)) {
    worker_ = std::thread([this] { loop(); });
}

PictureOrientationService::~PictureOrientationService() { shutdown(); }

std::string PictureOrientationService::publicFile() const {
    if (!publicFile_.empty()) return publicFile_;
    const char* home = std::getenv("HOME");
    return std::string(home ? home : ".") + "/.config/pixelvr/picture_orientation.tsv";
}

std::string PictureOrientationService::vaultFile() const {
    if (!vaultFile_.empty()) return vaultFile_;
    const std::string dir = VaultManager::instance().internalVaultDir();
    return dir.empty() ? std::string() : dir + "/picture_orientation.bin";
}

// The vault store's key for an item: a keyed name only the vault key can reproduce. A .pvrv file by its
// name on disk (it stays the same when the file moves inside the vault), anything else by its address.
std::string PictureOrientationService::vaultKey(const std::string& path) {
    std::string hex;
    const std::string input =
        "pictureorientation\n" + (vaultcrypto::hasExtension(path) ? std::filesystem::path(path).filename().string() : path);
    return vaultcrypto::keyedName(input, hex) ? hex : std::string();
}

// ---- the public store -----------------------------------------------------------------------------------

void PictureOrientationService::load() {
    std::ifstream in(publicFile());
    std::string line;
    std::lock_guard<std::mutex> lk(mu_);
    entries_.clear();
    while (std::getline(in, line)) {
        // path \t target \t size \t mtime \t touched \t pending
        std::vector<std::string> f;
        std::stringstream ss(line);
        std::string part;
        while (std::getline(ss, part, '\t')) f.push_back(part);
        if (f.size() != 6 || f[0].empty()) continue;
        try {
            Entry e;
            e.target = std::stoi(f[1]);
            e.size = std::stoll(f[2]);
            e.mtime = std::stoll(f[3]);
            e.touched = std::stoll(f[4]);
            e.pending = f[5] == "1";
            if (e.target < 1 || e.target > 8) continue;
            // (Never a vault item in the public file: only a leftover of an older state could hold one.)
            if (VaultManager::isPrivatePath(f[0])) continue;
            entries_[f[0]] = e;
        } catch (const std::exception&) {
            continue;  // skip malformed lines
        }
    }
    dirty_ = false;
    // A JPEG whose write did not happen yet (the player was closed, the share was away): tried again.
    for (const auto& [path, e] : entries_) {
        if (e.pending) scheduleLocked(path, kRetryMs);
    }
}

void PictureOrientationService::savePublicStore() {
    std::vector<std::pair<std::string, Entry>> rows;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!dirty_) return;
        dirty_ = false;
        rows.assign(entries_.begin(), entries_.end());
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) { return a.second.touched > b.second.touched; });
        if (rows.size() > kMaxEntries) {
            for (std::size_t i = kMaxEntries; i < rows.size(); ++i) entries_.erase(rows[i].first);
            rows.resize(kMaxEntries);
        }
    }
    std::string text;
    for (const auto& [path, e] : rows) {
        if (!plainKey(path)) continue;
        text += path + '\t' + std::to_string(e.target) + '\t' + std::to_string(e.size) + '\t' + std::to_string(e.mtime) +
                '\t' + std::to_string(e.touched) + '\t' + (e.pending ? "1" : "0") + '\n';
    }
    if (!writeFileAtomic(publicFile(), text)) {
        PIXELVR_LOG_WARN("Could not save the turned pictures");
        std::lock_guard<std::mutex> lk(mu_);
        dirty_ = true;
        saveDueMs_ = steadyMs() + 30000;
    }
}

// ---- the vault store ------------------------------------------------------------------------------------

void PictureOrientationService::loadVaultStore() {
    uint64_t gen;
    {
        std::lock_guard<std::mutex> lk(mu_);
        gen = vaultGen_;
    }
    const std::string file = vaultFile();
    std::unordered_map<std::string, Entry> loaded;
    bool readable = true;
    if (!file.empty() && vaultcrypto::hasKey()) {
        std::ifstream in(file, std::ios::binary);
        if (in) {
            const std::string blob((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            std::string plain;
            if (!blob.empty() && vaultcrypto::decryptBlob(blob, plain) && plain.rfind(kVaultMagic, 0) == 0) {
                std::stringstream ss(plain.substr(std::strlen(kVaultMagic)));
                std::string line;
                while (std::getline(ss, line)) {
                    std::vector<std::string> f;
                    std::stringstream ls(line);
                    std::string part;
                    while (std::getline(ls, part, '\t')) f.push_back(part);
                    if (f.size() != 3 || f[0].empty()) continue;
                    try {
                        Entry e;
                        e.target = std::stoi(f[1]);
                        e.touched = std::stoll(f[2]);
                        if (e.target >= 1 && e.target <= 8) loaded[f[0]] = e;
                    } catch (const std::exception&) {
                    }
                }
            } else {
                readable = false;  // there, but not readable: never overwritten this session
            }
        }
    } else {
        readable = false;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (gen != vaultGen_ || !vaultcrypto::hasKey()) return;  // locked (or locked and unlocked) meanwhile
    // (What was turned since is newer; what was turned back or forgotten since stays gone.)
    for (auto& [k, e] : loaded) {
        if (vaultErased_.count(k) == 0) vaultEntries_.emplace(k, e);
    }
    vaultErased_.clear();
    vaultLoaded_ = readable;
    vaultUnreadable_ = !readable;
    if (!readable) vaultDirty_ = false;
}

void PictureOrientationService::saveVaultStore() {
    std::string plain;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!vaultDirty_) return;
        if (!vaultcrypto::hasKey() || vaultUnreadable_) {
            vaultDirty_ = false;  // (locked: nothing is written; an unreadable store is never overwritten)
            return;
        }
        if (!vaultLoaded_) {  // (still being read: what was turned meanwhile is written after it)
            vaultSaveDueMs_ = steadyMs() + 500;
            return;
        }
        vaultDirty_ = false;
        std::vector<std::pair<std::string, Entry>> rows(vaultEntries_.begin(), vaultEntries_.end());
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) { return a.second.touched > b.second.touched; });
        if (rows.size() > kMaxEntries) {
            for (std::size_t i = kMaxEntries; i < rows.size(); ++i) vaultEntries_.erase(rows[i].first);
            rows.resize(kMaxEntries);
        }
        plain = kVaultMagic;
        for (const auto& [k, e] : rows) plain += k + '\t' + std::to_string(e.target) + '\t' + std::to_string(e.touched) + '\n';
    }
    const std::string file = vaultFile();
    std::string blob;
    if (file.empty() || !vaultcrypto::encryptBlob(plain, blob) || !writeFileAtomic(file, blob)) {
        std::lock_guard<std::mutex> lk(mu_);
        vaultDirty_ = true;
        vaultSaveDueMs_ = steadyMs() + 30000;
    }
}

void PictureOrientationService::tick() {
    const bool key = vaultcrypto::hasKey();
    std::unique_lock<std::mutex> lk(mu_);
    if (key && !vaultKeySeen_) {
        vaultKeySeen_ = true;
        vaultWanted_ = true;
        lk.unlock();
        cv_.notify_all();
    } else if (!key && vaultKeySeen_) {
        lk.unlock();
        vaultLocked();
    }
}

void PictureOrientationService::vaultLocked() {
    std::lock_guard<std::mutex> lk(mu_);
    vaultEntries_.clear();
    vaultErased_.clear();
    vaultLoaded_ = false;
    vaultUnreadable_ = false;
    vaultKeySeen_ = false;
    vaultWanted_ = false;
    vaultDirty_ = false;
    ++vaultGen_;
}

// ---- queries and records ---------------------------------------------------------------------------------

int PictureOrientationService::target(const std::string& path, long long size, long long mtime) {
    if (path.empty()) return 0;
    if (VaultManager::isPrivatePath(path)) {
        if (!vaultcrypto::hasKey()) return 0;
        const std::string k = vaultKey(path);
        if (k.empty()) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = vaultEntries_.find(k);
        return it == vaultEntries_.end() ? 0 : it->second.target;
    }
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = entries_.find(path);
    if (it == entries_.end()) return 0;
    const Entry& e = it->second;
    if ((size >= 0 && e.size >= 0 && size != e.size) || (mtime >= 0 && e.mtime >= 0 && mtime != e.mtime)) {
        // Made for another file (changed, replaced): the turn does not belong to this one.
        if (running_ != path) {
            entries_.erase(it);
            jobs_.erase(path);
            dirty_ = true;
            saveDueMs_ = steadyMs() + kSaveDelayMs;
            cv_.notify_all();
        }
        return 0;
    }
    return e.target;
}

bool PictureOrientationService::pending(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = entries_.find(path);
    return it != entries_.end() && it->second.pending;
}

// (mu_ held)
void PictureOrientationService::scheduleLocked(const std::string& path, int delayMs) {
    jobs_[path] = steadyMs() + delayMs;
    cv_.notify_all();
}

void PictureOrientationService::turned(const std::string& path, int target, int fileOwn, long long size, long long mtime) {
    if (path.empty() || target < 1 || target > 8) return;
    if (VaultManager::isPrivatePath(path)) {
        // Never written; kept encrypted, and only while the vault is open.
        if (!vaultcrypto::hasKey()) return;
        const std::string k = vaultKey(path);
        if (k.empty()) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (target == fileOwn) {
            vaultEntries_.erase(k);
            if (!vaultLoaded_) vaultErased_.insert(k);  // (the store is still being read: it must not bring it back)
        } else {
            Entry& e = vaultEntries_[k];
            e.target = target;
            e.touched = unixSeconds();
        }
        vaultDirty_ = true;
        vaultSaveDueMs_ = steadyMs() + kSaveDelayMs;
        cv_.notify_all();
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    const bool jpeg = isJpegName(path);
    if (target == fileOwn) {
        // Back to how the file is. A write of the turn before is already on its way (the worker has the
        // file open): it is followed by one that undoes it, so the entry stays until that is done.
        if (running_ == path && jpeg) {
            Entry& e = entries_[path];
            e.target = target;
            e.touched = unixSeconds();
            e.pending = true;
            scheduleLocked(path, kDebounceMs);
        } else {
            entries_.erase(path);
            jobs_.erase(path);
        }
        dirty_ = true;
        saveDueMs_ = steadyMs() + kSaveDelayMs;
        cv_.notify_all();
        return;
    }
    const auto old = entries_.find(path);
    const bool had = old != entries_.end();
    Entry& e = entries_[path];
    e.target = target;
    e.touched = unixSeconds();
    if (!had) {
        // The file as the user saw it. After our own write the caller's stamps (the decode, the listing)
        // are from before it: a write that added the Exif segment or got a new date from the server would
        // make the next turn look like "the file changed". Our own last write wins.
        const auto own = stamps_.find(path);
        e.size = size;
        e.mtime = mtime;
        if (own != stamps_.end()) {
            e.size = own->second.first;
            e.mtime = own->second.second;
        }
    }
    e.pending = jpeg;
    dirty_ = true;
    scheduleLocked(path, jpeg ? kDebounceMs : kSaveDelayMs);
}

void PictureOrientationService::flush(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = jobs_.find(path);
    if (it == jobs_.end()) return;
    it->second = std::min<int64_t>(it->second, steadyMs());
    cv_.notify_all();
}

void PictureOrientationService::forget(const std::string& path) {
    if (VaultManager::isPrivatePath(path)) {
        if (!vaultcrypto::hasKey()) return;
        const std::string k = vaultKey(path);
        std::lock_guard<std::mutex> lk(mu_);
        if (!k.empty() && !vaultLoaded_) vaultErased_.insert(k);
        if (!k.empty() && vaultEntries_.erase(k) != 0) {
            vaultDirty_ = true;
            vaultSaveDueMs_ = steadyMs() + kSaveDelayMs;
            cv_.notify_all();
        }
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (entries_.erase(path) != 0) {
        dirty_ = true;
        saveDueMs_ = steadyMs() + kSaveDelayMs;
    }
    jobs_.erase(path);
    stamps_.erase(path);
    cv_.notify_all();
}

void PictureOrientationService::forgetIf(const std::function<bool(const std::string&)>& match) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (match(it->first)) {
            jobs_.erase(it->first);
            it = entries_.erase(it);
            dirty_ = true;
            saveDueMs_ = steadyMs() + kSaveDelayMs;
        } else {
            ++it;
        }
    }
    for (auto it = stamps_.begin(); it != stamps_.end();) it = match(it->first) ? stamps_.erase(it) : std::next(it);
    for (auto it = events_.begin(); it != events_.end();) it = match(it->path) ? events_.erase(it) : std::next(it);
    cv_.notify_all();
}

void PictureOrientationService::retarget(const std::string& from, const std::string& to) {
    if (from.empty() || to.empty() || from == to) return;
    std::lock_guard<std::mutex> lk(mu_);
    auto newKey = [&](const std::string& k, std::string& out) {
        if (k == from) out = to;
        else if (k.size() > from.size() && k.compare(0, from.size(), from) == 0 && k[from.size()] == '/') out = to + k.substr(from.size());
        else return false;
        return true;
    };
    std::vector<std::pair<std::string, std::string>> moves;
    for (const auto& [k, e] : entries_) {
        std::string n;
        if (newKey(k, n)) moves.emplace_back(k, n);
    }
    for (const auto& [a, b] : moves) {
        Entry e = entries_[a];
        entries_.erase(a);
        const bool intoVault = VaultManager::isPrivatePath(b);
        if (!intoVault) entries_[b] = e;  // (a file that went into the vault is encrypted under a new name: forgotten)
        const auto j = jobs_.find(a);
        if (j != jobs_.end()) {
            if (!intoVault) jobs_[b] = j->second;
            jobs_.erase(j);
        }
        stamps_.erase(a);
        dirty_ = true;
        saveDueMs_ = steadyMs() + kSaveDelayMs;
    }
    cv_.notify_all();
}

void PictureOrientationService::post(Event e) {
    std::lock_guard<std::mutex> lk(mu_);
    events_.push_back(std::move(e));
}

bool PictureOrientationService::poll(Event& out) {
    std::lock_guard<std::mutex> lk(mu_);
    if (events_.empty()) return false;
    out = std::move(events_.front());
    events_.pop_front();
    return true;
}

// ---- the worker -----------------------------------------------------------------------------------------

void PictureOrientationService::loop() {
    for (;;) {
        std::unique_lock<std::mutex> lk(mu_);
        busy_ = false;
        cv_.notify_all();
        if (stop_.load()) return;
        const int64_t now = steadyMs();
        if (vaultWanted_) {
            vaultWanted_ = false;
            busy_ = true;
            lk.unlock();
            loadVaultStore();
            continue;
        }
        if (vaultDirty_ && now >= vaultSaveDueMs_) {
            busy_ = true;
            lk.unlock();
            saveVaultStore();
            continue;
        }
        std::string due;
        int64_t next = INT64_MAX;
        for (const auto& [path, at] : jobs_) {
            if (at <= now) {
                due = path;
                break;
            }
            next = std::min(next, at);
        }
        if (!due.empty()) {
            jobs_.erase(due);
            running_ = due;
            busy_ = true;
            lk.unlock();
            settle(due);
            std::lock_guard<std::mutex> done(mu_);
            running_.clear();
            continue;
        }
        if (dirty_ && now >= saveDueMs_) {
            busy_ = true;
            lk.unlock();
            savePublicStore();
            continue;
        }
        if (dirty_) next = std::min(next, saveDueMs_);
        if (vaultDirty_) next = std::min(next, vaultSaveDueMs_);
        if (next == INT64_MAX) cv_.wait(lk);
        else cv_.wait_for(lk, std::chrono::milliseconds(std::max<int64_t>(1, next - now)));
    }
}

// (mu_ held) A write ended without the file being changed (read-only, refused, failed): the turn stays in
// the player. If the picture was turned again meanwhile, that newer turn has not had its try yet.
void PictureOrientationService::settledWithoutWriteLocked(const std::string& path, Entry& entry, int writtenTarget) {
    if (entry.target == writtenTarget) {
        entry.pending = false;
        return;
    }
    entry.pending = true;
    scheduleLocked(path, kDebounceMs);
}

void PictureOrientationService::settle(const std::string& path) {
    Entry e;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = entries_.find(path);
        if (it == entries_.end()) return;
        e = it->second;
    }
    // A local file's size and date, when the frame thread could not know them.
    if (path[0] == '/' && (e.size < 0 || e.mtime < 0)) {
        struct stat st{};
        if (::stat(path.c_str(), &st) == 0) {
            std::lock_guard<std::mutex> lk(mu_);
            const auto it = entries_.find(path);
            if (it != entries_.end() && it->second.target == e.target) {
                if (it->second.size < 0) it->second.size = static_cast<long long>(st.st_size);
                if (it->second.mtime < 0) it->second.mtime = static_cast<long long>(st.st_mtim.tv_sec);
                e = it->second;
                dirty_ = true;
            }
        }
    }
    if (!e.pending) {
        std::lock_guard<std::mutex> lk(mu_);
        dirty_ = true;
        saveDueMs_ = steadyMs();
        return;
    }
    const OrientationWriteResult r =
        writePictureOrientation(path, e.target, e.size, e.mtime, [this] { return stop_.load(); });
    const char* what = "not written";
    Event ev;
    ev.path = path;
    ev.target = e.target;
    bool report = true;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = entries_.find(path);
        switch (r.status) {
            case OrientationWrite::Written:
            case OrientationWrite::NoChange:
                what = r.status == OrientationWrite::Written ? "written into the file" : "the file already has it";
                if (r.size >= 0) stamps_[path] = {r.size, r.mtime};
                ev.kind = EventKind::Written;
                ev.size = r.size;
                ev.mtime = r.mtime;
                if (it != entries_.end()) {
                    if (it->second.target == e.target) {
                        entries_.erase(it);
                    } else {
                        // Turned again meanwhile: the new turn is written next, against the file as it is now.
                        it->second.size = r.size;
                        it->second.mtime = r.mtime;
                        it->second.pending = true;
                        scheduleLocked(path, kDebounceMs);
                    }
                }
                break;
            case OrientationWrite::ReadOnly:
                what = "the file is read-only: kept in the player";
                ev.kind = EventKind::ReadOnly;
                if (it != entries_.end()) settledWithoutWriteLocked(path, it->second, e.target);
                break;
            case OrientationWrite::Refused:
            case OrientationWrite::Failed:
                what = "kept in the player";
                ev.kind = EventKind::Stored;
                if (it != entries_.end()) settledWithoutWriteLocked(path, it->second, e.target);
                break;
            case OrientationWrite::Changed:
                what = "the file changed: the turn is dropped";
                ev.kind = EventKind::Dropped;
                if (it != entries_.end() && it->second.target == e.target) entries_.erase(it);
                break;
            case OrientationWrite::Busy:
            case OrientationWrite::Network:
            case OrientationWrite::Login:
                what = "to be tried again later";
                report = false;
                if (!stop_.load() && it != entries_.end()) scheduleLocked(path, r.status == OrientationWrite::Busy ? 10000 : kRetryMs);
                break;
        }
        dirty_ = true;
        saveDueMs_ = steadyMs();
    }
    PIXELVR_LOG_INFO("Picture turn: %s (%s)", what, log::shown(VaultManager::forLog(path)).c_str());
    if (!r.stranded.empty()) {
        PIXELVR_LOG_WARN("Picture turn: the connection dropped while the file was replaced; the original is kept as %s",
                         log::shown(VaultManager::forLog(r.stranded)).c_str());
    }
    if (report) post(std::move(ev));
}

// ---- shutdown and tests ------------------------------------------------------------------------------------

void PictureOrientationService::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_.store(true);
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    // What the worker had not got to: saved now (an entry still waiting for its write stays pending and is
    // tried again at the next start).
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (dirty_) saveDueMs_ = 0;
    }
    savePublicStore();
    saveVaultStore();
}

bool PictureOrientationService::waitIdleForTest(int timeoutMs) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] {
        return !busy_ && jobs_.empty() && !dirty_ && !(vaultDirty_) && !vaultWanted_;
    });
}

bool PictureOrientationService::entryForTest(const std::string& path, Entry& out) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = entries_.find(path);
    if (it == entries_.end()) return false;
    out = it->second;
    return true;
}

std::size_t PictureOrientationService::vaultCountForTest() {
    std::lock_guard<std::mutex> lk(mu_);
    return vaultEntries_.size();
}

}  // namespace pixelvr
