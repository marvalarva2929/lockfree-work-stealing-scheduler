// Focused repeatability check on the single headline config:
// n=10M, 10 threads, grain=8192. Sections A and C of pool_bench disagreed by
// 26% on this exact configuration, so measure it in isolation several times.
#include "pool.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <future>
#include <random>
#include <vector>
using namespace std::chrono;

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

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    const int N = 10'000'000, GRAIN = 1 << 13, T = 10, RUNS = 25;
    std::mt19937 rng(42); std::uniform_int_distribution<int> d(0, 1'000'000);
    std::vector<int> v(N); for (auto& x : v) x = d(rng);

    auto meas = [&](auto fn) {
        std::vector<double> ts;
        for (int r = 0; r < RUNS; r++) {
            auto tmp = v;
            auto t0 = high_resolution_clock::now();
            fn(tmp);
            ts.push_back(duration<double, std::milli>(high_resolution_clock::now() - t0).count());
        }
        std::sort(ts.begin(), ts.end());
        return std::tuple{ts.front(), ts[ts.size()/2], ts.back()};
    };

    std::printf("%-6s %-10s %9s %9s %9s\n", "trial", "config", "min", "median", "max");
    for (int trial = 1; trial <= 4; trial++) {
        auto [a1,a2,a3] = meas([](std::vector<int>& x){ std::sort(x.begin(), x.end()); });
        auto [b1,b2,b3] = meas([&](std::vector<int>& x){ LockFreePool<false> p(T); parallel_sort(p,x,GRAIN); });
        auto [c1,c2,c3] = meas([&](std::vector<int>& x){ MutexPool<false> p(T); parallel_sort(p,x,GRAIN); });
        std::printf("%-6d %-10s %9.1f %9.1f %9.1f\n", trial, "std::sort", a1,a2,a3);
        std::printf("%-6d %-10s %9.1f %9.1f %9.1f   (%.2fx vs std)\n", trial, "lockfree", b1,b2,b3, a1/b1);
        std::printf("%-6d %-10s %9.1f %9.1f %9.1f   (%.2fx vs std)\n", trial, "mutex",    c1,c2,c3, a1/c1);
    }
}
