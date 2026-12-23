#include "archive.h"
#include "artwork.h"
#include "console.h"
#include "convert.h"
#include "disc.h"
#include "net.h"
#include "nus.h"
#include "ui.h"
#include <SDL.h>
#undef main
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <cstring>
#include <map>
#include <set>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __WIIU__
#include <coreinit/energysaver.h>
#include <coreinit/launch.h>
#endif

namespace {
const std::string APP_VERSION = "0.7.3";
const std::string SD = "fs:/vol/external01/", FOLDER = "wiibeam", HOME = SD + FOLDER;
const std::string COVERS = HOME + "/covers", PACKAGES = FOLDER + "/install", OWN_BASE = HOME + "/base";
const std::string DOWNLOADS = HOME + "/downloads";
const std::string CATALOG_CACHE = HOME + "/archive_catalog.txt";
const std::string NUS_LIST = HOME + "/nus.txt";          // the user's own Wii U titles (and title keys)
const std::string NUS_CATALOG = HOME + "/catalog.txt";   // an optional larger browse catalog the user drops in
const std::string NUS_BUNDLED = "/vol/content/wiiu-catalog.txt"; // the catalog shipped inside the app

std::string baseFolder, baseName;
bool shutdownWhenDone = false;
bool keepDownloads = false; // keep disc images in wiibeam/downloads after installing
int defaultTarget = 0; // 0 = ask, 1 = USB, 2 = console memory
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

void saveSettings() {
    const std::string text = "base=" + baseFolder + "\nbase_name=" + baseName + "\nshutdown=" + (shutdownWhenDone ? "1" : "0") +
                             "\ntarget=" + std::to_string(defaultTarget) + "\nmode=" + defaultMode +
                             "\nhide_installed=" + (library.hideInstalled ? "1" : "0") + "\nregion=" + library.region +
                             "\ngenre=" + library.genre + "\nfavorites=" + joined(library.favorites) +
                             "\ninstalled=" + joined(library.installed) + "\nkeep_downloads=" + (keepDownloads ? "1" : "0") +
                             "\nwiiu_favorites=" + joined(wiiuLibrary.favorites) + "\nwiiu_installed=" + joined(wiiuLibrary.installed) +
                             "\nwiiu_hide_demos=" + (wiiuLibrary.hideDemos ? "1" : "0") + "\n";
    if (!writeText(HOME + "/wiiu.txt", text)) throw Error("Settings could not be saved to the SD card.");
}

void trySaveSettings() {
    try {
        saveSettings();
    } catch (const Error &) {
        // Worth trying again at the next change, not worth interrupting for.
    }
}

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
        else if (k == "mode") defaultMode = v;
        else if (k == "hide_installed") library.hideInstalled = v == "1";
        else if (k == "region") library.region = v;
        else if (k == "genre") library.genre = v;
        else if (k == "favorites") library.favorites = set();
        else if (k == "installed") library.installed = set();
        else if (k == "keep_downloads") keepDownloads = v == "1";
        else if (k == "wiiu_favorites") wiiuLibrary.favorites = set();
        else if (k == "wiiu_installed") wiiuLibrary.installed = set();
        else if (k == "wiiu_hide_demos") wiiuLibrary.hideDemos = v == "1";
    }
}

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
template <typename F> bool attempt(const std::string &title, F &&action) {
    std::string problem;
    try {
        action();
        return true;
    } catch (const Stopped &) {
    } catch (const std::bad_alloc &) {
        problem = "The console is out of memory. Restart it and try again.";
    } catch (const std::exception &e) {
        problem = e.what();
    }
    ui::allowHome(true);
    if (!problem.empty()) ui::message(title, problem);
    return false;
}

bool online() { return ui::running(); }

