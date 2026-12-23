#include "archive.h"
#include "artwork.h"
#include "console.h"
#include "convert.h"
#include "disc.h"
#include "net.h"
#include "ui.h"
#include <SDL.h>
#undef main
#include <algorithm>
#include <cstdio>
#include <cstdlib>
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
const std::string APP_VERSION = "0.6.1";
const std::string SD = "fs:/vol/external01/", FOLDER = "wiibeam", HOME = SD + FOLDER;
const std::string GAMES = HOME + "/games", COVERS = HOME + "/covers", PACKAGES = FOLDER + "/install", OWN_BASE = HOME + "/base";
const std::string DOWNLOADS = HOME + "/downloads";

std::string baseFolder, baseName;
bool shutdownWhenDone = false;
int defaultTarget = 0; // 0 = ask, 1 = USB, 2 = console memory
std::string defaultMode;
ui::LibraryState library;
std::map<std::string, std::string> titles, genres; // by game ID
archive::Account account;
archive::Catalog catalog{HOME};

// -- Helpers -------------------------------------------------------------------

std::string sizeText(uint64_t n) {
    char s[32];
    if (n >= 1000000000) snprintf(s, sizeof s, "%.1f GB", n / 1e9);
    else snprintf(s, sizeof s, "%.1f MB", n / 1e6);
    return s;
}

