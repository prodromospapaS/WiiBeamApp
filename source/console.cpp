#include "console.h"
#include "ui.h"
#include <algorithm>
#include <coreinit/filesystem_fsa.h>
#include <coreinit/ios.h>
#include <coreinit/mcp.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <mocha/mocha.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace {
bool mocha = false;
constexpr uint32_t MCP_INSTALL_ASYNC = 0x81;
constexpr uint32_t MCP_PATH_SIZE = 0x27F;

struct AlignedFree {
    void operator()(void *p) const { MEMFreeToDefaultHeap(p); }
};
template <typename T> std::unique_ptr<T, AlignedFree> aligned(size_t bytes) {
    void *p = MEMAllocFromDefaultHeapEx(bytes, 0x40);
    if (!p) throw Error("The console is out of memory.");
    memset(p, 0, bytes);
    return std::unique_ptr<T, AlignedFree>(static_cast<T *>(p));
}

struct Mcp {
    int handle = MCP_Open();
    Mcp() {
        if (handle < 0) throw Error("The system installer could not be opened.");
    }
    ~Mcp() { MCP_Close(handle); }
};

std::string code(int32_t e) {
    char s[16];
    snprintf(s, sizeof s, "0x%08X", (unsigned) e);
    return s;
}

bool exists(const std::string &p) {
    struct stat st {};
    return stat(p.c_str(), &st) == 0;
}

std::string xmlText(const std::string &file, const std::string &tag) {
    std::string text;
    if (FILE *f = fopen(file.c_str(), "rb")) {
        char chunk[2048];
        for (size_t n; text.size() < 65536 && (n = fread(chunk, 1, sizeof chunk, f)) > 0;) text.append(chunk, n);
        fclose(f);
    }
    size_t at = text.find("<" + tag + " ");
    if (at == std::string::npos) return "";
    at = text.find('>', at);
    size_t end = at == std::string::npos ? at : text.find('<', at);
    if (end == std::string::npos) return "";
    std::string out = text.substr(at + 1, end - at - 1);
    for (char &c : out)
        if (c == '\n' || c == '\r') c = ' ';
    return out;
}

struct InstallState {
    volatile bool done = false;
    volatile IOSError result = IOS_ERROR_OK;
};

void installDone(IOSError result, void *context) {
    auto *s = static_cast<InstallState *>(context);
    s->result = result;
    s->done = true;
}
} // namespace

