#include "zip.h"
#include "disc.h"
#include "net.h"
#include "pool.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {
constexpr size_t CHUNK = 256 * 1024;

uint16_t u16(const uint8_t *p) { return (uint16_t) (p[0] | p[1] << 8); }
uint32_t u32(const uint8_t *p) { return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24; }
uint64_t u64(const uint8_t *p) { return (uint64_t) u32(p) | (uint64_t) u32(p + 4) << 32; }

// Reads a zip archive that may be split across FAT32-safe parts (`path`, `path.1`, `path.2`, ...).
struct SplitReader {
    struct Part {
        int fd;
        uint64_t start, size;
    };
    std::vector<Part> parts;
    uint64_t total = 0;
    uint64_t pos = 0;

    explicit SplitReader(const std::string &path) {
        for (int i = 0; i < net::MAX_SPLIT_PARTS; i++) {
            const std::string name = net::splitPartName(path, i);
            int fd = open(name.c_str(), O_RDONLY);
            if (fd < 0) {
                if (i == 0) throw Error("The downloaded archive could not be opened.");
                break;
            }
            struct stat st {};
            if (fstat(fd, &st) != 0) {
                close(fd);
                throw Error("The downloaded archive could not be opened.");
            }
            const uint64_t size = (uint64_t) st.st_size;
            parts.push_back({fd, total, size});
            total += size;
        }
    }

    ~SplitReader() {
        for (auto &p : parts) close(p.fd);
    }

    SplitReader(const SplitReader &) = delete;

    void seek(int64_t offset) {
        if (offset < 0 || (uint64_t) offset > total) throw Error("The downloaded archive could not be read.");
        pos = (uint64_t) offset;
    }

    ssize_t read(void *out, size_t size) {
        auto *to = static_cast<uint8_t *>(out);
        size_t got = 0;
        while (got < size && pos < total) {
            const Part *part = nullptr;
            for (const auto &p : parts) {
                if (pos >= p.start && pos < p.start + p.size) {
                    part = &p;
                    break;
                }
            }
            if (!part) break;
            const uint64_t inPart = pos - part->start;
            const size_t want = (size_t) std::min<uint64_t>(size - got, part->size - inPart);
            if (lseek(part->fd, (off_t) inPart, SEEK_SET) < 0) throw Error("The downloaded archive could not be read.");
            ssize_t n = ::read(part->fd, to + got, want);
            if (n <= 0) break;
            got += (size_t) n;
            pos += (uint64_t) n;
        }
        return (ssize_t) got;
    }

    void readAt(int64_t offset, void *out, size_t size) {
        seek(offset);
        if ((size_t) read(out, size) != size) throw Error("The downloaded archive is incomplete.");
    }
};

std::string extensionOf(const std::string &name) {
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos) return "";
    std::string e = name.substr(dot);
    for (char &c : e) c = (char) tolower(c);
    return e;
}

struct Member {
    std::string name;
    uint16_t method = 0;
    uint64_t compressed = 0, uncompressed = 0, localHeader = 0;
    bool found = false;
};

