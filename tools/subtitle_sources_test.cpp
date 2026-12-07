// Subtitle files of an encrypted vault video, without the player and without the real vault:
//   subtitle_sources_test <folder with one video and its subtitle files> <empty work folder> [--expect <text>]
// (two FOLDERS, not two files; the subtitle files are named like the video: clip.mp4 + clip.srt / clip.de.vtt.
// tools/pool/subtitle_check.sh makes the media and runs the variants: LF / CRLF / BOM .srt, .vtt, .ass.)
// Encrypts copies of the folder's files into the work folder with a throwaway key (random names on
// disk, the real names inside), opens the encrypted video, lets subsources::findNextTo find and decrypt
// its subtitle files in memory, adds them to the engine and looks for the first entry of each.
// Exit code 0 when every found file showed something (and, with --expect, when the first line contains <text>).
// With libass built in, a text track is drawn as a picture: subtitleAt() then says nothing unless asked
// with evenIfDrawn, and the picture comes from libass's worker (it must be waited for). Both are checked.
#include "app/vault_crypto.hpp"
#include "media/media_engine.hpp"
#include "media/subtitle_sources.hpp"

#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    using namespace pixelvr;
    // --next-to <video on a network share>: only the lookup (how many subtitle files, their sizes; no
    // names). Exit code 0 when there is at least one.
    if (argc == 3 && std::string(argv[1]) == "--next-to") {
        const auto found = subsources::findNextTo(argv[2]);
        std::printf("%d subtitle file(s):", static_cast<int>(found.size()));
        for (const SubtitleSource& s : found) {
            const size_t dot = s.fileName.find_last_of('.');
            std::printf(" %s %zu bytes [%s];", dot == std::string::npos ? "?" : s.fileName.c_str() + dot,
                        s.data ? s.data->size() : 0, s.language.c_str());
        }
        std::printf("\n");
        return found.empty() ? 1 : 0;
    }
    std::string expect;
    if (argc == 5 && std::string(argv[3]) == "--expect") expect = argv[4];
    else if (argc != 3) argc = 0;
    if (argc < 3) {
        std::fprintf(stderr, "usage: subtitle_sources_test <folder> <work folder> [--expect <text>] | --next-to <video on a share>\n");
        return 2;
    }
    const fs::path src(argv[1]), work = fs::absolute(argv[2]);  // (the lookup wants a full path, as the player has)
    std::error_code ec;
    fs::create_directories(work, ec);
    uint8_t key[32];
    std::random_device rd;
    for (uint8_t& b : key) b = static_cast<uint8_t>(rd());
    vaultcrypto::setKey(key);

    std::string video;
    std::vector<std::string> made;
    for (const auto& e : fs::directory_iterator(src, ec)) {
        if (!e.is_regular_file()) continue;
        std::string out, err;
        if (!vaultcrypto::encryptFile(e.path().string(), work.string(), out, err)) {
            std::fprintf(stderr, "encrypt failed: %s\n", err.c_str());
            return 2;
        }
        made.push_back(out);
        std::string ext = e.path().extension().string();
        if (ext == ".mkv" || ext == ".mp4" || ext == ".ts") video = out;
    }
    int result = 1;
    if (video.empty()) {
        std::fprintf(stderr, "no video (.mkv .mp4 .ts) in the folder\n");
    } else {
        MediaEngine media;
        if (!media.open(video)) {
            std::fprintf(stderr, "open failed: %s\n", media.lastError().c_str());
        } else {
            std::printf("opened the encrypted video: %dx%d %.1f s, %d track(s) of its own\n", media.width(), media.height(),
                        media.duration(), static_cast<int>(media.subtitleStreams().size()));
            const auto found = subsources::findNextTo(video);
            std::printf("found %d subtitle file(s) next to it\n", static_cast<int>(found.size()));
            int shown = 0;
            for (const SubtitleSource& s : found) {
                MediaEngine::StreamInfo info;
                info.label = s.label;
                info.language = s.language;
                info.flags = s.flags;
                info.title = s.fileName;
                const int index = media.addSubtitleData(info, s.fileName, s.data);
                media.setSubtitleStream(index);
                std::string first, pictureText;
                double at = -1.0, pictureAt = -1.0;
                const double end = 3600.0;  // (a test file may be shorter than its subtitle files)
                for (double t = 0.0; t < end && at < 0.0; t += 0.25) {
                    std::string text;
                    media.subtitleAt(t, text, true);  // (true: the entries themselves, also when libass draws the track)
                    if (!text.empty()) {
                        first = text;
                        at = t;
                    }
                }
                // With libass the same entry must also come out as a picture (true: wait for its worker; asked
                // without, the first answers are empty). Looked for at that moment only.
                if (at >= 0.0) {
                    if (const auto pic = media.subtitlePictureAt(at, true)) {
                        pictureText = "picture " + std::to_string(pic->w) + "x" + std::to_string(pic->h);
                        pictureAt = at;
                    }
                }
                if (at < 0.0) {  // picture subtitles (.sup) have no text
                    for (double t = 0.0; t < end && at < 0.0; t += 0.25) {
                        if (const auto pic = media.subtitlePictureAt(t, true)) {
                            first = pictureText = "picture " + std::to_string(pic->w) + "x" + std::to_string(pic->h);
                            at = pictureAt = t;
                        }
                    }
                }
                for (char& c : first) {
                    if (c == '\n') c = '|';
                }
                std::printf("  %s  [%s] %s flags %d  %zu bytes -> track %d (selected %d), first entry at %.2f s: %s; %s\n",
                            s.fileName.c_str(), s.language.c_str(), s.label.c_str(), s.flags, s.data ? s.data->size() : 0,
                            index, media.subtitleStream(), at, at < 0.0 ? "(nothing)" : first.c_str(),
                            pictureAt < 0.0 ? "no picture (no libass, or a track libass does not draw)" : pictureText.c_str());
                // (a picture has no text to compare: an .ass file libass reads itself, or a .sup)
                if (!expect.empty() && at >= 0.0 && first.rfind("picture", 0) != 0 && first.find(expect) == std::string::npos) {
                    std::printf("  expected \"%s\" in the first entry\n", expect.c_str());
                    at = -1.0;
                }
                if (at >= 0.0) ++shown;
            }
            media.close();
            result = (!found.empty() && shown == static_cast<int>(found.size())) ? 0 : 1;
        }
    }
    for (const std::string& f : made) fs::remove(f, ec);
    vaultcrypto::clearKey();
    std::printf("%s\n", result == 0 ? "PASS" : "FAIL");
    return result;
}
