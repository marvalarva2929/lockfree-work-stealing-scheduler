CXX      ?= clang++
CXXFLAGS ?= -std=c++20 -O2 -pthread -Wall

.PHONY: all test bench clean

all: mergesort_test bench/pool_bench

# correctness + the original timing harness
mergesort_test: mergesort_test.cpp WorkStealingThreadPool.cpp LockFreeWorkStealingThreadPool.cpp
	$(CXX) $(CXXFLAGS) mergesort_test.cpp -o $@

# full harness: correctness gate, scaling / granularity / crossover sweeps,
# deque instrumentation, CSV output
bench/pool_bench: bench/pool_bench.cpp bench/pool.hpp
	$(CXX) $(CXXFLAGS) bench/pool_bench.cpp -o $@

test: mergesort_test
	./mergesort_test

bench: bench/pool_bench
	cd bench && ./pool_bench 25

clean:
	rm -f mergesort_test bench/pool_bench bench/results.csv
