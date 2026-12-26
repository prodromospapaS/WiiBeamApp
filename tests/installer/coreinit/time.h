// Time runs 200 times faster here, so the five-minute limit takes 1.5 seconds. One tick is a pretend microsecond.
#pragma once
#include <chrono>
#include <cstdint>
typedef int64_t OSTime;
inline OSTime OSGetTime() {
    return 200 * std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#define OSTicksToSeconds(t) ((t) / 1000000)
#define OSMillisecondsToTicks(ms) ((ms) * 1000)
