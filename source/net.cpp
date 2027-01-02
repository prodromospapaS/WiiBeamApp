#include "net.h"
#include "pool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <exception>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __WIIU__
#include <coreinit/memdefaultheap.h>
#include <nn/ac.h>
#include <nn/nets2/somemopt.h>
#include <nsysnet/_socket.h>
#endif

namespace {
std::string certificates;
// Idle connections. Opening an encrypted one is slow on the Wii U, so each is used again.
// Cap both active and idle handles so background threads can never exhaust CafeOS's socket limit
// or trigger simultaneous mbedTLS heap spikes.
std::vector<CURL *> idle;
std::mutex idleLock;
std::condition_variable idleCv;
int activeRequests = 0;
constexpr int MAX_CONCURRENT_REQUESTS = 4;
constexpr size_t MAX_IDLE_HANDLES = 4;
constexpr size_t MAX_REPLY = 8 * 1024 * 1024;
constexpr uint64_t PARALLEL_MIN_SIZE = 2 * 1024 * 1024; // match NUSspli: parallelize files >= 2 MB
constexpr size_t CHUNK = 256 * 1024;

#ifdef __WIIU__
// CafeOS backs socket buffers from a tiny default pool that silently clamps SO_RCVBUF.
// Donating 3 MB (the maximum somemopt() accepts) and setting SO_RUSRBUF on each socket lets
// the stack actually grant 256 KB receive windows.
constexpr size_t SOCKET_POOL_SIZE = 0x300000;
constexpr int SOCKET_RCVBUF = 256 * 1024;
constexpr int SOCKET_RCVBUF_FALLBACK = 64 * 1024;
std::thread socketPoolThread;
std::atomic<bool> socketPoolDonated{false};
std::atomic<bool> socketPoolStarted{false};
std::atomic<bool> socketPoolWaited{false};
std::mutex socketPoolMutex;

void initSocketPool() {
    if (socketPoolStarted.exchange(true)) return;
    socketPoolThread = std::thread([] {
        background(20);
        try {
            int ret = -1;
            void *pool = MEMAllocFromDefaultHeapEx(SOCKET_POOL_SIZE, 0x40);
            if (pool) {
                // Blocks until socket_lib_finish() runs during cleanup().
                ret = somemopt(SOMEMOPT_REQUEST_INIT, pool, SOCKET_POOL_SIZE, SOMEMOPT_FLAGS_NONE);
                MEMFreeToDefaultHeap(pool);
            }
            if (ret < 0) somemopt(SOMEMOPT_REQUEST_CANCEL_WAIT, nullptr, 0, SOMEMOPT_FLAGS_NONE);
        } catch (...) {
            somemopt(SOMEMOPT_REQUEST_CANCEL_WAIT, nullptr, 0, SOMEMOPT_FLAGS_NONE);
        }
    });
}

// Wait for the async somemopt donation lazily before a large download, never blocking app startup.
void ensureSocketPoolReady() {
    if (socketPoolWaited.load()) return;
    std::lock_guard guard(socketPoolMutex);
    if (socketPoolWaited.load() || !socketPoolStarted.load()) return;
    const int used = somemopt(SOMEMOPT_REQUEST_WAIT_FOR_INIT, nullptr, 0, SOMEMOPT_FLAGS_NONE);
    socketPoolDonated = used > 0;
    socketPoolWaited = true;
}

void releaseSocketPool() {
    if (!socketPoolStarted.load()) return;
    if (socketPoolThread.joinable()) {
        socket_lib_finish();
        socket_lib_init();
        socketPoolThread.join();
    }
    socketPoolDonated = false;
    socketPoolStarted = false;
    socketPoolWaited = false;
}
#endif

// Without these (plus the somemopt pool above) the console's network code stalls at ~0.23-0.3 MB/s.
int tuneSocket(void *, [[maybe_unused]] curl_socket_t fd, curlsocktype) {
#ifdef __WIIU__
    int one = 1;
    int sendBuf = SOCKET_RCVBUF_FALLBACK;
    int receive = SOCKET_RCVBUF;
    setsockopt(fd, SOL_SOCKET, SO_WINSCALE, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_TCPSACK, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_NOSLOWSTART, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sendBuf, sizeof sendBuf);
    if (socketPoolDonated.load()) {
        // Opt into the donated pool before requesting a large receive buffer.
        if (setsockopt(fd, SOL_SOCKET, SO_RUSRBUF, &one, sizeof one) != 0) receive = SOCKET_RCVBUF_FALLBACK;
    } else {
        receive = SOCKET_RCVBUF_FALLBACK;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive, sizeof receive) != 0 && receive != SOCKET_RCVBUF_FALLBACK) {
        receive = SOCKET_RCVBUF_FALLBACK;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive, sizeof receive);
    }
