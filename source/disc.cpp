#include "disc.h"
#include "error.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

static_assert(sizeof(off_t) == 8, "discs are larger than 2 GB");

namespace {
constexpr uint32_t WII_MAGIC = 0x5D1C9EA3;
const char *DAMAGED = "The disc dump is damaged or incomplete.";

std::string extension(const std::string &path) {
    size_t dot = path.rfind('.');
    std::string e = dot == std::string::npos ? "" : path.substr(dot);
    for (char &c : e) c = (char) tolower(c);
    return e;
}

DiscInfo parseHeader(const uint8_t *h) {
    if (be32(h + 0x18) != WII_MAGIC) throw Error("This is not a Wii disc image.");
    DiscInfo d;
    d.id.assign((const char *) h, 6);
    for (unsigned char c : d.id)
        if (!isalnum(c)) throw Error("The disc has an invalid game ID.");
    d.title.assign((const char *) h + 0x20, strnlen((const char *) h + 0x20, 0x40));
    return d;
}

// -- ISO and WBFS --------------------------------------------------------------

class PlainDisc : public Disc {
public:
    PlainDisc(const std::string &path, const Key &common) : file(path) {
        uint8_t head[16];
        file.read(0, head, sizeof head);
        if (!memcmp(head, "WBFS", 4)) {
            const uint32_t hd = head[8], shift = head[9];
            if (hd < 9 || hd > 14 || shift < 15 || shift > 27) throw Error("This WBFS file has an unsupported layout.");
            blockShift = shift;
            const uint32_t count = (uint32_t) ((143432ULL * 2 * SECTOR + (1ULL << shift) - 1) >> shift);
            std::vector<uint8_t> table(count * 2);
            file.read((1ULL << hd) + 0x100, table.data(), table.size());
            for (uint32_t i = 0; i < count; i++) blocks.push_back(be16(&table[i * 2]));
        }
        readLayout();
        const uint8_t *t = header.data();
        if (t[0x1F1])
            throw Error("This disc uses the Korean key, which the console does not provide. Convert the dump to RVZ in "
                        "Dolphin and try again.");
        uint8_t iv[16]{};
        memcpy(iv, t + 0x1DC, 8);
        Key key;
        Aes(common.data()).decrypt(iv, t + 0x1BF, key.data(), 16);
        aes = std::make_unique<Aes>(key.data());
    }

    void raw(uint64_t offset, uint8_t *out, size_t size) override {
        if (blocks.empty()) return file.read(offset, out, size);
        const uint64_t blockSize = 1ULL << blockShift;
        while (size) {
            const uint64_t in = offset & (blockSize - 1);
            const size_t n = (size_t) std::min<uint64_t>(size, blockSize - in);
            const uint64_t at = offset >> blockShift;
            if (at < blocks.size() && blocks[at]) file.read(((uint64_t) blocks[at] << blockShift) + in, out, n);
            else memset(out, 0, n);
            offset += n;
            out += n;
            size -= n;
        }
    }

    void load(SectorGroup &g) override {
        const uint64_t start = partition + PARTITION_HEADER + (uint64_t) g.index * GROUP * SECTOR;
        for (uint32_t a = 0; a < GROUP; a++) {
            if (!(g.wanted >> a & 1)) continue;
            uint32_t b = a;
            while (b < GROUP && (g.wanted >> b & 1)) b++;
            raw(start + (uint64_t) a * SECTOR, &g.data[a * SECTOR], (b - a) * SECTOR);
            a = b;
        }
    }

