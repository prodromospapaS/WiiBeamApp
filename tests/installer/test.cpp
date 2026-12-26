// Runs the real source/console.cpp against a pretend system installer: both USB slots, a missing drive, a stall that
// can be aborted, and one where the installer never answers again. Run by tests/run.sh.
#include "../../source/console.h"
#include "../../source/ui.h"
#include <atomic>
#include <coreinit/ios.h>
#include <coreinit/mcp.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
namespace fs = std::filesystem;

enum Mode { Works, Slow, Stalls, Hangs, Refuses };
std::atomic<Mode> mode{Works};
std::atomic<int> progress{0}, targetDevice{-1}, targetUsb{-1}, reports{0};
std::atomic<bool> abortCalled{false};
int driveSlot = 0; // where the Wii U drive really is, 0 = unplugged

namespace ui {
void report(const std::string &, uint64_t, uint64_t, int) { reports++; }
}
int MCP_Open() { return 1; }
void MCP_Close(int) {}
int MCP_TitleCount(int) { return 1; }
int MCP_TitleList(int, uint32_t *n, MCPTitleListType *t, uint32_t) {
    *n = 1;
    t->titleId = 0x0005000010101010ull;
    snprintf(t->path, sizeof t->path, "/vol/storage_usb02/usr/title/00050000/10101010");
    return 0;
}
int MCP_GetTitleInfo(int, uint64_t, MCPTitleListType *) { return -1; }
int MCP_UninstallTitleAsync(int, const char *, MCPInstallTitleInfo *) { return 0; }
int MCP_InstallGetInfo(int, const char *, MCPInstallInfo *) { return 0; }
int MCP_InstallSetTargetDevice(int, MCPInstallTarget t) { return targetDevice = t, 0; }
int MCP_InstallSetTargetUsb(int, int u) { return targetUsb = u, 0; }
int MCP_InstallGetProgress(int, MCPInstallProgress *p) {
    if (mode == Hangs) std::this_thread::sleep_for(std::chrono::hours(1));
    *p = {1, 0, 100, (uint64_t) progress, 1, 0};
    return 0;
}
int MCP_InstallTitleAbort(int) { return abortCalled = true, 0; }
int IOS_IoctlvAsync(int, uint32_t, uint32_t, uint32_t, IOSVec *, void (*done)(IOSError, void *), void *context) {
    progress = 0;
    abortCalled = false;
    std::thread([=] {
        const int step = mode == Slow ? 1000 : 1; // Slow: 200 pretend seconds a step, 10 pretend minutes in all
        for (int i = 0; i < 3 && mode != Stalls && mode != Hangs; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
            progress++;
        }
        while ((mode == Stalls || mode == Hangs) && !abortCalled) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        done(mode == Refuses ? (int) 0xFFFBF446 : mode == Stalls ? -1 : 0, context);
    }).detach();
    return 0;
}
int Mocha_UnmountFS(const char *name) { return fs::remove(std::string(name) + ":") ? 0 : 1; }
int Mocha_MountFS(const char *name, const char *, const char *path) {
    const int slot = std::string(path).find("usb") == std::string::npos ? 9 : path[std::string(path).size() - 1] - '0';
    fs::create_directories("drive");
    fs::create_directories("none");
    fs::create_directories("drive/usr/title/00050000/10101010");
    fs::remove(std::string(name) + ":");
    fs::create_symlink(slot == 9 || slot == driveSlot ? "drive" : "none", std::string(name) + ":");
    return 0;
}

int failures = 0;
void check(bool ok, const char *what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}
enum Outcome { Installed, Blocked, Failed };
Outcome install(bool usb, std::string *why = nullptr) {
    try {
        console::install("wiibeam/install/GAME01", usb, "Game");
        return Installed;
    } catch (const console::InstallBlocked &e) {
        if (why) *why = e.what();
        return Blocked;
    } catch (const Error &) {
        return Failed;
    }
}

int main() {
    fs::create_directories("fs:/vol/external01/wiibeam/install/GAME01");
    std::ofstream("fs:/vol/external01/wiibeam/install/GAME01/title.tmd") << "x";
    console::init();
    check(!console::usbAttached(), "no drive: not attached");
    check(install(true) == Blocked && targetDevice == -1, "no drive: USB install is refused, nothing goes to console memory");
    driveSlot = 2;
    check(console::usbAttached(), "a drive plugged in later, in slot 2, is found");
    check(install(true) == Installed && targetDevice == 1 && targetUsb == 2, "installs to USB slot 2");
    check(console::installedTitles().size() == 1, "titles on slot 2 are listed");
    fs::remove("storage_usb:"), fs::create_symlink("none", "storage_usb:"); // moved to the other slot
    driveSlot = 1;
    check(install(true) == Installed && targetDevice == 1 && targetUsb == 1, "installs to USB slot 1");
    check(install(false) == Installed && targetDevice == 0 && targetUsb == 0, "installs to console memory");
    mode = Slow;
    check(install(true) == Installed && !abortCalled, "a slow install that keeps moving is left alone");
    mode = Refuses;
    check(install(true) == Failed, "a refused package is a real failure");
    mode = Stalls;
    std::string why;
    check(install(true, &why) == Blocked && abortCalled && why.find("5 minutes") != std::string::npos, "a stalled install is aborted");
    mode = Works;
    check(install(true) == Installed, "the next install works after an aborted one");
    mode = Hangs;
    check(install(true, &why) == Blocked && why.find("Restart") != std::string::npos, "an installer that never answers is given up on");
    mode = Works;
    check(install(true) == Blocked, "after that, installs ask for a restart at once");
    check(reports > 0, "progress was reported");
    std::ifstream log("fs:/vol/external01/wiibeam/install.log");
    for (std::string l; std::getline(log, l);) printf("log: %s\n", l.c_str());
    fflush(stdout);
    std::_Exit(failures != 0);
}