#endif
    return CURL_SOCKOPT_OK;
}

// The options shared by every request: timeouts, the console's TCP tuning and the bundled certificates.
void applyCommon(CURL *c) {
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiBeam");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 128L * 1024L);
    curl_easy_setopt(c, CURLOPT_MAXCONNECTS, 2L);
    curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, +tuneSocket);
    curl_blob blob{certificates.data(), certificates.size(), CURL_BLOB_NOCOPY};
    if (curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob) != CURLE_OK) throw Error("Secure connections are not available.");
}

// A small reply kept in memory (covers, metadata, login). Reuses a pooled connection and caps concurrency.
struct Request {
    CURL *c = nullptr;
    std::string reply;
    const std::function<bool()> &proceed;
    explicit Request(const std::function<bool()> &proceed) : proceed(proceed) {
        std::unique_lock guard(idleLock);
        while (activeRequests >= MAX_CONCURRENT_REQUESTS) {
            if (proceed && !proceed()) throw Stopped{};
            idleCv.wait_for(guard, std::chrono::milliseconds(100));
        }
        if (proceed && !proceed()) throw Stopped{};
        activeRequests++;
        if (idle.empty()) {
            guard.unlock();
            c = curl_easy_init();
            if (!c) {
                guard.lock();
                activeRequests--;
                idleCv.notify_one();
                throw Error("The network could not be started.");
            }
        } else {
            c = idle.back();
            idle.pop_back();
        }
    }
    ~Request() {
        if (c) curl_easy_reset(c); // forgets the address, keeps the connection
        std::lock_guard guard(idleLock);
        activeRequests--;
        if (c) {
            if (idle.size() < MAX_IDLE_HANDLES) idle.push_back(c);
            else curl_easy_cleanup(c);
        }
        idleCv.notify_one();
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
    const auto &fn = static_cast<Request *>(self)->proceed;
    return (!fn || fn()) ? 0 : 1;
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

// Sequential writer that splits output across FAT32-safe parts (`base`, `base.1`, `base.2`, ...) of SPLIT_PART_SIZE.
struct SplitWriter {
    std::string base;
    int fd = -1;
    int part = 0;
    uint64_t inPart = 0;
    uint64_t totalWritten = 0;
    int lastErr = 0;

    ~SplitWriter() { close(); }

    void close() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    // Opens at the end of existing contiguous parts (or truncates to 0 if `resume == 0`).
    bool openAt(uint64_t resume) {
        close();
        if (resume == 0) {
            net::removeSplit(base);
            part = 0;
            inPart = 0;
            totalWritten = 0;
            fd = ::open(net::splitPartName(base, 0).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd < 0) lastErr = errno;
            return fd >= 0;
        }
        part = (int) (resume / net::SPLIT_PART_SIZE);
        inPart = resume % net::SPLIT_PART_SIZE;
        totalWritten = resume;
        if (part >= net::MAX_SPLIT_PARTS) {
            lastErr = EFBIG;
            return false;
        }
        if (inPart == 0) {
            // Exact boundary after a full previous part: start the next part fresh.
            fd = ::open(net::splitPartName(base, part).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd < 0) lastErr = errno;
            return fd >= 0;
        }
        fd = ::open(net::splitPartName(base, part).c_str(), O_WRONLY | O_CREAT, 0666);
        if (fd < 0) {
            lastErr = errno;
            return false;
        }
        if (lseek(fd, 0, SEEK_END) < 0) {
            lastErr = errno;
            close();
            return false;
        }
        return true;
    }

    bool nextPart() {
        close();
        part++;
        inPart = 0;
        if (part >= net::MAX_SPLIT_PARTS) {
            lastErr = EFBIG;
            return false;
        }
        fd = ::open(net::splitPartName(base, part).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) lastErr = errno;
        return fd >= 0;
    }

    bool write(const char *data, size_t n) {
        size_t at = 0;
        while (at < n) {
            if (inPart == net::SPLIT_PART_SIZE && !nextPart()) return false;
            const size_t room = (size_t) std::min<uint64_t>(n - at, net::SPLIT_PART_SIZE - inPart);
            const size_t step = std::min<size_t>(CHUNK, room);
            ssize_t w = ::write(fd, data + at, step);
            if (w <= 0) {
                lastErr = errno;
                return false;
            }
            at += (size_t) w;
            inPart += (uint64_t) w;
            totalWritten += (uint64_t) w;
        }
        return true;
    }
};

struct SingleWrite {
    SplitWriter *out;
    uint64_t done, total;
    const std::function<void(uint64_t, uint64_t)> *progress;
    const std::function<bool()> *proceed;
    double lastReport;
    std::vector<char> buf;
    bool bad = false;
    int err = 0;
    bool html = false;

    bool flush() {
        if (!out->write(buf.data(), buf.size())) {
            bad = true;
            err = out->lastErr;
            return false;
        }
        buf.clear();
        return true;
    }
};

size_t toFileSingle(char *p, size_t, size_t n, void *self) {
    auto *s = static_cast<SingleWrite *>(self);
    if (!(*s->proceed)()) return 0;
    s->buf.insert(s->buf.end(), p, p + n);
    if (s->buf.size() >= CHUNK && !s->flush()) return 0;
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
    uint64_t resume = net::splitSize(partPath);
    if (size && resume > size) {
        resume = 0;
        net::removeSplit(partPath);
    }

    SplitWriter writer{partPath};
    if (!writer.openAt(resume))
        throw Error(std::string("The SD card could not be written (") + strerror(writer.lastErr) + ").");

    CURL *c = curl_easy_init();
    if (!c) {
        writer.close();
        throw Error("The network could not be started.");
    }
    applyCommon(c);
    Headers hdrs = makeHeaders(headers);
    if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs.get());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    if (resume) curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t) resume);
    SingleWrite s{&writer, resume, size, &progress, &proceed, 0, {}, false, 0, false};
    s.buf.reserve(CHUNK + 64 * 1024);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +toFileSingle);
    CURLcode e = curl_easy_perform(c);
    if (e == CURLE_OK && !s.buf.empty()) s.flush();
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    bool html = looksLikeLoginPage(c);
    writer.close();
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

