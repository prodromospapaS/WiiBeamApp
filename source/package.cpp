#include "package.h"
#include "error.h"
#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <map>
#include <memory>
#include <random>
#include <unistd.h>

namespace {
constexpr uint64_t ALIGN = 0x20;
constexpr uint32_t UNIT = 0x8000;
constexpr uint32_t BLOCK = 0x10000, HASHES = 0x400, BLOCK_DATA = BLOCK - HASHES;
constexpr uint32_t TREE = 4096;                                 // blocks that share one top-level hash
constexpr uint64_t MAX_CONTENT = (uint64_t) (0xBFFFFFFFL * 0.975); // keeps every file below FAT32's 4 GB limit
// Any key works: the package carries it, encrypted with the console's common key.
constexpr Key TITLE_KEY = {0x13, 0x37, 0x13, 0x37, 0x13, 0x37, 0x13, 0x37, 0x13, 0x37, 0x13, 0x37, 0x13, 0x37, 0x13, 0x37};

uint64_t align(uint64_t v, uint64_t to) { return (v + to - 1) / to * to; }

std::string contentName(int id, const char *extension) {
    char s[24];
    snprintf(s, sizeof s, "/%08X.%s", (unsigned) id, extension);
    return s;
}

struct Output {
    int fd;
    explicit Output(const std::string &path) : fd(open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666)) { check(fd >= 0); }
    ~Output() {
        if (fd >= 0) close(fd);
    }
    static void check(bool ok) {
        if (!ok) throw Error("The SD card is full or cannot be written.");
    }
    bool put(const void *data, size_t size) {
        auto *p = static_cast<const uint8_t *>(data);
        while (size) {
            const ssize_t n = ::write(fd, p, size);
            if (n <= 0) return false;
            p += n;
            size -= (size_t) n;
        }
        return true;
    }
    void finish() {
        const int f = fd;
        fd = -1;
        check(close(f) == 0);
    }
};

void save(const std::string &path, const std::string &data) {
    Output f(path);
    Output::check(f.put(data.data(), data.size()));
    f.finish();
}

struct Bytes : std::string { // big-endian fields at fixed places
    explicit Bytes(size_t n) : std::string(n, '\0') {}
    uint8_t *at(size_t o) { return reinterpret_cast<uint8_t *>(data()) + o; }
    void text(size_t o, const char *s) { memcpy(at(o), s, strlen(s)); }
    void copy(size_t o, const void *p, size_t n) { memcpy(at(o), p, n); }
};

std::string certificates() {
    Bytes c(0xA00);
    put32(c.at(0), 0x010003);
    put32(c.at(0x400), 0x010004);
    put32(c.at(0x700), 0x010004);
    c.text(0x240, "Root");
    c.text(0x283, "\x01" "CA00000003");
    c.text(0x540, "Root-CA00000003");
    c.text(0x583, "\x01" "CP0000000b");
    c.text(0x840, "Root-CA00000003");
    c.text(0x883, "\x01" "XS0000000c");
    return c;
}

std::string ticket(uint64_t titleId, const Key &common) {
    static const uint8_t tail[] = {0, 1, 0, 0x14, 0, 0, 0, 0xAC, 0, 0, 0, 0x14, 0, 1, 0, 0x14, 0, 0, 0, 0, 0, 0, 0, 0x28,
                                   0, 0, 0, 1,    0, 0, 0, 0x84, 0, 0, 0, 0x84, 0, 3, 0, 0,    0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 1};
    Bytes t(0x350);
    std::random_device random;
    put32(t.at(0), 0x00010004);
    for (int i = 4; i < 0x104; i++) *t.at(i) = (uint8_t) random();
    t.text(0x140, "Root-CA00000003-XS0000000c");
    *t.at(0x1BC) = 1;
    uint8_t iv[16]{};
    put64(iv, titleId);
    Aes(common.data()).encrypt(iv, TITLE_KEY.data(), t.at(0x1BF), 16);
    *t.at(0x1D1) = 5;
    for (int i = 0x1D2; i < 0x1D8; i++) *t.at(i) = (uint8_t) random();
    put64(t.at(0x1DC), titleId);
    *t.at(0x1E7) = 0x11;
    *t.at(0x1F3) = 5;
    t.copy(0x2A4, tail, sizeof tail);
    return t;
}

bool endsWith(const std::string &s, const std::string &e) {
    return s.size() >= e.size() && !s.compare(s.size() - e.size(), e.size(), e);
}
} // namespace

// -- Layout --------------------------------------------------------------------

