// Chase-Lev work-stealing pools, instrumented.
//
// Logic is byte-for-byte the algorithm from the original
// WorkStealingThreadPool.cpp / LockFreeWorkStealingThreadPool.cpp. The only
// addition is a compile-time INSTR flag that gates atomic counters, so timed
// runs and profiled runs are the same source with exactly one variable changed.
#pragma once
#include <atomic>
#include <array>
#include <deque>
#include <functional>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

inline constexpr int MAX_TASKS_PER_THREAD = 1024;
inline constexpr int MASK = MAX_TASKS_PER_THREAD - 1;

struct Counters {
    std::atomic<long> local{0};      // owner popped from its own deque
    std::atomic<long> steal{0};      // thief successfully stole
    std::atomic<long> global{0};     // task taken from the global overflow queue
    std::atomic<long> cas_fail{0};   // CAS lost (owner/thief contention)
    std::atomic<long> empty_pop{0};  // pop found nothing
    void reset() { local = steal = global = cas_fail = empty_pop = 0; }
    long acquisitions() const { return local + steal + global; }
};

// ---------------- lock-free (Chase-Lev) ----------------

template <bool INSTR>
class LockFreePool {
public:
    static inline Counters ctr;
    using Task = std::function<void(LockFreePool*)>;

private:
    std::vector<std::array<Task, MAX_TASKS_PER_THREAD>> dq;
    std::vector<std::atomic<int>> backp, frontp;
    std::vector<std::thread> workers;
    std::deque<Task> global_queue;
    std::mutex global_mtx;
    int numWorkers;
    std::atomic<bool> stopped{false};

    static inline thread_local int TID = -1;

    void pushBack(int i, Task f) {
        int b = backp[i].load();
        dq[i][b & MASK] = std::move(f);
        backp[i].store(b + 1, std::memory_order_release);
    }

    // Owner only — pop from back (LIFO).
    Task popBack(int i) {
        int b = backp[i].load(std::memory_order_acquire);
        backp[i].store(b - 1, std::memory_order_seq_cst);
        int f = frontp[i].load(std::memory_order_seq_cst);  // must load AFTER decrement

        if (b == f) {
            backp[i].store(f, std::memory_order_release);
            if constexpr (INSTR) ctr.empty_pop++;
            return nullptr;
        }
        int new_b = b - 1;
        if (f > new_b) {
            backp[i].store(f, std::memory_order_release);
            if constexpr (INSTR) ctr.empty_pop++;
            return nullptr;
        }
        Task ret = dq[i][new_b & MASK];
        if (new_b == f) {  // last element — race with thieves
            if (!frontp[i].compare_exchange_strong(f, f + 1, std::memory_order_seq_cst)) {
                backp[i].store(new_b + 1, std::memory_order_release);
                if constexpr (INSTR) { ctr.cas_fail++; ctr.empty_pop++; }
                return nullptr;
            }
            backp[i].store(new_b + 1, std::memory_order_release);
        }
        if constexpr (INSTR) ctr.local++;
        return ret;
    }

