// A pretend Wii U system installer, just enough to run source/console.cpp on a PC. See ../test.cpp.
#pragma once
#include <cstdint>
struct MCPInstallInfo { char x[0x27F]; };
struct MCPInstallTitleInfo { char x[0x27F]; };
struct MCPInstallProgress { uint32_t inProgress; uint64_t tid, sizeTotal, sizeProgress; uint32_t contentsTotal, contentsProgress; };
struct MCPTitleListType { uint64_t titleId; char path[56]; };
enum MCPInstallTarget { MCP_INSTALL_TARGET_MLC = 0, MCP_INSTALL_TARGET_USB = 1 };
int MCP_Open();
void MCP_Close(int);
int MCP_TitleCount(int);
int MCP_TitleList(int, uint32_t *, MCPTitleListType *, uint32_t);
int MCP_GetTitleInfo(int, uint64_t, MCPTitleListType *);
int MCP_UninstallTitleAsync(int, const char *, MCPInstallTitleInfo *);
int MCP_InstallGetInfo(int, const char *, MCPInstallInfo *);
int MCP_InstallSetTargetDevice(int, MCPInstallTarget);
int MCP_InstallSetTargetUsb(int, int);
int MCP_InstallGetProgress(int, MCPInstallProgress *);
int MCP_InstallTitleAbort(int);
