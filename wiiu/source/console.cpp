#include "console.h"
#include "ui.h"
#include <algorithm>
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

struct Item {
    std::string path, name;
    uint64_t size;
};

void collect(const std::string &root, const std::string &name, std::vector<Item> &out) {
    DIR *d = opendir((root + "/" + name).c_str());
    if (!d) throw Error("The folder " + name + " of this title could not be read.");
    std::vector<std::string> dirs;
    while (dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string rel = name + "/" + n, full = root + "/" + rel;
        struct stat st {};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            dirs.push_back(rel);
            continue;
        }
        // The game itself and the console's own bookkeeping are not part of a base title.
        bool game = n.size() > 4 && n.compare(n.size() - 4, 4, ".nfs") == 0;
        bool system = name == "code" && n.rfind("title.", 0) == 0;
        if (!game && !system) out.push_back({full, rel, (uint64_t) st.st_size});
    }
    closedir(d);
    for (auto &x : dirs) collect(root, x, out);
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
        out.push_back({folder, name.empty() ? path : name, device});
    }
    std::sort(out.begin(), out.end(), [](auto &a, auto &b) { return a.name < b.name; });
    return out;
}

std::string keysJson() {
    auto otp = aligned<WiiUConsoleOTP>(sizeof(WiiUConsoleOTP));
    if (!mocha || Mocha_ReadOTP(otp.get()) != MOCHA_RESULT_SUCCESS)
        throw Error("The console keys could not be read. Update Aroma and try again.");
    auto hex = [](const uint8_t *k) {
        char s[33];
        for (int i = 0; i < 16; i++) snprintf(s + i * 2, 3, "%02x", k[i]);
        return std::string(s);
    };
    // Only the two keys shared by every console are sent. Keys unique to this console stay here.
    std::string json = "{\"wii_common\":\"" + hex(otp->wiiBank.commonKey) + "\",\"wiiu_common\":\"" +
                       hex(otp->wiiUBank.wiiUCommonKey) + "\"}";
    memset(otp.get(), 0, sizeof(WiiUConsoleOTP));
    return json;
}

void uploadBase(Server &server, const Title &title) {
    std::vector<Item> items;
    for (const char *d : {"code", "content", "meta"}) collect(title.folder, d, items);
    uint64_t total = 0, done = 0;
    for (auto &i : items) total += i.size;
    server.post("/base");
    for (auto &i : items) {
        server.upload("/base/" + encodePath(i.name), i.path, i.size, [&](uint64_t now, uint64_t) {
            return ui::progress("Copying base title", title.name + "\n" + i.name, done + now, total);
        });
        done += i.size;
    }
    server.post("/base-finish");
}

uint64_t freeSpace(const std::string &folder) {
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
        ui::progress("Installing", name, known ? progress->sizeProgress : 0, known ? progress->sizeTotal : 0, false);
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
        for (auto &n : names) unlink((folder + "/" + n).c_str());
        rmdir(folder.c_str());
    }
}
} // namespace console