// Reads the central directory and returns the first entry that is a disc image.
Member findMember(SplitReader &in, int64_t fileSize) {
    const int64_t tailWanted = fileSize < 65557 ? fileSize : 65557;
    std::vector<uint8_t> tail(tailWanted);
    in.readAt(fileSize - tailWanted, tail.data(), tail.size());

    int64_t eocd = -1;
    for (int64_t i = (int64_t) tail.size() - 22; i >= 0; i--)
        if (u32(&tail[i]) == 0x06054b50) {
            eocd = i;
            break;
        }
    if (eocd < 0) throw Error("The download is not a valid zip archive.");

    uint64_t entries = u16(&tail[eocd + 10]);
    uint64_t cdSize = u32(&tail[eocd + 12]);
    uint64_t cdOffset = u32(&tail[eocd + 16]);

    // ZIP64: the 32-bit fields are maxed out and the real values live in a ZIP64 end-of-central-directory record.
    if (cdOffset == 0xFFFFFFFF || cdSize == 0xFFFFFFFF || entries == 0xFFFF) {
        int64_t loc = eocd - 20;
        if (loc >= 0 && u32(&tail[loc]) == 0x07064b50) {
            uint64_t z64 = u64(&tail[loc + 8]);
            uint8_t rec[56];
            in.readAt((int64_t) z64, rec, sizeof rec);
            if (u32(rec) == 0x06064b50) {
                entries = u64(&rec[32]);
                cdSize = u64(&rec[40]);
                cdOffset = u64(&rec[48]);
            }
        }
    }
    if (cdOffset + cdSize > (uint64_t) fileSize) throw Error("The downloaded archive is damaged.");

    std::vector<uint8_t> cd(cdSize);
    in.readAt((int64_t) cdOffset, cd.data(), cd.size());

    size_t at = 0;
    for (uint64_t i = 0; i < entries && at + 46 <= cd.size(); i++) {
        if (u32(&cd[at]) != 0x02014b50) break;
        uint16_t method = u16(&cd[at + 10]);
        uint64_t comp = u32(&cd[at + 20]);
        uint64_t uncomp = u32(&cd[at + 24]);
        uint16_t nameLen = u16(&cd[at + 28]);
        uint16_t extraLen = u16(&cd[at + 30]);
        uint16_t commentLen = u16(&cd[at + 32]);
        uint64_t local = u32(&cd[at + 42]);
        std::string name((const char *) &cd[at + 46], nameLen);

        // ZIP64 extra field (0x0001) carries any value that was stored as 0xFFFFFFFF above, in a fixed order.
        size_t ex = at + 46 + nameLen;
        const size_t exEnd = ex + extraLen;
        while (ex + 4 <= exEnd && ex + 4 <= cd.size()) {
            uint16_t id = u16(&cd[ex]);
            uint16_t sz = u16(&cd[ex + 2]);
            size_t field = ex + 4;
            if (id == 0x0001) {
                if (uncomp == 0xFFFFFFFF && field + 8 <= cd.size()) { uncomp = u64(&cd[field]); field += 8; }
                if (comp == 0xFFFFFFFF && field + 8 <= cd.size()) { comp = u64(&cd[field]); field += 8; }
                if (local == 0xFFFFFFFF && field + 8 <= cd.size()) { local = u64(&cd[field]); field += 8; }
            }
            ex += 4 + sz;
        }

        if (isDiscFile(name)) return {name, method, comp, uncomp, local, true};
        at += 46 + nameLen + extraLen + commentLen;
    }
    return {};
}

int64_t dataOffset(SplitReader &in, const Member &m) {
    uint8_t local[30];
    in.readAt((int64_t) m.localHeader, local, sizeof local);
    if (u32(local) != 0x04034b50) throw Error("The downloaded archive is damaged.");
    uint16_t nameLen = u16(&local[26]);
    uint16_t extraLen = u16(&local[28]);
    return (int64_t) m.localHeader + 30 + nameLen + extraLen;
}
} // namespace