namespace console {
void init() {
    mocha = Mocha_InitLibrary() == MOCHA_RESULT_SUCCESS;
    if (mocha) {
        Mocha_MountFS("storage_usb", nullptr, "/vol/storage_usb01");
        Mocha_MountFS("storage_mlc", nullptr, "/vol/storage_mlc01");
    }
}

void cleanup() {
    if (!mocha) return;
    Mocha_UnmountFS("storage_usb");
    Mocha_UnmountFS("storage_mlc");
    Mocha_DeInitLibrary();
}

bool signaturePatches() {
    char env[0x100]{};
    if (!mocha || Mocha_GetEnvironmentPath(env, sizeof env) != MOCHA_RESULT_SUCCESS) return false;
    return exists(std::string(env) + "/modules/setup/01_sigpatches.rpx");
}

bool usbAttached() { return exists("storage_usb:/usr"); }

std::vector<Title> wiiTitles() {
    if (!mocha) throw Error("Aroma's MochaPayload is needed to read installed titles. Update Aroma and try again.");
    Mcp mcp;
    int count = MCP_TitleCount(mcp.handle);
    std::vector<Title> out;
    if (count <= 0) return out;
    uint32_t bytes = count * sizeof(MCPTitleListType), found = 0;
    auto list = aligned<MCPTitleListType>(bytes);
    if (MCP_TitleList(mcp.handle, &found, list.get(), bytes) < 0) throw Error("Installed titles could not be listed.");
    for (uint32_t i = 0; i < found && i < (uint32_t) count; i++) {
        const auto &t = list.get()[i];
        std::string path(t.path, strnlen(t.path, sizeof t.path));
        std::string folder, device;
        if (path.rfind("/vol/storage_usb01", 0) == 0) {
            folder = "storage_usb:" + path.substr(18);
            device = "USB";
        } else if (path.rfind("/vol/storage_mlc01", 0) == 0) {
            folder = "storage_mlc:" + path.substr(18);
            device = "NAND";
        } else {
            continue;
        }
        if (!exists(folder + "/code/fw.img") || !exists(folder + "/code/htk.bin")) continue;
        std::string name = xmlText(folder + "/meta/meta.xml", "shortname_en");
        const bool injected = path.find("/00050002/") != std::string::npos;
        out.push_back({folder, name.empty() ? path : name, device, injected, path, t.titleId,
                       injected ? "Wii" : "Wii VC"});
    }
    std::sort(out.begin(), out.end(), [](auto &a, auto &b) {
        if (a.injected != b.injected) return !a.injected; // official Wii VC titles first
        return a.name < b.name;
    });
    return out;
}

std::vector<Title> installedTitles() {
    if (!mocha) throw Error("Aroma's MochaPayload is needed to read installed titles. Update Aroma and try again.");
    Mcp mcp;
    int count = MCP_TitleCount(mcp.handle);
    std::vector<Title> out;
    if (count <= 0) return out;
    uint32_t bytes = count * sizeof(MCPTitleListType), found = 0;
    auto list = aligned<MCPTitleListType>(bytes);
    if (MCP_TitleList(mcp.handle, &found, list.get(), bytes) < 0) throw Error("Installed titles could not be listed.");
    for (uint32_t i = 0; i < found && i < (uint32_t) count; i++) {
        const auto &t = list.get()[i];
        const uint32_t high = (uint32_t) (t.titleId >> 32);
        if (high != 0x00050000 && high != 0x00050002 && high != 0x0005000E && high != 0x0005000C) continue;
        std::string path(t.path, strnlen(t.path, sizeof t.path));
        std::string folder, device;
        if (path.rfind("/vol/storage_usb01", 0) == 0) {
            folder = "storage_usb:" + path.substr(18);
            device = "USB";
        } else if (path.rfind("/vol/storage_mlc01", 0) == 0) {
            folder = "storage_mlc:" + path.substr(18);
            device = "NAND";
        } else {
            continue;
        }
        const bool isWii = exists(folder + "/code/fw.img") && exists(folder + "/code/htk.bin");
        const bool injected = high == 0x00050002;
        std::string kind = isWii                  ? (injected ? "Wii" : "Wii VC")
                           : high == 0x0005000E   ? "Update"
                           : high == 0x0005000C   ? "DLC"
                           : high == 0x00050002   ? "Wii U Demo"
                                                  : "Wii U";
        std::string name = xmlText(folder + "/meta/meta.xml", "shortname_en");
        if (name.empty()) {
            char tid[20];
            snprintf(tid, sizeof tid, "%016llX", (unsigned long long) t.titleId);
            name = tid;
        }
        out.push_back({folder, name, device, injected, path, t.titleId, kind});
    }
    std::sort(out.begin(), out.end(), [](auto &a, auto &b) {
        if (a.name != b.name) return a.name < b.name;
        return a.kind < b.kind;
    });
    return out;
}

void uninstallTitle(const Title &t) {
    if (!mocha) throw Error("Aroma's MochaPayload is needed to uninstall titles. Update Aroma and try again.");
    if (t.rawPath.empty()) throw Error("This title cannot be uninstalled.");
    Mcp mcp;
    auto info = aligned<MCPInstallTitleInfo>(sizeof(MCPInstallTitleInfo));
    int e = MCP_UninstallTitleAsync(mcp.handle, t.rawPath.c_str(), info.get());
    if (e < 0) throw Error("The uninstall could not start (" + code(e) + ").");
    auto check = aligned<MCPTitleListType>(sizeof(MCPTitleListType));
    for (int i = 0; i < 300; i++) { // up to 30 seconds
        if (t.titleId && MCP_GetTitleInfo(mcp.handle, t.titleId, check.get()) < 0) return;
        OSSleepTicks(OSMillisecondsToTicks(100));
    }
}

Keys keys() {
    auto otp = aligned<WiiUConsoleOTP>(sizeof(WiiUConsoleOTP));
    if (!mocha || Mocha_ReadOTP(otp.get()) != MOCHA_RESULT_SUCCESS)
        throw Error("The console keys could not be read. Update Aroma and try again.");
    Keys k;
    memcpy(k.wii.data(), otp->wiiBank.commonKey, 16);
    memcpy(k.wiiu.data(), otp->wiiUBank.wiiUCommonKey, 16);
    memset(otp.get(), 0, sizeof(WiiUConsoleOTP));
    return k;
}

bool sdSpace(uint64_t &free, uint64_t &total) {
    free = total = 0;
    FSAInit();
    const FSAClientHandle client = FSAAddClient(nullptr);
    if (client < 0) return false;
    FSADeviceInfo info{};
    const bool ok = FSAGetFreeSpaceSize(client, "/vol/external01", &free) >= 0;
    if (ok && FSAGetDeviceInfo(client, "/vol/external01", &info) >= 0)
        total = info.deviceSizeInSectors * info.deviceSectorSize;
    FSADelClient(client);
    return ok;
}

uint64_t freeSpace(const std::string &folder) {
    if (folder.rfind("fs:/vol/external01", 0) == 0) { // statvfs() refuses the SD card
        uint64_t free = 0, total = 0;
        return sdSpace(free, total) ? free : UINT64_MAX;
    }
    struct statvfs s {};
    if (statvfs(folder.c_str(), &s) != 0) return UINT64_MAX; // unknown: let the write itself decide
    return (uint64_t) s.f_bavail * (s.f_frsize ? s.f_frsize : s.f_bsize);
}

void install(const std::string &folderOnSd, bool usb, const std::string &name) {
    Mcp mcp;
    const std::string path = "/vol/app_sd/" + folderOnSd;
    auto info = aligned<MCPInstallInfo>(sizeof(MCPInstallInfo));
    if (int e = MCP_InstallGetInfo(mcp.handle, path.c_str(), info.get()))
        throw Error("The console does not accept this package (" + code(e) + ").");
    auto target = usb ? MCP_INSTALL_TARGET_USB : MCP_INSTALL_TARGET_MLC;
    if (int e = MCP_InstallSetTargetDevice(mcp.handle, target))
        throw Error("The install location is not available (" + code(e) + ").");
    if (int e = MCP_InstallSetTargetUsb(mcp.handle, target))
        throw Error("The install location is not available (" + code(e) + ").");

    auto pathBuffer = aligned<char>(0x280);
    auto vec = aligned<IOSVec>(0x40);
    auto progress = aligned<MCPInstallProgress>(0x40);
    snprintf(pathBuffer.get(), MCP_PATH_SIZE, "%s", path.c_str());
    vec->vaddr = pathBuffer.get();
    vec->len = MCP_PATH_SIZE;
    InstallState state;
    if (int e = IOS_IoctlvAsync(mcp.handle, MCP_INSTALL_ASYNC, 1, 0, vec.get(), installDone, &state))
        throw Error("The install could not start (" + code(e) + ").");
    while (!state.done) { // must finish: the system still uses the buffers above
        MCP_InstallGetProgress(mcp.handle, progress.get());
        bool known = progress->inProgress == 1;
        ui::report(name, known ? progress->sizeProgress : 0, known ? progress->sizeTotal : 0);
        OSSleepTicks(OSMillisecondsToTicks(50));
    }
    const uint32_t e = (uint32_t) state.result;
    if (!e) return;
    if (e == 0xFFFCFFE9) throw Error("The install location cannot be used. Is the USB drive connected?");
    if (e == 0xFFFCFFE4) throw Error("There is not enough space to install this game.");
    if ((e & 0xFFFF0000) == 0xFFFB0000)
        throw Error("The console refused the package (" + code(e) +
                    "). Check that Aroma's signature patches are active.");
    throw Error("The install failed (" + code(e) + ").");
}

void removeFolder(const std::string &folder) {
    if (DIR *d = opendir(folder.c_str())) {
        std::vector<std::string> names;
        while (dirent *e = readdir(d))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.push_back(e->d_name);
        closedir(d);
        for (auto &n : names) {
            const std::string p = folder + "/" + n;
            // Recurse into subdirectories: unlink() cannot remove a directory, so without this a folder with
            // subfolders (e.g. a base title's code/content/meta) is never cleared and the later mkdir fails.
            struct stat st {};
            if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                removeFolder(p);
            else
                unlink(p.c_str());
        }
        rmdir(folder.c_str());
    }
}
} // namespace console
