#include "nus.h"
#include "error.h"
#include "net.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
// NUS is served over plain HTTP: Nintendo now refuses HTTPS to this host without the console's
// client certificate (403), and the content's integrity is guaranteed by the TMD/ticket RSA
// signatures the Wii U verifies on install, so HTTP is safe. This is how NUSspli fetches too.
const std::string NUS_BASE = "http://ccs.cdn.wup.shop.nintendo.net/ccs/download/";

std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string upper(std::string s) {
    for (char &c : s) c = (char) std::toupper((unsigned char) c);
    return s;
}

std::string lower(std::string s) {
    for (char &c : s) c = (char) std::tolower((unsigned char) c);
    return s;
}

bool isHexString(const std::string &s, size_t len) {
    if (s.size() != len) return false;
    for (char c : s)
        if (!std::isxdigit((unsigned char) c)) return false;
    return true;
}

void saveFile(const std::string &path, const std::string &data) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) throw Error("The SD card could not be written.");
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    if (!ok) throw Error("The SD card is full or cannot be written.");
}

Key parseKeyHex(const std::string &hex) {
    Key k{};
    for (size_t i = 0; i < 16; i++) {
        unsigned v = 0;
        sscanf(hex.c_str() + i * 2, "%2x", &v);
        k[i] = (uint8_t) v;
    }
    return k;
}

uint64_t parseIdHex(const std::string &hex) { return strtoull(hex.c_str(), nullptr, 16); }

std::string certificates() {
    std::string c(0xA00, '\0');
    auto at = [&](size_t o) { return reinterpret_cast<uint8_t *>(c.data()) + o; };
    auto text = [&](size_t o, const char *s) { memcpy(at(o), s, strlen(s)); };
    put32(at(0), 0x010003);
    put32(at(0x400), 0x010004);
    put32(at(0x700), 0x010004);
    text(0x240, "Root");
    text(0x283, "\x01" "CA00000003");
    text(0x540, "Root-CA00000003");
    text(0x583, "\x01" "CP0000000b");
    text(0x840, "Root-CA00000003");
    text(0x883, "\x01" "XS0000000c");
    return c;
}

std::string makeTicket(uint64_t titleId, const Key &titleKey, const Key &wiiuCommon) {
    static const uint8_t tail[] = {0, 1, 0, 0x14, 0, 0, 0, 0xAC, 0, 0, 0, 0x14, 0, 1, 0, 0x14,
                                   0, 0, 0, 0,    0, 0, 0, 0x28, 0, 0, 0, 1,    0, 0, 0, 0x84,
                                   0, 0, 0, 0x84, 0, 3, 0, 0,    0, 0, 0, 0,    0xFF, 0xFF, 0xFF, 1};
    std::string t(0x350, '\0');
    auto at = [&](size_t o) { return reinterpret_cast<uint8_t *>(t.data()) + o; };
    put32(at(0), 0x00010004);
    memcpy(at(0x140), "Root-CA00000003-XS0000000c", 26);
    *at(0x1BC) = 1;
    uint8_t iv[16]{};
    put64(iv, titleId);
    Aes(wiiuCommon.data()).encrypt(iv, titleKey.data(), at(0x1BF), 16);
    *at(0x1D1) = 5;
    put64(at(0x1DC), titleId);
    *at(0x1E7) = 0x11;
    *at(0x1F3) = 5;
    memcpy(at(0x2A4), tail, sizeof tail);
    return t;
}

struct ContentInfo {
    uint32_t id;
    uint16_t type;
    uint64_t size;
};

// -- Base title decryption (the inverse of package.cpp) ------------------------

constexpr uint32_t UNIT = 0x8000, BLOCK = 0x10000, HASHES = 0x400, BLOCK_DATA = BLOCK - HASHES;

struct Content {
    uint32_t id;
    uint16_t index;
    uint16_t type;
    uint64_t size; // the stored (encrypted) .app size
};

struct FileRec {
    std::string path;    // such as "code/fw.img", relative to the title root
    uint64_t off, size;  // byte offset within its content, and length
    uint16_t content;    // which content holds it
    bool nfs;            // the title's own embedded Wii disc, which a base does not need
};

bool fileExists(const std::string &p) {
    struct stat st {};
    return stat(p.c_str(), &st) == 0;
}

