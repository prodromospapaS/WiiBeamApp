#include "console.h"
#include "pool.h"
#include "ui.h"
#include <algorithm>
#include <atomic>
#include <coreinit/filesystem_fsa.h>
#include <coreinit/ios.h>
#include <coreinit/mcp.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <exception>
#include <memory>
#include <mocha/mocha.h>
#include <mutex>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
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
    std::atomic<bool> done{false}; // set last, from another core
    IOSError result = IOS_ERROR_OK;
};

void installDone(IOSError result, void *context) {
    auto *s = static_cast<InstallState *>(context);
    s->result = result;
    s->done = true;
}

constexpr uint32_t STALL_SECONDS = 300, ABORT_SECONDS = 30;
const char *const STALLED = "The install stopped moving for 5 minutes, so it was cancelled. Check the USB drive and its power, then try again.";
const char *const RESTART = "The Wii U's installer has stopped answering. Restart the console, then add the game again. It will not be downloaded again.";

struct InstallJob {
    std::string path, name;
    bool usb = false;
    std::mutex lock; // guards everything below
    uint64_t done = 0, total = 0;
    uint32_t contents = 0;
    bool abort = false, finished = false;
    std::exception_ptr error;
};

// Written and closed line by line, so the file shows the last step reached. Starts over at each install.
void installLog(const std::string &step, bool first = false) {
    static const OSTime start = OSGetTime();
    if (FILE *f = fopen("fs:/vol/external01/wiibeam/install.log", first ? "w" : "a")) {
        fprintf(f, "%us %s\n", (unsigned) OSTicksToSeconds(OSGetTime() - start), step.c_str());
        fclose(f);
    }
}

uint64_t packageSize(const std::string &folder) {
    uint64_t total = 0;
    if (DIR *d = opendir(folder.c_str())) {
        while (dirent *e = readdir(d)) {
            struct stat st {};
            if (e->d_name[0] != '.' && stat((folder + "/" + e->d_name).c_str(), &st) == 0) total += (uint64_t) st.st_size;
        }
        closedir(d);
    }
    return total;
}

// The system gives a USB drive slot 1 or 2. "storage_usb:" stands for whichever holds the Wii U drive.
std::atomic<int> usbSlot{1};
std::mutex usbLock;

// Readable folder for an installed title's system path, or empty if it is on neither drive.
std::string titleFolder(const std::string &path, std::string &device) {
    if (path.rfind("/vol/storage_usb0", 0) == 0) return device = "USB", "storage_usb:" + path.substr(18);
    if (path.rfind("/vol/storage_mlc01", 0) == 0) return device = "NAND", "storage_mlc:" + path.substr(18);
    return "";
}
} // namespace

