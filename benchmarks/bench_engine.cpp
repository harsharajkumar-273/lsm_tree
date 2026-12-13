// End-to-end engine benchmark with fsync ON, on a recorded and (optionally) pinned machine.
//
// bench_durability measures the WAL append path in isolation with a memtable large
// enough that nothing flushes. This harness measures the whole LSMEngine the way an
// application would use it: durable puts that trigger real memtable flushes (fsynced
// SSTables + directory fsync) and leveled compaction, then point reads, range scans
// and crash-restart recovery on the resulting tree.
//
// What "fixed hardware" means here: the harness cannot make a machine fixed, so it
//   * prints the CPU model, core count, RAM, kernel and the filesystem/device under the
//     data directory, plus the measured fdatasync floor, so two result files can be
//     compared only when those lines match;
//   * can pin itself to a CPU set (--cpus 0,1 or 0-3) so the scheduler does not move it;
//   * refuses to run on tmpfs/ramfs, where fsync is a no-op and the numbers would be fiction;
//   * uses fresh directories, a fixed RNG seed, and reports median (min-max) over --runs.
//
// Phases per run (all on one engine, in this order):
//   fill-durable   N puts, Durability::Durable, T threads        (fsync per ack, group commit)
//   point-hit      N/2 random gets of keys that exist
//   point-miss     N/2 random gets of keys that do not exist
//   scan           N/100 scans of 100 consecutive keys
//   recover        destroy the engine and reopen the directory (WAL replay + SSTable load)
// plus, for contrast, fill-async+sync: N puts in Async mode followed by one sync() barrier
// (same promise at the end, no fsync per ack).
#include "../src/db/lsm_engine.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <fcntl.h>
#include <thread>
#include <unistd.h>
#include <vector>

using Clock = std::chrono::steady_clock;
static double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }
static double us(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::micro>(b - a).count(); }

static std::string key(size_t i) { char b[32]; snprintf(b, sizeof b, "key%013zu", i); return b; }       // 16 bytes
static std::string missKey(size_t i) { char b[32]; snprintf(b, sizeof b, "key%013zuX", i); return b; }  // sorts between real keys, never present

