#include "net.h"
#include "ui.h"
#include <SDL.h>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <mbedtls/sha256.h>
#include <memory>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __WIIU__
#include <nn/ac.h>
#endif

namespace {
std::string certificates;
// Idle connections. Opening an encrypted one is slow on the Wii U, so each is used again.
std::vector<CURL *> idle;
std::mutex idleLock;
constexpr size_t MAX_REPLY = 2 * 1024 * 1024;
constexpr size_t FILE_BUFFER = 2 * 1024 * 1024;
constexpr size_t WRITE_BLOCK = 2 * 1024 * 1024;

struct File {
    FILE *f = nullptr;
    std::unique_ptr<char[]> buffer{new char[FILE_BUFFER]};
    File(const std::string &path, const char *mode) {
        f = fopen(path.c_str(), mode);
        if (!f) throw Error("Cannot open " + path);
        setvbuf(f, buffer.get(), _IOFBF, FILE_BUFFER);
    }
    bool close() {
        bool ok = f && fclose(f) == 0;
        f = nullptr;
        return ok;
    }
    ~File() { close(); }
    File(const File &) = delete;
};

CURL *takeHandle() {
    std::lock_guard guard(idleLock);
    if (idle.empty()) return curl_easy_init();
    CURL *c = idle.back();
    idle.pop_back();
    return c;
}

struct Request {
    CURL *c = takeHandle();
    curl_slist *headers = nullptr;
    std::string reply;
    char message[CURL_ERROR_SIZE]{};
    const Tick *tick = nullptr;
    uint64_t base = 0, total = 0;
    Uint64 lastTick = 0;

    Request(const std::string &url, const std::string &token) {
        if (!c) throw Error("The network could not be started.");
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, message);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiBeam-WiiU");
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION,
                         +[](void *, curl_socket_t fd, curlsocktype) -> int {
#ifdef __WIIU__
                             // REQUIRED for full Ethernet/LAN speed on Wii U nsysnet.
                             // Without SO_WINSCALE/SO_TCPSACK/SO_NOSLOWSTART, libcurl stalls at ~0.23 MB/s.
                             int one = 1;
                             int rcv = 128 * 1024;
                             setsockopt(fd, SOL_SOCKET, SO_WINSCALE, &one, sizeof(one));
                             setsockopt(fd, SOL_SOCKET, SO_TCPSACK, &one, sizeof(one));
                             setsockopt(fd, SOL_SOCKET, SO_NOSLOWSTART, &one, sizeof(one));
                             setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
#else
                             (void) fd;
#endif
                             return CURL_SOCKOPT_OK;
                         });
        // Redirects are not followed, so the console key is only ever sent to the address the user typed.
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_blob blob{certificates.data(), certificates.size(), CURL_BLOB_NOCOPY};
        if (curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob) != CURLE_OK) {
            curl_easy_cleanup(c);
            throw Error("Secure connections are not available.");
        }
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char *p, size_t, size_t n, void *self) -> size_t {
            auto &r = static_cast<Request *>(self)->reply;
            if (r.size() + n > MAX_REPLY) return 0;
            r.append(p, n);
            return n;
        });
        curl_easy_setopt(c, CURLOPT_WRITEDATA, this);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, this);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION,
                         +[](void *self, curl_off_t, curl_off_t down, curl_off_t, curl_off_t up) -> int {
                             auto *r = static_cast<Request *>(self);
                             Uint64 now = SDL_GetTicks64();
                             if (!r->tick || now - r->lastTick < 100) return 0;
                             r->lastTick = now;
                             return (*r->tick)(r->base + (uint64_t) (down + up), r->total) ? 0 : 1;
                         });
        if (!token.empty()) header("Authorization: Bearer " + token);
    }
    void header(const std::string &h) { headers = curl_slist_append(headers, h.c_str()); }
    long perform() {
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        CURLcode e = curl_easy_perform(c);
        if (e == CURLE_ABORTED_BY_CALLBACK) throw Stopped{};
        if (e != CURLE_OK)
            throw Error(std::string("Connection failed: ") + (message[0] ? message : curl_easy_strerror(e)));
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        return status;
    }
    ~Request() {
        curl_easy_reset(c); // forgets the address and key, keeps the connection
        curl_slist_free_all(headers);
        std::lock_guard guard(idleLock);
        idle.push_back(c);
    }
    Request(const Request &) = delete;
};

