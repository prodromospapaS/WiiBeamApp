#include "archive.h"
#include "artwork.h"
#include "console.h"
#include "convert.h"
#include "disc.h"
#include "net.h"
#include "nus.h"
#include "pool.h"
#include "ui.h"
#include <SDL.h>
#undef main
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_set>
#include <strings.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#ifdef __WIIU__
#include <coreinit/energysaver.h>
#include <coreinit/launch.h>
#include <sndcore2/core.h>
#endif

namespace {
const std::string APP_VERSION = "0.7.3";
const std::string SD = "fs:/vol/external01/", FOLDER = "wiibeam", HOME = SD + FOLDER;
const std::string COVERS = HOME + "/covers", SCREENS = HOME + "/screens", PACKAGES = FOLDER + "/install", OWN_BASE = HOME + "/base";
const std::string DOWNLOADS = HOME + "/downloads";
const std::string CATALOG_CACHE = HOME + "/archive_catalog.txt";
const std::string NUS_LIST = HOME + "/nus.txt";          // the user's own Wii U titles (and title keys)
const std::string NUS_CATALOG = HOME + "/catalog.txt";   // an optional larger browse catalog the user drops in
const std::string NUS_BUNDLED = "/vol/content/wiiu-catalog.txt"; // the catalog shipped inside the app

std::string baseFolder, baseName;
bool shutdownWhenDone = false;
bool keepDownloads = false; // keep downloaded Wii disc images for reinstalling later
bool firstRunDone = false;  // set once the first-run setup wizard has completed
std::atomic<bool> installedDirty{true}; // invalidate cached Installed tab after installs/deletes
int downloadLocation = 0;   // 0 = SD card (recommended), 1 = USB storage, 2 = Console memory (NAND)
std::atomic<int> defaultTarget{0}; // 0 = ask, 1 = USB, 2 = console memory. The engine reads it too.
std::string defaultMode;
ui::LibraryState library;
ui::LibraryState wiiuLibrary; // Wii U (NUS) tab favorites and installed marks, persisted alongside library
archive::Account account;
archive::Catalog catalog{HOME};

// -- Helpers -------------------------------------------------------------------

std::string sizeText(uint64_t n) {
    char s[32];
    if (n >= 1000000000) snprintf(s, sizeof s, "%.1f GB", n / 1e9);
    else snprintf(s, sizeof s, "%.1f MB", n / 1e6);
    return s;
}

std::string speedText(uint64_t bytesPerSec) {
    char s[32];
    if (bytesPerSec >= 1000000000) snprintf(s, sizeof s, "%.2f GB/s", bytesPerSec / 1e9);
    else if (bytesPerSec >= 1000000) snprintf(s, sizeof s, "%.2f MB/s", bytesPerSec / 1e6);
    else snprintf(s, sizeof s, "%.0f KB/s", bytesPerSec / 1e3);
    return s;
}

std::string timeText(uint64_t seconds) {
    if (seconds >= 3600) return std::to_string(seconds / 3600) + "h " + std::to_string(seconds % 3600 / 60) + "m";
    if (seconds >= 60) return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
    return std::to_string(seconds) + "s";
}

std::string readText(const std::string &path) {
    std::string text;
    if (FILE *f = fopen(path.c_str(), "rb")) {
        std::vector<char> chunk(64 * 1024);
        for (size_t n; (n = fread(chunk.data(), 1, chunk.size(), f)) > 0;) text.append(chunk.data(), n);
        fclose(f);
    }
    return text;
}

bool writeText(const std::string &path, const std::string &text) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    return fclose(f) == 0 && ok;
}

bool exists(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

std::vector<std::string> lines(const std::string &text, char separator = '\n') {
    std::vector<std::string> out;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(separator, at), text.size());
        if (end > at) out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    if (separator == '\n')
        for (auto &l : out)
            if (l.back() == '\r') l.pop_back();
    return out;
}

std::string joined(const std::set<std::string> &items) {
    std::string out;
    for (const auto &s : items) out += (out.empty() ? "" : ",") + s;
    return out;
}

// Small files are written on a thread of their own. The SD card can be slow while a download is writing to it, and the
// screen must not wait for it. Only the newest text of each file is written.
std::mutex writeLock, writePendingLock; // writeLock is held during a write, and taken first
std::map<std::string, std::optional<std::string>> writePending; // no text: a package folder to delete
std::thread writeThread;
bool writeRunning = false;

void writeLater(const std::string &path, const std::optional<std::string> &text) {
    std::lock_guard guard(writePendingLock);
    writePending[path] = text;
    if (writeRunning) return;
    writeRunning = true;
    if (writeThread.joinable()) writeThread.join(); // it has already left its loop
    writeThread = std::thread([] {
        while (true) {
            std::lock_guard writing(writeLock);
            std::string path;
            std::optional<std::string> text;
            {
                std::lock_guard guard(writePendingLock);
                if (writePending.empty()) {
                    writeRunning = false;
                    return;
                }
                path = writePending.begin()->first;
                text = std::move(writePending.begin()->second);
                writePending.erase(writePending.begin());
            }
            if (text) {
                writeText(path, *text);
            } else {
                unlink((path + ".txt").c_str()); // first, so a half-deleted package is never installed
                console::removeFolder(path);
            }
        }
    });
}

bool writeNow(const std::string &path, const std::string &text) {
    std::lock_guard writing(writeLock);
    {
        std::lock_guard guard(writePendingLock);
        writePending.erase(path); // older than this text
    }
    return writeText(path, text);
}

// At exit, once nothing calls writeLater() any more.
void finishWrites() {
    if (writeThread.joinable()) writeThread.join();
}

const char *downloadLocationName(int loc) {
    return loc == 1 ? "USB storage" : loc == 2 ? "Console memory" : "SD card";
}

std::string downloadRoot(int loc) {
    if (loc == 1) return "storage_usb:/";
    if (loc == 2) return "storage_mlc:/";
    return SD;
}

bool installedAnyRegion = true; // "Hide installed games" also hides the other regions of an installed game

std::string settingsText() {
    return "base=" + baseFolder + "\nbase_name=" + baseName + "\nshutdown=" + (shutdownWhenDone ? "1" : "0") +
                             "\ntarget=" + std::to_string(defaultTarget.load()) + "\ndownload_location=" + std::to_string(downloadLocation) +
                             "\nmode=" + defaultMode +
                             "\nhide_installed=" + (library.hideInstalled ? "1" : "0") +
                             "\nhide_installed_regions=" + (installedAnyRegion ? "1" : "0") +
                             "\nfavorites=" + joined(library.favorites) +
                             "\ninstalled=" + joined(library.installed) + "\nkeep_downloads=" + (keepDownloads ? "1" : "0") +
                             "\nwiiu_favorites=" + joined(wiiuLibrary.favorites) + "\nwiiu_installed=" + joined(wiiuLibrary.installed) +
                             "\nwiiu_hide_demos=" + (wiiuLibrary.hideDemos ? "1" : "0") +
                             "\nwiiu_hide_apps=" + (wiiuLibrary.hideApps ? "1" : "0") +
                             "\nwiiu_hide_vc=" + (wiiuLibrary.hideVC ? "1" : "0") +
                             "\nfirst_run_done=" + (firstRunDone ? "1" : "0") + "\n";
}

void saveSettings() {
    if (!writeNow(HOME + "/wiiu.txt", settingsText())) throw Error("Settings could not be saved to the SD card.");
}

// For changes not worth waiting for: a failed write is tried again at the next change.
void trySaveSettings() { writeLater(HOME + "/wiiu.txt", settingsText()); }

void loadSettings() {
    for (auto &line : lines(readText(HOME + "/wiiu.txt"))) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        auto set = [&] {
            auto items = lines(v, ',');
            return std::set<std::string>(items.begin(), items.end());
        };
        if (k == "base") baseFolder = v;
        else if (k == "base_name") baseName = v;
        else if (k == "shutdown") shutdownWhenDone = v == "1";
        else if (k == "target") defaultTarget = std::clamp(atoi(v.c_str()), 0, 2);
        else if (k == "download_location") downloadLocation = std::clamp(atoi(v.c_str()), 0, 2);
        else if (k == "mode") defaultMode = v;
        else if (k == "hide_installed") library.hideInstalled = v == "1";
        else if (k == "hide_installed_regions") installedAnyRegion = v == "1";
        else if (k == "favorites") library.favorites = set();
        else if (k == "installed") library.installed = set();
        else if (k == "keep_downloads") keepDownloads = false;
        else if (k == "wiiu_favorites") wiiuLibrary.favorites = set();
        else if (k == "wiiu_installed") wiiuLibrary.installed = set();
        else if (k == "wiiu_hide_demos") wiiuLibrary.hideDemos = v == "1";
        else if (k == "wiiu_hide_apps") wiiuLibrary.hideApps = v == "1";
        else if (k == "wiiu_hide_vc") wiiuLibrary.hideVC = v == "1";
        else if (k == "first_run_done") firstRunDone = v == "1";
    }
    if (baseFolder.find("/00050002/") != std::string::npos) {
        // Never keep an injected (00050002) title as the base — it causes "error in the software data".
        baseFolder.clear();
        baseName.clear();
    }
}

// -- Download queue (Wii & Wii U) ----------------------------------------------

struct QueueItem {
    bool isWiiU = false;
    std::string key;      // Wii: archive key; Wii U: 16-hex Title ID
    std::string name;
    std::string mode;     // Wii: controller mode key
    std::string region;   // Wii U
    std::string genre;    // Wii U
    std::string art;      // Wii U
    std::string titleKey; // Wii U
    std::string gameId;   // Wii
    bool usb = false;     // install target, chosen when the game was added
    int location = 0;     // Wii: where the download goes (0 = SD, 1 = USB, 2 = console memory)
    archive::Disc disc{}; // Wii: looked up on the UI thread, because the catalog can reload while the engine runs
    bool ready = false;   // Wii: `disc` is filled in

    std::string id() const { return (isWiiU ? "wiiu:" : "wii:") + key; }
};

struct EndedItem {
    QueueItem item;
    std::string error; // empty = installed
};

// Shared by the UI thread and the download engine. queueLock guards all of these.
std::mutex queueLock;
std::vector<QueueItem> downloadQueue;
std::vector<EndedItem> endedDownloads;                      // this session's installed and failed games
std::vector<std::pair<bool, std::string>> pendingInstalled; // (isWiiU, id) for the UI thread to mark as installed
std::mutex installedLock;
// Everything the console scan found already installed, as browse ids (Wii U: 16-hex title id; Wii: 6-char game id).
// The browse tabs merge this with the per-session installed set so "Hide installed" also hides titles WiiBeam never
// installed itself (e.g. a pack-in like Nintendo Land). Guarded by installedLock.
std::set<std::string> scanInstalledIds;
std::string activeId;                                       // the queue item being installed, or empty
std::mutex mcpLock; // serializes MCP title writes so a delete (uninstall) can never overlap the engine's install step
bool engineAlive = false, engineStop = false;
int engineInstalled = 0; // games installed since the engine started

void saveQueue() {
    std::string out;
    auto clean = [](std::string s) {
        for (char &c : s)
            if (c == '|' || c == '\n' || c == '\r') c = ' ';
        return s;
    };
    std::lock_guard guard(queueLock); // held until the text is handed over, so saves from two threads keep their order
    for (const auto &q : downloadQueue) {
        out += (q.isWiiU ? "wiiu|" : "wii|") + clean(q.key) + "|" + clean(q.name) + "|" + clean(q.mode) + "|" +
               clean(q.region) + "|" + clean(q.genre) + "|" + clean(q.art) + "|" + clean(q.titleKey) + "|" +
               clean(q.gameId) + "|" + (q.usb ? "1" : "0") + "|" + std::to_string(q.location) + "\n";
    }
    ui::setQueueCount(downloadQueue.size());
    writeLater(HOME + "/queue.txt", out);
}

void loadQueue() {
    std::lock_guard<std::mutex> guard(queueLock);
    downloadQueue.clear();
    for (const auto &line : lines(readText(HOME + "/queue.txt"))) {
        std::vector<std::string> parts; // lines() skips empty fields, which would shift the ones after them
        for (size_t at = 0; at <= line.size();) {
            const size_t end = std::min(line.find('|', at), line.size());
            parts.push_back(line.substr(at, end - at));
            at = end + 1;
        }
        if (parts.size() < 3) continue;
        QueueItem q;
        q.isWiiU = parts[0] == "wiiu";
        q.key = parts[1];
        q.name = parts[2];
        if (parts.size() > 3) q.mode = parts[3];
        if (parts.size() > 4) q.region = parts[4];
        if (parts.size() > 5) q.genre = parts[5];
        if (parts.size() > 6) q.art = parts[6];
        if (parts.size() > 7) q.titleKey = parts[7];
        if (parts.size() > 8) q.gameId = parts[8];
        if (parts.size() > 9) q.usb = parts[9] == "1";
        if (parts.size() > 10) q.location = atoi(parts[10].c_str());
        if (!q.key.empty()) downloadQueue.push_back(std::move(q));
    }
    ui::setQueueCount(downloadQueue.size());
}

void enqueueDownload(const QueueItem &item) {
    {
        std::lock_guard guard(queueLock);
        std::erase_if(endedDownloads, [&](const EndedItem &e) { return e.item.id() == item.id(); });
        for (const auto &q : downloadQueue)
            if (q.id() == item.id()) return;
        downloadQueue.push_back(item);
    }
    saveQueue();
}

void startDownloadEngine(bool loadCatalog = false);
void stopDownloadEngine();
void dropDownload(const std::string &id, const std::string &name);

void saveAccount() {
    const std::string text = "enabled=" + std::string(account.enabled ? "1" : "0") +
                             "\nhide_non_retail=" + (account.hideNonRetail ? "1" : "0") + "\nscreenname=" + account.screenname +
                             "\nlogged_in_user=" + account.loggedInUser + "\nlogged_in_sig=" + account.loggedInSig +
                             "\ns3_access=" + account.s3Access + "\ns3_secret=" + account.s3Secret + "\n";
    writeText(HOME + "/archive.txt", text);
}

