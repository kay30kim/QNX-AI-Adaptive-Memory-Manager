// AM memory workload that obeys an external max-RAM policy.
//
// RAM target = CENTER + AMPLITUDE * slow(t) * fast(t), clamped to 0..700 MiB: a 3 s carrier whose
// amplitude follows a 30 s sine, i.e. an AM wave around 400 MiB (100..700 MiB).
//
// Policy: a program on the development PC (src-host/policy-AM/policy-am.py) writes the policy file
// /tmp/qnx-policy.conf in QNX (another path can be given as the first argument):
//     version=1
//     seq=3
//     max_ram_mib=250        ("off" = no cap)
// The file is read every 200 ms. The allocation target becomes min(wave, max_ram_mib), so a cap
// clips the peaks of the AM wave. A missing file means no policy (no cap). An invalid file is
// rejected and the policy in force is kept.
//
// Every 500 ms the program prints one "@@M key=value ..." line of exact counters (integers). The
// dashboard writes those lines to app-metrics.csv and does not show them in the output pane.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>
#include <sys/mman.h>

namespace {

volatile std::sig_atomic_t running = 1;

void stop_handler(int) {
    running = 0;
}

using Clock = std::chrono::steady_clock;

constexpr std::size_t MiB = 1024 * 1024;
constexpr std::size_t BLOCK = 1 * MiB;

// Target RAM = CENTER +/- AMPLITUDE MiB = 100..700 MiB.
constexpr double CENTER = 400.0;
constexpr double AMPLITUDE = 300.0;
constexpr double MAX_TARGET = 700.0;   // also the capacity reserved for the block list

constexpr double PERIOD_SLOW = 30.0;   // s: envelope (modulating signal)
constexpr double PERIOD_FAST = 3.0;    // s: carrier

constexpr int INTERVAL_MS = 100;
constexpr std::uint64_t POLICY_EVERY = 2;    // ticks between policy file reads (200 ms)
constexpr std::uint64_t METRIC_EVERY = 5;    // ticks per "@@M" line (500 ms)
constexpr std::uint64_t STATUS_EVERY = 10;   // ticks per human-readable line (1 s)
constexpr long MAX_CAP_MIB = 1048576;        // larger values are rejected as a typo
constexpr double PI = 3.14159265358979323846;

struct Policy {
    long seq = 0;            // 0: no policy in force
    long max_ram_mib = -1;   // -1: no cap
};

std::string describe(const Policy& policy) {
    if (policy.seq == 0) return "none (no cap)";
    std::string cap = policy.max_ram_mib < 0 ? "off" : std::to_string(policy.max_ram_mib) + " MiB";
    return "seq " + std::to_string(policy.seq) + ", max_ram " + cap;
}

// Accepts 1 to 9 decimal digits, up to `limit`.
bool parse_number(const std::string& text, long limit, long& out) {
    if (text.empty() || text.size() > 9) return false;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
    }
    out = std::stol(text);
    return out <= limit;
}

// Parses "key=value" lines; unknown keys and "#" comments are ignored.
bool parse_policy(const std::string& content, Policy& policy, std::string& error) {
    std::istringstream lines(content);
    std::string line, version, seq, cap;
    bool has_cap = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string value = line.substr(eq + 1, 32);
        if (key == "version") version = value;
        else if (key == "seq") seq = value;
        else if (key == "max_ram_mib") { cap = value; has_cap = true; }
    }
    if (version != "1") { error = "unsupported version '" + version + "'"; return false; }
    if (!parse_number(seq, 999999999, policy.seq) || policy.seq == 0) { error = "invalid seq '" + seq + "'"; return false; }
    if (!has_cap) { error = "missing max_ram_mib"; return false; }
    if (cap == "off") policy.max_ram_mib = -1;
    else if (!parse_number(cap, MAX_CAP_MIB, policy.max_ram_mib)) { error = "invalid max_ram_mib '" + cap + "'"; return false; }
    return true;
}

// Reads the policy file and applies it when its content changes. Every change is printed.
class PolicyReader {
public:
    explicit PolicyReader(std::string path) : path_(std::move(path)) {}

    const Policy& current() const { return current_; }

    void poll() {
        std::ifstream file(path_, std::ios::binary);
        if (!file) {
            if (seen_) {
                seen_ = false;
                content_.clear();
                if (current_.seq != 0) {
                    std::cout << "[policy] " << path_ << " removed: no cap (was " << describe(current_) << ")" << std::endl;
                    current_ = Policy{};
                }
            }
            return;
        }
        char buffer[4096];
        file.read(buffer, sizeof buffer);
        std::string content(buffer, static_cast<std::size_t>(file.gcount()));
        if (seen_ && content == content_) return;
        seen_ = true;
        content_ = content;
        Policy next;
        std::string error;
        if (!parse_policy(content, next, error)) {
            std::cout << "[policy] rejected: " << error << "; keeping " << describe(current_) << std::endl;
            return;
        }
        std::cout << "[policy] applied " << describe(next) << " (was " << describe(current_) << ")" << std::endl;
        current_ = next;
    }

private:
    std::string path_;
    std::string content_;   // last content read, valid or not
    bool seen_ = false;
    Policy current_;
};

