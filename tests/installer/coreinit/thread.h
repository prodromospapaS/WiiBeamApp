#pragma once
#include <chrono>
#include <thread>
inline void OSSleepTicks(int64_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us / 200)); }