#ifdef __WIIU__
// Parallel chunk downloader with strictly sequential SD writes. Fetches 2 MB ranges in parallel into a small RAM
// window and writes them in order in 256 KB blocks — full Ethernet speed, zero seeks past EOF, clean byte-prefix resume.
constexpr uint64_t WINDOW_CHUNK = 2 * 1024 * 1024; // 2 MB chunks let TCP ramp up and cut HTTP overhead 4x
constexpr uint64_t WINDOW_SLOTS = 6;               // 6 slots = ~12 MB max RAM, plenty of buffer ahead of SD writes

struct WindowDownload {
    std::string url;
    std::string originalUrl;
    uint64_t baseOffset = 0;
    uint64_t total = 0;
    uint64_t numChunks = 0;
    const std::vector<std::string> *headers = nullptr;
    const std::function<void(uint64_t, uint64_t)> *progress = nullptr;
    const std::function<bool()> *proceed = nullptr;

    std::mutex lock;
    std::condition_variable cv;
    uint64_t nextAssign = 0;
    uint64_t nextWrite = 0;
    uint64_t received = 0;
    double lastReport = 0;
    std::map<uint64_t, std::vector<char>> ready;
    std::atomic<bool> stop{false};
    std::atomic<bool> rangeIgnored{false};
    std::atomic<bool> authNeeded{false};
    std::exception_ptr error;
};

size_t discardBody(char *, size_t, size_t n, void *) { return n; }

int keepProbeGoing(void *self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto *proceed = static_cast<const std::function<bool()> *>(self);
    return (!proceed || !(*proceed) || (*proceed)()) ? 0 : 1;
}

