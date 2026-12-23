#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>
#ifdef __WIIU__
#include <coreinit/thread.h>
#endif

// Threads of equal priority do not interrupt each other on the Wii U, so heavy work steps back for the screen.
inline void background([[maybe_unused]] int priority) {
#ifdef __WIIU__
    OSSetThreadPriority(OSGetCurrentThread(), priority);
    OSSetThreadAffinity(OSGetCurrentThread(), OS_THREAD_ATTRIB_AFFINITY_ANY);
#endif
}

// Memory the SD card driver can use directly, without copying it first.
struct FreeBuffer {
    void operator()(uint8_t *p) const { free(p); }
};
using Buffer = std::unique_ptr<uint8_t[], FreeBuffer>;
inline Buffer buffer(size_t size) {
    auto *p = static_cast<uint8_t *>(aligned_alloc(64, (size + 63) / 64 * 64));
    if (!p) throw std::bad_alloc();
    return Buffer(p);
}

// Splits a loop over all three processor cores.
class Pool {
public:
    Pool() {
        for (int i = 0; i < 2; i++) threads.emplace_back([this] { loop(); });
    }
    ~Pool() {
        {
            std::lock_guard g(lock);
            stop = true;
        }
        wake.notify_all();
        for (auto &t : threads) t.join();
    }
    Pool(const Pool &) = delete;

    // Runs action(0) ... action(count - 1). Actions must not throw.
    void run(int count, const std::function<void(int)> &action) {
        {
            std::lock_guard g(lock);
            job = &action;
            total = count;
            next = 0;
            busy = (int) threads.size();
            round++;
        }
        wake.notify_all();
        for (int i; (i = next++) < count;) action(i);
        std::unique_lock g(lock);
        idle.wait(g, [&] { return busy == 0; });
    }

private:
    void loop() {
        background(20);
        unsigned seen = 0;
        std::unique_lock g(lock);
        while (true) {
            wake.wait(g, [&] { return stop || round != seen; });
            if (stop) return;
            seen = round;
            const auto *action = job;
            const int count = total;
            g.unlock();
            for (int i; (i = next++) < count;) (*action)(i);
            g.lock();
            if (--busy == 0) idle.notify_one();
        }
    }

    std::vector<std::thread> threads;
    std::mutex lock;
    std::condition_variable wake, idle;
    const std::function<void(int)> *job = nullptr;
    std::atomic<int> next{0};
    int total = 0, busy = 0;
    unsigned round = 0;
    bool stop = false;
};
