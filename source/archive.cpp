#include "archive.h"
#include "json.h"
#include "net.h"
#include "zip.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <strings.h>
#include <sys/stat.h>
#include <tuple>

namespace archive {

const std::vector<std::string> DEFAULT_ITEMS = {
    "Wii-Redump-2024-Individual-Games-Part1", "Wii-Redump-2024-Individual-Games-Part2",
    "Wii-Redump-2024-Individual-Games-Part3", "Wii-Redump-2024-Individual-Games-Part4",
    "Wii-Redump-2024-Individual-Games-Part5", "Wii-Redump-2024-Individual-Games-Part6",
};

namespace {
constexpr const char *METADATA = "https://archive.org/metadata/";
constexpr const char *DOWNLOAD = "https://archive.org/download/";
constexpr long CACHE_MAX_AGE = 7 * 24 * 3600;

const char *REGION_TAGS[] = {"USA",    "Europe", "Japan",     "Korea",  "Australia", "World",
                             "Taiwan", "Hong Kong", "China",   "Brazil", "Scandinavia",
                             "Russia", "Germany", "France",    "Spain",  "Italy",     "Netherlands"};
const char *ARTICLES[] = {"The", "A", "An", "Die", "Der", "Das", "Le", "La", "Les", "L'", "El", "Los", "Las", "Il"};

// id[3] -> preferred region letters, for picking a GameTDB id when several match a title.
const std::map<std::string, std::string> REGION_ID_PREF = {
    {"USA", "EN"}, {"Europe", "PXYZDFSIHU"}, {"Japan", "J"}, {"Korea", "KQT"}, {"Australia", "UP"},
    {"World", "EPJ"}, {"Germany", "DP"}, {"France", "FP"}, {"Spain", "SP"}, {"Italy", "IP"}, {"UK", "P"},
    {"Netherlands", "HP"}, {"Scandinavia", "P"}, {"Russia", "RP"}, {"Taiwan", "W"}, {"China", "C"}, {"Asia", "KWJ"}};

std::map<std::string, std::string> genreById;         // id -> genre
std::map<std::string, std::string> descById;          // id -> synopsis
std::map<std::string, std::string> controllerById;    // id -> recommended MODES key
std::map<std::string, std::vector<std::string>> byNorm; // normalized title -> ids
std::once_flag dataOnce;

std::string lower(std::string s) {
    for (char &c : s)
        if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t");
    size_t b = s.find_last_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> splitComma(const std::string &s) {
    std::vector<std::string> out;
    for (size_t at = 0; at <= s.size();) {
        size_t end = std::min(s.find(',', at), s.size());
        out.push_back(trim(s.substr(at, end - at)));
        if (end == s.size()) break;
        at = end + 1;
    }
    return out;
}

bool endsWith(const std::string &s, const std::string &suffix) {
    return s.size() >= suffix.size() && lower(s.substr(s.size() - suffix.size())) == lower(suffix);
}

std::string readFile(const std::string &path) {
    std::string text;
    if (FILE *f = fopen(path.c_str(), "rb")) {
        char chunk[65536];
        for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) text.append(chunk, n);
        fclose(f);
    }
    return text;
}

// "Legend of Zelda, The - Twilight Princess" -> "The Legend of Zelda - Twilight Princess".
std::string moveArticle(const std::string &title) {
    for (size_t at = 0; (at = title.find(", ", at)) != std::string::npos; at++) {
        const std::string rest = title.substr(at + 2);
        for (const char *art : ARTICLES) {
            const std::string a = art;
            if (rest == a || rest.compare(0, a.size() + 3, a + std::string(" - ")) == 0) {
                const std::string base = title.substr(0, at);
                const std::string after = rest.substr(a.size());
                const std::string sep = a.back() == '\'' ? "" : " ";
                return a + sep + base + after;
            }
        }
    }
    return title;
}

std::string norm(const std::string &s) {
    std::string m = lower(moveArticle(s));
    std::string out;
    for (size_t i = 0; i < m.size(); i++) {
        if (m.compare(i, 1, "&") == 0) {
            out += "and";
        } else if (std::isalnum((unsigned char) m[i])) {
            out += m[i];
        }
    }
    return out;
}

// A languages group like "En,Fr,Pt-BR": each token is Uppercase+lowercase, with an optional "-Xxx".
bool looksLikeLanguages(const std::string &g) {
    if (g.empty()) return false;
    for (const std::string &tok : splitComma(g)) {
        if (tok.size() < 2) return false;
        if (!(tok[0] >= 'A' && tok[0] <= 'Z') || !(tok[1] >= 'a' && tok[1] <= 'z')) return false;
        size_t i = 2;
        if (i < tok.size()) {
            if (tok[i] != '-') return false;
            for (i++; i < tok.size(); i++)
                if (!std::isalpha((unsigned char) tok[i])) return false;
        }
    }
    return true;
}

std::vector<std::string> parenGroups(const std::string &s) {
    std::vector<std::string> out;
    for (size_t at = 0; (at = s.find('(', at)) != std::string::npos;) {
        size_t end = s.find(')', at);
        if (end == std::string::npos) break;
        out.push_back(s.substr(at + 1, end - at - 1));
        at = end + 1;
    }
    return out;
}

struct Parsed {
    std::string title, region, languages, version;
};

Parsed parseRedumpName(const std::string &name) {
    std::string stem = name;
    for (const char *ext : {".zip", ".rvz", ".iso", ".wbfs", ".wia"})
        if (endsWith(stem, ext)) {
            stem = stem.substr(0, stem.size() - strlen(ext));
            break;
        }
    std::string titlePart = trim(stem.substr(0, std::min(stem.find(" ("), stem.size())));
    std::vector<std::string> groups = parenGroups(stem);

    std::string region;
    for (const auto &g : groups) {
        std::vector<std::string> parts = splitComma(lower(g));
        for (const char *tag : REGION_TAGS)
            if (std::find(parts.begin(), parts.end(), lower(tag)) != parts.end()) {
                region = tag;
                break;
            }
        if (!region.empty()) break;
    }
    if (region.empty() && !groups.empty()) region = trim(groups[0]);

    std::string languages, version;
    std::vector<std::string> versionBits;
    for (size_t i = 1; i < groups.size(); i++) {
        std::string gs = trim(groups[i]);
        if (languages.empty() && looksLikeLanguages(gs)) languages = gs;
        else versionBits.push_back(gs);
    }
    for (size_t i = 0; i < versionBits.size(); i++) version += (i ? ", " : "") + versionBits[i];

    return {moveArticle(titlePart), region.empty() ? "Other" : region, languages, version};
}

bool containsWord(const std::string &hay, const char *word) {
    const std::string w = word;
    for (size_t at = 0; (at = hay.find(w, at)) != std::string::npos; at++) {
        bool leftOk = at == 0 || !std::isalpha((unsigned char) hay[at - 1]);
        size_t r = at + w.size();
        bool rightOk = r >= hay.size() || !std::isalpha((unsigned char) hay[r]);
        if (leftOk && rightOk) return true;
    }
    return false;
}

bool isNonRetail(const std::string &name) {
    for (const auto &g : parenGroups(name)) {
        std::string gl = lower(g);
        for (const char *k : {"demo", "kiosk", "beta", "proto", "sample", "promo", "preview", "not for resale",
                              "test program", "debug", "alpha", "prerelease", "pre-release"})
            if (containsWord(gl, k)) return true;
    }
    return false;
}

int revOf(const std::string &s) {
    std::string l = lower(s);
    for (size_t at = 0; (at = l.find("rev", at)) != std::string::npos; at++) {
        size_t i = at + 3;
        while (i < l.size() && l[i] == ' ') i++;
        if (i < l.size() && std::isdigit((unsigned char) l[i])) return atoi(l.c_str() + i);
    }
    return 0;
}

bool isReissue(const std::string &s) {
    std::string l = lower(s);
    for (const char *k : {"selects", "essentials", "player's choice", "players choice", "player s choice", "bundle",
                          "re-release", "rerelease", "special edition", "limited edition"})
        if (l.find(k) != std::string::npos) return true;
    return false;
}

std::string lookupGenre(const std::string &id) {
    if (id.empty()) return "";
    std::string gid = id;
    for (char &c : gid) c = (char) std::toupper((unsigned char) c);
    if (auto it = genreById.find(gid); it != genreById.end()) return it->second;
    for (int len : {4, 3})
        if ((int) gid.size() >= len) {
            std::string pref = gid.substr(0, len);
            for (const auto &kv : genreById)
                if (kv.first.compare(0, len, pref) == 0) return kv.second;
        }
    return "";
}

std::string resolveId(const std::string &title, const std::string &region) {
    auto it = byNorm.find(norm(title));
    if (it == byNorm.end()) {
        const std::string short_ = title.substr(0, std::min(title.find(" - "), title.size()));
        if (short_ != title) it = byNorm.find(norm(short_));
    }
    if (it == byNorm.end()) return "";
    const std::vector<std::string> &ids = it->second;
    std::string first = splitComma(region)[0];
    auto pref = REGION_ID_PREF.find(first);
    if (pref != REGION_ID_PREF.end())
        for (char ch : pref->second)
            for (const auto &gid : ids)
                if (gid.size() >= 4 && gid[3] == ch) return gid;
    return ids.front();
}

std::string fnvKey(const std::string &s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[20];
    snprintf(buf, sizeof buf, "a_%014llx", (unsigned long long) (h & 0xFFFFFFFFFFFFFFULL));
    return buf;
}

std::string percentEncode(const std::string &s) {
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char) c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

Disc makeDisc(const std::string &item, const std::string &name, uint64_t size, const std::string &md5) {
    Parsed p = parseRedumpName(name);
    Disc d;
    d.itemId = item;
    d.name = name;
    d.size = size;
    d.md5 = md5;
    d.key = fnvKey(item + "/" + name);
    d.cleanTitle = p.title;
    d.region = p.region;
    d.languages = p.languages;
    d.version = p.version;
    d.gameId = resolveId(p.title, p.region);
    d.genre = d.gameId.empty() ? "" : lookupGenre(d.gameId);
    std::string suffix;
    if (!d.region.empty() && d.region != "Other") suffix = d.region;
    if (!d.version.empty()) suffix += (suffix.empty() ? "" : ", ") + d.version;
    d.title = suffix.empty() ? d.cleanTitle : d.cleanTitle + " (" + suffix + ")";
    return d;
}

using Rank = std::tuple<int, int, int, int, uint64_t>;
Rank rankOf(const Disc &d) {
    int rev = revOf(d.version.empty() ? d.name : d.version);
    std::vector<std::string> langs = d.languages.empty() ? std::vector<std::string>{} : splitComma(lower(d.languages));
    std::string reg = lower(d.region);
    int hasEn = (std::find(langs.begin(), langs.end(), "en") != langs.end() || reg == "usa" || reg == "australia" || reg == "uk") ? 1 : 0;
    int cleanRetail = isReissue(d.version.empty() ? d.name : d.version) ? 0 : 1;
    return {rev, hasEn, cleanRetail, (int) langs.size(), d.size};
}

} // namespace

std::string Disc::downloadUrl() const {
    return DOWNLOAD + percentEncode(itemId) + "/" + percentEncode(name);
}

std::string Disc::variantLabel(bool recommended) const {
    std::string tag;
    if (isNonRetail(name)) {
        for (const auto &g : parenGroups(name)) {
            std::string gl = lower(g);
            for (const char *k : {"demo", "kiosk", "beta", "proto", "sample", "promo", "preview", "not for resale",
                                  "test program", "debug", "alpha", "prerelease", "pre-release"}) {
                if (containsWord(gl, k)) {
                    tag = g;
                    break;
                }
            }
            if (!tag.empty()) break;
        }
        if (tag.empty()) tag = "Demo/Preview";
    }
    std::string base;
    if (!version.empty()) base = version;
    if (!languages.empty()) base += (base.empty() ? "" : " · ") + languages;
    if (base.empty()) base = tag.empty() ? "Standard release" : "";
    if (!tag.empty()) base = base.empty() ? tag : tag + " · " + base;
    return recommended ? base + " (Recommended)" : base;
}

void initData() {
    std::call_once(dataOnce, [] {
        for (const auto &line : [] {
                 std::vector<std::string> out;
                 std::string text = readFile("/vol/content/titles.txt");
                 for (size_t at = 0; at < text.size();) {
                     size_t end = std::min(text.find('\n', at), text.size());
                     std::string l = text.substr(at, end - at);
                     if (!l.empty() && l.back() == '\r') l.pop_back();
                     if (!l.empty()) out.push_back(l);
                     at = end + 1;
                 }
                 return out;
             }()) {
            size_t at = line.find(" = ");
            if (at == std::string::npos) continue;
            std::string id = line.substr(0, at), title = line.substr(at + 3);
            if (id.size() == 6) byNorm[norm(title)].push_back(id);
        }
        try {
            json::Value root = json::parse(readFile("/vol/content/genres.json"));
            if (root.isObject())
                for (const auto &kv : root.object) genreById[kv.first] = kv.second.asString();
        } catch (const Error &) {
        }
        try {
            std::string text = readFile("/vol/content/wii-descs.txt");
            for (size_t at = 0; at < text.size();) {
                size_t end = std::min(text.find('\n', at), text.size());
                std::string l = text.substr(at, end - at);
                at = end + 1;
                if (l.empty() || l[0] == '#') continue;
                size_t tab = l.find('\t');
                if (tab == 6) descById[l.substr(0, 6)] = l.substr(tab + 1);
            }
        } catch (const Error &) {
        }
        try {
            std::string text = readFile("/vol/content/wii-controllers.txt");
            for (size_t at = 0; at < text.size();) {
                size_t end = std::min(text.find('\n', at), text.size());
                std::string l = trim(text.substr(at, end - at));
                at = end + 1;
                if (l.empty() || l[0] == '#') continue;
                size_t tab = l.find('\t');
                if (tab == 6) controllerById[l.substr(0, 6)] = l.substr(tab + 1);
            }
        } catch (const Error &) {
        }
    });
}

// -- Catalog ------------------------------------------------------------------

void Catalog::build(const std::vector<Disc> &all) {
    std::map<std::string, std::vector<Disc>> buckets;
    std::vector<std::string> order;
    for (const auto &d : all) {
        std::string gkey = d.gameId.empty() ? lower(d.region) + ":" + norm(d.cleanTitle) : [] (std::string s) {
            for (char &c : s) c = (char) std::toupper((unsigned char) c);
            return s;
        }(d.gameId);
        if (buckets.find(gkey) == buckets.end()) order.push_back(gkey);
        buckets[gkey].push_back(d);
    }
    std::vector<std::vector<Disc>> nextGroups;
    std::vector<Disc> nextPrimary;
    std::map<std::string, int> nextKeyGroup;
    for (const auto &gk : order) {
        std::vector<Disc> bucket = buckets[gk];
        std::sort(bucket.begin(), bucket.end(), [](const Disc &a, const Disc &b) {
            const bool na = isNonRetail(a.name);
            const bool nb = isNonRetail(b.name);
            if (na != nb) return !na;
            return rankOf(a) > rankOf(b);
        });
        int gi = (int) nextGroups.size();
        for (const auto &d : bucket) nextKeyGroup[d.key] = gi;
        nextPrimary.push_back(bucket.front());
        nextGroups.push_back(std::move(bucket));
    }
    std::sort(nextPrimary.begin(), nextPrimary.end(), [](const Disc &a, const Disc &b) {
        if (int c = strcasecmp(a.cleanTitle.c_str(), b.cleanTitle.c_str())) return c < 0;
        if (int c = strcasecmp(a.region.c_str(), b.region.c_str())) return c < 0;
        return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    std::lock_guard guard(lock);
    groups = std::move(nextGroups);
    primaryList = std::move(nextPrimary);
    keyGroup = std::move(nextKeyGroup);
}

std::optional<Disc> Catalog::find(const std::string &key) const {
    std::lock_guard guard(lock);
    auto it = keyGroup.find(key);
    if (it == keyGroup.end()) return std::nullopt;
    for (const auto &d : groups[it->second])
        if (d.key == key) return d;
    return std::nullopt;
}

std::vector<Disc> Catalog::variants(const std::string &key) const {
    std::lock_guard guard(lock);
    auto it = keyGroup.find(key);
    if (it == keyGroup.end()) return {};
    return groups[it->second];
}

namespace {
std::string cachePath(const std::string &home) { return home + "/archive_catalog.txt"; }

struct RawEntry {
    std::string item, name, md5;
    uint64_t size;
};

bool readCache(const std::string &home, std::vector<RawEntry> &out) {
    const std::string path = cachePath(home);
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return false;
    if (time(nullptr) - st.st_mtime > CACHE_MAX_AGE) return false;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char line[1024];
    bool itemsOk = false;
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        if (!l.empty() && l.back() == '\n') l.pop_back();
        if (l.rfind("items\t", 0) == 0) {
            itemsOk = l.substr(6) == [] {
                std::string j;
                for (size_t i = 0; i < DEFAULT_ITEMS.size(); i++) j += (i ? "," : "") + DEFAULT_ITEMS[i];
                return j;
            }();
            continue;
        }
        size_t a = l.find('\t');
        if (a == std::string::npos) continue;
        size_t b = l.find('\t', a + 1);
        size_t c = l.find('\t', b + 1);
        if (b == std::string::npos || c == std::string::npos) continue;
        RawEntry e;
        e.item = l.substr(0, a);
        e.name = l.substr(a + 1, b - a - 1);
        e.size = strtoull(l.substr(b + 1, c - b - 1).c_str(), nullptr, 10);
        e.md5 = l.substr(c + 1);
        out.push_back(std::move(e));
    }
    fclose(f);
    return itemsOk && !out.empty();
}

void writeCache(const std::string &home, const std::vector<RawEntry> &entries) {
    const std::string tmp = cachePath(home) + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    std::string items;
    for (size_t i = 0; i < DEFAULT_ITEMS.size(); i++) items += (i ? "," : "") + DEFAULT_ITEMS[i];
    fprintf(f, "items\t%s\n", items.c_str());
    for (const auto &e : entries)
        fprintf(f, "%s\t%s\t%llu\t%s\n", e.item.c_str(), e.name.c_str(), (unsigned long long) e.size, e.md5.c_str());
    fclose(f);
    rename(tmp.c_str(), cachePath(home).c_str());
}

std::vector<RawEntry> fetchItem(const std::string &item, const std::function<bool()> &proceed) {
    std::vector<RawEntry> out;
    std::string body = net::fetch(METADATA + item, proceed);
    if (body.empty()) return out;
    json::Value root = json::parse(body);
    const json::Value *files = root.find("files");
    if (!files || !files->isArray()) return out;
    for (const auto &fv : files->array) {
        const json::Value *name = fv.find("name");
        if (!name || !endsWith(name->asString(), ".zip")) continue;
        const json::Value *size = fv.find("size");
        const json::Value *md5 = fv.find("md5");
        out.push_back({item, name->asString(), md5 ? md5->asString() : "", (uint64_t) (size ? size->asInt() : 0)});
    }
    return out;
}
} // namespace

std::string coverIdFor(const std::string &name, const std::string &region) {
    initData();
    return resolveId(name, region);
}

std::string synopsisFor(const std::string &id) {
    initData();
    if (id.size() < 3) return "";
    if (auto it = descById.find(id); it != descById.end()) return it->second;
    for (const auto &kv : descById) // another region's revision of the same game (same 3-char serial)
        if (kv.first.compare(0, 3, id, 0, 3) == 0) return kv.second;
    return "";
}

std::string recommendedControllerFor(const std::string &id) {
    initData();
    if (id.size() < 3) return "";
    if (auto it = controllerById.find(id); it != controllerById.end()) return it->second;
    for (const auto &kv : controllerById) // another region's revision of the same game (same 3-char serial)
        if (kv.first.compare(0, 3, id, 0, 3) == 0) return kv.second;
    return "";
}

void Catalog::load(bool hideNonRetail, const std::function<bool()> &proceed, bool forceRefresh) {
    std::lock_guard loadGuard(loadLock);
    if (!forceRefresh && loaded()) return;
    initData();
    std::vector<RawEntry> entries;
    if (!forceRefresh) readCache(home, entries);

    if (entries.empty()) {
        std::string problem;
        int consecutiveFailures = 0;
        for (const auto &item : DEFAULT_ITEMS) {
            if (proceed && !proceed()) throw Stopped{};
            try {
                auto part = fetchItem(item, proceed);
                entries.insert(entries.end(), part.begin(), part.end());
                consecutiveFailures = 0;
            } catch (const Stopped &) {
                throw;
            } catch (const std::exception &e) {
                if (problem.empty()) problem = e.what();
                // If offline, fail fast instead of stalling startup across all 6 Archive.org items.
                if (entries.empty() && ++consecutiveFailures >= 2) break;
            }
        }
        if (entries.empty()) throw Error(problem.empty() ? "The Archive.org catalog could not be loaded." : problem);
        writeCache(home, entries);
    }

    std::vector<Disc> all;
    all.reserve(entries.size());
    std::vector<Disc> nonRetail;
    std::set<std::string> retailKeys;
    auto groupKeyOf = [](const Disc &d) {
        if (d.gameId.empty()) return lower(d.region) + ":" + norm(d.cleanTitle);
        std::string s = d.gameId;
        for (char &c : s) c = (char) std::toupper((unsigned char) c);
        return s;
    };
    for (const auto &e : entries) {
        Disc d = makeDisc(e.item, e.name, e.size, e.md5);
        if (hideNonRetail && isNonRetail(e.name)) {
            nonRetail.push_back(std::move(d));
        } else {
            if (hideNonRetail) retailKeys.insert(groupKeyOf(d));
            all.push_back(std::move(d));
        }
    }
    if (hideNonRetail) {
        // Keep demos/previews attached under their full game's Versions picker; standalone ones stay hidden.
        for (auto &d : nonRetail) {
            if (retailKeys.count(groupKeyOf(d))) all.push_back(std::move(d));
        }
    }
    build(all);
}

// -- Account & download -------------------------------------------------------

std::vector<std::string> authHeaders(const Account &a) {
    std::vector<std::string> out;
    if (!a.loggedInUser.empty() && !a.loggedInSig.empty())
        out.push_back("Cookie: logged-in-user=" + a.loggedInUser + "; logged-in-sig=" + a.loggedInSig);
    if (!a.s3Access.empty() && !a.s3Secret.empty()) out.push_back("Authorization: LOW " + a.s3Access + ":" + a.s3Secret);
    return out;
}

void login(Account &a, const std::string &email, const std::string &password) {
    const std::string e = trim(email);
    if (e.empty() || password.empty()) throw net::AuthError("Enter both your Archive.org email and password.");
    std::string body;
    try {
        body = net::post("https://archive.org/services/xauthn/?op=login", {{"email", e}, {"password", password}}, {},
                         [] { return true; });
    } catch (const std::exception &ex) {
        throw Error(std::string("Could not reach the Archive.org sign-in service: ") + ex.what());
    }
    json::Value r;
    try {
        r = json::parse(body);
    } catch (const Error &) {
        throw Error("Archive.org returned an unexpected reply.");
    }
    const json::Value *success = r.find("success");
    const json::Value *values = r.find("values");
    if (!success || !success->asBool()) {
        std::string reason = values && values->find("reason") ? values->find("reason")->asString()
                             : r.find("error")                ? r.find("error")->asString()
                                                              : "unknown_error";
        if (reason == "account_not_found") throw net::AuthError("Account not found. Check your email address.");
        if (reason == "account_bad_password") throw net::AuthError("Incorrect password. Check it and try again.");
        throw net::AuthError("Archive.org sign-in failed (" + reason + ").");
    }
    const json::Value *cookies = values ? values->find("cookies") : nullptr;
    const json::Value *s3 = values ? values->find("s3") : nullptr;
    auto get = [](const json::Value *obj, const char *key) { return obj && obj->find(key) ? obj->find(key)->asString() : ""; };
    a.loggedInUser = get(cookies, "logged-in-user");
    a.loggedInSig = get(cookies, "logged-in-sig");
    a.s3Access = get(s3, "access");
    a.s3Secret = get(s3, "secret");
    a.screenname = values && values->find("screenname") ? values->find("screenname")->asString() : e;
    a.enabled = true;
}

namespace {
std::string zipPathFor(const Disc &d, const std::string &downloadsDir) {
    std::string base = d.name;
    if (size_t slash = base.find_last_of("/\\"); slash != std::string::npos) base = base.substr(slash + 1);
    return downloadsDir + "/" + base;
}
// Named by the disc's own key: revisions of one game share a game ID, so the ID alone could pick the wrong image.
std::string imageStem(const Disc &d, const std::string &downloadsDir) { return downloadsDir + "/" + d.key; }
} // namespace

std::string keptImage(const Disc &d, const std::string &downloadsDir) {
    for (const char *ext : {".iso", ".wbfs", ".rvz", ".wia"}) {
        const std::string path = imageStem(d, downloadsDir) + ext;
        struct stat st {};
        if (stat(path.c_str(), &st) == 0) return path;
    }
    return "";
}

void removePartialDownload(const Disc &d, const std::string &downloadsDir) {
    const std::string part = zipPathFor(d, downloadsDir) + ".part";
    net::removeSplit(part);
    remove((part + ".ranges").c_str());
}

std::string fetchGame(const Disc &d, const Account &a, const std::string &downloadsDir,
                      const std::function<void(const std::string &, uint64_t, uint64_t)> &progress,
                      const std::function<bool()> &proceed) {
    mkdir(downloadsDir.c_str(), 0777);
    const std::string zipPath = zipPathFor(d, downloadsDir);

    net::download(
        d.downloadUrl(), zipPath, d.size, authHeaders(a),
        [&](uint64_t done, uint64_t total) { progress("Downloading", done, total); }, proceed);

    const std::string stem = imageStem(d, downloadsDir);
    std::string image;
    try {
        image = zip::extractDisc(
            zipPath, stem, [&](uint64_t done, uint64_t total) { progress("Extracting", done, total); }, proceed);
    } catch (...) {
        net::removeSplit(zipPath);
        throw;
    }
    net::removeSplit(zipPath);
    return image;
}

} // namespace archive