// Resolves Archive.org's 302 redirect to the final storage node (ia*.us.archive.org) once before spawning
// workers, so each 2 MB chunk reuses a persistent keep-alive connection instead of chasing a 302 every time.
std::string resolveRedirectUrl(const std::string &url, const std::vector<std::string> &headers,
                               const std::function<bool()> &proceed) {
    CURL *c = curl_easy_init();
    if (!c) return url;
    std::string resolved = url;
    try {
        applyCommon(c);
        Headers hdrs = makeHeaders(headers);
        if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs.get());
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_RANGE, "0-0");
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +discardBody);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, const_cast<std::function<bool()> *>(&proceed));
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +keepProbeGoing);
        const CURLcode e = curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        const bool html = looksLikeLoginPage(c);
        char *eff = nullptr;
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
        if (e == CURLE_OK && (status == 206 || status == 200) && !html && eff && eff[0]) resolved = eff;
    } catch (...) {
    }
    curl_easy_cleanup(c);
    return resolved;
}

struct ChunkTarget {
    WindowDownload *wd;
    std::vector<char> *buf;
    size_t expected;
    size_t added = 0;
};

size_t toWindowChunk(char *p, size_t, size_t n, void *self) {
    auto *t = static_cast<ChunkTarget *>(self);
    WindowDownload *wd = t->wd;
    if (wd->stop || !(*wd->proceed)()) return 0;
    size_t room = t->expected > t->buf->size() ? t->expected - t->buf->size() : 0;
    size_t take = std::min(n, room);
    if (take > 0) {
        try {
            t->buf->insert(t->buf->end(), p, p + take);
            t->added += take;
            std::lock_guard guard(wd->lock);
            wd->received += take;
            double nowT = now();
            if (nowT - wd->lastReport >= 0.2) {
                wd->lastReport = nowT;
                (*wd->progress)(wd->received, wd->total);
            }
        } catch (...) {
            // Never throw across libcurl's C stack.
            std::lock_guard guard(wd->lock);
            if (!wd->error) wd->error = std::current_exception();
            wd->stop = true;
            wd->cv.notify_all();
            return 0;
        }
    }
    return take;
}

int keepWindowGoing(void *self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto *wd = static_cast<WindowDownload *>(self);
    return (wd->stop || !(*wd->proceed)()) ? 1 : 0;
}

