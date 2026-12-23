#pragma once
#include "crypto.h"
#include "error.h"
#include <string>
#include <vector>

// Everything that touches the Wii U itself: installed titles, keys and installing.
namespace console {
struct Title {
    std::string folder;   // readable path, e.g. "storage_usb:/usr/title/00050000/10179b00"
    std::string name;
    std::string device;   // "USB" or "NAND"
    bool injected = false; // true for 00050002 injected titles (prefer official 00050000 Wii VC titles)
    std::string rawPath;  // e.g. "/vol/storage_usb01/usr/title/00050000/10179b00"
    uint64_t titleId = 0;
    std::string kind;     // "Wii VC", "Wii Inject", "Wii U", "Update", "DLC"
};

void init();
void cleanup();
bool signaturePatches();
bool usbAttached();
std::vector<Title> wiiTitles();       // installed Wii titles that can serve as the base
std::vector<Title> installedTitles(); // installed Wii & Wii U games/updates/DLC
void uninstallTitle(const Title &t);  // permanently removes an installed title from USB/NAND
struct Keys {
    Key wii, wiiu; // the same on every console. They are only kept in memory.
};
Keys keys();
uint64_t freeSpace(const std::string &folder); // UINT64_MAX if unknown
// Free and total bytes on the SD card. wut's statvfs() does not cover the SD card, so this asks the file system
// directly. Can take a moment on a large card. Returns false if the card could not be measured.
bool sdSpace(uint64_t &free, uint64_t &total);
void install(const std::string &folderOnSd, bool usb, const std::string &name);
void removeFolder(const std::string &folder);
} // namespace console
