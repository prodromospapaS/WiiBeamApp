#pragma once
#include <cstdint>
typedef int FSAClientHandle;
struct FSADeviceInfo { uint64_t deviceSizeInSectors; uint32_t deviceSectorSize; };
inline void FSAInit() {}
inline int FSAAddClient(void *) { return 1; }
inline void FSADelClient(int) {}
inline int FSAGetFreeSpaceSize(int, const char *, uint64_t *f) { *f = 1; return 0; }
inline int FSAGetDeviceInfo(int, const char *, FSADeviceInfo *) { return 0; }
