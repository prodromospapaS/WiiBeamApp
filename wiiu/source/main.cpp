#include "console.h"
#include "net.h"
#include "ui.h"
#include <SDL.h>
#undef main
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#ifdef __WIIU__
#include <coreinit/energysaver.h>
#include <coreinit/launch.h>
#endif

namespace {
const std::string SD = "fs:/vol/external01/";
const std::string FOLDER = "wiibeam";
Server server;
bool shutdownWhenDone = false;

std::string mb(uint64_t n) {
    char s[32];
    if (n >= 1000000000) snprintf(s, sizeof s, "%.1f GB", n / 1e9);
    else snprintf(s, sizeof s, "%.1f MB", n / 1e6);
    return s;
}

void saveSettings() {
    mkdir((SD + FOLDER).c_str(), 0777);
    FILE *f = fopen((SD + FOLDER + "/settings.txt").c_str(), "wb");
    bool ok = f && fprintf(f, "%s\n%s\n", server.url.c_str(), server.token.c_str()) > 0;
    if (f) ok = fclose(f) == 0 && ok;
    if (!ok) throw Error("Settings could not be saved to the SD card.");
}

bool loadSettings() {
    FILE *f = fopen((SD + FOLDER + "/settings.txt").c_str(), "rb");
    if (!f) return false;
    std::string text;
    char chunk[512];
    for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) text.append(chunk, n);
    fclose(f);
    size_t a = text.find('\n'), b = a == std::string::npos ? a : text.find('\n', a + 1);
    if (b == std::string::npos) return false;
    server.url = text.substr(0, a);
    server.token = text.substr(a + 1, b - a - 1);
    return !server.url.empty() && !server.token.empty();
}

// Runs one request beside the screen.
Rows ask(const std::string &title, const std::function<Rows()> &request) {
    Rows rows;
    ui::work(title, [&] { rows = request(); });
    return rows;
}

// Lists from the server must have the columns this version expects.
Rows ask(const std::string &title, const std::string &path, size_t columns) {
    Rows rows = ask(title, [&] { return server.get(path); });
    for (auto &r : rows)
        if (r.size() < columns) throw Error("The server sent an unexpected answer. Update WiiBeam in Home Assistant.");
    return rows;
}

// Runs one action and shows any problem. Returns false if it did not finish.
template <typename F> bool attempt(const std::string &title, F &&action) {
    std::string problem;
    try {
        action();
        return true;
    } catch (const Stopped &) {
    } catch (const std::exception &e) {
        problem = e.what();
    }
    ui::allowHome(true);
    if (!problem.empty()) ui::message(title, problem);
    return false;
}

static void parseQrPayload(const std::string &qr, std::string &outAddr, std::string &outCode) {
    outCode.clear();
    if (qr.rfind("wiibeam|", 0) == 0) {
        size_t a = 8;
        size_t b = qr.find('|', a);
        if (b == std::string::npos) {
            outAddr = qr.substr(a);
        } else {
            outAddr = qr.substr(a, b - a);
            outCode = qr.substr(b + 1, 8);
        }
    } else {
        outAddr = qr;
    }
    while (!outAddr.empty() && (outAddr.back() == ' ' || outAddr.back() == '\r' || outAddr.back() == '\n'))
        outAddr.pop_back();
}

bool setupAddress(std::string &scannedCode) {
    static std::string address;
    scannedCode.clear();
    while (ui::running()) {
        int method = ui::list("Setup 1 of 4: Server",
                              {{"Scan QR code", "Auto-detect using the GamePad front camera"},
                               {"Type address manually", "Enter your Home Assistant IP (for example http://192.168.1.x:8123)"}})
                         .index;
        if (method < 0) return false;
        if (method == 0) {
            std::string qr;
            if (!ui::scanQr("Setup 1 of 4: Scan QR code",
                            "Hold the QR code from Home Assistant in front of the GamePad camera.", qr))
                continue;
            parseQrPayload(qr, address, scannedCode);
        } else if (!ui::keyboard("Setup 1 of 4: Server",
                                 "Type your Home Assistant IP address shown on the WiiBeam page (for example "
                                 "http://192.168.1.x:8123).",
                                 address, 200, ui::Mode::Address)) {
            continue;
        }
        if (address.empty()) continue;
        if (method == 1 && address.rfind("http://", 0) == 0 &&
            !ui::confirm("Not encrypted", "This address starts with http://, so others on the network could read the "
                                          "console's access key. Only use it on your home network or over a direct VPN."))
            continue;
        Server found;
        if (attempt("Server not found", [&] { ui::work("Finding your server", [&] { found.find(address); }); })) {
            server = found;
            return true;
        }
        scannedCode.clear();
    }
    return false;
}

