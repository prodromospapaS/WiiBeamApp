#include "convert.h"
#include "disc.h"
#include "error.h"
#include "package.h"
#include <algorithm>
#include <cstdio>
#include <deque>
#include <dirent.h>
#include <sys/stat.h>
#include <zlib.h>

const std::vector<ControllerMode> MODES = {
    {"gamepad_cc", "GamePad as Classic Controller"},
    {"gamepad_cc_lr", "GamePad as Classic Controller, L/R on ZL/ZR"},
    {"gamepad_wiimote", "GamePad as Wii Remote (upright)"},
    {"gamepad_wiimote_horizontal", "GamePad as Wii Remote (sideways)"},
    {"force_cc", "Force Classic Controller"},
    {"wiimotes_only", "Real Wii Remotes only"},
};

namespace {
std::string readFile(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) throw Error("The base title is missing " + path.substr(path.rfind('/') + 1) + ". Choose another base title in Settings.");
    std::string out;
    std::vector<char> chunk(64 * 1024);
    for (size_t n; (n = fread(chunk.data(), 1, chunk.size(), f)) > 0;) out.append(chunk.data(), n);
    const bool ok = !ferror(f);
    fclose(f);
    if (!ok) throw Error("The base title could not be read.");
    return out;
}

// -- Base title ----------------------------------------------------------------

using Edit = std::pair<size_t, std::string>;

std::string bytes(const char *hex) {
    std::string out;
    for (; *hex; hex += 2) {
        unsigned v = 0;
        sscanf(hex, "%2x", &v);
        out += (char) v;
    }
    return out;
}

int replaceAll(std::string &fw, const char *pattern, const std::vector<Edit> &edits) {
    const std::string p = bytes(pattern);
    int count = 0;
    for (size_t at = fw.find(p); at != std::string::npos; at = fw.find(p, at + 1), count++)
        for (auto &[offset, value] : edits)
            if (at + offset + value.size() <= fw.size()) fw.replace(at + offset, value.size(), value);
    return count;
}

// Accept discs without Nintendo's signature check and choose how the GamePad behaves. Patches by FIX94.
void patchFirmware(std::string &fw, const std::string &mode) {
    const int changed = replaceAll(fw, "200723A2", {{1, bytes("00")}}) + replaceAll(fw, "20074B0B", {{1, bytes("00")}});
    const bool before = fw.find(bytes("200023A2")) != std::string::npos || fw.find(bytes("20004B0B")) != std::string::npos;
    if (!changed && !before) throw Error("This base title cannot be used. Choose another one in Settings.");
    int hits = 1;
    if (mode == "gamepad_cc_lr") {
        hits = 0;
        for (auto [from, to] : {std::pair{"400546A9", "26804006"}, {"1C054035", "25404005"}, {"237F1C02", "46B123204003"},
                                {"46534218", "23104003"}, {"1C058022", "254080224005"}})
            hits += replaceAll(fw, from, {{0, bytes(to)}});
    } else if (mode.rfind("gamepad_wiimote", 0) == 0) {
        hits = replaceAll(fw, "16131C02409A1C13", {{0, bytes("2300")}});
        if (mode == "gamepad_wiimote_horizontal")
            replaceAll(fw, "4A714213D0D29B00",
                       {{0x07, bytes("02")}, {0x0F, bytes("03")}, {0x1D, bytes("01")}, {0x2B, bytes("00")},
                        {0x65, bytes("07")}, {0x75, bytes("06")}, {0x85, bytes("04")}, {0x95, bytes("05")}});
    } else if (mode == "force_cc" || mode == "wiimotes_only") {
        hits = replaceAll(fw, "789321102B02D1B7", {{6, bytes(mode == "force_cc" ? "46C0" : "E0B7")}});
    } else if (mode != "gamepad_cc") {
        throw Error("Unknown controller mode.");
    }
    // An already patched base may have this mode built in.
    if (!hits && !before) throw Error("This base title does not support this controller mode. Choose another mode or base title.");
}