void makeParents(const std::string &file) {
    for (size_t i = file.find('/', 1); i != std::string::npos; i = file.find('/', i + 1))
        mkdir(file.substr(0, i).c_str(), 0777);
}

Key decryptTitleKey(const std::string &tik, uint64_t titleId, const Key &wiiuCommon) {
    if (tik.size() < 0x1CF) throw Error("The base title's ticket is invalid.");
    uint8_t iv[16]{};
    put64(iv, titleId);
    Key out{};
    Aes(wiiuCommon.data()).decrypt(iv, reinterpret_cast<const uint8_t *>(tik.data()) + 0x1BF, out.data(), 16);
    return out;
}

// Reads the file table (FST, the first content, once decrypted) into a flat list of files.
std::vector<FileRec> parseFst(const std::string &fst) {
    const auto *p = reinterpret_cast<const uint8_t *>(fst.data());
    const size_t n = fst.size();
    const auto bad = [] { throw Error("The base title's file table is invalid."); };
    if (n < 0x20 || memcmp(p, "FST", 3) != 0) bad();
    const uint32_t sections = be32(p + 8);
    const size_t entriesAt = 0x20 + (size_t) sections * 0x20;
    if (entriesAt + 16 > n) bad();
    const uint8_t *entries = p + entriesAt;
    const uint32_t total = be32(entries + 8); // the root entry holds the entry count
    const size_t namesAt = entriesAt + (size_t) total * 16;
    if (total == 0 || namesAt > n) bad();
    const char *names = reinterpret_cast<const char *>(p + namesAt);
    const size_t namesMax = n - namesAt;

    std::vector<FileRec> out;
    std::vector<std::pair<std::string, uint32_t>> dirs; // path prefix (trailing '/'), index just past the subtree
    for (uint32_t i = 1; i < total; i++) {
        while (!dirs.empty() && i >= dirs.back().second) dirs.pop_back();
        const uint8_t *e = entries + (size_t) i * 16;
        const uint8_t type = e[0];
        const uint32_t nameOff = be32(e) & 0xFFFFFF;
        if (nameOff >= namesMax) bad();
        const std::string name(names + nameOff, strnlen(names + nameOff, namesMax - nameOff));
        const std::string prefix = dirs.empty() ? "" : dirs.back().first;
        if (type & 1) { // a folder: its second word is the first entry after it
            dirs.push_back({prefix + name + "/", be32(e + 8)});
        } else {
            const bool nfs = name.size() > 4 && !name.compare(name.size() - 4, 4, ".nfs");
            out.push_back({prefix + name, (uint64_t) be32(e + 4) << 5, be32(e + 8), be16(e + 14), nfs});
        }
    }
    return out;
}

// Writes the wanted files out of one content's decrypted logical byte stream. `files` must be sorted by offset.
struct FileWriter {
    std::string base;
    std::vector<const FileRec *> files;
    size_t at = 0;
    FILE *cur = nullptr;
    FileWriter(std::string base, std::vector<const FileRec *> files) : base(std::move(base)), files(std::move(files)) {}
    ~FileWriter() {
        if (cur) fclose(cur);
    }
    bool done() const { return at >= files.size(); }
    void open(const std::string &path) {
        const std::string full = base + "/" + path;
        makeParents(full);
        cur = fopen(full.c_str(), "wb");
        if (!cur) throw Error("The SD card could not be written.");
    }
    void feed(const uint8_t *data, uint64_t start, size_t len) {
        const uint64_t end = start + len;
        while (at < files.size()) {
            const FileRec *f = files[at];
            const uint64_t fs = f->off, fe = f->off + f->size;
            if (fs >= end) break; // the next wanted file begins past this chunk
            if (!cur) open(f->path);
            const uint64_t a = std::max(start, fs), b = std::min(end, fe);
            if (a < b && fwrite(data + (a - start), 1, (size_t) (b - a), cur) != (size_t) (b - a))
                throw Error("The SD card is full or cannot be written.");
            if (fe <= end) { // the file ends inside this chunk
                fclose(cur);
                cur = nullptr;
                at++;
            } else {
                break; // it continues into the next chunk
            }
        }
    }
};