bool setupPairing(const std::string &presetCode = "") {
    if (!presetCode.empty() && presetCode.size() == 8) {
        if (attempt("Pairing failed", [&] {
                Rows r = ask("Pairing", [&] {
                    return server.post("/pair", "{\"code\":" + jsonText(presetCode) + ",\"name\":\"Wii U\"}");
                });
                if (r.empty() || r[0].size() < 2) throw Error("The server sent an unexpected answer.");
                server.token = r[0][1];
                saveSettings();
            }))
            return true;
    }
    while (ui::running()) {
        std::string typed;
        if (!ui::keyboard("Setup 2 of 4: Pairing",
                          "In Home Assistant, open WiiBeam and choose Create pairing code. Type the 8 characters here.",
                          typed, 8, ui::Mode::Code))
            return false;
        if (attempt("Pairing failed", [&] {
                Rows r = ask("Pairing", [&] {
                    return server.post("/pair", "{\"code\":" + jsonText(typed) + ",\"name\":\"Wii U\"}");
                });
                if (r.empty() || r[0].size() < 2) throw Error("The server sent an unexpected answer.");
                server.token = r[0][1];
                saveSettings();
            }))
            return true;
    }
    return false;
}

bool setupBase(const std::string &step) {
    std::vector<console::Title> titles;
    if (!attempt("Base title", [&] { ui::work(step + "Base title", [&] { titles = console::wiiTitles(); }); })) return false;
    if (titles.empty()) {
        ui::message(step + "Base title",
                    "Converted games are built around a Wii title from your own console, but none is installed here.\n\n"
                    "Reinstall a Wii game you own from the eShop, or copy one you dumped to share/wiibeam/base in Home "
                    "Assistant and import it on the WiiBeam page. Then open this app again.");
        return false;
    }
    std::vector<ui::Choice> names;
    for (auto &t : titles) names.push_back({t.name, t.device == "USB" ? "On USB storage" : "In console memory"});
    int at = ui::list(step + "Pick an installed Wii title", names).index;
    if (at < 0) return false;
    return attempt("Base title", [&] {
        ui::allowHome(false);
        ui::work("Copying base title", [&] { console::uploadBase(server, titles[at]); });
        ui::allowHome(true);
    });
}

bool setupKeys(const std::string &step) {
    if (!ui::confirm(step + "Console keys",
                     "Your server needs two encryption keys to build games for the Wii U. WiiBeam can read them from this "
                     "console and send them to your server.\n\nThey are the same on every Wii U. Keys unique to this "
                     "console are not sent.",
                     "Send keys"))
        return false;
    return attempt("Console keys", [] { ask("Console keys", [] { return server.post("/keys", console::keysJson()); }); });
}

bool finishSetup() {
    bool base = false, keys = false;
    if (!attempt("Server", [&] {
            for (auto &r : ask("WiiBeam", "/status", 2)) {
                if (r[0] == "base") base = r[1] == "1";
                if (r[0] == "keys") keys = r[1] == "1";
            }
        }))
        return false;
    if (!base && !setupBase("Setup 3 of 4: ")) return false;
    if (!keys && !setupKeys("Setup 4 of 4: ")) return false;
    if (!base || !keys) ui::message("Setup complete", "Your Wii U and server are ready.");
    Server copy = server; // the cover thread keeps its own
    ui::setCoverSource([copy](const std::string &id) mutable { return copy.picture("/covers/" + encodePath(id)); });
    return true;
}