Packager::Packager(std::vector<PackageFile> list, const TitleInfo &info, const Key &common)
    : files(std::move(list)), contentOf(files.size(), -1), offsetOf(files.size()), info(info), common(common) {
    assign();
}

// Decides which numbered .app file each file goes into.
void Packager::assign() {
    const uint64_t parent = info.titleId & ~0x0000000F00000000ULL;
    contents.push_back({false, 0, 0, 0, {}}); // the file table
    auto add = [&](bool hashed, uint32_t group, uint64_t owner, uint16_t flags, auto &&matches) {
        bool open = false;
        uint64_t used = 0;
        for (size_t i = 0; i < files.size(); i++) {
            if (contentOf[i] >= 0 || !matches(files[i].path)) continue;
            if (!open || (used && used + files[i].size > MAX_CONTENT)) {
                contents.push_back({hashed, group, owner, flags, {}});
                open = true;
                used = 0;
            }
            used += files[i].size;
            contentOf[i] = (int) contents.size() - 1;
            contents.back().files.push_back((int) i);
        }
    };
    auto is = [](std::string p) { return [p](const std::string &s) { return s == p; }; };
    auto code = [&](auto &&m) { add(false, 0, 0, 0, m); };
    auto meta = [&](auto &&m) { add(true, 0x400, 0, 0x40, m); };
    code(is("code/app.xml"));
    code(is("code/cos.xml"));
    meta(is("meta/meta.xml"));
    for (const char *own : {"meta/bootMovie.h264", "meta/bootLogoTex.tga", "meta/Manual.bfma"}) meta(is(own));
    meta([](const std::string &s) { return s.rfind("meta/", 0) == 0; });
    for (size_t i = 0; i < files.size(); i++) // every program gets its own
        if (files[i].path.rfind("code/", 0) == 0 && (endsWith(files[i].path, ".rpx") || endsWith(files[i].path, ".rpl")))
            code(is(files[i].path));
    add(true, 0, 0, 0, is("code/preload.txt"));
    for (const char *own : {"code/fw.img", "code/fw.tmd", "code/htk.bin", "code/rvlt.tik", "code/rvlt.tmd"}) code(is(own));
    code([](const std::string &s) { return s.rfind("code/", 0) == 0; });
    add(true, info.groupId, parent, 0x400, [](const std::string &s) { return s.rfind("content/", 0) == 0; });

    for (size_t i = 0; i < files.size(); i++)
        if (contentOf[i] < 0) throw Error("The base title has an unexpected file: " + files[i].path);
    for (auto &c : contents) {
        for (int f : c.files) {
            offsetOf[f] = c.length;
            c.length += align(files[f].size, ALIGN);
        }
        c.stored = c.hashed ? (uint64_t) c.blocks() * BLOCK : align(c.length, UNIT);
    }
    if (contents.size() > 0xFFFF) throw Error("The base title has too many files.");
}

std::string Packager::fileTable() const {
    // The folders and files as a tree, files before folders.
    struct Folder {
        std::map<std::string, Folder> folders;
        std::vector<int> files;
        int content = -1;
    } root;
    for (size_t i = 0; i < files.size(); i++) {
        Folder *f = &root;
        size_t at = 0;
        for (size_t slash; (slash = files[i].path.find('/', at)) != std::string::npos; at = slash + 1) {
            f = &f->folders[files[i].path.substr(at, slash - at)];
            if (f->content < 0) f->content = contentOf[i];
        }
        f->files.push_back((int) i);
    }

    std::string entries, names(1, '\0');
    auto entry = [&](uint8_t type, const std::string &name, uint32_t a, uint32_t b, uint32_t flags, uint32_t content) {
        uint8_t e[16];
        put32(e, (uint32_t) type << 24 | (uint32_t) names.size());
        put32(e + 4, a);
        put32(e + 8, b);
        put16(e + 12, flags);
        put16(e + 14, content);
        entries.append((const char *) e, 16);
        names += name;
        names += '\0';
    };
    entries.assign(16, '\0');
    entries[0] = 1;
    std::function<void(const Folder &, uint32_t)> walk = [&](const Folder &f, uint32_t self) {
        for (int i : f.files) {
            const std::string &p = files[i].path;
            entry(endsWith(p, "nfs") ? 2 : 0, p.substr(p.rfind('/') + 1), (uint32_t) (offsetOf[i] >> 5), (uint32_t) files[i].size,
                  contents[contentOf[i]].flags, (uint32_t) contentOf[i]);
        }
        for (auto &[name, child] : f.folders) {
            const uint32_t at = (uint32_t) (entries.size() / 16);
            entry(1, name, self, 0, contents[child.content].flags, (uint32_t) child.content);
            walk(child, at);
            put32(&entries[at * 16 + 8], (uint32_t) (entries.size() / 16)); // the first entry after this folder
        }
    };
    walk(root, 0);
    put32(&entries[8], (uint32_t) (entries.size() / 16));

    Bytes head(0x20 + contents.size() * 0x20);
    head.text(0, "FST");
    put32(head.at(4), 0x20);
    put32(head.at(8), (uint32_t) contents.size());
    uint64_t position = 2;
    for (size_t i = 1; i < contents.size(); i++) {
        const Content &c = contents[i];
        const uint64_t units = c.stored / UNIT;
        const uint64_t shown = c.hashed ? units - std::min(units, (units / 64 + 1) * 2) : units;
        uint8_t *e = head.at(0x20 + i * 0x20);
        put32(e, (uint32_t) position);
        put32(e + 4, (uint32_t) shown);
        put64(e + 8, c.parent);
        put32(e + 16, c.group);
        e[20] = c.hashed ? 2 : 1;
        position += units;
    }
    std::string table = head + entries + names;
    table.resize(align(table.size(), UNIT));
    return table;
}

