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
    return {{base, "Example Wii Title", "USB", false, "/vol/storage_usb01/usr/title/00050000/10179b00", 0x0005000010179B00ULL, "Wii VC"},
            {base, "Another Wii Title", "NAND", true, "/vol/storage_mlc01/usr/title/00050002/43883200", 0x0005000243883200ULL, "Wii Inject"}};
}

std::vector<Title> installedTitles() { return wiiTitles(); }
void uninstallTitle(const Title &) {}

Keys keys() { return {}; }

uint64_t freeSpace(const std::string &) { return 12000000000; }
bool sdSpace(uint64_t &free, uint64_t &total) {
    free = 12000000000;
    total = 15931539456; // a typical "16 GB" card
    return true;
}

void install(const std::string &folder, bool, const std::string &name) {
    for (const char *f : {"title.tmd", "title.tik", "title.cert", "00000000.app"})
        if (!std::filesystem::exists("fs:/vol/external01/" + folder + "/" + f)) throw Error(std::string("No ") + f);
    for (int i = 0; i <= 100; i++) {
        ui::report(name, i, 100, 2);
        SDL_Delay(20);
    }
}

void removeFolder(const std::string &folder) { std::filesystem::remove_all(folder); }
} // namespace console
