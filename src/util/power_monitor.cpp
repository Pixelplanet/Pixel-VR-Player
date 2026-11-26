#include "util/power_monitor.hpp"

#include "util/logging.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <sstream>

#ifdef __linux__
#include <unistd.h>
#endif

namespace pixelvr {
namespace fs = std::filesystem;

namespace {

bool readText(const std::string& path, std::string& out) {
    std::ifstream f(path);
    if (!f) return false;
    std::getline(f, out);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return true;
}

bool readLong(const std::string& path, long long& v) {
    std::ifstream f(path);
    return static_cast<bool>(f >> v);
}

// /proc/<pid>/stat: "pid (comm) S ppid ... utime(14) stime(15) cutime(16) cstime(17) ... starttime(22)".
// comm may hold spaces and parentheses, so parse after the last ')'. ticks = own time (14 + 15),
// reaped = the time of its children that have exited and were waited for (16 + 17).
bool parseStat(const std::string& line, int& ppid, unsigned long long& ticks, unsigned long long& reaped) {
    const size_t rp = line.rfind(')');
    if (rp == std::string::npos) return false;
    std::istringstream is(line.substr(rp + 1));
    std::string state;
    is >> state;  // field 3
    std::vector<unsigned long long> f;
    f.reserve(20);
    long long ppidL = 0;
    if (!(is >> ppidL)) return false;  // field 4
    unsigned long long x = 0;
    for (int i = 5; i <= 22 && (is >> x); ++i) f.push_back(x);
    if (f.size() < 18) return false;  // fields 5..22
    ppid = static_cast<int>(ppidL);
    ticks = f[14 - 5] + f[15 - 5];
    reaped = f[16 - 5] + f[17 - 5];
    return true;
}

std::string fmt(double v, int prec) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.*f", prec, v);
    return b;
}

}  // namespace

PowerMonitor::~PowerMonitor() { stop(); }

void PowerMonitor::discover() {
    discovered_ = true;
    rails_.clear();
    cpuPolicies_.clear();
    batteryDir_.clear();
    std::error_code ec;
    // Find the monitors by name, never by number: hwmon numbers change between boots.
    std::vector<fs::path> hw;
    for (const auto& e : fs::directory_iterator(root_ + "/sys/class/hwmon", ec)) hw.push_back(e.path());
    std::sort(hw.begin(), hw.end());
    for (const auto& d : hw) {
        std::string name;
        if (!readText((d / "name").string(), name) || name.rfind("max34417", 0) != 0) continue;
        for (int i = 1; i <= 4; ++i) {
            std::string label;
            if (!readText((d / ("power" + std::to_string(i) + "_label")).string(), label)) continue;
            if (label.empty() || label == "unused") continue;
            rails_.push_back({label, (d / ("power" + std::to_string(i) + "_average")).string()});
        }
    }
    for (const auto& e : fs::directory_iterator(root_ + "/sys/class/power_supply", ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("max1720x", 0) == 0) batteryDir_ = e.path().string();
    }
    std::vector<std::string> pol;
    for (const auto& e : fs::directory_iterator(root_ + "/sys/devices/system/cpu/cpufreq", ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("policy", 0) == 0) pol.push_back(n);
    }
    std::sort(pol.begin(), pol.end(), [](const std::string& a, const std::string& b) {
        return std::atoi(a.c_str() + 6) < std::atoi(b.c_str() + 6);
    });
    for (const auto& p : pol) cpuPolicies_.push_back(root_ + "/sys/devices/system/cpu/cpufreq/" + p);
#ifdef __linux__
    if (root_.empty()) {
        const long t = sysconf(_SC_CLK_TCK);
        if (t > 0) clkTck_ = t;
    }
#endif
}

