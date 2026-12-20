#include "console.h"
#include "net.h"
#include "ui.h"
#include <algorithm>
#include <coreinit/energysaver.h>
#include <coreinit/time.h>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>

namespace {
const std::string SD = "fs:/vol/external01/";
const std::string FOLDER = "wiibeam";
Server server;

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

bool setupAddress() {
    static std::string address;
    while (ui::running()) {
        if (!ui::keyboard("Setup 1 of 4: Server",
                          "Type the address you use to open Home Assistant from outside your home, "
                          "for example myhome.duckdns.org",
                          address, 200))
            return false;
        if (address.rfind("http://", 0) == 0 &&
            !ui::confirm("Not encrypted", "This address starts with http://, so others on the network could read the "
                                          "console's access key. Only use it inside your own home network."))
            continue;
        if (attempt("Server not found", [] {
                server.token.clear();
                server.find(address);
            }))
            return true;
    }
    return false;
}

bool setupPairing() {
    while (ui::running()) {
        std::string typed;
        if (!ui::keyboard("Setup 2 of 4: Pairing",
                          "In Home Assistant, open WiiBeam and choose Create pairing code. Type the 8 characters here.",
                          typed, 8))
            return false;
        if (attempt("Pairing failed", [&] {
                Rows r = server.post("/pair", "{\"code\":" + jsonText(typed) + ",\"name\":\"Wii U\"}");
                if (r.empty() || r[0].size() < 2) throw Error("The server sent an unexpected answer.");
                server.token = r[0][1];
                saveSettings();
            }))
            return true;
    }
    return false;
}

bool setupBase() {
    std::vector<console::Title> titles;
    if (!attempt("Base title", [&] { titles = console::wiiTitles(); })) return false;
    if (titles.empty()) {
        ui::message("Setup 3 of 4: Base title",
                    "Converted games are built around a Wii title from your own console, but none is installed here.\n\n"
                    "Reinstall a Wii game you own from the eShop, or copy one you dumped to share/wiibeam/base in Home "
                    "Assistant and import it on the WiiBeam page. Then open this app again.");
        return false;
    }
    ui::Lines names;
    for (auto &t : titles) names.push_back(t.name + " (" + t.device + ")");
    int at = ui::menu("Setup 3 of 4: Pick an installed Wii title", names);
    if (at < 0) return false;
    return attempt("Base title", [&] {
        ui::allowHome(false);
        console::uploadBase(server, titles[at]);
        ui::allowHome(true);
    });
}

bool setupKeys() {
    if (!ui::confirm("Setup 4 of 4: Console keys",
                     "Your server needs two encryption keys to build games for the Wii U. WiiBeam can read them from this "
                     "console and send them to your server.\n\nThey are the same on every Wii U. Keys unique to this "
                     "console are not sent.",
                     "Send keys"))
        return false;
    return attempt("Console keys", [] { server.post("/keys", console::keysJson()); });
}

bool finishSetup() {
    bool base = false, keys = false;
    if (!attempt("Server", [&] {
            for (auto &r : server.get("/status")) {
                if (r.size() < 2) continue;
                if (r[0] == "base") base = r[1] == "1";
                if (r[0] == "keys") keys = r[1] == "1";
            }
        }))
        return false;
    if (!base && !setupBase()) return false;
    if (!keys && !setupKeys()) return false;
    if (!base || !keys) ui::message("Setup complete", "Your Wii U and server are ready.");
    return true;
}

bool runSetup() { return setupAddress() && setupPairing() && finishSetup(); }

void installJob(const std::string &id, const std::string &name) {
    Rows files = server.get("/jobs/" + id + "/files");
    uint64_t total = 0, done = 0;
    for (auto &f : files) {
        if (f.size() < 3 || f[0].find('/') != std::string::npos) throw Error("The server sent an unexpected file list.");
        total += strtoull(f[1].c_str(), nullptr, 10);
    }
    if (files.empty()) throw Error("This package has no files.");
    if (!console::signaturePatches() &&
        !ui::confirm("Signature patches", "Aroma's signature patches (01_sigpatches.rpx) were not found. Without them the "
                                          "console will refuse the game. Continue anyway?"))
        return;

    bool usb = false;
    if (console::usbAttached()) {
        int where = ui::menu("Install to (" + mb(total) + ")", {"USB storage", "Console memory (NAND)"});
        if (where < 0) return;
        usb = where == 0;
    } else if (!ui::confirm("Install " + name,
                            "No Wii U USB storage was found. Install " + mb(total) + " to console memory?")) {
        return;
    }

    const std::string rel = FOLDER + "/" + id, folder = SD + rel;
    mkdir((SD + FOLDER).c_str(), 0777);
    mkdir(folder.c_str(), 0777);
    uint64_t have = 0;
    for (auto &f : files) {
        struct stat st {};
        if (stat((folder + "/" + f[0]).c_str(), &st) == 0) have += st.st_size;
    }
    const uint64_t needed = total - std::min(have, total);
    if (console::freeSpace(SD) < needed) throw Error("The SD card needs " + mb(needed) + " of free space for this game.");

    ui::allowHome(false);
    OSTime started = 0;
    uint64_t startedAt = 0;
    for (auto &f : files) {
        uint64_t size = strtoull(f[1].c_str(), nullptr, 10);
        server.download("/jobs/" + id + "/files/" + encodePath(f[0]), folder + "/" + f[0], size, f[2],
                        [&](uint64_t now, uint64_t) {
                            uint64_t at = done + now;
                            if (!started || at < startedAt) {
                                started = OSGetTime();
                                startedAt = at;
                            }
                            uint64_t seconds = OSTicksToSeconds(OSGetTime() - started);
                            std::string text = name + "\n" + mb(at) + " of " + mb(total);
                            if (seconds > 5) text += "    " + mb((at - startedAt) / seconds) + "/s";
                            return ui::progress("Downloading", text + "\nYou can stop and continue later.", at, total);
                        });
        done += size;
    }
    console::install(rel, usb, name);
    console::removeFolder(folder);
    ui::allowHome(true);
    try {
        server.remove("/jobs/" + id);
    } catch (const Error &) {
        // The game is installed; a leftover package can be removed in Home Assistant.
    }
    ui::message("Installed", name + " is ready on the Wii U Menu.");
}

void watchJob(const std::string &id) {
    while (ui::running()) {
        Rows r = server.get("/jobs/" + id);
        if (r.empty() || r[0].size() < 6) throw Error("The server sent an unexpected answer.");
        const auto &j = r[0];
        if (j[1] == "ready") return installJob(id, j[4]);
        if (j[1] == "failed") throw Error(j[5]);
        uint64_t percent = strtoull(j[2].c_str(), nullptr, 10);
        std::string text = j[4] + "\n" + j[5] + "\n\nThis runs on your server. You can press B and come back later.";
        const OSTime next = OSGetTime() + OSSecondsToTicks(3);
        while (OSGetTime() < next)
            if (!ui::progress("Preparing", text, percent, 100)) return;
    }
}

void chooseGame() {
    Rows games = server.get("/games"), modes = server.get("/modes");
    if (games.empty())
        return ui::message("Library", "There are no games yet. Add your disc dumps on the WiiBeam page in Home Assistant.");
    ui::Lines names, modeNames;
    int start = 0;
    for (auto &g : games) {
        if (g.size() < 4) throw Error("The server sent an unexpected answer.");
        names.push_back(g[3]);
    }
    for (auto &m : modes) {
        if (m.size() < 3) throw Error("The server sent an unexpected answer.");
        if (m[1] == "1") start = (int) modeNames.size();
        modeNames.push_back(m[2]);
    }
    int at = 0;
    while ((at = ui::menu("Library", names, at)) >= 0) {
        int mode = ui::menu("How should the GamePad work?", modeNames, start);
        if (mode < 0) continue;
        Rows job = server.post("/jobs", "{\"game\":" + jsonText(games[at][0]) + ",\"mode\":" + jsonText(modes[mode][0]) + "}");
        if (job.empty()) throw Error("The server sent an unexpected answer.");
        return watchJob(job[0][0]);
    }
}

void showJobs() {
    Rows jobs = server.get("/jobs");
    if (jobs.empty()) return ui::message("Conversions", "Nothing has been converted yet.");
    ui::Lines names;
    for (auto &j : jobs) {
        if (j.size() < 6) throw Error("The server sent an unexpected answer.");
        names.push_back((j[1] == "running" ? j[2] + "%" : j[1]) + "  " + j[4]);
    }
    int at = ui::menu("Conversions", names);
    if (at >= 0) watchJob(jobs[at][0]);
}

void mainMenu() {
    int at = 0;
    while (ui::running()) {
        at = std::max(ui::menu("Main menu", {"Library", "Conversions and downloads", "Run setup again"}, at, ""), 0);
        if (!ui::running()) return;
        if (at == 0) attempt("Library", chooseGame);
        if (at == 1) attempt("Conversions", showJobs);
        if (at == 2) runSetup();
    }
}
} // namespace

int main() {
    ui::init();
    IMDisableAPD(); // long downloads must not be cut off by automatic power-down
    if (attempt("WiiBeam", [] { Server::init(); })) {
        console::init();
        bool ready = loadSettings() && finishSetup();
        while (ui::running() && !ready) {
            int c = ui::menu("Welcome", {"Start setup", "Try the saved server again"}, 0, "");
            if (c == 0) ready = runSetup();
            if (c == 1) {
                if (server.token.empty()) ui::message("Setup needed", "Connect this Wii U to your server first.");
                else ready = finishSetup();
            }
        }
        mainMenu();
        console::cleanup();
        Server::cleanup();
    }
    IMEnableAPD();
    ui::shutdown();
    return 0;
}
