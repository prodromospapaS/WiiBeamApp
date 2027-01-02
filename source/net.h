#pragma once
#include "error.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Downloads public files: covers, artwork and game descriptions (small, kept in memory), and whole game archives
// from Archive.org (streamed to the SD card, resumable, several connections at once). Nothing here is needed to
// convert a game that is already on the card.
namespace net {

// Thrown when a server answers with a sign-in or permission page instead of the file (HTTP 401/403 or an HTML body).
struct AuthError : Error {
    using Error::Error;
};

void init();
void cleanup();
// Waits briefly for the console's async Wi-Fi connection to come up at startup so the first requests don't fail/hang.
void waitConnected(int maxMs = 4000, const std::function<bool()> &proceed = {});

// Returns an empty string if the file does not exist. Throws Error if there is no connection and Stopped if
// `proceed` returns false.
std::string fetch(const std::string &url, const std::function<bool()> &proceed);

// Sends a form POST and returns the reply body. `headers` are extra request headers like "Cookie: a=b".
std::string post(const std::string &url, const std::vector<std::pair<std::string, std::string>> &fields,
                 const std::vector<std::string> &headers, const std::function<bool()> &proceed);

// FAT32 on the Wii U SD card holds at most 4 GiB per file, so large downloads (e.g. dual-layer Wii .zip archives)
// are split across contiguous parts: `path`, `path.1`, `path.2`, ...
constexpr uint64_t SPLIT_PART_SIZE = 0xFFFF8000ull; // 4 GiB less 32 KiB
constexpr int MAX_SPLIT_PARTS = 16;
std::string splitPartName(const std::string &path, int index);
uint64_t splitSize(const std::string &path);
void removeSplit(const std::string &path);

// Streams `url` to `destPath` (splitting into `destPath`, `destPath.1`, ... when larger than SPLIT_PART_SIZE),
// resuming a half-finished `destPath.part` (and any `destPath.part.N`) if present. `size` is the expected
// length (0 if unknown). `headers` are extra request headers (for sign-in cookies or keys). Uses up to
// `connections` parallel ranges when the server and size allow, and falls back to one stream otherwise.
// `progress(done, total)` is called as bytes arrive. Throws AuthError if the server wants a sign-in, Error on other
// failures, and Stopped if `proceed` returns false.
void download(const std::string &url, const std::string &destPath, uint64_t size, const std::vector<std::string> &headers,
              const std::function<void(uint64_t done, uint64_t total)> &progress, const std::function<bool()> &proceed,
              int connections = 4);

} // namespace net
