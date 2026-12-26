#pragma once
#include <cstdint>
typedef int IOSError;
constexpr IOSError IOS_ERROR_OK = 0;
struct IOSVec { void *vaddr; uint32_t len; };
int IOS_IoctlvAsync(int, uint32_t, uint32_t, uint32_t, IOSVec *, void (*)(IOSError, void *), void *);
