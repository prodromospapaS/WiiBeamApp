#include "net.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <exception>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __WIIU__
#include <nn/ac.h>
#endif

namespace {
std::string certificates;
// Idle connections. Opening an encrypted one is slow on the Wii U, so each is used again.
std::vector<CURL *> idle;
std::mutex idleLock;
constexpr size_t MAX_REPLY = 8 * 1024 * 1024;
constexpr uint64_t PARALLEL_MIN_SIZE = 16 * 1024 * 1024;
constexpr size_t CHUNK = 256 * 1024;

// Without these the console's network code stalls at about 0.23 MB/s.
int tuneSocket(void *, [[maybe_unused]] curl_socket_t fd, curlsocktype) {
#ifdef __WIIU__
    int one = 1;
    int receive = 128 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_WINSCALE, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_TCPSACK, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_NOSLOWSTART, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive, sizeof receive);
#endif
    return CURL_SOCKOPT_OK;
}

// The options shared by every request: timeouts, the console's TCP tuning and the bundled certificates.
void applyCommon(CURL *c) {
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiBeam");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, +tuneSocket);
    curl_blob blob{certificates.data(), certificates.size(), CURL_BLOB_NOCOPY};
    if (curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob) != CURLE_OK) throw Error("Secure connections are not available.");
}

// A small reply kept in memory (covers, metadata, login). Reuses a pooled connection.
struct Request {
    CURL *c;
    std::string reply;
    const std::function<bool()> &proceed;
    explicit Request(const std::function<bool()> &proceed) : proceed(proceed) {
        std::lock_guard guard(idleLock);
        if (idle.empty()) {
            c = curl_easy_init();
        } else {
            c = idle.back();
            idle.pop_back();
        }
        if (!c) throw Error("The network could not be started.");
    }
    ~Request() {
        curl_easy_reset(c); // forgets the address, keeps the connection
        std::lock_guard guard(idleLock);
        idle.push_back(c);
    }
    Request(const Request &) = delete;
};

size_t toString(char *p, size_t, size_t n, void *self) {
    auto &reply = static_cast<Request *>(self)->reply;
    if (reply.size() + n > MAX_REPLY) return 0;
    reply.append(p, n);
    return n;
}

int keepGoing(void *self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return static_cast<Request *>(self)->proceed() ? 0 : 1;
}

struct SlistFree {
    void operator()(curl_slist *l) const { curl_slist_free_all(l); }
};
using Headers = std::unique_ptr<curl_slist, SlistFree>;
Headers makeHeaders(const std::vector<std::string> &headers) {
    curl_slist *list = nullptr;
    for (const auto &h : headers) list = curl_slist_append(list, h.c_str());
    return Headers(list);
}

// -- Streaming download to the SD card ----------------------------------------

double now() {
    struct timespec t {};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

bool looksLikeLoginPage(CURL *c) {
    char *type = nullptr;
    curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &type);
    return type && strstr(type, "text/html");
}

#ifndef __WIIU__
struct Download {
    std::string url;
    int fd = -1;
    std::mutex fileLock;
    std::mutex stateLock;
    std::vector<std::array<int64_t, 2>> segments; // [cur, end] still to fetch, per connection
    uint64_t total = 0;
    uint64_t done = 0;
    std::atomic<bool> stop{false};
    std::atomic<bool> rangeIgnored{false};
    std::atomic<bool> authNeeded{false};
    std::exception_ptr error;
    std::string rangesPath;
    const std::function<void(uint64_t, uint64_t)> *progress = nullptr;
    const std::function<bool()> *proceed = nullptr;
    const std::vector<std::string> *headers = nullptr;
    double lastSave = 0, lastReport = 0;