// Stopping halfway keeps the connection that worked before.
bool runSetup() {
    const Server before = server;
    std::string scannedCode;
    if (!setupAddress(scannedCode)) return false;
    if (!setupPairing(scannedCode)) {
        server = before;
        return false;
    }
    return finishSetup();
}

using Job = std::vector<std::string>;
enum { ID, STATUS, PERCENT, GAME, NAME, DETAIL, JOB_COLUMNS };

void downloadFiles(const Job &job, const Rows &files, const std::string &folder, uint64_t total) {
    Uint64 started = 0;
    uint64_t startedAt = 0, done = 0;
    for (auto &f : files) {
        uint64_t size = strtoull(f[1].c_str(), nullptr, 10);
        server.download("/jobs/" + job[ID] + "/files/" + encodePath(f[0]), folder + "/" + f[0], size, f[2],
                        [&](uint64_t now, uint64_t) {
                            uint64_t at = done + now;
                            if (!started || at < startedAt) {
                                started = SDL_GetTicks64();
                                startedAt = at;
                            }
                            uint64_t seconds = (SDL_GetTicks64() - started) / 1000;
                            std::string text = job[NAME] + "\n" + mb(at) + " of " + mb(total);
                            if (seconds > 5) text += "  (" + mb((at - startedAt) / seconds) + " per second)";
                            ui::report(text + "\n\nYou can stop and continue later.", at, total, 3);
                            return !ui::cancelled();
                        });
        done += size;
    }
}