namespace zip {

std::string extractDisc(const std::string &zipPath, const std::string &destStem,
                        const std::function<void(uint64_t, uint64_t)> &progress, const std::function<bool()> &proceed) {
    SplitReader reader(zipPath);
    const int64_t fileSize = (int64_t) reader.total;

    Member m = findMember(reader, fileSize);
    if (!m.found) {
        throw Error("The download holds no Wii disc image (.iso, .wbfs, .rvz or .wia).");
    }
    if (m.method != 0 && m.method != 8) {
        throw Error("The archive uses an unsupported compression method.");
    }

    // Written in parts of PART_SIZE (name.iso, name.is1, ...), as a FAT32 card cannot hold a file over 4 GiB. Each
    // part goes to a temporary name first; they only take their real names once the whole image is out.
    const std::string outPath = destStem + extensionOf(m.name);
    std::vector<std::string> temps;
    int out = -1;
    uint64_t inPart = 0;
    auto nextPart = [&]() {
        if (out >= 0) close(out);
        out = -1;
        const std::string name = discPartName(outPath, (int) temps.size());
        if (name.empty())
            throw Error("This disc image is over 4 GB and in a format that cannot be split, so a FAT32 SD card cannot hold it.");
        if ((int) temps.size() >= MAX_PARTS) throw Error("The disc image is too large.");
        temps.push_back(name + ".part");
        out = open(temps.back().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (out < 0) throw Error("The disc image could not be written to the SD card.");
        inPart = 0;
    };
    nextPart();

    auto writeOut = [&](const uint8_t *data, size_t n) {
        for (size_t a = 0; a < n;) {
            if (inPart == PART_SIZE) nextPart();
            const size_t room = (size_t) std::min<uint64_t>(n - a, PART_SIZE - inPart);
            ssize_t w = write(out, data + a, room);
            if (w <= 0) throw Error("The SD card is full or cannot be written.");
            a += (size_t) w;
            inPart += (uint64_t) w;
        }
    };

    int64_t src = dataOffset(reader, m);
    reader.seek(src);
    uint64_t compLeft = m.compressed, written = 0;
    Buffer in = buffer(CHUNK);

    try {
        if (m.method == 0) {
            while (compLeft > 0) {
                if (!proceed()) throw Stopped{};
                size_t want = compLeft < CHUNK ? (size_t) compLeft : CHUNK;
                ssize_t n = reader.read(in.get(), want);
                if (n <= 0) throw Error("The downloaded archive is incomplete.");
                writeOut(in.get(), (size_t) n);
                compLeft -= (uint64_t) n;
                written += (uint64_t) n;
                progress(written, m.uncompressed);
            }
        } else {
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) throw Error("The archive could not be decompressed.");
            Buffer obuf = buffer(CHUNK);
            int status = Z_OK;
            double report = 0;
            while (status != Z_STREAM_END) {
                if (!proceed()) {
                    inflateEnd(&zs);
                    throw Stopped{};
                }
                if (zs.avail_in == 0 && compLeft > 0) {
                    size_t want = compLeft < CHUNK ? (size_t) compLeft : CHUNK;
                    ssize_t n = reader.read(in.get(), want);
                    if (n <= 0) {
                        inflateEnd(&zs);
                        throw Error("The downloaded archive is incomplete.");
                    }
                    zs.next_in = in.get();
                    zs.avail_in = (uInt) n;
                    compLeft -= (uint64_t) n;
                }
                zs.next_out = obuf.get();
                zs.avail_out = CHUNK;
                status = inflate(&zs, Z_NO_FLUSH);
                if (status != Z_OK && status != Z_STREAM_END) {
                    inflateEnd(&zs);
                    throw Error("The downloaded archive is corrupted. Try the download again.");
                }
                size_t got = CHUNK - zs.avail_out;
                if (got) {
                    writeOut(obuf.get(), got);
                    written += got;
                    if (written - report >= 8 * 1024 * 1024 || status == Z_STREAM_END) {
                        report = written;
                        progress(written, m.uncompressed);
                    }
                }
                if (zs.avail_in == 0 && compLeft == 0 && status != Z_STREAM_END) {
                    inflateEnd(&zs);
                    throw Error("The downloaded archive is incomplete.");
                }
            }
            inflateEnd(&zs);
        }
    } catch (...) {
        if (out >= 0) close(out);
        for (auto &t : temps) remove(t.c_str());
        throw;
    }

    close(out);
    removeDisc(outPath); // an older image here could leave a stray extra part behind
    for (size_t i = 0; i < temps.size(); i++)
        if (rename(temps[i].c_str(), discPartName(outPath, (int) i).c_str()) != 0) {
            for (auto &t : temps) remove(t.c_str());
            removeDisc(outPath);
            throw Error("The disc image could not be saved.");
        }
    progress(m.uncompressed, m.uncompressed);
    return outPath;
}

} // namespace zip