PowerMonitor::Sample PowerMonitor::sample() {
    if (!discovered_) discover();
    Sample s;
    s.valid = true;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();

    // Rails (uW).
    double sumRails = 0.0;
    for (const auto& r : rails_) {
        long long uw = 0;
        if (!readLong(r.path, uw)) continue;
        const double w = static_cast<double>(uw) / 1e6;
        s.rails = true;
        if (r.name == "vph") { s.vph = w; continue; }
        sumRails += w;
        if (r.name.rfind("apc", 0) == 0) s.cpu += w;
        else if (r.name == "gfx") s.gpu += w;
        else if (r.name.rfind("nsp", 0) == 0) s.nsp += w;
        else if (r.name == "bob") s.bob += w;
        else s.misc += w;
    }
    s.other = s.vph > 0.0 ? std::max(0.0, s.vph - sumRails) : 0.0;

    // Battery: current_now uA (negative = discharging), voltage_now uV, temp in 0.1 C.
    if (!batteryDir_.empty()) {
        long long ua = 0, uv = 0, pct = -1, temp = 0;
        std::string status;
        const bool ok = readLong(batteryDir_ + "/current_now", ua) && readLong(batteryDir_ + "/voltage_now", uv);
        readLong(batteryDir_ + "/capacity", pct);
        readLong(batteryDir_ + "/temp", temp);
        readText(batteryDir_ + "/status", status);
        if (ok) {
            s.battery = true;
            s.discharging = status == "Discharging";
            s.batteryW = ua < 0 ? -static_cast<double>(ua) * static_cast<double>(uv) / 1e12 : 0.0;
            s.batteryPct = static_cast<int>(pct);
            s.batteryC = static_cast<double>(temp) / 10.0;
        }
    }

    // Clocks.
    {
        long long hz = 0;
        if (readLong(root_ + "/sys/class/devfreq/3d00000.gpu/cur_freq", hz)) s.gpuMHz = static_cast<int>(hz / 1000000);
        for (const auto& p : cpuPolicies_) {
            long long khz = 0;
            s.cpuMHz.push_back(readLong(p + "/scaling_cur_freq", khz) ? static_cast<int>(khz / 1000) : 0);
        }
    }

    // CPU time: the system (/proc/stat), this process and its descendants.
    const double dt = prevT_ > 0.0 ? t - prevT_ : 0.0;
    {
        std::ifstream f(root_ + "/proc/stat");
        std::string cpu;
        unsigned long long u = 0, n = 0, sy = 0, idle = 0, io = 0, irq = 0, sirq = 0, steal = 0;
        if (f >> cpu >> u >> n >> sy >> idle >> io >> irq >> sirq >> steal) {
            const unsigned long long idleAll = idle + io;
            const unsigned long long total = u + n + sy + idle + io + irq + sirq + steal;
            if (prevTotal_ != 0 && total > prevTotal_ && dt > 0.0) {
                // Busy ticks over the wall time = busy cores.
                const double busy = static_cast<double>((total - prevTotal_) - (idleAll - prevIdle_));
                s.cpuCores = busy / static_cast<double>(clkTck_) / dt;
            }
            prevTotal_ = total;
            prevIdle_ = idleAll;
        }
    }
    {
        std::string selfLine;
        int selfPid = -1;
        unsigned long long selfTicks = 0, selfReaped = 0;
        if (readText(root_ + "/proc/self/stat", selfLine)) {
            selfPid = std::atoi(selfLine.c_str());
            int pp = 0;
            if (parseStat(selfLine, pp, selfTicks, selfReaped)) {
                if (prevSelf_ != 0 && dt > 0.0 && selfTicks >= prevSelf_) {
                    s.appCores = static_cast<double>(selfTicks - prevSelf_) / static_cast<double>(clkTck_) / dt;
                }
                prevSelf_ = selfTicks;
            } else {
                selfPid = -1;
            }
        }
        // Children: everything our descendants ever used = what our exited, waited-for children
        // used (self's cutime + cstime) + every live descendant's own time and that of its own
        // exited children. Its change between samples is the children's CPU in that second,
        // including helpers that started and ended within it and the last ticks of one that
        // exited (they move into its parent's reaped time, which is counted). Walk /proc once.
        if (selfPid > 0) {
            struct P { int ppid; unsigned long long ticks, reaped; };
            std::map<int, P> procs;
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(root_ + "/proc", ec)) {
                const std::string n = e.path().filename().string();
                if (n.empty() || n.find_first_not_of("0123456789") != std::string::npos) continue;
                std::string line;
                if (!readText(e.path().string() + "/stat", line)) continue;
                P p{};
                if (parseStat(line, p.ppid, p.ticks, p.reaped)) procs[std::atoi(n.c_str())] = p;
            }
            std::map<int, std::vector<int>> kids;
            for (const auto& [pid, p] : procs) kids[p.ppid].push_back(pid);
            std::vector<int> stack = kids[selfPid];
            std::vector<int> visited;
            unsigned long long total = selfReaped;
            while (!stack.empty()) {
                const int pid = stack.back();
                stack.pop_back();
                if (pid == selfPid || std::find(visited.begin(), visited.end(), pid) != visited.end()) continue;
                visited.push_back(pid);
                const P& p = procs[pid];
                total += p.ticks + p.reaped;
                for (int k : kids[pid]) stack.push_back(k);
            }
            // A descendant handed to another parent (a double fork) leaves the sum: no negatives.
            if (prevChildValid_ && dt > 0.0 && total >= prevChildTotal_) {
                s.childCores = static_cast<double>(total - prevChildTotal_) / static_cast<double>(clkTck_) / dt;
            }
            prevChildTotal_ = total;
            prevChildValid_ = true;
        }
    }
    prevT_ = t;
    return s;
}

