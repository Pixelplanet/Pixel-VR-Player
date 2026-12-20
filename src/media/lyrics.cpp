#include "media/lyrics.hpp"

#include "media/folder_scan.hpp"
#include "media/media_engine.hpp"  // openRemoteMedia
#include "net/remote_fs.hpp"
#include "util/logging.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace pixelvr {
namespace {

std::string lowerAscii(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// A [mm:ss.xx] stamp at `pos` (pointing at '['): returns the time in seconds and
// advances `pos` past ']'. False when the bracket is not a timestamp.
bool parseStamp(const std::string& s, std::size_t& pos, double& outSec) {
    const std::size_t start = pos;
    ++pos;  // '['
    const std::size_t digitsStart = pos;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    if (pos == digitsStart || pos >= s.size() || s[pos] != ':') { pos = start; return false; }
    const int minutes = std::atoi(s.substr(digitsStart, pos - digitsStart).c_str());
    ++pos;  // ':'
    const std::size_t secStart = pos;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    if (pos == secStart) { pos = start; return false; }
    const int seconds = std::atoi(s.substr(secStart, pos - secStart).c_str());
    double frac = 0.0;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        const std::size_t fracStart = pos;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        const std::size_t n = pos - fracStart;
        if (n == 0) { pos = start; return false; }
        // Two digits are centiseconds, three milliseconds (longer: truncated).
        const std::string f = s.substr(fracStart, std::min<std::size_t>(n, 3));
        frac = std::atoi(f.c_str()) / (f.size() == 2 ? 100.0 : f.size() == 3 ? 1000.0 : 10.0);
    }
    if (pos >= s.size() || s[pos] != ']') { pos = start; return false; }
    ++pos;  // ']'
    outSec = minutes * 60.0 + seconds + frac;
    return true;
}

// [offset:+/-ms] anywhere in the text (the first one wins).
double parseOffsetMs(const std::string& text) {
    std::size_t p = text.find("[offset:");
    if (p == std::string::npos) {
        // case-insensitive search
        const std::string low = lowerAscii(text);
        p = low.find("[offset:");
    }
    if (p == std::string::npos) return 0.0;
    p += 8;
    const std::size_t end = text.find(']', p);
    if (end == std::string::npos) return 0.0;
    return std::atof(text.substr(p, end - p).c_str());
}

bool isMetadataTag(const std::string& tagLower) {
    // [ti:] [ar:] [al:] [by:] [length:] [re:] [ve:] [offset:] (offset handled separately)
    static const char* const kTags[] = {"ti", "ar", "al", "by", "length", "re", "ve", "offset", "language"};
    for (const char* t : kTags) {
        if (tagLower == t) return true;
    }
    return false;
}

// Strips a leading UTF-8 BOM and normalises line endings ("\r\n" and a lone "\r" become "\n"):
// sidecar files come from many editors and players, and a BOM before the first stamp or
// CR-only endings would otherwise hide the first line / merge the whole file into one line.
std::string normalizeLyricText(const std::string& text) {
    std::size_t start = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        start = 3;
    }
    std::string out;
    out.reserve(text.size() - start);
    for (std::size_t i = start; i < text.size(); ++i) {
        if (text[i] == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            out.push_back('\n');
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

}  // namespace

LyricsData parseLrc(const std::string& text) {
    const std::string norm = normalizeLyricText(text);
    LyricsData out;
    // Display time = stamp - offset: a positive [offset:] shows the lines earlier, the common
    // LRC convention (e.g. kfstorm/LrcParser, used by several desktop players, subtracts it).
    const double offsetSec = parseOffsetMs(norm) / 1000.0;
    std::vector<LyricLine> lines;
    std::string plain;
    bool anyStamp = false;

    std::size_t pos = 0;
    while (pos < norm.size()) {
        const std::size_t nl = norm.find('\n', pos);
        const std::string raw = norm.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? norm.size() : nl + 1;
        std::string line = raw;

        // Collect the stamps at the start of the line (after any indent: hand-edited files).
        std::vector<double> stamps;
        std::size_t p = 0;
        while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
        while (p < line.size() && line[p] == '[') {
            const std::size_t close = line.find(']', p);
            if (close == std::string::npos) break;
            const std::string tag = lowerAscii(line.substr(p + 1, close - p - 1));
            const std::string key = tag.substr(0, tag.find(':'));
            if (isMetadataTag(key)) { p = close + 1; continue; }
            std::size_t sp = p;
            double sec = 0.0;
            if (parseStamp(line, sp, sec) && sp == close + 1) {
                stamps.push_back(sec - offsetSec);
                anyStamp = true;
                p = sp;
                continue;
            }
            break;  // a bracket that is neither a stamp nor a known tag: text begins here
        }
        const std::string body = trim(line.substr(p));
        if (!stamps.empty()) {
            for (double t : stamps) lines.push_back({t, body});
        } else if (!body.empty()) {
            if (!plain.empty()) plain += '\n';
            plain += body;
        }
    }

    if (anyStamp) {
        std::stable_sort(lines.begin(), lines.end(),
                         [](const LyricLine& a, const LyricLine& b) { return a.time < b.time; });
        // Unstamped lines ride along as plain text only when there are no stamps at all.
        out.available = !lines.empty();
        out.synced = out.available;
        out.lines = std::move(lines);
        if (!out.available && !plain.empty()) {
            out.available = true;
            out.plain = plain;
        }
        return out;
    }
    out.available = !plain.empty();
    out.plain = plain;
    return out;
}

LyricsData lyricsFromText(const std::string& text) {
    const std::string t = trim(normalizeLyricText(text));
    if (t.empty()) return {};
    // LRC when a timestamp bracket appears at a line start.
    std::size_t pos = 0;
    while (pos < t.size()) {
        while (pos < t.size() && (t[pos] == ' ' || t[pos] == '\t')) ++pos;  // (an indented line)
        if (pos < t.size() && t[pos] == '[') {
            std::size_t sp = pos;
            double sec = 0.0;
            if (parseStamp(t, sp, sec)) return parseLrc(t);
        }
        const std::size_t nl = t.find('\n', pos);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    LyricsData out;
    out.available = true;
    out.plain = t;
    return out;
}

int activeLyricLine(const LyricsData& d, double posSec) {
    if (!d.synced || d.lines.empty()) return -1;
    // Last line at or before the position (lines are sorted).
    int lo = 0, hi = static_cast<int>(d.lines.size()) - 1, best = -1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (d.lines[static_cast<size_t>(mid)].time <= posSec + 1e-6) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

std::string sidecarLrcPath(const std::string& trackPath, const std::function<bool()>& cancelled) {
    if (mediaPathPrivate(trackPath)) return {};
    const std::string folder = folderOfPath(trackPath);
    if (folder.empty()) return {};
    std::string base = std::filesystem::path(trackPath).filename().string();
    const std::size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base.resize(dot);
    if (base.empty()) return {};
    const std::string name = findInFolder(folder, {lowerAscii(base) + ".lrc"}, cancelled);
    if (name.empty()) return {};
    return folder + "/" + name;
}

bool readSmallTextFile(const std::string& path, std::string& out, size_t maxBytes,
                       const std::function<bool()>& cancelled) {
    out.clear();
    if (mediaPathPrivate(path)) return false;
    if (cancelled && cancelled()) return false;
    if (isRemotePath(path)) {
        std::string err;
        std::unique_ptr<RemoteFile> file = openRemoteMedia(path, err, /*smallReads=*/true, cancelled);
        if (!file) return false;
        netplay::Waiting w;  // our reads count as network activity, so other background work yields
        char buf[8192];
        while (out.size() < maxBytes) {
            if (cancelled && cancelled()) return false;
            const int want = static_cast<int>(std::min(sizeof(buf), maxBytes - out.size()));
            const int got = file->read(reinterpret_cast<uint8_t*>(buf), want);
            if (got < 0) return false;
            if (got == 0) break;
            out.append(buf, static_cast<size_t>(got));
        }
        return !out.empty();
    }
    if (path.empty() || path[0] != '/') return false;
    // A regular file only: a FIFO (or a device) named *.lrc would block this worker on open.
    std::error_code ec;
    const bool regular = std::filesystem::is_regular_file(std::filesystem::path(path), ec);
    if (ec || !regular) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    // At most maxBytes, read as it comes: slurping the whole file first let a huge .lrc eat
    // memory and time on the open worker.
    std::string data;
    char buf[8192];
    while (data.size() < maxBytes) {
        if (cancelled && cancelled()) return false;
        const std::size_t want = std::min(sizeof(buf), maxBytes - data.size());
        in.read(buf, static_cast<std::streamsize>(want));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        data.append(buf, static_cast<std::size_t>(got));
    }
    out = std::move(data);
    return !out.empty();
}

void clearLyricsCaches() { clearFolderScanCache(); }

}  // namespace pixelvr