// Streams a content's .app from `appPath`, decrypted, to `sink(data, logicalOffset, len)`. `more` returns false to
// stop early once every wanted file is out.
void decryptContent(const std::string &appPath, const Content &c, const Key &titleKey,
                    const std::function<void(const uint8_t *, uint64_t, size_t)> &sink,
                    const std::function<bool()> &more, const std::function<bool()> &proceed) {
    FILE *f = fopen(appPath.c_str(), "rb");
    if (!f) throw Error("The downloaded base title could not be read.");
    struct Closer {
        FILE *f;
        ~Closer() { fclose(f); }
    } closer{f};
    const Aes aes(titleKey.data());
    uint64_t logical = 0;
    if (c.type & 0x0002) { // hashed: 0x10000 blocks of a 0x400 hash region then 0xFC00 of data
        const uint32_t blocks = (uint32_t) (c.size / BLOCK);
        std::vector<uint8_t> block(BLOCK);
        for (uint32_t b = 0; b < blocks; b++) {
            if (!proceed()) throw Stopped{};
            if (fread(block.data(), 1, BLOCK, f) != BLOCK) throw Error("The downloaded base title is incomplete.");
            uint8_t iv[16]{};
            put16(iv, c.index);
            aes.decrypt(iv, block.data(), block.data(), HASHES);
            block[1] ^= (uint8_t) c.index; // undo the tweak the packer applies to the first hash of each group
            uint8_t h0[16];
            memcpy(h0, &block[(b % 16) * 20], 16);
            aes.decrypt(h0, block.data() + HASHES, block.data() + HASHES, BLOCK_DATA);
            sink(block.data() + HASHES, logical, BLOCK_DATA);
            logical += BLOCK_DATA;
            if (more && !more()) break;
        }
    } else { // plain: one AES-CBC chain over the whole content
        std::vector<uint8_t> buf(UNIT);
        uint8_t iv[16]{};
        put16(iv, c.index);
        for (uint64_t remaining = c.size; remaining;) {
            if (!proceed()) throw Stopped{};
            const size_t want = (size_t) std::min<uint64_t>(UNIT, remaining);
            if (fread(buf.data(), 1, want, f) != want) throw Error("The downloaded base title is incomplete.");
            uint8_t next[16];
            memcpy(next, &buf[want - 16], 16); // the last cipher block chains into the next chunk
            aes.decrypt(iv, buf.data(), buf.data(), want);
            memcpy(iv, next, 16);
            sink(buf.data(), logical, want);
            logical += want;
            remaining -= want;
            if (more && !more()) break;
        }
    }
}
} // namespace

namespace nus {
bool validTitleId(const std::string &s) { return isHexString(s, 16); }
bool validTitleKey(const std::string &s) { return s.empty() || isHexString(s, 32); }

std::vector<Entry> loadList(const std::string &path) {
    std::vector<Entry> out;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return out;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        char sep = s.find('|') != std::string::npos ? '|' : s.find('\t') != std::string::npos ? '\t' : ',';
        std::vector<std::string> parts;
        for (size_t at = 0;;) {
            size_t next = s.find(sep, at);
            if (next == std::string::npos) {
                parts.push_back(trim(s.substr(at)));
                break;
            }
            parts.push_back(trim(s.substr(at, next - at)));
            at = next + 1;
        }
        Entry e;
        if (!parts.empty()) e.titleId = upper(parts[0]);
        if (parts.size() > 1) e.titleKey = upper(parts[1]);
        if (parts.size() > 2) e.name = parts[2];
        if (parts.size() > 3) e.region = parts[3];
        if (parts.size() > 4) e.genre = parts[4];
        if (parts.size() > 5) e.art = upper(parts[5]);
        if (parts.size() > 6) e.desc = parts[6];
        if (!validTitleId(e.titleId)) continue;
        if (!validTitleKey(e.titleKey)) e.titleKey.clear();
        if (e.name.empty()) e.name = e.titleId;
        out.push_back(std::move(e));
    }
    fclose(f);
    return out;
}

