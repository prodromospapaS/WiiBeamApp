#include "nus.h"
#include "error.h"
#include "net.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

namespace {
const std::string NUS_BASE = "https://ccs.cdn.wup.shop.nintendo.net/ccs/download/";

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
    fprintf(f, "# Format: TITLEID|TITLEKEY|Name|Region|Genre  (TITLEKEY, Region, Genre optional)\n");
    for (const auto &e : entries)
        fprintf(f, "%s|%s|%s|%s|%s\n", e.titleId.c_str(), e.titleKey.c_str(), e.name.c_str(), e.region.c_str(),
                e.genre.c_str());
    return fclose(f) == 0;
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
    std::string tik = net::fetch(baseUrl + "cetk", proceed);
    if (tik.size() < 0x350) {
        if (entry.titleKey.size() != 32)
            throw Error("No public ticket on NUS for this title. Add its 32-character title key in the Wii U tab.");
        tik = makeTicket(parseIdHex(entry.titleId), parseKeyHex(entry.titleKey), wiiuCommon);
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
            proceed);
        finishedBytes += ci.size;
        if (ci.type & 0x0002) {
            const std::string h3 = net::fetch(baseUrl + idHex + ".h3", proceed);
            if (!h3.empty()) saveFile(outputFolder + "/" + idHex + ".h3", h3);
        }
    }
    progress("Downloaded", totalBytes, totalBytes);
}
} // namespace nus