    void finish(SectorGroup &g, Pool &pool) override {
        pool.run(GROUP, [&](int n) {
            if (!(g.wanted >> n & 1)) return;
            uint8_t *s = &g.data[n * SECTOR], iv[16];
            memcpy(iv, s + 0x3D0, 16);
            aes->decrypt(iv, s + 0x400, s + 0x400, SECTOR_DATA);
            const uint8_t zero[16]{};
            aes->decrypt(zero, s, s, 0x400);
        });
    }

private:
    PartFile file;
    uint32_t blockShift = 0;
    std::vector<uint16_t> blocks;
    std::unique_ptr<Aes> aes;
};

// -- RVZ and WIA ---------------------------------------------------------------

// Discs are padded with the output of this random number generator, which RVZ stores as just its seed.
class Junk {
public:
    Junk(const uint8_t *seed, uint32_t skip) {
        for (int i = 0; i < 17; i++) w[i] = be32(seed + i * 4);
        for (int i = 17; i < 521; i++) w[i] = w[i - 17] << 23 ^ w[i - 16] >> 9 ^ w[i - 1];
        for (int i = 0; i < 4; i++) forward();
        for (; skip >= sizeof out; skip -= sizeof out) forward();
        fill();
        at = skip;
    }
    void write(uint8_t *to, size_t size) {
        while (size) {
            if (at == sizeof out) {
                forward();
                fill();
                at = 0;
            }
            const size_t n = std::min(size, sizeof out - at);
            memcpy(to, reinterpret_cast<uint8_t *>(out) + at, n);
            at += n;
            to += n;
            size -= n;
        }
    }

private:
    void forward() {
        for (int i = 0; i < 32; i++) w[i] ^= w[i + 521 - 32];
        for (int i = 32; i < 521; i++) w[i] ^= w[i - 32];
    }
    void fill() {
        for (int i = 0; i < 521; i++) put32(&out[i], (w[i] & 0xFF00FFFF) | (w[i] >> 2 & 0x00FF0000));
    }
    uint32_t w[521], out[521];
    size_t at;
};

class PackedDisc : public Disc {
public:
    explicit PackedDisc(const std::string &path) : file(path), zstd(ZSTD_createDCtx()) {
        if (!zstd) throw Error("The console is out of memory.");
        uint8_t h[0x48 + 0xDC];
        file.read(0, h, sizeof h);
        rvz = !memcmp(h, "RVZ\1", 4);
        const uint8_t *d = h + 0x48;
        method = be32(d + 4);
        chunk = be32(d + 0xC);
        memcpy(discHead, d + 0x10, sizeof discHead);
        if (method != 0 && method != 5)
            throw Error("This file uses a compression that is not supported. Convert it to RVZ with Zstandard in Dolphin.");
        if (chunk < SECTOR || chunk % SECTOR || chunk > 32 * 1024 * 1024 || (chunk < GROUP * SECTOR && (chunk & (chunk - 1))) ||
            (chunk > GROUP * SECTOR && chunk % (GROUP * SECTOR)))
            throw Error(DAMAGED);
        const uint32_t partCount = be32(d + 0x90), partSize = be32(d + 0x94);
        const uint32_t rawCount = be32(d + 0xB4), groupCount = be32(d + 0xC4), entry = rvz ? 12 : 8;
        if (partSize < 0x30 || partSize > 0x1000 || partCount > 64 || rawCount > 4096 || groupCount > 1 << 20) throw Error(DAMAGED);
        std::vector<uint8_t> parts(partCount * partSize);
        file.read(be64(d + 0x98), parts.data(), parts.size());
        const auto raws = table(be64(d + 0xB8), be32(d + 0xC0), rawCount * 0x18);
        const auto list = table(be64(d + 0xC8), be32(d + 0xD0), groupCount * entry);
        for (uint32_t i = 0; i < rawCount; i++) {
            const uint8_t *r = &raws[i * 0x18];
            const uint64_t offset = be64(r), start = offset / SECTOR * SECTOR;
            regions.push_back({start, be64(r + 8) + (offset - start), be32(r + 16), be32(r + 20)});
        }
        for (uint32_t i = 0; i < groupCount; i++) {
            const uint8_t *g = &list[i * entry];
            uint32_t size = be32(g + 4);
            const bool compressed = rvz ? size >> 31 : method != 0;
            if (rvz) size &= 0x7FFFFFFF;
            chunks.push_back({(uint64_t) be32(g) * 4, size, rvz ? be32(g + 8) : 0, compressed});
        }
        readLayout();
        const uint32_t first = (uint32_t) ((partition + PARTITION_HEADER) / SECTOR);
        for (uint32_t i = 0; i < partCount; i++) {
            const uint8_t *p = &parts[i * partSize];
            if (be32(p + 0x10) != first) continue;
            for (int n = 0; n < 2; n++) {
                const uint8_t *s = p + 0x10 + n * 16;
                if (be32(s + 4)) segments.push_back({be32(s) - first, be32(s + 4), be32(s + 8), be32(s + 12)});
            }
        }
        if (segments.empty()) throw Error(DAMAGED);
    }
    ~PackedDisc() override { ZSTD_freeDCtx(zstd); }