// Counters of one "@@M" interval.
struct Interval {
    std::uint64_t alloc_ops = 0;        // 1 MiB blocks allocated (mmap + memset)
    std::uint64_t alloc_ns_total = 0;
    std::uint64_t alloc_ns_max = 0;     // slowest block
    std::uint64_t free_ops = 0;         // 1 MiB blocks released (munmap)
    std::uint64_t late_ns_max = 0;      // worst wake-up delay of the 100 ms loop
};

std::uint64_t ns_between(Clock::time_point from, Clock::time_point to) {
    return to > from ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count()) : 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string policy_path = argc > 1 ? argv[1] : "/tmp/qnx-policy.conf";

    std::signal(SIGINT, stop_handler);
    std::signal(SIGTERM, stop_handler);

    std::vector<void*> blocks;

    try {
        blocks.reserve(static_cast<std::size_t>(MAX_TARGET));
    } catch (const std::bad_alloc&) {
        std::cerr << "ERROR: Vector allocation failed\n";
        return 1;
    }

    std::cout << "PID: " << getpid() << '\n';
    std::cout << "AM RAM test started: 100..700 MiB, policy file " << policy_path << std::endl;

    PolicyReader policy(policy_path);
    policy.poll();
    if (policy.current().seq == 0) std::cout << "[policy] none yet: no cap" << std::endl;

    const auto start = Clock::now();
    std::uint64_t tick = 0;
    std::uint64_t metric_seq = 0;
    Interval interval;
    int status = 0;

    while (running) {
        const auto now = Clock::now();
        interval.late_ns_max = std::max(interval.late_ns_max, ns_between(start + std::chrono::milliseconds(tick * INTERVAL_MS), now));

        if (tick % POLICY_EVERY == 0) policy.poll();

        const double t = std::chrono::duration<double>(now - start).count();
        const double slow = std::sin(2.0 * PI * t / PERIOD_SLOW);   // envelope
        const double fast = std::sin(2.0 * PI * t / PERIOD_FAST);   // carrier

        // Clamped so it can never be negative: converting a negative value to size_t wraps to a
        // huge target and allocates until memory runs out.
        const double wave = std::clamp(CENTER + AMPLITUDE * slow * fast, 0.0, MAX_TARGET);
        const std::size_t wave_mib = static_cast<std::size_t>(std::lround(wave));
        const long cap = policy.current().max_ram_mib;
        const std::size_t target = cap < 0 ? wave_mib : std::min(wave_mib, static_cast<std::size_t>(cap));

        // Allocate memory
        while (blocks.size() < target && running) {
            const auto begin = Clock::now();
            void* ptr = mmap(nullptr, BLOCK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (ptr == MAP_FAILED) {
                std::perror("mmap failed");
                status = 1;
                running = 0;
                break;
            }
            std::memset(ptr, 0xAA, BLOCK);   // touch every page so the RAM is really used
            const std::uint64_t took = ns_between(begin, Clock::now());
            blocks.push_back(ptr);
            ++interval.alloc_ops;
            interval.alloc_ns_total += took;
            interval.alloc_ns_max = std::max(interval.alloc_ns_max, took);
        }

        // Release memory
        while (blocks.size() > target) {
            if (munmap(blocks.back(), BLOCK) == -1) {
                std::perror("munmap failed");
                status = 1;
                running = 0;
                break;
            }
            blocks.pop_back();
            ++interval.free_ops;
        }

        ++tick;

        if (tick % METRIC_EVERY == 0) {
            std::cout << "@@M seq=" << ++metric_seq
                      << " t_ns=" << ns_between(start, Clock::now())
                      << " wave_mib=" << wave_mib
                      << " max_ram_mib=" << (cap < 0 ? std::string("off") : std::to_string(cap))
                      << " allocated_bytes=" << blocks.size() * BLOCK
                      << " policy_seq=" << policy.current().seq
                      << " alloc_ops=" << interval.alloc_ops
                      << " alloc_ns_total=" << interval.alloc_ns_total
                      << " alloc_ns_max=" << interval.alloc_ns_max
                      << " free_ops=" << interval.free_ops
                      << " late_ns_max=" << interval.late_ns_max
                      << std::endl;
            interval = Interval{};
        }

        if (tick % STATUS_EVERY == 0) {
            char line[160];
            std::snprintf(line, sizeof line, "t=%.1f s | wave %zu MiB | cap %s | allocated %zu MiB",
                          t, wave_mib, cap < 0 ? "off" : (std::to_string(cap) + " MiB").c_str(), blocks.size());
            std::cout << line << std::endl;
        }

        std::this_thread::sleep_until(start + std::chrono::milliseconds(tick * INTERVAL_MS));
    }

    // Release all memory
    std::cout << "Releasing all memory...\n";

    for (void* ptr : blocks) {
        if (munmap(ptr, BLOCK) == -1) {
            std::perror("munmap cleanup failed");
            status = 1;
        }
    }

    blocks.clear();

    std::cout << "Memory released. Exiting." << std::endl;

    return status;
}