    // Thieves only — steal from front (FIFO).
    Task popFront(int i) {
        int b = backp[i].load(std::memory_order_acquire);
        int f = frontp[i].load(std::memory_order_acquire);
        if (b <= f) { if constexpr (INSTR) ctr.empty_pop++; return nullptr; }
        Task ret = dq[i][f & MASK];
        if (!frontp[i].compare_exchange_strong(f, f + 1, std::memory_order_seq_cst)) {
            if constexpr (INSTR) ctr.cas_fail++;
            return nullptr;
        }
        if constexpr (INSTR) ctr.steal++;
        return ret;
    }

public:
    explicit LockFreePool(int n)
        : dq(n), backp(n), frontp(n), numWorkers(n) {
        for (int i = 0; i < n; i++) {
            workers.emplace_back([this, i] {
                TID = i;
                // thread-local RNG: rand() serializes on a libc lock and would
                // put a mutex back into the "lock-free" steal path.
                std::mt19937 rng(0x9E3779B9u ^ (unsigned)i);
                std::uniform_int_distribution<int> pick(0, numWorkers - 1);
                while (!stopped.load(std::memory_order_relaxed)) {
                    if (auto t = popBack(i)) { t(this); continue; }
                    if (global_mtx.try_lock()) {
                        if (!global_queue.empty()) {
                            auto g = std::move(global_queue.front());
                            global_queue.pop_front();
                            global_mtx.unlock();
                            if constexpr (INSTR) ctr.global++;
                            g(this);
                            continue;
                        }
                        global_mtx.unlock();
                    }
                    for (int k = 0; k < 10; k++) {
                        int j = pick(rng);
                        if (j == i) continue;
                        if (auto s = popFront(j)) { s(this); break; }
                    }
                }
            });
        }
    }

    void place(Task f) {
        if (TID >= 0 && TID < numWorkers) pushBack(TID, std::move(f));
        else { std::lock_guard<std::mutex> lk(global_mtx); global_queue.push_back(std::move(f)); }
    }

    ~LockFreePool() {
        stopped.store(true);
        for (auto& t : workers) t.join();
    }
};

// ---------------- mutex baseline ----------------

template <bool INSTR>
class MutexPool {
public:
    static inline Counters ctr;
    using Task = std::function<void(MutexPool*)>;

private:
    std::vector<std::mutex> mtx;
    std::vector<std::deque<Task>> dq;
    std::vector<std::thread> workers;
    int numWorkers;
    std::atomic<bool> stopped{false};
    static inline thread_local int TID = -1;

public:
    explicit MutexPool(int n) : mtx(n + 1), dq(n + 1), numWorkers(n) {
        for (int i = 0; i < n; i++) {
            workers.emplace_back([this, i] {
                TID = i;
                std::mt19937 rng(0x9E3779B9u ^ (unsigned)i);
                std::uniform_int_distribution<int> pick(0, numWorkers);
                while (!stopped.load(std::memory_order_relaxed)) {
                    std::unique_lock lk(mtx[i]);
                    if (!dq[i].empty()) {
                        auto t = std::move(dq[i].back());
                        dq[i].pop_back();
                        lk.unlock();
                        if constexpr (INSTR) ctr.local++;
                        t(this);
                        continue;
                    }
                    lk.unlock();
                    if (mtx[numWorkers].try_lock()) {
                        if (!dq[numWorkers].empty()) {
                            auto g = std::move(dq[numWorkers].front());
                            dq[numWorkers].pop_front();
                            mtx[numWorkers].unlock();
                            if constexpr (INSTR) ctr.global++;
                            g(this);
                            continue;
                        }
                        mtx[numWorkers].unlock();
                    }
                    bool got = false;
                    for (int k = 0; k < 10 && !got; k++) {
                        int j = pick(rng);
                        if (j == i) continue;
                        if (mtx[j].try_lock()) {
                            Task s;
                            if (!dq[j].empty()) { s = std::move(dq[j].front()); dq[j].pop_front(); }
                            else if constexpr (INSTR) ctr.cas_fail++;  // failed acquire attempt
                            mtx[j].unlock();
                            if (s) { if constexpr (INSTR) ctr.steal++; s(this); got = true; }
                        } else if constexpr (INSTR) ctr.cas_fail++;
                    }
                    if constexpr (INSTR) if (!got) ctr.empty_pop++;
                }
            });
        }
    }

    void place(Task f) {
        int i = (TID >= 0 && TID < numWorkers) ? TID : numWorkers;
        std::lock_guard lk(mtx[i]);
        if (i == numWorkers) dq[i].push_back(std::move(f));
        else dq[i].push_front(std::move(f));
    }

    ~MutexPool() {
        stopped.store(true);
        for (auto& t : workers) t.join();
    }
};
