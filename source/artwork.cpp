#include "artwork.h"
#include "crypto.h"
#include "error.h"
#include "net.h"
#include "ui.h"
#include <SDL.h>
#include <SDL_image.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace {
struct FreeSurface {
    void operator()(SDL_Surface *s) const { SDL_FreeSurface(s); }
};
using Picture = std::unique_ptr<SDL_Surface, FreeSurface>;
constexpr Uint32 FORMAT = SDL_PIXELFORMAT_ARGB8888;

Picture check(SDL_Surface *s) {
    if (!s) throw Error("The game's artwork could not be made.");
    return Picture(s);
}

Picture blank(int w, int h, Uint32 color) {
    Picture p = check(SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, FORMAT));
    SDL_FillRect(p.get(), nullptr, color);
    return p;
}

Picture load(const std::string &png) {
    if (png.empty()) return nullptr;
    Picture raw(IMG_Load_RW(SDL_RWFromConstMem(png.data(), (int) png.size()), 1));
    if (!raw) return nullptr;
    Picture p(SDL_ConvertSurfaceFormat(raw.get(), FORMAT, 0));
    return p && p->w >= 16 && p->h >= 16 ? std::move(p) : nullptr;
}

Picture stretch(SDL_Surface *from, SDL_Rect part, int w, int h) {
    Picture p = blank(w, h, 0xFF000000);
    SDL_SoftStretchLinear(from, &part, p.get(), nullptr);
    return p;
}

// Halving first keeps small pictures from looking jagged.
Picture resize(SDL_Surface *from, SDL_Rect part, int w, int h) {
    Picture p;
    while (part.w >= w * 2 && part.h >= h * 2) {
        p = stretch(from, part, part.w / 2, part.h / 2);
        from = p.get();
        part = {0, 0, p->w, p->h};
    }
    return stretch(from, part, w, h);
}
Picture resize(const Picture &p, int w, int h) { return resize(p.get(), {0, 0, p->w, p->h}, w, h); }

// The cover, blurred and darkened, over the whole area with the sharp cover on top.
Picture fromCover(const Picture &cover, int w, int h, SDL_Rect place) {
    SDL_Rect part{0, 0, cover->w, cover->h};
    if (part.w * h > part.h * w) {
        part.w = part.h * w / h;
        part.x = (cover->w - part.w) / 2;
    } else {
        part.h = part.w * h / w;
        part.y = (cover->h - part.h) / 2;
    }
    Picture out = resize(resize(resize(cover.get(), part, 16, 12), 80, 60), w, h);
    for (int y = 0; y < h; y++) {
        auto *row = reinterpret_cast<Uint32 *>(static_cast<Uint8 *>(out->pixels) + y * out->pitch);
        for (int x = 0; x < w; x++) row[x] = 0xFF000000 | ((row[x] >> 2 & 0x3F3F3F) + (row[x] >> 3 & 0x1F1F1F));
    }
    const int coverW = std::min(place.w, place.h * cover->w / cover->h), coverH = coverW * cover->h / cover->w;
    Picture front = resize(cover, coverW, coverH);
    SDL_SetSurfaceBlendMode(front.get(), SDL_BLENDMODE_NONE);
    SDL_Rect at{place.x + (place.w - coverW) / 2, place.y + (place.h - coverH) / 2, coverW, coverH};
    SDL_BlitSurface(front.get(), nullptr, out.get(), &at);
    return out;
}

void write(SDL_Surface *out, const std::string &title, int x, int width, int middle) {
    Picture text(ui::textImage(title, width));
    if (!text) return;
    SDL_Rect at{x, middle - text->h / 2, 0, 0};
    SDL_BlitSurface(text.get(), nullptr, out, &at);
}