    void raw(uint64_t offset, uint8_t *out, size_t size) override {
        while (size) {
            size_t n = 0;
            if (offset < sizeof discHead) {
                n = std::min<size_t>(size, sizeof discHead - (size_t) offset);
                memcpy(out, discHead + offset, n);
            } else {
                for (auto &r : regions) {
                    if (offset < r.start || offset >= r.start + r.size) continue;
                    const uint32_t index = (uint32_t) ((offset - r.start) / chunk);
                    if (index >= r.count) throw Error(DAMAGED);
                    const uint64_t start = r.start + (uint64_t) index * chunk;
                    const size_t length = (size_t) std::min<uint64_t>(chunk, r.start + r.size - start);
                    decode(r.first + index, length, 0, start);
                    n = std::min<size_t>(size, length - (size_t) (offset - start));
                    memcpy(out, &decoded[offset - start], n);
                    break;
                }
                if (!n) throw Error(DAMAGED);
            }
            offset += n;
            out += n;
            size -= n;
        }
    }

    // Hashes cover the whole group, so all of it is needed even if the game uses one sector.
    void load(SectorGroup &g) override {
        g.exceptions.clear();
        const uint32_t base = g.index * GROUP, per = chunk / SECTOR;
        for (uint32_t n = 0; n < GROUP;) {
            const uint32_t at = base + n;
            const Segment *s = nullptr;
            for (auto &x : segments)
                if (at >= x.first && at < x.first + x.sectors) s = &x;
            if (!s) {
                memset(&g.data[n * SECTOR + 0x400], 0, SECTOR_DATA);
                n++;
                continue;
            }
            const uint32_t index = (at - s->first) / per, start = s->first + index * per;
            if (index >= s->count) throw Error(DAMAGED);
            const uint32_t length = std::min(per, s->first + s->sectors - start);
            decode(s->group + index, length * SECTOR_DATA, std::max(1u, per / GROUP), (uint64_t) start * SECTOR_DATA);
            const uint32_t listBase = per >= GROUP ? (at - start) / GROUP : 0;
            const uint32_t hashBase = per >= GROUP ? 0 : (start - base) * 0x400;
            for (auto &e : exceptions[listBase])
                if (hashBase + e.offset + 20 <= GROUP * 0x400) g.exceptions.push_back({hashBase + e.offset, e.hash});
            for (uint32_t i = at - start; i < length && n < GROUP; i++, n++)
                memcpy(&g.data[n * SECTOR + 0x400], &decoded[i * SECTOR_DATA], SECTOR_DATA);
        }
    }

    void finish(SectorGroup &g, Pool &pool) override {
        uint8_t *d = g.data.get();
        pool.run(GROUP, [&](int n) {
            uint8_t *s = d + n * SECTOR;
            memset(s, 0, 0x400);
            for (int i = 0; i < 31; i++) {
                const Sha1 h = sha1(s + 0x400 + i * 0x400, 0x400);
                memcpy(s + i * 20, h.data(), 20);
            }
        });
        for (int sub = 0; sub < 8; sub++) {
            uint8_t *first = d + sub * 8 * SECTOR;
            for (int i = 0; i < 8; i++) {
                const Sha1 h = sha1(first + i * SECTOR, 31 * 20);
                memcpy(first + 0x280 + i * 20, h.data(), 20);
            }
            for (int i = 1; i < 8; i++) memcpy(first + i * SECTOR + 0x280, first + 0x280, 160);
            const Sha1 h = sha1(first + 0x280, 160);
            memcpy(d + 0x340 + sub * 20, h.data(), 20);
        }
        for (uint32_t i = 1; i < GROUP; i++) memcpy(d + i * SECTOR + 0x340, d + 0x340, 160);
        for (auto &e : g.exceptions) // may run into the next sector's hashes, so copy byte by byte
            for (uint32_t i = 0; i < 20; i++) d[(e.offset + i) / 0x400 * SECTOR + (e.offset + i) % 0x400] = e.hash[i];
    }

private:
    struct Region {
        uint64_t start, size;
        uint32_t first, count;
    };
    struct Segment {
        uint32_t first, sectors, group, count;
    };
    struct Chunk {
        uint64_t offset;
        uint32_t size, packed;
        bool compressed;
    };