// Finds the text of <tag ...>text</tag>. Returns false if there is none.
bool findTag(const std::string &xml, const std::string &tag, size_t &from, size_t &to) {
    for (size_t at = 0; (at = xml.find("<" + tag, at)) != std::string::npos; at++) {
        const char next = at + tag.size() + 1 < xml.size() ? xml[at + tag.size() + 1] : 0;
        if (next != ' ' && next != '>') continue;
        from = xml.find('>', at);
        if (from == std::string::npos) return false;
        to = xml.find("</" + tag + ">", ++from);
        return to != std::string::npos;
    }
    return false;
}

bool setTag(std::string &xml, const std::string &tag, const std::string &value) {
    size_t a, b;
    if (!findTag(xml, tag, a, b)) return false;
    xml.replace(a, b - a, value);
    return true;
}

uint64_t hexTag(const std::string &xml, const char *tag) {
    size_t a, b;
    return findTag(xml, tag, a, b) ? strtoull(xml.substr(a, b - a).c_str(), nullptr, 16) : 0;
}

std::string hex(uint64_t v, int digits) {
    char s[20];
    snprintf(s, sizeof s, "%0*llX", digits, (unsigned long long) v);
    return s;
}

std::string escaped(const std::string &s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

// Up to `max` bytes without cutting a character in half.
std::string shortened(const std::string &s, size_t max) {
    if (s.size() <= max) return s;
    while (max && ((unsigned char) s[max] & 0xC0) == 0x80) max--;
    return s.substr(0, max);
}

void rename(std::string &meta, std::string &app, const std::string &gameId, const std::string &title) {
    const uint64_t id = titleIdFor(gameId);
    const std::string titleId = hex(id, 16), group = hex(id >> 16 & 0xFFFF, 8), code = gameId.substr(0, 4);
    for (auto *xml : {&meta, &app})
        if (!setTag(*xml, "title_id", titleId) || !setTag(*xml, "group_id", group))
            throw Error("The base title's settings could not be read. Choose another base title.");
    std::string flag;
    for (unsigned char c : code) flag += hex(c, 2);
    setTag(meta, "product_code", "WUP-N-" + code);
    setTag(meta, "drc_use", "65537");
    setTag(meta, "reserved_flag2", flag);
    for (const char *lang : {"ja", "en", "fr", "de", "it", "es", "zhs", "ko", "nl", "pt", "ru", "zht"}) {
        setTag(meta, std::string("longname_") + lang, escaped(title));
        setTag(meta, std::string("shortname_") + lang, escaped(shortened(title, 64)));
    }
}

void collect(const std::string &root, const std::string &name, std::vector<std::pair<std::string, uint64_t>> &out) {
    DIR *d = opendir((root + "/" + name).c_str());
    if (!d) throw Error("The base title could not be read. Choose another base title in Settings.");
    std::vector<std::string> folders, found;
    while (dirent *e = readdir(d)) {
        const std::string n = e->d_name;
        if (n != "." && n != "..") found.push_back(n);
    }
    closedir(d);
    std::sort(found.begin(), found.end());
    for (auto &n : found) {
        const std::string path = name + "/" + n;
        struct stat st {};
        if (stat((root + "/" + path).c_str(), &st) != 0) throw Error("The base title could not be read.");
        if (S_ISDIR(st.st_mode)) {
            folders.push_back(path);
            continue;
        }
        // Leave out the base title's own game and the console's bookkeeping.
        const bool game = n.size() > 4 && !n.compare(n.size() - 4, 4, ".nfs");
        const bool replaced = path.rfind("code/rvlt.", 0) == 0 || path.rfind("code/title.", 0) == 0 || path == "meta/bootSound.btsnd";
        if (!game && !replaced) out.push_back({path, (uint64_t) st.st_size});
    }
    for (auto &f : folders) collect(root, f, out);
}

PackageFile fromMemory(const std::string &path, std::string data) {
    struct State {
        std::string data;
        size_t at = 0;
    };
    auto s = std::make_shared<State>(State{std::move(data)});
    const uint64_t size = s->data.size();
    return {path, size, [s](uint8_t *out, size_t n) {
                memcpy(out, s->data.data() + s->at, n);
                s->at += n;
            }};
}

PackageFile fromDisk(const std::string &path, const std::string &file, uint64_t size) {
    struct State {
        std::string file;
        FILE *f = nullptr;
        uint64_t left;
        ~State() {
            if (f) fclose(f);
        }
    };
    auto s = std::make_shared<State>();
    s->file = file;
    s->left = size;
    return {path, size, [s](uint8_t *out, size_t n) {
                if (!s->f) s->f = fopen(s->file.c_str(), "rb");
                if (!s->f || fread(out, 1, n, s->f) != n) throw Error("The base title could not be read.");
                s->left -= n;
                if (!s->left) {
                    fclose(s->f);
                    s->f = nullptr;
                }
            }};
}

// -- Game ----------------------------------------------------------------------

// The disc in the form Wii titles on the Wii U use: a list of the sectors that are present, then those sectors.
// The disc's own encryption is removed and every sector is encrypted with the base title's key. The key's starting
// value is the sector's place on the disc, so sectors no file uses can simply be left out.
class GameStream {
public:
    static constexpr uint64_t PART = 0xFA00000; // the size of each hif_*.nfs file
    static constexpr size_t MAX_RUNS = 59;      // 61 fit in the header, two are used by the disc header

    GameStream(Disc &disc, const std::string &key, Pool &pool)
        : disc(disc), pool(pool), aes(reinterpret_cast<const uint8_t *>(key.data())), used(disc.usedSectors(pool)) {
        std::vector<std::pair<uint32_t, uint32_t>> runs; // first and last + 1
        for (uint32_t i = 0; i < used.size(); i++) {
            if (!used[i]) continue;
            if (!runs.empty() && runs.back().second == i) runs.back().second++;
            else runs.push_back({i, i + 1});
        }
        if (runs.size() > MAX_RUNS) { // keep the largest gaps and fill the others
            std::vector<uint32_t> gaps;
            for (size_t i = 1; i < runs.size(); i++) gaps.push_back(runs[i].first - runs[i - 1].second);
            std::vector<size_t> order(gaps.size());
            for (size_t i = 0; i < order.size(); i++) order[i] = i;
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return gaps[a] > gaps[b]; });
            std::vector<bool> keep(gaps.size());
            for (size_t i = 0; i + 1 < MAX_RUNS; i++) keep[order[i]] = true;
            std::vector<std::pair<uint32_t, uint32_t>> merged{runs[0]};
            for (size_t i = 1; i < runs.size(); i++) {
                if (keep[i - 1]) merged.push_back(runs[i]);
                else {
                    for (uint32_t n = merged.back().second; n < runs[i].first; n++) used[n] = true;
                    merged.back().second = runs[i].second;
                }
            }
            runs = std::move(merged);
        }

        const uint32_t start = (uint32_t) (disc.partition / SECTOR), first = start + PARTITION_HEADER / SECTOR;
        std::vector<std::pair<uint32_t, uint32_t>> ranges{{0, 1}, {8, 2}, {start, PARTITION_HEADER / SECTOR}};
        for (auto [a, b] : runs) {
            if (ranges.back().first + ranges.back().second == first + a) ranges.back().second += b - a;
            else ranges.push_back({first + a, b - a});
        }
        head.assign(0x200 + 7 * SECTOR, 0);
        uint8_t *h = head.data();
        memset(h, 0xFF, 0x1FC);
        memcpy(h, "EGGS", 4);
        put32(h + 4, 0x00011011);
        memset(h + 8, 0, 8);
        put32(h + 16, (uint32_t) ranges.size());
        for (size_t i = 0; i < ranges.size(); i++) {
            put32(h + 20 + i * 8, ranges[i].first);
            put32(h + 24 + i * 8, ranges[i].second);
        }
        memcpy(h + 0x1FC, "SGGE", 4);
        uint8_t *s = h + 0x200;
        disc.raw(0, s, SECTOR);
        disc.raw(0x40000, s + SECTOR, 2 * SECTOR);
        // Only the game partition is kept, so it is the only one listed.
        memset(s + SECTOR, 0, 0x100);
        put32(s + SECTOR, 1);
        put32(s + SECTOR + 4, 0x40020 / 4);
        put32(s + SECTOR + 0x20, (uint32_t) (disc.partition / 4));
        memcpy(s + 3 * SECTOR, disc.header.data(), PARTITION_HEADER);
        const uint32_t places[] = {0, 8, 9, start, start + 1, start + 2, start + 3};
        for (int i = 0; i < 7; i++) encrypt(s + i * SECTOR, places[i]);

        size = head.size();
        for (bool b : used) size += b ? SECTOR : 0;
        for (auto &g : groups) free.push_back(&g);
        loader = std::thread([this] { load(); });
    }

    ~GameStream() {
        {
            std::lock_guard g(lock);
            stop = true;
        }
        changed.notify_all();
        loader.join();
    }

    void read(uint8_t *out, size_t n) {
        while (n) {
            if (headAt < head.size()) {
                const size_t take = std::min(n, head.size() - headAt);
                memcpy(out, &head[headAt], take);
                headAt += take;
                out += take;
                n -= take;
                continue;
            }
            while (!current || sector == GROUP) next();
            if (!(current->wanted >> sector & 1)) {
                sector++;
                continue;
            }
            const size_t take = std::min<size_t>(n, SECTOR - in);
            memcpy(out, &current->data[sector * SECTOR + in], take);
            in += (uint32_t) take;
            out += take;
            n -= take;
            if (in == SECTOR) {
                in = 0;
                sector++;
            }
        }
    }

    uint64_t size = 0;

