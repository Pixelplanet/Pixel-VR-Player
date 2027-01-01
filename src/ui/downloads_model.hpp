#pragma once
// The Downloads list's pure state logic: what a folder job's row counts, what its files' rows say,
// and the flat row list (a job's row, then its files' rows while it is open). No rendering, no
// threads: the app builds the rows, the renderer draws them, and the tests check this header
// directly (tools/nettest/net_test.cpp).

#include "ui/browser.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace pixelvr::dlmodel {

// What a folder job's row counts: every file that was NOT stopped (a stopped file is passed over
// and leaves the count). `listed` is false while the file list is not known (the listing failed):
// the row then falls back to the job's byte progress as before.
struct FolderCount {
    int total = 0;      // files listed
    int done = 0;       // whole (also ones that were there before the run)
    int stopped = 0;
    int failed = 0;
    int paused = 0;
    int active = 0;     // being transferred now
    int waiting = 0;    // not started
    long long bytes = 0;      // done files' sizes, over the files not stopped
    long long totalBytes = 0; // all files not stopped
    bool listed = false;
};

inline FolderCount countFolder(const Browser::DownloadJob& job) {
    FolderCount c;
    if (!job.isDir || job.files.empty()) return c;
    c.listed = true;
    c.total = static_cast<int>(job.files.size());
    for (const Browser::DownloadFile& f : job.files) {
        switch (f.state) {
            case Browser::kFileDone: ++c.done; break;
            case Browser::kFileStopped: ++c.stopped; continue;  // (not counted)
            case Browser::kFileFailed: ++c.failed; break;
            case Browser::kFilePaused: ++c.paused; break;
            case Browser::kFileActive: ++c.active; break;
            default: ++c.waiting; break;
        }
        c.totalBytes += f.size;
        if (f.state == Browser::kFileDone) c.bytes += f.size;
    }
    return c;
}

// The byte total a folder row shows: the files that were not stopped (a stopped file is passed
// over), so the bar reaches 100%; the job's own total while the file list is not known.
inline long long folderRowTotal(const Browser::DownloadJob& job) {
    if (!job.isDir || job.files.empty()) return job.total;
    const FolderCount c = countFolder(job);
    return c.listed ? c.totalBytes : job.total;
}

// The folder row's own state while its job runs: 0 downloading, 5 paused (only paused files are
// left: the folder is paused, not done). Other states come from the job as before.
constexpr int kFolderDownloading = 0;
constexpr int kFolderPausedOnly = 5;

inline int folderRunState(const Browser::DownloadJob& job, const FolderCount& c, bool wholeFolderPaused) {
    if (job.state != 0) return job.state;
    if (wholeFolderPaused) return kFolderPausedOnly;
    // (Not while the folder is still being read: more files are coming.)
    if (!job.listing && c.listed && c.waiting == 0 && c.active == 0 && c.failed == 0 && c.paused > 0) return kFolderPausedOnly;
    return kFolderDownloading;
}

// True when only paused files are left in a running folder (its row says "Paused", and its Resume
// resumes the files rather than the whole transfer).
inline bool folderPausedOnly(const Browser::DownloadJob& job, bool wholeFolderPaused) {
    if (job.state != 0 || !job.isDir || job.files.empty()) return false;
    const FolderCount c = countFolder(job);
    return folderRunState(job, c, wholeFolderPaused) == kFolderPausedOnly;
}

// The folder row's detail line. "12 of 14 files" when the run ended with stopped files passed over;
// "Paused" when only paused files are left. While it runs the row keeps its byte progress (the file
// rows show the per-file states), so this returns "" then.
inline std::string folderDetail(const Browser::DownloadJob& job, const FolderCount& c, bool wholeFolderPaused) {
    if (job.state == 1 && c.listed && c.stopped > 0) {
        return std::to_string(c.done) + " of " + std::to_string(c.total) + " files";
    }
    if (job.state == 0 && c.listed && folderRunState(job, c, wholeFolderPaused) == kFolderPausedOnly) {
        return "Paused";
    }
    return "";
}

// A file row's shown name: the leaf, or the path inside the folder when it sits in a subfolder
// (two files with the same leaf in different subfolders must not look equal).
inline std::string fileDisplayName(const Browser::DownloadFile& f) {
    return f.rel.find('/') != std::string::npos ? f.rel : f.name;
}

// How far a file is (0 .. 1), for its row's progress bar; 0 while its size is unknown.
inline float fileProgress(const Browser::DownloadFile& f) {
    if (f.state == Browser::kFileDone) return 1.0f;
    return f.size > 0 ? std::clamp(static_cast<float>(static_cast<double>(f.bytes) / static_cast<double>(f.size)), 0.0f, 1.0f) : 0.0f;
}

// A file row's state text: Waiting, a percentage, Paused, Done, Stopped, Failed.
inline std::string fileStateText(const Browser::DownloadFile& f, long long liveBytes) {
    switch (f.state) {
        case Browser::kFileActive: {
            if (f.size > 0) {
                const long long pct = liveBytes * 100 / f.size;
                return std::to_string(pct > 100 ? 100 : pct) + "%";
            }
            return "Downloading";
        }
        case Browser::kFilePaused: return "Paused";
        case Browser::kFileDone: return "Done";
        case Browser::kFileStopped: return "Stopped";
        case Browser::kFileFailed: return "Failed";
        default: return f.resumeTurn > 0 ? "Next" : "Waiting";  // (resumed on its row: after the running one)
    }
}

