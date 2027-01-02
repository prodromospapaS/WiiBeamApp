#include "updater.h"
#include "error.h"
#include "json.h"
#include "net.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#ifdef __WIIU__
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <rpxloader/rpxloader.h>
#endif

namespace updater {
namespace {
constexpr const char *LATEST_RELEASE_URL =
    "https://api.github.com/repos/prodromospapaS/WiiBeamApp/releases/latest";
constexpr const char *SD_ROOT = "fs:/vol/external01";
constexpr uint64_t MIN_WUHB_SIZE = 512 * 1024; // sanity floor so a truncated/HTML reply is never installed

bool fileExists(const std::string &path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

void makeParents(const std::string &file) {
    // Skip "fs:/vol/external01" prefix when creating intermediate directories.
    size_t start = file.find("/wiiu/");
    if (start == std::string::npos) start = 1;
    for (size_t i = file.find('/', start + 1); i != std::string::npos; i = file.find('/', i + 1))
        mkdir(file.substr(0, i).c_str(), 0777);
}

std::string stripVersionPrefix(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
    if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.erase(0, 1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

std::vector<int> parseVersion(const std::string &raw) {
    std::string s = stripVersionPrefix(raw);
    if (size_t dash = s.find('-'); dash != std::string::npos) s.resize(dash);
    std::vector<int> parts;
    for (size_t at = 0; at < s.size();) {
        size_t dot = std::min(s.find('.', at), s.size());
        parts.push_back(atoi(s.substr(at, dot - at).c_str()));
        at = dot + 1;
    }
    while (parts.size() < 3) parts.push_back(0);
    return parts;
}

bool endsWithCI(const std::string &s, const std::string &suffix) {
    if (s.size() < suffix.size()) return false;
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); i++) {
        char a = s[off + i], b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = char(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = char(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

std::string trimNotes(const std::string &body) {
    std::string out;
    out.reserve(std::min<size_t>(body.size(), 260));
    int lines = 0;
    for (size_t i = 0; i < body.size() && out.size() < 240 && lines < 5; i++) {
        char c = body[i];
        if (c == '\r') continue;
        if (c == '\n') {
            if (!out.empty() && out.back() != '\n') {
                out += '\n';
                lines++;
            }
            continue;
        }
        out += c;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    if (out.size() >= 240) out += "...";
    return out;
}

bool validWuhb(const std::string &path, uint64_t expectedSize) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0 || (uint64_t) st.st_size < MIN_WUHB_SIZE) return false;
    if (expectedSize > 0 && (uint64_t) st.st_size != expectedSize) return false;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char magic[4]{};
    const size_t n = fread(magic, 1, 4, f);
    fclose(f);
    return n == 4 && memcmp(magic, "WUHB", 4) == 0;
}
} // namespace

bool isNewer(const std::string &remote, const std::string &current) {
    const auto r = parseVersion(remote);
    const auto c = parseVersion(current);
    const size_t n = std::max(r.size(), c.size());
    for (size_t i = 0; i < n; i++) {
        const int rv = i < r.size() ? r[i] : 0;
        const int cv = i < c.size() ? c[i] : 0;
        if (rv != cv) return rv > cv;
    }
    return false;
}

std::string wuhbPath() {
#ifdef __WIIU__
    if (RPXLoader_InitLibrary() == RPX_LOADER_RESULT_SUCCESS) {
        char running[512]{};
        const RPXLoaderStatus rs = RPXLoader_GetPathOfRunningExecutable(running, sizeof running);
        RPXLoader_DeInitLibrary();
        if (rs == RPX_LOADER_RESULT_SUCCESS && running[0] != '\0') {
            std::string rel = running;
            // RPXLoader returns a path relative to the SD card root (e.g. "wiiu/apps/wiibeam/wiibeam.wuhb").
            if (rel.rfind("fs:/vol/external01/", 0) == 0) return rel;
            if (rel.rfind("/vol/external01/", 0) == 0) return "fs:" + rel;
            while (!rel.empty() && rel.front() == '/') rel.erase(0, 1);
            return std::string(SD_ROOT) + "/" + rel;
        }
    }
#endif
    const std::string nested = std::string(SD_ROOT) + "/wiiu/apps/wiibeam/wiibeam.wuhb";
    if (fileExists(nested)) return nested;
    const std::string flat = std::string(SD_ROOT) + "/wiiu/apps/wiibeam.wuhb";
    if (fileExists(flat)) return flat;
    return nested;
}

void cleanupOld() {
    for (const std::string &base :
         {wuhbPath(), std::string(SD_ROOT) + "/wiiu/apps/wiibeam/wiibeam.wuhb",
          std::string(SD_ROOT) + "/wiiu/apps/wiibeam.wuhb"}) {
        remove((base + ".old").c_str());
        remove((base + ".new").c_str());
        remove((base + ".new.part").c_str());
    }
}

Release checkLatest(const std::function<bool()> &proceed) {
    const std::string body = net::fetch(LATEST_RELEASE_URL, proceed);
    if (body.empty())
        throw Error("Could not reach GitHub Releases (rate-limited or unavailable). Try again in a moment.");
    json::Value root = json::parse(body);
    if (!root.isObject()) throw Error("GitHub returned an unexpected release response.");

    Release rel;
    if (const json::Value *tag = root.find("tag_name")) rel.tag = tag->asString();
    rel.version = stripVersionPrefix(rel.tag);
    if (rel.version.empty()) throw Error("Could not read the latest release version from GitHub.");
    if (const json::Value *name = root.find("name")) rel.name = name->asString();
    if (const json::Value *notes = root.find("body")) rel.notes = trimNotes(notes->asString());

    const json::Value *assets = root.find("assets");
    if (assets && assets->isArray()) {
        std::string fallbackUrl;
        uint64_t fallbackSize = 0;
        for (const auto &a : assets->array) {
            const json::Value *aname = a.find("name");
            const json::Value *aurl = a.find("browser_download_url");
            const json::Value *asize = a.find("size");
            if (!aname || !aurl) continue;
            const std::string n = aname->asString();
            const std::string u = aurl->asString();
            const uint64_t sz = asize ? (uint64_t) std::max<int64_t>(0, asize->asInt()) : 0;
            if (n == "wiibeam.wuhb") {
                rel.downloadUrl = u;
                rel.size = sz;
                break;
            }
            if (fallbackUrl.empty() && endsWithCI(n, ".wuhb")) {
                fallbackUrl = u;
                fallbackSize = sz;
            }
        }
        if (rel.downloadUrl.empty()) {
            rel.downloadUrl = fallbackUrl;
            rel.size = fallbackSize;
        }
    }
    if (rel.downloadUrl.empty())
        throw Error("Release " + rel.tag + " does not contain a wiibeam.wuhb download.");
    return rel;
}

void downloadAndInstall(const Release &rel, const std::function<void(uint64_t done, uint64_t total)> &progress,
                        const std::function<bool()> &proceed) {
    if (rel.downloadUrl.empty()) throw Error("No download URL for this release.");
    const std::string target = wuhbPath();
    const std::string tmpPath = target + ".new";
    const std::string oldPath = target + ".old";

    makeParents(target);
    remove(tmpPath.c_str());
    net::removeSplit(tmpPath + ".part");

    try {
        // Single stream is fast for an ~8 MB .wuhb and avoids CDN range quirks.
        net::download(rel.downloadUrl, tmpPath, rel.size, {}, progress, proceed, 1);
    } catch (...) {
        remove(tmpPath.c_str());
        net::removeSplit(tmpPath + ".part");
        throw;
    }

    if (!validWuhb(tmpPath, rel.size)) {
        remove(tmpPath.c_str());
        throw Error("The downloaded update file is incomplete or corrupted. Your current WiiBeam was not changed.");
    }

#ifdef __WIIU__
    // Unmount the currently running .wuhb bundle via Aroma's RPXLoader so CafeOS releases its file lock
    // and allows replacing wiibeam.wuhb in place automatically.
    bool rpxInited = (RPXLoader_InitLibrary() == RPX_LOADER_RESULT_SUCCESS);
    if (rpxInited) {
        RPXLoader_UnmountCurrentRunningBundle();
        OSSleepTicks(OSMillisecondsToTicks(200));
    }
#endif

    remove(oldPath.c_str());
    const bool hadExisting = fileExists(target);
    bool movedOld = false;
    if (hadExisting) {
        if (rename(target.c_str(), oldPath.c_str()) == 0) {
            movedOld = true;
        } else if (remove(target.c_str()) != 0) {
#ifdef __WIIU__
            if (rpxInited) RPXLoader_DeInitLibrary();
#endif
            throw Error("The update was downloaded to " + tmpPath +
                        ", but the running wiibeam.wuhb could not be replaced.\n\n"
                        "Exit WiiBeam and rename wiibeam.wuhb.new to wiibeam.wuhb on your SD card.");
        }
#ifdef __WIIU__
        OSSleepTicks(OSMillisecondsToTicks(200));
#endif
    }
    if (rename(tmpPath.c_str(), target.c_str()) != 0) {
        if (movedOld) rename(oldPath.c_str(), target.c_str());
        remove(tmpPath.c_str());
#ifdef __WIIU__
        if (rpxInited) RPXLoader_DeInitLibrary();
#endif
        throw Error("The update could not be moved into place. Your previous WiiBeam was kept.");
    }
    // Best-effort cleanup of the backup; if anything still holds it, cleanupOld() deletes it on next launch.
    remove(oldPath.c_str());
#ifdef __WIIU__
    if (rpxInited) RPXLoader_DeInitLibrary();
#endif
}

} // namespace updater