private:
    void encrypt(uint8_t *data, uint32_t place) const {
        uint8_t iv[16]{};
        put32(iv + 12, place);
        aes.encrypt(iv, data, data, SECTOR);
    }

    // Reads ahead on its own thread while the processor works on earlier sectors.
    void load() {
        background(18);
        try {
            const uint32_t count = ((uint32_t) used.size() + GROUP - 1) / GROUP;
            for (uint32_t index = 0; index < count; index++) {
                uint64_t wanted = 0;
                for (uint32_t i = 0; i < GROUP && index * GROUP + i < used.size(); i++)
                    if (used[index * GROUP + i]) wanted |= 1ULL << i;
                if (!wanted) continue;
                std::unique_lock g(lock);
                changed.wait(g, [&] { return stop || !free.empty(); });
                if (stop) return;
                SectorGroup *s = free.front();
                free.pop_front();
                g.unlock();
                s->index = index;
                s->wanted = wanted;
                disc.load(*s);
                g.lock();
                ready.push_back(s);
                changed.notify_all();
            }
            throw Error("The disc dump ended early.");
        } catch (...) {
            std::lock_guard g(lock);
            problem = std::current_exception();
            changed.notify_all();
        }
    }

    void next() {
        std::unique_lock g(lock);
        if (current) {
            free.push_back(current);
            current = nullptr;
            changed.notify_all();
        }
        changed.wait(g, [&] { return problem || !ready.empty(); });
        if (ready.empty()) std::rethrow_exception(problem);
        current = ready.front();
        ready.pop_front();
        g.unlock();
        sector = in = 0;
        disc.finish(*current, pool);
        const uint32_t first = (uint32_t) ((disc.partition + PARTITION_HEADER) / SECTOR) + current->index * GROUP;
        pool.run(GROUP, [&](int i) {
            if (current->wanted >> i & 1) encrypt(&current->data[i * SECTOR], first + (uint32_t) i);
        });
    }

    Disc &disc;
    Pool &pool;
    const Aes aes;
    std::vector<bool> used;
    std::vector<uint8_t> head;
    size_t headAt = 0;
    SectorGroup groups[3];
    SectorGroup *current = nullptr;
    uint32_t sector = 0, in = 0;
    std::mutex lock;
    std::condition_variable changed;
    std::deque<SectorGroup *> free, ready;
    std::exception_ptr problem;
    bool stop = false;
    std::thread loader;
};
} // namespace

