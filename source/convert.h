#pragma once
#include "crypto.h"
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// Turns a Wii disc dump into a package the Wii U can install, in one pass from the SD card to the SD card.
struct ControllerMode {
    const char *key, *label;
};
extern const std::vector<ControllerMode> MODES; // real Wii Remotes keep working in every mode

struct Conversion {
    std::string disc;   // path of the dump
    std::string title;  // shown on the Wii U Menu
    std::string mode;   // key of a ControllerMode
    std::string base;   // folder with the code, content and meta folders of a Wii title
    std::string output; // an empty folder
    std::string logPath; // optional diagnostic log path
    Key wiiCommon{}, wiiuCommon{};
    // Replacements for files in meta/, such as {"iconTex.tga", data}
    std::vector<std::pair<std::string, std::string>> artwork;
    // Called once before writing. Throw to stop, for example if there is not enough space.
    std::function<void(uint64_t packageSize)> planned;
    std::function<bool(uint64_t done, uint64_t total)> progress; // return false to stop
};
void convert(const Conversion &c);

// The same title ID for the same game every time, so installing it again replaces it.
uint64_t titleIdFor(const std::string &gameId);
