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

// Returns an empty string if the file does not exist. Throws Error if there is no connection and Stopped if
// `proceed` returns false.
std::string fetch(const std::string &url, const std::function<bool()> &proceed);

// Sends a form POST and returns the reply body. `headers` are extra request headers like "Cookie: a=b".
std::string post(const std::string &url, const std::vector<std::pair<std::string, std::string>> &fields,
                 const std::vector<std::string> &headers, const std::function<bool()> &proceed);

// Streams `url` to `destPath`, resuming a half-finished `destPath.part` if one is there. `size` is the expected
// length (0 if unknown). `headers` are extra request headers (for sign-in cookies or keys). Uses up to
// `connections` parallel ranges when the server and size allow, and falls back to one stream otherwise.
// `progress(done, total)` is called as bytes arrive. Throws AuthError if the server wants a sign-in, Error on other
// failures, and Stopped if `proceed` returns false.
void download(const std::string &url, const std::string &destPath, uint64_t size, const std::vector<std::string> &headers,
              const std::function<void(uint64_t done, uint64_t total)> &progress, const std::function<bool()> &proceed,
              int connections = 4);

} // namespace net
