// A pretend Wii U for the preview: made-up installed titles, no real keys and an install that only counts.
#include "../source/console.h"
#include "../source/ui.h"
#include <SDL.h>
#include <cstdlib>
#include <filesystem>

namespace console {
void init() {}
void cleanup() {}
bool signaturePatches() { return true; }
bool usbAttached() { return true; }

std::vector<Title> wiiTitles() {
    std::string base = getenv("PREVIEW_BASE");
    return {{base, "Example Wii Title", "USB"}, {base, "Another Wii Title", "NAND"}};
}

std::string keysJson() { return "{\"wii_common\":\"preview\",\"wiiu_common\":\"preview\"}"; }

void uploadBase(Server &server, const Title &title) {
    server.post("/base");
    for (auto &e : std::filesystem::recursive_directory_iterator(title.folder)) {
        if (!e.is_regular_file()) continue;
        std::string name = std::filesystem::relative(e.path(), title.folder).string();
        server.upload("/base/" + encodePath(name), e.path().string(), e.file_size(), [&](uint64_t now, uint64_t total) {
            ui::report(title.name + "\n" + name, now, total);
            return !ui::cancelled();
        });
    }
    server.post("/base-finish");
}

uint64_t freeSpace(const std::string &) { return UINT64_MAX; }

void install(const std::string &, bool, const std::string &name) {
    for (int i = 0; i <= 100; i++) {
        ui::report(name, i, 100);
        SDL_Delay(20);
    }
}

void removeFolder(const std::string &folder) { std::filesystem::remove_all(folder); }
} // namespace console
