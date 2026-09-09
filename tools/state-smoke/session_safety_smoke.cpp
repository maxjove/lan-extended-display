#include "../../windows-host/host-ui/session_safety.h"
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

int main() {
    using led::host::ScopeExit;
    using led::host::guardWorker;
    std::atomic<int> failure{0};
    for (const char* stage : {"input", "ACK", "encode"}) {
        failure = 0;
        std::thread worker([&] {
            guardWorker(failure, stage, [] { throw std::bad_alloc(); });
        });
        worker.join();
        if (failure != 2) return 1;
    }
    guardWorker(failure, "secondary", [] { throw std::runtime_error("test"); });
    if (failure != 2) return 2; // Preserve the more informative OOM failure.
    failure = 0;
    guardWorker(failure, "other", [] { throw 42; });
    if (failure != 3) return 3;

    // A capture-thread allocation failure must wake/join an idle encoder
    // before its condition variable, task storage or thread is destroyed.
    bool joined = false;
    try {
        std::mutex mutex;
        std::condition_variable cv;
        bool stop = false;
        std::thread encoder([&] {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return stop; });
        });
        ScopeExit cleanup([&] {
            { std::lock_guard lock(mutex); stop = true; }
            cv.notify_one();
            encoder.join();
            joined = true;
        });
        throw std::bad_alloc();
    } catch (const std::bad_alloc&) {}
    if (!joined) return 4;
    int count = 0;
    { ScopeExit cleanup([&] { ++count; }); cleanup.run(); cleanup.run(); }
    if (count != 1) return 5;
    return 0;
}
