#pragma once
#include "crypto.h"
#include "error.h"
#include <string>
#include <vector>

// Everything that touches the Wii U itself: installed titles, keys and installing.
namespace console {
struct Title {
    std::string folder; // readable path, e.g. "storage_usb:/usr/title/00050000/10179b00"
    std::string name;
    std::string device; // "USB" or "NAND"
};

void init();
void cleanup();
bool signaturePatches();
bool usbAttached();
std::vector<Title> wiiTitles(); // installed Wii titles that can serve as the base
struct Keys {
    Key wii, wiiu; // the same on every console. They are only kept in memory.
};
Keys keys();
uint64_t freeSpace(const std::string &folder);
void install(const std::string &folderOnSd, bool usb, const std::string &name);
void removeFolder(const std::string &folder);
} // namespace console