std::string serverError(const std::string &reply, long status) {
    // Errors look like {"error": "text"}
    size_t key = reply.find("\"error\"");
    size_t from = key == std::string::npos ? key : reply.find('"', reply.find(':', key));
    size_t to = from == std::string::npos ? from : reply.rfind('"');
    if (to != std::string::npos && to > from + 1) return reply.substr(from + 1, to - from - 1);
    if (status == 502 || status == 503)
        return "Home Assistant answered, but the WiiBeam app is not running or not connected.";
    if (status == 404)
        return "WiiBeam was not found at this address. Check that the integration is set up in Home Assistant.";
    return "The server refused the request (" + std::to_string(status) + ").";
}

void check(long status, const std::string &reply) {
    if (status == 401) throw Unpaired("This console is no longer paired. Run setup again.");
    if (status < 200 || status > 299) throw Error(serverError(reply, status));
}

struct Hash {
    mbedtls_sha256_context ctx;
    Hash() {
        mbedtls_sha256_init(&ctx);
        mbedtls_sha256_starts_ret(&ctx, 0);
    }
    ~Hash() { mbedtls_sha256_free(&ctx); }
    void add(const void *p, size_t n) { mbedtls_sha256_update_ret(&ctx, static_cast<const unsigned char *>(p), n); }
    std::string hex() {
        unsigned char d[32];
        mbedtls_sha256_finish_ret(&ctx, d);
        char out[65];
        for (int i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", d[i]);
        return out;
    }
};

struct AsyncWriter {
    File *file;
    std::unique_ptr<char[]> bufs[2];
    size_t lens[2]{0, 0};
    int fillIdx = 0;
    int pendingIdx = -1;
    bool stop = false;
    bool diskError = false;
    SDL_mutex *lock;
    SDL_cond *cond;
    SDL_Thread *thread;

    explicit AsyncWriter(File *f) : file(f) {
        bufs[0].reset(new char[WRITE_BLOCK]);
        bufs[1].reset(new char[WRITE_BLOCK]);
        lock = SDL_CreateMutex();
        cond = SDL_CreateCond();
        thread = SDL_CreateThreadWithStackSize(run, "sdwriter", 256 * 1024, this);
    }

    static int run(void *arg) {
        auto *w = static_cast<AsyncWriter *>(arg);
        SDL_LockMutex(w->lock);
        while (true) {
            while (w->pendingIdx < 0 && !w->stop) {
                SDL_CondWait(w->cond, w->lock);
            }
            if (w->pendingIdx < 0 && w->stop) break;
            int idx = w->pendingIdx;
            size_t len = w->lens[idx];
            SDL_UnlockMutex(w->lock);

            bool ok = true;
            if (!w->diskError && len > 0) {
                if (fwrite(w->bufs[idx].get(), 1, len, w->file->f) != len) {
                    ok = false;
                }
            }

            SDL_LockMutex(w->lock);
            if (!ok) w->diskError = true;
            w->lens[idx] = 0;
            w->pendingIdx = -1;
            SDL_CondSignal(w->cond);
        }
        SDL_UnlockMutex(w->lock);
        return 0;
    }

    bool submitCurrent() {
        if (lens[fillIdx] == 0) return !diskError;
        SDL_LockMutex(lock);
        while (pendingIdx >= 0 && !diskError) {
            SDL_CondWait(cond, lock);
        }
        bool err = diskError;
        if (!err) {
            pendingIdx = fillIdx;
            fillIdx ^= 1;
            SDL_CondSignal(cond);
        }
        SDL_UnlockMutex(lock);
        return !err;
    }

    bool append(const char *p, size_t n) {
        while (n > 0) {
            size_t space = WRITE_BLOCK - lens[fillIdx];
            size_t take = n < space ? n : space;
            memcpy(bufs[fillIdx].get() + lens[fillIdx], p, take);
            lens[fillIdx] += take;
            p += take;
            n -= take;
            if (lens[fillIdx] == WRITE_BLOCK) {
                if (!submitCurrent()) return false;
            }
        }
        return !diskError;
    }

