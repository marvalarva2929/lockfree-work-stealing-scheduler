#include "WorkStealingThreadPool.cpp"
#include "LockFreeWorkStealingThreadPool.cpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <random>
#include <vector>

using namespace std::chrono;

// ---- Serial mergesort ----

void serial_merge(vector<int>& arr, int left, int mid, int right) {
    vector<int> tmp(arr.begin() + left, arr.begin() + right);
    int i = 0, j = mid - left, k = left;
    while (i < mid - left && j < right - left) {
        if (tmp[i] <= tmp[j]) arr[k++] = tmp[i++];
        else arr[k++] = tmp[j++];
    }
    while (i < mid - left) arr[k++] = tmp[i++];
    while (j < right - left) arr[k++] = tmp[j++];
}

void serial_mergesort(vector<int>& arr, int left, int right) {
    if (right - left <= 1) return;
    int mid = (left + right) / 2;
    serial_mergesort(arr, left, mid);
    serial_mergesort(arr, mid, right);
    serial_merge(arr, left, mid, right);
}

// ---- Parallel mergesort (templated on pool type) ----

const int THRESHOLD = 1 << 13;

template<typename Pool>
void pmergesort(Pool* pool, vector<int>& arr, int left, int right,
                function<void(Pool*)> cont) {
    if (right - left <= THRESHOLD) {
        sort(arr.begin() + left, arr.begin() + right);
        cont(pool);
        return;
    }

    int mid = (left + right) / 2;
    auto count = make_shared<atomic<int>>(2);

    function<void(Pool*)> on_half_done = [&arr, left, mid, right, count, cont](Pool* t) {
        if (count->fetch_sub(1) == 1) {
            inplace_merge(arr.begin() + left, arr.begin() + mid, arr.begin() + right);
            cont(t);
        }
    };

    pool->place([&arr, left, mid, on_half_done](Pool* t) {
        pmergesort<Pool>(t, arr, left, mid, on_half_done);
    });
    pool->place([&arr, mid, right, on_half_done](Pool* t) {
        pmergesort<Pool>(t, arr, mid, right, on_half_done);
    });
}

template<typename Pool>
void parallel_sort(vector<int>& arr) {
    Pool pool(thread::hardware_concurrency());
    promise<void> p;
    auto f = p.get_future();

    pool.place([&arr, &p](Pool* t) {
        pmergesort<Pool>(t, arr, 0, arr.size(),
            function<void(Pool*)>([&p](Pool*) { p.set_value(); }));
    });

    f.wait();
}

// ---- Helpers ----

vector<int> random_vec(int n, int seed = 42) {
    mt19937 rng(seed);
    uniform_int_distribution<int> dist(0, 1'000'000);
    vector<int> v(n);
    for (auto& x : v) x = dist(rng);
    return v;
}

// ---- Tests ----

template<typename Pool>
void test(const string& label, const string& name, vector<int> v) {
    auto v2 = v;
    serial_mergesort(v, 0, v.size());
    parallel_sort<Pool>(v2);
    bool pass = (v == v2);
    cout << "[" << label << "] " << name << ": " << (pass ? "PASS" : "FAIL") << "\n";
}

template<typename Pool>
void run_correctness_tests(const string& label) {
    cout << "=== Correctness [" << label << "] ===\n";

    test<Pool>(label, "random 100",       random_vec(100));
    test<Pool>(label, "random 10,000",    random_vec(10'000));
    test<Pool>(label, "random 1,000,000", random_vec(1'000'000));

    vector<int> already(1000);
    iota(already.begin(), already.end(), 0);
    test<Pool>(label, "already sorted", already);

    vector<int> rev(1000);
    iota(rev.rbegin(), rev.rend(), 0);
    test<Pool>(label, "reverse sorted", rev);

    test<Pool>(label, "all same",       vector<int>(1000, 7));
    test<Pool>(label, "single element", {42});
    test<Pool>(label, "empty",          {});

    cout << "\n";
}

// ---- Benchmarks ----
// Each configuration is run `RUNS` times and the minimum is reported.
// Minimum filters out OS scheduling noise — it represents the run where
// the CPU was most available, giving a stable lower bound.

const int RUNS = 5;

// Returns the minimum time in ms over RUNS runs of fn(fresh_copy_of_v)
template<typename Fn>
double measure(const vector<int>& v, Fn fn) {
    double best = numeric_limits<double>::max();
    for (int r = 0; r < RUNS; r++) {
        auto tmp = v;
        auto t0 = high_resolution_clock::now();
        fn(tmp);
        auto t1 = high_resolution_clock::now();
        best = min(best, duration<double, milli>(t1 - t0).count());
    }
    return best;
}

void benchmark(int n) {
    auto v = random_vec(n);

    // warm up thread pools so first-run thread-creation cost isn't measured
    { auto tmp = v; parallel_sort<ThreadPool>(tmp); }
    { auto tmp = v; parallel_sort<LockFreeThreadPool>(tmp); }

    double std_ms    = measure(v, [](vector<int>& a) { sort(a.begin(), a.end()); });
    double serial_ms = measure(v, [](vector<int>& a) { serial_mergesort(a, 0, a.size()); });
    double mutex_ms  = measure(v, [](vector<int>& a) { parallel_sort<ThreadPool>(a); });
    double lf_ms     = measure(v, [](vector<int>& a) { parallel_sort<LockFreeThreadPool>(a); });

    auto col = [](double ms, double base) {
        cout << fixed << setprecision(1) << setw(8) << ms << "ms"
             << " (" << setprecision(2) << setw(4) << base / ms << "x)";
    };

    cout << "n=" << setw(10) << n << "  ";
    cout << "std_sort:"; col(std_ms, serial_ms);
    cout << "  serial:"; col(serial_ms, serial_ms);
    cout << "  mutex:";  col(mutex_ms, serial_ms);
    cout << "  lockfree:"; col(lf_ms, serial_ms);
    cout << "\n";
}

void run_benchmarks() {
    int hw = thread::hardware_concurrency();
    cout << "=== Benchmarks (" << hw << " threads, min of " << RUNS << " runs) ===\n";
    cout << "  (speedup is relative to serial mergesort)\n\n";

    for (int n : {100'000, 500'000, 1'000'000, 5'000'000, 10'000'000})
        benchmark(n);

    cout << "\n";
}

int main() {
    run_correctness_tests<ThreadPool>("ThreadPool");
    run_correctness_tests<LockFreeThreadPool>("LockFreeThreadPool");
    run_benchmarks();
    return 0;
}