bool saveList(const std::string &path, const std::vector<Entry> &entries) {
    FILE *f = fopen(path.c_str(), "w");
    if (!f) return false;
    fprintf(f, "# Format: TITLEID|TITLEKEY|Name|Region|Genre|ArtID|Description  (all but TITLEID optional)\n");
    for (const auto &e : entries)
        fprintf(f, "%s|%s|%s|%s|%s|%s|%s\n", e.titleId.c_str(), e.titleKey.c_str(), e.name.c_str(), e.region.c_str(),
                e.genre.c_str(), e.art.c_str(), e.desc.c_str());
    return fclose(f) == 0;
}

uint64_t fetchSize(const std::string &titleId, const std::function<bool()> &proceed) {
    if (!validTitleId(titleId)) return 0;
    const std::string baseUrl = NUS_BASE + lower(titleId) + "/";
    std::string tmd;
    try {
        tmd = net::fetch(baseUrl + "tmd", proceed);
    } catch (...) {
        return 0; // a missing title or a dropped connection just means no size to show
    }
    if (tmd.size() < 0xB04) return 0;
    const auto *tp = reinterpret_cast<const uint8_t *>(tmd.data());
    const uint16_t count = be16(tp + 0x1DE);
    if (count == 0 || tmd.size() < 0xB04 + (size_t) count * 0x30) return 0;
    uint64_t total = 0;
    for (uint16_t i = 0; i < count; i++) total += be64(tp + 0xB04 + (size_t) i * 0x30 + 8);
    return total;
}

void fetchTitle(const Entry &entry, const std::string &outputFolder, const Key &wiiuCommon,
                const std::function<void(const std::string &stage, uint64_t done, uint64_t total)> &progress,
                const std::function<bool()> &proceed) {
    if (!validTitleId(entry.titleId)) throw Error("Invalid Wii U Title ID.");
    const std::string baseUrl = NUS_BASE + lower(entry.titleId) + "/";
    progress("Fetching metadata", 0, 0);
    const std::string tmd = net::fetch(baseUrl + "tmd", proceed);
    if (tmd.size() < 0xB04) throw Error("This title was not found on NUS.");
    const auto *tp = reinterpret_cast<const uint8_t *>(tmd.data());
    const uint16_t count = be16(tp + 0x1DE);
    if (count == 0 || tmd.size() < 0xB04 + (size_t) count * 0x30)
        throw Error("The TMD metadata from NUS is invalid.");
    saveFile(outputFolder + "/title.tmd", tmd);

    // Fetch cetk if hosted, otherwise generate a ticket from the user's supplied title key.
    // No public ticket on NUS: use the user's own title key if they gave one, otherwise regenerate it from the
    // Title ID the way NUSspli does, so the title still downloads without a key.
    std::string tik = net::fetch(baseUrl + "cetk", proceed);
    if (tik.size() < 0x350) {
        const uint64_t id = parseIdHex(entry.titleId);
        const Key key = entry.titleKey.size() == 32 ? parseKeyHex(entry.titleKey) : wiiuTitleKey(id);
        tik = makeTicket(id, key, wiiuCommon);
    }
    saveFile(outputFolder + "/title.tik", tik);
    saveFile(outputFolder + "/title.cert", certificates());

    std::vector<ContentInfo> contents;
    uint64_t totalBytes = 0;
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *rec = tp + 0xB04 + i * 0x30;
        ContentInfo ci{be32(rec), be16(rec + 6), be64(rec + 8)};
        totalBytes += ci.size;
        contents.push_back(ci);
    }

    uint64_t finishedBytes = 0;
    for (const auto &ci : contents) {
        if (!proceed()) throw Stopped{};
        char idHex[12];
        snprintf(idHex, sizeof idHex, "%08x", (unsigned) ci.id);
        const std::string appName = std::string(idHex) + ".app";
        net::download(
            baseUrl + idHex, outputFolder + "/" + appName, ci.size, {},
            [&](uint64_t done, uint64_t) { progress("Downloading " + appName, finishedBytes + done, totalBytes); },
            proceed, 4);
        finishedBytes += ci.size;
        if (ci.type & 0x0002) {
            const std::string h3 = net::fetch(baseUrl + idHex + ".h3", proceed);
            if (!h3.empty()) saveFile(outputFolder + "/" + idHex + ".h3", h3);
        }
    }
    progress("Downloaded", totalBytes, totalBytes);
}