void runWindowWorker(WindowDownload *wd) {
    background(20); // keep the UI thread responsive during parallel downloads
    CURL *c = nullptr;
    try {
        c = curl_easy_init();
        if (!c) {
            std::lock_guard guard(wd->lock);
            if (!wd->error) wd->error = std::make_exception_ptr(Error("The network could not be started."));
            wd->stop = true;
            wd->cv.notify_all();
            return;
        }
        Headers hdrs = makeHeaders(*wd->headers);
        std::string activeUrl = wd->url;
        auto configure = [&](const std::string &targetUrl) {
            curl_easy_reset(c);
            applyCommon(c);
            curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 256L * 1024L);
            if (hdrs) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdrs.get());
            curl_easy_setopt(c, CURLOPT_URL, targetUrl.c_str());
            // Hard cap per 2 MB chunk so a trickle stream can never deadlock the sliding window.
            curl_easy_setopt(c, CURLOPT_TIMEOUT, 90L);
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(c, CURLOPT_XFERINFODATA, wd);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +keepWindowGoing);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +toWindowChunk);
        };
        configure(activeUrl);

        while (true) {
            uint64_t idx = 0;
            {
                std::unique_lock guard(wd->lock);
                while (!(wd->stop || !(*wd->proceed)() || wd->nextAssign >= wd->numChunks ||
                         (wd->nextAssign - wd->nextWrite) < WINDOW_SLOTS)) {
                    wd->cv.wait_for(guard, std::chrono::milliseconds(150));
                }
                if (wd->stop || !(*wd->proceed)() || wd->nextAssign >= wd->numChunks) break;
                idx = wd->nextAssign++;
            }
            const uint64_t start = wd->baseOffset + idx * WINDOW_CHUNK;
            const uint64_t end = std::min(start + WINDOW_CHUNK, wd->total) - 1;
            const size_t expected = (size_t) (end - start + 1);
            std::vector<char> buf;
            buf.reserve(expected);
            bool ok = false;

            for (int attempt = 0; attempt < 4; attempt++) {
                if (wd->stop || !(*wd->proceed)()) break;
                buf.clear();
                std::string range = std::to_string(start) + "-" + std::to_string(end);
                curl_easy_setopt(c, CURLOPT_RANGE, range.c_str());
                ChunkTarget target{wd, &buf, expected, 0};
                curl_easy_setopt(c, CURLOPT_WRITEDATA, &target);
                CURLcode e = curl_easy_perform(c);
                long status = 0;
                curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
                bool html = looksLikeLoginPage(c);

                if (status == 401 || status == 403 || (status == 200 && html)) {
                    // If a resolved redirect URL expired mid-download, fall back to the original URL once.
                    if (activeUrl != wd->originalUrl) {
                        activeUrl = wd->originalUrl;
                        configure(activeUrl);
                        if (target.added > 0) {
                            std::lock_guard guard(wd->lock);
                            wd->received = wd->received > target.added ? wd->received - target.added : 0;
                        }
                        continue;
                    }
                    wd->authNeeded = true;
                    wd->stop = true;
                    wd->cv.notify_all();
                    break;
                }
                if (status == 200) {
                    wd->rangeIgnored = true;
                    wd->stop = true;
                    wd->cv.notify_all();
                    break;
                }
                if (wd->stop || !(*wd->proceed)()) break;
                if (e == CURLE_OK && status == 206 && buf.size() == expected) {
                    ok = true;
                    break;
                }
                if (target.added > 0) {
                    std::lock_guard guard(wd->lock);
                    wd->received = wd->received > target.added ? wd->received - target.added : 0;
                }
                // Reconfigure on transport error to drop a stale socket and retry cleanly.
                configure(activeUrl);
                std::this_thread::sleep_for(std::chrono::milliseconds(400 * (attempt + 1)));
            }

            if (ok) {
                std::lock_guard guard(wd->lock);
                wd->ready.emplace(idx, std::move(buf));
                wd->cv.notify_all();
            } else {
                std::lock_guard guard(wd->lock);
                if (!wd->stop && (*wd->proceed)() && !wd->error)
                    wd->error = std::make_exception_ptr(Error("The download stopped early. Try again to continue it."));
                wd->stop = true;
                wd->cv.notify_all();
                break;
            }
        }
    } catch (...) {
        // Never let an exception escape std::thread (std::terminate freezes the console).
        std::lock_guard guard(wd->lock);
        if (!wd->error) wd->error = std::current_exception();
        wd->stop = true;
        wd->cv.notify_all();
    }
    if (c) curl_easy_cleanup(c);
}

bool downloadParallelSequential(const std::string &url, const std::string &partPath, uint64_t size, int connections,
                                const std::vector<std::string> &headers,
                                const std::function<void(uint64_t, uint64_t)> &progress,
                                const std::function<bool()> &proceed) {
    uint64_t resume = net::splitSize(partPath);
    if (resume > size) {
        resume = 0;
        net::removeSplit(partPath);
    }
    if (resume == size) {
        remove((partPath + ".ranges").c_str());
        progress(size, size);
        return true;
    }

    SplitWriter writer{partPath};
    if (!writer.openAt(resume))
        throw Error(std::string("The SD card could not be written (") + strerror(writer.lastErr) + ").");

    WindowDownload wd;
    wd.originalUrl = url;
    wd.url = resolveRedirectUrl(url, headers, proceed);
    wd.baseOffset = resume;
    wd.total = size;
    wd.numChunks = (size - resume + WINDOW_CHUNK - 1) / WINDOW_CHUNK;
    wd.headers = &headers;
    wd.progress = &progress;
    wd.proceed = &proceed;
    wd.received = resume;

    const int nWorkers = (int) std::min<uint64_t>(std::max(1, connections), wd.numChunks);
    progress(wd.received, wd.total);

    std::vector<std::thread> pool;
    for (int i = 0; i < nWorkers; i++) pool.emplace_back(runWindowWorker, &wd);

    while (wd.nextWrite < wd.numChunks) {
        std::vector<char> chunk;
        {
            std::unique_lock guard(wd.lock);
            while (!(wd.stop || !proceed() || wd.ready.count(wd.nextWrite) > 0)) {
                wd.cv.wait_for(guard, std::chrono::milliseconds(150));
            }
            if (wd.stop || !proceed()) break;
            auto it = wd.ready.find(wd.nextWrite);
            chunk = std::move(it->second);
            wd.ready.erase(it);
            wd.nextWrite++;
            wd.cv.notify_all(); // free a window slot immediately for waiting workers
        }
        if (!writer.write(chunk.data(), chunk.size())) {
            const int err = writer.lastErr;
            std::lock_guard guard(wd.lock);
            if (!wd.error)
                wd.error = std::make_exception_ptr(
                    Error(std::string("The SD card is full or cannot be written (") + strerror(err) + ")."));
            wd.stop = true;
            wd.cv.notify_all();
            break;
        }
    }

    {
        std::lock_guard guard(wd.lock);
        wd.stop = true;
        wd.cv.notify_all();
    }
    for (auto &t : pool) t.join();
    writer.close();

    if (wd.rangeIgnored) {
        net::removeSplit(partPath);
        return false;
    }
    if (wd.authNeeded) throw net::AuthError("This game needs you to sign in to Archive.org. Add your account in Settings.");
    if (!proceed()) throw Stopped{};
    if (wd.error) std::rethrow_exception(wd.error);
    if (wd.nextWrite < wd.numChunks) throw Error("The download stopped early. Try again to continue it.");
    remove((partPath + ".ranges").c_str());
    progress(size, size);
    return true;
}
#endif

} // namespace

