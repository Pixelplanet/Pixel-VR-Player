#pragma once
// Power monitor: once a second, the Steam Frame's power rails (three MAX34417 monitors), the
// battery, CPU / GPU clocks and the CPU time of this process and its children (the browser
// helpers and Chromium). Optionally written to a CSV, one line per second, next to a state
// line the app supplies (what it was doing that second), so a test session can be read back
// afterwards and the watts matched to what the user did.
//
// Everything is read from sysfs / procfs without root. The rails' power*_average files give
// the mean since the previous read (the monitor samples at 1 kHz and each read restarts that
// channel's average), so one read a second is a true one-second mean. Another reader (the
// SteamOS performance overlay) restarts the same averages: the values stay right, only noisier.
//
// The CSV never holds a file name, a title or a URL: the app's state line is built from
// codecs, sizes and flags only.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pixelvr {

class PowerMonitor {
public:
    struct Sample {
        bool valid = false;        // at least one reading so far
        bool rails = false;        // the MAX34417 monitors were found
        double vph = 0.0;          // W, whole system (PMIC input)
        double cpu = 0.0;          // W, the three CPU core clusters (apc0-2)
        double gpu = 0.0;          // W, gfx
        double nsp = 0.0;          // W, nsp1 + nsp2
        double bob = 0.0;          // W
        double misc = 0.0;         // W, s1c + s3c + s6c
        double other = 0.0;        // W, vph minus every rail above (decoder, memory, display...)
        bool battery = false;      // the fuel gauge was found
        bool discharging = false;
        double batteryW = 0.0;     // W drawn from the battery (0 while charging)
        int batteryPct = -1;
        double batteryC = 0.0;
        int gpuMHz = 0;
        std::vector<int> cpuMHz;   // per cpufreq policy
        double cpuCores = 0.0;     // busy cores, the whole system (1.0 = one core fully busy)
        double appCores = 0.0;     // this process
        double childCores = 0.0;   // its children (browser helpers, Chromium, plugins)
    };

    PowerMonitor() = default;
    ~PowerMonitor();
    PowerMonitor(const PowerMonitor&) = delete;
    PowerMonitor& operator=(const PowerMonitor&) = delete;

    // Start sampling (idempotent). csvPath empty: samples only (the stats overlay).
    // stateHeader: the comma-separated column names of the app's state line.
    void start(const std::string& csvPath, const std::string& stateHeader);
    void stop();
    bool running() const { return running_.load(std::memory_order_acquire); }
    bool logging() const;
    std::string csvPath() const;

    // The app's state for the current second (comma-separated, matching stateHeader).
    void setState(const std::string& row);
    Sample latest() const;

    // --- For tests: everything reads below `root` ("" = the real system). ---
    void setRootForTest(const std::string& root) { root_ = root; }
    Sample sampleOnceForTest();
    static std::string csvHeader(const std::string& stateHeader);
    static std::string csvRow(double tSec, const std::string& clock, const Sample& s, const std::string& state);
    // Keep only the newest `keep` files named prefix*suffix in dir.
    static void pruneOld(const std::string& dir, const std::string& prefix, const std::string& suffix, int keep);

private:
    struct Rail { std::string name, path; };
    void discover();
    Sample sample();
    void loop();

    std::string root_;
    std::vector<Rail> rails_;
    std::string batteryDir_;
    std::vector<std::string> cpuPolicies_;
    bool discovered_ = false;

    // CPU time bookkeeping between samples.
    unsigned long long prevTotal_ = 0, prevIdle_ = 0;
    unsigned long long prevSelf_ = 0;
    unsigned long long prevChildTotal_ = 0;  // descendants' CPU ticks so far (see sample())
    bool prevChildValid_ = false;
    double prevT_ = -1.0;
    long clkTck_ = 100;

    mutable std::mutex mu_;
    Sample latest_;
    std::string state_;
    std::string csvPath_;
    std::mutex csvMu_;              // guards csv_ (taken before mu_ when both are needed)
    std::ofstream csv_;
    std::atomic<bool> logging_{false};

    std::atomic<bool> running_{false};
    bool stopFlag_ = false;
    std::condition_variable cv_;
    std::thread thread_;
};

}  // namespace pixelvr
