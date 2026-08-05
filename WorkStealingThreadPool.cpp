#include <cstdlib>
#include <deque>
#include <mutex>
#include <atomic>
#include <vector>
#include <thread>

using namespace std;

thread_local int ID = -1;

class ThreadPool {
	private:
		vector<mutex> mtx;
		vector<thread> workers;
		vector<deque<function<void(ThreadPool * t)>>> dq;
		int numWorkers;
		atomic<bool> stopped{false};

		void pushTask(int i, function<void(ThreadPool * t)> func) {
			dq[i].push_front(func);
		}

		function<void(ThreadPool * t)> getTaskBack(int i) {
			auto ex = dq[i].back();
			dq[i].pop_back();

			return ex;
		}

		function<void(ThreadPool * t)> getTaskFront(int i) {
			auto ex = dq[i].front();
			dq[i].pop_front();
			return ex;
		}

		int getQ() {
			return rand() % (numWorkers + 1);
		}

	public:

		ThreadPool(int n): mtx(n+1), dq(n+1), numWorkers(n) { // the n + 1 th queue is for the global queue
			for (int i = 0; i < n; i++) {
				workers.emplace_back([this, i] {
						ID = i;
						while (!stopped.load()) {
							unique_lock lock(mtx[i]);

							if (dq[i].size()) { // check own queue
								auto ex = getTaskBack(i);
								lock.unlock();
								ex(this);
							} else {
								lock.unlock();

								if (mtx[numWorkers].try_lock()) { // check global queue
									if (dq[numWorkers].size()) {
										auto ex = dq[numWorkers].front();
										dq[numWorkers].pop_front();
										mtx[numWorkers].unlock();
										ex(this);
										continue;
									}
									mtx[numWorkers].unlock();
								}

								for (int i = 0; i < 10; i++) { // try 5 different queues to steal from
									int j = getQ();
									if (j == ID) continue;
									if (mtx[j].try_lock()) {
										function<void(ThreadPool * t)> ex;
										if (dq[j].size())
											ex = getTaskFront(j);
										mtx[j].unlock();
										if (ex) {
											ex(this);
											break;
										}
									}
								} // set to spin to keep looking for tasks
							}

						}
					});
			}
		}

		void place(function<void(ThreadPool * t)> func) {
			int i = ID;
			if (!(ID >= 0 && ID < numWorkers)) // external task
				i = numWorkers;
			unique_lock lock(mtx[i]);
			pushTask(i, func);
			lock.unlock();
		}

		~ThreadPool() {
			stopped.store(true);
			for (int i = 0; i < numWorkers; i++) {
				workers[i].join();
			}
		}
};
