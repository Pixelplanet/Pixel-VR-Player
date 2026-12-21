// Checks the video decoder choice and the hardware-error fallback (src/media/decoder_policy.hpp):
// VP9 size cut-off and switches, the error counter (3 within 2 s), one fallback per open, the per-file
// hardware ban, and the minimum gap between hardware opens. Headless, no FFmpeg needed for these.
// With a file argument it also opens the file with the MediaEngine and checks the decoder it got
// (on a build without the V4L2 decoders that is always software) and that it plays.
// Development tool, never released. Exit code 0 = all checks passed.
//
//   decoder_policy_test            the pure checks
//   decoder_policy_test <video>    also: open + play 1.5 s through the MediaEngine
//   decoder_policy_test <video> "(sw)"   also: the codec name must contain that (VP9 <= 1080p: "(sw)")
// (The fallback's wiring in the decode thread needs a V4L2 decoder that errors: see the headset check
// in docs/deploy-to-steam-frame.md; the policy it relies on is covered above.)

#include "media/decoder_policy.hpp"
#include "media/keyframe_feed.hpp"

#ifdef PIXELVR_HAVE_MEDIA
#include "media/media_engine.hpp"
#include <chrono>
#include <thread>
#endif

#include <cstdio>
#include <string>
#include <vector>

using namespace pixelvr;
using namespace pixelvr::decoder_policy;

namespace {

int failures = 0;
int checks = 0;

void expect(const char* what, bool got, bool want) {
    ++checks;
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: got %d, want %d\n", what, got, want);
}

void expectInt(const char* what, long long got, long long want) {
    ++checks;
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: got %lld, want %lld\n", what, got, want);
}

}  // namespace