// Uncompressed, rows from bottom to top, as the console expects.
std::string tga(const Picture &p, int bits) {
    const int w = p->w, h = p->h, bytes = bits / 8;
    std::string out(18, '\0');
    out[2] = 2;
    out[12] = (char) w;
    out[13] = (char) (w >> 8);
    out[14] = (char) h;
    out[15] = (char) (h >> 8);
    out[16] = (char) bits;
    out[17] = bits == 32 ? 8 : 0;
    out.reserve(18 + (size_t) w * h * bytes);
    for (int y = h - 1; y >= 0; y--) {
        auto *row = reinterpret_cast<const Uint32 *>(static_cast<const Uint8 *>(p->pixels) + y * p->pitch);
        for (int x = 0; x < w; x++)
            for (int b = 0; b < bytes; b++) out += (char) (row[x] >> b * 8);
    }
    // TGA 2.0 footer: 4-byte extension-area offset (none) + 4-byte developer-area offset (none) + the signature.
    // The Wii U Menu's image loader requires it; without it every title shows as corrupted. (Emulators don't care,
    // which is why this was never caught off-console.) Nintendo's own iconTex/bootTex files all carry it.
    out.append(8, '\0');
    out.append("TRUEVISION-XFILE.", 17);
    out += '\0';
    return out;
}
} // namespace

namespace {
// The languages to try for a GameTDB cover, most likely first, from the id's region letter.
std::vector<std::string> coverLanguages(const std::string &id, bool fastWiiU = false) {
    std::string own = "EN";
    switch (id[3]) {
        case 'E': case 'N': own = "US"; break;
        case 'J': own = "JA"; break;
        case 'K': case 'Q': case 'T': own = "KO"; break;
        case 'D': own = "DE"; break;
        case 'F': own = "FR"; break;
        case 'S': own = "ES"; break;
        case 'I': own = "IT"; break;
        case 'H': own = "NL"; break;
        case 'U': own = "AU"; break;
        case 'R': own = "RU"; break;
        case 'W': own = "ZH"; break;
    }
    std::vector<std::string> languages{own};
    if (fastWiiU) {
        // For Wii U cover3D, trying only the title's own region plus one English fallback avoids 2-3 wasted 404s.
        const char *fallback = (own == "US") ? "EN" : "US";
        languages.push_back(fallback);
        return languages;
    }
    for (const char *l : {"EN", "US", "JA"})
        if (l != own) languages.push_back(l);
    return languages;
}

std::string fetchCoverFrom(const std::string &console, const std::string &folder, const std::string &id,
                           const std::function<bool()> &proceed) {
    // Wii uses a 6-char GameTDB id; Wii U eShop titles use a 4-char one. Both carry the region letter at index 3.
    if (id.size() != 6 && id.size() != 4) return "";
    const bool fastWiiU = (console == "wiiu");
    for (auto &l : coverLanguages(id, fastWiiU)) {
        std::string png = net::fetch("https://art.gametdb.com/" + console + "/" + folder + "/" + l + "/" + id + ".png", proceed);
        if (png.rfind("\x89PNG", 0) == 0) return png;
    }
    return "";
}

std::string stripParenTags(std::string s) {
    while (!s.empty()) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
        if (s.size() >= 2 && s.back() == ')') {
            size_t open = s.rfind('(');
            if (open != std::string::npos && open > 0) {
                s.erase(open);
                continue;
            }
        }
        break;
    }
    return s;
}

std::string libretroSanitize(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '&' || c == '*' || c == '/' || c == ':' || c == '`' || c == '<' || c == '>' || c == '?' ||
            c == '\\' || c == '|')
            out += '_';
        else
            out += c;
    }
    return out;
}

std::string urlEncodePath(const std::string &s) {
    static const char HEX[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~' || c == '(' || c == ')' || c == ',')
            out += (char) c;
        else {
            out += '%';
            out += HEX[c >> 4];
            out += HEX[c & 15];
        }
    }
    return out;
}