    void saveRanges() {
        std::string text = std::to_string(total) + "\n";
        for (auto &s : segments) text += std::to_string(s[0]) + " " + std::to_string(s[1]) + "\n";
        const std::string tmp = rangesPath + ".tmp";
        if (FILE *f = fopen(tmp.c_str(), "wb")) {
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);
            rename(tmp.c_str(), rangesPath.c_str());
        }
    }

    void loadRanges(int64_t fileSize) {
        if (fileSize != (int64_t) total) return;
        FILE *f = fopen(rangesPath.c_str(), "rb");
        if (!f) return;
        char line[64];
        std::vector<std::array<int64_t, 2>> loaded;
        if (fgets(line, sizeof line, f) && strtoll(line, nullptr, 10) == (long long) total) {
            while (fgets(line, sizeof line, f)) {
                long long cur = 0, end = 0;
                if (sscanf(line, "%lld %lld", &cur, &end) == 2) loaded.push_back({cur, end});
            }
            if (!loaded.empty()) segments = loaded;
        }
        fclose(f);
    }

    void write(int64_t offset, const char *data, size_t n) {
        std::lock_guard guard(fileLock);
        if (lseek(fd, (off_t) offset, SEEK_SET) < 0)
            throw Error(std::string("The SD card could not be written (") + strerror(errno) + ").");
        for (size_t at = 0; at < n;) {
            ssize_t w = ::write(fd, data + at, n - at);
            if (w <= 0) throw Error(std::string("The SD card is full or cannot be written (") + strerror(errno) + ").");
            at += (size_t) w;
        }
    }
};

struct Worker {
    Download *d;
    int index;
    int64_t cur, end;
};

size_t toFile(char *p, size_t, size_t n, void *self) {
    auto *w = static_cast<Worker *>(self);
    Download *d = w->d;
    if (d->stop || !(*d->proceed)()) return 0;
    int64_t room = w->end - w->cur + 1;
    if (room <= 0) return 0;
    size_t take = n < (size_t) room ? n : (size_t) room;
    try {
        d->write(w->cur, p, take);
    } catch (...) {
        std::lock_guard guard(d->stateLock);
        if (!d->error) d->error = std::current_exception();
        d->stop = true;
        return 0;
    }
    w->cur += take;
    {
        std::lock_guard guard(d->stateLock);
        d->segments[w->index][0] = w->cur;
        d->done += take;
        double t = now();
        if (t - d->lastReport >= 0.25) {
            d->lastReport = t;
            (*d->progress)(d->done, d->total);
        }
        if (t - d->lastSave >= 2.0) {
            d->lastSave = t;
            d->saveRanges();
        }
    }
    return take; // a short count here would abort; we only ever trim the final chunk, then stop
}

void runWorker(Download *d, int index) {
    Worker w{d, index, 0, 0};
    {
        std::lock_guard guard(d->stateLock);
        w.cur = d->segments[index][0];
        w.end = d->segments[index][1];
    }
    if (w.cur > w.end) return;
    for (int attempt = 0; attempt < 4; attempt++) {
        if (d->stop || !(*d->proceed)()) return;
        {
            std::lock_guard guard(d->stateLock);
            w.cur = d->segments[index][0];
        }
        if (w.cur > w.end) return;
        CURL *c = curl_easy_init();
        if (!c) {
            std::this_thread::sleep_for(std::chrono::milliseconds(800 * (attempt + 1)));
            continue;
        }
        try {
            applyCommon(c);
        } catch (...) {
            curl_easy_cleanup(c);
            std::lock_guard guard(d->stateLock);
            if (!d->error) d->error = std::current_exception();
            d->stop = true;
            return;
        }
        Headers hdrs = makeHeaders(*d->headers);
        curl_easy_setopt(c, CURLOPT_URL, d->url.c_str());
        if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs.get());
        std::string range = std::to_string(w.cur) + "-" + std::to_string(w.end);
        curl_easy_setopt(c, CURLOPT_RANGE, range.c_str());
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &w);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +toFile);
        CURLcode e = curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        bool html = looksLikeLoginPage(c);
        curl_easy_cleanup(c);

        if (status == 401 || status == 403 || (status == 200 && html)) {
            d->authNeeded = true;
            d->stop = true;
            return;
        }
        if (status == 200) { // the server ignored the range and would resend the whole file
            d->rangeIgnored = true;
            d->stop = true;
            return;
        }
        if (d->stop || !(*d->proceed)()) return;
        if (e == CURLE_OK && w.cur > w.end) return; // this segment is done
        if (e == CURLE_WRITE_ERROR) return;         // our callback asked to stop
        std::this_thread::sleep_for(std::chrono::milliseconds(800 * (attempt + 1)));
    }
    std::lock_guard guard(d->stateLock);
    if (!d->error && w.cur <= w.end) d->error = std::make_exception_ptr(Error("The download stopped early. Try again to continue it."));
    d->stop = true;
}

bool downloadSingle(const std::string &url, const std::string &partPath, uint64_t size,
                    const std::vector<std::string> &headers, const std::function<void(uint64_t, uint64_t)> &progress,
                    const std::function<bool()> &proceed);