std::string cachedCover(const std::string &id) {
    if (id.empty()) return "";
    const std::string path = COVERS + "/" + id + ".png";
    std::string png = readText(path);
    if (png.empty()) {
        png = id.rfind("wiiu-", 0) == 0 ? artwork::fetchCoverWiiU(id.substr(5), online) : artwork::fetchCover(id, online);
        if (!png.empty()) writeText(path, png);
    }
    return png;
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

uint64_t cacheSize() {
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

void clearCache() {
    console::removeFolder(COVERS);
    mkdir(COVERS.c_str(), 0777);
    unlink(CATALOG_CACHE.c_str());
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

// Finished packages that still have to be installed. Unfinished ones are left over from a power cut and removed.
std::vector<Package> packages() {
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
    const bool attached = console::usbAttached();
    usb = attached && defaultTarget != 2;
    if (defaultTarget == 2 || (defaultTarget == 1 && attached)) return true;
    if (!attached)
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
    static inline int depth = 0;
    HomeBlock() {
        if (!depth++) ui::allowHome(false);
    }
    ~HomeBlock() {
        if (!--depth) ui::allowHome(true);
    }
    HomeBlock(const HomeBlock &) = delete;
};

void installPackage(const Package &p, bool usb) {
    HomeBlock home;
    ui::work("Installing", [&] {
        ui::reportProgress({p.name, "Writing...", "", usb ? "USB" : "Console", "—"}, 0, 0, 4);
        console::install(PACKAGES + "/" + p.id, usb, p.name);
        removePackage(p.id);
    }, "", p.id);
    library.installed.insert(p.id);
    trySaveSettings();
}

void shutdownApp(bool powerOff) {
    // Quitting. The system waits for the screen to be handed back (ProcUIShutdown, done by SDL_Quit inside
    // ui::shutdown), and the Wii U Menu cannot return until this process ends. So the screen goes first, and no
    // step may wait without a time limit. Each step is logged so a stuck quit shows where on the next launch.
    exitLog("start", true);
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
void convertAndInstall(const ui::Game &game, const std::string &mode, bool usb) {
    artwork::Pictures pictures;
    ui::work("Preparing", [&] {
        ui::reportProgress({game.title, usb ? "USB" : "Console", "Artwork & banner", "Fetching...", "—"}, 0, 0, 2);
        try {
            pictures = artwork::fetch(game.id, [] { return !ui::cancelled(); });
            if (pictures.icon.empty() || pictures.tv.empty()) pictures.cover = cachedCover(game.id);
        } catch (const Error &) {
            pictures.cover = readText(COVERS + "/" + game.id + ".png"); // offline
        }
    }, "Stop", game.id);

    Conversion c;
    c.disc = game.key;
    c.title = game.title;
    c.mode = mode;
    c.base = baseFolder;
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
        ui::reportProgress({game.title, "Wii U package", sizeText(done) + " / " + sizeText(total),
                            speed ? speedText(speed) : "—", speed ? timeText((total - done) / speed) : "Measuring..."},
                           done, total, 3);
        return !ui::cancelled();
    };
    mkdir((SD + PACKAGES).c_str(), 0777);
    removePackage(game.id);
    if (mkdir(c.output.c_str(), 0777) != 0) throw Error("The SD card is full or cannot be written.");
    try {
        ui::work("Converting", [&] {
            ui::reportProgress({game.title, "Wii U package", "Reading disc...", "—", "Measuring..."}, 0, 0, 3);
            convert(c);
        }, "Stop", game.id);
        if (!writeText(packageNote(game.id), game.title + "\n" + std::to_string(size) + "\n"))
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

std::vector<console::Title> wiiTitles() {
    std::vector<console::Title> found;
    if (!attempt("Base title", [&] { ui::work("Base title", [&] { found = console::wiiTitles(); }); })) found.clear();
    if (exists(OWN_BASE + "/code/fw.img") && exists(OWN_BASE + "/code/htk.bin"))
        found.push_back({OWN_BASE, "Title in wiibeam/base", "SD"});
    return found;
}

// Picks the base title silently when the console has exactly one official (non-injected) Wii VC title.
bool autoPickBase() {
    const std::vector<console::Title> found = wiiTitles();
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
bool downloadBase() {
    std::string tid, key;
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
    const nus::Entry entry{tid, key, tid, "", ""};
    const bool ok = attempt("Base title", [&] {
        HomeBlock home;
        const console::Keys keys = console::keys();
        console::removeFolder(OWN_BASE);
        mkdir(HOME.c_str(), 0777);
        if (mkdir(OWN_BASE.c_str(), 0777) != 0) throw Error("The SD card could not be written.");
        try {
            ui::work("Downloading base title", [&] {
                nus::fetchBase(
                    entry, OWN_BASE, keys.wiiu,
                    [&](const std::string &stage, uint64_t done, uint64_t total) {
                        const std::string amount = total ? sizeText(done) + " / " + sizeText(total) : stage;
                        ui::reportProgress({"Base title", "Nintendo CDN", amount, "—", "—"}, done, total, 0);
                    },
                    [] { return !ui::cancelled(); });
            }, "Stop");
        } catch (...) {
            console::removeFolder(OWN_BASE);
            throw;
        }
    });
    if (!ok) return false;
    baseFolder = OWN_BASE;
    baseName = "Downloaded (" + tid + ")";
    trySaveSettings();
    return true;
}

bool chooseBase() {
    const std::vector<console::Title> found = wiiTitles();
    std::vector<ui::Choice> names;
    for (auto &t : found) {
        const std::string where = t.device == "USB" ? "USB storage" : t.device == "SD" ? "SD card" : "console memory";
        const std::string detail = t.injected ? "Injected title (not recommended) · " + where : "Official Wii VC · " + where;
        names.push_back({t.name, detail, -1, t.injected ? ui::Choice::Bad : ui::Choice::Good});
    }
    names.push_back({"Download a base from Nintendo (NUS)",
                     "Enter a Wii Virtual Console title you own. No installed game needed.", -1, ui::Choice::Good});
    const int at = ui::list(found.empty() ? "No installed Wii title found" : "Pick a base Wii title", names).index;
    if (at < 0) return false;
    if ((size_t) at >= found.size()) return downloadBase();
    setBase(found[at]);
    return true;
}

// Free space on the SD card, measured in the background (it can take a moment). UINT64_MAX if it is unknown.
uint64_t sdFree() {
    uint64_t free = UINT64_MAX, total = 0;
    ui::work("SD card", [&] {
        if (!console::sdSpace(free, total)) free = UINT64_MAX;
    }, "");
    return free;
}

void downloadAndInstall(const archive::Disc &d, const std::string &mode) {
    // Every question comes before the download, so backing out never throws a finished download away.
    if (baseFolder.empty() || !exists(baseFolder + "/code/fw.img")) {
        if (!ui::confirm("Base title needed",
                         "Before downloading, choose a base Wii title from your console to build converted games around.",
                         "Choose base title"))
            return;
        if (!chooseBase()) return;
    } else if (baseFolder.find("/00050002/") != std::string::npos) {
        const int pick = ui::list("Injected base title",
                                  {{"Choose an official Wii VC title", "Recommended. Avoids Wii U Menu software errors."},
                                   {"Continue with " + baseName, "Already injected (00050002). May fail to launch."}}).index;
        if (pick < 0) return;
        if (pick == 0 && !chooseBase()) return;
    }
    if (!canInstall()) return;
    bool usb = false;
    if (!chooseTarget(d.cleanTitle, usb)) return;

    std::string image = archive::keptImage(d, DOWNLOADS); // kept from an earlier install
    if (image.empty()) {
        if (d.size > 0xFFFFFFFFull)
            throw Error("This game downloads as a single " + sizeText(d.size) + " file. The Wii U only reads FAT32 SD cards, "
                        "and FAT32 cannot hold a file over 4 GB, so this game cannot be downloaded.");
        // The download and the disc image it holds are on the card together for a while. Every Wii disc image is
        // 4.7 GB, or 8.5 GB on two layers. Converting is checked again with the exact size.
        const uint64_t imageSize = d.size > 4699979776ull ? 8511160320ull : 4699979776ull;
        const uint64_t needed = d.size + imageSize + 64 * 1024 * 1024, free = sdFree();
        if (free != UINT64_MAX && free < needed)
            throw Error("Installing this game needs about " + sizeText(needed) + " free on the SD card for the download and the disc "
                        "image inside it, but only " + sizeText(free) + " is free.");
    }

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
                        d, account, DOWNLOADS,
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
                            ui::reportProgress({d.cleanTitle, thirdCol, amount, speed ? speedText(speed) : "—", eta}, done,
                                               total, step);
                        },
                        [] { return !ui::cancelled(); });
                }, "Stop", d.gameId);
            } catch (...) {
                if (!keepDownloads) archive::removePartialDownload(d, DOWNLOADS); // kept, it resumes next time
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
            convertAndInstall({image, id, d.cleanTitle, d.genre, fileExtension(image), 0, d.region}, mode, usb);
        } catch (...) {
            if (!keepDownloads) removeDisc(image);
            throw;
        }
        if (!keepDownloads) removeDisc(image);
    }
    finished(d.cleanTitle + " is ready on the Wii U Menu.\n\n" +
                 (keepDownloads ? "Its disc image is kept in wiibeam/downloads (Settings > Downloaded games)."
                                : "The download and temporary files were removed from your SD card."),
             id);
}

