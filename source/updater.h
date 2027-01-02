#pragma once
#include <cstdint>
#include <functional>
#include <string>

// Checks GitHub Releases for a newer WiiBeam .wuhb and installs it safely onto the SD card.
namespace updater {

struct Release {
    std::string tag;         // e.g. "v0.7.4"
    std::string version;     // e.g. "0.7.4"
    std::string name;        // release title
    std::string notes;       // short summary from release body
    std::string downloadUrl; // direct .wuhb asset URL
    uint64_t size = 0;       // expected asset size in bytes (0 if unknown)
};

// Returns true if `remote` is a strictly higher semantic version than `current` (e.g. "0.7.4" > "0.7.3").
bool isNewer(const std::string &remote, const std::string &current);

// Queries GitHub's latest release endpoint for prodromospapaS/WiiBeamApp. Throws Error on failure, Stopped if cancelled.
Release checkLatest(const std::function<bool()> &proceed);

// Path on the SD card where WiiBeam's .wuhb lives (prefers the existing install path).
std::string wuhbPath();

// Removes any leftover .wuhb.old / .wuhb.new files from a previous self-update.
void cleanupOld();

// Downloads `rel.downloadUrl` to a temporary file, verifies its WUHB header and size, and swaps it into place.
// Throws Error on failure and Stopped if `proceed` returns false.
void downloadAndInstall(const Release &rel, const std::function<void(uint64_t done, uint64_t total)> &progress,
                        const std::function<bool()> &proceed);

} // namespace updater