// Several connections, each fetching one span, writing into one preallocated file. Resumes from the .ranges sidecar.
bool downloadParallel(const std::string &url, const std::string &partPath, uint64_t size, int connections,
                      const std::vector<std::string> &headers,
                      const std::function<void(uint64_t, uint64_t)> &progress, const std::function<bool()> &proceed) {
    Download d;
    d.url = url;
    d.total = size;
    d.rangesPath = partPath + ".ranges";
    d.progress = &progress;
    d.proceed = &proceed;
    d.headers = &headers;

    struct stat st {};
    const bool havePart = stat(partPath.c_str(), &st) == 0 && (uint64_t) st.st_size == size;
    if (havePart) d.loadRanges(st.st_size);
    if (d.segments.empty()) {
        int n = connections;
        if ((uint64_t) n > size) n = 1;
        if (n < 1) n = 1;
        int64_t step = (int64_t) size / n;
        for (int i = 0; i < n; i++) {
            int64_t start = i * step;
            int64_t end = (i == n - 1) ? (int64_t) size - 1 : start + step - 1;
            d.segments.push_back({start, end});
        }
    }
    d.done = size; // what is left in each segment has not been fetched yet
    for (auto &s : d.segments) d.done -= (uint64_t) std::max<int64_t>(0, s[1] - s[0] + 1);

    d.fd = open(partPath.c_str(), O_RDWR | O_CREAT, 0666);
    if (d.fd < 0) throw Error(std::string("The SD card could not be written (") + strerror(errno) + ").");
    if (!havePart) { // preallocate so a short card fails now, not halfway through
        if (lseek(d.fd, (off_t) size - 1, SEEK_SET) < 0 || ::write(d.fd, "", 1) != 1) {
            const int err = errno;
            close(d.fd);
            remove(partPath.c_str());
            throw Error(std::string("The SD card could not prepare the download file (") + strerror(err) + ").");
        }
    }

    progress(d.done, d.total);
    std::vector<std::thread> pool;
    for (int i = 1; i < (int) d.segments.size(); i++) pool.emplace_back(runWorker, &d, i);
    runWorker(&d, 0);
    for (auto &t : pool) t.join();

    d.saveRanges();
    close(d.fd);

    if (d.rangeIgnored) {
        remove(d.rangesPath.c_str());
        remove(partPath.c_str());
        return false; // caller falls back to a single stream
    }
    if (d.authNeeded) throw net::AuthError("This game needs you to sign in to Archive.org. Add your account in Settings.");
    if (!proceed()) throw Stopped{};
    if (d.error) std::rethrow_exception(d.error);
    int64_t left = 0;
    for (auto &s : d.segments) left += std::max<int64_t>(0, s[1] - s[0] + 1);
    if (left > 0) throw Error("The download stopped early. Try again to continue it.");
    remove(d.rangesPath.c_str());
    return true;
}
#endif

struct SingleWrite {
    int fd;
    uint64_t done, total;
    const std::function<void(uint64_t, uint64_t)> *progress;
    const std::function<bool()> *proceed;
    double lastReport;
    bool bad = false;
    int err = 0;
    bool html = false;
};

size_t toFileSingle(char *p, size_t, size_t n, void *self) {
    auto *s = static_cast<SingleWrite *>(self);
    if (!(*s->proceed)()) return 0;
    for (size_t at = 0; at < n;) {
        ssize_t w = ::write(s->fd, p + at, n - at);
        if (w <= 0) {
            s->bad = true;
            s->err = errno;
            return 0;
        }
        at += (size_t) w;
    }
    s->done += n;
    double t = now();
    if (t - s->lastReport >= 0.25) {
        s->lastReport = t;
        (*s->progress)(s->done, s->total);
    }
    return n;
}