static double median(std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
static double pct(std::vector<double>& v, double p) { return v[std::min(v.size() - 1, (size_t)(v.size() * p))]; }
static std::string cell(std::vector<double>& v, const char* fmt) {
    char b[128]; snprintf(b, sizeof b, fmt, median(v), *std::min_element(v.begin(), v.end()), *std::max_element(v.begin(), v.end())); return b;
}

static std::string readFirst(const char* path, const char* prefix = nullptr) {
    std::ifstream f(path); std::string line;
    while (std::getline(f, line)) if (!prefix || line.rfind(prefix, 0) == 0) return line;
    return "?";
}

static std::vector<int> parseCpus(const std::string& s) {
    std::vector<int> out; std::stringstream ss(s); std::string t;
    while (std::getline(ss, t, ',')) {
        auto d = t.find('-');
        if (d == std::string::npos) out.push_back(std::stoi(t));
        else for (int c = std::stoi(t.substr(0, d)); c <= std::stoi(t.substr(d + 1)); ++c) out.push_back(c);
    }
    return out;
}

static std::string fsInfo(const std::string& dir, bool& fsyncMeaningful) {
    struct stat st; std::string dev = "?", fstype = "?";
    fsyncMeaningful = true;
    if (stat(dir.c_str(), &st) != 0) return "?";
    std::ifstream mi("/proc/self/mountinfo"); std::string line;
    unsigned maj = major(st.st_dev), mnr = minor(st.st_dev);
    while (std::getline(mi, line)) {
        unsigned a, b; char mp[512]; int id, pid;
        if (sscanf(line.c_str(), "%d %d %u:%u %*s %511s", &id, &pid, &a, &b, mp) == 5 && a == maj && b == mnr) {
            size_t pos = line.find(" - "); std::istringstream rest(line.substr(pos + 3)); rest >> fstype >> dev;
        }
    }
    if (fstype == "tmpfs" || fstype == "ramfs") fsyncMeaningful = false;
    std::string sys = "/sys/dev/block/" + std::to_string(maj) + ":" + std::to_string(mnr) + "/queue/rotational";
    return dev + " (" + fstype + "), rotational=" + readFirst(sys.c_str());
}

static double fdatasyncFloorUs(const std::string& dir) {
    std::filesystem::create_directories(dir);
    int fd = open((dir + "/probe").c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    char b[512] = {1}; std::vector<double> v;
    for (int i = 0; i < 300; ++i) {
        auto t0 = Clock::now();
        if (write(fd, b, sizeof b) < 0) break;
        fdatasync(fd);
        v.push_back(us(t0, Clock::now()));
    }
    close(fd); std::filesystem::remove_all(dir);
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct FillResult { double ack_s, sync_s; std::vector<double> lat; size_t sstables; };

static FillResult fill(LSMEngine& db, size_t n, const std::string& val, int threads) {
    std::atomic<size_t> next{0};
    std::vector<std::vector<double>> lats(threads);
    std::vector<std::thread> ts;
    auto t0 = Clock::now();
    for (int t = 0; t < threads; ++t) ts.emplace_back([&, t] {
        lats[t].reserve(n / threads + 1);
        for (;;) {
            size_t i = next.fetch_add(1);
            if (i >= n) break;
            std::string k = key(i);
            auto a = Clock::now();
            db.put(k, val);
            lats[t].push_back(us(a, Clock::now()));
        }
    });
    for (auto& th : ts) th.join();
    auto t1 = Clock::now();
    db.sync();                                   // no-op in Durable mode; the barrier in Async mode
    auto t2 = Clock::now();
    FillResult r{secs(t0, t1), secs(t1, t2), {}, db.sstableCount()};
    for (auto& l : lats) r.lat.insert(r.lat.end(), l.begin(), l.end());
    return r;
}

int main(int argc, char** argv) {
    std::string dir = "/var/tmp/lsm_bench_engine";
    size_t n = 20000, vsize = 256, memtable = size_t(1) << 20; int runs = 5;
    std::vector<int> threadCounts = {1, 8}; std::string cpus;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto val = [&] { return std::string(argv[++i]); };
        if (a == "--dir") dir = val();
        else if (a == "--ops") n = std::stoul(val());
        else if (a == "--value") vsize = std::stoul(val());
        else if (a == "--memtable") memtable = std::stoul(val());
        else if (a == "--runs") runs = std::stoi(val());
        else if (a == "--cpus") cpus = val();
        else if (a == "--threads") { threadCounts.clear(); std::stringstream s(val()); std::string t; while (std::getline(s, t, ',')) threadCounts.push_back(std::stoi(t)); }
        else if (a == "--quick") { n = 2000; runs = 2; threadCounts = {1, 4}; }
        else { std::cerr << "usage: bench_engine [--dir D] [--ops N] [--value B] [--memtable B] [--runs R] [--threads a,b] [--cpus 0-3] [--quick]\n"; return 2; }
    }
    std::filesystem::create_directories(dir);
    bool meaningful; std::string fs = fsInfo(dir, meaningful);
    if (!meaningful) {
        std::cerr << "refusing to run: " << dir << " is on " << fs << ", where fsync does nothing. Use --dir on a disk-backed filesystem.\n";
        return 1;
    }
    if (!cpus.empty()) {
        cpu_set_t set; CPU_ZERO(&set);
        for (int c : parseCpus(cpus)) CPU_SET(c, &set);
        if (sched_setaffinity(0, sizeof set, &set) != 0) { perror("sched_setaffinity"); return 1; }
    }
    struct utsname u; uname(&u);
    std::cout << "# Engine benchmark, fsync on\n\n## Environment\n";
    std::cout << "- CPU: " << readFirst("/proc/cpuinfo", "model name") << " (" << std::thread::hardware_concurrency() << " hardware threads";
    { cpu_set_t s; sched_getaffinity(0, sizeof s, &s); std::cout << ", " << CPU_COUNT(&s) << " usable" << (cpus.empty() ? "" : ", pinned to " + cpus); }
    std::cout << ")\n- RAM: " << readFirst("/proc/meminfo", "MemTotal") << "\n- Kernel: " << u.sysname << " " << u.release << "\n";
    std::cout << "- Storage under " << dir << ": " << fs << "\n";
    std::cout << "- Build: compiler " << __VERSION__
#ifdef NDEBUG
              << ", NDEBUG"
#endif
              << "\n- fdatasync floor (512 B append + fdatasync, median of 300): " << fdatasyncFloorUs(dir + "/probe") << " us\n";
    std::cout << "- Per config: " << n << " puts of " << vsize << " B values (16 B keys), memtable limit " << memtable / 1024
              << " KiB, " << runs << " fresh-directory runs, median (min-max)\n\n";

    const std::string val(vsize, 'v');
    const std::string rd = dir + "/run";
    for (int threads : threadCounts) {
        std::vector<double> d_ack, d_tp, a_ack, a_tp, hit, miss, scn, rec, sst, p50, p99, p999;
        for (int r = 0; r < runs; ++r) {
            // ---- durable fill + read phases
            std::filesystem::remove_all(rd);
            auto db = std::make_unique<LSMEngine>(rd, memtable, WAL::Durability::Durable);
            auto f = fill(*db, n, val, threads);
            std::sort(f.lat.begin(), f.lat.end());
            d_ack.push_back(n / f.ack_s); d_tp.push_back(n / (f.ack_s + f.sync_s)); sst.push_back((double)f.sstables);
            p50.push_back(pct(f.lat, .5)); p99.push_back(pct(f.lat, .99)); p999.push_back(pct(f.lat, .999));

            std::mt19937_64 rng(42);                                   // same access pattern every run
            size_t reads = n / 2, bad = 0;
            auto t0 = Clock::now();
            for (size_t i = 0; i < reads; ++i) if (!db->get(key(rng() % n))) ++bad;
            hit.push_back(reads / secs(t0, Clock::now()));
            t0 = Clock::now();
            for (size_t i = 0; i < reads; ++i) if (db->get(missKey(rng() % n))) ++bad;
            miss.push_back(reads / secs(t0, Clock::now()));
            size_t scans = std::max<size_t>(1, n / 100), got = 0;
            t0 = Clock::now();
            for (size_t i = 0; i < scans; ++i) got += db->scan(key(rng() % (n - 100)), std::nullopt, 100).size();
            scn.push_back(scans / secs(t0, Clock::now()));
            if (bad || got != scans * 100) { std::cerr << "CORRECTNESS FAILURE: " << bad << " wrong point reads, scans returned " << got << "/" << scans * 100 << "\n"; return 1; }

            db.reset();
            t0 = Clock::now();
            db = std::make_unique<LSMEngine>(rd, memtable, WAL::Durability::Durable);
            rec.push_back(secs(t0, Clock::now()) * 1000);
            if (!db->get(key(n - 1)) || !db->get(key(0))) { std::cerr << "CORRECTNESS FAILURE: key lost after reopen\n"; return 1; }
            db.reset();

            // ---- async fill + one barrier, for contrast
            std::filesystem::remove_all(rd);
            db = std::make_unique<LSMEngine>(rd, memtable, WAL::Durability::Async);
            auto g = fill(*db, n, val, threads);
            a_ack.push_back(n / g.ack_s); a_tp.push_back(n / (g.ack_s + g.sync_s));
            db.reset();
        }
        std::cout << "### " << threads << " writer thread(s)\n\n| metric | result |\n|---|---:|\n";
        std::cout << "| **durable fill** (ack=durable): ops/s | **" << cell(d_tp, "%.0f** (%.0f–%.0f)") << " |\n";
        std::cout << "| durable fill: put latency p50 / p99 / p99.9 (us), median of runs | " << (long)median(p50) << " / " << (long)median(p99) << " / " << (long)median(p999) << " |\n";
        std::cout << "| SSTables on disk after fill (flushes + compaction) | " << cell(sst, "%.0f (%.0f–%.0f)") << " |\n";
        std::cout << "| async fill + one sync(): ops/s counting the barrier | " << cell(a_tp, "%.0f (%.0f–%.0f)") << " |\n";
        std::cout << "| async fill: ack-only ops/s (not durable yet) | " << cell(a_ack, "%.0f (%.0f–%.0f)") << " |\n";
        std::cout << "| point read, key present: ops/s | " << cell(hit, "%.0f (%.0f–%.0f)") << " |\n";
        std::cout << "| point read, key absent: ops/s | " << cell(miss, "%.0f (%.0f–%.0f)") << " |\n";
        std::cout << "| range scan of 100 keys: scans/s | " << cell(scn, "%.0f (%.0f–%.0f)") << " |\n";
        std::cout << "| reopen after clean shutdown: ms | " << cell(rec, "%.1f (%.1f–%.1f)") << " |\n\n";
    }
    std::filesystem::remove_all(dir);
    return 0;
}
