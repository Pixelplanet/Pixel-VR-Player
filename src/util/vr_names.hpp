#pragma once
// 180 / 360 naming rules for video files (docs/PICTURE_VIEWER.md "Play Folder": a VR video is not offered
// a folder playlist). Names only, never URLs' query strings; the app also checks remembered formats and
// thumbnail metadata. Header-only so tools/picture_test can exercise the same rules.

#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

namespace pixelvr {

inline std::string to_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline bool contains(const std::string& s, const char* token) {
    return s.find(token) != std::string::npos;
}

// True if `needle` appears not immediately preceded or followed by a digit, so a marker like
// "360" matches but a resolution like "3600" (or "3600p") does not.
inline bool contains_num(const std::string& s, const char* needle) {
    const std::string n = needle;
    std::size_t pos = 0;
    while ((pos = s.find(n, pos)) != std::string::npos) {
        const bool prevDigit = (pos > 0 && s[pos - 1] >= '0' && s[pos - 1] <= '9');
        const std::size_t after = pos + n.size();
        const bool nextDigit = (after < s.size() && s[after] >= '0' && s[after] <= '9');
        if (!prevDigit && !nextDigit) return true;
        pos = (after > pos ? after : pos + 1);
    }
    return false;
}

// Percent-decoded (%XX), for an http address's path: the name arrives encoded there. A local
// file's name keeps its percent signs (they are ordinary name characters there).
inline std::string percentDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

// The fisheye / lens words of docs/VR_FISHEYE.md section 3, matched on whole words of the file name
// only (the last path part, no query string; words are maximal runs of letters and digits, lower-cased),
// so "defisheye" or "rf520" do not count and a folder of that name says nothing about the file.
// Returns the angle in degrees across the eye's picture (180, 190, 200, 220), 0 when the name has no
// lens word. A lens word wins over "180" / "VR180" in the same name (one library server appends
// "_180_180x180_3dh_LR" to its fisheye files). "alpha" marks a passthrough mask in the corners; it says
// nothing about the angle and is deliberately not a lens word here (the fisheye mapping already draws
// only inside the circle). An http(s) address loses its query string and is percent-decoded first; a
// local path keeps both ('?' and '%' are ordinary characters in a file name), so a '?' in a folder or
// file name hides nothing.
inline int lensFromName(const std::string& fileName) {
    std::string name = fileName;
    const std::string lower = to_lower(name);
    const bool http = lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0;
    if (http) {  // the query string is not part of the name (cut before the last path part: a
        const std::size_t q = name.find('?');  // query can hold slashes)
        if (q != std::string::npos) name.resize(q);
    }
    const std::size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (http) name = percentDecode(name);
    std::vector<std::string> words;
    std::string cur;
    for (char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')) {
            cur += static_cast<char>(std::tolower(u));
        } else if (!cur.empty()) {
            words.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty()) words.push_back(cur);
    const auto angleOf = [](const std::string& w) -> int {
        if (w == "190" || w == "200" || w == "220") return std::atoi(w.c_str());
        return 0;
    };
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::string& w = words[i];
        if (w == "fisheye") {
            // "fisheye_190" / "190_fisheye": the angle word right next to it.
            if (i + 1 < words.size() && angleOf(words[i + 1]) > 0) return angleOf(words[i + 1]);
            if (i > 0 && angleOf(words[i - 1]) > 0) return angleOf(words[i - 1]);
            return 180;
        }
        if (w == "fisheye190" || w == "190fisheye") return 190;
        if (w == "fisheye200" || w == "200fisheye") return 200;
        if (w == "fisheye220" || w == "220fisheye") return 220;
        if (w == "f180" || w == "180f") return 180;
        if (w == "rf52") return 190;
        if (w == "mkx200") return 200;
        if (w == "mkx220" || w == "mkx22") return 220;
        if (w == "vrca220") return 220;
    }
    return 0;
}