PowerMonitor::Sample PowerMonitor::sampleOnceForTest() { return sample(); }

std::string PowerMonitor::csvHeader(const std::string& stateHeader) {
    std::string h =
        "t_s,clock,vph_W,battery_W,battery_pct,battery_C,cpu_W,gpu_W,nsp_W,bob_W,misc_W,other_W,"
        "cpu_cores,app_cores,child_cores,gpu_MHz,cpu_MHz";
    if (!stateHeader.empty()) h += "," + stateHeader;
    return h;
}

std::string PowerMonitor::csvRow(double tSec, const std::string& clock, const Sample& s, const std::string& state) {
    std::string mhz;
    for (size_t i = 0; i < s.cpuMHz.size(); ++i) {
        if (i) mhz += '/';
        mhz += std::to_string(s.cpuMHz[i]);
    }
    std::string r = fmt(tSec, 0) + "," + clock + "," + (s.rails ? fmt(s.vph, 3) : "") + "," +
                    (s.battery && s.discharging ? fmt(s.batteryW, 3) : "") + "," +
                    (s.batteryPct >= 0 ? std::to_string(s.batteryPct) : "") + "," +
                    (s.battery ? fmt(s.batteryC, 1) : "") + "," + fmt(s.cpu, 3) + "," + fmt(s.gpu, 3) + "," +
                    fmt(s.nsp, 3) + "," + fmt(s.bob, 3) + "," + fmt(s.misc, 3) + "," + fmt(s.other, 3) + "," +
                    fmt(s.cpuCores, 2) + "," + fmt(s.appCores, 2) + "," + fmt(s.childCores, 2) + "," +
                    std::to_string(s.gpuMHz) + "," + mhz;
    if (!state.empty()) r += "," + state;
    return r;
}

void PowerMonitor::pruneOld(const std::string& dir, const std::string& prefix, const std::string& suffix, int keep) {
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() >= prefix.size() + suffix.size() && n.rfind(prefix, 0) == 0 &&
            n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0) {
            files.push_back(e.path());
        }
    }
    if (static_cast<int>(files.size()) <= keep) return;
    std::sort(files.begin(), files.end());  // names carry the date: oldest first
    for (size_t i = 0; i + static_cast<size_t>(keep) < files.size(); ++i) fs::remove(files[i], ec);
}

