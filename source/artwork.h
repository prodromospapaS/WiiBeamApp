#pragma once
#include <functional>
#include <string>
#include <utility>
#include <vector>

// The picture on the Wii U Menu and the two boot screens of a game.
namespace artwork {
struct Pictures { // PNG data, empty if there is none
    std::string icon, tv, cover;
};
std::string fetchCover(const std::string &gameId, const std::function<bool()> &proceed);
// Box art for a Wii U title, from GameTDB, by its 6-character or 4-character GameTDB id (e.g. "AMKE01" or "WDKE").
std::string fetchCoverWiiU(const std::string &gameTdbId, const std::function<bool()> &proceed);
// Fallback 128x128 TGA icon from Nintendo's IDBE service by 16-hex-char Title ID. Empty if unavailable.
std::string fetchIconWiiU(const std::string &titleId, const std::function<bool()> &proceed);
// Loads the compact IGDB screenshot index JSON (used as Tier 1 before Libretro fallback). Thread-safe.
bool loadScreenshotIndex(const std::string &jsonText);
// True once a non-empty screenshot index has been loaded.
bool hasScreenshotIndex();
// Gameplay screenshots: Tier 1 IGDB index (JPG), falling back to Tier 2 Libretro (PNG). Returns image blobs.
std::vector<std::string> fetchScreenshots(const std::string &title, const std::string &region, bool isWiiU,
                                          const std::function<bool()> &proceed);
// Artwork made for Wii U channels. `cover` stays empty.
Pictures fetch(const std::string &gameId, const std::function<bool()> &proceed);
// Returns the files for the meta folder. Falls back to the cover, then to the title. Main thread only.
std::vector<std::pair<std::string, std::string>> compose(const Pictures &p, const std::string &title);
} // namespace artwork