// Returns true if filename or path patterns indicate VR180 projection
inline bool is_vr180_text(const std::string& lower) {
    if (lensFromName(lower) > 0) return true;  // a lens word: immersive, and not a 360
    if (contains(lower, "vr180") || contains(lower, "180vr") ||
        contains(lower, "180x180") || contains(lower, "fisheye") ||
        contains_num(lower, "180")) {
        return true;
    }

    // VR resolution tokens commonly used for VR180 dual fisheye (vertical resolution or full frame)
    const bool hasVrRes = contains_num(lower, "3600") || contains(lower, "3600p") ||
                          contains(lower, "-3600") || contains(lower, "_3600") || contains(lower, ".3600") ||
                          contains_num(lower, "2880") || contains(lower, "2880p") ||
                          contains(lower, "-2880") || contains(lower, "_2880") || contains(lower, ".2880") ||
                          contains_num(lower, "2700") || contains(lower, "2700p") ||
                          contains(lower, "-2700") || contains(lower, "_2700") || contains(lower, ".2700") ||
                          contains_num(lower, "3000") || contains(lower, "3000p") ||
                          contains_num(lower, "5400") || contains(lower, "5400p") ||
                          contains_num(lower, "5760") || contains(lower, "5760p") ||
                          contains(lower, "7200x3600") || contains(lower, "5760x2880") ||
                          contains(lower, "5400x2700") || contains(lower, "6000x3000");

    // Well-known VR video studios / naming patterns
    const bool hasVrStudio = contains(lower, "wvr") || contains(lower, "wankz") ||
                             contains(lower, "czechvr") || contains(lower, "vrhush") ||
                             contains(lower, "vrbangers") || contains(lower, "realjamvr") ||
                             contains(lower, "badoinkvr") || contains(lower, "badoink") ||
                             contains(lower, "milfvr") || contains(lower, "povr") ||
                             contains(lower, "vrcosplay") || contains(lower, "vrsmash") ||
                             contains(lower, "vrconk") || contains(lower, "slr_") ||
                             contains(lower, "slr-") || contains(lower, "_slr_") ||
                             contains(lower, "-slr-") || contains(lower, ".slr.") ||
                             contains(lower, "swallowvr") || contains(lower, "stripzvr") ||
                             contains(lower, "twistysvr") || contains(lower, "vrphoria") ||
                             contains(lower, "kinkvr") || contains(lower, "lustreality") ||
                             contains(lower, "joymiivr") || contains(lower, "naughtyamericavr");

    const bool hasGenericVr = contains(lower, "_vr_") || contains(lower, "-vr-") ||
                              contains(lower, ".vr.") || contains(lower, " vr ");

    // Check if filename explicitly says 360 (which overrides VR studio / VR generic marker)
    const bool isExplicit360 = contains_num(lower, "360") || contains(lower, "equirect") ||
                               contains(lower, "vr360") || contains(lower, "360vr") ||
                               contains(lower, "360x180");

    if (!isExplicit360 && (hasVrRes || hasVrStudio || (hasGenericVr && (hasVrRes || contains(lower, "3d") || contains(lower, "sbs"))))) {
        return true;
    }

    return false;
}

inline bool is_vr360_text(const std::string& lower) {
    if (lensFromName(lower) > 0) return false;  // a lens word wins over a 360 word in the same name
    if (contains(lower, "vr180") || contains(lower, "180vr") ||
        contains(lower, "180x180") || contains(lower, "fisheye") ||
        contains_num(lower, "180")) {
        return false;
    }
    if (contains_num(lower, "360") || contains(lower, "equirect") ||
        contains(lower, "vr360") || contains(lower, "360vr") ||
        contains(lower, "360x180") || contains(lower, "sphere")) {
        return true;
    }
    return false;
}

// Two views side by side (`stereo` 1: the file or its picture says so), each nearly square, in a frame at least
// 2600 high: VR180, whatever the name says (6144x3344 for one). A flat 3D film has eyes of 4:3 or wider, or
// squeezed ones in a 16:9 (1.78) or wider frame, which is not made that high.
inline bool vr180PairShape(int w, int h, int stereo) {
    if (stereo != 1 || h < 2600) return false;
    const float ar = static_cast<float>(w) / static_cast<float>(h);
    return ar >= 1.80f && ar <= 2.20f;
}

// The name-only part of "this is a 180 / 360 video" (Play Folder's "Only Flat / VR Videos", the VR card crop).
inline bool vrNameIsImmersive(const std::string& fileName) {
    const std::string lower = to_lower(fileName);
    return is_vr180_text(lower) || is_vr360_text(lower);
}

}  // namespace pixelvr
