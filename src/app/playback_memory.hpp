#pragma once

#include <functional>
#include <string>
#include <unordered_map>

#include "util/lens_shape.hpp"

namespace pixelvr {

// Remembers, per media file, where playback stopped and any projection/stereo
// format the viewer picked by hand, so reopening a file resumes there in the
// right format. Stored as a small tab-separated file next to the settings.
// Callers must not record hidden-vault paths (nothing about them is persisted).
class PlaybackMemory {
public:
    static constexpr int kNoSubtitleChoice = -2;  // nothing picked by hand: the preferred-subtitles setting decides
    struct Entry {
        double position = 0.0;  // seconds; 0 = start from the beginning
        // Counted from the first picture (since 1.31; stored as a "p" after the number, which older versions
        // skip). Without it: on the file's own clock, which starts elsewhere in TV recordings.
        bool fromFirstPicture = false;
        // Where to go on in a file whose own clock starts at `clockStart` (MediaEngine::ownClockStart).
        double resumeAt(double clockStart) const {
            return fromFirstPicture ? position : position > clockStart ? position - clockStart : 0.0;
        }
        int projection = -1;    // -1 = auto-detect, else ProjectionMode index
        int stereo = -1;        // -1 = auto-detect, else StereoMode index
        // The lens of a hand-picked immersive format (projection 2): a fisheye and its angle.
        // Stored inside the projection field ("2f190"), never as its own field; a plain equirect
        // choice stores "2" and reads back with the default lens. Wide equirect spans come from
        // the file's metadata only and are not stored.
        LensShape lens;
        long long touched = 0;  // unix seconds of the last update (for pruning)
        std::string fingerprint;  // file identity, so renamed / moved files are found again
        int subtitle = kNoSubtitleChoice;  // the subtitle track picked by hand: a track index, -1 = off by hand
        bool swapEyes = false;  // its two views are stored the wrong way round (whatever the format is)
        bool keepEyes = false;  // the file says so itself, but the viewer switched the swap off
    };

    // Size plus a hash of the start and end of a local file (empty for
    // network paths): stays the same when the file is renamed or moved.
    static std::string fingerprintOf(const std::string& path);

    void load();
    // Writes the file if anything changed since the last save.
    void save();

    // By path; else by fingerprint (a renamed file: the entry moves to `path`).
    const Entry* find(const std::string& path, const std::string& fingerprint = {});
    // Records the playback position; positions near the start or the end are
    // cleared so a finished file starts over next time.
    void setPosition(const std::string& path, double position, double duration, const std::string& fingerprint = {});
    void setFormat(const std::string& path, int projection, int stereo, const LensShape& lens = LensShape{},
                   const std::string& fingerprint = {});
    // `fileSays`: the file itself says that its views are the wrong way round (off is a choice then, too).
    void setSwapEyes(const std::string& path, bool on, const std::string& fingerprint = {}, bool fileSays = false);
    // The subtitle track picked by hand in the track list (-1 = switched off by hand).
    void setSubtitle(const std::string& path, int track, const std::string& fingerprint = {});
    // Drops what is known about `path` and everything under it (e.g. moved into the vault).
    void forgetUnder(const std::string& path);
    // Drops what is known about every path `match` says yes to (e.g. a share that became a vault share).
    void forgetIf(const std::function<bool(const std::string&)>& match);

private:
    Entry& touch(const std::string& path);

    std::unordered_map<std::string, Entry> entries_;
    bool dirty_ = false;
};

}  // namespace pixelvr
