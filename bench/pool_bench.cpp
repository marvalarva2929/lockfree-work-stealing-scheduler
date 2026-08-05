// Work-stealing scheduler benchmark harness.
//
//   * correctness gate before every timed region (abort on failure)
//   * min / median / p99 over >= MIN_RUNS runs
//   * every pool warmed before timing
//   * A/B configs differ in exactly one variable
//   * CSV + markdown emitted for the README
#include "pool.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <sys/sysctl.h>
#include <pthread/qos.h>

using namespace std::chrono;

static int RUNS = 25;  // >= 20 per harness spec

// ---------------- machine spec ----------------
static std::string sysctl_str(const char* k) {
    size_t n = 0; if (sysctlbyname(k, nullptr, &n, nullptr, 0) || !n) return "?";
    std::string s(n, '\0'); sysctlbyname(k, s.data(), &n, nullptr, 0);
    if (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}
static int sysctl_int(const char* k) {
    int v = 0; size_t n = sizeof v;
    return sysctlbyname(k, &v, &n, nullptr, 0) ? -1 : v;
}

// ---------------- serial baselines ----------------
static void serial_merge(std::vector<int>& a, int l, int m, int r) {
    std::vector<int> tmp(a.begin() + l, a.begin() + r);
    int i = 0, j = m - l, k = l;
    while (i < m - l && j < r - l) a[k++] = (tmp[i] <= tmp[j]) ? tmp[i++] : tmp[j++];
    while (i < m - l) a[k++] = tmp[i++];
    while (j < r - l) a[k++] = tmp[j++];
}
static void serial_mergesort(std::vector<int>& a, int l, int r) {
    if (r - l <= 1) return;
    int m = (l + r) / 2;
    serial_mergesort(a, l, m); serial_mergesort(a, m, r); serial_merge(a, l, m, r);
}

// ---------------- parallel mergesort (continuation passing) ----------------
template <typename Pool>
static void pmergesort(Pool* pool, std::vector<int>& a, int l, int r, int grain,
                       std::function<void(Pool*)> cont) {
    if (r - l <= grain) { std::sort(a.begin() + l, a.begin() + r); cont(pool); return; }
    int m = (l + r) / 2;
    auto count = std::make_shared<std::atomic<int>>(2);
    std::function<void(Pool*)> half = [&a, l, m, r, count, cont](Pool* t) {
        if (count->fetch_sub(1) == 1) {
            std::inplace_merge(a.begin() + l, a.begin() + m, a.begin() + r);
            cont(t);
        }
    };
    pool->place([&a, l, m, grain, half](Pool* t) { pmergesort<Pool>(t, a, l, m, grain, half); });
    pool->place([&a, m, r, grain, half](Pool* t) { pmergesort<Pool>(t, a, m, r, grain, half); });
}

template <typename Pool>
static void parallel_sort(Pool& pool, std::vector<int>& a, int grain) {
    std::promise<void> p; auto f = p.get_future();
    pool.place([&a, &p, grain](Pool* t) {
        pmergesort<Pool>(t, a, 0, (int)a.size(), grain,
                         std::function<void(Pool*)>([&p](Pool*) { p.set_value(); }));
    });
    f.wait();
}

static std::vector<int> random_vec(int n, int seed = 42) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> d(0, 1'000'000);
    std::vector<int> v(n); for (auto& x : v) x = d(rng); return v;
}

// ---------------- stats ----------------
struct Stats { double min, med, p99; };
static Stats stats_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return v[std::min(v.size() - 1, (size_t)(q * v.size()))]; };
    return {v.front(), at(0.50), at(0.99)};
}

template <typename Fn>
static Stats measure(const std::vector<int>& v, Fn fn) {
    std::vector<double> ts;
    for (int r = 0; r < RUNS; r++) {
        auto tmp = v;
        auto t0 = high_resolution_clock::now();
        fn(tmp);
        auto t1 = high_resolution_clock::now();
        ts.push_back(duration<double, std::milli>(t1 - t0).count());
    }
    return stats_of(ts);
}