void loadAccount() {
    account = archive::Account{};
    for (auto &line : lines(readText(HOME + "/archive.txt"))) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "enabled") account.enabled = v == "1";
        else if (k == "hide_non_retail") account.hideNonRetail = v == "1";
        else if (k == "screenname") account.screenname = v;
        else if (k == "logged_in_user") account.loggedInUser = v;
        else if (k == "logged_in_sig") account.loggedInSig = v;
        else if (k == "s3_access") account.s3Access = v;
        else if (k == "s3_secret") account.s3Secret = v;
    }
}

// Runs one action and shows any problem. Returns false if it did not finish.
std::atomic<int> homeBlocks{0};

template <typename F> bool attempt(const std::string &title, F &&action, bool *stopped = nullptr) {
    std::string problem;
    try {
        action();
        return true;
    } catch (const Stopped &) {
        if (stopped) *stopped = true; // the user cancelled, not a failure — callers can halt rather than skip ahead
    } catch (const std::bad_alloc &) {
        problem = "The console is out of memory. Restart it and try again.";
    } catch (const std::exception &e) {
        problem = e.what();
    }
    if (!homeBlocks) ui::allowHome(true); // a background install may still need it blocked
    if (!problem.empty()) ui::message(title, problem);
    return false;
}

bool online() { return ui::running(); }

std::mutex coverCacheLock;
std::map<std::string, std::string> artToTitleId; // GameTDB art code -> Wii U Title ID, for IDBE icon fallback
bool coverIndexReady = false;
std::unordered_set<std::string> coverIndex; // filenames inside COVERS, avoids linear FAT32 fopen() misses

// Simple deterministic hash -> 16 hex subfolders ("0".."f") so no FAT32 covers/ directory ever grows huge.
std::string coverShard(const std::string &filename) {
    uint32_t h = 2166136261u;
    for (unsigned char c : filename) h = (h ^ c) * 16777619u;
    static const char HEX[] = "0123456789abcdef";
    return std::string(1, HEX[h & 0xF]);
}

std::string coverShardDir(const std::string &filename) { return COVERS + "/" + coverShard(filename); }

void ensureCoverIndexLocked() {
    if (coverIndexReady) return;
    coverIndex.clear();
    if (DIR *d = opendir(COVERS.c_str())) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            coverIndex.insert(e->d_name);
        }
        closedir(d);
    }
    for (int i = 0; i < 16; i++) {
        static const char HEX[] = "0123456789abcdef";
        const std::string sub = COVERS + "/" + HEX[i];
        if (DIR *d = opendir(sub.c_str())) {
            while (dirent *e = readdir(d)) {
                if (e->d_name[0] == '.') continue;
                coverIndex.insert(std::string(1, HEX[i]) + "/" + e->d_name);
            }
            closedir(d);
        }
    }
    coverIndexReady = true;
}

void registerWiiUCoverFallback(const std::string &art, const std::string &titleId) {
    if (art.empty() || titleId.size() != 16) return;
    std::lock_guard guard(coverCacheLock);
    artToTitleId.try_emplace(art, titleId);
}

std::string readCachedCoverLocked(const std::string &filename) {
    ensureCoverIndexLocked();
    const std::string shardedKey = coverShard(filename) + "/" + filename;
    if (coverIndex.count(shardedKey)) {
        std::string s = readText(COVERS + "/" + shardedKey);
        if (!s.empty()) return s;
    }
    if (coverIndex.count(filename)) { // legacy flat file fallback
        std::string s = readText(COVERS + "/" + filename);
        if (!s.empty()) return s;
    }
    return "";
}

std::string readLocalCover(const std::string &id) {
    if (id.empty()) return "";
    const bool isIdbe = id.rfind("idbe-", 0) == 0;
    const bool isWiiU = id.rfind("wiiu-", 0) == 0;
    const std::string filePng = id + (isIdbe ? ".tga" : ".png");
    const std::string fileTga = id + ".tga";
    std::lock_guard guard(coverCacheLock);
    std::string cached = readCachedCoverLocked(filePng);
    if (!cached.empty()) return cached;
    if (isWiiU) {
        cached = readCachedCoverLocked(fileTga);
        if (!cached.empty()) return cached;
    }
    return "";
}

std::string safeScreenKey(const ui::Game &g) {
    // Share cached screenshots across all regional releases of the same game by normalizing the title.
    std::string raw = !g.title.empty() ? g.title : g.id;
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c >= 'A' && c <= 'Z') out += (char) (c + ('a' - 'A'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += (char) c;
    }
    if (out.size() > 64) out.resize(64);
    return out.empty() ? "game" : out;
}

std::mutex screenCacheLock;
bool screenIndexAttempted = false;
const char *const SCREEN_INDEX_URL =
    "https://raw.githubusercontent.com/prodromospapaS/WiiBeamApp/main/content/screenshots.json";
const std::string SCREEN_INDEX_BUNDLED = "/vol/content/screenshots.json";

void ensureScreenshotIndex(const std::function<bool()> &proceed) {
    {
        std::lock_guard guard(screenCacheLock);
        if (screenIndexAttempted) return;
        screenIndexAttempted = true;
    }
    // 1. Cached index on SD card.
    const std::string sdPath = SCREENS + "/index.json";
    std::string raw = readText(sdPath);
    if (!raw.empty() && artwork::loadScreenshotIndex(raw)) return;
    // 2. Bundled index inside the .wuhb (if present).
    raw = readText(SCREEN_INDEX_BUNDLED);
    if (!raw.empty() && artwork::loadScreenshotIndex(raw)) return;
    // 3. Online fetch from GitHub (no API key needed on console).
    if (proceed && !proceed()) return;
    raw = net::fetch(SCREEN_INDEX_URL, proceed);
    if (!raw.empty() && artwork::loadScreenshotIndex(raw)) {
        std::lock_guard guard(screenCacheLock);
        mkdir(SCREENS.c_str(), 0777);
        writeText(sdPath, raw);
    }
}

std::vector<std::string> cachedScreenshots(const ui::Game &g, const std::function<bool()> &proceed) {
    auto check = [&]() { return (!proceed || proceed()) && online(); };
    ensureScreenshotIndex(check);
    const std::string key = safeScreenKey(g);
    const std::string nonePath = SCREENS + "/" + key + ".none_igdb";
    {
        std::lock_guard guard(screenCacheLock);
        std::vector<std::string> cached;
        for (int i = 0; i < 10; i++) {
            std::string s = readText(SCREENS + "/" + key + "_" + std::to_string(i) + ".img");
            if (s.empty()) s = readText(SCREENS + "/" + key + "_" + std::to_string(i) + ".png");
            if (s.empty()) break;
            cached.push_back(std::move(s));
        }
        if (!cached.empty()) return cached;
        if (!readText(nonePath).empty()) return {};
    }
    if (!check()) return {};
    const bool isWiiU = g.cover.rfind("wiiu-", 0) == 0 || g.cover.rfind("idbe-", 0) == 0 ||
                        (g.id.size() == 16 && g.id.rfind("000500", 0) == 0);
    std::vector<std::string> fetched = artwork::fetchScreenshots(g.title, g.region, isWiiU, check);
    if (!check()) return {};
    {
        std::lock_guard guard(screenCacheLock);
        mkdir(SCREENS.c_str(), 0777);
        if (fetched.empty()) {
            writeText(nonePath, "1");
        } else {
            for (size_t i = 0; i < fetched.size(); i++)
                writeText(SCREENS + "/" + key + "_" + std::to_string(i) + ".img", fetched[i]);
        }
    }
    return fetched;
}

std::string cachedCover(const std::string &id) {
    if (id.empty()) return "";
    const bool isIdbe = id.rfind("idbe-", 0) == 0;
    const bool isWiiU = id.rfind("wiiu-", 0) == 0;
    const std::string filePng = id + (isIdbe ? ".tga" : ".png");
    const std::string fileTga = id + ".tga";
    if (std::string cached = readLocalCover(id); !cached.empty()) return cached;
    std::string data;
    std::string saveName = filePng;
    if (isIdbe) {
        data = artwork::fetchIconWiiU(id.substr(5), online);
    } else if (isWiiU) {
        const std::string art = id.substr(5);
        data = artwork::fetchCoverWiiU(art, online);
        if (data.empty()) {
            std::string tid;
            {
                std::lock_guard guard(coverCacheLock);
                if (auto it = artToTitleId.find(art); it != artToTitleId.end()) tid = it->second;
            }
            if (!tid.empty()) {
                data = artwork::fetchIconWiiU(tid, online);
                saveName = fileTga;
            }
        }
    } else {
        data = artwork::fetchCover(id, online);
    }
    if (!data.empty()) {
        const std::string dir = coverShardDir(saveName);
        const std::string savePath = dir + "/" + saveName;
        std::lock_guard guard(coverCacheLock);
        mkdir(dir.c_str(), 0777);
        if (writeText(savePath, data)) coverIndex.insert(coverShard(saveName) + "/" + saveName);
    }
    return data;
}

// -- Cover & catalog cache -----------------------------------------------------

constexpr time_t COVER_MAX_AGE = 7 * 24 * 3600; // match the catalog cache's own freshness window

uint64_t folderSize(const std::string &folder) {
    uint64_t total = 0;
    if (DIR *d = opendir(folder.c_str())) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            struct stat st {};
            if (stat((folder + "/" + e->d_name).c_str(), &st) == 0 && S_ISREG(st.st_mode)) total += st.st_size;
        }
        closedir(d);
    }
    return total;
}

[[maybe_unused]] uint64_t cacheSize() {
    uint64_t total = folderSize(COVERS);
    struct stat st {};
    if (stat(CATALOG_CACHE.c_str(), &st) == 0) total += (uint64_t) st.st_size;
    return total;
}

// Drops cached covers that have not been refreshed in a while, so the cache cannot grow without bound.
void trimCovers() {
    const time_t now = time(nullptr);
    std::vector<std::string> old;
    if (DIR *d = opendir(COVERS.c_str())) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            const std::string path = COVERS + "/" + e->d_name;
            struct stat st {};
            if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && now - st.st_mtime > COVER_MAX_AGE) old.push_back(path);
        }
        closedir(d);
    }
    for (auto &p : old) unlink(p.c_str());
}

[[maybe_unused]] void clearCache() {
    console::removeFolder(COVERS);
    mkdir(COVERS.c_str(), 0777);
    unlink(CATALOG_CACHE.c_str());
    std::lock_guard guard(coverCacheLock);
    coverIndex.clear();
    coverIndexReady = true;
}

// -- Quit log ------------------------------------------------------------------

const std::string EXIT_LOG = HOME + "/exit.log", STUCK_LOG = HOME + "/exit-stuck.log";

// Written and closed line by line, so the file shows the last step reached even if quitting never finishes.
void exitLog(const std::string &step, bool first = false) {
    if (FILE *f = fopen(EXIT_LOG.c_str(), first ? "w" : "a")) {
        fprintf(f, "%s\n", step.c_str());
        fclose(f);
    }
}

// If the previous quit did not reach "done", keeps its log as exit-stuck.log and says where it stopped.
void checkLastQuit() {
    const std::vector<std::string> steps = lines(readText(EXIT_LOG));
    if (steps.empty() || steps.back() == "done") return;
    remove(STUCK_LOG.c_str());
    rename(EXIT_LOG.c_str(), STUCK_LOG.c_str());
    ui::message("WiiBeam did not close cleanly",
                "The last time WiiBeam closed, it stopped while " + steps.back() + ".\n\nThe steps are saved in wiibeam/exit-stuck.log.");
}

// -- Helpers -------------------------------------------------------------------

std::string fileExtension(const std::string &name) {
    std::string e = name.substr(name.rfind('.') + 1);
    for (char &c : e) c = (char) tolower(c);
    return e;
}

// -- Packages ------------------------------------------------------------------

struct Package {
    std::string id, name;
    uint64_t size = 0;
};

std::string packageFolder(const std::string &id) { return SD + PACKAGES + "/" + id; }
std::string packageNote(const std::string &id) { return SD + PACKAGES + "/" + id + ".txt"; }

void removePackage(const std::string &id) {
    console::removeFolder(packageFolder(id));
    unlink(packageNote(id).c_str());
}

// A finished package kept from an install that could not go on. `mode` is a Wii game's controller mode.
bool packageReady(const std::string &id, const std::string &mode) {
    const auto note = lines(readText(packageNote(id)));
    return note.size() >= 2 && (note.size() < 3 || note[2] == mode) && exists(packageFolder(id) + "/title.tmd");
}