// Merges the browse catalog (the one shipped in the app and an optional larger wiibeam/catalog.txt the user adds)
// with the user's own wiibeam/nus.txt, deduped by Title ID. The catalog carries names/regions/art but no keys; the
// user's list supplies keys for titles they own and overrides the display fields. nus.txt stays the writable store.
std::vector<nus::Entry> loadWiiUCatalog() {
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
    return out;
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
}

void downloadAndInstallWiiU(nus::Entry entry) {
    if (!canInstall()) return;
    bool usb = false;
    if (!chooseTarget(entry.name, usb)) return;
    const std::string pkgId = "nus_" + entry.titleId;
    const std::string outDir = packageFolder(pkgId);
    mkdir((SD + PACKAGES).c_str(), 0777);
    console::removeFolder(outDir);
    if (mkdir(outDir.c_str(), 0777) != 0) throw Error("The SD card could not be written.");
    const console::Keys keys = console::keys();
    try {
        HomeBlock home;
        ui::work("Downloading Wii U title", [&] {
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
                    } else if (now - since >= 1500) {
                        const uint64_t latest = (done - before) * 1000 / (now - since);
                        speed = speed ? (speed * 2 + latest) / 3 : latest;
                        since = now;
                        before = done;
                    }
                    const std::string amount = total ? sizeText(done) + " / " + sizeText(total) : stage;
                    const std::string eta =
                        (speed && total > done) ? timeText((total - done) / speed) : (total ? "Measuring..." : "—");
                    ui::reportProgress({entry.name, "Nintendo CDN", amount, speed ? speedText(speed) : "—", eta}, done,
                                       total, 0);
                },
                [] { return !ui::cancelled(); });
        }, "Stop");

        ui::work("Installing", [&] {
            ui::reportProgress({entry.name, "Writing...", "", usb ? "USB" : "Console", "—"}, 0, 0, 4);
            console::install(PACKAGES + "/" + pkgId, usb, entry.name);
        }, "");
    } catch (...) {
        console::removeFolder(outDir);
        throw;
    }
    console::removeFolder(outDir);
    ui::message("Installed", entry.name + " is ready on the Wii U Menu.");
}