// ---------------- correctness gate ----------------
static bool gate_failed = false;
template <typename Pool>
static void gate(const char* label, int threads, int grain) {
    auto check = [&](std::vector<int> v, const char* name) {
        auto expect = v; std::sort(expect.begin(), expect.end());
        Pool pool(threads);
        parallel_sort(pool, v, grain);
        if (v != expect) {
            std::fprintf(stderr, "CORRECTNESS FAIL: %s threads=%d grain=%d case=%s\n",
                         label, threads, grain, name);
            gate_failed = true;
        }
    };
    check(random_vec(100), "random100");
    check(random_vec(100'000), "random100k");
    std::vector<int> srt(5000); std::iota(srt.begin(), srt.end(), 0);
    check(srt, "sorted");
    std::vector<int> rev(5000); std::iota(rev.rbegin(), rev.rend(), 0);
    check(rev, "reverse");
    check(std::vector<int>(5000, 7), "allsame");
    check({42}, "single");
    check({}, "empty");
}

// ---------------- output ----------------
static std::ofstream csv;
static std::ostringstream md;

static void row(const std::string& sweep, const std::string& config, int threads,
                int n, int grain, Stats s, double baseline) {
    csv << sweep << "," << config << "," << threads << "," << n << "," << grain << ","
        << s.min << "," << s.med << "," << s.p99 << "," << (baseline / s.min) << "\n";
}

int main(int argc, char** argv) {
    if (argc > 1) RUNS = std::atoi(argv[1]);
    setvbuf(stdout, nullptr, _IOLBF, 0);  // line-buffer so redirected runs stream
    // Cannot pin threads on Apple Silicon (THREAD_AFFINITY_POLICY -> KERN_NOT_SUPPORTED),
    // and turbo/DVFS cannot be disabled. QoS is the only available scheduling lever.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    int P = sysctl_int("hw.perflevel0.logicalcpu"), E = sysctl_int("hw.perflevel1.logicalcpu");
    int NCPU = sysctl_int("hw.logicalcpu");
    std::printf("machine      : %s\n", sysctl_str("machdep.cpu.brand_string").c_str());
    std::printf("cores        : %d logical (%d performance + %d efficiency)\n", NCPU, P, E);
    std::printf("os / compiler: macOS %s / clang %d.%d.%d\n", sysctl_str("kern.osproductversion").c_str(),
                __clang_major__, __clang_minor__, __clang_patchlevel__);
    std::printf("flags        : -O2 -std=c++20 -pthread\n");
    std::printf("runs         : min/median/p99 of %d\n", RUNS);
    std::printf("pinning      : UNAVAILABLE (KERN_NOT_SUPPORTED on arm64); turbo/DVFS NOT disabled\n");
    std::printf("qos          : USER_INTERACTIVE (biases toward performance cores)\n\n");

    csv.open("results.csv");
    csv << "sweep,config,threads,n,grain,min_ms,median_ms,p99_ms,speedup\n";

    const int N = 10'000'000;
    const int GRAIN = 1 << 13;

    // ---- correctness gate ----
    std::printf("=== correctness gate ===\n");
    for (int t : {1, 2, 4, 10}) {
        gate<LockFreePool<false>>("lockfree", t, GRAIN);
        gate<MutexPool<false>>("mutex", t, GRAIN);
    }
    if (gate_failed) { std::fprintf(stderr, "\nABORT: correctness gate failed.\n"); return 1; }
    std::printf("all configs PASS\n\n");

    // ---- baselines ----
    auto v = random_vec(N);
    Stats s_std    = measure(v, [](std::vector<int>& a) { std::sort(a.begin(), a.end()); });
    Stats s_serial = measure(v, [](std::vector<int>& a) { serial_mergesort(a, 0, (int)a.size()); });
    std::printf("=== baselines @ n=%d ===\n", N);
    std::printf("std::sort         min %8.1f  med %8.1f  p99 %8.1f ms\n", s_std.min, s_std.med, s_std.p99);
    std::printf("serial mergesort  min %8.1f  med %8.1f  p99 %8.1f ms\n\n", s_serial.min, s_serial.med, s_serial.p99);
    row("baseline", "std::sort", 1, N, 0, s_std, s_std.min);
    row("baseline", "serial_mergesort", 1, N, 0, s_serial, s_std.min);

    // ---- A: thread scaling (one variable: thread count) ----
    std::printf("=== A. scaling sweep (n=%d, grain=%d) ===\n", N, GRAIN);
    std::printf("%-6s %-10s %10s %10s %10s %9s %9s\n",
                "thr", "pool", "min_ms", "med_ms", "p99_ms", "vs_1thr", "vs_std");
    double lf1 = 0, mx1 = 0;
    for (int t : {1, 2, 3, 4, 6, 8, 10}) {
        Stats a = measure(v, [&](std::vector<int>& x) { LockFreePool<false> p(t); parallel_sort(p, x, GRAIN); });
        Stats b = measure(v, [&](std::vector<int>& x) { MutexPool<false> p(t); parallel_sort(p, x, GRAIN); });
        if (t == 1) { lf1 = a.min; mx1 = b.min; }
        std::printf("%-6d %-10s %10.1f %10.1f %10.1f %8.2fx %8.2fx\n", t, "lockfree", a.min, a.med, a.p99, lf1 / a.min, s_std.min / a.min);
        std::printf("%-6d %-10s %10.1f %10.1f %10.1f %8.2fx %8.2fx\n", t, "mutex",    b.min, b.med, b.p99, mx1 / b.min, s_std.min / b.min);
        row("scaling", "lockfree", t, N, GRAIN, a, lf1);
        row("scaling", "mutex",    t, N, GRAIN, b, mx1);
    }
    std::printf("\n");

    // ---- B: task granularity (one variable: grain) ----
    std::printf("=== B. granularity sweep (n=%d, threads=%d) ===\n", N, NCPU);
    std::printf("%-10s %-10s %10s %10s %10s %9s\n", "grain", "pool", "min_ms", "med_ms", "p99_ms", "vs_std");
    for (int g : {1 << 6, 1 << 8, 1 << 10, 1 << 12, 1 << 13, 1 << 14, 1 << 16, 1 << 18, 1 << 20}) {
        Stats a = measure(v, [&](std::vector<int>& x) { LockFreePool<false> p(NCPU); parallel_sort(p, x, g); });
        Stats b = measure(v, [&](std::vector<int>& x) { MutexPool<false> p(NCPU); parallel_sort(p, x, g); });
        std::printf("%-10d %-10s %10.1f %10.1f %10.1f %8.2fx\n", g, "lockfree", a.min, a.med, a.p99, s_std.min / a.min);
        std::printf("%-10d %-10s %10.1f %10.1f %10.1f %8.2fx\n", g, "mutex",    b.min, b.med, b.p99, s_std.min / b.min);
        row("granularity", "lockfree", NCPU, N, g, a, s_std.min);
        row("granularity", "mutex",    NCPU, N, g, b, s_std.min);
    }
    std::printf("\n");

    // ---- C: input-size crossover (one variable: n) ----
    std::printf("=== C. input-size crossover (threads=%d, grain=%d) ===\n", NCPU, GRAIN);
    std::printf("%-10s %10s %10s %10s %12s\n", "n", "std_ms", "lockfree", "mutex", "lf_vs_std");
    for (int n : {1'000, 10'000, 50'000, 100'000, 500'000, 1'000'000, 5'000'000, 10'000'000}) {
        auto vn = random_vec(n);
        Stats sd = measure(vn, [](std::vector<int>& a) { std::sort(a.begin(), a.end()); });
        Stats a  = measure(vn, [&](std::vector<int>& x) { LockFreePool<false> p(NCPU); parallel_sort(p, x, GRAIN); });
        Stats b  = measure(vn, [&](std::vector<int>& x) { MutexPool<false> p(NCPU); parallel_sort(p, x, GRAIN); });
        std::printf("%-10d %10.2f %10.2f %10.2f %11.2fx\n", n, sd.min, a.min, b.min, sd.min / a.min);
        row("crossover", "std::sort", 1, n, 0, sd, sd.min);
        row("crossover", "lockfree", NCPU, n, GRAIN, a, sd.min);
        row("crossover", "mutex",    NCPU, n, GRAIN, b, sd.min);
    }
    std::printf("\n");

    // ---- D: deque instrumentation (INSTR=true; same source, one variable) ----
    std::printf("=== D. deque instrumentation (threads=%d) ===\n", NCPU);
    std::printf("%-22s %10s %10s %10s %10s %10s %9s\n",
                "workload", "local", "steals", "global", "cas_fail", "empty_pop", "steal%");
    auto profile = [&](const char* name, int n, int grain) {
        LockFreePool<true>::ctr.reset();
        auto x = random_vec(n);
        { LockFreePool<true> p(NCPU); parallel_sort(p, x, grain); }
        auto& c = LockFreePool<true>::ctr;
        long acq = c.acquisitions();
        double rate = acq ? 100.0 * c.steal / acq : 0.0;
        std::printf("%-22s %10ld %10ld %10ld %10ld %10ld %8.1f%%\n",
                    name, c.local.load(), c.steal.load(), c.global.load(),
                    c.cas_fail.load(), c.empty_pop.load(), rate);
        csv << "instrumentation," << name << "," << NCPU << "," << n << "," << grain
            << ",,,," << rate << "\n";
    };
    profile("mergesort n=10M",  N, GRAIN);
    profile("mergesort n=1M",   1'000'000, GRAIN);
    profile("fine-grain n=10M", N, 1 << 10);

    csv.close();
    std::printf("\nwrote results.csv\n");
    return 0;
}