// Lock order: csvMu_ before mu_ (nothing holds mu_ while taking csvMu_). The main thread only
// ever waits on mu_ for a copy, never on a write: the file
// is written under csvMu_ alone (a slow write must not stall a frame). start() opens / closes the
// file under csvMu_, which happens only when the setting changes.
void PowerMonitor::start(const std::string& csvPath, const std::string& stateHeader) {
    {
        std::lock_guard<std::mutex> fk(csvMu_);
        if (!csvPath.empty() && csvPath_ != csvPath) {
            if (csv_.is_open()) csv_.close();
            csv_.open(csvPath, std::ios::out | std::ios::trunc);
            if (csv_) {
                csv_ << csvHeader(stateHeader) << "\n";
                csv_.flush();
            }
            if (csv_ && csv_.is_open()) {
                std::lock_guard<std::mutex> lk(mu_);
                csvPath_ = csvPath;
            } else {
                if (csv_.is_open()) csv_.close();
                PIXELVR_LOG_WARN("Power log: cannot write %s", csvPath.c_str());
                std::lock_guard<std::mutex> lk(mu_);
                csvPath_.clear();
            }
        } else if (csvPath.empty() && csv_.is_open()) {
            csv_.close();  // keep sampling (the stats overlay), stop writing
            std::lock_guard<std::mutex> lk(mu_);
            csvPath_.clear();
        }
        logging_.store(csv_.is_open(), std::memory_order_release);
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (running_.load(std::memory_order_acquire)) return;
    stopFlag_ = false;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { loop(); });
}

void PowerMonitor::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopFlag_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    {
        std::lock_guard<std::mutex> lk(mu_);
        running_.store(false, std::memory_order_release);
        csvPath_.clear();
    }
    std::lock_guard<std::mutex> fk(csvMu_);
    if (csv_.is_open()) csv_.close();
    logging_.store(false, std::memory_order_release);
}

bool PowerMonitor::logging() const { return logging_.load(std::memory_order_acquire); }

std::string PowerMonitor::csvPath() const {
    std::lock_guard<std::mutex> lk(mu_);
    return csvPath_;
}

void PowerMonitor::setState(const std::string& row) {
    std::lock_guard<std::mutex> lk(mu_);
    state_ = row;
}

PowerMonitor::Sample PowerMonitor::latest() const {
    std::lock_guard<std::mutex> lk(mu_);
    return latest_;
}

void PowerMonitor::loop() {
    const auto t0 = std::chrono::steady_clock::now();
    sample();  // restart the rails' averages and the CPU counters
    auto next = t0 + std::chrono::seconds(1);
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (cv_.wait_until(lk, next, [this] { return stopFlag_; })) return;
        }
        next += std::chrono::seconds(1);
        const auto now = std::chrono::steady_clock::now();
        if (now > next) next = now + std::chrono::seconds(1);  // fell behind (suspend): no burst
        Sample s = sample();
        const double tSec = std::chrono::duration<double>(now - t0).count();
        char clock[16] = "";
        const std::time_t wall = std::time(nullptr);
        std::tm lt{};
#ifdef _WIN32
        const bool haveTm = localtime_s(&lt, &wall) == 0;
#else
        const bool haveTm = localtime_r(&wall, &lt) != nullptr;
#endif
        if (haveTm) std::strftime(clock, sizeof(clock), "%H:%M:%S", &lt);
        std::string state;
        {
            std::lock_guard<std::mutex> lk(mu_);
            latest_ = s;
            state = state_;
        }
        if (logging_.load(std::memory_order_acquire)) {
            const std::string line = csvRow(tSec, clock, s, state) + "\n";
            std::lock_guard<std::mutex> fk(csvMu_);
            if (csv_.is_open()) {
                csv_ << line;
                csv_.flush();  // a crash or power-off keeps everything up to the last second
            }
        }
    }
}

}  // namespace pixelvr