void installJob(const Job &job) {
    const std::string &id = job[ID], &name = job[NAME];
    if (id.empty() || id.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw Error("The server sent an unexpected answer.");
    Rows files = ask(name, "/jobs/" + id + "/files", 3);
    uint64_t total = 0;
    for (auto &f : files) {
        if (f[0].empty() || f[0][0] == '.' || f[0].find('/') != std::string::npos)
            throw Error("The server sent an unexpected file list.");
        total += strtoull(f[1].c_str(), nullptr, 10);
    }
    if (files.empty()) throw Error("This package has no files.");
    if (!console::signaturePatches() &&
        !ui::confirm("Signature patches", "Aroma's signature patches (01_sigpatches.rpx) were not found. Without them the "
                                          "console will refuse the game. Continue anyway?"))
        return;

    const std::string rel = FOLDER + "/" + id, folder = SD + rel;
    mkdir((SD + FOLDER).c_str(), 0777);
    mkdir(folder.c_str(), 0777);
    uint64_t have = 0;
    for (auto &f : files) {
        struct stat st {};
        if (stat((folder + "/" + f[0]).c_str(), &st) == 0) have += st.st_size;
    }
    const uint64_t needed = total - std::min(have, total);
    const uint64_t sdFree = console::freeSpace(SD);
    if (sdFree < needed) throw Error("The SD card needs " + mb(needed) + " of free space for this game.");

    bool usb = false;
    const std::string sdNote = sdFree == UINT64_MAX ? "" : " (SD free: " + mb(sdFree) + ")";
    if (console::usbAttached()) {
        int where = ui::list("Where should it be installed?",
                             {{"USB storage", "Needs " + mb(total) + sdNote},
                              {"Console memory", "Needs " + mb(total) + sdNote}})
                        .index;
        if (where < 0) return;
        usb = where == 0;
    } else if (!ui::confirm("Install " + name,
                            "No Wii U USB storage was found. Install " + mb(total) + " to console memory?" +
                                (sdNote.empty() ? "" : "\n" + sdNote.substr(1)),
                            "Install")) {
        return;
    }

    ui::allowHome(false);
    ui::work("Downloading", [&] { downloadFiles(job, files, folder, total); }, "Stop", job[GAME]);
    ui::work(
        "Installing",
        [&] {
            ui::report("Installing " + name + " to your Wii U...\n\nDo not turn off the console.", 0, 0, 4);
            console::install(rel, usb, name);
            console::removeFolder(folder);
        },
        "", job[GAME]);
    ui::allowHome(true);
    try {
        ui::work("Finishing", [&] { server.remove("/jobs/" + id); });
    } catch (...) {
        // The game is installed; a leftover package can be removed on the Downloads page.
    }
    if (shutdownWhenDone) {
        bool cancelled = false;
        try {
            ui::work(
                "Installed",
                [&] {
                    for (int s = 10; s > 0; s--) {
                        ui::report(name + " is ready on the Wii U Menu.\n\nTurning off the Wii U in " +
                                       std::to_string(s) + "s...",
                                   (uint64_t) (10 - s), 10);
                        for (int i = 0; i < 10; i++) {
                            if (ui::cancelled()) throw Stopped{};
                            SDL_Delay(100);
                        }
                    }
                },
                "Cancel", job[GAME]);
        } catch (const Stopped &) {
            cancelled = true;
        }
        if (!cancelled) {
#ifdef __WIIU__
            OSShutdown();
            while (ui::running()) SDL_Delay(100);
#endif
            return;
        }
    }
    ui::message("Installed",
                name + " is ready on the Wii U Menu.\n\nTemporary files on your SD card and server were cleaned up.");
}

// Follows a conversion on the server, then installs the result.
void watchJob(Job job) {
    ui::work(
        "Preparing",
        [&] {
            while (job[STATUS] != "ready") {
                if (job[STATUS] == "failed") throw Error(job[DETAIL]);
                uint64_t pct = strtoull(job[PERCENT].c_str(), nullptr, 10);
                int step = (pct < 25 || job[DETAIL].find("Download") != std::string::npos ||
                            job[DETAIL].find("Extract") != std::string::npos)
                               ? 0
                               : (pct < 65 ? 1 : 2);
                ui::report(job[NAME] + "\n" + job[DETAIL] +
                               "\n\nThis runs on your server. You can press B and find it under Downloads later.",
                           pct, 100, step);
                for (int i = 0; i < 30; i++) {
                    if (ui::cancelled()) throw Stopped{};
                    SDL_Delay(100);
                }
                Rows r = server.get("/jobs/" + job[ID]);
                if (r.empty() || r[0].size() < JOB_COLUMNS) throw Error("The server sent an unexpected answer.");
                job = r[0];
            }
        },
        "Leave", job[GAME]);
    installJob(job);
}

ui::Result showLibrary() {
    static ui::LibraryState state;
    Rows rows, modes;
    if (!attempt("Library", [&] {
            rows = ask("Library", "/games", 5);
            modes = ask("Library", "/modes", 3);
        }))
        return ui::list("", {}, 0, ui::LibraryTab, "Your library could not be loaded.\nSwitch pages with L or R to try again.");
    std::vector<ui::Game> games;
    for (auto &g : rows)
        games.push_back({g[0], g[1], g[3], g[4], g.size() > 5 ? g[5] : "", strtoull(g[2].c_str(), nullptr, 10)});
    std::vector<std::string> names;
    int start = 0;
    for (auto &m : modes) {
        if (m[1] == "1") start = (int) names.size();
        names.push_back(m[2]);
    }
    while (ui::running()) {
        ui::Result r = ui::library(games, state);
        if (r.index < 0) return r;
        const ui::Game &game = games[r.index];
        int mode = ui::gamePage(game, names, start);
        if (mode < 0) continue;
        attempt(game.title, [&] {
            Rows job = ask("Preparing", [&] {
                return server.post("/jobs", "{\"game\":" + jsonText(game.key) + ",\"mode\":" + jsonText(modes[mode][0]) + "}");
            });
            if (job.empty() || job[0].size() < JOB_COLUMNS) throw Error("The server sent an unexpected answer.");
            watchJob(job[0]);
        });
    }
    return {};
}

void openJob(const Job &job) {
    auto remove = [&] { ui::work("Downloads", [&] { server.remove("/jobs/" + job[ID]); }); };
    if (job[STATUS] == "failed") {
        if (ui::confirm(job[NAME], "This game could not be prepared.\n\n" + job[DETAIL], "Remove")) remove();
        return;
    }
    const bool ready = job[STATUS] == "ready";
    int pick = ui::list(job[NAME], {{ready ? "Download and install" : "Show progress"},
                                    {ready ? "Delete from server" : "Cancel",
                                     ready ? "Frees space. Your disc dump is kept." : "Stops preparing this game."}})
                   .index;
    if (pick == 0) watchJob(job);
    if (pick == 1) remove();
}

ui::Result showDownloads() {
    int at = 0;
    while (ui::running()) {
        Rows jobs;
        std::string empty = "Nothing here yet.\nPick a game in your library to prepare it.";
        if (!attempt("Downloads", [&] { jobs = ask("Downloads", "/jobs", JOB_COLUMNS); }))
            empty = "Your downloads could not be loaded.\nPress Y to try again.";
        std::vector<ui::Choice> rows;
        for (auto &j : jobs) {
            const bool ready = j[STATUS] == "ready", failed = j[STATUS] == "failed";
            rows.push_back({j[NAME], failed ? "Failed: " + j[DETAIL] : j[DETAIL],
                            ready || failed ? -1 : atoi(j[PERCENT].c_str()),
                            ready ? ui::Choice::Good : failed ? ui::Choice::Bad : ui::Choice::Normal});
        }
        ui::Result r = ui::list("", rows, at, ui::DownloadsTab, empty);
        at = r.focus;
        if (r.tab != ui::NoTab) return r;
        if (r.index >= 0) attempt(jobs[r.index][NAME], [&] { openJob(jobs[r.index]); });
    }
    return {};
}

ui::Result showSettings() {
    int at = 0;
    while (ui::running()) {
        std::string host = server.url.substr(0, server.url.find("/v1"));
        if (size_t end = host.find("/api/wiibeam"); end != std::string::npos) host.resize(end);
        ui::Result r = ui::list("",
                                {{"Server", host},
                                 {"Base title", "Copy a different installed Wii title to your server"},
                                 {"Console keys", "Send the two shared keys to your server again"},
                                 {"Turn off when done",
                                  shutdownWhenDone ? "On — shuts down the Wii U after installing a game"
                                                   : "Off — stay on after installing a game"}},
                                at, ui::SettingsTab);
        at = r.focus;
        if (r.tab != ui::NoTab) return r;
        if (r.index == 0 && ui::confirm("Server", "Connect this Wii U to a server again? You need a new pairing code from "
                                                  "the WiiBeam page in Home Assistant."))
            runSetup();
        if (r.index == 1 && setupBase("")) ui::message("Base title", "New games will use this title.");
        if (r.index == 2 && setupKeys("")) ui::message("Console keys", "Your server has the keys.");
        if (r.index == 3) shutdownWhenDone = !shutdownWhenDone;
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
    IMDisableAPD(); // long downloads must not be cut off by automatic power-down
#endif
    if (attempt("WiiBeam", [] { Server::init(); })) {
        console::init();
        bool ready = loadSettings() && finishSetup();
        while (ui::running() && !ready) {
            if (server.token.empty()) {
                ui::message("Welcome to WiiBeam",
                            "Play your own Wii discs from the Wii U Menu.\n\n"
                            "First, open Home Assistant and go to the WiiBeam page in the sidebar. Install the "
                            "integration if asked, then keep that page open.\n\n"
                            "Start setup here to connect both: Home Assistant shows your address and pairing code, and "
                            "this app sends your base title and shared keys back to Home Assistant.",
                            "Start setup");
                ready = ui::running() && runSetup();
            } else {
                int c = ui::list("WiiBeam is not ready", {{"Try again", "Use the saved server"},
                                                          {"Start setup again", "Connect to a server from the beginning"}})
                            .index;
                if (c == 0) ready = finishSetup();
                if (c == 1) ready = runSetup();
            }
        }
        for (int tab = ui::LibraryTab; ui::running();) {
            ui::Result r = tab == ui::LibraryTab ? showLibrary() : tab == ui::DownloadsTab ? showDownloads() : showSettings();
            if (r.tab != ui::NoTab) tab = r.tab;
        }
        ui::stopCovers();
        console::cleanup();
        Server::cleanup();
    }
#ifdef __WIIU__
    IMEnableAPD();
#endif
    ui::shutdown();
    return 0;
}