uint64_t Packager::size() const {
    uint64_t n = fileTable().size() + 0x10000;
    for (auto &c : contents) n += c.stored + (c.hashed ? (c.blocks() / TREE + 1) * 20 : 0);
    return n;
}

// -- Contents ------------------------------------------------------------------

// The files of one content as a single stream, padded between files and after the last one.
struct Packager::Reader {
    const Packager &p;
    const Content &c;
    size_t file = 0;
    uint64_t in = 0;
    void read(uint8_t *out, size_t size) {
        while (size && file < c.files.size()) {
            const PackageFile &f = p.files[c.files[file]];
            const uint64_t padded = align(f.size, ALIGN);
            if (in < f.size) {
                const size_t n = (size_t) std::min<uint64_t>(size, f.size - in);
                f.read(out, n);
                in += n;
                out += n;
                size -= n;
            } else {
                const size_t n = (size_t) std::min<uint64_t>(size, padded - in);
                memset(out, 0, n);
                in += n;
                out += n;
                size -= n;
            }
            if (in == padded) {
                in = 0;
                file++;
            }
        }
        memset(out, 0, size);
    }
};

void Packager::writePlain(const std::string &folder, int id) {
    Content &c = contents[id];
    std::string data = id ? std::string(c.stored, '\0') : fileTable();
    auto *p = reinterpret_cast<uint8_t *>(data.data());
    if (id) Reader{*this, c}.read(p, data.size());
    c.stored = data.size();
    c.hash = sha1(p, data.size());
    uint8_t iv[16]{};
    put16(iv, (uint32_t) id);
    Aes(TITLE_KEY.data()).encrypt(iv, p, p, data.size());
    save(folder + contentName(id, "app"), data);
    written += data.size();
}