// Finished packages that still have to be installed. Unfinished ones are left over from a power cut and removed.
[[maybe_unused]] std::vector<Package> packages() {
    std::vector<Package> out;
    std::vector<std::string> broken;
    if (DIR *d = opendir((SD + PACKAGES).c_str())) {
        while (dirent *e = readdir(d)) {
            const std::string id = e->d_name;
            struct stat st {};
            if (id[0] == '.' || stat(packageFolder(id).c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            const auto note = lines(readText(packageNote(id)));
            if (note.size() < 2 || !exists(packageFolder(id) + "/title.tmd")) broken.push_back(id);
            else out.push_back({id, note[0], strtoull(note[1].c_str(), nullptr, 10)});
        }
        closedir(d);
    }
    for (auto &id : broken) removePackage(id);
    std::sort(out.begin(), out.end(), [](auto &a, auto &b) { return a.name < b.name; });
    return out;
}

// Asks where to install. Returns false if the user went back.
bool chooseTarget(const std::string &name, bool &usb) {
    usb = defaultTarget == 1;
    if (defaultTarget == 2) return true;
    if (defaultTarget == 1) { // never falls back to console memory when the user chose USB
        while (!console::usbAttached())
            if (!ui::confirm("USB drive not found",
                             "Games are set to install to USB storage, but the Wii U drive was not found.\n\nCheck its cable and "
                             "power, or change Install target in Settings > Downloads & storage.",
                             "Try again", "Back"))
                return false;
        return true;
    }
    if (!console::usbAttached())
        return ui::confirm("Install " + name, "No Wii U USB storage was found. Install this game to console memory?", "Install");
    const int where = ui::list("Where should it be installed?", {{"USB storage"}, {"Console memory"}}).index;
    usb = where == 0;
    return where >= 0;
}

bool canInstall() {
    return console::signaturePatches() ||
           ui::confirm("Signature patches", "Aroma's signature patches (01_sigpatches.rpx) were not found. Without them the console "
                                            "will refuse the game. Continue anyway?");
}

// Blocks the HOME Menu while it exists and gives it back however the work ends, failures included. Nests.
struct HomeBlock {
    HomeBlock() {
        if (!homeBlocks++) ui::allowHome(false);
    }
    ~HomeBlock() {
        if (!--homeBlocks) ui::allowHome(true);
    }
    HomeBlock(const HomeBlock &) = delete;
};

void installPackage(const Package &p, bool usb) {
    HomeBlock home;
    ui::work("Installing", [&] {
        ui::reportProgress({p.name, "Writing...", "", usb ? "To USB storage" : "To console memory", "—"}, 0, 0, 4);
        try {
            std::lock_guard<std::mutex> mcpGuard(mcpLock); // never run while a delete is uninstalling
            console::install(PACKAGES + "/" + p.id, usb, p.name);
        } catch (const console::InstallBlocked &) {
            throw; // the package is kept for the next try
        } catch (...) {
            removePackage(p.id);
            throw;
        }
        removePackage(p.id);
    }, "", p.id);
    std::lock_guard guard(queueLock);
    pendingInstalled.push_back({false, p.id}); // the UI thread owns the installed marks
}

void stopWarmup();
void stopInstalledScan();
void stopSpaceCheck();
void stopBasePrefetch();

void shutdownApp(bool powerOff) {
    // Quitting. The system waits for the screen to be handed back (ProcUIShutdown, done by SDL_Quit inside
    // ui::shutdown), and the Wii U Menu cannot return until this process ends. So the screen goes first, and no
    // step may wait without a time limit. Each step is logged so a stuck quit shows where on the next launch.
    exitLog("start", true);
    stopWarmup();
    stopInstalledScan();
    stopSpaceCheck();
    stopDownloadEngine(); // before the prefetch, which it may be waiting for
    stopBasePrefetch();
    finishWrites();
    exitLog("freeing the screen");
    const bool threadsStopped = ui::shutdown();
    exitLog(threadsStopped ? "screen freed" : "screen freed, a cover download was left running");
    exitLog("unmounting storage");
    console::cleanup();
    if (threadsStopped) { // a cover thread left running may still be using the network
        exitLog("stopping the network");
        net::cleanup();
    }
#ifdef __WIIU__
    IMEnableDim();
    IMEnableAPD();
#endif
    if (powerOff) {
        exitLog("powering off");
#ifdef __WIIU__
        const bool ok = OSShutdown();
        exitLog(ok ? "done" : "shutdown refused");
        if (ok) {
            for (int i = 0; i < 50; i++) usleep(100000);
        }
#else
        exitLog("done");
#endif
        return;
    }
    exitLog("done");
}

void finished(const std::string &text, const std::string &coverId) {
    if (!shutdownWhenDone) return ui::message("Installed", text);
    try {
        ui::work("Installed", [&] {
            for (int tenths = 100; tenths > 0; tenths--) {
                ui::report(text + "\n\nTurning off the Wii U in " + std::to_string((tenths + 9) / 10) + "s...", (uint64_t) (100 - tenths), 100);
                if (ui::cancelled()) throw Stopped{};
                SDL_Delay(100);
            }
        }, "Cancel", coverId);
    } catch (const Stopped &) {
        return;
    }
    shutdownApp(true);
    std::exit(0);
}

// Builds the Wii U title for `game` (a disc image on the SD card) and installs it. The caller has already asked
// every question; `usb` is the chosen install location.
void convertAndInstall(const ui::Game &game, const std::string &mode, bool usb, const std::string &base) {
    const ui::Reporter out = ui::reporter(); // the callbacks below can come from helper threads
    artwork::Pictures pictures;
    ui::work("Preparing", [&] {
        ui::reportProgress({game.title, usb ? "USB" : "Console", "Artwork & banner", "Fetching...", "—"}, 0, 0, 2);
        try {
            pictures = artwork::fetch(game.id, [out] { return !out.cancelled(); });
            if (pictures.icon.empty() || pictures.tv.empty()) pictures.cover = cachedCover(game.id);
        } catch (const Error &) {
            pictures.cover = readText(COVERS + "/" + game.id + ".png"); // offline
        }
    }, "Cancel", game.id);

    Conversion c;
    c.disc = game.key;
    c.title = game.title;
    c.mode = mode;
    c.base = base;
    c.output = packageFolder(game.id);
    c.logPath = HOME + "/last-install.log";
    c.artwork = artwork::compose(pictures, game.title);
    const console::Keys keys = console::keys();
    c.wiiCommon = keys.wii;
    c.wiiuCommon = keys.wiiu;
    uint64_t size = 0;
    c.planned = [&](uint64_t needed) {
        size = needed;
        const uint64_t free = console::freeSpace(SD);
        if (free < needed + 32 * 1024 * 1024)
            throw Error("The SD card needs " + sizeText(needed) + " of free space for this game, but only " + sizeText(free) + " is free.");
    };
    Uint64 since = 0;
    uint64_t before = 0, speed = 0;
    c.progress = [&](uint64_t done, uint64_t total) {
        const Uint64 now = SDL_GetTicks64();
        if (!since) {
            since = now;
            before = done;
        } else if (now - since >= 4000) {
            const uint64_t latest = (done - before) * 1000 / (now - since);
            speed = speed ? (speed * 3 + latest) / 4 : latest; // writing comes in bursts, so smooth it out
            since = now;
            before = done;
        }
        out.progress({game.title, "Wii U package", sizeText(done) + " / " + sizeText(total),
                            speed ? speedText(speed) : "—", speed ? timeText((total - done) / speed) : "Measuring..."},
                           done, total, 3);
        return !out.cancelled();
    };
    mkdir((SD + PACKAGES).c_str(), 0777);
    removePackage(game.id);
    if (mkdir(c.output.c_str(), 0777) != 0) throw Error("The SD card is full or cannot be written.");
    try {
        ui::work("Converting", [&] {
            ui::reportProgress({game.title, "Wii U package", "Reading disc...", "—", "Measuring..."}, 0, 0, 3);
            convert(c);
        }, "Cancel", game.id);
        if (!writeText(packageNote(game.id), game.title + "\n" + std::to_string(size) + "\n" + mode + "\n"))
            throw Error("The SD card is full or cannot be written.");
    } catch (...) {
        removePackage(game.id);
        throw;
    }
    installPackage({game.id, game.title, size}, usb);
}

// -- Pages ---------------------------------------------------------------------

void setBase(const console::Title &t) {
    baseFolder = t.folder;
    baseName = t.name;
    attempt("Base title", saveSettings);
}

std::vector<console::Title> wiiTitles(bool quiet = false) {
    std::vector<console::Title> found;
    if (quiet) {
        try {
            found = console::wiiTitles();
        } catch (...) {
            found.clear();
        }
    } else if (!attempt("Base title", [&] { ui::work("Base title", [&] { found = console::wiiTitles(); }); })) {
        found.clear();
    }
    if (exists(OWN_BASE + "/code/fw.img") && exists(OWN_BASE + "/code/htk.bin"))
        found.push_back({OWN_BASE, "Title in wiibeam/base", "SD"});
    return found;
}

// Picks the base title silently when the console has exactly one official (non-injected) Wii VC title.
bool autoPickBase(bool quiet = false) {
    const std::vector<console::Title> found = wiiTitles(quiet);
    const console::Title *official = nullptr;
    int officialCount = 0;
    for (const auto &t : found) {
        if (!t.injected) {
            official = &t;
            officialCount++;
        }
    }
    if (officialCount != 1) return false;
    setBase(*official);
    return true;
}

// Downloads a Wii VC title from NUS and unpacks it into wiibeam/base, so no Wii game has to be installed first. The
// title key is optional: titles with a public ticket on NUS need none, and the key is only ever sent to Nintendo.
// With silent, a failed download shows no error dialog (used when an official base is fetched as a background
// replacement for an injected one and we want to fall back quietly rather than interrupt the user). If stopped is
// given, it is set to true when the user cancelled (as opposed to a genuine failure), so callers can abort the whole
// operation instead of trying the next base or popping a picker.
bool downloadBase(const std::string &presetTid = "", const std::string &presetName = "", bool silent = false,
                  bool *stopped = nullptr) {
    std::string tid = presetTid, key;
    if (tid.empty()) {
        if (!ui::keyboard("Base Title ID", "16 hex chars of a Wii Virtual Console title you own (e.g. 0005000010XXXXXX)", tid,
                          16, "Next", false, true))
            return false;
        for (char &c : tid)
            if (c >= 'a' && c <= 'f') c -= 32;
        if (!nus::validTitleId(tid)) {
            ui::message("Invalid Title ID", "Enter exactly 16 hexadecimal characters (0-9, A-F).");
            return false;
        }
        if (!ui::keyboard("Title Key (optional)", "32 hex chars if NUS has no public ticket", key, 32, "Download", false, true))
            return false;
        for (char &c : key)
            if (c >= 'a' && c <= 'f') c -= 32;
        if (!nus::validTitleKey(key)) {
            ui::message("Invalid Title Key", "Leave blank or enter exactly 32 hexadecimal characters (0-9, A-F).");
            return false;
        }
    }
    const nus::Entry entry{tid, key, presetName.empty() ? tid : presetName, "", ""};
    auto doFetch = [&] {
        HomeBlock home;
        const console::Keys keys = console::keys();
        console::removeFolder(OWN_BASE);
        mkdir(HOME.c_str(), 0777);
        mkdir(OWN_BASE.c_str(), 0777);
        // Don't trust mkdir's return (it reports EEXIST if a stray folder lingered); just require the folder to exist.
        if (!exists(OWN_BASE)) throw Error("The SD card could not be written.");
        try {
            ui::work("Downloading base title", [&] {
                nus::fetchBase(
                    entry, OWN_BASE, keys.wiiu,
                    [&](const std::string &stage, uint64_t done, uint64_t total) {
                        const std::string amount = total ? sizeText(done) + " / " + sizeText(total) : stage;
                        ui::reportProgress({presetName.empty() ? "Base title" : presetName, "Nintendo CDN", amount, "—", "—"},
                                           done, total, 0);
                    },
                    [] { return !ui::cancelled(); });
            }, "Cancel");
        } catch (...) {
            console::removeFolder(OWN_BASE);
            throw;
        }
    };
    bool ok;
    if (silent) {
        ok = true;
        try {
            doFetch();
        } catch (const Stopped &) {
            ok = false;
            if (stopped) *stopped = true; // the user pressed Stop, not a failure
        } catch (...) {
            ok = false; // fall back quietly; OWN_BASE was already cleaned up by doFetch
        }
    } else {
        ok = attempt("Base title", doFetch);
    }
    if (!ok) return false;
    baseFolder = OWN_BASE;
    baseName = presetName.empty() ? ("Downloaded (" + tid + ")") : presetName;
    trySaveSettings();
    return true;
}

// Official Wii VC base titles (only Title IDs — downloaded straight from Nintendo's CDN). Shared by the foreground
// downloader and the silent startup prefetch.
struct BaseTitle {
    const char *tid;
    const char *name;
};
static const BaseTitle BASE_TITLES[] = {
    {"00050000101B0800", "Beat the Beat: Rhythm (EUR)"},
    {"00050000101B0700", "Rhythm Heaven Fever (USA)"},
};

bool downloadAutoBase(bool silent = false, bool *stopped = nullptr) {
    for (const auto &b : BASE_TITLES) {
        bool st = false;
        if (downloadBase(b.tid, b.name, silent, &st)) return true;
        if (st) { // the user pressed Stop — abort rather than start downloading the next base
            if (stopped) *stopped = true;
            return false;
        }
    }
    return false;
}

// A base is usable when it points at real firmware and is not an injected (00050002) title.
bool haveUsableBase() {
    return !baseFolder.empty() && baseFolder.find("/00050002/") == std::string::npos &&
           exists(baseFolder + "/code/fw.img");
}

// -- Silent base prefetch ------------------------------------------------------
// Fetches an official Wii VC base into wiibeam/base in the background at startup, so the first Wii install never has to
// wait for (or ask about) a base. It never touches the baseFolder/baseName globals itself (those stay on the UI
// thread); it only populates wiibeam/base and flips basePrefetchReady, and the UI thread adopts the result when it
// next needs a base.
std::atomic<bool> basePrefetchStop{false};
std::atomic<bool> basePrefetchRunning{false};
std::atomic<bool> basePrefetchReady{false};
std::atomic<int> prefetchedBaseIndex{-1};
std::thread basePrefetchThread;

void stopBasePrefetch() {
    basePrefetchStop = true;
    if (basePrefetchThread.joinable()) basePrefetchThread.join();
    basePrefetchRunning = false;
}

void startBasePrefetch() {
    if (basePrefetchRunning.exchange(true)) return;
    if (basePrefetchThread.joinable()) basePrefetchThread.join();
    basePrefetchStop = false;
    basePrefetchThread = std::thread([] {
        background(26); // below the artwork workers (24): the base is small and not urgent
        try {
            if (exists(OWN_BASE + "/code/fw.img") && exists(OWN_BASE + "/code/htk.bin")) {
                basePrefetchReady = true; // a previous run already fetched it
            } else {
                const console::Keys keys = console::keys();
                for (size_t i = 0; i < sizeof(BASE_TITLES) / sizeof(BASE_TITLES[0]); i++) {
                    if (basePrefetchStop || !ui::running()) break;
                    console::removeFolder(OWN_BASE);
                    mkdir(HOME.c_str(), 0777);
                    mkdir(OWN_BASE.c_str(), 0777);
                    try {
                        nus::fetchBase(nus::Entry{BASE_TITLES[i].tid, "", BASE_TITLES[i].name, "", ""}, OWN_BASE, keys.wiiu,
                                       [](const std::string &, uint64_t, uint64_t) {},
                                       [] { return !basePrefetchStop && ui::running(); });
                        prefetchedBaseIndex = (int) i;
                        basePrefetchReady = true;
                        break;
                    } catch (...) {
                        console::removeFolder(OWN_BASE);
                        if (basePrefetchStop || !ui::running()) break; // stop/close: don't try the next one
                    }
                }
            }
        } catch (...) {
        }
        basePrefetchRunning = false;
    });
}

// On the UI thread: take over a base the prefetch (or an earlier run) left in wiibeam/base. Returns true if a usable
// base is now set.
bool adoptPrefetchedBase() {
    if (haveUsableBase()) return true;
    if (exists(OWN_BASE + "/code/fw.img") && exists(OWN_BASE + "/code/htk.bin")) {
        baseFolder = OWN_BASE;
        const int idx = prefetchedBaseIndex.load();
        baseName = idx >= 0 ? BASE_TITLES[idx].name : "Downloaded base";
        trySaveSettings();
        return true;
    }
    return false;
}

// The manual base picker is no longer offered in Settings (the base is downloaded automatically); kept for reference.
[[maybe_unused]] bool chooseBase() {
    const std::vector<console::Title> found = wiiTitles();
    std::vector<ui::Choice> names;
    names.push_back({"Download base automatically",
                     "Recommended — no Wii game needed on your console.", -1, ui::Choice::Good});
    for (auto &t : found) {
        const std::string where = t.device == "USB" ? "USB storage" : t.device == "SD" ? "SD card" : "console memory";
        const std::string detail = t.injected ? "Injected title (not recommended) · " + where : "Official Wii VC · " + where;
        names.push_back({t.name, detail, -1, t.injected ? ui::Choice::Bad : ui::Choice::Good});
    }
    names.push_back({"Enter a custom Title ID...",
                     "Download a different Wii Virtual Console base from NUS.", -1, ui::Choice::Normal});
    const int at = ui::list("Pick a base Wii title", names).index;
    if (at < 0) return false;
    if (at == 0) return downloadAutoBase();
    if ((size_t) at > found.size()) return downloadBase();
    setBase(found[at - 1]);
    return true;
}

std::mutex baseLock;               // baseFolder: written by the UI thread, read by the engine
std::atomic<bool> baseFetched{false}; // the engine put a base in OWN_BASE; the UI thread saves it as the chosen one

bool ownBaseReady() { return exists(OWN_BASE + "/code/fw.img") && exists(OWN_BASE + "/code/htk.bin"); }

// The base for a Wii install, on the engine's thread. Fetches an official one if there is none, and never asks.
std::string baseForInstall() {
    {
        std::lock_guard guard(baseLock);
        if (haveUsableBase()) return baseFolder;
    }
    const ui::Reporter out = ui::reporter();
    out.progress({"", "Base title", "Getting the Wii base title", "", ""}, 0, 0, -1);
    while (basePrefetchRunning) { // the startup download is nearly always further along than a new one
        if (out.cancelled()) throw Stopped{};
        SDL_Delay(100);
    }
    if (!ownBaseReady()) {
        std::string problem;
        const console::Keys keys = console::keys();
        for (const auto &b : BASE_TITLES) {
            console::removeFolder(OWN_BASE);
            mkdir(OWN_BASE.c_str(), 0777);
            try {
                nus::fetchBase(nus::Entry{b.tid, "", b.name, "", ""}, OWN_BASE, keys.wiiu,
                               [out](const std::string &, uint64_t done, uint64_t total) {
                                   out.progress({"", "Base title", "Getting the Wii base title", "", ""}, done, total, -1);
                               },
                               [out] { return !out.cancelled(); });
                break;
            } catch (const Stopped &) {
                console::removeFolder(OWN_BASE);
                throw;
            } catch (const std::exception &e) {
                console::removeFolder(OWN_BASE);
                problem = e.what();
            }
        }
        if (!ownBaseReady()) throw Error("The Wii base title could not be downloaded. " + problem);
    }
    baseFetched = true;
    return OWN_BASE;
}

std::string downloadFolder(int location) {
    return location ? downloadRoot(location) + FOLDER + "/downloads" : DOWNLOADS;
}

// Downloads, converts and installs a Wii game on the engine's thread. prepareWii has asked everything already.
void downloadAndInstall(const QueueItem &item) {
    const archive::Disc &d = item.disc;
    const ui::Reporter out = ui::reporter(); // the callbacks below can come from helper threads
    const std::string dlDir = downloadFolder(item.location);
    if (d.gameId.size() == 6 && packageReady(d.gameId, item.mode)) { // only the install itself is left
        installPackage({d.gameId, d.cleanTitle, 0}, item.usb);
        if (const std::string image = archive::keptImage(d, dlDir); !image.empty() && !keepDownloads) removeDisc(image);
        installedDirty = true;
        return;
    }
    const std::string base = baseForInstall();
    if (item.location) mkdir((downloadRoot(item.location) + FOLDER).c_str(), 0777);
    mkdir(dlDir.c_str(), 0777);
    std::string image = archive::keptImage(d, dlDir); // kept from an earlier install

    std::string id;
    {
        HomeBlock home;
        if (image.empty()) {
            try {
                ui::work("Downloading", [&] {
                    std::string lastLabel;
                    Uint64 since = 0;
                    uint64_t before = 0, speed = 0;
                    image = archive::fetchGame(
                        d, account, dlDir,
                        [&](const std::string &label, uint64_t done, uint64_t total) {
                            const Uint64 now = SDL_GetTicks64();
                            if (label != lastLabel) {
                                lastLabel = label;
                                since = now;
                                before = done;
                                speed = 0;
                            } else if (now - since >= 1500 && done >= before) {
                                const uint64_t latest = (done - before) * 1000 / (now - since);
                                speed = speed ? (speed * 2 + latest) / 3 : latest;
                                since = now;
                                before = done;
                            }
                            const bool extracting = label == "Extracting";
                            const int step = extracting ? 1 : 0;
                            const std::string thirdCol = extracting ? "Unpacking" : "Archive.org";
                            const std::string amount = total ? sizeText(done) + " / " + sizeText(total) : sizeText(done);
                            const std::string eta =
                                (speed && total > done) ? timeText((total - done) / speed) : "Measuring...";
                            out.progress({d.cleanTitle, thirdCol, amount, speed ? speedText(speed) : "—", eta}, done,
                                         total, step);
                        },
                        [out] { return !out.cancelled(); });
                }, "Cancel", d.gameId);
            } catch (...) {
                if (!keepDownloads) archive::removePartialDownload(d, dlDir); // kept, it resumes next time
                throw;
            }
        }

        // The package is named by game ID. If Archive.org's name did not match one, the disc itself says.
        id = d.gameId;
        if (id.size() != 6) {
            try {
                id = readDiscInfo(image).id;
            } catch (const Error &) {
                id.clear();
            }
        }
        try {
            if (id.size() != 6) throw Error("The downloaded disc image could not be read. Try downloading it again.");
            convertAndInstall({image, id, d.cleanTitle, d.genre, fileExtension(image), 0, d.region}, item.mode, item.usb, base);
        } catch (...) {
            if (!keepDownloads) removeDisc(image);
            throw;
        }
        if (!keepDownloads) removeDisc(image);
    }
    installedDirty = true;
}

// The questions a game needs before it can install unattended. False if the user backs out. `needed` is the free space
// it takes on the SD card, or 0 if that does not matter.
bool prepareWii(QueueItem &q, uint64_t &needed) {
    const archive::Disc &d = q.disc;
    if (!canInstall() || !chooseTarget(d.cleanTitle, q.usb)) return false;
    q.location = downloadLocation;
    if (q.location || !archive::keptImage(d, downloadFolder(0)).empty()) return true;
    // The download (split across FAT32-sized parts if over 4 GB) and the extracted disc image are on the card
    // together for a while. Single-layer Wii discs are ~4.7 GB; dual-layer discs are ~8.5 GB.
    const uint64_t discEst = d.size > 4699979776ull ? 8511160320ull : 4699979776ull;
    needed = d.size + discEst + 64 * 1024 * 1024;
    return true;
}

bool prepareWiiU(QueueItem &q, uint64_t size, uint64_t &needed) {
    if (!canInstall() || !chooseTarget(q.name, q.usb)) return false;
    if (size) needed = size + 128 * 1024 * 1024; // the title goes to the SD card first, whatever the target
    return true;
}

// Asks what to do when the SD card is too full. False if the user backs out.
bool confirmSpace(QueueItem &q, uint64_t needed, uint64_t free) {
    if (free == UINT64_MAX || free >= needed) return true;
    if (q.isWiiU)
        return ui::confirm("Low SD card space",
                           q.name + " needs about " + sizeText(needed) + " free on the SD card to download, but only " +
                               sizeText(free) + " is free. The download may fail partway through.",
                           "Try anyway");
    const int pick = ui::list("Not enough SD card space",
                              {{"Use USB storage instead", "Make sure your USB drive has at least " + sizeText(needed) + " free."},
                               {"Use Console memory (NAND)", "Warning: filling NAND can prevent Wii U apps from saving."},
                               {"Cancel", sizeText(free) + " free on SD, need about " + sizeText(needed) + "."}})
                         .index;
    if (pick != 0 && pick != 1) return false;
    q.location = downloadLocation = pick + 1;
    trySaveSettings();
    return true;
}

// Reading the free space can take a moment, so it runs on its own thread while the Download button shows that it is
// busy. downloadsFrame() then adds the waiting games, even if the user has left the page. UI thread only.
struct SpaceCheck {
    QueueItem item;
    uint64_t needed;
};
std::vector<SpaceCheck> spaceChecks;
std::thread spaceThread;
std::atomic<bool> spaceRunning{false};
uint64_t spaceFree = UINT64_MAX; // read only once spaceRunning is false (the console has no 64-bit atomics)

void addDownload(const QueueItem &q, uint64_t needed) {
    if (!needed) {
        enqueueDownload(q);
        return startDownloadEngine();
    }
    spaceChecks.push_back({q, needed});
    if (spaceRunning.exchange(true)) return; // the answer on its way serves this game too
    if (spaceThread.joinable()) spaceThread.join();
    spaceThread = std::thread([] {
        uint64_t free = UINT64_MAX, total = 0;
        if (!console::sdSpace(free, total)) free = UINT64_MAX;
        spaceFree = free;
        spaceRunning = false;
    });
}

void stopSpaceCheck() {
    if (spaceThread.joinable()) spaceThread.join();
}

void finishSpaceChecks() {
    if (spaceChecks.empty() || spaceRunning) return;
    const std::vector<SpaceCheck> checks = std::move(spaceChecks);
    spaceChecks.clear();
    for (const auto &c : checks) {
        QueueItem q = c.item;
        if (!confirmSpace(q, c.needed, spaceFree)) continue;
        enqueueDownload(q);
        startDownloadEngine();
    }
}

ui::DownloadState downloadState(const std::string &id) {
    for (const auto &c : spaceChecks)
        if (c.item.id() == id) return ui::DownloadState::Checking;
    std::lock_guard guard(queueLock);
    if (activeId == id)
        return ui::backgroundInstalling()         ? ui::DownloadState::Installing
               : ui::Reporter{true}.cancelled() ? ui::DownloadState::Cancelling
                                                : ui::DownloadState::Downloading;
    for (const auto &q : downloadQueue)
        if (q.id() == id)
            return activeId.empty() && engineAlive && &q == &downloadQueue.front() ? ui::DownloadState::Downloading
                                                                                   : ui::DownloadState::Waiting;
    return ui::DownloadState::None;
}

// Some changes would pull files out from under a running install.
bool downloadsIdle() {
    {
        std::lock_guard guard(queueLock);
        if (!engineAlive) return true;
    }
    ui::message("Downloads are running", "Wait for your downloads to finish, or cancel them in Downloads, then try again.");
    return false;
}

// Merges the browse catalog (the one shipped in the app and an optional larger wiibeam/catalog.txt the user adds)
// with the user's own wiibeam/nus.txt, deduped by Title ID. The catalog carries names/regions/art but no keys; the
// user's list supplies keys for titles they own and overrides the display fields. nus.txt stays the writable store.
std::mutex wiiuCatalogLock;
uint32_t wiiuCatalogGen = 1;
bool wiiuCatalogLoaded = false;
std::vector<nus::Entry> wiiuCatalogCache;

const std::vector<nus::Entry> &loadWiiUCatalog() {
    std::lock_guard guard(wiiuCatalogLock);
    if (wiiuCatalogLoaded) return wiiuCatalogCache;
    std::vector<nus::Entry> out;
    std::map<std::string, size_t> byId;
    auto merge = [&](std::vector<nus::Entry> src, bool overlay) {
        for (auto &e : src) {
            auto it = byId.find(e.titleId);
            if (it == byId.end()) {
                byId[e.titleId] = out.size();
                out.push_back(std::move(e));
            } else if (overlay) {
                nus::Entry &d = out[it->second];
                if (!e.titleKey.empty()) d.titleKey = e.titleKey;
                if (!e.name.empty() && e.name != e.titleId) d.name = e.name;
                if (!e.region.empty()) d.region = e.region;
                if (!e.genre.empty()) d.genre = e.genre;
                if (!e.art.empty()) d.art = e.art;
                if (!e.desc.empty()) d.desc = e.desc;
            }
        }
    };
    merge(nus::loadList(NUS_BUNDLED), false);
    merge(nus::loadList(NUS_CATALOG), false);
    merge(nus::loadList(NUS_LIST), true);
    wiiuCatalogCache = std::move(out);
    wiiuCatalogLoaded = true;
    return wiiuCatalogCache;
}

// Remembers a title key the user entered for a title they own, so a later install skips the prompt.
void saveWiiUKey(const nus::Entry &entry) {
    auto list = nus::loadList(NUS_LIST);
    bool found = false;
    for (auto &x : list)
        if (x.titleId == entry.titleId) {
            x = entry;
            found = true;
            break;
        }
    if (!found) list.push_back(entry);
    nus::saveList(NUS_LIST, list);
    {
        std::lock_guard guard(wiiuCatalogLock);
        wiiuCatalogLoaded = false;
        wiiuCatalogGen++;
    }
}

// Downloads and installs a Wii U title on the engine's thread. prepareWiiU has asked everything already.
void downloadAndInstallWiiU(const nus::Entry &entry, bool usb) {
    const ui::Reporter out = ui::reporter(); // the callbacks below can come from helper threads
    const std::string pkgId = "nus_" + entry.titleId;
    const std::string outDir = packageFolder(pkgId);
    const bool ready = packageReady(pkgId, ""); // only the install itself is left
    if (!ready) {
        mkdir((SD + PACKAGES).c_str(), 0777);
        removePackage(pkgId);
        if (mkdir(outDir.c_str(), 0777) != 0) throw Error("The SD card could not be written.");
    }
    const console::Keys keys = console::keys();
    try {
        HomeBlock home;
        if (!ready) ui::work("Downloading Wii U title", [&] {
            Uint64 since = 0;
            uint64_t before = 0, speed = 0;
            nus::fetchTitle(
                entry, outDir, keys.wiiu,
                [&](const std::string &stage, uint64_t done, uint64_t total) {
                    const Uint64 now = SDL_GetTicks64();
                    if (!since || done < before) {
                        since = now;
                        before = done;
                        speed = 0;
                    } else if (now - since >= (speed ? 2000 : 1000)) {
                        const uint64_t latest = (done - before) * 1000 / (now - since);
                        speed = speed ? (speed * 4 + latest) / 5 : latest; // smooth chunk bursts into sustained speed
                        since = now;
                        before = done;
                    }
                    const std::string amount = total ? sizeText(done) + " / " + sizeText(total) : stage;
                    const std::string eta =
                        (speed && total > done) ? timeText((total - done) / speed) : (total ? "Measuring..." : "—");
                    out.progress({entry.name, "Nintendo CDN", amount, speed ? speedText(speed) : "—", eta}, done,
                                 total, 10);
                },
                [out] { return !out.cancelled(); });
            writeText(packageNote(pkgId), entry.name + "\n0\n");
        }, "Cancel");

        ui::work("Installing", [&] {
            ui::reportProgress({entry.name, "Writing...", "", usb ? "To USB storage" : "To console memory", "—"}, 0, 0, 11);
            std::lock_guard<std::mutex> mcpGuard(mcpLock); // never run while a delete is uninstalling
            console::install(PACKAGES + "/" + pkgId, usb, entry.name);
        }, "");
    } catch (const console::InstallBlocked &) {
        throw; // the package is kept for the next try
    } catch (...) {
        removePackage(pkgId);
        throw;
    }
    removePackage(pkgId);
    installedDirty = true;
}

// A demo, trial, beta, promo or event preview: by title type (00050002), genre ("Demo"), whole-word markers
// (so real games like "Demon's Crest" and "Muramasa: The Demon Blade" are safe), or Japanese demo markers.
static bool isWiiUDemo(const std::string &titleId, const std::string &name, const std::string &genre = "") {
    if (titleId.rfind("00050002", 0) == 0) return true;
    if (genre.find("Demo") != std::string::npos || genre.find("demo") != std::string::npos) return true;
    std::string s = name;
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    auto word = [&](const std::string &w) {
        for (size_t p = s.find(w); p != std::string::npos; p = s.find(w, p + 1))
            if ((p == 0 || !alnum(s[p - 1])) && (p + w.size() >= s.size() || !alnum(s[p + w.size()]))) return true;
        return false;
    };
    return word("demo") || word("trial") || word("beta") || word("promo") || word("kiosk") || word("lite") ||
           word("testfire") || s.find("event preview") != std::string::npos ||
           s.find("free to try") != std::string::npos || s.find("beta test") != std::string::npos ||
           s.find("wii fit u (free)") != std::string::npos || name.find("体験版") != std::string::npos ||
           name.find("お試し") != std::string::npos || name.find("ベータテスト") != std::string::npos;
}

// Non-game apps: streaming/media/software channels and utilities. Controlled by its own "Hide apps" toggle.
static bool isWiiUApp(const std::string &name, const std::string &genre = "") {
    if (genre.find("Apps & Media") != std::string::npos || genre.find("Multimedia") != std::string::npos ||
        genre.find("Software") != std::string::npos || genre.find("multimedia") != std::string::npos ||
        genre.find("software") != std::string::npos)
        return true;
    std::string s = name;
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    static const char *const APP_MARKS[] = {
        "amazon / lovefilm", "amazon instant video", "amazon video", "amazonビデオ", "amazon ビデオ",
        "bandai channel", "bbc iplayer", "crunchyroll", "demae can", "hulu plus", "napster", "netflix",
        "niconico", "nintendo tvii", "rakuten tv", "uplay", "youtube", "wii fit u info", "wii fit uのご案内",
        "wii fit u quick check", "wii fit u デイリーチェック", "wii karaoke u", "カラオケjoysound",
        "wii カラオケ", "wii street u", "panorama view", "pixel paint", "sdk paint", "art academy: sketchpad",
    };
    for (const char *m : APP_MARKS)
        if (s.find(m) != std::string::npos) return true;
    return s.size() > 4 && s.compare(s.size() - 4, 4, " app") == 0;
}

// Virtual Console titles identified by GameTDB's 4-char Wii U platform prefix:
// F=NES, J=SNES, N=N64, P=GBA/TurboGrafx-16, D=DS, V=Wii VC.
static bool isWiiUVC(const std::string &art) {
    if (art.size() != 4) return false;
    const char p = art[0];
    return p == 'F' || p == 'J' || p == 'N' || p == 'P' || p == 'D' || p == 'V';
}

static std::string normWiiUKey(const std::string &name) {
    std::string k;
    for (unsigned char c : name) {
        if (c >= 'A' && c <= 'Z') k += char(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) k += char(c);
    }
    return k;
}

// What a Wii U title shares with its other regions: its name, and its game code without the region letter, because some
// games are named differently elsewhere. Demos stay apart from the full game.
static std::vector<std::string> wiiuRegionKeys(const nus::Entry &e) {
    const std::string kind = isWiiUDemo(e.titleId, e.name, e.genre) ? "d:" : "g:";
    std::vector<std::string> keys;
    if (std::string name = normWiiUKey(e.name); !name.empty()) keys.push_back(kind + name);
    if (e.art.size() == 4 || e.art.size() == 6)
        keys.push_back(kind + std::to_string(e.art.size()) + ":" + e.art.substr(0, 3));
    return keys;
}

static std::string stripWiiULeadingTag(std::string s) {
    while (!s.empty() && s.front() == '(') {
        size_t close = s.find(')');
        if (close == std::string::npos) break;
        s.erase(0, close + 1);
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
    }
    return s;
}

static std::string wiiuVariantLabel(const nus::Entry &e, bool primary) {
    std::string tag;
    if (e.name.size() > 2 && e.name.front() == '(') {
        size_t close = e.name.find(')');
        if (close != std::string::npos) tag = e.name.substr(1, close - 1);
    }
    if (tag.empty() && isWiiUDemo(e.titleId, e.name, e.genre)) tag = "Demo";
    std::string label = e.titleId.size() == 16 ? e.titleId : (e.name.empty() ? "Version" : e.name);
    if (!tag.empty()) label = tag + "  —  " + label;
    else if (primary) label += "  (Default)";
    return label;
}

ui::Result showWiiU() {
    ui::LibraryState &wiiuState = wiiuLibrary;
    static uint32_t builtGen = 0;
    static std::vector<std::vector<nus::Entry>> groups;
    static std::vector<ui::Game> games;
    auto rebuildIfNeeded = [&] {
        if (builtGen == wiiuCatalogGen) return;
        std::vector<std::vector<nus::Entry>> nextGroups;
        std::vector<ui::Game> nextGames;
        ui::work("Loading", [&] {
            const auto &entries = loadWiiUCatalog();
            std::map<std::string, size_t> groupIndex;
            for (const auto &e : entries) {
                const std::string baseKey = normWiiUKey(stripWiiULeadingTag(e.name));
                const std::string k = baseKey.empty() ? e.titleId : e.region + ":" + baseKey;
                auto it = groupIndex.find(k);
                if (it == groupIndex.end()) {
                    groupIndex[k] = nextGroups.size();
                    nextGroups.push_back({e});
                } else {
                    nextGroups[it->second].push_back(e);
                }
            }
            for (auto &v : nextGroups) {
                // Full games always sort before demos and event previews, so the full game is the default.
                std::sort(v.begin(), v.end(), [](const nus::Entry &a, const nus::Entry &b) {
                    const bool da = isWiiUDemo(a.titleId, a.name, a.genre);
                    const bool db = isWiiUDemo(b.titleId, b.name, b.genre);
                    if (da != db) return !da;
                    return a.titleId < b.titleId;
                });
            }
            // Sort Wii U groups alphabetically by display title (ignoring leading tags like "(Demo)"), then region.
            std::sort(nextGroups.begin(), nextGroups.end(),
                      [](const std::vector<nus::Entry> &a, const std::vector<nus::Entry> &b) {
                          const std::string na = stripWiiULeadingTag(a[0].name);
                          const std::string nb = stripWiiULeadingTag(b[0].name);
                          if (int c = strcasecmp(na.c_str(), nb.c_str())) return c < 0;
                          if (int c = strcasecmp(a[0].region.c_str(), b[0].region.c_str())) return c < 0;
                          return a[0].titleId < b[0].titleId;
                      });
            nextGames.reserve(nextGroups.size());
            for (const auto &v : nextGroups) {
                const nus::Entry *rep = &v[0];
                ui::Game g{rep->titleId, rep->titleId, rep->name, rep->genre, "NUS", 0, rep->region};
                if (!rep->art.empty()) {
                    registerWiiUCoverFallback(rep->art, rep->titleId);
                    g.cover = "wiiu-" + rep->art;
                } else {
                    g.cover = "idbe-" + rep->titleId;
                }
                g.demo = isWiiUDemo(rep->titleId, rep->name, rep->genre);
                g.app = isWiiUApp(rep->name, rep->genre);
                g.vc = isWiiUVC(rep->art);
                nextGames.push_back(g);
            }
        }, "");
        groups = std::move(nextGroups);
        games = std::move(nextGames);
        builtGen = wiiuCatalogGen;
    };
    while (ui::running()) {
        rebuildIfNeeded();
        if (groups.empty()) {
            const ui::Result r = ui::list(
                "",
                {{"Add Wii U title", "Enter a 16-char Title ID and optional Title Key."}},
                0, ui::WiiUTab,
                "The Wii U catalog is empty.\nAdd a title here, or drop a catalog.txt in wiibeam/\n"
                "Format: TITLEID|TITLEKEY|Name|Region|Genre|ArtID|Description");
            if (r.tab != ui::NoTab) return r;
            if (r.index < 0) return r;
            if (r.index == 0) {
                std::string tid, key, name;
                if (!ui::keyboard("Title ID", "16 hex characters (e.g. 0005000010101D00)", tid, 16, "Next", false, true))
                    continue;
                for (char &c : tid)
                    if (c >= 'a' && c <= 'f') c -= 32;
                if (!nus::validTitleId(tid)) {
                    ui::message("Invalid Title ID", "Enter exactly 16 hexadecimal characters (0-9, A-F).");
                    continue;
                }
                if (!ui::keyboard("Title Key (optional)", "32 hex chars if NUS has no public ticket", key, 32, "Next", false,
                                  true))
                    continue;
                for (char &c : key)
                    if (c >= 'a' && c <= 'f') c -= 32;
                if (!nus::validTitleKey(key)) {
                    ui::message("Invalid Title Key", "Leave blank or enter exactly 32 hexadecimal characters (0-9, A-F).");
                    continue;
                }
                if (!ui::keyboard("Display name (optional)", "Shown in the Wii U library grid", name, 48, "Next", false, true))
                    continue;
                if (name.empty()) name = tid;
                std::string art;
                ui::keyboard("Cover art code (optional)", "GameTDB 6-char ID for box art, e.g. AMKE01", art, 6, "Save", false,
                             true);
                for (char &c : art)
                    if (c >= 'a' && c <= 'z') c -= 32;
                saveWiiUKey({tid, key, name, "", "", art, ""});
            }
            continue;
        }
        wiiuState.hideInstalled = library.hideInstalled;
        if (wiiuState.hideInstalled) {
            std::set<std::string> scanned; // titles the console scan found installed, even ones WiiBeam never installed
            {
                std::lock_guard guard(installedLock);
                scanned = scanInstalledIds;
            }
            std::set<std::string> owned; // region keys of everything installed
            for (size_t i = 0; i < groups.size(); i++) {
                games[i].installed = false;
                for (const auto &e : groups[i]) {
                    if (!wiiuState.installed.count(e.titleId) && !scanned.count(e.titleId)) continue;
                    games[i].installed = true;
                    if (installedAnyRegion)
                        for (auto &k : wiiuRegionKeys(e)) owned.insert(std::move(k));
                }
            }
            if (!owned.empty())
                for (size_t i = 0; i < groups.size(); i++)
                    for (const auto &k : wiiuRegionKeys(groups[i][0]))
                        if (owned.count(k)) games[i].installed = true;
        }
        const ui::Result r = ui::library(games, wiiuState, ui::WiiUTab, "No Wii U games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0) return r;
        if ((size_t) r.index >= groups.size()) continue;
        const std::vector<nus::Entry> &variants = groups[r.index];
        int chosen = 0;
        // No longer shown on the game page (SD free pill was removed); skip measuring on open.
        const uint64_t sdFreeNow = 0;
        static std::map<std::string, uint64_t> sizeCache;
        auto readSizeFor = [&](const std::string &tid) -> uint64_t {
            if (auto it = sizeCache.find(tid); it != sizeCache.end()) return it->second;
            uint64_t sz = 0;
            // Allow B to cancel so a slow/stalled metadata read can never freeze the user on this screen.
            ui::work("Reading game size", [&] { sz = nus::fetchSize(tid, [] { return !ui::cancelled(); }); }, "Back");
            if (sz > 0) sizeCache[tid] = sz;
            return sz;
        };
        uint64_t sizeNow = readSizeFor(variants[chosen].titleId);
        while (ui::running()) {
            const nus::Entry &selected = variants[chosen];
            ui::Game g{selected.titleId, selected.titleId, selected.name, selected.genre, "NUS", sizeNow, selected.region};
            g.cover = !selected.art.empty() ? "wiiu-" + selected.art : "idbe-" + selected.titleId;
            const std::string detail = !selected.desc.empty() ? selected.desc
                                       : selected.titleKey.empty()
                                           ? "Downloads directly from Nintendo's CDN. No title key needed."
                                           : "Downloads directly from Nintendo's CDN using your saved title key.";
            const std::string variantLabel = variants.size() > 1 ? wiiuVariantLabel(selected, chosen == 0) : "";
            const auto queued = [id = "wiiu:" + selected.titleId] { return downloadState(id); };
            const ui::GamePageResult gp = ui::gamePage(g, {}, 0, wiiuState.favorites.count(selected.titleId),
                                                       wiiuState.installed.count(selected.titleId), sdFreeNow, "", detail,
                                                       true, variantLabel, queued);
            if (gp.variantPickerRequested) {
                std::vector<ui::Choice> choices;
                for (size_t i = 0; i < variants.size(); i++) choices.push_back({wiiuVariantLabel(variants[i], i == 0)});
                const int pick = ui::list("Version", choices, chosen).index;
                if (pick >= 0 && pick != chosen) {
                    chosen = pick;
                    sizeNow = readSizeFor(variants[chosen].titleId);
                }
                continue;
            }
            if (gp.queueToggled) {
                QueueItem q{true,           selected.titleId, selected.name,     "", selected.region,
                            selected.genre, selected.art,     selected.titleKey, ""};
                if (gp.wasQueued) {
                    dropDownload(q.id(), q.name);
                } else if (uint64_t needed = 0; prepareWiiU(q, sizeNow, needed)) {
                    addDownload(q, needed);
                }
                continue;
            }
            if (gp.favoriteToggled) {
                if (wiiuState.favorites.count(selected.titleId)) wiiuState.favorites.erase(selected.titleId);
                else wiiuState.favorites.insert(selected.titleId);
                trySaveSettings();
                continue;
            }
            break;
        }
    }
    return {};
}

// On the installed tab, updates and DLC are folded under the base game they belong to (they share the low 32 bits of
// the Title ID). Each base game shows as one tile, with its add-ons listed on its page.
struct InstalledGroup {
    console::Title base;
    std::vector<console::Title> addOns; // updates and DLC for this game
};

static bool isWiiTitle(const console::Title &t) { return t.kind == "Wii VC" || t.kind == "Wii" || t.kind == "Wii Inject"; }
static bool isAddOn(const console::Title &t) { return t.kind == "Update" || t.kind == "DLC"; }

static std::vector<InstalledGroup> groupInstalled(const std::vector<console::Title> &titles) {
    std::vector<InstalledGroup> groups;
    std::map<uint32_t, int> baseByLow;
    for (const auto &t : titles)
        if (!isAddOn(t)) {
            baseByLow[(uint32_t) t.titleId] = (int) groups.size();
            groups.push_back({t, {}});
        }
    for (const auto &t : titles)
        if (isAddOn(t)) {
            auto it = baseByLow.find((uint32_t) t.titleId);
            if (it != baseByLow.end()) groups[it->second].addOns.push_back(t);
            else groups.push_back({t, {}}); // an add-on whose base game is not installed: show it on its own
        }
    return groups;
}

std::vector<InstalledGroup> installedGroupsCache;
std::vector<ui::Game> installedGamesCache;
std::atomic<bool> installedLoaded{false};
std::atomic<bool> installedScanning{false};
std::thread installedThread;

void stopInstalledScan() {
    if (installedThread.joinable()) installedThread.join();
}

void startInstalledScan() {
    if (installedScanning.exchange(true)) return;
    if (installedThread.joinable()) installedThread.join();
    installedThread = std::thread([] {
        background(20); // higher priority than artwork workers (24) so Installed finishes first
        try {
            const std::vector<console::Title> titles = console::installedTitles();
            auto groups = groupInstalled(titles);

            std::map<std::string, std::string> artById;
            for (const auto &e : loadWiiUCatalog())
                if (!e.art.empty()) {
                    artById[e.titleId] = e.art;
                    registerWiiUCoverFallback(e.art, e.titleId);
                }
            auto coverFor = [&](const console::Title &t) -> std::string {
                if (isWiiTitle(t)) {
                    std::string id = archive::coverIdFor(t.name);
                    return id.empty() ? "" : id;
                }
                char tid[20];
                snprintf(tid, sizeof tid, "%016llX", (unsigned long long) t.titleId);
                auto it = artById.find(tid);
                return it != artById.end() ? "wiiu-" + it->second : std::string("idbe-") + tid;
            };

            std::vector<ui::Game> games;
            std::set<std::string> scanIds;
            games.reserve(groups.size());
            for (const auto &g : groups) {
                ui::Game game;
                char tid[20];
                snprintf(tid, sizeof tid, "%016llX", (unsigned long long) g.base.titleId);
                game.key = tid;
                game.title = g.base.name;
                game.genre = isWiiTitle(g.base) ? "Wii" : "Wii U";
                game.cover = coverFor(g.base);
                games.push_back(std::move(game));
                // Record a browse id so the Wii/Wii U tabs can hide this title even though WiiBeam did not install it.
                if (isWiiTitle(g.base)) {
                    std::string id = archive::coverIdFor(g.base.name);
                    if (!id.empty()) scanIds.insert(id);
                } else
                    scanIds.insert(tid);
            }
            {
                std::lock_guard guard(installedLock);
                installedGroupsCache = std::move(groups);
                installedGamesCache = std::move(games);
                scanInstalledIds = std::move(scanIds);
                installedLoaded = true;
                installedDirty = false;
            }
        } catch (...) {
        }
        installedScanning = false;
    });
}

ui::Result showInstalled() {
    static ui::LibraryState installedState;
    if ((!installedLoaded || installedDirty) && !installedScanning) startInstalledScan();

    while (ui::running()) {
        std::vector<InstalledGroup> groups;
        std::vector<ui::Game> games;
        bool scanning = false;
        {
            std::lock_guard guard(installedLock);
            groups = installedGroupsCache;
            games = installedGamesCache;
            scanning = installedScanning.load();
        }
        const ui::Result r = ui::library(games, installedState, ui::InstalledTab,
                                         scanning ? "Scanning installed games..." : "No Wii or Wii U games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.refresh) {
            startInstalledScan();
            continue;
        }
        if (r.index < 0 || (size_t) r.index >= groups.size()) return r;

        auto load = [&] {
            installedDirty = true;
            startInstalledScan();
            if (installedThread.joinable()) installedThread.join();
            std::lock_guard guard(installedLock);
            groups = installedGroupsCache;
            games = installedGamesCache;
        };

        const InstalledGroup grp = groups[r.index];
        const console::Title chosen = grp.base;
        auto deviceWord = [](const console::Title &t) { return t.device == "USB" ? "USB storage" : "console memory"; };

        std::string subtitle = chosen.kind;
        for (const auto &a : grp.addOns) subtitle += " · " + a.kind;
        std::vector<ui::Choice> actions;
        actions.push_back({"Delete game",
                           grp.addOns.empty() ? "Permanently removes this title from " + chosen.device + "."
                                              : "Removes this game and its update/DLC from " + chosen.device + ".",
                           -1, ui::Choice::Bad});
        for (const auto &a : grp.addOns)
            actions.push_back({"Delete " + a.kind, "Removes just this " + a.kind + ", keeping the game.", -1, ui::Choice::Bad});

        const int pick = ui::list(chosen.name + "  —  " + subtitle, actions).index;
        if (pick < 0) continue;

        // Removes one or more titles as a single action: the base game on its own, the base plus its update and DLC,
        // or a single add-on. A delete can run while games are downloading; only the brief install write (which uses
        // the same MCP title service) must not overlap it, so each uninstall takes mcpLock to serialize that race.
        auto removeTitles = [&](const std::vector<console::Title> &titles, const std::string &label,
                                const std::string &confirmBody) {
            if (ui::backgroundInstalling()) {
                ui::message("Install in progress",
                            "A game is being written to the console right now. Try deleting again when it finishes.");
                return;
            }
            if (!ui::confirm("Delete " + label + "?", confirmBody, "Delete")) return;
            if (attempt("Delete", [&] {
                    ui::work("Deleting", [&] {
                        for (const auto &t : titles) {
                            ui::report(t.name + "\nUninstalling...", 0, 0);
                            std::lock_guard<std::mutex> mcpGuard(mcpLock); // wait out any install write, then uninstall
                            console::uninstallTitle(t);
                        }
                    }, "");
                })) {
                for (const auto &t : titles)
                    if (baseFolder == t.folder) baseFolder.clear(), baseName.clear(), trySaveSettings();
                ui::message("Deleted", titles.size() > 1 ? label + " and its extras were removed." : label + " was removed.");
                load();
            }
        };

        if (pick == 0) {
            std::vector<console::Title> all{chosen};
            for (const auto &a : grp.addOns) all.push_back(a);
            std::string body = "This permanently uninstalls \"" + chosen.name + "\"";
            if (!grp.addOns.empty()) {
                body += " and its ";
                for (size_t i = 0; i < grp.addOns.size(); ++i) body += (i ? " and " : "") + grp.addOns[i].kind;
            }
            body += std::string(" from ") + deviceWord(chosen) + ". This cannot be undone.";
            removeTitles(all, chosen.name, body);
        } else if (pick >= 1 && pick - 1 < (int) grp.addOns.size()) {
            const console::Title &a = grp.addOns[pick - 1];
            removeTitles({a}, a.kind + " for " + chosen.name,
                         "This permanently uninstalls the " + a.kind + " for \"" + chosen.name + "\" from " +
                             deviceWord(a) + ". This cannot be undone.");
        }
    }
    return {};
}

ui::Result showGames() {
    static ui::LibraryState onlineState;
    if (!catalog.loaded()) {
        if (!attempt("Games", [&] {
                ui::work("Games", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }, "Cancel");
            }))
            return ui::list("", {}, 0, ui::GamesTab,
                            "The online catalog could not be loaded.\nCheck the internet connection, then switch pages with L or R "
                            "to try again.");
    }
    std::vector<ui::Game> games;
    for (const auto &d : catalog.primary()) games.push_back({d.key, d.gameId, d.cleanTitle, d.genre, "", d.size, d.region});

    std::vector<std::string> modeNames;
    int mode = 0;
    for (auto &m : MODES) {
        if (defaultMode == m.key) mode = (int) modeNames.size();
        modeNames.push_back(m.label);
    }
    while (ui::running()) {
        onlineState.hideInstalled = library.hideInstalled; // the Settings toggle acts on this page
        std::set<std::string> scanned; // Wii titles the console scan found installed, even ones WiiBeam never installed
        {
            std::lock_guard guard(installedLock);
            scanned = scanInstalledIds;
        }
        std::set<std::string> owned; // a Wii game ID is the same in every region up to its fourth letter
        if (installedAnyRegion) {
            for (const auto &id : library.installed) owned.insert(id.substr(0, 3));
            for (const auto &id : scanned)
                if (id.size() == 6) owned.insert(id.substr(0, 3));
        }
        for (auto &g : games)
            g.installed = !g.id.empty() &&
                          (library.installed.count(g.id) || scanned.count(g.id) || owned.count(g.id.substr(0, 3)));
        onlineState.favorites = library.favorites;
        onlineState.hideDemos = account.hideNonRetail;
        const ui::Result r = ui::library(games, onlineState, ui::GamesTab, "No games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0) return r;
        std::vector<archive::Disc> variants = catalog.variants(games[r.index].key);
        if (variants.empty()) continue;
        int chosen = 0;
        // No longer shown on the game page (SD free pill was removed); checked right before Wii downloads instead.
        const uint64_t sdFreeNow = 0;
        while (ui::running()) {
            const archive::Disc &d = variants[chosen];
            ui::Game g{d.key, d.gameId, d.cleanTitle, d.genre, "", d.size, d.region};
            const std::string variantLabel = variants.size() > 1 ? d.variantLabel(chosen == 0) : "";
            const auto queued = [id = "wii:" + d.key] { return downloadState(id); };
            const ui::GamePageResult gp = ui::gamePage(g, modeNames, mode, library.favorites.count(d.gameId),
                                                       library.installed.count(d.gameId), sdFreeNow, "",
                                                       archive::synopsisFor(d.gameId), true, variantLabel, queued);
            if (gp.favoriteToggled) {
                if (library.favorites.count(d.gameId)) library.favorites.erase(d.gameId);
                else library.favorites.insert(d.gameId);
                trySaveSettings();
                continue;
            }
            if (gp.queueToggled) {
                QueueItem q{false, d.key, d.cleanTitle, MODES[mode].key, d.region, d.genre, "", "", d.gameId};
                q.disc = d;
                q.ready = true;
                if (gp.wasQueued) {
                    dropDownload(q.id(), q.name);
                } else if (uint64_t needed = 0; prepareWii(q, needed)) {
                    addDownload(q, needed);
                }
                continue;
            }
            if (gp.variantPickerRequested) {
                std::vector<ui::Choice> choices;
                for (size_t i = 0; i < variants.size(); i++) choices.push_back({variants[i].variantLabel(i == 0)});
                const int pick = ui::list("Version", choices, chosen).index;
                if (pick >= 0) chosen = pick;
                continue;
            }
            if (gp.modePickerRequested) {
                std::vector<ui::Choice> choices;
                for (auto &m : modeNames) choices.push_back({m});
                const int pick = ui::list("Controller mode", choices, mode).index;
                if (pick >= 0) {
                    defaultMode = MODES[mode = pick].key;
                    trySaveSettings();
                }
                continue;
            }
            break;
        }
    }
    return {};
}

void accountSettings() {
    if (account.signedIn()) {
        const int pick = ui::list("Archive.org", {{"Signed in as " + account.screenname}, {"Sign out"}}).index;
        if (pick == 1) {
            const bool hnr = account.hideNonRetail;
            account = archive::Account{};
            account.hideNonRetail = hnr;
            saveAccount();
            ui::message("Archive.org", "Signed out.");
        }
        return;
    }
    if (!ui::confirm("Archive.org sign-in",
                     "Most games download without an account. Sign in only if a collection needs it. Your email and password are "
                     "sent to Archive.org, and the session is saved on this SD card.",
                     "Sign in"))
        return;
    std::string email, password;
    if (!ui::keyboard("Email", "Your Archive.org email address.", email, 100, "Next", false, true)) return;
    if (!ui::keyboard("Password", "Your Archive.org password.", password, 100, "Sign in", true, true)) return;
    if (!attempt("Archive.org", [&] { ui::work("Archive.org", [&] { archive::login(account, email, password); }, ""); })) return;
    saveAccount();
    ui::message("Archive.org", "Signed in as " + account.screenname + ".");
}

// -- Download engine -----------------------------------------------------------
// One thread installs the queued games in order while the user keeps browsing. It never asks or shows anything: the
// Downloads page draws its state, and downloadsFrame() applies its results on the UI thread.

SDL_Thread *engineHandle = nullptr;

int engineLoop(void *) {
    background(20);
    while (true) {
        QueueItem item;
        {
            // Stopping is decided under the lock, so a game added right now either is seen here or starts a new engine.
            std::lock_guard guard(queueLock);
            auto next = std::find_if(downloadQueue.begin(), downloadQueue.end(),
                                     [](const QueueItem &q) { return q.isWiiU || q.ready; });
            if (engineStop || !ui::running() || next == downloadQueue.end()) {
                engineAlive = false;
                return 0;
            }
            if (defaultTarget) next->usb = defaultTarget == 1; // the setting may have changed since the game was added
            item = *next;
            activeId = item.id();
            ui::beginBackgroundItem(item.name);
        }
        bool stopped = false;
        std::string problem;
        try {
            if (item.isWiiU)
                downloadAndInstallWiiU({item.key, item.titleKey, item.name, item.region, item.genre, item.art, ""}, item.usb);
            else
                downloadAndInstall(item);
        } catch (const Stopped &) {
            stopped = true;
        } catch (const std::bad_alloc &) {
            problem = "The console is out of memory. Restart it and try again.";
        } catch (const std::exception &e) {
            problem = e.what();
            if (problem.empty()) problem = "The install failed.";
        }
        ui::endBackgroundItem();
        {
            std::lock_guard guard(queueLock);
            activeId.clear();
            if (!stopped || (!engineStop && ui::running())) { // closing the app keeps the game for next time
                std::erase_if(downloadQueue, [&](const QueueItem &q) { return q.id() == item.id(); });
                if (!stopped) endedDownloads.insert(endedDownloads.begin(), {item, problem});
                if (!stopped && problem.empty()) {
                    engineInstalled++;
                    if (item.isWiiU) pendingInstalled.push_back({true, item.key});
                }
            }
        }
        saveQueue();
    }
}

// Starts the engine if there is something to install. Games from an earlier session first need their catalog entry.
void startDownloadEngine(bool loadCatalog) {
    bool lookup = false;
    {
        std::lock_guard guard(queueLock);
        for (const auto &q : downloadQueue) lookup |= !q.isWiiU && !q.ready;
    }
    if (lookup && loadCatalog && !catalog.loaded())
        attempt("Downloads", [&] {
            ui::work("Downloads", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }, "Cancel");
        });
    std::lock_guard guard(queueLock);
    bool any = false;
    for (auto &q : downloadQueue) {
        if (!q.isWiiU && !q.ready && catalog.loaded())
            if (const archive::Disc *d = catalog.get(q.key)) q.disc = *d, q.ready = true;
        any |= q.isWiiU || q.ready;
    }
    if (engineAlive || engineStop || !any) return;
    if (engineHandle) SDL_WaitThread(engineHandle, nullptr); // it has already left its loop
    engineInstalled = 0;
    engineAlive = true;
    engineHandle = SDL_CreateThreadWithStackSize(engineLoop, "downloads", 512 * 1024, nullptr);
    if (!engineHandle) engineAlive = false;
}

void stopDownloadEngine() {
    {
        std::lock_guard guard(queueLock);
        engineStop = true;
        ui::cancelBackgroundItem();
    }
    if (engineHandle) SDL_WaitThread(engineHandle, nullptr);
    engineHandle = nullptr;
}

// Takes a game out of the list. One that is being installed is cancelled, after asking.
void dropDownload(const std::string &id, const std::string &name) {
    auto active = [&] {
        std::lock_guard guard(queueLock);
        return activeId == id;
    };
    if (active()) {
        if (ui::Reporter{true}.cancelled()) return; // already stopping
        if (!ui::confirm("Cancel this download?", "What was downloaded of " + name + " so far will be deleted.",
                         "Cancel download", "Keep going"))
            return;
    }
    std::string package; // kept from an install that could not go on
    {
        std::lock_guard guard(queueLock);
        if (activeId == id) {
            ui::cancelBackgroundItem();
            return ui::setQueueCount(downloadQueue.size() - 1); // it is gone as far as the user is concerned
        }
        auto drop = [&](const QueueItem &q) {
            if (q.id() != id) return false;
            package = q.isWiiU ? "nus_" + q.key : q.gameId;
            return true;
        };
        std::erase_if(downloadQueue, drop);
        std::erase_if(endedDownloads, [&](const EndedItem &e) { return drop(e.item); });
    }
    if (!package.empty()) writeLater(packageFolder(package), std::nullopt);
    saveQueue();
}

// Runs on the UI thread every frame: applies what the engine finished.
void downloadsFrame() {
    finishSpaceChecks();
    if (baseFetched.exchange(false)) {
        std::lock_guard guard(baseLock);
        adoptPrefetchedBase();
    }
    std::vector<std::pair<bool, std::string>> installed;
    int count = 0;
    {
        std::lock_guard guard(queueLock);
        installed.swap(pendingInstalled);
        if (!engineAlive) std::swap(count, engineInstalled);
    }
    for (const auto &[isWiiU, id] : installed) (isWiiU ? wiiuLibrary : library).installed.insert(id);
    if (!installed.empty()) {
        installedDirty = true;
        trySaveSettings();
    }
    if (count && shutdownWhenDone) finished(std::to_string(count) + (count == 1 ? " game was" : " games were") + " installed.", "");
}

ui::Result showQueue() {
    startDownloadEngine(true);
    auto provide = [] {
        std::vector<ui::DownloadRow> rows;
        auto add = [&](const QueueItem &q, ui::DownloadRow::State state, const std::string &error) {
            ui::DownloadRow r;
            r.state = state;
            r.id = q.id();
            r.name = q.name;
            r.isWiiU = q.isWiiU;
            r.cover = !q.isWiiU ? q.gameId : !q.art.empty() ? "wiiu-" + q.art : "idbe-" + q.key;
            r.detail = !error.empty() ? error : (q.isWiiU ? "Wii U" : "Wii") + (q.region.empty() ? "" : "  ·  " + q.region);
            rows.push_back(std::move(r));
        };
        std::lock_guard guard(queueLock);
        for (const auto &q : downloadQueue)
            if (q.id() == activeId && (!ui::Reporter{true}.cancelled() || ui::backgroundInstalling())) // cancelled: hidden at once
                add(q, ui::DownloadRow::Active, "");
        for (const auto &q : downloadQueue)
            if (q.id() != activeId) add(q, ui::DownloadRow::Waiting, "");
        for (const auto &e : endedDownloads)
            add(e.item, e.error.empty() ? ui::DownloadRow::Done : ui::DownloadRow::Failed, e.error);
        return rows;
    };
    auto act = [](const ui::DownloadsAction &a) {
        if (a.kind == ui::DownloadsAction::Cancel || a.kind == ui::DownloadsAction::Remove) {
            std::string name;
            {
                std::lock_guard guard(queueLock);
                for (const auto &q : downloadQueue)
                    if (q.id() == a.id) name = q.name;
                if (a.kind == ui::DownloadsAction::Cancel && activeId != a.id) return; // it finished just now
            }
            return dropDownload(a.id, name);
        }
        if (a.kind == ui::DownloadsAction::Retry) {
            QueueItem item;
            {
                std::lock_guard guard(queueLock);
                for (const auto &e : endedDownloads)
                    if (e.item.id() == a.id) item = e.item;
            }
            if (item.key.empty()) return;
            enqueueDownload(item);
            return startDownloadEngine(true);
        }
        {
            std::lock_guard guard(queueLock);
            for (size_t i = 1; i < downloadQueue.size(); i++)
                if (downloadQueue[i].id() == a.id && a.id != activeId && downloadQueue[i - 1].id() != activeId) {
                    std::swap(downloadQueue[i], downloadQueue[i - 1]);
                    break;
                }
        }
        saveQueue();
    };
    return ui::downloads(provide, act);
}

// "12.3 GB free of 29.7 GB", measured in the background.
[[maybe_unused]] std::string sdSpaceText() {
    uint64_t free = 0, total = 0;
    bool ok = false;
    ui::work("SD card", [&] { ok = console::sdSpace(free, total); }, "");
    if (!ok) return "Could not be measured.";
    return sizeText(free) + " free" + (total ? " of " + sizeText(total) : "") + ".";
}

void editWiiUFilters() {
    int at = 0;
    while (ui::running()) {
        auto row = [](bool on, const std::string &label, const std::string &detail) -> ui::Choice {
            return {label, detail, -1, on ? ui::Choice::Good : ui::Choice::Normal, on ? 1 : 0};
        };
        const int pick = ui::list("Wii U filters",
                                  {row(wiiuLibrary.hideDemos, "Hide demos & previews",
                                       "Demos, trials, betas, promos and event previews."),
                                   row(wiiuLibrary.hideApps, "Hide apps",
                                       "Streaming, media and utility apps."),
                                   row(wiiuLibrary.hideVC, "Hide Virtual Console",
                                       "NES, SNES, N64, GBA, TG-16, DS and Wii VC.")},
                                  at)
                             .index;
        if (pick < 0) break;
        at = pick;
        if (pick == 0) wiiuLibrary.hideDemos = !wiiuLibrary.hideDemos;
        else if (pick == 1) wiiuLibrary.hideApps = !wiiuLibrary.hideApps;
        else if (pick == 2) wiiuLibrary.hideVC = !wiiuLibrary.hideVC;
        trySaveSettings();
    }
}

void editDownloadsSettings() {
    int at = 0;
    while (ui::running()) {
        const char *target = defaultTarget == 1 ? "USB storage" : defaultTarget == 2 ? "Console memory" : "Ask each time";
        enum Act { Target, DlLoc };
        std::vector<ui::Choice> rows;
        std::vector<Act> acts;
        auto add = [&](Act a, const std::string &t, const std::string &d) {
            rows.push_back({t, d});
            acts.push_back(a);
        };
        add(Target, "Install target", std::string(target) + " — where finished games are installed.");
        add(DlLoc, "Download location",
            std::string(downloadLocationName(downloadLocation)) + " — temporary storage for downloads (SD recommended).");
        const ui::Result r = ui::list("Downloads & storage", rows, at);
        if (r.index < 0) break;
        at = r.focus;
        switch (acts[r.index]) {
        case Target: {
            const int start = defaultTarget == 1 ? 0 : defaultTarget == 2 ? 1 : 2;
            const int pick = ui::list("Install target",
                                      {{"USB storage", "Recommended if you use an external drive."},
                                       {"Console memory", "Install to internal NAND storage."},
                                       {"Ask each time", "Choose where to install every game."}},
                                      start)
                                 .index;
            if (pick == 0) defaultTarget = 1;
            else if (pick == 1) defaultTarget = 2;
            else if (pick == 2) defaultTarget = 0;
            if (pick >= 0) trySaveSettings();
            break;
        }
        case DlLoc: {
            const int pick = ui::list("Download location",
                                      {{"SD card (Recommended)", "Safest place for temporary download files."},
                                       {"USB storage", "Use only if SD card is full."},
                                       {"Console memory (NAND)", "Warning: filling NAND can prevent apps/saves from working."}},
                                      downloadLocation)
                                 .index;
            if (pick >= 0) {
                if (pick == 2 &&
                    !ui::confirm("Use Console memory?",
                                 "Downloading to internal NAND is not recommended. Filling it can stop the Wii U from saving data.",
                                 "Use NAND"))
                    break;
                downloadLocation = pick;
                trySaveSettings();
            }
            break;
        }
        }
    }
}

void runFirstRunWarmup(bool force = false);

void editWiiFilters() {
    int at = 0;
    while (ui::running()) {
        auto row = [](bool on, const std::string &label, const std::string &detail) -> ui::Choice {
            return {label, detail, -1, on ? ui::Choice::Good : ui::Choice::Normal, on ? 1 : 0};
        };
        const int pick = ui::list("Wii filters",
                                  {row(account.hideNonRetail, "Hide demos & prototypes",
                                       "Demos, kiosks, samples and prototypes.")},
                                  at)
                             .index;
        if (pick < 0) break;
        at = pick;
        if (pick == 0) {
            account.hideNonRetail = !account.hideNonRetail;
            saveAccount();
            if (catalog.loaded())
                attempt("Games", [&] { ui::work("Games", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }); });
        }
    }
}

void editLibrarySettings() {
    int at = 0;
    while (ui::running()) {
        std::string wiiSummary;
        if (account.hideNonRetail) wiiSummary += "demos";
        std::string wiiuSummary;
        if (wiiuLibrary.hideDemos) wiiuSummary += "demos";
        if (wiiuLibrary.hideApps) wiiuSummary += (wiiuSummary.empty() ? "" : ", ") + std::string("apps");
        if (wiiuLibrary.hideVC) wiiuSummary += (wiiuSummary.empty() ? "" : ", ") + std::string("VC");
        auto tick = [](bool on, const std::string &label, const std::string &detail) -> ui::Choice {
            return {label, detail, -1, on ? ui::Choice::Good : ui::Choice::Normal, on ? 1 : 0};
        };
        enum Action { HideInstalled, CountAllRegions, WiiFilters, WiiUFilters };
        std::vector<ui::Choice> choices;
        std::vector<Action> actions;
        choices.push_back(tick(library.hideInstalled, "Hide installed games", "Applies to Wii and Wii U browse tabs."));
        actions.push_back(HideInstalled);
        if (library.hideInstalled) {
            ui::Choice sub = tick(installedAnyRegion, "Count all regions as installed",
                                  "Hiding an installed game also hides its other regions.");
            sub.indent = true;
            choices.push_back(std::move(sub));
            actions.push_back(CountAllRegions);
        }
        choices.push_back({"Wii filters", wiiSummary.empty() ? "Showing all categories" : "Hiding: " + wiiSummary});
        actions.push_back(WiiFilters);
        choices.push_back({"Wii U filters",
                           wiiuSummary.empty() ? "Showing all categories" : "Hiding: " + wiiuSummary});
        actions.push_back(WiiUFilters);

        const int pick = ui::list("Library & filters", choices, at).index;
        if (pick < 0) break;
        at = pick;
        switch (actions[pick]) {
        case HideInstalled:
            library.hideInstalled = !library.hideInstalled;
            trySaveSettings();
            break;
        case CountAllRegions:
            installedAnyRegion = !installedAnyRegion;
            trySaveSettings();
            break;
        case WiiFilters:
            editWiiFilters();
            break;
        case WiiUFilters:
            editWiiUFilters();
            break;
        }
    }
}

ui::Result showSettings() {
    int at = 0;
    while (ui::running()) {
        const char *target = defaultTarget == 1 ? "USB storage" : defaultTarget == 2 ? "Console memory" : "Ask each time";
        const std::string dlDetail = std::string("Install: ") + target + "  ·  Temp: " + downloadLocationName(downloadLocation);
        std::string filterDetail;
        if (library.hideInstalled) filterDetail += "installed";
        if (account.hideNonRetail) filterDetail += (filterDetail.empty() ? "" : ", ") + std::string("Wii demos");
        if (wiiuLibrary.hideDemos) filterDetail += (filterDetail.empty() ? "" : ", ") + std::string("Wii U demos");
        if (wiiuLibrary.hideApps) filterDetail += (filterDetail.empty() ? "" : ", ") + std::string("apps");
        if (wiiuLibrary.hideVC) filterDetail += (filterDetail.empty() ? "" : ", ") + std::string("VC");

        const ui::Result r = ui::list(
            "",
            {{"Downloads & storage", dlDetail},
             {"Library & filters", filterDetail.empty() ? "Showing everything" : "Hiding: " + filterDetail},
             {"Archive.org account", account.signedIn() ? "Signed in as " + account.screenname : "Not signed in"},
             {"Version", APP_VERSION}},
            at, ui::SettingsTab);
        at = r.focus;
        if (r.tab != ui::NoTab) return r;
        switch (r.index) {
        case 0: editDownloadsSettings(); break;
        case 1: editLibrarySettings(); break;
        case 2:
            if (downloadsIdle()) accountSettings();
            break;
        case 3: break;
        }
    }
    return {};
}

std::atomic<bool> warmupStop{false};
std::atomic<bool> warmupRunning{false};
bool downloadsActive() {
    std::lock_guard guard(queueLock);
    return engineAlive;
}

std::thread warmupThread;

void stopWarmup() {
    warmupStop = true;
    if (warmupThread.joinable()) warmupThread.join();
    warmupRunning = false;
    ui::setArtworkProgress(0, 0);
}

void runFirstRunWarmup(bool force) {
    const std::string warmedPath = HOME + "/.warmed";
    struct stat st {};
    if (!force && stat(warmedPath.c_str(), &st) == 0) return;
    if (warmupRunning.exchange(true)) return;
    if (warmupThread.joinable()) warmupThread.join();
    warmupStop = false;

    // Run entirely in the background so the user can browse immediately while the slim top bar tracks progress.
    warmupThread = std::thread([warmedPath] {
        background(24);
        try {
            const auto &wiiu = loadWiiUCatalog();
            for (const auto &e : wiiu)
                if (!e.art.empty()) registerWiiUCoverFallback(e.art, e.titleId);

            if (!warmupStop && ui::running() && !catalog.loaded()) {
                try {
                    catalog.load(account.hideNonRetail, [] { return !warmupStop && ui::running(); });
                } catch (...) {
                }
            }

            std::unordered_set<std::string> seen;
            std::vector<std::string> todo;
            for (const auto &e : wiiu) {
                const std::string key = !e.art.empty() ? "wiiu-" + e.art : "idbe-" + e.titleId;
                if (seen.insert(key).second) todo.push_back(key);
            }
            if (catalog.loaded()) {
                for (const auto &d : catalog.primary()) {
                    if (!d.gameId.empty() && seen.insert(d.gameId).second) todo.push_back(d.gameId);
                }
            }

            std::vector<std::string> missing;
            missing.reserve(todo.size());
            {
                std::lock_guard guard(coverCacheLock);
                ensureCoverIndexLocked();
                for (const auto &id : todo) {
                    const bool isIdbe = id.rfind("idbe-", 0) == 0;
                    const bool isWiiU = id.rfind("wiiu-", 0) == 0;
                    const std::string f1 = id + (isIdbe ? ".tga" : ".png");
                    const std::string f2 = id + ".tga";
                    const bool have = coverIndex.count(coverShard(f1) + "/" + f1) || coverIndex.count(f1) ||
                                      (isWiiU && (coverIndex.count(coverShard(f2) + "/" + f2) || coverIndex.count(f2)));
                    if (!have) missing.push_back(id);
                }
            }

            // Interleave GameTDB and Nintendo IDBE requests so both CDNs stay busy in parallel.
            std::vector<std::string> idbeList, tdbList;
            for (auto &m : missing) {
                if (m.rfind("idbe-", 0) == 0) idbeList.push_back(std::move(m));
                else tdbList.push_back(std::move(m));
            }
            missing.clear();
            for (size_t i = 0; i < idbeList.size() || i < tdbList.size(); i++) {
                if (i < tdbList.size()) missing.push_back(std::move(tdbList[i]));
                if (i < idbeList.size()) missing.push_back(std::move(idbeList[i]));
            }

            const int total = (int) todo.size();
            std::atomic<size_t> nextIdx{0};
            std::atomic<int> doneCount{total - (int) missing.size()};
            ui::setArtworkProgress(doneCount.load(), total);

            // Give the visible screen's own cover threads a short head start on launch.
            for (int t = 0; t < 15 && !warmupStop && ui::running(); t++)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));

            if (!missing.empty() && !warmupStop && ui::running()) {
                // 4 background workers keep the bulk download steady without starving visible covers.
                constexpr int WORKERS = 4;
                std::vector<std::thread> workers;
                workers.reserve(WORKERS);
                for (int w = 0; w < WORKERS; w++) {
                    workers.emplace_back([&] {
                        background(24);
                        while (!warmupStop && ui::running()) {
                            // Yield cleanly while a game download or install is running.
                            while ((ui::workActive() || downloadsActive()) && !warmupStop && ui::running()) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                            }
                            if (warmupStop || !ui::running()) break;
                            const size_t i = nextIdx.fetch_add(1);
                            if (i >= missing.size()) break;
                            try {
                                cachedCover(missing[i]);
                            } catch (...) {
                            }
                            const int cur = doneCount.fetch_add(1) + 1;
                            if ((cur & 3) == 0 || cur == total) ui::setArtworkProgress(cur, total);
                        }
                    });
                }
                for (auto &t : workers) t.join();
            }
            if (!warmupStop && ui::running()) writeText(warmedPath, "1");
        } catch (...) {
        }
        ui::setArtworkProgress(0, 0);
        warmupRunning = false;
    });
}