    size_t inflate(const uint8_t *in, size_t size, uint8_t *out, size_t room) {
        const size_t n = ZSTD_decompressDCtx(zstd, out, room, in, size);
        if (ZSTD_isError(n)) throw Error(DAMAGED);
        return n;
    }

    std::vector<uint8_t> table(uint64_t offset, uint32_t size, size_t expected) {
        if (size > 64 * 1024 * 1024) throw Error(DAMAGED);
        std::vector<uint8_t> in(size), out(expected);
        file.read(offset, in.data(), size);
        if (method == 0) {
            if (size < expected) throw Error(DAMAGED);
            in.resize(expected);
            return in;
        }
        if (inflate(in.data(), size, out.data(), expected) != expected) throw Error(DAMAGED);
        return out;
    }

    // Leaves `size` bytes in `decoded`. `position` is where they belong, which the padding depends on.
    void decode(uint32_t index, uint32_t size, uint32_t lists, uint64_t position) {
        if (index == current) return;
        if (index >= chunks.size()) throw Error(DAMAGED);
        current = UINT32_MAX;
        const Chunk &c = chunks[index];
        if (decodedRoom < size) decoded = buffer(decodedRoom = size);
        exceptions.assign(std::max(1u, lists), {});
        if (!c.size) {
            memset(decoded.get(), 0, size);
            current = index;
            return;
        }
        if (c.size > 2 * chunk + 0x100000) throw Error(DAMAGED);
        if (storedRoom < c.size) stored = buffer(storedRoom = c.size);
        file.read(c.offset, stored.get(), c.size);
        const uint8_t *in = stored.get(), *end = in + c.size;
        if (c.compressed) {
            if (c.packed > 2 * chunk) throw Error(DAMAGED);
            const size_t room = lists * 0x14000 + std::max(size, c.packed) + 64;
            if (unpackedRoom < room) unpacked = buffer(unpackedRoom = room);
            end = unpacked.get() + inflate(in, c.size, unpacked.get(), room);
            in = unpacked.get();
        }
        const uint8_t *begin = in;
        for (uint32_t l = 0; l < lists; l++) {
            if (end - in < 2) throw Error(DAMAGED);
            const uint32_t n = be16(in);
            in += 2;
            if ((size_t) (end - in) < n * 22) throw Error(DAMAGED);
            for (uint32_t i = 0; i < n; i++, in += 22) {
                SectorGroup::Exception e{be16(in), {}};
                memcpy(e.hash.data(), in + 2, 20);
                exceptions[l].push_back(e);
            }
        }
        if (lists && !c.compressed) in = begin + ((size_t) (in - begin) + 3) / 4 * 4;
        if (in > end) throw Error(DAMAGED);
        if (!c.packed) {
            if ((size_t) (end - in) < size) throw Error(DAMAGED);
            memcpy(decoded.get(), in, size);
        } else {
            for (uint32_t done = 0; done < size;) {
                if (end - in < 4) throw Error(DAMAGED);
                const uint32_t v = be32(in), n = v & 0x7FFFFFFF, stride = v >> 31 ? 68 : n;
                in += 4;
                if (!n || n > size - done || (size_t) (end - in) < stride) throw Error(DAMAGED);
                if (v >> 31) Junk(in, (uint32_t) ((position + done) % SECTOR)).write(&decoded[done], n);
                else memcpy(&decoded[done], in, n);
                in += stride;
                done += n;
            }
        }
        current = index;
    }

    PartFile file;
    ZSTD_DCtx *zstd;
    bool rvz;
    uint32_t method, chunk;
    uint8_t discHead[0x80];
    std::vector<Region> regions;
    std::vector<Segment> segments;
    std::vector<Chunk> chunks;
    Buffer decoded, stored, unpacked;
    size_t decodedRoom = 0, storedRoom = 0, unpackedRoom = 0;
    uint32_t current = UINT32_MAX;
    std::vector<std::vector<SectorGroup::Exception>> exceptions;
};
} // namespace

