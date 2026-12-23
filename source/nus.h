#pragma once
#include "crypto.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Downloads encrypted Wii U titles directly from Nintendo's Update Server (NUS) using a user-supplied title list
// on the SD card (wiibeam/nus.txt: titleId|titleKey|Name). No Nintendo title keys are bundled.
namespace nus {
struct Entry {
    std::string titleId;  // 16 hex chars, uppercase
    std::string titleKey; // optional 32 hex chars (needed if cetk is not hosted on NUS)
    std::string name;     // display name
    std::string region;   // optional region (e.g. "USA", "EUR", "JPN")
    std::string genre;    // optional genre
    std::string art;      // optional GameTDB id (6 chars, e.g. "AMKE01") for box art
    std::string desc;     // optional description shown on the game page
};

std::vector<Entry> loadList(const std::string &path);
// The total download size of a title in bytes (sum of the TMD's content sizes), or 0 if it cannot be determined.
uint64_t fetchSize(const std::string &titleId, const std::function<bool()> &proceed);
bool saveList(const std::string &path, const std::vector<Entry> &entries);
bool validTitleId(const std::string &s);
bool validTitleKey(const std::string &s);

// Downloads the WUP package into `outputFolder` (must exist and be empty).
void fetchTitle(const Entry &entry, const std::string &outputFolder, const Key &wiiuCommon,
                const std::function<void(const std::string &stage, uint64_t done, uint64_t total)> &progress,
                const std::function<bool()> &proceed);

// Downloads a Wii VC title from NUS and unpacks it, decrypted, into `baseFolder` as the code/content/meta tree a
// base title needs (fw.img, htk.bin, app.xml, meta.xml, ...). The title's own embedded Wii disc (.nfs) is skipped,
// so contents that hold only the disc are never downloaded. `baseFolder` must exist and be empty.
void fetchBase(const Entry &entry, const std::string &baseFolder, const Key &wiiuCommon,
               const std::function<void(const std::string &stage, uint64_t done, uint64_t total)> &progress,
               const std::function<bool()> &proceed);
} // namespace nus