// The stick as a wheel over the list: how many rows to scroll in this frame (positive: down), 0 mostly.
// From a light push (3 rows a second) to a full one (24, a folder of hundreds in a few seconds); the
// first row comes at once, `accum` keeps the part of a row between frames.
inline int wheelRows(float stickY, float dt, float& accum) {
    constexpr float kDead = 0.25f, kSlow = 3.0f, kFast = 24.0f;
    const float push = std::fabs(stickY);
    if (push < kDead) {
        accum = 0.0f;
        return 0;
    }
    const float dir = stickY > 0.0f ? -1.0f : 1.0f;  // push up = toward the top row
    const float f = std::clamp((push - kDead) / (1.0f - kDead), 0.0f, 1.0f);
    if (accum == 0.0f || accum * dir < 0.0f) accum = dir;  // (pushed just now, or the other way)
    else accum += dir * (kSlow + (kFast - kSlow) * f * f) * dt;
    const int rows = static_cast<int>(accum);
    accum -= static_cast<float>(rows);
    if (accum == 0.0f) accum = dir * 1e-4f;  // (still held: not "pushed just now" again)
    return rows;
}

// One row of the Downloads list: a job's own row (file = -1), or one of its files' rows.
struct Row {
    int job = -1;   // index into Browser::downloadJobs()
    int file = -1;  // index into the job's files (-1: the job's own row)
};

// What a pending close does in this frame.
//   active/queued: a transfer runs / waits in the queue.
//   storing: the vault is still encrypting a finished download (closing now would lose it).
//   jobOpen: a job's row still says downloading or queued — its thread may have ended between two
//            polls, so its result (done or failed) is not in the list yet.
//   failedNew: a job failed since the close was asked (an older failed row does not count).
//   playing: a video or music is on — a "Finish Downloads, Then Close" asks once more first; an
//            explicit "Close Now" (closeNow: it waits only for the storing) already decided.
enum class CloseStep { kWait, kClose, kFailed, kAskPlaying };

inline CloseStep closeStep(bool pending, bool closeNow, bool active, bool queued, bool storing, bool jobOpen,
                           bool failedNew, bool playing) {
    if (!pending) return CloseStep::kWait;
    if (active || queued || storing || jobOpen) return CloseStep::kWait;
    if (failedNew) return CloseStep::kFailed;
    if (playing && !closeNow) return CloseStep::kAskPlaying;
    return CloseStep::kClose;
}

// The plain Stop question's answer ("Yes, Stop"): stop now, or ask again — files may have finished
// while the question was open, and its text said what is downloaded is deleted. `keeps` is what the
// question promised (the folder was there before: finished files stay either way).
enum class StopPlainStep { kStop, kAskAgain };

inline StopPlainStep stopPlainStep(bool keeps, bool isDir, int finishedWrittenNow) {
    if (!keeps && isDir && finishedWrittenNow > 0) return StopPlainStep::kAskAgain;
    return StopPlainStep::kStop;
}

// Whether a job's row offers Retry. A failed one always (it never settled: its whole files are
// still there, so the retry fetches only what is missing). A stopped one — or a finished folder
// with files passed over — only when none of its files were stored in the vault: there a retry
// cannot tell what is missing and would fetch everything again, into the vault a second time.
// (A stopped job that never settled — a single file, a folder with nothing whole left, a share
// that moved into the vault meanwhile — retries, to where the share belongs now.)
inline bool jobRetryable(const Browser::DownloadJob& j) {
    if (j.state == 2) return true;
    if (j.vaultStored) return false;
    return j.state == 3 || (j.state == 1 && j.isDir && j.filesStopped > 0);
}

// A name as a question shows it: cut to `max` bytes so the sentence after it still fits at every
// text size (a long name would push the part that says what happens to the files off the panel).
// Never mid-character: a cut landing on a UTF-8 continuation byte backs off to the character's
// first byte (a half-cut ü would show as Ã).
inline std::string fitName(const std::string& name, std::size_t max = 30) {
    if (name.size() <= max) return name;
    std::size_t cut = max - 1;
    while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80) --cut;
    return name.substr(0, cut) + "~";
}

// The rows as they are shown, in order: every job, then its files while it is open.
// `expanded(job)` says whether job `job`'s files are shown. File rows exist only for folder jobs
// whose list is known (or still landing); a failed listing shows no file rows.
template <typename Expanded>
std::vector<Row> buildRows(const std::vector<Browser::DownloadJob>& jobs, Expanded expanded) {
    std::vector<Row> rows;
    rows.reserve(jobs.size() * 2);
    for (int j = 0; j < static_cast<int>(jobs.size()); ++j) {
        rows.push_back({j, -1});
        const Browser::DownloadJob& job = jobs[static_cast<std::size_t>(j)];
        if (!job.isDir || job.listFailed || job.files.empty()) continue;
        if (!expanded(j)) continue;
        for (int f = 0; f < static_cast<int>(job.files.size()); ++f) rows.push_back({j, f});
    }
    return rows;
}

}  // namespace pixelvr::dlmodel
