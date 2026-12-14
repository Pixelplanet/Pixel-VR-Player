#pragma once
// 180 / 360 naming rules for video files (docs/PICTURE_VIEWER.md "Play Folder": a VR video is not offered
// a folder playlist). Names only, never URLs' query strings; the app also checks remembered formats and
// thumbnail metadata. Header-only so tools/picture_test can exercise the same rules.

#include <cctype>
#include <string>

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

// Returns true if filename or path patterns indicate VR180 projection
inline bool is_vr180_text(const std::string& lower) {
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

// The name-only part of "this is a 180 / 360 video" (Play Folder's "Only Flat / VR Videos", the VR card crop).
inline bool vrNameIsImmersive(const std::string& fileName) {
    const std::string lower = to_lower(fileName);
    return is_vr180_text(lower) || is_vr360_text(lower);
}

}  // namespace pixelvr
