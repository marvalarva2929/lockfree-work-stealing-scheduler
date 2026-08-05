# Lock-Free Work-Stealing Task Scheduler

A work-stealing thread pool built on a lock-free Chase-Lev deque, with a
mutex-based work-stealing pool as a controlled baseline, and a benchmark
harness that measures both against `std::sort` on a parallel mergesort.

The interesting result here is **negative and reproducible**, so it is reported
as prominently as the wins. See [Findings](#findings).

## Layout

| Path | What |
|---|---|
| `LockFreeWorkStealingThreadPool.cpp` | Chase-Lev deque: owner pops back (LIFO), thieves steal front (FIFO) |
| `WorkStealingThreadPool.cpp` | Same structure, per-queue mutexes — the A/B control |
| `mergesort_test.cpp` | Correctness suite + original timing harness |
| `bench/pool.hpp` | Both pools with compile-time-gated deque instrumentation |
| `bench/pool_bench.cpp` | Full harness: correctness gate, scaling / granularity / crossover sweeps |
| `bench/confirm.cpp` | Isolated repeatability check on the headline config |
| `bench/raw_results.txt`, `bench/results.csv` | Unedited output |

```sh
make test    # correctness
make bench   # full sweep, writes bench/results.csv
```

## Method

- **Correctness gate before timing.** 7 cases (random, sorted, reverse, all-equal,
  single, empty, 100K) × 4 thread counts × both pools. Timing does not start
  unless every configuration passes; a failure aborts the run.
- **Min of 25 runs**, with median and p99 also reported. Scheduler noise is
  one-sided, so the minimum is the cleanest estimate of true cost.
- **Every pool warmed** before the timed region — thread creation is a fixed
  startup cost and would otherwise be charged to throughput.
- **A/B configs differ in exactly one variable.** Instrumentation is a
  `constexpr` template flag, so timed runs carry zero counter overhead and
  profiled runs are the same source.

### Machine

| | |
|---|---|
| CPU | Apple M4 — 10 logical cores, **4 performance + 6 efficiency** |
| OS / compiler | macOS 26.5 / clang 21.1.7 |
| Flags | `-O2 -std=c++20 -pthread` |

**Two harness requirements could not be met on this hardware, and the numbers
should be read with that in mind:**

- **Thread pinning is unavailable.** `thread_policy_set(THREAD_AFFINITY_POLICY)`
  returns `KERN_NOT_SUPPORTED` (46) on Apple Silicon. The harness sets QoS
  `USER_INTERACTIVE` to bias toward performance cores; that is the only lever.
- **Frequency scaling / turbo could not be disabled.** It was **not** disabled.

The cores are also heterogeneous, so "10 cores" is not 10 equal cores and
linear scaling is not the ceiling.

## Findings

### 1. Scaling comes from per-worker queues, not from making them lock-free

n = 10M, grain = 8192, min of 25:

| threads | lock-free | mutex | lock-free vs 1 thread |
|---|---|---|---|
| 1 | 644.5 ms | 646.2 ms | 1.00x |
| 2 | 340.1 ms | 340.4 ms | 1.89x |
| 4 | 197.6 ms | 219.6 ms | 3.26x |
| 8 | 153.2 ms | 159.3 ms | 4.21x |
| 10 | 138.1 ms | 138.2 ms | **4.67x** |

**4.67x on 10 cores (4P + 6E).** The two pools track each other within noise at
every thread count in this sweep — the scaling is attributable to splitting one
shared queue into per-worker deques, which both designs do. Removing the mutex
from those deques is a separate change, and its effect is much smaller (below).

### 2. Headline throughput, measured in isolation

Sections A and C of the sweep disagreed by 26% on the *identical* configuration
(138.1 ms vs 109.0 ms), which is thermal drift across a ~10 minute back-to-back
run on hardware whose clocks cannot be fixed. Re-measured standalone, 4
independent trials of min-of-25:

| trial | `std::sort` | lock-free | mutex |
|---|---|---|---|
| 1 | 291.4 ms | 121.1 ms (2.41x) | 142.3 ms (2.05x) |
| 2 | 291.5 ms | 123.1 ms (2.37x) | 145.4 ms (2.01x) |
| 3 | 290.6 ms | 126.1 ms (2.31x) | 139.9 ms (2.08x) |
| 4 | 290.6 ms | 122.0 ms (2.38x) | 139.9 ms (2.08x) |

**~2.4x over `std::sort` at 10M elements.** The lock-free deque is ~14% faster
than the mutex pool on the minimum — but only ~3% on the median (150.9 ms vs
155.2 ms), so the advantage is concentrated in the best case rather than the
typical one.

Against the hand-written serial mergesort the same run reads ~10x, but that
baseline is itself 4.2x slower than `std::sort` (1221 ms vs 291 ms). `std::sort`
is the honest comparison and is what is quoted above.

### 3. Task-granularity crossover

n = 10M, 10 threads, varying elements per leaf task:

| grain | lock-free | vs `std::sort` |
|---|---|---|
| 64 | 697.2 ms | 0.42x |
| 256 | 236.8 ms | 1.23x |
| 1024 | 159.9 ms | 1.81x |
| 4096 | 142.2 ms | 2.04x |
| 16384 | 138.2 ms | 2.10x |
| 262144 | **127.8 ms** | **2.27x** |
| 1048576 | 136.3 ms | 2.13x |

Below ~1K elements per task, scheduling overhead dominates and the parallel
sort loses to `std::sort` outright. Throughput plateaus above ~4K and peaks at
256K; past that there are too few tasks to fill 10 workers.

By input size, the parallel pool does not overtake `std::sort` until
**~500K elements** (9.92 ms vs 14.15 ms); at 100K it is 4x *slower*.

### 4. Deque instrumentation — the pool is overwhelmingly spinning

Steal count, CAS-failure count, and empty-pop count, straight off the deque:

| workload | local pops | steals | CAS failures | empty pops | steal rate |
|---|---|---|---|---|---|
| mergesort n=10M | 4,040 | 54 | 9 | 1,138,673 | **1.3%** |
| mergesort n=1M | 230 | 24 | 11 | 123,752 | 9.4% |
| fine-grain n=10M | 32,702 | 64 | 12 | 1,125,831 | 0.2% |

Two things fall out of this:

- **Steals are rare** — 1.3% of successful acquisitions at the default
  configuration, 0.2–9.4% across workloads. Divide-and-conquer mergesort
  self-balances, so victim selection almost never has to do real work.
- **>99% of pop attempts find nothing.** Over a million empty pops against
  ~4,000 useful ones. The workers have no condition variable and spin
  continuously, and each spin on the lock-free deque costs a `seq_cst`
  decrement-then-load. That traffic is a plausible explanation for why removing
  the deque mutex buys so little: the deque is barely the bottleneck.
- **CAS failures are in single digits.** The owner/thief single-element race is
  real and must be handled for correctness, but it essentially never fires
  here — it is not a hot path.

## Implementation notes

**The owner/thief single-element race.** The owner's `popBack` decrements
`back` *before* loading `front`; both must be `seq_cst`. This is a store
followed by a load to a *different* location, and only `seq_cst` prevents that
reordering — `acquire`/`release` is provably insufficient. When the decrement
leaves exactly one element, owner and thief are contending for the same task,
and the owner resolves it by CAS-ing `front` forward exactly as a thief would:
whoever wins takes the task, the loser restores `back` and reports empty.

`front`/`back` are unbounded monotonic counters, masked only when indexing the
ring buffer, so the emptiness tests stay correct across wraparound.

### Two deliberate changes from the original implementation

- **`rand()` → thread-local `mt19937` in the steal loop.** `rand()` takes a libc
  lock, which puts a mutex directly into the "lock-free" steal path.
- **`MAX_TASKS_PER_THREAD` 64 → 1024.** `pushBack` has no capacity check, so a
  deep enough recursion silently overwrites live tasks. Raising the bound gives
  headroom for the fine-grain sweeps; the missing bounds check is a latent bug
  in the original either way.
