#pragma once

#include <atomic>
#include <cstdio>
#include <new>
#include <utility>

namespace led::host {

// No std::function or allocating Status/string on the low-memory path.
template<class F>
class ScopeExit {
public:
    explicit ScopeExit(F cleanup) noexcept : cleanup_(std::move(cleanup)) {}
    ScopeExit(const ScopeExit&) = delete;
    ~ScopeExit() noexcept { run(); }
    void run() noexcept {
        if (!active_) return;
        active_ = false;
        try { cleanup_(); }
        catch (...) { std::fputs("host cleanup failed\n", stderr); }
    }
private:
    F cleanup_;
    bool active_{true};
};

// Workers report failure to the owner, which stops and joins all workers.
// Keep exit 2 distinct so diagnostics can identify memory exhaustion.
template<class F>
void guardWorker(std::atomic<int>& failure, const char* stage, F&& work) noexcept {
    try { work(); }
    catch (const std::bad_alloc&) {
        failure.store(2);
        std::fputs(stage, stderr);
        std::fputs(": memory allocation failed (bad_alloc)\n", stderr);
        std::fflush(stderr);
    }
    catch (...) {
        int expected = 0;
        failure.compare_exchange_strong(expected, 3);
        std::fputs(stage, stderr);
        std::fputs(": unexpected worker exception\n", stderr);
        std::fflush(stderr);
    }
}

} // namespace led::host