std::vector<std::string> libretroRegions(const std::string &region) {
    std::string low = region;
    for (char &c : low) c = (char) tolower((unsigned char) c);
    std::vector<std::string> out;
    auto push = [&](const char *r) {
        if (std::find(out.begin(), out.end(), r) == out.end()) out.push_back(r);
    };
    if (low.find("usa") != std::string::npos || low == "us" || low.find("america") != std::string::npos) push("USA");
    else if (low.find("eur") != std::string::npos || low.find("pal") != std::string::npos) push("Europe");
    else if (low.find("jpn") != std::string::npos || low.find("jap") != std::string::npos) push("Japan");
    else if (low.find("kor") != std::string::npos) push("Korea");
    push("USA");
    push("Europe");
    return out;
}
std::vector<std::string> libretroBaseNames(const std::string &title) {
    std::string clean = stripParenTags(title);
    // Replace ": " with " - " (No-Intro / Redump convention)
    std::string dash = clean;
    for (size_t p = 0; (p = dash.find(": ", p)) != std::string::npos; p += 3) dash.replace(p, 2, " - ");

    std::vector<std::string> out;
    auto push = [&](const std::string &raw) {
        std::string s = libretroSanitize(raw);
        if (!s.empty() && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(std::move(s));
    };
    auto pushWithArticle = [&](const std::string &s) {
        push(s);
        // Libretro moves leading "The " / "A " before the " - " subtitle or to the end: "Legend of Zelda, The - ..."
        if (s.rfind("The ", 0) == 0 && s.size() > 4) {
            std::string rest = s.substr(4);
            size_t sub = rest.find(" - ");
            if (sub != std::string::npos) push(rest.substr(0, sub) + ", The" + rest.substr(sub));
            else push(rest + ", The");
        }
    };
    pushWithArticle(dash);
    pushWithArticle(clean);
    return out;
}
std::string normTitleKey(const std::string &title) {
    std::string clean = stripParenTags(title);
    std::string out;
    out.reserve(clean.size());
    for (unsigned char c : clean) {
        if ((c >= 'A' && c <= 'Z')) out += (char) (c + ('a' - 'A'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += (char) c;
    }
    return out;
}

bool isValidImageBlob(const std::string &data) {
    return data.rfind("\x89PNG", 0) == 0 || (data.size() >= 3 && (unsigned char) data[0] == 0xFF &&
                                             (unsigned char) data[1] == 0xD8 && (unsigned char) data[2] == 0xFF);
}

// Compact in-memory IGDB screenshot index (zero-DOM parsed for minimal RAM on Wii U).
std::mutex screenIndexLock;
std::string screenIndexBase = "https://images.igdb.com/igdb/image/upload/t_screenshot_med/";
std::string screenIndexExt = ".jpg";
std::map<std::string, std::vector<std::string>> screenIndexWii;
std::map<std::string, std::vector<std::string>> screenIndexWiiU;

bool readJsonString(const char *&p, const char *end, std::string &out) {
    out.clear();
    if (p >= end || *p != '"') return false;
    p++;
    while (p < end) {
        char c = *p++;
        if (c == '"') return true;
        if (c == '\\' && p < end) {
            char e = *p++;
            if (e == '"' || e == '\\' || e == '/') out += e;
            else if (e == 'n') out += '\n';
            else if (e == 'r') out += '\r';
            else if (e == 't') out += '\t';
            else out += e;
        } else {
            out += c;
        }
    }
    return false;
}

void skipWs(const char *&p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
}

void parsePlatformMap(const char *&p, const char *end, std::map<std::string, std::vector<std::string>> &dest) {
    skipWs(p, end);
    if (p >= end || *p != '{') return;
    p++;
    std::string key, id;
    while (p < end) {
        skipWs(p, end);
        if (p >= end) break;
        if (*p == '}') {
            p++;
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (!readJsonString(p, end, key)) break;
        skipWs(p, end);
        if (p >= end || *p != ':') break;
        p++;
        skipWs(p, end);
        if (p >= end || *p != '[') break;
        p++;
        std::vector<std::string> ids;
        while (p < end) {
            skipWs(p, end);
            if (p >= end) break;
            if (*p == ']') {
                p++;
                break;
            }
            if (*p == ',') {
                p++;
                continue;
            }
            if (!readJsonString(p, end, id)) break;
            if (!id.empty()) ids.push_back(std::move(id));
        }
        if (!key.empty() && !ids.empty()) dest[std::move(key)] = std::move(ids);
    }
}
} // namespace

namespace artwork {
bool loadScreenshotIndex(const std::string &jsonText) {
    if (jsonText.size() < 2) return false;
    const char *p = jsonText.data();
    const char *end = p + jsonText.size();
    skipWs(p, end);
    if (p >= end || *p != '{') return false;
    p++;
    std::string base = "https://images.igdb.com/igdb/image/upload/t_screenshot_med/";
    std::string ext = ".jpg";
    std::map<std::string, std::vector<std::string>> wii, wiiu;
    std::string k;
    while (p < end) {
        skipWs(p, end);
        if (p >= end) break;
        if (*p == '}') {
            p++;
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (!readJsonString(p, end, k)) break;
        skipWs(p, end);
        if (p >= end || *p != ':') break;
        p++;
        skipWs(p, end);
        if (k == "base") readJsonString(p, end, base);
        else if (k == "ext") readJsonString(p, end, ext);
        else if (k == "wii") parsePlatformMap(p, end, wii);
        else if (k == "wiiu") parsePlatformMap(p, end, wiiu);
        else break;
    }
    if (wii.empty() && wiiu.empty()) return false;
    std::lock_guard guard(screenIndexLock);
    screenIndexBase = std::move(base);
    screenIndexExt = std::move(ext);
    screenIndexWii = std::move(wii);
    screenIndexWiiU = std::move(wiiu);
    return true;
}

bool hasScreenshotIndex() {
    std::lock_guard guard(screenIndexLock);
    return !screenIndexWii.empty() || !screenIndexWiiU.empty();
}

std::vector<std::string> fetchScreenshots(const std::string &title, const std::string &region, bool isWiiU,
                                          const std::function<bool()> &proceed) {
    // Tier 1: IGDB screenshot index (4-8 fast JPEGs per game across Wii and Wii U).
    {
        std::string base, ext;
        std::vector<std::string> ids;
        const std::string key = normTitleKey(title);
        if (!key.empty()) {
            std::lock_guard guard(screenIndexLock);
            const auto &table = isWiiU ? screenIndexWiiU : screenIndexWii;
            if (auto it = table.find(key); it != table.end()) {
                base = screenIndexBase;
                ext = screenIndexExt;
                ids = it->second;
            }
        }
        if (!ids.empty()) {
            std::vector<std::string> found;
            const size_t limit = std::min<size_t>(ids.size(), 6);
            for (size_t i = 0; i < limit; i++) {
                if (proceed && !proceed()) break;
                std::string img = net::fetch(base + ids[i] + ext, proceed);
                if (isValidImageBlob(img)) found.push_back(std::move(img));
            }
            if (!found.empty()) return found;
        }
    }

    // Tier 2: Libretro thumbnails fallback (Named_Snaps + Named_Titles).
    const auto bases = libretroBaseNames(title);
    if (bases.empty()) return {};
    const std::string repo = isWiiU ? "Nintendo_-_Wii_U" : "Nintendo_-_Wii";
    const auto regions = libretroRegions(region);
    std::vector<std::string> found;
    for (const char *folder : {"Named_Snaps", "Named_Titles"}) {
        if (proceed && !proceed()) break;
        bool matched = false;
        for (const std::string &base : bases) {
            if (matched || (proceed && !proceed())) break;
            for (const std::string &reg : regions) {
                if (proceed && !proceed()) break;
                const std::string filename = base + " (" + reg + ").png";
                const std::string url = "https://raw.githubusercontent.com/libretro-thumbnails/" + repo + "/master/" +
                                        folder + "/" + urlEncodePath(filename);
                std::string png = net::fetch(url, proceed);
                if (png.rfind("\x89PNG", 0) == 0) {
                    found.push_back(std::move(png));
                    matched = true;
                    break;
                }
            }
        }
    }
    return found;
}

std::string fetchCover(const std::string &id, const std::function<bool()> &proceed) {
    return fetchCoverFrom("wii", "cover", id, proceed);
}

std::string fetchCoverWiiU(const std::string &id, const std::function<bool()> &proceed) {
    // GameTDB hosts no flat 2D box for Wii U, only the angled 3D box, under region folders US/EN/JA.
    return fetchCoverFrom("wiiu", "cover3D", id, proceed);
}

std::string fetchIconWiiU(const std::string &titleId, const std::function<bool()> &proceed) {
    if (titleId.size() != 16) return "";
    const uint64_t tid = strtoull(titleId.c_str(), nullptr, 16);
    if (!tid) return "";
    char url[128];
    snprintf(url, sizeof url, "https://idbe-wup.cdn.nintendo.net/icondata/%02X/%016llX.idbe",
             (unsigned) ((tid >> 8) & 0xFF), (unsigned long long) tid);
    const std::string raw = net::fetch(url, proceed);
    // Header is 2 bytes (version + key index), followed by AES-128-CBC payload containing a 128x128 TGA at 0x2050.
    constexpr size_t TGA_OFF = 0x2050;
    constexpr size_t TGA_LEN = 0x1002C;
    if (raw.size() < 2 + TGA_OFF + TGA_LEN) return "";
    const size_t encLen = (raw.size() - 2) & ~size_t(15);
    if (encLen < TGA_OFF + TGA_LEN) return "";
    static const uint8_t IV[16] = {0xA4, 0x69, 0x87, 0xAE, 0x47, 0xD8, 0x2B, 0xB4,
                                   0xFA, 0x8A, 0xBC, 0x04, 0x50, 0x28, 0x5F, 0xA4};
    static const uint8_t K1[16] = {0x90, 0xA0, 0xBB, 0x1E, 0x0E, 0x86, 0x4A, 0xE8,
                                   0x7D, 0x13, 0xA6, 0xA0, 0x3D, 0x28, 0xC9, 0xB8};
    if ((uint8_t) raw[1] != 1) return "";
    std::string dec(encLen, '\0');
    Aes(K1).decrypt(IV, reinterpret_cast<const uint8_t *>(raw.data() + 2), reinterpret_cast<uint8_t *>(dec.data()),
                    encLen);
    // Verify SHA-256 of the body matches the leading 32-byte digest before trusting the TGA payload.
    const Sha256 digest = sha256(dec.data() + 32, dec.size() - 32);
    if (memcmp(digest.data(), dec.data(), 32) != 0) return "";
    return dec.substr(TGA_OFF, TGA_LEN);
}

Pictures fetch(const std::string &id, const std::function<bool()> &proceed) {
    Pictures p;
    if (id.size() != 6) return p;
    std::string regions(1, id[3]);
    for (char r : std::string("EPDFSIHXYZUKJW")) // the icon pack files a game under many region letters, not just E/P/J/K
        if (r != id[3]) regions += r;
    for (char r : regions) { // artwork is often only there for one region
        const std::string folder = "https://raw.githubusercontent.com/UWUVCI-Prime/UWUVCI-Images/master/wii/" + id.substr(0, 3) +
                                   r + id.substr(4) + "/";
        p.icon = net::fetch(folder + "iconTex.png", proceed);
        if (p.icon.empty()) continue;
        p.tv = net::fetch(folder + "bootTvTex.png", proceed);
        break;
    }
    return p;
}

std::vector<std::pair<std::string, std::string>> compose(const Pictures &p, const std::string &title) {
    const Picture cover = load(p.cover);
    Picture icon = load(p.icon), tv = load(p.tv);
    if (icon) icon = resize(icon, 128, 128);
    else if (cover) icon = fromCover(cover, 128, 128, {8, 8, 112, 112});
    else {
        icon = blank(384, 384, 0xFF123456); // drawn large, so long words fit
        write(icon.get(), title, 24, 336, 192);
        icon = resize(icon, 128, 128);
    }
    if (tv) tv = resize(tv, 1280, 720);
    else {
        tv = cover ? fromCover(cover, 1280, 720, {90, 90, 400, 540}) : blank(1280, 720, 0xFF123456);
        write(tv.get(), title, cover ? 560 : 160, cover ? 640 : 960, 360);
        SDL_Rect line{0, 708, 1280, 12};
        SDL_FillRect(tv.get(), &line, 0xFF00B4F0);
    }
    return {{"iconTex.tga", tga(icon, 32)}, {"bootTvTex.tga", tga(tv, 24)}, {"bootDrcTex.tga", tga(resize(tv, 854, 480), 24)}};
}
} // namespace artwork
