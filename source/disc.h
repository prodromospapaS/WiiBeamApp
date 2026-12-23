#pragma once
#include "crypto.h"
#include "pool.h"
#include <memory>
#include <string>
#include <vector>

// Reads Wii disc dumps: ISO and WBFS (also split into parts for FAT32), RVZ and uncompressed or Zstandard WIA.
constexpr uint32_t SECTOR = 0x8000;       // one encrypted unit on the disc
constexpr uint32_t SECTOR_DATA = 0x7C00;  // what is left of it without its hashes
constexpr uint32_t GROUP = 64;            // sectors that are hashed together
constexpr uint32_t PARTITION_HEADER = 0x20000;

struct DiscInfo {
    std::string id, title;
};
bool isDiscFile(const std::string &name);
DiscInfo readDiscInfo(const std::string &path); // throws Error if it is not a Wii disc

// A file that may continue in .wbf1, .wbf2, ... or .is1, .is2, ...
class PartFile {
public:
    explicit PartFile(const std::string &path);
    ~PartFile();
    PartFile(const PartFile &) = delete;
    void read(uint64_t offset, void *out, size_t size);
    uint64_t size() const { return total; }

private:
    struct Part {
        int fd;
        uint64_t start, size, position;
    };
    std::vector<Part> parts;
    uint64_t total = 0;
};

// One group of sectors on its way through the converter.
struct SectorGroup {
    struct Exception {
        uint32_t offset; // among the hashes of the group
        Sha1 hash;
    };
    uint32_t index = 0;
    uint64_t wanted = 0; // bit n: sector n is used by the game
    Buffer data = buffer(GROUP * SECTOR);
    std::vector<Exception> exceptions;
};

class Disc {
public:
    static std::unique_ptr<Disc> open(const std::string &path, const Key &wiiCommonKey);
    virtual ~Disc() = default;

    // Anything outside the encrypted game data.
    virtual void raw(uint64_t offset, uint8_t *out, size_t size) = 0;
    // Reads g.wanted sectors from the file. Slow storage, so this runs on its own thread.
    virtual void load(SectorGroup &g) = 0;
    // Turns what load() read into decrypted sectors with their hashes.
    virtual void finish(SectorGroup &g, Pool &pool) = 0;

    // Reads game data, not counting hashes.
    void data(uint64_t offset, uint8_t *out, size_t size, Pool &pool);
    // One flag per sector of game data: true if a file or the system area uses it.
    std::vector<bool> usedSectors(Pool &pool);

    uint64_t partition = 0;     // where the game partition starts on the disc
    uint32_t sectors = 0;       // of game data
    std::vector<uint8_t> header; // PARTITION_HEADER bytes
    std::string id;

protected:
    void readLayout();

private:
    std::unique_ptr<SectorGroup> cache;
};