bool downloadSingle(const std::string &url, const std::string &partPath, uint64_t size,
                    const std::vector<std::string> &headers, const std::function<void(uint64_t, uint64_t)> &progress,
                    const std::function<bool()> &proceed) {
    struct stat st {};
    uint64_t resume = stat(partPath.c_str(), &st) == 0 ? (uint64_t) st.st_size : 0;
    if (size && resume > size) resume = 0, remove(partPath.c_str());

    int fd = open(partPath.c_str(), O_WRONLY | O_CREAT | (resume ? 0 : O_TRUNC), 0666);
    if (fd < 0) throw Error(std::string("The SD card could not be written (") + strerror(errno) + ").");
    if (resume) lseek(fd, 0, SEEK_END);

    CURL *c = curl_easy_init();
    if (!c) {
        close(fd);
        throw Error("The network could not be started.");
    }
    applyCommon(c);
    Headers hdrs = makeHeaders(headers);
    if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs.get());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    if (resume) curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t) resume);
    SingleWrite s{fd, resume, size, &progress, &proceed, 0, false, 0, false};
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +toFileSingle);
    CURLcode e = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    bool html = looksLikeLoginPage(c);
    close(fd);
    curl_easy_cleanup(c);

    if (status == 401 || status == 403 || html)
        throw net::AuthError("This game needs you to sign in to Archive.org. Add your account in Settings.");
    if (!proceed()) throw Stopped{};
    if (s.bad) throw Error(std::string("The SD card is full or cannot be written (") + strerror(s.err) + ").");
    if (e != CURLE_OK && e != CURLE_WRITE_ERROR) throw Error(std::string("The download failed: ") + curl_easy_strerror(e));
    if (status != 200 && status != 206) throw Error("The download failed (" + std::to_string(status) + ").");
    remove((partPath + ".ranges").c_str());
    progress(s.done, size ? size : s.done);
    return true;
}

} // namespace

namespace net {
void init() {
#ifdef __WIIU__
    nn::ac::Initialize();
    nn::ac::ConnectAsync();
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);
    if (FILE *f = fopen("/vol/content/cacert.pem", "rb")) {
        char chunk[4096];
        for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) certificates.append(chunk, n);
        fclose(f);
    }
}

void cleanup() {
    for (CURL *c : idle) curl_easy_cleanup(c);
    idle.clear();
    curl_global_cleanup();
#ifdef __WIIU__
    nn::ac::Finalize();
#endif
}

std::string fetch(const std::string &url, const std::function<bool()> &proceed) {
    Request r(proceed);
    CURL *c = r.c;
    applyCommon(c);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +toString);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &r);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +keepGoing);
    const CURLcode e = curl_easy_perform(c);
    if (e == CURLE_ABORTED_BY_CALLBACK) throw Stopped{};
    if (e != CURLE_OK) throw Error(std::string("Connection failed: ") + curl_easy_strerror(e));
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (status == 404 || status == 403) return "";
    if (status != 200) throw Error("Connection failed (" + std::to_string(status) + ").");
    return std::move(r.reply);
}

std::string post(const std::string &url, const std::vector<std::pair<std::string, std::string>> &fields,
                 const std::vector<std::string> &headers, const std::function<bool()> &proceed) {
    Request r(proceed);
    CURL *c = r.c;
    applyCommon(c);
    std::string body;
    for (const auto &[k, v] : fields) {
        char *ek = curl_easy_escape(c, k.c_str(), (int) k.size());
        char *ev = curl_easy_escape(c, v.c_str(), (int) v.size());
        if (!body.empty()) body += '&';
        body += ek;
        body += '=';
        body += ev;
        curl_free(ek);
        curl_free(ev);
    }
    Headers hdrs = makeHeaders(headers);
    if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs.get());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, body.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +toString);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &r);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +keepGoing);
    const CURLcode e = curl_easy_perform(c);
    if (e == CURLE_ABORTED_BY_CALLBACK) throw Stopped{};
    if (e != CURLE_OK) throw Error(std::string("Connection failed: ") + curl_easy_strerror(e));
    return std::move(r.reply);
}

void download(const std::string &url, const std::string &destPath, uint64_t size, const std::vector<std::string> &headers,
              const std::function<void(uint64_t, uint64_t)> &progress, const std::function<bool()> &proceed, int connections) {
    const std::string partPath = destPath + ".part";
    bool done = false;
#ifndef __WIIU__
    // On the Wii U, FAT32/FSA refuses seeks past EOF, so parallel preallocation and out-of-order writes fail.
    if (size >= PARALLEL_MIN_SIZE && connections > 1)
        done = downloadParallel(url, partPath, size, connections, headers, progress, proceed);
#else
    (void) connections;
    (void) PARALLEL_MIN_SIZE;
#endif
    if (!done) downloadSingle(url, partPath, size, headers, progress, proceed);
    if (rename(partPath.c_str(), destPath.c_str()) != 0) {
        remove(destPath.c_str());
        if (rename(partPath.c_str(), destPath.c_str()) != 0) throw Error("The downloaded file could not be saved.");
    }
}

} // namespace net
