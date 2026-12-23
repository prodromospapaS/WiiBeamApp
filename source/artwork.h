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
// Box art for a Wii U title, from GameTDB, by its 6-character GameTDB id (e.g. "AMKE01"). Empty if there is none.
std::string fetchCoverWiiU(const std::string &gameTdbId, const std::function<bool()> &proceed);
// Artwork made for Wii U channels. `cover` stays empty.
Pictures fetch(const std::string &gameId, const std::function<bool()> &proceed);
// Returns the files for the meta folder. Falls back to the cover, then to the title. Main thread only.
std::vector<std::pair<std::string, std::string>> compose(const Pictures &p, const std::string &title);
} // namespace artwork