int main(int argc, char** argv) {
    // ---- VP9 by size ------------------------------------------------------------------------------
    expect("vp9 1280x720 sw", vp9InSoftware(1280, 720), true);   // the owner's clip
    expect("vp9 782x720 sw", vp9InSoftware(782, 720), true);     // the owner's other clip
    expect("vp9 1920x1080 sw", vp9InSoftware(1920, 1080), true);
    expect("vp9 1920x1088 sw", vp9InSoftware(1920, 1088), true);
    expect("vp9 1080x1920 portrait sw", vp9InSoftware(1080, 1920), true);
    expect("vp9 640x360 sw", vp9InSoftware(640, 360), true);
    expect("vp9 2560x1440 hw", vp9InSoftware(2560, 1440), false);
    expect("vp9 3840x2160 hw", vp9InSoftware(3840, 2160), false);
    expect("vp9 7680x3840 hw", vp9InSoftware(7680, 3840), false);
    expect("vp9 1920x1090 hw (one row over)", vp9InSoftware(1920, 1090), false);
    expect("vp9 force hw small", vp9InSoftware(1280, 720, Vp9Switch::ForceHardware), false);
    expect("vp9 force sw big", vp9InSoftware(7680, 3840, Vp9Switch::ForceSoftware), true);
    expect("vp9 auto = default", vp9InSoftware(1280, 720, Vp9Switch::Auto), true);

    // ---- switches (PIXELVR_VP9_SW / PIXELVR_VP9_HW) -------------------------------------------------
    expect("env none", vp9SwitchFromEnv(nullptr, nullptr) == Vp9Switch::Auto, true);
    expect("env empty", vp9SwitchFromEnv("", "") == Vp9Switch::Auto, true);
    expect("env 0", vp9SwitchFromEnv("0", "0") == Vp9Switch::Auto, true);
    expect("env sw", vp9SwitchFromEnv("1", nullptr) == Vp9Switch::ForceSoftware, true);
    expect("env hw", vp9SwitchFromEnv(nullptr, "1") == Vp9Switch::ForceHardware, true);
    expect("env both: software wins", vp9SwitchFromEnv("1", "1") == Vp9Switch::ForceSoftware, true);
    expect("env sw=0 hw=1", vp9SwitchFromEnv("0", "1") == Vp9Switch::ForceHardware, true);

    // ---- error window: 3 within 2 s ---------------------------------------------------------------
    {
        DecodeErrorWindow w;
        expect("2 errors: no", w.record(0) || w.record(100), false);
        expect("3rd within 2 s: yes", w.record(1900), true);
    }
    {
        DecodeErrorWindow w;  // exactly 2000 ms apart counts, 2001 does not
        w.record(0);
        w.record(1000);
        expect("3 errors spanning exactly 2000 ms", w.record(2000), true);
        DecodeErrorWindow v;
        v.record(0);
        v.record(1000);
        expect("3 errors spanning 2001 ms", v.record(2001), false);
    }
    {
        DecodeErrorWindow w;  // the owner's pattern: bursts of 3-5 every ~1.5 s, a burst in a few ms
        w.record(0);
        w.record(3);
        expect("burst: third error of a burst", w.record(8), true);
    }
    {
        DecodeErrorWindow w;  // a slow trickle (one per 1.5 s) never trips: it is the burst that counts
        bool any = false;
        for (int i = 0; i < 20; ++i) any = any || w.record(i * 1500);
        expect("slow trickle never trips", any, false);
    }
    {
        DecodeErrorWindow w;  // slides: only the last three count, and they span 4600 ms
        w.record(0);
        w.record(500);
        w.record(5000);
        expect("old errors do not add up with new ones", w.record(5100), false);
        expect("...but three new ones do", w.record(5200), true);
    }
    {
        DecodeErrorWindow w;
        w.record(0);
        w.record(10);
        w.reset();
        expect("reset forgets", w.record(20), false);
    }

    // ---- fallback: once per open, hardware only ---------------------------------------------------
    {
        HwErrorFallback f;
        f.startOpen();
        expect("software decoder errors never fall back", f.onDecodeError(false, 0) || f.onDecodeError(false, 1) ||
                                                             f.onDecodeError(false, 2) || f.onDecodeError(false, 3),
               false);
        expect("(and did not use the window up)", f.onDecodeError(true, 10) || f.onDecodeError(true, 11), false);
        expect("hardware: third error trips", f.onDecodeError(true, 12), true);
        expect("done", f.done(), true);
        expect("not again in this open", f.onDecodeError(true, 13) || f.onDecodeError(true, 14) ||
                                             f.onDecodeError(true, 15) || f.onDecodeError(true, 16),
               false);
        f.startOpen();  // the next open of the engine starts over
        expect("new open: window empty", f.onDecodeError(true, 1000) || f.onDecodeError(true, 1001), false);
        expect("new open: trips again", f.onDecodeError(true, 1002), true);
    }

    // ---- per-file ban -----------------------------------------------------------------------------
    {
        HwBanList b;
        expect("not banned", b.banned("/videos/a.webm"), false);
        b.ban("/videos/a.webm");
        expect("banned", b.banned("/videos/a.webm"), true);
        expect("another file is not", b.banned("/videos/b.webm"), false);
        expect("another folder is not", b.banned("/other/a.webm"), false);
        b.clear();
        expect("cleared", b.banned("/videos/a.webm"), false);
    }

    // ---- minimum time between hardware opens ------------------------------------------------------
    {
        HwOpenGate g;
        expectInt("first open: no wait", g.waitMs(0), 0);
        g.noteOpen(10000);
        expectInt("right after: full gap", g.waitMs(10000), kMinHardwareOpenGapMs);
        expectInt("500 ms later", g.waitMs(10500), kMinHardwareOpenGapMs - 500);
        expectInt("at the gap", g.waitMs(10000 + kMinHardwareOpenGapMs), 0);
        expectInt("long after", g.waitMs(60000), 0);
        g.noteOpen(60000);
        expectInt("the new open counts", g.waitMs(60100), kMinHardwareOpenGapMs - 100);
    }
    {
        // Two openers at the same moment: only the first goes ahead at once.
        HwOpenGate g;
        expectInt("reserve: first goes at once", g.reserve(1000), 0);
        expectInt("reserve: second waits the gap", g.reserve(1000), kMinHardwareOpenGapMs);
        expectInt("reserve: third waits two gaps", g.reserve(1000), 2 * kMinHardwareOpenGapMs);
        expectInt("reserve: after both", g.reserve(1000 + 3 * kMinHardwareOpenGapMs), 0);
        expectInt("reserve counts as an open", g.waitMs(1000 + 3 * kMinHardwareOpenGapMs + 100), kMinHardwareOpenGapMs - 100);
    }
    {
        HwOpenGate g;
        g.noteOpen(1000);
        expect("step resume waits for the hardware gap", g.tryReserve(1001), false);
        expect("step resume can reserve once the gap expires", g.tryReserve(1000 + kMinHardwareOpenGapMs), true);
        expect("another step resume cannot reserve at the same time", g.tryReserve(1000 + kMinHardwareOpenGapMs), false);
    }
    // ---- a seek starts a new stretch (what the decode loop does after every seek) -------------------
    {
        HwErrorFallback f;
        f.startOpen();
        expect("seek: error 1", f.onDecodeError(true, 0), false);
        expect("seek: error 2", f.onDecodeError(true, 100), false);
        f.resetWindow();  // the user seeks
        expect("seek: first error of the new stretch", f.onDecodeError(true, 500), false);
        expect("seek: second of the new stretch", f.onDecodeError(true, 600), false);
        expect("seek: third of the new stretch trips", f.onDecodeError(true, 700), true);
        f.resetWindow();  // after the fallback's own seek
        expect("seek: once per open still", f.onDecodeError(true, 800) || f.onDecodeError(true, 810) || f.onDecodeError(true, 820), false);
    }

    // ---- live scrub: which path, when the hardware session gives up --------------------------------
    {
        ScrubHwConditions ok;
        ok.hardwareSession = true;
        expect("scrub: a hardware session takes previews", scrubHwRefusal(ok) == nullptr, true);
        const auto refused = [&](void (*set)(ScrubHwConditions&)) {
            ScrubHwConditions c = ok;
            set(c);
            return scrubHwRefusal(c) != nullptr;
        };
        expect("scrub: software decode -> cpu", refused([](ScrubHwConditions& c) { c.hardwareSession = false; }), true);
        expect("scrub: forced software", refused([](ScrubHwConditions& c) { c.forcedSoftware = true; }), true);
        expect("scrub: FS3D -> cpu", refused([](ScrubHwConditions& c) { c.frameSequential = true; }), true);
        expect("scrub: drained at the end -> cpu", refused([](ScrubHwConditions& c) { c.drainedAtEnd = true; }), true);
        expect("scrub: failing session -> cpu", refused([](ScrubHwConditions& c) { c.failing = true; }), true);
        expect("scrub: resume running -> cpu", refused([](ScrubHwConditions& c) { c.resumePending = true; }), true);
        expect("scrub: banned file -> cpu", refused([](ScrubHwConditions& c) { c.bannedForFile = true; }), true);
        expect("scrub: http -> cpu", refused([](ScrubHwConditions& c) { c.httpStream = true; }), true);
        expect("scrub: no index -> cpu", refused([](ScrubHwConditions& c) { c.indexed = false; }), true);
        expect("scrub: no picture -> cpu", refused([](ScrubHwConditions& c) { c.primed = false; }), true);
        expect("scrub: seek pending -> cpu", refused([](ScrubHwConditions& c) { c.seekPending = true; }), true);

        ScrubHwOutcome good;
        good.frame = true;
        good.waitMs = 40;
        expect("scrub: a picture in 40 ms keeps the hardware", scrubHwTrips(good), false);
        ScrubHwOutcome o = good;
        o.frame = false;
        expect("scrub: no picture trips", scrubHwTrips(o), true);
        o = good;
        o.errors = 1;
        expect("scrub: one error trips (any hardware error)", scrubHwTrips(o), true);
        o = good;
        o.pollErrs = 1;
        expect("scrub: a POLLERR trips", scrubHwTrips(o), true);
        o = good;
        o.waitMs = kScrubHwNoFrameMs + 1;
        expect("scrub: a late picture trips", scrubHwTrips(o), true);
        expect("scrub: push wait 1080p < 4K < 8K",
               scrubHwPushWaitMs(1920ll * 1080) < scrubHwPushWaitMs(3840ll * 2160) &&
                   scrubHwPushWaitMs(3840ll * 2160) < scrubHwPushWaitMs(8192ll * 4096),
               true);
        expect("scrub: push wait below the give-up time", scrubHwPushWaitMs(8192ll * 4096) * (kScrubHwMaxPushes + 1) < kScrubHwNoFrameMs, true);
    }

    // ---- live scrub: the keyframe packet with an end-of-sequence NAL unit ---------------------------
    {
        using namespace pixelvr::keyframe_feed;
        const uint8_t avcC[] = {1, 0x64, 0, 0x28, 0xff, 0xe1, 0, 0};
        const uint8_t avcC2[] = {1, 0x64, 0, 0x28, 0xfd, 0xe1, 0, 0};
        std::vector<uint8_t> hvcC(23, 0);
        hvcC[0] = 1;
        hvcC[21] = 0x0f;
        const uint8_t annexB[] = {0, 0, 0, 1, 0x67, 0x64};
        expectInt("feed: avcC length 4", nalLengthSize(Codec::H264, avcC, sizeof(avcC)), 4);
        expectInt("feed: avcC length 2", nalLengthSize(Codec::H264, avcC2, sizeof(avcC2)), 2);
        expectInt("feed: hvcC length 4", nalLengthSize(Codec::Hevc, hvcC.data(), hvcC.size()), 4);
        expectInt("feed: Annex B extradata", nalLengthSize(Codec::H264, annexB, sizeof(annexB)), 0);
        expectInt("feed: no extradata", nalLengthSize(Codec::Hevc, nullptr, 0), 0);
        expectInt("feed: short hvcC", nalLengthSize(Codec::Hevc, hvcC.data(), 10), -1);
        expectInt("feed: other codec", nalLengthSize(Codec::Other, avcC, sizeof(avcC)), -1);

        // H.264, 4-byte lengths: SEI (6) + IDR slice (5).
        const std::vector<uint8_t> idr = {0, 0, 0, 2, 0x06, 0x05, 0, 0, 0, 3, 0x65, 0x88, 0x84};
        const std::vector<uint8_t> pSlice = {0, 0, 0, 3, 0x41, 0x9a, 0x00};
        std::vector<uint8_t> out;
        expect("feed: H.264 IDR starts a sequence", startsSequence(Codec::H264, 4, idr.data(), idr.size()), true);
        expect("feed: H.264 P slice does not", startsSequence(Codec::H264, 4, pSlice.data(), pSlice.size()), false);
        expect("feed: EOS appended to the IDR", withEndOfSequence(Codec::H264, 4, idr.data(), idr.size(), out), true);
        std::vector<uint8_t> want = idr;
        want.insert(want.end(), {0, 0, 0, 1, 0x0a});
        expect("feed: H.264 EOS bytes (length 1, type 10)", out == want, true);
        out.clear();
        expect("feed: no EOS after a P slice", withEndOfSequence(Codec::H264, 4, pSlice.data(), pSlice.size(), out) || !out.empty(), false);
        const std::vector<uint8_t> broken = {0, 0, 0, 9, 0x65, 0x88};
        expect("feed: a malformed packet gets nothing", withEndOfSequence(Codec::H264, 4, broken.data(), broken.size(), out), false);

        // HEVC, 4-byte lengths: CRA (21) keyframe; a TRAIL_R (1) picture.
        const std::vector<uint8_t> cra = {0, 0, 0, 3, 0x2a, 0x01, 0xaf};
        const std::vector<uint8_t> trail = {0, 0, 0, 3, 0x02, 0x01, 0xd0};
        expect("feed: HEVC CRA starts a sequence", startsSequence(Codec::Hevc, 4, cra.data(), cra.size()), true);
        expect("feed: HEVC TRAIL does not", startsSequence(Codec::Hevc, 4, trail.data(), trail.size()), false);
        expect("feed: EOS appended to the CRA", withEndOfSequence(Codec::Hevc, 4, cra.data(), cra.size(), out), true);
        want = cra;
        want.insert(want.end(), {0, 0, 0, 2, 0x48, 0x01});
        expect("feed: HEVC EOS bytes (length 2, type 36)", out == want, true);

        // Annex B (MPEG-TS style): IDR (type 19) with VPS before it.
        const std::vector<uint8_t> annexIdr = {0, 0, 0, 1, 0x40, 0x01, 0x0c, 0, 0, 1, 0x26, 0x01, 0xaf};
        expect("feed: Annex B HEVC IDR", withEndOfSequence(Codec::Hevc, 0, annexIdr.data(), annexIdr.size(), out), true);
        want = annexIdr;
        want.insert(want.end(), {0, 0, 0, 1, 0x48, 0x01});
        expect("feed: Annex B EOS with a start code", out == want, true);
        expect("feed: never for other codecs", withEndOfSequence(Codec::Other, 4, cra.data(), cra.size(), out), false);

        // The index's last entry: only near the end (a fragmented MP4 indexes fragments as they are read).
        expect("index: an inner entry is trusted", indexEntryTrusted(false, 0, 0, 0), true);
        expect("index: last entry near the end is trusted", indexEntryTrusted(true, 395, 400, 10), true);
        expect("index: last entry far from the end is not", indexEntryTrusted(true, 50, 400, 10), false);
        expect("index: last entry, unknown length: not", indexEntryTrusted(true, 50, 0, 10), false);
    }

#ifdef PIXELVR_HAVE_MEDIA
    if (argc > 1) {
        MediaEngine e;
        if (!e.open(argv[1])) {
            ++failures;
            std::printf("FAIL open: %s\n", e.lastError().c_str());
        } else {
            e.setMuted(true);
            e.setPaused(false);
            const std::string codec = e.codecName();
            std::printf("opened %dx%d with %s\n", e.width(), e.height(), codec.c_str());
            // Second argument: what the codec name must contain ("(sw)", "v4l2m2m", ...). Without it the
            // check only says it is one of the two.
            if (argc > 2) {
                expect("the expected decoder", codec.find(argv[2]) != std::string::npos, true);
            } else {
                expect("a software or a V4L2 decoder", codec.find("(sw)") != std::string::npos ||
                           codec.find("v4l2m2m") != std::string::npos,
                       true);
            }
            VideoFrame f;  // (the decoder is paced to its consumer: take the frames as a screen would)
            int shown = 0;
            uint64_t lastSerial = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1500)) {
                if (e.latestFrame(f) && f.serial != lastSerial) {
                    lastSerial = f.serial;
                    ++shown;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
            std::printf("position %.2f s, %d frames shown\n", e.position(), shown);
            expect("it plays", shown > 10 && e.position() > 0.5, true);
            e.close();
        }
    }
#else
    (void)argc;
    (void)argv;
#endif

    std::printf("%d checks, %d failed\n", checks, failures);
    std::printf(failures == 0 ? "ALL OK\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