void runFirstRunWizard() {
    ui::message("Welcome to WiiBeam",
                "Browse, download, and install Wii and Wii U games straight onto your console.\n\n"
                "Let's pick your default install location.",
                "Get started");
    if (!ui::running()) return;

    const int targetPick = ui::list("Default install location",
                                    {{"USB storage", "Recommended if you use an external drive."},
                                     {"Console memory", "Install to internal NAND storage."},
                                     {"Ask each time", "Choose where to install every game."}},
                                    0)
                               .index;
    if (targetPick == 0) defaultTarget = 1;
    else if (targetPick == 1) defaultTarget = 2;
    else if (targetPick == 2) defaultTarget = 0;

    firstRunDone = true;
    trySaveSettings();
}
} // namespace

int main() {
    try {
        ui::init();
    } catch (const std::exception &e) {
        fprintf(stderr, "%s\n", e.what());
        ui::shutdown();
        return 1;
    }
#ifdef __WIIU__
    AXInit();
    AXQuit(); // silence the Wii U Menu's lingering boot music immediately
    IMDisableAPD(); // converting must not be cut off by automatic power-down
    IMDisableDim(); // keep the console from auto-dimming/blanking the GamePad during downloads
#endif
    net::init();
    console::init();
    for (auto &folder : {HOME, COVERS, DOWNLOADS}) mkdir(folder.c_str(), 0777);
    loadSettings();
    loadAccount();
    loadQueue();
    checkLastQuit();
    ui::setCoverSource(cachedCover);
    ui::setScreenshotSource(cachedScreenshots);
    ui::setShutdownToggle(&shutdownWhenDone, trySaveSettings);
    {
        // Trim stale covers at most once a day so startup stays fast as the cache grows.
        const std::string stampPath = HOME + "/.trimmed";
        struct stat st {};
        const time_t nowT = time(nullptr);
        if (stat(stampPath.c_str(), &st) != 0 || nowT - st.st_mtime > 24 * 3600) {
            trimCovers();
            writeText(stampPath, std::to_string((long long) nowT));
        }
    }
    if (ui::running() && !firstRunDone && baseFolder.empty()) {
        runFirstRunWizard();
    }
    if (ui::running()) {
        // Minimalist launch screen: preloads catalogs, installed games, and the first page of box art
        // behind a smooth fluid bar (no noisy "1/36" text). Remaining covers load quietly afterwards.
        ui::launchScreen("Preparing library", [&] {
            ui::report("", 4, 100);
            if (baseFolder.empty()) autoPickBase(true); // a lone official Wii VC title is used without asking
            // No usable base yet? Fetch an official one from Nintendo in the background so the first Wii install is
            // instant and never has to stop to ask. It's small and runs at low priority behind artwork.
            if (!haveUsableBase()) startBasePrefetch();
            ui::report("", 12, 100);
            const auto &wiiu = loadWiiUCatalog();
            for (const auto &e : wiiu)
                if (!e.art.empty()) registerWiiUCoverFallback(e.art, e.titleId);

            ui::report("", 24, 100);
            try {
                catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); });
            } catch (...) {
            }

            ui::report("", 40, 100);
            startInstalledScan();
            if (installedThread.joinable()) installedThread.join();

            std::vector<std::string> top;
            for (const auto &e : wiiu) {
                if (top.size() >= 18) break;
                if (wiiuLibrary.hideDemos && isWiiUDemo(e.titleId, e.name, e.genre)) continue;
                if (wiiuLibrary.hideApps && isWiiUApp(e.name, e.genre)) continue;
                top.push_back(!e.art.empty() ? "wiiu-" + e.art : "idbe-" + e.titleId);
            }
            size_t wiiCount = 0;
            if (catalog.loaded()) {
                for (const auto &d : catalog.primary()) {
                    if (wiiCount >= 18) break;
                    if (!d.gameId.empty()) {
                        top.push_back(d.gameId);
                        wiiCount++;
                    }
                }
            }
            for (size_t i = 0; i < top.size() && !ui::cancelled(); i++) {
                ui::report("", 45 + (uint64_t) ((i + 1) * 55 / std::max<size_t>(1, top.size())), 100);
                try {
                    if (std::string data = readLocalCover(top[i]); !data.empty())
                        ui::preloadCover(top[i], data);
                } catch (...) {
                }
            }
            ui::report("", 100, 100);
        });
    }
    if (ui::running()) runFirstRunWarmup();
    ui::setFrameHook(downloadsFrame);
    for (int tab = ui::GamesTab; ui::running();) {
        startDownloadEngine(); // continues what an earlier session left unfinished
        const ui::Result r = tab == ui::GamesTab       ? showGames()
                             : tab == ui::WiiUTab      ? showWiiU()
                             : tab == ui::InstalledTab ? showInstalled()
                             : tab == ui::QueueTab     ? showQueue()
                                                       : showSettings();
        if (r.tab != ui::NoTab) tab = r.tab;
    }

    shutdownApp(false);
    return 0;
}