// A demo, trial or event preview: by title type (00050002) or a whole-word marker in the name, so real games like
// "Demon's Crest" and "Muramasa: The Demon Blade" are never mistaken for demos.
static bool isWiiUDemo(const std::string &titleId, const std::string &name) {
    if (titleId.rfind("00050002", 0) == 0) return true;
    std::string s = name;
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    auto word = [&](const std::string &w) {
        for (size_t p = s.find(w); p != std::string::npos; p = s.find(w, p + 1))
            if ((p == 0 || !alnum(s[p - 1])) && (p + w.size() >= s.size() || !alnum(s[p + w.size()]))) return true;
        return false;
    };
    return word("demo") || s.find("event preview") != std::string::npos || word("trial version") || word("kiosk");
}

ui::Result showWiiU() {
    ui::LibraryState &wiiuState = wiiuLibrary;
    auto entries = loadWiiUCatalog();
    while (ui::running()) {
        if (entries.empty()) {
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
                entries = loadWiiUCatalog();
            }
            continue;
        }
        std::vector<ui::Game> games;
        for (const auto &e : entries) {
            ui::Game g{e.titleId, e.titleId, e.name, e.genre, "NUS", 0, e.region};
            if (!e.art.empty()) g.cover = "wiiu-" + e.art;
            g.demo = isWiiUDemo(e.titleId, e.name);
            games.push_back(g);
        }
        wiiuState.hideInstalled = library.hideInstalled;
        const ui::Result r = ui::library(games, wiiuState, ui::WiiUTab, "No Wii U games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0) return r;
        if ((size_t) r.index >= entries.size()) continue;
        const nus::Entry selected = entries[r.index];
        uint64_t sdFreeNow = sdFree();
        static std::map<std::string, uint64_t> sizeCache;
        uint64_t sizeNow = 0;
        if (auto it = sizeCache.find(selected.titleId); it != sizeCache.end()) {
            sizeNow = it->second;
        } else {
            // Not cancellable: a quick metadata read finishes without a visible screen, and B must not drop the size.
            ui::work("Reading game size", [&] { sizeNow = nus::fetchSize(selected.titleId, [] { return !ui::cancelled(); }); }, "");
            sizeCache[selected.titleId] = sizeNow;
        }
        while (ui::running()) {
            ui::Game g{selected.titleId, selected.titleId, selected.name, selected.genre, "NUS", sizeNow, selected.region};
            if (!selected.art.empty()) g.cover = "wiiu-" + selected.art;
            const std::string detail = !selected.desc.empty() ? selected.desc
                                       : selected.titleKey.empty()
                                           ? "Downloads directly from Nintendo's CDN. No title key needed."
                                           : "Downloads directly from Nintendo's CDN using your saved title key.";
            const ui::GamePageResult gp = ui::gamePage(g, {}, 0, wiiuState.favorites.count(selected.titleId),
                                                       wiiuState.installed.count(selected.titleId), sdFreeNow, "", detail,
                                                       true, "");
            if (gp.favoriteToggled) {
                if (wiiuState.favorites.count(selected.titleId)) wiiuState.favorites.erase(selected.titleId);
                else wiiuState.favorites.insert(selected.titleId);
                trySaveSettings();
                continue;
            }
            if (gp.mode >= 0) {
                if (attempt(selected.name, [&] { downloadAndInstallWiiU(selected); })) {
                    wiiuState.installed.insert(selected.titleId);
                    trySaveSettings();
                }
                sdFreeNow = sdFree();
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

static bool isWiiTitle(const console::Title &t) { return t.kind == "Wii VC" || t.kind == "Wii Inject"; }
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

ui::Result showInstalled() {
    static ui::LibraryState installedState;
    std::vector<InstalledGroup> groups;
    auto load = [&] {
        std::vector<console::Title> titles;
        attempt("Installed", [&] { ui::work("Installed", [&] { titles = console::installedTitles(); }, ""); });
        groups = groupInstalled(titles);
    };
    load();

    // Title ID -> GameTDB art code, so installed Wii U games show their box art like the browse tab does.
    std::map<std::string, std::string> artById;
    for (const auto &e : loadWiiUCatalog())
        if (!e.art.empty()) artById[e.titleId] = e.art;
    auto coverFor = [&](const console::Title &t) -> std::string {
        if (isWiiTitle(t)) {
            std::string id = archive::coverIdFor(t.name);
            return id.empty() ? "" : id;
        }
        char tid[20];
        snprintf(tid, sizeof tid, "%016llX", (unsigned long long) t.titleId);
        auto it = artById.find(tid);
        return it != artById.end() ? "wiiu-" + it->second : "";
    };

    while (ui::running()) {
        std::vector<ui::Game> games;
        for (const auto &g : groups) {
            ui::Game game;
            char tid[20];
            snprintf(tid, sizeof tid, "%016llX", (unsigned long long) g.base.titleId);
            game.key = tid;
            game.title = g.base.name;
            game.genre = isWiiTitle(g.base) ? "Wii" : "Wii U"; // the Filter menu groups the list by console
            game.cover = coverFor(g.base);
            games.push_back(game);
        }
        const ui::Result r = ui::library(games, installedState, ui::InstalledTab, "No Wii or Wii U games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0 || (size_t) r.index >= groups.size()) return r;

        const InstalledGroup grp = groups[r.index];
        const console::Title chosen = grp.base;
        const bool canBase = isWiiTitle(chosen);
        const int baseActions = canBase ? 2 : 1;
        auto deviceWord = [](const console::Title &t) { return t.device == "USB" ? "USB storage" : "console memory"; };

        std::string subtitle = chosen.kind;
        for (const auto &a : grp.addOns) subtitle += " · " + a.kind;
        std::vector<ui::Choice> actions;
        actions.push_back({"Delete game", "Permanently removes this title from " + chosen.device + ".", -1, ui::Choice::Bad});
        if (canBase)
            actions.push_back({"Use as base title", chosen.injected ? "Injected (not recommended)." : "Official Wii VC base."});
        for (const auto &a : grp.addOns)
            actions.push_back({"Delete " + a.kind, "Removes just this " + a.kind + ".", -1, ui::Choice::Bad});

        const int pick = ui::list(chosen.name + "  —  " + subtitle, actions).index;
        if (pick < 0) continue;

        auto removeTitle = [&](const console::Title &t) {
            if (!ui::confirm("Delete " + t.name + "?",
                             "This permanently uninstalls \"" + t.name + "\" (" + t.kind + ") from " + deviceWord(t) +
                                 ". This cannot be undone.",
                             "Delete"))
                return;
            if (attempt("Delete", [&] {
                    ui::work("Deleting", [&] {
                        ui::report(t.name + "\nUninstalling...", 0, 0);
                        console::uninstallTitle(t);
                    }, "");
                })) {
                if (baseFolder == t.folder) baseFolder.clear(), baseName.clear(), trySaveSettings();
                ui::message("Deleted", t.name + " was removed.");
                load();
            }
        };

        if (pick == 0) {
            removeTitle(chosen);
        } else if (canBase && pick == 1) {
            setBase(chosen);
            ui::message("Base title", chosen.name + " is now selected as the base title.");
        } else if (pick >= baseActions && pick - baseActions < (int) grp.addOns.size()) {
            removeTitle(grp.addOns[pick - baseActions]);
        }
    }
    return {};
}

ui::Result showGames() {
    static ui::LibraryState onlineState;
    if (!catalog.loaded()) {
        if (!attempt("Games", [&] {
                ui::work("Games", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }, "Stop");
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
        onlineState.installed = library.installed;
        const ui::Result r = ui::library(games, onlineState, ui::GamesTab, "No games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0) return r;
        std::vector<archive::Disc> variants = catalog.variants(games[r.index].key);
        if (variants.empty()) continue;
        int chosen = 0;
        uint64_t sdFreeNow = sdFree(); // shown on the page; measured once, as it can take a moment
        while (ui::running()) {
            const archive::Disc &d = variants[chosen];
            ui::Game g{d.key, d.gameId, d.cleanTitle, d.genre, "", d.size, d.region};
            const std::string variantLabel = variants.size() > 1 ? d.variantLabel(chosen == 0) : "";
            const ui::GamePageResult gp = ui::gamePage(g, modeNames, mode, false, library.installed.count(d.gameId),
                                                       sdFreeNow, "", archive::synopsisFor(d.gameId), true, variantLabel);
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
            if (gp.mode >= 0) {
                attempt(d.cleanTitle, [&] { downloadAndInstall(variants[chosen], MODES[gp.mode].key); });
                sdFreeNow = sdFree();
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

ui::Result showReady() {
    int at = 0;
    while (ui::running()) {
        const std::vector<Package> ready = packages();
        std::vector<ui::Choice> rows;
        const int extra = ready.size() > 1;
        if (extra) rows.push_back({"Install all (" + std::to_string(ready.size()) + ")", "One after another", -1, ui::Choice::Good});
        for (auto &p : ready) rows.push_back({p.name, "Converted, " + sizeText(p.size) + ". Not installed yet."});
        const ui::Result r = ui::list("", rows, at, ui::ReadyTab, "Nothing is waiting.\nGames that were converted but not installed appear here.");
        at = r.focus;
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0) continue;
        const bool all = extra && r.index == 0;
        const std::vector<Package> chosen = all ? ready : std::vector<Package>{ready[r.index - extra]};
        if (!all) {
            const int pick = ui::list(chosen[0].name, {{"Install"}, {"Delete", "Frees space on the SD card. Your disc dump is kept."}}).index;
            if (pick == 1) attempt(chosen[0].name, [&] { ui::work("Deleting", [&] { removePackage(chosen[0].id); }, ""); });
            if (pick != 0) continue;
        }
        attempt("Install", [&] {
            bool usb = false;
            if (!canInstall() || !chooseTarget(all ? "these games" : chosen[0].name, usb)) return;
            for (auto &p : chosen) installPackage(p, usb);
            finished(all ? "All games are ready on the Wii U Menu." : chosen[0].name + " is ready on the Wii U Menu.", chosen[0].id);
        });
    }
    return {};
}

// "12.3 GB free of 29.7 GB", measured in the background.
std::string sdSpaceText() {
    uint64_t free = 0, total = 0;
    bool ok = false;
    ui::work("SD card", [&] { ok = console::sdSpace(free, total); }, "");
    if (!ok) return "Could not be measured.";
    return sizeText(free) + " free" + (total ? " of " + sizeText(total) : "") + ".";
}

ui::Result showSettings() {
    enum Row { Base, Target, HideInstalled, TurnOff, Keep, Downloaded, SdCard, Account, HideDemos, ClearCache, Version };
    int at = 0;
    std::string sdText = sdSpaceText(); // measuring can take a moment, so only on entering and after changes
    while (ui::running()) {
        const char *target = defaultTarget == 1 ? "USB storage" : defaultTarget == 2 ? "Console memory" : "Ask each time";
        const uint64_t downloaded = folderSize(DOWNLOADS);
        const ui::Result r = ui::list("",
                                      {{"Base title", baseName},
                                       {"Default install target", target},
                                       {"Hide installed games", library.hideInstalled ? "On" : "Off"},
                                       {"Turn off when done", shutdownWhenDone ? "On. Shuts down the Wii U after installing."
                                                                               : "Off. Stays on after installing."},
                                       {"Keep downloaded games", keepDownloads ? "On. Disc images stay on the SD card for reinstalling."
                                                                               : "Off. Deleted once the game is installed."},
                                       {"Downloaded games", downloaded ? sizeText(downloaded) + " in wiibeam/downloads. Select to delete."
                                                                       : "None on the SD card."},
                                       {"SD card", sdText},
                                       {"Archive.org account", account.signedIn() ? "Signed in as " + account.screenname
                                                                                   : "Not signed in. Most games need no account."},
                                       {"Hide demos & prototypes", account.hideNonRetail ? "On" : "Off"},
                                       {"Clear cache", "Frees " + sizeText(cacheSize()) + " of cached covers and catalog data."},
                                       {"Version", APP_VERSION}},
                                      at, ui::SettingsTab);
        at = r.focus;
        if (r.tab != ui::NoTab) return r;
        switch (r.index) {
        case Base:
            if (chooseBase()) ui::message("Base title", "New games will use this title.");
            break;
        case Target: defaultTarget = (defaultTarget + 1) % 3; break;
        case HideInstalled: library.hideInstalled = !library.hideInstalled; break;
        case TurnOff: shutdownWhenDone = !shutdownWhenDone; break;
        case Keep: keepDownloads = !keepDownloads; break;
        case Downloaded:
            if (downloaded && ui::confirm("Downloaded games", "Delete the " + sizeText(downloaded) + " of downloaded games, unfinished "
                                                              "downloads included? Installed games are not affected.", "Delete")) {
                ui::work("Deleting", [&] {
                    console::removeFolder(DOWNLOADS);
                    mkdir(DOWNLOADS.c_str(), 0777);
                }, "");
                sdText = sdSpaceText();
            }
            break;
        case SdCard: sdText = sdSpaceText(); break;
        case Account: accountSettings(); break;
        case HideDemos:
            account.hideNonRetail = !account.hideNonRetail;
            saveAccount();
            if (catalog.loaded())
                attempt("Games", [&] { ui::work("Games", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }); });
            break;
        case ClearCache:
            if (ui::confirm("Clear cache", "Delete cached game covers and the downloaded catalog? They are fetched again when needed.", "Clear")) {
                ui::work("Clearing", [&] { clearCache(); }, "");
                sdText = sdSpaceText();
                ui::message("Clear cache", "Cached covers and catalog data were removed.");
            }
            break;
        }
        if (r.index >= Target && r.index <= Keep) trySaveSettings();
    }
    return {};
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
    IMDisableAPD(); // converting must not be cut off by automatic power-down
#endif
    net::init();
    console::init();
    for (auto &folder : {HOME, COVERS, DOWNLOADS}) mkdir(folder.c_str(), 0777);
    loadSettings();
    loadAccount();
    trimCovers();
    checkLastQuit();
    ui::setCoverSource(cachedCover);
    ui::setShutdownToggle(&shutdownWhenDone, trySaveSettings);
    if (ui::running() && baseFolder.empty()) autoPickBase(); // a lone Wii title is used without asking
    while (ui::running() && baseFolder.empty()) {
        ui::message("Welcome to WiiBeam",
                    "Install Wii games from the internet, straight onto this console.\n\n"
                    "Games are built around a Wii title already installed here. Yours is not changed. Pick one to use, then open the "
                    "Games tab to browse and download.",
                    "Pick a title");
        if (ui::running()) chooseBase();
    }
    for (int tab = ui::GamesTab; ui::running();) {
        const ui::Result r = tab == ui::GamesTab       ? showGames()
                             : tab == ui::WiiUTab      ? showWiiU()
                             : tab == ui::InstalledTab ? showInstalled()
                             : tab == ui::ReadyTab     ? showReady()
                                                       : showSettings();
        if (r.tab != ui::NoTab) tab = r.tab;
    }

    shutdownApp(false);
    return 0;
}
