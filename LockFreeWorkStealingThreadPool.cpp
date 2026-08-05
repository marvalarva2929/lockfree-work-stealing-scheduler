#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include <array>
#include <cstdlib>

using namespace std;

const int MAX_TASKS_PER_THREAD = 64;
const int MASK = 63;

thread_local int THREAD_ID = -1;

class LockFreeThreadPool {
	private:
		// backp and frontp are unbounded integers — only masked when indexing the buffer.
		// This keeps f > b and b == f correct across wraparound.
		vector<array<function<void(LockFreeThreadPool*t)>, MAX_TASKS_PER_THREAD>> dq;
		vector<atomic<int>> backp;
		vector<atomic<int>> frontp;
		vector<thread> workers;
		deque<function<void(LockFreeThreadPool*)>> global_queue;
		mutex global_mtx;
		int numWorkers;
		atomic<bool> stopped{false};

		// Owner only — push to back
		void pushBack(int i, function<void(LockFreeThreadPool*t)> func) {
			int b = backp[i].load();
			dq[i][b & MASK] = func;
			backp[i].store(b + 1, memory_order_release);
		}

		// Owner only — pop from back (LIFO)
		function<void(LockFreeThreadPool*t)> popBack(int i) {
			int b = backp[i].load(memory_order_acquire);
			backp[i].store(b - 1, memory_order_seq_cst);

			int f = frontp[i].load(memory_order_seq_cst); // must load AFTER decrement
			if (b == f) { // was empty before decrement
				backp[i].store(f, memory_order_release);
				return nullptr;
			}

			int new_b = b - 1;

			if (f > new_b) { // became empty during decrement
				backp[i].store(f, memory_order_release);
				return nullptr;
			}

			auto ret = dq[i][new_b & MASK];

			if (new_b == f) { // last element — race with thieves
				if (!frontp[i].compare_exchange_strong(f, f + 1, memory_order_seq_cst)) {
					backp[i].store(new_b + 1, memory_order_release);
					return nullptr;
				}
				backp[i].store(new_b + 1, memory_order_release);
			}

			return ret;
		}

		// Thieves only — steal from front (FIFO)
		function<void(LockFreeThreadPool*t)> popFront(int i) {
			int b = backp[i].load(memory_order_acquire);
			int f = frontp[i].load(memory_order_acquire);
			if (b <= f) return nullptr;

			auto ret = dq[i][f & MASK];
			if (!frontp[i].compare_exchange_strong(f, f + 1, memory_order_seq_cst))
				return nullptr;
			return ret;
		}

	public:
		LockFreeThreadPool(int n): dq(n), backp(n), frontp(n), numWorkers(n) {
			for (int i = 0; i < n; i++) {
				workers.emplace_back([this, i] {
					THREAD_ID = i;
					while (!stopped.load()) {
						// 1. Check own queue
						auto task = popBack(i);
						if (task) { task(this); continue; }

						// 2. Check global queue
						if (global_mtx.try_lock()) {
							if (!global_queue.empty()) {
								auto gtask = global_queue.front();
								global_queue.pop_front();
								global_mtx.unlock();
								gtask(this);
								continue;
							}
							global_mtx.unlock();
						}

						// 3. Steal from random workers
						for (int k = 0; k < 10; k++) {
							int j = rand() % numWorkers;
							if (j == i) continue;
							auto stask = popFront(j);
							if (stask) { stask(this); break; }
						}
					}
				});
			}
		}

		void place(function<void(LockFreeThreadPool*)> func) {
			if (THREAD_ID >= 0 && THREAD_ID < numWorkers) {
				pushBack(THREAD_ID, func);
			} else {
				lock_guard<mutex> lock(global_mtx);
				global_queue.push_back(func);
			}
		}

		~LockFreeThreadPool() {
			stopped.store(true);
			for (int i = 0; i < numWorkers; i++)
				workers[i].join();
		}
};
