#pragma once
#include "crypto.h"
#include "pool.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Writes an installable Wii U package. The layout follows NUSPacker, which many installed games were made with.
struct PackageFile {
    std::string path; // such as "code/fw.img"
    uint64_t size = 0;
    // Called from the first byte to the last, in pieces that add up to `size`.
    std::function<void(uint8_t *out, size_t size)> read;
};

struct TitleInfo {
    uint64_t titleId = 0, osVersion = 0;
    uint32_t appType = 0;
    uint16_t groupId = 0, version = 0;
};

class Packager {
public:
    // Files are stored in the order given.
    Packager(std::vector<PackageFile> files, const TitleInfo &info, const Key &wiiuCommonKey);
    uint64_t size() const; // of the finished package
    // `progress` receives bytes written and returns false to stop. title.tmd is written last.
    void write(const std::string &folder, Pool &pool, const std::function<bool(uint64_t)> &progress);

private:
    struct Content {
        bool hashed;
        uint32_t group;
        uint64_t parent;
        uint16_t flags;
        std::vector<int> files;
        uint64_t length = 0, stored = 0; // before and after encryption
        Sha1 hash{};
        uint32_t blocks() const { return (uint32_t) (length / 0xFC00) + 1; }
    };
    struct Reader;
    void assign();
    std::string fileTable() const;
    void writePlain(const std::string &folder, int id);
    void writeHashed(const std::string &folder, int id, Pool &pool, const std::function<bool(uint64_t)> &progress);

    std::vector<PackageFile> files;
    std::vector<int> contentOf;
    std::vector<uint64_t> offsetOf;
    std::vector<Content> contents;
    TitleInfo info;
    Key common;
    uint64_t written = 0;
};
