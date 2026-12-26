#pragma once
#include <cstddef>
enum MochaUtilsStatus { MOCHA_RESULT_SUCCESS };
struct WiiUConsoleOTP { struct { char commonKey[16]; } wiiBank; struct { char wiiUCommonKey[16]; } wiiUBank; };
inline int Mocha_InitLibrary() { return 0; }
inline void Mocha_DeInitLibrary() {}
int Mocha_MountFS(const char *, const char *, const char *);
int Mocha_UnmountFS(const char *);
inline int Mocha_GetEnvironmentPath(char *, size_t) { return 1; }
inline int Mocha_ReadOTP(WiiUConsoleOTP *) { return 1; }
