#pragma once
#include "error.h"
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Finds and downloads Wii game dumps from Archive.org's Redump collections, then hands the extracted disc image to
// the normal converter. Works without an account on the public collections; a signed-in account is used when one is
// saved. Nothing here changes a game that is already on the SD card.
namespace archive {

// The six Redump collections the catalog is built from.
extern const std::vector<std::string> DEFAULT_ITEMS;

struct Account {
    bool enabled = false;
    bool hideNonRetail = true;
    std::string screenname;
    std::string loggedInUser, loggedInSig; // session cookies
    std::string s3Access, s3Secret;        // S3-style keys
    bool signedIn() const { return (!loggedInUser.empty() && !loggedInSig.empty()) || (!s3Access.empty() && !s3Secret.empty()); }
};

struct Disc {
    std::string itemId, name; // the Archive.org item and the file inside it
    uint64_t size = 0;
    std::string md5;
    std::string key;       // stable internal id
    std::string gameId;    // resolved GameTDB id, or empty
    std::string title;     // display title (clean title + region/version)
    std::string cleanTitle;
    std::string region, languages, version, genre;
    std::string downloadUrl() const;
    std::string variantLabel(bool recommended) const;
};

// The grouped catalog. One primary entry per game, each with its other revisions/languages as variants.
class Catalog {
public:
    explicit Catalog(std::string home) : home(std::move(home)) {}
    // Loads the catalog: from the SD cache when it is fresh, otherwise from Archive.org. Throws Error / Stopped.
    void load(bool hideNonRetail, const std::function<bool()> &proceed, bool forceRefresh = false);
    bool loaded() const {
        std::lock_guard guard(lock);
        return !groups.empty();
    }
    std::vector<Disc> primary() const {
        std::lock_guard guard(lock);
        return primaryList;
    }
    std::optional<Disc> find(const std::string &key) const;
    std::vector<Disc> variants(const std::string &key) const; // the group the key belongs to, recommended first

private:
    std::string home;
    mutable std::mutex lock;
    std::mutex loadLock;
    std::vector<Disc> primaryList;
    std::vector<std::vector<Disc>> groups;
    std::map<std::string, int> keyGroup; // disc key -> index into groups
    void build(const std::vector<Disc> &all);
};

// The GameTDB cover id (6 chars) for a title name, or "" if unknown. Loads the bundled Wii title list on first use;
// `region` (e.g. "USA"/"EUR"/"JPN") biases which regional id is returned. Used to show art for installed Wii titles.
std::string coverIdFor(const std::string &name, const std::string &region = "");

// The GameTDB synopsis for a resolved Wii cover id (6 chars), or "" if none. Loads the bundled descriptions on first
// use. A 4-char prefix is tried too, so regional revisions share a description.
std::string synopsisFor(const std::string &id);
// Recommended WiiBeam controller mode key for a Wii GameTDB id (from wiitdb.xml), or empty if unknown.
std::string recommendedControllerFor(const std::string &id);

// Extra request headers that carry the saved sign-in, or none.
std::vector<std::string> authHeaders(const Account &a);

// Signs in through Archive.org's xauthn service and fills `a` on success. Throws net::AuthError with a readable
// reason on a bad email or password, and Error if the service cannot be reached.
void login(Account &a, const std::string &email, const std::string &password);

// Downloads the disc's archive to `downloadsDir`, extracts the disc image, removes the archive, and returns the
// path of the extracted image. `progress(label, done, total)` reports each phase. Throws net::AuthError if a
// sign-in is needed, Error on failure, Stopped if `proceed` returns false.
std::string fetchGame(const Disc &d, const Account &a, const std::string &downloadsDir,
                      const std::function<void(const std::string &label, uint64_t done, uint64_t total)> &progress,
                      const std::function<bool()> &proceed);
// The disc image a previous fetchGame left in `downloadsDir`, or "" if there is none.
std::string keptImage(const Disc &d, const std::string &downloadsDir);
// Removes what a stopped or failed download left behind (the partial archive and its progress file).
void removePartialDownload(const Disc &d, const std::string &downloadsDir);

// Loads GameTDB title/genre data (from /vol/content) once so the catalog can resolve covers and genres. Safe to
// call more than once.
void initData();

} // namespace archive
