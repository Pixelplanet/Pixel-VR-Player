// PowerMonitor checks against a fake sysfs / procfs tree. Development tool, never released.
//
//   power_monitor_test            (exit code 0 = all passed)
//   power_monitor_test --live     one real sample after 1 s, printed (on the headset)

#include "util/power_monitor.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using pixelvr::PowerMonitor;

static int failures = 0, checks = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        ++checks;                                                        \
        if (!(c)) {                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            ++failures;                                                  \
        }                                                                \
    } while (0)

static void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text << "\n";
}

static bool near(double a, double b) { return std::fabs(a - b) < 1e-6; }

static void print(const PowerMonitor::Sample& s) {
    std::printf("vph %.3f  cpu %.3f  gpu %.3f  nsp %.3f  bob %.3f  misc %.3f  other %.3f W\n", s.vph, s.cpu, s.gpu,
                s.nsp, s.bob, s.misc, s.other);
    std::printf("battery %s %.3f W %d %% %.1f C   gpu %d MHz  cpu cores %.2f  app %.2f  children %.2f\n",
                s.discharging ? "discharging" : "not discharging", s.batteryW, s.batteryPct, s.batteryC, s.gpuMHz,
                s.cpuCores, s.appCores, s.childCores);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--live") {
        PowerMonitor m;
        m.sampleOnceForTest();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const PowerMonitor::Sample s = m.sampleOnceForTest();
        print(s);
        return s.valid ? 0 : 1;
    }

    const fs::path root = fs::temp_directory_path() / "pvr_power_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    // Three monitors with the Frame's labels (hwmon numbers deliberately not in label order),
    // one unrelated hwmon, one "unused" channel.
    auto mon = [&](const std::string& hw, const std::string& name, const char* const labels[4], const long uw[4]) {
        const fs::path d = root / "sys/class/hwmon" / hw;
        put(d / "name", name);
        for (int i = 0; i < 4; ++i) {
            put(d / ("power" + std::to_string(i + 1) + "_label"), labels[i]);
            put(d / ("power" + std::to_string(i + 1) + "_average"), std::to_string(uw[i]));
        }
    };
    const char* const l10[4] = {"vph", "s1c", "s3c", "s6c"};
    const long w10[4] = {5000000, 300000, 200000, 400000};
    const char* const l12[4] = {"apc0", "apc2", "apc1", "nsp1"};
    const long w12[4] = {100000, 50000, 20000, 40000};
    const char* const l1a[4] = {"gfx", "nsp2", "bob", "unused"};
    const long w1a[4] = {800000, 40000, 130000, 999999999};
    mon("hwmon53", "max34417_9_10", l10, w10);
    mon("hwmon51", "max34417_9_12", l12, w12);
    mon("hwmon52", "max34417_9_1a", l1a, w1a);
    put(root / "sys/class/hwmon/hwmon3/name", "aoss0_thermal");

    const fs::path bat = root / "sys/class/power_supply/max1720x_bat_7-36";
    put(bat / "status", "Discharging");
    put(bat / "current_now", "-500000");   // 0.5 A
    put(bat / "voltage_now", "8600000");   // 8.6 V -> 4.3 W
    put(bat / "capacity", "88");
    put(bat / "temp", "231");
    put(root / "sys/class/devfreq/3d00000.gpu/cur_freq", "366000000");
    for (const char* p : {"policy7", "policy0", "policy2", "policy5"}) {
        put(root / "sys/devices/system/cpu/cpufreq" / p / "scaling_cur_freq", std::string(p) == "policy0" ? "2265600" : "787200");
    }
    put(root / "proc/stat", "cpu  100 0 100 800 0 0 0 0 0 0");
    // "self" is pid 100 (comm with spaces and a parenthesis); 200 is its child, 300 a grandchild,
    // 400 unrelated. Fields after comm: state ppid ... utime(14) stime(15) ... starttime(22).
    auto stat = [&](int pid, const std::string& comm, int ppid, int ut, int st, int start, int reaped = 0) {
        std::string s = std::to_string(pid) + " (" + comm + ") S " + std::to_string(ppid);
        for (int f = 5; f <= 22; ++f) {
            s += " " + std::to_string(f == 14 ? ut : f == 15 ? st : f == 16 ? reaped : f == 22 ? start : 0);
        }
        return s;
    };
    put(root / "proc/self/stat", stat(100, "pixel vr (x)", 1, 50, 50, 10));
    put(root / "proc/100/stat", stat(100, "pixel vr (x)", 1, 50, 50, 10));
    put(root / "proc/200/stat", stat(200, "pvr-browser", 100, 10, 0, 20));
    put(root / "proc/300/stat", stat(300, "chromium", 200, 30, 0, 30));
    put(root / "proc/400/stat", stat(400, "other", 1, 500, 0, 40));

    PowerMonitor m;
    m.setRootForTest(root.string());
    PowerMonitor::Sample s = m.sampleOnceForTest();
    CHECK(s.valid && s.rails && s.battery);
    CHECK(near(s.vph, 5.0));
    CHECK(near(s.cpu, 0.17));
    CHECK(near(s.gpu, 0.8));
    CHECK(near(s.nsp, 0.08));
    CHECK(near(s.bob, 0.13));
    CHECK(near(s.misc, 0.9));
    CHECK(near(s.other, 5.0 - (0.17 + 0.8 + 0.08 + 0.13 + 0.9)));  // "unused" left out
    CHECK(s.discharging && near(s.batteryW, 4.3) && s.batteryPct == 88 && near(s.batteryC, 23.1));
    CHECK(s.gpuMHz == 366);
    CHECK(s.cpuMHz.size() == 4 && s.cpuMHz[0] == 2265 && s.cpuMHz[3] == 787);  // policy0 first, policy7 last
    CHECK(s.cpuCores == 0.0 && s.appCores == 0.0 && s.childCores == 0.0);       // first sample: no deltas

    // One second later (ticks at 100 Hz): system +150 busy of +200, self +40, child +20, grandchild
    // +60, a new grandchild 500 with 10 ticks, the unrelated process +100 (not counted).
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    put(root / "proc/stat", "cpu  200 0 150 850 0 0 0 0 0 0");
    put(root / "proc/self/stat", stat(100, "pixel vr (x)", 1, 70, 70, 10));
    put(root / "proc/200/stat", stat(200, "pvr-browser", 100, 30, 0, 20));
    put(root / "proc/300/stat", stat(300, "chromium", 200, 90, 0, 30));
    put(root / "proc/500/stat", stat(500, "chromium", 300, 10, 0, 90));
    put(root / "proc/400/stat", stat(400, "other", 1, 600, 0, 40));
    put(bat / "status", "Charging");
    put(bat / "current_now", "300000");
    s = m.sampleOnceForTest();
    CHECK(s.cpuCores > 1.3 && s.cpuCores < 1.6);      // 150 ticks / 100 Hz / ~1 s
    CHECK(s.appCores > 0.35 && s.appCores < 0.45);    // 40 ticks
    CHECK(s.childCores > 0.85 && s.childCores < 1.0); // 20 + 60 + 10 ticks
    CHECK(!s.discharging && s.batteryW == 0.0);

    // Another second: 500 used 5 more ticks and exited (its 15 move into 300's reaped time); a
    // helper of self ran 20 ticks and exited within the second (self's reaped time +20).
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    fs::remove(root / "proc/500/stat");
    put(root / "proc/300/stat", stat(300, "chromium", 200, 90, 0, 30, 15));
    put(root / "proc/self/stat", stat(100, "pixel vr (x)", 1, 70, 70, 10, 20));
    put(root / "proc/stat", "cpu  250 0 150 1000 0 0 0 0 0 0");
    s = m.sampleOnceForTest();
    CHECK(s.childCores > 0.2 && s.childCores < 0.27);  // 5 + 20 ticks
    CHECK(s.appCores < 0.01);                          // reaped time is not ours

    // CSV: header + row have the same number of columns; empty battery W while charging.
    const std::string hdr = PowerMonitor::csvHeader("a,b,c");
    const std::string row = PowerMonitor::csvRow(12.0, "10:11:12", s, "1,2,3");
    auto cols = [](const std::string& x) { size_t n = 1; for (char c : x) n += c == ','; return n; };
    CHECK(cols(hdr) == cols(row));
    CHECK(row.rfind("12,10:11:12,5.000,,88,", 0) == 0);
    CHECK(row.find(",2265/787/787/787,1,2,3") != std::string::npos);  // policy0 first, then the state

    // Pruning keeps the newest N by name.
    const fs::path logs = root / "logs";
    for (const char* n : {"power-20261101-000000.csv", "power-20261102-000000.csv", "power-20261103-000000.csv",
                          "run.log", "power-notes.txt"}) {
        put(logs / n, "x");
    }
    PowerMonitor::pruneOld(logs.string(), "power-", ".csv", 2);
    CHECK(!fs::exists(logs / "power-20261101-000000.csv"));
    CHECK(fs::exists(logs / "power-20261102-000000.csv") && fs::exists(logs / "power-20261103-000000.csv"));
    CHECK(fs::exists(logs / "run.log") && fs::exists(logs / "power-notes.txt"));

    // The thread: start with a CSV, two lines a second apart, the state written as given.
    {
        PowerMonitor t;
        t.setRootForTest(root.string());
        const std::string csv = (logs / "power-test.csv").string();
        t.setState("1,2,3");
        t.start(csv, "a,b,c");
        CHECK(t.running() && t.logging());
        std::this_thread::sleep_for(std::chrono::milliseconds(2300));
        t.setState("4,5,6");
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        t.start(std::string(), "a,b,c");  // stop writing, keep sampling
        CHECK(t.running() && !t.logging());
        t.stop();
        CHECK(!t.running());
        std::ifstream f(csv);
        std::string line;
        int n = 0;
        bool sawNew = false;
        while (std::getline(f, line)) {
            if (n == 0) CHECK(line == hdr);
            if (n > 0) CHECK(cols(line) == cols(hdr));
            if (line.size() > 6 && line.compare(line.size() - 6, 6, ",4,5,6") == 0) sawNew = true;
            ++n;
        }
        CHECK(n >= 3 && n <= 5);
        CHECK(sawNew);
        CHECK(t.latest().valid);
    }

    fs::remove_all(root, ec);
    std::printf("%d checks, %d failed\n", checks, failures);
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
