#pragma once
#include "error.h"
#include <cstdint>
#include <functional>
#include <string>

// Pulls the disc image out of a downloaded Redump .zip. The archive holds one game as a single .iso, .wbfs, .rvz or
// .wia; it is written out next to the archive, streamed so the multi-gigabyte image never sits in memory.
namespace zip {

// Extracts the first disc image found in `zipPath` to `destStem` plus the image's own extension (for example
// "<downloads>/RSPE01" -> "<downloads>/RSPE01.iso"), split into FAT32-sized parts (.iso, .is1, ...; see disc.h).
// Returns the path of the first part. `progress(done, total)` counts uncompressed bytes; throws Error on a broken
// archive and Stopped if `proceed` returns false.
std::string extractDisc(const std::string &zipPath, const std::string &destStem,
                        const std::function<void(uint64_t done, uint64_t total)> &progress,
                        const std::function<bool()> &proceed);

} // namespace zip
