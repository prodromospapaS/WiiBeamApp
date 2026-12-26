#pragma once
#include <cstdlib>
inline void *MEMAllocFromDefaultHeapEx(size_t n, int a) { return aligned_alloc(a, (n + a - 1) / a * a); }
inline void MEMFreeToDefaultHeap(void *p) { free(p); }