// -- Files ---------------------------------------------------------------------

std::string discPartName(const std::string &path, int index) {
    if (!index) return path;
    const std::string e = extension(path);
    if (e != ".wbfs" && e != ".iso") return "";
    return path.substr(0, path.size() - e.size()) + (e == ".iso" ? ".is" : ".wbf") + std::to_string(index);
}

void removeDisc(const std::string &path) {
    for (int i = 0; i < MAX_PARTS; i++) {
        const std::string name = discPartName(path, i);
        if (!name.empty()) remove(name.c_str());
    }
}

uint64_t discSize(const std::string &path) {
    uint64_t total = 0;
    for (int i = 0; i < MAX_PARTS; i++) {
        const std::string name = discPartName(path, i);
        struct stat st {};
        if (name.empty() || stat(name.c_str(), &st) != 0) break;
        total += (uint64_t) st.st_size;
    }
    return total;
}

PartFile::PartFile(const std::string &path) {
    for (int i = 0; i < MAX_PARTS; i++) {
        const std::string name = discPartName(path, i);
        if (name.empty()) break;
        const int fd = ::open(name.c_str(), O_RDONLY);
        if (fd < 0) {
            if (!i) throw Error("The disc dump could not be opened.");
            break;
        }
        struct stat st {};
        if (fstat(fd, &st) != 0) {
            close(fd);
            throw Error("The disc dump could not be opened.");
        }
        const uint64_t size = (uint64_t) st.st_size;
        parts.push_back({fd, total, size, 0});
        total += size;
    }
}

PartFile::~PartFile() {
    for (auto &p : parts) close(p.fd);
}

void PartFile::read(uint64_t offset, void *out, size_t size) {
    auto *to = static_cast<uint8_t *>(out);
    if (offset + size > total) throw Error(DAMAGED);
    for (auto &p : parts) {
        if (!size) return;
        if (offset < p.start || offset >= p.start + p.size) continue;
        const uint64_t at = offset - p.start;
        size_t left = (size_t) std::min<uint64_t>(size, p.size - at);
        if (p.position != at && lseek(p.fd, (off_t) at, SEEK_SET) < 0) throw Error("The SD card could not be read.");
        p.position = at;
        while (left) {
            const ssize_t n = ::read(p.fd, to, left);
            if (n <= 0) {
                p.position = UINT64_MAX;
                throw Error("The SD card could not be read.");
            }
            p.position += (uint64_t) n;
            offset += (uint64_t) n;
            to += n;
            left -= (size_t) n;
            size -= (size_t) n;
        }
    }
    if (size) throw Error(DAMAGED);
}

bool isDiscFile(const std::string &name) {
    if (name.empty() || name[0] == '.') return false;
    const std::string e = extension(name);
    return e == ".iso" || e == ".wbfs" || e == ".rvz" || e == ".wia";
}

DiscInfo readDiscInfo(const std::string &path) {
    PartFile f(path);
    uint8_t h[0x80], magic[16];
    f.read(0, magic, sizeof magic);
    uint64_t offset = 0;
    if (!memcmp(magic, "WBFS", 4)) offset = 1ULL << (magic[8] & 31);
    else if (!memcmp(magic, "RVZ\1", 4) || !memcmp(magic, "WIA\1", 4)) offset = 0x58;
    f.read(offset, h, sizeof h);
    return parseHeader(h);
}

// -- Any disc ------------------------------------------------------------------

std::unique_ptr<Disc> Disc::open(const std::string &path, const Key &common) {
    uint8_t magic[4];
    PartFile(path).read(0, magic, sizeof magic);
    if (!memcmp(magic, "RVZ\1", 4) || !memcmp(magic, "WIA\1", 4)) return std::make_unique<PackedDisc>(path);
    return std::make_unique<PlainDisc>(path, common);
}

