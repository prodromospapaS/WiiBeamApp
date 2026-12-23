#pragma once
#include "error.h"
#include <cstdint>
#include <functional>
#include <string>

// Downloads small public files: covers, artwork and game descriptions. Nothing here is needed to convert a game.
namespace net {
void init();
void cleanup();
// Returns an empty string if the file does not exist. Throws Error if there is no connection and Stopped if
// `proceed` returns false.
std::string fetch(const std::string &url, const std::function<bool()> &proceed);
} // namespace net
