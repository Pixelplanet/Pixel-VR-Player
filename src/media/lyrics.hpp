#pragma once
// Lyrics for a music track (MU1 stage 6): embedded tag text (ID3 USLT, Vorbis
// LYRICS / UNSYNCEDLYRICS, read through FFmpeg's metadata) and a sidecar .lrc
// next to the track. The LRC parser here is pure code (headless-tested); all
// file and network reads live in lyrics.cpp and run on worker threads only.

#include <functional>
#include <string>
#include <vector>

namespace pixelvr {

// One timed lyric line (an LRC [mm:ss.xx] stamp).
struct LyricLine {
    double time = 0.0;  // seconds, after the [offset:] tag is applied
    std::string text;
};

// The lyrics of one track: timed lines (synced) or a plain unsynced block.
struct LyricsData {
    bool available = false;
    bool synced = false;
    std::vector<LyricLine> lines;  // synced: sorted by time
    std::string plain;             // unsynced text (empty when synced)
};

// Parses LRC text: [mm:ss.xx] / [mm:ss.xxx] / [mm:ss] stamps (several per line
// give the same text several times), a global [offset:+/-ms] tag, and [ti:]/[ar:]
// style metadata tags (ignored). Lines without a stamp are unsynced text: kept
// whole when no stamped line exists, else appended to the previous line.
LyricsData parseLrc(const std::string& text);

// Embedded tag text: parsed as LRC when it carries timestamps, else an unsynced
// plain block. Empty text -> not available.
LyricsData lyricsFromText(const std::string& text);

// Index of the line sounding at `posSec` (the last line at or before it), or -1
// (unsynced, or before the first stamp).
int activeLyricLine(const LyricsData& d, double posSec);

// The sidecar <track>.lrc next to the track (same base name, matched
// case-insensitively in the folder listing). Local folders and smb:// sftp://
// dav(s):// shares through the remote layer; the folder listing is cached per
// session (a missing file is not re-looked-up every track). Private / vault
// paths and http(s) are refused. `cancelled` aborts a remote lookup (nothing is
// cached then). Worker thread only.
std::string sidecarLrcPath(const std::string& trackPath,
                           const std::function<bool()>& cancelled = {});

// Reads a small text file whole (local, or a share through the remote layer with
// small reads). False on failure or when refused (private / vault / http(s)).
// Worker thread only.
bool readSmallTextFile(const std::string& path, std::string& out,
                       size_t maxBytes = 256 * 1024,
                       const std::function<bool()>& cancelled = {});

// Test hook: drops the session caches (folder listings, lookups).
void clearLyricsCaches();

}  // namespace pixelvr