void fetchBase(const Entry &entry, const std::string &baseFolder, const Key &wiiuCommon,
               const std::function<void(const std::string &stage, uint64_t done, uint64_t total)> &progress,
               const std::function<bool()> &proceed) {
    if (!validTitleId(entry.titleId)) throw Error("Invalid Wii U Title ID.");
    const std::string baseUrl = NUS_BASE + lower(entry.titleId) + "/";
    progress("Reading base title", 0, 0);
    const std::string tmd = net::fetch(baseUrl + "tmd", proceed);
    if (tmd.size() < 0xB04) throw Error("This title was not found on NUS.");
    const auto *tp = reinterpret_cast<const uint8_t *>(tmd.data());
    const uint16_t count = be16(tp + 0x1DE);
    if (count == 0 || tmd.size() < 0xB04 + (size_t) count * 0x30) throw Error("The TMD metadata from NUS is invalid.");
    std::vector<Content> contents;
    for (uint16_t i = 0; i < count; i++) {
        const uint8_t *rec = tp + 0xB04 + i * 0x30;
        contents.push_back({be32(rec), be16(rec + 4), be16(rec + 6), be64(rec + 8)});
    }

    std::string tik = net::fetch(baseUrl + "cetk", proceed);
    if (tik.size() < 0x350) {
        const uint64_t id = parseIdHex(entry.titleId);
        const Key key = entry.titleKey.size() == 32 ? parseKeyHex(entry.titleKey) : wiiuTitleKey(id);
        tik = makeTicket(id, key, wiiuCommon);
    }
    const Key titleKey = decryptTitleKey(tik, parseIdHex(entry.titleId), wiiuCommon);

    auto idName = [](const Content &c) {
        char s[12];
        snprintf(s, sizeof s, "%08x", (unsigned) c.id);
        return std::string(s);
    };
    const std::string tmpApp = baseFolder + "/download.app";

    // The first content is the file table. Download and decrypt it to learn where every file lives.
    std::string fstData;
    net::download(baseUrl + idName(contents[0]), tmpApp, contents[0].size, {},
                  [&](uint64_t done, uint64_t) { progress("Reading base title", done, contents[0].size); }, proceed);
    decryptContent(tmpApp, contents[0], titleKey,
                   [&](const uint8_t *data, uint64_t, size_t len) { fstData.append((const char *) data, len); }, nullptr,
                   proceed);
    unlink(tmpApp.c_str());
    const std::vector<FileRec> files = parseFst(fstData);

    // Group the files we keep (everything but the embedded .nfs disc) by the content that holds them, so a content
    // that holds only the disc is never downloaded.
    std::map<uint16_t, std::vector<const FileRec *>> wanted;
    for (const auto &f : files)
        if (!f.nfs) wanted[f.content].push_back(&f);
    for (auto &[idx, v] : wanted)
        std::sort(v.begin(), v.end(), [](const FileRec *a, const FileRec *b) { return a->off < b->off; });

    auto contentByIndex = [&](uint16_t idx) -> const Content * {
        for (const auto &c : contents)
            if (c.index == idx) return &c;
        return idx < contents.size() ? &contents[idx] : nullptr;
    };

    uint64_t total = 0;
    for (auto &[idx, v] : wanted)
        if (const Content *c = contentByIndex(idx)) total += c->size;
    uint64_t finished = 0;
    for (auto &[idx, v] : wanted) {
        if (!proceed()) throw Stopped{};
        const Content *c = contentByIndex(idx);
        if (!c) continue;
        net::download(baseUrl + idName(*c), tmpApp, c->size, {},
                      [&](uint64_t done, uint64_t) { progress("Unpacking base title", finished + done, total); }, proceed,
                      4);
        FileWriter writer{baseFolder, v};
        decryptContent(tmpApp, *c, titleKey,
                       [&](const uint8_t *data, uint64_t off, size_t len) { writer.feed(data, off, len); },
                       [&] { return !writer.done(); }, proceed);
        unlink(tmpApp.c_str());
        finished += c->size;
        progress("Unpacking base title", finished, total);
    }

    if (!fileExists(baseFolder + "/code/fw.img") || !fileExists(baseFolder + "/code/htk.bin"))
        throw Error("This is not a usable Wii base title (no fw.img/htk.bin). Choose a Wii Virtual Console title.");
}
} // namespace nus