namespace console {
void init() {
    mocha = Mocha_InitLibrary() == MOCHA_RESULT_SUCCESS;
    if (mocha) {
        Mocha_MountFS("storage_usb", nullptr, "/vol/storage_usb01");
        Mocha_MountFS("storage_mlc", nullptr, "/vol/storage_mlc01");
        usbAttached(); // finds the slot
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

bool usbAttached() {
    if (!mocha) return false;
    std::lock_guard guard(usbLock);
    if (exists("storage_usb:/usr")) return true;
    for (int slot : {2, 1}) { // ends on slot 1, the usual one
        Mocha_UnmountFS("storage_usb");
        Mocha_MountFS("storage_usb", nullptr, slot == 1 ? "/vol/storage_usb01" : "/vol/storage_usb02");
        usbSlot = slot;
        if (exists("storage_usb:/usr")) return true;
    }
    return false;
}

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
        std::string device;
        const std::string folder = titleFolder(path, device);
        if (folder.empty()) continue;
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
        std::string device;
        const std::string folder = titleFolder(path, device);
        if (folder.empty()) continue;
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

// Runs on a thread of its own, because any call to the system installer can block for good when a drive has a problem.
static void runInstall(InstallJob &job) {
    installLog(job.name + " (" + job.path + ") to " + (job.usb ? "USB" : "console memory"), true);
    if (job.usb && !usbAttached()) throw InstallBlocked("The USB drive was not found. Check its cable, then try again.");
    installLog("USB slot " + std::to_string(usbSlot));
    const uint64_t needed = packageSize("fs:/vol/external01/" + job.path);
    const uint64_t free = freeSpace(job.usb ? "storage_usb:/" : "storage_mlc:/");
    installLog("size " + std::to_string(needed) + ", free " + (free == UINT64_MAX ? "unknown" : std::to_string(free)));
    if (free < needed)
        throw InstallBlocked(job.usb ? "The USB drive does not have enough free space for this game."
                                     : "The console memory does not have enough free space for this game.");

    Mcp mcp;
    const std::string path = "/vol/app_sd/" + job.path;
    auto info = aligned<MCPInstallInfo>(sizeof(MCPInstallInfo));
    if (int e = MCP_InstallGetInfo(mcp.handle, path.c_str(), info.get()))
        throw Error("The console does not accept this package (" + code(e) + ").");
    installLog("package accepted");
    if (int e = MCP_InstallSetTargetDevice(mcp.handle, job.usb ? MCP_INSTALL_TARGET_USB : MCP_INSTALL_TARGET_MLC))
        throw InstallBlocked("The install location is not available (" + code(e) + ").");
    if (int e = MCP_InstallSetTargetUsb(mcp.handle, job.usb ? (int) usbSlot : 0))
        throw InstallBlocked("The install location is not available (" + code(e) + ").");
    installLog("location set");

    auto pathBuffer = aligned<char>(0x280);
    auto vec = aligned<IOSVec>(0x40);
    auto progress = aligned<MCPInstallProgress>(0x40);
    snprintf(pathBuffer.get(), MCP_PATH_SIZE, "%s", path.c_str());
    vec->vaddr = pathBuffer.get();
    vec->len = MCP_PATH_SIZE;
    InstallState state;
    if (int e = IOS_IoctlvAsync(mcp.handle, MCP_INSTALL_ASYNC, 1, 0, vec.get(), installDone, &state))
        throw Error("The install could not start (" + code(e) + ").");
    installLog("started");
    bool aborted = false, moved = false;
    while (!state.done) { // must finish: the system still uses the buffers above
        const bool known = !MCP_InstallGetProgress(mcp.handle, progress.get()) && progress->inProgress == 1;
        bool abort;
        {
            std::lock_guard guard(job.lock);
            if (known) {
                job.done = progress->sizeProgress;
                job.total = progress->sizeTotal;
                job.contents = progress->contentsProgress;
            }
            abort = job.abort;
        }
        if (known && !moved) installLog("writing"), moved = true;
        if (abort && !aborted) {
            aborted = true;
            installLog("no progress, aborting: " + code(MCP_InstallTitleAbort(mcp.handle)));
        }
        OSSleepTicks(OSMillisecondsToTicks(50));
    }
    const uint32_t e = (uint32_t) state.result;
    installLog("result " + code(e));
    if (!e) return;
    if (aborted) throw InstallBlocked(STALLED);
    if (e == 0xFFFCFFE9) throw InstallBlocked("The install location cannot be used. Is the USB drive connected?");
    if (e == 0xFFFCFFE4) throw InstallBlocked("There is not enough space to install this game.");
    if ((e & 0xFFFF0000) == 0xFFFB0000)
        throw Error("The console refused the package (" + code(e) +
                    "). Check that Aroma's signature patches are active.");
    throw Error("The install failed (" + code(e) + ").");
}

void install(const std::string &folderOnSd, bool usb, const std::string &name) {
    static std::atomic<bool> stuck{false}; // an earlier install never let go of the system installer
    if (stuck) throw InstallBlocked(RESTART);
    auto job = std::make_shared<InstallJob>(); // shared, because a stuck thread outlives this function
    job->path = folderOnSd;
    job->name = name;
    job->usb = usb;
    std::thread([job] {
        background(20);
        std::exception_ptr error;
        try {
            runInstall(*job);
        } catch (...) {
            error = std::current_exception();
        }
        std::lock_guard guard(job->lock);
        job->error = error;
        job->finished = true;
    }).detach();

    uint64_t done = 0;
    uint32_t contents = 0;
    OSTime moved = OSGetTime();
    while (true) {
        {
            std::lock_guard guard(job->lock);
            if (job->finished) {
                if (job->error) std::rethrow_exception(job->error);
                return;
            }
            const OSTime now = OSGetTime();
            if (job->done != done || job->contents != contents) {
                done = job->done;
                contents = job->contents;
                if (!job->abort) moved = now;
            }
            const uint32_t still = (uint32_t) OSTicksToSeconds(now - moved);
            if (still >= STALL_SECONDS) job->abort = true;
            if (still >= STALL_SECONDS + ABORT_SECONDS) {
                stuck = true;
                break;
            }
            ui::report(name, job->done, job->total);
        }
        OSSleepTicks(OSMillisecondsToTicks(100));
    }
    installLog("the system installer did not answer");
    throw InstallBlocked(RESTART);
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