std::string timeText(uint64_t seconds) {
    if (seconds >= 3600) return std::to_string(seconds / 3600) + "h " + std::to_string(seconds % 3600 / 60) + "m left";
    if (seconds >= 60) return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s left";
    return std::to_string(seconds) + "s left";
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
                             "\ninstalled=" + joined(library.installed) + "\n";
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

void loadNames() {
    for (auto &line : lines(readText("/vol/content/titles.txt")))
        if (const size_t at = line.find(" = "); at != std::string::npos) titles[line.substr(0, at)] = line.substr(at + 3);
    const std::string json = readText("/vol/content/genres.json"); // {"RSPE01":"Sports", ...}
    std::string key;
    for (size_t at = 0; (at = json.find('"', at)) != std::string::npos;) {
        const size_t end = json.find('"', at + 1);
        if (end == std::string::npos) break;
        const std::string value = json.substr(at + 1, end - at - 1);
        if (key.empty()) key = value;
        else {
            genres[key] = value;
            key.clear();
        }
        at = end + 1;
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
        png = artwork::fetchCover(id, online);
        if (!png.empty()) writeText(path, png);
    }
    return png;
}

// -- Library -------------------------------------------------------------------

std::string fileExtension(const std::string &name) {
    std::string e = name.substr(name.rfind('.') + 1);
    for (char &c : e) c = (char) tolower(c);
    return e;
}

void findGames(const std::string &folder, int depth, std::vector<ui::Game> &games, std::vector<std::string> &problems) {
    DIR *d = opendir(folder.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (dirent *e = readdir(d)) names.push_back(e->d_name);
    closedir(d);
    for (auto &name : names) {
        if (ui::cancelled()) throw Stopped{};
        if (name[0] == '.') continue;
        const std::string path = folder + "/" + name;
        struct stat st {};
        if (stat(path.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) findGames(path, depth - 1, games, problems);
            continue;
        }
        if (!isDiscFile(name)) continue;
        try {
            const DiscInfo info = readDiscInfo(path);
            const auto title = titles.find(info.id), genre = genres.find(info.id);
            const std::string own = info.title.empty() ? name : info.title;
            games.push_back({path, info.id, title == titles.end() ? own : title->second, genre == genres.end() ? "" : genre->second,
                             fileExtension(name), PartFile(path).size()});
        } catch (const Error &e) {
            problems.push_back(name + ": " + e.what());
        }
    }
}

struct Details {
    std::string players, synopsis;
};

std::string plainText(std::string s) {
    std::string out;
    bool tag = false;
    for (char c : s) {
        if (c == '<') tag = true;
        if (!tag && !(isspace((unsigned char) c) && (out.empty() || out.back() == ' '))) out += isspace((unsigned char) c) ? ' ' : c;
        if (c == '>') {
            tag = false;
            if (!out.empty() && out.back() != ' ') out += ' ';
        }
    }
    for (auto [from, to] : {std::pair{"&quot;", "\""}, {"&#039;", "'"}, {"&#39;", "'"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&nbsp;", " "}, {"&amp;", "&"}})
        for (size_t at = 0; (at = out.find(from, at)) != std::string::npos; at++) out.replace(at, strlen(from), to);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// The cell after the one that contains `label` on a GameTDB page.
std::string tableCell(const std::string &page, const std::string &label) {
    for (size_t at = 0; (at = page.find(label, at)) != std::string::npos; at++) {
        const size_t close = page.find('<', at);
        if (close == std::string::npos) return "";
        if (page.compare(close, 5, "</td>")) continue;
        const size_t cell = page.find("<td", close), from = cell == std::string::npos ? cell : page.find('>', cell);
        const size_t to = from == std::string::npos ? from : page.find("</td>", from);
        return to == std::string::npos ? "" : plainText(page.substr(from + 1, to - from - 1));
    }
    return "";
}

Details details(const std::string &id) {
    Details d;
    const std::string path = COVERS + "/" + id + ".txt";
    std::string text = readText(path);
    if (text.empty()) {
        try {
            ui::work("Library", [&] {
                const std::string page = net::fetch("https://www.gametdb.com/Wii/" + id, [] { return !ui::cancelled(); });
                std::string players = tableCell(page, "players"), synopsis = tableCell(page, "synopsis");
                if (players.size() > 40) players.clear();
                text = players + "\n" + synopsis;
            }, "Skip");
            writeText(path, text);
        } catch (const Stopped &) {
        } catch (const std::exception &) {
            // Offline: the page works without a description.
        }
    }
    const size_t split = text.find('\n');
    if (split == std::string::npos) return d;
    d.players = text.substr(0, split);
    d.synopsis = text.substr(split + 1);
    return d;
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

void installPackage(const Package &p, bool usb) {
    ui::allowHome(false);
    ui::work("Installing", [&] {
        ui::report(p.name, 0, 0, 2);
        console::install(PACKAGES + "/" + p.id, usb, p.name);
        removePackage(p.id);
    }, "", p.id);
    ui::allowHome(true);
    library.installed.insert(p.id);
    trySaveSettings();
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
#ifdef __WIIU__
    OSShutdown();
    while (ui::running()) SDL_Delay(100);
#endif
}

void convertAndInstall(const ui::Game &game, const std::string &mode) {
    if (!exists(baseFolder + "/code/fw.img"))
        throw Error("The base title \"" + baseName + "\" is no longer there. Choose another one in Settings.");
    if (!canInstall()) return;
    bool usb = false;
    if (!chooseTarget(game.title, usb)) return;

    ui::allowHome(false);
    artwork::Pictures pictures;
    ui::work("Preparing", [&] {
        ui::report(game.title + "\nGetting the artwork", 0, 0, 0);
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
        std::string text = game.title + "\n" + sizeText(done) + " of " + sizeText(total);
        if (speed) text += "  (" + sizeText(speed) + "/s · " + timeText((total - done) / speed) + ")";
        ui::report(text, done, total, 1);
        return !ui::cancelled();
    };
    mkdir((SD + PACKAGES).c_str(), 0777);
    removePackage(game.id);
    if (mkdir(c.output.c_str(), 0777) != 0) throw Error("The SD card is full or cannot be written.");
    try {
        ui::work("Converting", [&] {
            ui::report(game.title + "\nReading the disc", 0, 0, 1);
            convert(c);
        }, "Stop", game.id);
        if (!writeText(packageNote(game.id), game.title + "\n" + std::to_string(size) + "\n"))
            throw Error("The SD card is full or cannot be written.");
    } catch (...) {
        removePackage(game.id);
        throw;
    }
    installPackage({game.id, game.title, size}, usb);
    finished(game.title + " is ready on the Wii U Menu.\n\nThe temporary package was removed from your SD card.", game.id);
}

// -- Pages ---------------------------------------------------------------------

bool chooseBase() {
    std::vector<console::Title> found;
    if (!attempt("Base title", [&] { ui::work("Base title", [&] { found = console::wiiTitles(); }); })) found.clear();
    if (exists(OWN_BASE + "/code/fw.img") && exists(OWN_BASE + "/code/htk.bin"))
        found.push_back({OWN_BASE, "Title in wiibeam/base", "SD"});
    if (found.empty()) {
        ui::message("Base title", "Converted games are built around a Wii title from your own console, but none is installed here.\n\n"
                                  "Reinstall a Wii game you own from the eShop, or copy the code, content and meta folders of one you "
                                  "dumped to wiibeam/base on the SD card.");
        return false;
    }
    std::vector<ui::Choice> names;
    for (auto &t : found)
        names.push_back({t.name, t.device == "USB" ? "On USB storage" : t.device == "SD" ? "On the SD card" : "In console memory"});
    const int at = ui::list("Pick an installed Wii title", names).index;
    if (at < 0) return false;
    baseFolder = found[at].folder;
    baseName = found[at].name;
    return attempt("Base title", saveSettings);
}

ui::Result showLibrary() {
    std::vector<ui::Game> games;
    std::vector<std::string> problems;
    if (!attempt("Library", [&] {
            ui::work("Library", [&] {
                if (titles.empty()) loadNames();
                findGames(GAMES, 2, games, problems);
                findGames(SD + "wbfs", 1, games, problems); // where USB loaders for the Wii keep theirs
            });
        }))
        return ui::list("", {}, 0, ui::LibraryTab, "Your library could not be read.\nSwitch pages with L or R to try again.");
    std::sort(games.begin(), games.end(), [](auto &a, auto &b) { return strcasecmp(a.title.c_str(), b.title.c_str()) < 0; });
    static std::vector<std::string> shown;
    if (!problems.empty() && problems != shown) { // once is enough
        shown = problems;
        std::string text;
        for (size_t i = 0; i < problems.size() && i < 4; i++) text += problems[i] + "\n";
        if (problems.size() > 4) text += "and " + std::to_string(problems.size() - 4) + " more";
        ui::message("Some files cannot be used", text);
    }

    std::vector<std::string> modeNames;
    int mode = 0;
    for (auto &m : MODES) {
        if (defaultMode == m.key) mode = (int) modeNames.size();
        modeNames.push_back(m.label);
    }
    while (ui::running()) {
        const std::string region = library.region, genre = library.genre;
        const ui::Result r = ui::library(games, library);
        if (library.region != region || library.genre != genre) trySaveSettings();
        if (r.index < 0) return r;
        const ui::Game &game = games[r.index];
        const Details d = details(game.id);
        while (ui::running()) {
            const ui::GamePageResult g = ui::gamePage(game, modeNames, mode, library.favorites.count(game.id), library.installed.count(game.id),
                                                      console::freeSpace(SD), d.players, d.synopsis);
            if (g.modePickerRequested) {
                std::vector<ui::Choice> choices;
                for (auto &m : modeNames) choices.push_back({m});
                const int pick = ui::list("Controller mode", choices, mode).index;
                if (pick >= 0) {
                    defaultMode = MODES[mode = pick].key;
                    trySaveSettings();
                }
                continue;
            }
            if (g.favoriteToggled) {
                if (!library.favorites.erase(game.id)) library.favorites.insert(game.id);
                trySaveSettings();
                continue;
            }
            if (g.mode >= 0) attempt(game.title, [&] { convertAndInstall(game, MODES[g.mode].key); });
            break;
        }
    }
    return {};
}

void downloadAndInstall(const archive::Disc &d, const std::string &mode) {
    if (!exists(baseFolder + "/code/fw.img"))
        throw Error("The base title \"" + baseName + "\" is no longer there. Choose another one in Settings.");
    if (!canInstall()) return;
    const uint64_t free = console::freeSpace(SD);
    if (d.size && free < d.size * 2 + 64 * 1024 * 1024)
        throw Error("The SD card needs about " + sizeText(d.size * 2) + " of free space to download and convert this game, but only " +
                    sizeText(free) + " is free.");
    if (d.size >= 4ull * 1024 * 1024 * 1024 &&
        !ui::confirm("Large game", "This download is over 4 GB. A single file that big needs an SD card formatted as exFAT; a FAT32 "
                                   "card cannot hold it.", "Continue"))
        return;

    ui::allowHome(false);
    std::string image;
    ui::work("Downloading", [&] {
        image = archive::fetchGame(d, account, DOWNLOADS,
                                   [&](const std::string &label, uint64_t done, uint64_t total) {
                                       std::string text = d.cleanTitle + "\n" + label;
                                       if (total) text += "  (" + sizeText(done) + " of " + sizeText(total) + ")";
                                       ui::report(text, done, total, -1);
                                   },
                                   [] { return !ui::cancelled(); });
    }, "Stop", d.gameId);

    ui::Game game{image, d.gameId, d.cleanTitle, d.genre, fileExtension(image), 0, d.region};
    try {
        convertAndInstall(game, mode);
    } catch (...) {
        remove(image.c_str());
        throw;
    }
    remove(image.c_str());
}

ui::Result showOnline() {
    static ui::LibraryState onlineState;
    if (!catalog.loaded()) {
        if (!attempt("Online", [&] {
                ui::work("Online", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }, "Stop");
            }))
            return ui::list("", {}, 0, ui::OnlineTab,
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
        const ui::Result r = ui::library(games, onlineState, ui::OnlineTab, "No games found.");
        if (r.tab != ui::NoTab) return r;
        if (r.index < 0) return r;
        std::vector<archive::Disc> variants = catalog.variants(games[r.index].key);
        if (variants.empty()) continue;
        int chosen = 0;
        while (ui::running()) {
            const archive::Disc &d = variants[chosen];
            ui::Game g{d.key, d.gameId, d.cleanTitle, d.genre, "", d.size, d.region};
            const std::string variantLabel = variants.size() > 1 ? d.variantLabel(chosen == 0) : "";
            const ui::GamePageResult gp = ui::gamePage(g, modeNames, mode, false, library.installed.count(d.gameId),
                                                       console::freeSpace(SD), "", "", true, variantLabel);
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
            if (gp.mode >= 0) attempt(d.cleanTitle, [&] { downloadAndInstall(variants[chosen], MODES[gp.mode].key); });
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

ui::Result showSettings() {
    int at = 0;
    while (ui::running()) {
        const char *target = defaultTarget == 1 ? "USB storage" : defaultTarget == 2 ? "Console memory" : "Ask each time";
        const ui::Result r = ui::list("",
                                      {{"Base title", baseName},
                                       {"Default install target", target},
                                       {"Hide installed games", library.hideInstalled ? "On" : "Off"},
                                       {"Turn off when done", shutdownWhenDone ? "On. Shuts down the Wii U after installing."
                                                                               : "Off. Stays on after installing."},
                                       {"Archive.org account", account.signedIn() ? "Signed in as " + account.screenname
                                                                                   : "Not signed in. Most games need no account."},
                                       {"Hide demos & prototypes", account.hideNonRetail ? "On" : "Off"},
                                       {"Version", APP_VERSION}},
                                      at, ui::SettingsTab);
        at = r.focus;
        if (r.tab != ui::NoTab) return r;
        if (r.index == 0 && chooseBase()) ui::message("Base title", "New games will use this title.");
        if (r.index == 1) defaultTarget = (defaultTarget + 1) % 3;
        if (r.index == 2) library.hideInstalled = !library.hideInstalled;
        if (r.index == 3) shutdownWhenDone = !shutdownWhenDone;
        if (r.index >= 1 && r.index <= 3) trySaveSettings();
        if (r.index == 4) accountSettings();
        if (r.index == 5) {
            account.hideNonRetail = !account.hideNonRetail;
            saveAccount();
            if (catalog.loaded())
                attempt("Online", [&] { ui::work("Online", [&] { catalog.load(account.hideNonRetail, [] { return !ui::cancelled(); }); }); });
        }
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
    for (auto &folder : {HOME, GAMES, COVERS, DOWNLOADS}) mkdir(folder.c_str(), 0777);
    loadSettings();
    loadAccount();
    ui::setCoverSource(cachedCover);
    ui::setShutdownToggle(&shutdownWhenDone, trySaveSettings);
    while (ui::running() && baseFolder.empty()) {
        ui::message("Welcome to WiiBeam",
                    "Play your own Wii discs from the Wii U Menu. Everything happens on this console.\n\n"
                    "1. Copy your disc dumps to wiibeam/games on the SD card.\n"
                    "2. Pick a Wii title installed on this console. Your games are built around it, and it is not changed.",
                    "Pick a title");
        if (ui::running()) chooseBase();
    }
    for (int tab = ui::LibraryTab; ui::running();) {
        const ui::Result r = tab == ui::LibraryTab  ? showLibrary()
                             : tab == ui::OnlineTab  ? showOnline()
                             : tab == ui::ReadyTab   ? showReady()
                                                     : showSettings();
        if (r.tab != ui::NoTab) tab = r.tab;
    }
    ui::stopCovers();
    console::cleanup();
    net::cleanup();
#ifdef __WIIU__
    IMEnableAPD();
#endif
    ui::shutdown();
    return 0;
}