// Each 64 KB block starts with hashes that depend on up to 256 MB of data after it. Those blocks wait in memory, so
// the SD card is written from start to end without going back.
void Packager::writeHashed(const std::string &folder, int id, Pool &pool, const std::function<bool(uint64_t)> &progress) {
    Content &c = contents[id];
    const uint32_t blocks = c.blocks(), room = std::min(blocks, TREE);
    Buffer ring = buffer((size_t) room * BLOCK);
    Output out(folder + contentName(id, "app"));

    struct {
        std::mutex lock;
        std::condition_variable changed;
        uint32_t ready = 0, saved = 0; // in blocks
        bool stop = false, failed = false;
    } s;
    std::thread writer([&] {
        background(18);
        std::unique_lock g(s.lock);
        while (true) {
            s.changed.wait(g, [&] { return s.stop || s.ready > s.saved; });
            if (s.stop || s.saved == blocks) return;
            const uint32_t at = s.saved, n = std::min({s.ready - at, 32u, TREE - at % TREE});
            g.unlock();
            const bool ok = out.put(&ring[(size_t) (at % TREE) * BLOCK], (size_t) n * BLOCK);
            g.lock();
            if (ok) s.saved += n;
            else s.failed = true;
            s.changed.notify_all();
            if (!ok || s.saved == blocks) return;
        }
    });
    struct Join { // also when something throws
        decltype(s) &state;
        std::thread &thread;
        ~Join() {
            {
                std::lock_guard g(state.lock);
                state.stop = true;
            }
            state.changed.notify_all();
            if (thread.joinable()) thread.join();
        }
    } join{s, writer};
    auto wait = [&](uint32_t upTo) {
        while (true) {
            std::unique_lock g(s.lock);
            s.changed.wait_for(g, std::chrono::milliseconds(200), [&] { return s.failed || s.saved >= upTo; });
            Output::check(!s.failed);
            const bool done = s.saved >= upTo;
            const uint64_t bytes = written + (uint64_t) s.saved * BLOCK;
            g.unlock();
            if (!progress(bytes)) throw Stopped{};
            if (done) return;
        }
    };

    const Aes aes(TITLE_KEY.data());
    Reader reader{*this, c};
    std::vector<Sha1> h0(TREE), h1(256), h2(16);
    std::string h3;
    // One more hash than strictly needed when the data ends exactly at a boundary, as NUSPacker does.
    for (uint32_t base = 0; base <= blocks; base += TREE) {
        const uint32_t count = std::min(TREE, blocks - base);
        std::fill(h0.begin(), h0.end(), Sha1{});
        std::fill(h1.begin(), h1.end(), Sha1{});
        std::fill(h2.begin(), h2.end(), Sha1{});
        for (uint32_t b = 0; b < count;) {
            const uint32_t n = std::min(32u, count - b);
            if (base) wait(base + b + n - TREE);
            else if (!progress(written)) throw Stopped{};
            for (uint32_t i = 0; i < n; i++) reader.read(&ring[(size_t) (b + i) * BLOCK + HASHES], BLOCK_DATA);
            pool.run((int) n, [&](int i) {
                uint8_t *data = &ring[(size_t) (b + i) * BLOCK + HASHES];
                h0[b + i] = sha1(data, BLOCK_DATA);
                aes.encrypt(h0[b + i].data(), data, data, BLOCK_DATA);
            });
            b += n;
        }
        for (uint32_t i = 0; i < 256; i++)
            if (base / 16 + i <= blocks / 16) h1[i] = sha1(&h0[i * 16], 320);
        for (uint32_t i = 0; i < 16; i++)
            if (base / 256 + i <= blocks / 256) h2[i] = sha1(&h1[i * 16], 320);
        h3.append((const char *) sha1(h2.data(), 320).data(), 20);
        pool.run((int) count, [&](int b) {
            uint8_t *head = &ring[(size_t) b * BLOCK], iv[16]{};
            memset(head, 0, HASHES);
            memcpy(head, &h0[b / 16 * 16], 320);
            memcpy(head + 320, &h1[b / 256 * 16], 320);
            memcpy(head + 640, h2.data(), 320);
            head[1] ^= (uint8_t) id;
            put16(iv, (uint32_t) id);
            aes.encrypt(iv, head, head, HASHES);
        });
        {
            std::lock_guard g(s.lock);
            s.ready = base + count;
        }
        s.changed.notify_all();
    }
    wait(blocks);
    writer.join();
    out.finish();
    c.hash = sha1(h3.data(), h3.size());
    save(folder + contentName(id, "h3"), h3);
    written += c.stored;
}

void Packager::write(const std::string &folder, Pool &pool, const std::function<bool(uint64_t)> &progress) {
    written = 0;
    for (int i = 1; i < (int) contents.size(); i++) {
        if (contents[i].hashed) writeHashed(folder, i, pool, progress);
        else writePlain(folder, i);
        if (!progress(written)) throw Stopped{};
    }
    writePlain(folder, 0);

    Bytes list(contents.size() * 0x30), infos(0x40 * 0x24), tmd(0x204);
    for (size_t i = 0; i < contents.size(); i++) {
        uint8_t *e = list.at(i * 0x30);
        put32(e, (uint32_t) i);
        put16(e + 4, (uint32_t) i);
        put16(e + 6, contents[i].hashed ? 0x2003 : 0x2001);
        put64(e + 8, contents[i].stored);
        memcpy(e + 16, contents[i].hash.data(), 20);
    }
    put16(infos.at(2), (uint32_t) contents.size());
    infos.copy(4, sha256(list.data(), list.size()).data(), 32);
    put32(tmd.at(0), 0x00010004);
    tmd.text(0x140, "Root-CA00000003-CP0000000b");
    *tmd.at(0x180) = 1;
    put64(tmd.at(0x184), info.osVersion);
    put64(tmd.at(0x18C), info.titleId);
    put32(tmd.at(0x194), 0x100);
    put16(tmd.at(0x198), info.groupId);
    put32(tmd.at(0x19A), info.appType);
    put16(tmd.at(0x1DC), info.version);
    put16(tmd.at(0x1DE), (uint32_t) contents.size());
    tmd.copy(0x1E4, sha256(infos.data(), infos.size()).data(), 32);

    save(folder + "/title.cert", certificates());
    save(folder + "/title.tik", ticket(info.titleId, common));
    save(folder + "/title.tmd", tmd + infos + list);
}