void Disc::readLayout() {
    uint8_t h[0x80], groups[0x20];
    raw(0, h, sizeof h);
    id = parseHeader(h).id;
    raw(0x40000, groups, sizeof groups);
    for (int g = 0; g < 4; g++) {
        const uint32_t count = be32(groups + g * 8);
        const uint64_t offset = (uint64_t) be32(groups + g * 8 + 4) * 4;
        if (count > 64) throw Error("The disc's partition table is damaged.");
        for (uint32_t i = 0; i < count; i++) {
            uint8_t e[8];
            raw(offset + i * 8, e, sizeof e);
            const uint64_t at = (uint64_t) be32(e) * 4;
            if (be32(e + 4) == 0 && (!partition || at < partition)) partition = at;
        }
    }
    if (!partition) throw Error("The disc has no game partition.");
    header.resize(PARTITION_HEADER);
    raw(partition, header.data(), header.size());
    const uint64_t dataOffset = (uint64_t) be32(&header[0x2B8]) * 4, dataSize = (uint64_t) be32(&header[0x2BC]) * 4;
    if (partition % SECTOR || dataOffset != PARTITION_HEADER || !dataSize || dataSize % SECTOR || dataSize > 9ULL << 30)
        throw Error("The game partition has an unsupported layout.");
    sectors = (uint32_t) (dataSize / SECTOR);
}

void Disc::data(uint64_t offset, uint8_t *out, size_t size, Pool &pool) {
    if (offset + size > (uint64_t) sectors * SECTOR_DATA) throw Error(DAMAGED);
    while (size) {
        const uint32_t sector = (uint32_t) (offset / SECTOR_DATA), in = (uint32_t) (offset % SECTOR_DATA);
        const uint32_t group = sector / GROUP, n = sector % GROUP;
        if (!cache || cache->index != group || !(cache->wanted >> n & 1)) {
            if (!cache) cache = std::make_unique<SectorGroup>();
            const uint32_t last = (uint32_t) ((offset + size - 1) / SECTOR_DATA);
            cache->index = group;
            cache->wanted = 0;
            for (uint32_t i = n; i < GROUP && group * GROUP + i <= last; i++) cache->wanted |= 1ULL << i;
            load(*cache);
            finish(*cache, pool);
        }
        const size_t take = std::min<size_t>(size, SECTOR_DATA - in);
        memcpy(out, &cache->data[n * SECTOR + 0x400 + in], take);
        offset += take;
        out += take;
        size -= take;
    }
}

std::vector<bool> Disc::usedSectors(Pool &pool) {
    std::vector<bool> used(sectors);
    auto mark = [&](uint64_t offset, uint64_t size) {
        if (!size) return;
        const uint64_t last = (offset + size - 1) / SECTOR_DATA;
        if (last >= sectors) throw Error("The disc's file table points outside the disc. The dump may be damaged.");
        for (uint64_t i = offset / SECTOR_DATA; i <= last; i++) used[i] = true;
    };
    // Every sector carries hashes of its own data, so a wrong key or a bad dump shows up here.
    uint8_t first[0x440];
    data(0, first, sizeof first, pool);
    if (memcmp(sha1(&cache->data[0x400], 0x400).data(), &cache->data[0], 20))
        throw Error("The disc could not be decrypted. The dump may be damaged.");
    if (be32(first + 0x18) != WII_MAGIC) throw Error(DAMAGED);
    const uint64_t dol = (uint64_t) be32(first + 0x420) * 4, table = (uint64_t) be32(first + 0x424) * 4;
    const uint64_t tableSize = (uint64_t) be32(first + 0x428) * 4;
    if (tableSize < 12 || tableSize > 64 * 1024 * 1024) throw Error(DAMAGED);

    uint8_t loader[0x20];
    data(0x2440, loader, sizeof loader, pool);
    mark(0, 0x2460 + (uint64_t) be32(loader + 0x14) + be32(loader + 0x18));
    uint8_t sections[0x100];
    data(dol, sections, sizeof sections, pool);
    mark(dol, sizeof sections);
    for (int i = 0; i < 18; i++) mark(dol + be32(sections + i * 4), be32(sections + 0x90 + i * 4));
    mark(table, tableSize);

    std::vector<uint8_t> files((size_t) tableSize);
    data(table, files.data(), files.size(), pool);
    const uint32_t count = be32(&files[8]);
    if (count > tableSize / 12) throw Error(DAMAGED);
    for (uint32_t i = 1; i < count; i++) {
        const uint8_t *e = &files[i * 12];
        if (!e[0]) mark((uint64_t) be32(e + 4) * 4, be32(e + 8));
    }
    cache.reset();
    return used;
}
