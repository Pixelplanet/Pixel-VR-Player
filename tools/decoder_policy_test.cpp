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
#include "media/step_stock.hpp"
#include "media/step_window.hpp"

#ifdef PIXELVR_HAVE_MEDIA
#include "media/media_engine.hpp"
#include <chrono>
#endif

#include <cstdio>
#include <string>
#include <thread>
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
    // ---- interlaced H.264 goes to the software decoder (section 8) -----------------------------------
    // Decided from the sequence parameters before a decoder is opened (src/media/h264_sps.hpp); the
    // hardware decoder is never opened to find out. The SPS parsing itself is checked in
    // tools/deinterlace_test.cpp.
    expect("h264 interlaced 1080i sw", h264InterlacedInSoftware(true, 1920, 1080), true);
    expect("h264 interlaced 1920x1088 sw", h264InterlacedInSoftware(true, 1920, 1088), true);
    expect("h264 interlaced 576i sw", h264InterlacedInSoftware(true, 720, 576), true);
    expect("h264 interlaced 480i sw", h264InterlacedInSoftware(true, 720, 480), true);
    expect("h264 interlaced portrait sw", h264InterlacedInSoftware(true, 1080, 1920), true);
    expect("h264 interlaced one row over 1088 keeps hw", h264InterlacedInSoftware(true, 1920, 1090), false);
    expect("h264 interlaced 4K keeps hw", h264InterlacedInSoftware(true, 3840, 2160), false);
    expect("h264 progressive keeps its decoder", h264InterlacedInSoftware(false, 1920, 1080), false);
    expect("h264 progressive 4K keeps its decoder", h264InterlacedInSoftware(false, 3840, 2160), false);
    expect("h264 unknown size keeps its decoder", h264InterlacedInSoftware(true, 0, 0), false);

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
        // Two openers at the same moment: only the first goes ahead at once; one that gives up leaves no trace.
        HwOpenGate g;
        expect("gate: the first goes at once", g.tryReserve(1000), true);
        expect("gate: the second does not", g.tryReserve(1000), false);
        expectInt("gate: nothing booked for it", g.waitMs(1000), kMinHardwareOpenGapMs);
        // Another screen's short loop notes an open every second: a waiting open goes ahead once it is overdue, two
        // of them still one after the other.
        bool early = false;
        for (int64_t t = 2000; t <= 9000; t += 1000) g.noteOpen(t), early = early || g.tryReserve(t + 900);
        expect("gate: held up by a short loop", early, false);
        expect("gate: until it is overdue", g.tryReserve(9900, true), true);
        expect("gate: a second overdue one waits for the first", g.tryReserve(9950, true), false);
        expect("gate: then it goes too", g.tryReserve(9900 + kMinHardwareOpenGapMs, true), true);
    }
    // ---- dropping an open for another file ---------------------------------------------------------
    {
        OpenClaim c;
        expect("claim: an open nobody announced is not dropped", c.withdraw(), false);
        expect("claim: it gets its decoder", c.claimDecoder(), true);
        c.begin();
        expect("claim: dropped while it reads", c.withdraw(), true);
        expect("claim: then no decoder is opened", c.claimDecoder(), false);
        expect("claim: dropped stays dropped", c.withdraw(), true);
        c.begin();
        expect("claim: the next open gets its decoder", c.claimDecoder(), true);
        expect("claim: from there on it is not dropped", c.withdraw(), false);
        expect("claim: a retry of its decoder goes on", c.claimDecoder(), true);
        int both = 0, none = 0;
        for (int i = 0; i < 2000; ++i) {
            c.begin();
            bool dropped = false;
            std::thread t([&] { dropped = c.withdraw(); });
            const bool decoder = c.claimDecoder();
            t.join();
            both += dropped && decoder ? 1 : 0;
            none += !dropped && !decoder ? 1 : 0;
        }
        expectInt("claim: never both at once", both, 0);
        expectInt("claim: always one of them", none, 0);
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

    // ---- frame steps on the hardware session: which pause steps there, the breaker, deadlines, pacing ----
    {
        StepHwConditions ok;
        ok.hardwareSession = true;
        expect("step: a plain hardware session steps there", stepHwRefusal(ok) == nullptr, true);
        const auto refused = [&](void (*set)(StepHwConditions&)) {
            StepHwConditions c = ok;
            set(c);
            return stepHwRefusal(c) != nullptr;
        };
        expect("step: software decode -> cpu", refused([](StepHwConditions& c) { c.hardwareSession = false; }), true);
        expect("step: forced software", refused([](StepHwConditions& c) { c.forcedSoftware = true; }), true);
        expect("step: FS3D -> cpu", refused([](StepHwConditions& c) { c.frameSequential = true; }), true);
        expect("step: VP9 -> cpu", refused([](StepHwConditions& c) { c.codecSupported = false; }), true);
        expect("step: pause already in software", refused([](StepHwConditions& c) { c.needsSoftware = true; }), true);
        expect("step: banned file -> cpu", refused([](StepHwConditions& c) { c.bannedForFile = true; }), true);
        expect("step: drained at the end -> cpu", refused([](StepHwConditions& c) { c.drainedAtEnd = true; }), true);
        expect("step: failing session -> cpu", refused([](StepHwConditions& c) { c.failing = true; }), true);
        expect("step: resume running -> cpu", refused([](StepHwConditions& c) { c.resumePending = true; }), true);
        expect("step: http -> cpu", refused([](StepHwConditions& c) { c.httpStream = true; }), true);
        expect("step: no index (MPEG-TS) -> cpu", refused([](StepHwConditions& c) { c.indexed = false; }), true);
        expect("step: no picture -> cpu", refused([](StepHwConditions& c) { c.primed = false; }), true);
        expect("step: seek pending -> cpu", refused([](StepHwConditions& c) { c.seekPending = true; }), true);

        StepHwOutcome good;
        good.answered = true;
        good.elapsedMs = 100;
        good.deadlineMs = 600;
        expect("step: an answer in time keeps the hardware", stepHwTrips(good), false);
        StepHwOutcome o = good;
        o.answered = false;
        o.edge = true;
        expect("step: the clip's edge is no trip", stepHwTrips(o), false);
        o.edge = false;
        expect("step: no answer trips", stepHwTrips(o), true);
        o = good;
        o.errors = 1;
        expect("step: one error trips", stepHwTrips(o), true);
        o = good;
        o.pollErrs = 1;
        expect("step: a POLLERR trips", stepHwTrips(o), true);
        o = good;
        o.outOfOrder = true;
        expect("step: out of order trips", stepHwTrips(o), true);
        o = good;
        o.elapsedMs = 601;
        expect("step: late trips", stepHwTrips(o), true);
        expect("step: deadline grows with packets", stepHwDeadlineMs(3840ll * 2160, 100) > stepHwDeadlineMs(3840ll * 2160, 10), true);
        expect("step: deadline 1080p < 4K < 8K per packet",
               stepHwDeadlineMs(1920ll * 1080, 50) < stepHwDeadlineMs(3840ll * 2160, 50) &&
                   stepHwDeadlineMs(3840ll * 2160, 50) < stepHwDeadlineMs(8192ll * 4096, 50),
               true);
        expectInt("step: deadline capped at 20 s", static_cast<int>(stepHwDeadlineMs(8192ll * 4096, 100000)), 20000);
        expectInt("step: no packets: the base", static_cast<int>(stepHwDeadlineMs(1920ll * 1080, 0)), 600);
        expect("step: pacing counts in the deadline", stepHwDeadlineMs(3840ll * 2160, 10, 500) == stepHwDeadlineMs(3840ll * 2160, 10) + 500, true);
        expectInt("step: no budget, no pacing", static_cast<int>(stepHwSendIntervalUs(3840ll * 2160, 0.0)), 0);
        expectInt("step: 4K at 0.5 Gpx/s: 16.6 ms apart", static_cast<int>(stepHwSendIntervalUs(3840ll * 2160, 0.5e9)), 16588);
        expect("step: a tiny budget is raised to the minimum",
               stepHwSendIntervalUs(3840ll * 2160, 1.0) == stepHwSendIntervalUs(3840ll * 2160, kStepHwMinBudget), true);
    }

    // ---- Play after hardware steps: on the same session, or by a seek ---------------------------------
    {
        StepResumeConditions ok;  // 100 shown, 101..104 in the window, the session gave out up to 104
        ok.enabled = true;
        ok.sessionUsable = ok.continuous = true;
        ok.shown = 100;
        ok.chainEnd = ok.lastOut = 104;
        ok.maxBehind = 24;
        const auto with = [&](auto set) {
            StepResumeConditions c = ok;
            set(c);
            return stepResumeRefusal(c) == nullptr;
        };
        using C = StepResumeConditions;
        expect("play: goes on", with([](C&) {}), true);
        expect("play: nothing after the shown one yet", with([](C& c) { c.chainEnd = c.lastOut = c.shown; }), true);
        expect("play: the session is behind the window", with([](C& c) { c.lastOut = 101; }), true);
        expect("play: a little behind the shown picture", with([](C& c) { c.lastOut = 80; }), true);
        expect("play: too far behind", with([](C& c) { c.lastOut = 75; }), false);
        expect("play: a picture after the shown one was let go", with([](C& c) { c.chainEnd = 102; }), false);
        expect("play: switched off", with([](C& c) { c.enabled = false; }), false);
        expect("play: the session was given up or drained", with([](C& c) { c.sessionUsable = false; }), false);
        expect("play: a jump that was cut short", with([](C& c) { c.continuous = false; }), false);
        expect("play: the file's end was read", with([](C& c) { c.demuxAtEnd = true; }), false);
        expect("play: sound not kept", with([](C& c) { c.soundKept = false; }), false);
        const auto restarts = [&](auto set) {
            StepResumeConditions c = ok;
            set(c);
            return stepResumeRestarts(c);
        };
        expect("play: nothing to start again", restarts([](C&) {}), false);
        expect("play: the session elsewhere: the GOP again", restarts([](C& c) { c.lastOut = 10; }) && restarts([](C& c) { c.continuous = false; }) &&
                                                                 restarts([](C& c) { c.lastOut = 200; }) && restarts([](C& c) { c.soundKept = false; }), true);
        expect("play: not for a session that cannot go on", restarts([](C& c) { c.sessionUsable = c.continuous = false; }) ||
                                                                restarts([](C& c) { c.enabled = false; }) || restarts([](C& c) { c.demuxAtEnd = true; }), false);
    }

    // ---- frame steps: keyframe kinds a jump may land on ----------------------------------------------
    {
        using namespace pixelvr::keyframe_feed;
        // H.264, 4-byte lengths: SPS (7) + PPS (8) + IDR slice (5); a non-IDR I slice (1) with SEI (6).
        const std::vector<uint8_t> idr = {0, 0, 0, 2, 0x67, 0x64, 0, 0, 0, 2, 0x68, 0xee, 0, 0, 0, 3, 0x65, 0x88, 0x84};
        const std::vector<uint8_t> rp = {0, 0, 0, 2, 0x06, 0x06, 0, 0, 0, 3, 0x41, 0x9a, 0x00};
        expect("kind: H.264 IDR", keyframeKind(Codec::H264, 4, idr.data(), idr.size()) == KeyframeKind::Idr, true);
        expect("kind: H.264 recovery-point I", keyframeKind(Codec::H264, 4, rp.data(), rp.size()) == KeyframeKind::NonIdrI, true);
        expect("kind: H.264 IDR jumpable", hwJumpable(KeyframeKind::Idr), true);
        expect("kind: H.264 non-IDR I not jumpable", hwJumpable(KeyframeKind::NonIdrI), false);
        // HEVC, 4-byte lengths: VPS (32) + IDR_N_LP (20); IDR_W_RADL (19); CRA (21); BLA_W_LP (16); BLA_N_LP (18).
        const auto hevc = [](uint8_t type) {
            return std::vector<uint8_t>{0, 0, 0, 2, 0x40, 0x01, 0, 0, 0, 3, static_cast<uint8_t>(type << 1), 0x01, 0xaf};
        };
        const auto kindOf = [](const std::vector<uint8_t>& v) { return keyframeKind(Codec::Hevc, 4, v.data(), v.size()); };
        expect("kind: HEVC IDR_N_LP", kindOf(hevc(20)) == KeyframeKind::Idr, true);
        expect("kind: HEVC IDR_W_RADL", kindOf(hevc(19)) == KeyframeKind::Idr, true);
        expect("kind: HEVC CRA", kindOf(hevc(21)) == KeyframeKind::Cra, true);
        expect("kind: HEVC BLA_W_LP counts as CRA (RASL)", kindOf(hevc(16)) == KeyframeKind::Cra, true);
        expect("kind: HEVC BLA_N_LP", kindOf(hevc(18)) == KeyframeKind::Bla, true);
        expect("kind: HEVC TRAIL is unknown", kindOf(hevc(1)) == KeyframeKind::Unknown, true);
        expect("kind: CRA not jumpable", hwJumpable(KeyframeKind::Cra), false);
        expect("kind: CRA jumpable when open GOPs are on", hwJumpable(KeyframeKind::Cra, true), true);
        expect("kind: H.264 recovery point never", hwJumpable(KeyframeKind::NonIdrI, true), false);
        expect("kind: BLA jumpable", hwJumpable(KeyframeKind::Bla), true);
        expect("kind: AV1 key jumpable", hwJumpable(KeyframeKind::Av1Key), true);
        expect("kind: unknown not jumpable", hwJumpable(KeyframeKind::Unknown), false);
        // Annex B framing (MPEG-TS style): VPS + CRA.
        const std::vector<uint8_t> annexCra = {0, 0, 0, 1, 0x40, 0x01, 0x0c, 0, 0, 1, 0x2a, 0x01, 0xaf};
        expect("kind: Annex B HEVC CRA", keyframeKind(Codec::Hevc, 0, annexCra.data(), annexCra.size()) == KeyframeKind::Cra, true);
        const std::vector<uint8_t> annexIdr = {0, 0, 0, 1, 0x67, 0x64, 0, 0, 1, 0x65, 0x88};
        expect("kind: Annex B H.264 IDR", keyframeKind(Codec::H264, 0, annexIdr.data(), annexIdr.size()) == KeyframeKind::Idr, true);
        const std::vector<uint8_t> broken = {0, 0, 0, 9, 0x65, 0x88};
        expect("kind: malformed is unknown", keyframeKind(Codec::H264, 4, broken.data(), broken.size()) == KeyframeKind::Unknown, true);
        expect("kind: other codec is unknown", keyframeKind(Codec::Other, 4, idr.data(), idr.size()) == KeyframeKind::Unknown, true);
        expect("rasl: RASL_N", isRasl(Codec::Hevc, 4, hevc(8).data(), hevc(8).size()), true);
        expect("rasl: RASL_R", isRasl(Codec::Hevc, 4, hevc(9).data(), hevc(9).size()), true);
        expect("rasl: RADL is not", isRasl(Codec::Hevc, 4, hevc(7).data(), hevc(7).size()), false);
        expect("rasl: malformed is not", isRasl(Codec::Hevc, 4, broken.data(), broken.size()), false);
        // Phase 1b: an end-of-sequence unit before a CRA, in its own framing.
        std::vector<uint8_t> out;
        const auto cra = hevc(21);
        expect("leading EOS before a CRA", withLeadingEndOfSequence(Codec::Hevc, 4, cra.data(), cra.size(), out), true);
        std::vector<uint8_t> want = {0, 0, 0, 2, 0x48, 0x01};
        want.insert(want.end(), cra.begin(), cra.end());
        expect("leading EOS bytes (length 2, type 36) then the CRA", out == want, true);
        expect("leading EOS Annex B", withLeadingEndOfSequence(Codec::Hevc, 0, annexCra.data(), annexCra.size(), out), true);
        want = {0, 0, 0, 1, 0x48, 0x01};
        want.insert(want.end(), annexCra.begin(), annexCra.end());
        expect("leading EOS Annex B bytes", out == want, true);
        out = {7};
        expect("no leading EOS before a TRAIL", withLeadingEndOfSequence(Codec::Hevc, 4, hevc(1).data(), hevc(1).size(), out), false);
        expect("(out untouched)", out.size() == 1 && out[0] == 7, true);
    }

    // ---- frame steps: the window of decoded pictures ---------------------------------------------------
    {
        using W = StepWindow<int>;
        const int64_t none = W::kNone;
        W w(4);
        // A run 10, 11, 12, 13 (each linked to the one before), cursor 12.
        expect("window: insert", w.insert(10, none, 100, 12), true);
        expect("window: insert linked", w.insert(11, 10, 110, 12) && w.insert(12, 11, 120, 12) && w.insert(13, 12, 130, 12), true);
        expectInt("window: four", static_cast<int>(w.size()), 4);
        expect("window: before(12) = 11", w.neighbourBefore(12) != nullptr && w.neighbourBefore(12)->pts == 11, true);
        expect("window: after(12) = 13", w.neighbourAfter(12) != nullptr && w.neighbourAfter(12)->value == 130, true);
        expect("window: the run's first has no neighbour before", w.neighbourBefore(10) == nullptr, true);
        expect("window: nothing after the newest", w.neighbourAfter(13) == nullptr, true);
        expect("window: a picture not held has no neighbour before", w.neighbourBefore(14) == nullptr, true);
        // Duplicate timestamp: the first stays (and takes a link it lacked).
        expect("window: duplicate refused", w.insert(12, 11, 999, 12), false);
        expectInt("window: the first stays", w.find(12)->value, 120);
        expect("window: link taken over", w.insert(10, 9, 0, 12) == false && w.find(10)->prev == 9, true);
        // Full: the one farthest from the cursor goes (10, distance 2; 13 is 1 away).
        expect("window: a fifth evicts the farthest", w.insert(14, 13, 140, 12), false);  // (14 is as far as 10, later: it goes)
        expect("window: 10 stays on a tie with the later one", w.find(10) != nullptr && w.find(14) == nullptr, true);
        expect("window: a nearer one evicts", w.insert(14, 13, 140, 13), true);
        expect("window: 10 went", w.find(10) == nullptr && w.find(14) != nullptr, true);
        expect("window: wouldKeep matches", w.wouldKeep(9, 13) == false && w.wouldKeep(15, 14) == true, true);
        // A gap: 20 not linked to 14, so no step across it.
        W g(8);
        g.insert(14, 13, 1, 20);
        g.insert(20, none, 2, 20);
        g.insert(21, 20, 3, 20);
        expect("window: no answer across a gap (back)", g.neighbourBefore(20) == nullptr, true);
        expect("window: no answer across a gap (forward)", g.neighbourAfter(14) == nullptr, true);
        expect("window: inside a run", g.neighbourBefore(21) != nullptr && g.neighbourBefore(21)->pts == 20, true);
        // Out-of-order inserts end up sorted.
        W s(14);
        for (const int64_t t : {50, 30, 40, 10, 20}) s.insert(t, none, static_cast<int>(t), 30);
        bool sorted = true;
        for (size_t i = 1; i < s.entries().size(); ++i) sorted = sorted && s.entries()[i - 1].pts < s.entries()[i].pts;
        expect("window: sorted", sorted && s.size() == 5, true);
        expect("window: before / after", s.before(30)->pts == 20 && s.after(30)->pts == 40 && s.before(10) == nullptr && s.after(50) == nullptr, true);
        // Capacity 1 (AV1 8K 10-bit): the newest nearest picture.
        W one(1);
        one.insert(5, none, 5, 9);
        expect("window(1): a nearer one replaces", one.insert(8, 5, 8, 9) && one.size() == 1 && one.find(8) != nullptr, true);
        expect("window(1): a farther one is not kept", one.insert(6, 5, 6, 9), false);
        // Shrinking evicts around the cursor; capacity 0 means 1.
        W shrink(14);
        for (int64_t t = 0; t < 14; ++t) shrink.insert(t, t == 0 ? none : t - 1, 0, 13);
        shrink.setCapacity(3, 13);
        expect("window: shrink keeps the nearest", shrink.size() == 3 && shrink.find(11) && shrink.find(12) && shrink.find(13), true);
        W zero(0);
        expectInt("window: capacity at least 1", static_cast<int>(zero.capacity()), 1);
        // A backward scan with the cursor on the answer keeps the pictures before it (a hold back hits).
        W back(3);
        int64_t prev = none;
        for (int64_t t = 100; t <= 109; ++t) {
            back.insert(t, prev, 0, 109);
            prev = t;
        }
        expect("window: backward scan keeps the answer and two before",
               back.find(107) && back.find(108) && back.find(109) && back.find(106) == nullptr, true);
        // (A later picture would push out the earliest: the engine does not keep pictures after a backward
        // step's answer once the window is full, so a hold back keeps hitting.)
        expect("window: a later picture is nearer than the earliest", back.wouldKeep(110, 109), true);
        expect("window: the hold's next back step is a hit", back.neighbourBefore(109) && back.neighbourBefore(108), true);
        // Runs, and a link learnt later.
        W r(10);
        for (int64_t t = 1; t <= 4; ++t) r.insert(t, t == 1 ? none : t - 1, 0, 6);
        for (int64_t t = 5; t <= 8; ++t) r.insert(t, t == 5 ? none : t - 1, 0, 6);
        int64_t end = 0;
        expect("window: steps back end at a gap", r.runBefore(6, &end) == 1 && end == 5, true);
        expect("window: steps forward to the newest", r.runAfter(6, &end) == 2 && end == 8, true);
        r.link(5, 4);
        expect("window: linked, they go on", r.runBefore(6, &end) == 5 && end == 1, true);
        expect("window: from a picture not held", r.runBefore(9, &end) == 0 && end == 9 && r.runAfter(9) == 0, true);
        // Keep-ahead: two after the cursor stay, the rest goes to what lies before it.
        W k(6);
        k.setKeepAhead(2);
        for (int64_t t = 10; t <= 15; ++t) k.insert(t, t - 1, 0, 11);
        expect("window(ahead): an older one pushes the newest out", k.wouldKeep(9, 11) && k.insert(9, 8, 0, 11) && !k.find(15), true);
        k.insert(8, 7, 0, 11);
        expect("window(ahead): two stay after the cursor", k.runAfter(11) == 2 && k.find(8) && k.size() == 6, true);
        expect("window(ahead): then an older one is not kept", k.wouldKeep(7, 11), false);
        expect("window(ahead): a newer one is, for the oldest", k.wouldKeep(12, 11) == false && k.wouldKeep(14, 13), true);
        for (int64_t c = 10; c > 8; --c) k.insert(c - 3, c - 4, 0, c);
        W cut = k;
        cut.evictTo(4, 8);
        expect("window(ahead): made smaller, the newest and the oldest go first", cut.size() == 4 && cut.capacity() == 6 && cut.runBefore(8) + cut.runAfter(8) == 3, true);
        expect("window(ahead): stepping back moves it along", k.size() == 6 && k.find(6) && k.find(11) && !k.find(12), true);
    }

    // ---- frame steps: the stock's budget and refills ----------------------------------------------------
    {
        using namespace pixelvr::step_stock;
        const int64_t gib = 1024 * kMiB;
        const int64_t p8k = 8192ll * 4096 * 3 / 2, p4k = 3840ll * 2176 * 3 / 2;
        expect("stock: free memory gives the whole budget", allowedBytes(8 * gib, 0, kMaxBytes) == kMaxBytes, true);
        expect("stock: little memory gives half of what is over the reserve", allowedBytes(3 * gib, 0, kMaxBytes) == gib / 2, true);
        expect("stock: none at the reserve", allowedBytes(2 * gib, 0, kMaxBytes) == 0 && allowedBytes(gib, 0, kMaxBytes) == 0, true);
        expect("stock: its own memory does not count against it", allowedBytes(3 * gib - 200 * kMiB, 200 * kMiB, kMaxBytes) == gib / 2, true);
        expect("stock: unknown free memory: a quarter", allowedBytes(-1, 0, kMaxBytes) == kMaxBytes / 4, true);
        expectInt("stock: 8K pictures", static_cast<int>(capacityFor(kMaxBytes, p8k)), 23);
        expectInt("stock: 8K 10-bit pictures", static_cast<int>(capacityFor(kMaxBytes, 2 * p8k)), 10);
        expectInt("stock: 4K pictures", static_cast<int>(capacityFor(kMaxBytes, p4k)), 98);
        expectInt("stock: 1080p stops at the most", static_cast<int>(capacityFor(kMaxBytes, 1920 * 1088 * 3 / 2)), 150);
        expectInt("stock: nothing for nothing", static_cast<int>(capacityFor(0, p8k) + capacityFor(kMaxBytes, 0)), 0);
        {
            Lease a, b, c;
            expect("stock: one screen may have it all", a.resize(kMaxBytes, kMaxBytes) == kMaxBytes, true);
            expect("stock: then nothing is left", b.resize(kMaxBytes, kMaxBytes) == 0, true);
            a.resize(kMaxBytes / 2, kMaxBytes);
            expect("stock: two share", b.resize(kMaxBytes, kMaxBytes) == kMaxBytes / 2 && c.resize(1, kMaxBytes) == 0, true);
            expect("stock: never more than the budget together", Lease::leased() == kMaxBytes, true);
        }
        expect("stock: given back", Lease::leased() == 0, true);
        {
            // Two paused 8K screens: the one that is stepped gets the memory, the other its own again when it is.
            Lease a, b;
            a.takeClaim();
            a.resize(kMaxBytes, kMaxBytes);
            expect("stock: nobody else, nothing owed", a.owed() == 0 && b.owed() == 0 && !a.mayGrow(), true);
            b.takeClaim();
            expect("stock: a claim without a size owes nothing yet", a.owed() == 0, true);
            expect("stock: the stepped screen waits for its share", b.resize(kMaxBytes / 2, kMaxBytes) == 0 && !b.mayGrow(), true);
            expect("stock: the other one owes just that", a.owed() == kMaxBytes / 2, true);
            expect("stock: and gives it back, however much it asks for", a.resize(kMaxBytes, kMaxBytes) == kMaxBytes / 2 && a.owed() == 0, true);
            expect("stock: it does not take it again", a.resize(kMaxBytes, kMaxBytes) == kMaxBytes / 2, true);
            expect("stock: the stepped one may grow now", b.mayGrow() && b.resize(kMaxBytes / 2, kMaxBytes) == kMaxBytes / 2 && !b.mayGrow(), true);
            b.resize(kMaxBytes, kMaxBytes);
            expect("stock: all of it when it needs all", a.owed() == kMaxBytes / 2 && a.resize(kMaxBytes, kMaxBytes) == 0, true);
            b.resize(kMaxBytes, kMaxBytes);
            a.takeClaim();
            a.resize(kMaxBytes, kMaxBytes);
            expect("stock: the claim goes with the steps", b.owed() == kMaxBytes && a.owed() == 0, true);
            b.drop();
            expect("stock: too little is no share, the claim goes on", a.mayGrow() && a.resize(kMaxBytes, kMaxBytes) == kMaxBytes, true);
            a.release();
            expect("stock: Play ends the claim", b.owed() == 0 && b.resize(kMaxBytes, kMaxBytes) == kMaxBytes && b.owed() == 0, true);
            a.takeClaim();
            a.resize(0, 0);
            expect("stock: a screen that keeps no stock asks nobody", b.owed() == 0, true);
        }
        expect("stock: given back again", Lease::leased() == 0, true);
        expect("stock: a refill begins early enough for a held button",
               static_cast<double>(refillBelow(98, 1000.0)) * kFastestStepMs >= 1000.0 && refillBelow(98, 1000.0) < 30, true);
        expect("stock: and always brings in a third", refillBelow(23, 3500.0) == 15 && refillBelow(150, 60000.0) == 100, true);
        expect("stock: a small window is never refilled ahead", !runsLow(7, -1, 0, 100.0) && refillBelow(7, 100.0) == 0, true);
        expect("stock: forward only while there is room ahead", !runsLow(23, 1, 11, 3500.0) && runsLow(23, 1, 10, 3500.0), true);
        expect("stock: room", roomBehind(23, 5, 9, 3) == 14 && roomBehind(4, 9, 9, 3) == 0, true);
        expect("stock: only the last pictures of a scan are copied",
               nearEnough(9000, 10000, 10, 100) && !nearEnough(8900, 10000, 10, 100) && nearEnough(0, 10000, 1, 0), true);
        expect("stock: a hold spreads what is left", holdIntervalMs(2000.0, 9) == 200.0 && holdIntervalMs(0.0, 0) == kFastestStepMs &&
                                                         holdIntervalMs(500.0, 20) == kFastestStepMs && holdIntervalMs(9000.0, 0) == 1000.0, true);

        expect("stock: the next scan's time is known from its keyframe",
               expectedScanMs(3000, 1000, 0, 10, 20, 2.0, 5.0) == 402.0 && expectedScanMs(3000, kNoKey, kNoKey, 10, 20, 2.0, 5.0) == 5.0 &&
                   expectedScanMs(3000, 1000, 0, 10, 20, 0.0, 5.0) == 5.0, true);
        expect("stock: close to the keyframe with the one after it", expectedScanMs(1030, 1000, 0, 10, 20, 2.0, 5.0) == 208.0 &&
                                                                         expectedScanMs(1030, 1000, kNoKey, 10, 20, 2.0, 5.0) == 8.0, true);

        // A long hold back over long GOPs, as the engine does it: the window's rules together. 60 fps, GOPs of 300,
        // 95 pictures/s decoded (8K): the numbers of the owner's clip.
        StepWindow<int> w(23);
        size_t biggest = 0;
        const double pictureMs = 1000.0 / 95.0;
        int64_t shown = 100000, scanFrom = 0;
        double now = 0.0, scanEnds = -1.0, lastScanMs = 0.0, longest = 0.0, lastStep = 0.0;
        int steps = 0;
        const auto startScan = [&](int64_t from) {
            scanFrom = from;
            const double fed = static_cast<double>((from - 1) % 300 + 1);
            lastScanMs = fed * pictureMs;
            scanEnds = now + lastScanMs;
        };
        const auto endScan = [&] {
            const size_t room = roomBehind(w.capacity(), w.runBefore(shown), w.runAfter(shown), keepAhead(w.capacity(), -1));
            const int64_t gop = (scanFrom - 1) / 300 * 300;
            for (int64_t t = std::max(gop, scanFrom - static_cast<int64_t>(room)); t < scanFrom; ++t) {
                w.insert(t, t == gop ? StepWindow<int>::kNone : t - 1, 0, shown);
                biggest = std::max(biggest, w.size());
            }
            w.insert(scanFrom, StepWindow<int>::kNone, 0, shown);
            w.link(scanFrom, scanFrom - 1);
            scanEnds = -1.0;
        };
        w.setKeepAhead(keepAhead(23, -1));
        startScan(shown);
        now = scanEnds;
        endScan();  // (the first step waits for its scan: it is not part of the hold)
        lastStep = now;
        while (steps < 600) {
            now += 1.0;
            if (scanEnds >= 0.0 && now >= scanEnds) endScan();
            int64_t oldest = shown;
            const size_t left = w.runBefore(shown, &oldest);
            const int64_t key = (oldest - 1) / 300 * 300;
            if (scanEnds < 0.0 && runsLow(w.capacity(), -1, left, expectedScanMs(oldest, key, key - 300, 1, w.capacity(), pictureMs, lastScanMs))) {
                startScan(oldest);
            }
            if (now - lastStep < (scanEnds >= 0.0 ? holdIntervalMs(scanEnds - now, left) : kFastestStepMs)) continue;
            if (left == 0) continue;  // (the step waits for the rest of the scan: in `longest`)
            longest = std::max(longest, now - lastStep);
            lastStep = now;
            --shown;
            ++steps;
        }
        std::printf("      (a held back button on 8K, simulated: %d steps, %.1f a second, the longest wait %.0f ms)\n", steps,
                    1000.0 * steps / (now - 0.0), longest);
        expect("stock: a hold back over 8K keeps moving", longest <= 400.0, true);
        expect("stock: within its size", biggest <= 23, true);
    }

    // 7. A hardware session that starts but gives no picture.
    {
        const auto feed = [](decoder_policy::StartGuard& g, int n, int64_t from) {
            for (int i = 0; i < n; ++i) g.packet(from + i, i == 0);
        };
        constexpr long long k1080 = 1920ll * 1080, k8k = 7680ll * 3840;
        {
            decoder_policy::StartGuard g(k1080);
            g.started(false);
            feed(g, 40, 1000);
            expect("start guard: not before the time is up", g.ask(1500, 0, false), false);
            expect("start guard: silent: a fresh session", g.ask(1600, 0, false), true);
            g.started(true);
            feed(g, 40, 3000);
            expect("start guard: silent again: the breaker's", g.ask(4000, 0, false), false);
            expect("start guard: also when it trips", g.ask(6000, 0, true), false);
        }
        {
            decoder_policy::StartGuard g(k1080);
            g.started(false);
            feed(g, 20, 0);
            expect("start guard: 20 packets without a picture are normal", g.ask(3000, 0, false), false);
            g.picture();
            feed(g, 100, 3000);
            expect("start guard: a session that gave a picture is not silent", g.ask(9000, 0, false), false);
            expect("start guard: playing, a short full spell is normal", g.ask(9000, 2000, false), false);
            expect("start guard: playing, stuck: a fresh session", g.ask(9000, 4000, false), true);
            g.started(true);
            g.picture();
            expect("start guard: once, not again right after", g.ask(20000, 5000, false), false);
            for (int i = 0; i < decoder_policy::kStartRearmPictures; ++i) g.picture();
            expect("start guard: armed again after a stretch of pictures", g.ask(40000, 5000, false), true);
        }
        {
            decoder_policy::StartGuard g(k1080);
            g.started(false);
            feed(g, 6, 0);
            expect("start guard: full right after the start is normal", g.ask(1400, 300, false), false);
            expect("start guard: full and no picture for 1.5 s: a fresh session", g.ask(1500, 100, false), true);
        }
        {
            decoder_policy::StartGuard g(k1080);
            g.started(false);
            feed(g, 6, 0);
            expect("start guard: waiting for data is not the decoder's fault", g.ask(20000, 0, false), false);
        }
        {
            decoder_policy::StartGuard g(k1080);
            g.started(false);
            feed(g, 8, 0);
            expect("start guard: the first picture is past the keyframe: at once", g.ask(20, 0, false, true), true);
            g.started(true);
            g.picture();
            expect("start guard: not asked of a session that gave its picture", g.ask(800, 0, false, true), false);
            expect("start guard: the keyframe itself", decoder_policy::startSkippedHead(1000, 1000, 5), false);
            expect("start guard: rounded by a tick", decoder_policy::startSkippedHead(1001, 1000, 5), false);
            expect("start guard: a leading picture", decoder_policy::startSkippedHead(980, 1000, 5), false);
            expect("start guard: a later picture", decoder_policy::startSkippedHead(1010, 1000, 5), true);
        }
        {
            decoder_policy::StartGuard g(k8k);
            g.started(false);
            for (int i = 0; i < 40; ++i) g.packet(i, false);
            expect("start guard: no keyframe sent yet", g.ask(5000, 0, false), false);
            g.packet(5000, true);
            expect("start guard: 8K gets longer", g.ask(6100, 0, false), false);
            expect("start guard: 8K full gets longer", g.ask(6100, 900, false), false);
            expect("start guard: 8K silent", g.ask(6200, 0, false), true);
        }
        {
            decoder_policy::StartGuard g(k1080);
            int retries = 0;
            int64_t t = 0;
            for (int seek = 0; seek < 5; ++seek) {  // (a file whose sessions never give a picture)
                g.started(false);
                for (int i = 0; i < 4; ++i) {
                    feed(g, 40, t);
                    t += 1000;
                    if (!g.ask(t, 0, true)) break;
                    ++retries;
                    g.started(true);
                }
            }
            expectInt("start guard: a file it cannot help is left alone after two seeks", retries, 2);
        }
        {
            decoder_policy::StartGuard g(k1080);
            int retries = 0;
            for (int seek = 0; seek < 100; ++seek) {
                g.started(false);
                feed(g, 40, seek * 1000);
                if (g.ask(seek * 1000 + 700, 0, false)) ++retries;
                g.started(true);
                g.picture();
            }
            expectInt("start guard: at most 12 retries for a file", retries, decoder_policy::kStartMaxRetries);
        }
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
            std::printf("opened %dx%d with %s, hardware opens %u\n", e.width(), e.height(), codec.c_str(),
                        e.decoderOpenCount());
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