    bool finish() {
        bool ok = submitCurrent();
        SDL_LockMutex(lock);
        stop = true;
        SDL_CondSignal(cond);
        SDL_UnlockMutex(lock);
        if (thread) {
            SDL_WaitThread(thread, nullptr);
            thread = nullptr;
        }
        return ok && !diskError;
    }

    ~AsyncWriter() {
        if (thread) finish();
        if (cond) SDL_DestroyCond(cond);
        if (lock) SDL_DestroyMutex(lock);
    }
};

struct Sink {
    AsyncWriter *writer;
    CURL *c;
    uint64_t written, limit;
    bool resumed;
    bool diskError = false;
    std::string error = {};
};
} // namespace

std::string jsonText(const std::string &s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        if ((unsigned char) c >= 0x20) out += c;
    }
    return out + "\"";
}

std::string encodePath(const std::string &s) {
    std::string out;
    char hex[4];
    for (unsigned char c : s) {
        if (isalnum(c) || strchr("-_.~/", c)) {
            out += (char) c;
        } else {
            snprintf(hex, sizeof hex, "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

void Server::init() {
#ifdef __WIIU__
    nn::ac::Initialize();
    nn::ac::ConnectAsync();
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);
    File f("/vol/content/cacert.pem", "rb");
    char chunk[4096];
    for (size_t n; (n = fread(chunk, 1, sizeof chunk, f.f)) > 0;) certificates.append(chunk, n);
}

void Server::cleanup() {
    for (CURL *c : idle) curl_easy_cleanup(c);
    idle.clear();
    curl_global_cleanup();
#ifdef __WIIU__
    nn::ac::Finalize();
#endif
}

void Server::find(const std::string &address) {
    std::string base = address;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.find("://") == std::string::npos) base = "https://" + base;
    std::string firstError;
    for (const char *suffix : {"/api/wiibeam/v1", "/v1"}) { // through Home Assistant, or directly at home
        url = base + suffix;
        try {
            Rows r = get("/hello");
            if (!r.empty() && r[0][0] == "wiibeam") return;
            if (firstError.empty()) firstError = "This address answers, but it is not WiiBeam.";
        } catch (const Error &e) {
            if (firstError.empty()) firstError = e.what();
        }
    }
    url.clear();
    throw Error(firstError);
}

Rows Server::request(const char *method, const std::string &path, const std::string *body) {
    Tick tick = [](uint64_t, uint64_t) { return !ui::cancelled(); };
    Request r(url + path, token);
    r.tick = &tick;
    curl_easy_setopt(r.c, CURLOPT_CUSTOMREQUEST, method);
    if (body) {
        r.header("Content-Type: application/json");
        curl_easy_setopt(r.c, CURLOPT_POSTFIELDS, body->c_str());
        curl_easy_setopt(r.c, CURLOPT_POSTFIELDSIZE, (long) body->size());
    }
    long status = r.perform();
    check(status, r.reply);
    Rows rows;
    for (size_t at = 0; at < r.reply.size();) {
        size_t end = r.reply.find('\n', at);
        if (end == std::string::npos) end = r.reply.size();
        std::vector<std::string> row(1);
        for (size_t i = at; i < end; i++) {
            if (r.reply[i] == '\t') row.emplace_back();
            else row.back() += r.reply[i];
        }
        rows.push_back(std::move(row));
        at = end + 1;
    }
    return rows;
}

Rows Server::get(const std::string &path) { return request("GET", path, nullptr); }
Rows Server::post(const std::string &path, const std::string &json) { return request("POST", path, &json); }
void Server::remove(const std::string &path) { request("DELETE", path, nullptr); }

std::string Server::picture(const std::string &path) {
    Tick tick = [](uint64_t, uint64_t) { return ui::running(); };
    Request r(url + path, token);
    r.tick = &tick;
    long status = r.perform();
    if (status == 401 || status == 404) return "";
    check(status, r.reply);
    return std::move(r.reply);
}

void Server::upload(const std::string &path, const std::string &file, uint64_t size, const Tick &tick) {
    File f(file, "rb");
    Request r(url + path, token);
    r.tick = &tick;
    r.total = size;
    r.header("Content-Type: application/octet-stream");
    r.header("Expect:");
    curl_easy_setopt(r.c, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(r.c, CURLOPT_INFILESIZE_LARGE, (curl_off_t) size);
    curl_easy_setopt(r.c, CURLOPT_READDATA, f.f);
    curl_easy_setopt(r.c, CURLOPT_READFUNCTION, +[](char *p, size_t s, size_t n, void *fp) -> size_t {
        size_t got = fread(p, 1, s * n, static_cast<FILE *>(fp));
        return got == 0 && ferror(static_cast<FILE *>(fp)) ? CURL_READFUNC_ABORT : got;
    });
    long status = r.perform();
    check(status, r.reply);
}

void Server::download(const std::string &path, const std::string &file, uint64_t size, const std::string &,
                      const Tick &tick) {
    for (int attempt = 0;; attempt++) {
        struct stat st {};
        uint64_t have = stat(file.c_str(), &st) == 0 ? (uint64_t) st.st_size : 0;
        if (have > size) have = 0;
        std::string problem;
        if (have < size) {
            File f(file, have ? "ab" : "wb");
            AsyncWriter writer(&f);
            Request r(url + path, token);
            Sink sink{&writer, r.c, have, size, have > 0};
            r.tick = &tick;
            r.base = have;
            r.total = size;
            if (have) curl_easy_setopt(r.c, CURLOPT_RESUME_FROM_LARGE, (curl_off_t) have);
            curl_easy_setopt(r.c, CURLOPT_BUFFERSIZE, 128L * 1024);
            curl_easy_setopt(r.c, CURLOPT_WRITEDATA, &sink);
            curl_easy_setopt(r.c, CURLOPT_WRITEFUNCTION, +[](char *p, size_t, size_t n, void *self) -> size_t {
                auto *s = static_cast<Sink *>(self);
                long status = 0;
                curl_easy_getinfo(s->c, CURLINFO_RESPONSE_CODE, &status);
                if (status != (s->resumed ? 206 : 200)) { // an error page: keep it out of the game file
                    if (s->error.size() < 4096) s->error.append(p, n);
                    return n;
                }
                if (s->written + n > s->limit) return 0;
                if (!s->writer->append(p, n)) {
                    s->diskError = true;
                    return 0;
                }
                s->written += n;
                return n;
            });
            try {
                long status = r.perform();
                if (status >= 400) check(status, sink.error);
                if (status != (have ? 206 : 200)) throw Error("The server sent an unexpected answer.");
            } catch (const Unpaired &) {
                writer.finish();
                throw;
            } catch (const Error &e) {
                problem = e.what();
            }
            bool flushed = writer.finish();
            bool closed = f.close();
            if (sink.diskError || !flushed || !closed) throw Error("The SD card is full or cannot be written.");
            if (problem.empty() && sink.written != size) problem = "The download ended early.";
            if (sink.written > have) attempt = 0; // it is moving, so keep going
        }
        if (problem.empty()) {
            return;
        }
        if (attempt >= 4) throw Error(problem + " Try again; finished parts are kept.");
        for (int i = 0; i < 30; i++) {
            if (!tick(have, size)) throw Stopped{};
            SDL_Delay(100);
        }
    }
}

double Server::speedTest(const Tick &tick) {
    struct Discard {
        uint64_t bytes = 0;
    } disc;
    Request r(url + "/speedtest", "");
    r.tick = &tick;
    r.total = 16ULL * 1024 * 1024;
    curl_easy_setopt(r.c, CURLOPT_BUFFERSIZE, 128L * 1024);
    curl_easy_setopt(r.c, CURLOPT_WRITEDATA, &disc);
    curl_easy_setopt(r.c, CURLOPT_WRITEFUNCTION, +[](char *, size_t, size_t n, void *self) -> size_t {
        static_cast<Discard *>(self)->bytes += n;
        return n;
    });
    Uint64 t0 = SDL_GetTicks64();
    long status = r.perform();
    Uint64 ms = SDL_GetTicks64() - t0;
    if (status != 200 || disc.bytes == 0 || ms == 0) {
        throw Error("Speed test failed (HTTP " + std::to_string(status) + ").");
    }
    return (double) disc.bytes / ((double) ms / 1000.0) / (1024.0 * 1024.0);
}