uint64_t titleIdFor(const std::string &gameId) {
    const uint32_t h = (uint32_t) crc32(0, reinterpret_cast<const Bytef *>(gameId.data()), (uInt) gameId.size());
    const uint32_t high = std::max(0x1000u, h >> 16 & 0xFFFE), low = std::max(0x0100u, h & 0xFF00);
    return 0x0005000200000000ULL | high << 16 | low;
}

void convert(const Conversion &c) {
    background(20);
    Pool pool;
    auto disc = Disc::open(c.disc, c.wiiCommon);
    const uint8_t *h = disc->header.data();
    const uint32_t tmdSize = be32(h + 0x2A4);
    const uint64_t tmdAt = (uint64_t) be32(h + 0x2A8) * 4;
    if (tmdSize < 0x1E4 || tmdAt + tmdSize > PARTITION_HEADER) throw Error("The disc dump is damaged or incomplete.");

    std::vector<std::pair<std::string, uint64_t>> base;
    for (const char *folder : {"code", "content", "meta"}) collect(c.base, folder, base);
    std::string firmware = readFile(c.base + "/code/fw.img"), key = readFile(c.base + "/code/htk.bin");
    std::string meta = readFile(c.base + "/meta/meta.xml"), app = readFile(c.base + "/code/app.xml");
    if (key.size() != 16) throw Error("The base title cannot be used. Choose another one in Settings.");
    patchFirmware(firmware, c.mode);
    rename(meta, app, disc->id, c.title);

    std::vector<PackageFile> files;
    for (auto &[path, size] : base) {
        const std::string name = path.rfind("meta/", 0) == 0 ? path.substr(5) : "";
        const bool replaced = std::any_of(c.artwork.begin(), c.artwork.end(), [&](auto &a) { return a.first == name; });
        if (path == "code/fw.img") files.push_back(fromMemory(path, std::move(firmware)));
        else if (path == "code/app.xml") files.push_back(fromMemory(path, app));
        else if (path == "meta/meta.xml") files.push_back(fromMemory(path, meta));
        else if (!replaced) files.push_back(fromDisk(path, c.base + "/" + path, size));
    }
    for (auto &[name, data] : c.artwork) files.push_back(fromMemory("meta/" + name, data));
    files.push_back(fromMemory("code/rvlt.tik", std::string((const char *) h, 0x2A4)));
    files.push_back(fromMemory("code/rvlt.tmd", std::string((const char *) h + tmdAt, tmdSize)));

    GameStream game(*disc, key, pool);
    for (uint64_t at = 0; at < game.size; at += GameStream::PART) {
        char name[32];
        snprintf(name, sizeof name, "content/hif_%06u.nfs", (unsigned) (at / GameStream::PART));
        files.push_back({name, std::min(GameStream::PART, game.size - at), [&game](uint8_t *out, size_t n) { game.read(out, n); }});
    }

    TitleInfo info;
    info.titleId = hexTag(app, "title_id");
    info.osVersion = hexTag(app, "os_version");
    info.appType = (uint32_t) hexTag(app, "app_type");
    info.groupId = (uint16_t) hexTag(app, "group_id");
    info.version = (uint16_t) hexTag(app, "title_version");
    Packager package(std::move(files), info, c.wiiuCommon);
    const uint64_t total = package.size();
    if (!c.logPath.empty()) {
        if (FILE *lf = fopen(c.logPath.c_str(), "w")) {
            fprintf(lf, "base=%s\ndisc=%s\ndisc_id=%s\ntitle=%s\nmode=%s\n", c.base.c_str(), c.disc.c_str(),
                    disc->id.c_str(), c.title.c_str(), c.mode.c_str());
            fprintf(lf, "tmd_size=%u\ngame_size=%llu\npackage_size=%llu\n", (unsigned) tmdSize,
                    (unsigned long long) game.size, (unsigned long long) total);
            fprintf(lf, "title_id=%016llX\nos_version=%016llX\napp_type=%08X\ngroup_id=%04X\nversion=%u\n",
                    (unsigned long long) info.titleId, (unsigned long long) info.osVersion, (unsigned) info.appType,
                    (unsigned) info.groupId, (unsigned) info.version);
            fprintf(lf, "base_files=%zu\n", base.size());
            for (const auto &[p, sz] : base) fprintf(lf, "  %s (%llu)\n", p.c_str(), (unsigned long long) sz);
            fprintf(lf, "artwork=%zu\n", c.artwork.size());
            for (const auto &[nm, dt] : c.artwork) fprintf(lf, "  meta/%s (%zu)\n", nm.c_str(), dt.size());
            fclose(lf);
        }
    }
    if (c.planned) c.planned(total);
    package.write(c.output, pool, [&](uint64_t done) { return !c.progress || c.progress(done, total); });
}