namespace net {
void init() {
#ifdef __WIIU__
    nn::ac::Initialize();
    nn::ac::ConnectAsync();
    initSocketPool();
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);
    if (FILE *f = fopen("/vol/content/cacert.pem", "rb")) {
        char chunk[4096];
        for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) certificates.append(chunk, n);
        fclose(f);
    }
}

void cleanup() {
    {
        std::lock_guard guard(idleLock);
        for (CURL *c : idle) curl_easy_cleanup(c);
        idle.clear();
    }
    curl_global_cleanup();
#ifdef __WIIU__
    releaseSocketPool();
    nn::ac::Finalize();
#endif
}

void waitConnected(int maxMs, const std::function<bool()> &proceed) {
#ifdef __WIIU__
    int waited = 0;
    while (waited < maxMs) {
        if (proceed && !proceed()) return;
        bool connected = false;
        if (nn::ac::IsApplicationConnected(&connected).IsSuccess() && connected) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        waited += 100;
    }
#else
    (void) maxMs;
    (void) proceed;
#endif
}

std::string fetch(const std::string &url, const std::function<bool()> &proceed) {
    Request r(proceed);
    CURL *c = r.c;
    applyCommon(c);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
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

std::string splitPartName(const std::string &path, int index) {
    return index == 0 ? path : path + "." + std::to_string(index);
}

uint64_t splitSize(const std::string &path) {
    uint64_t total = 0;
    for (int i = 0; i < MAX_SPLIT_PARTS; i++) {
        const std::string name = splitPartName(path, i);
        struct stat st {};
        if (stat(name.c_str(), &st) != 0) break;
        total += (uint64_t) st.st_size;
    }
    return total;
}

void removeSplit(const std::string &path) {
    for (int i = 0; i < MAX_SPLIT_PARTS; i++) remove(splitPartName(path, i).c_str());
}

void download(const std::string &url, const std::string &destPath, uint64_t size, const std::vector<std::string> &headers,
              const std::function<void(uint64_t, uint64_t)> &progress, const std::function<bool()> &proceed, int connections) {
#ifdef __WIIU__
    ensureSocketPoolReady();
#endif
    const std::string partPath = destPath + ".part";
    bool done = false;
#ifndef __WIIU__
    if (size >= PARALLEL_MIN_SIZE && size <= SPLIT_PART_SIZE && connections > 1)
        done = downloadParallel(url, partPath, size, connections, headers, progress, proceed);
#else
    if (size >= PARALLEL_MIN_SIZE && connections > 1)
        done = downloadParallelSequential(url, partPath, size, connections, headers, progress, proceed);
#endif
    if (!done) downloadSingle(url, partPath, size, headers, progress, proceed);
    removeSplit(destPath);
    for (int i = 0; i < MAX_SPLIT_PARTS; i++) {
        const std::string src = splitPartName(partPath, i);
        struct stat st {};
        if (stat(src.c_str(), &st) != 0) break;
        const std::string dst = splitPartName(destPath, i);
        if (rename(src.c_str(), dst.c_str()) != 0) {
            remove(dst.c_str());
            if (rename(src.c_str(), dst.c_str()) != 0) throw Error("The downloaded file could not be saved.");
        }
    }
}

} // namespace net
