#include "net.h"
#include <curl/curl.h>
#include <cstdio>
#include <mutex>
#include <sys/socket.h>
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
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiBeam");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, +[](void *, [[maybe_unused]] curl_socket_t fd, curlsocktype) -> int {
#ifdef __WIIU__
        // Without these the console's network code stalls at about 0.23 MB/s.
        int one = 1;
        int receive = 128 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_WINSCALE, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_TCPSACK, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_NOSLOWSTART, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive, sizeof receive);
#endif
        return CURL_SOCKOPT_OK;
    });
    curl_blob blob{certificates.data(), certificates.size(), CURL_BLOB_NOCOPY};
    if (curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob) != CURLE_OK) throw Error("Secure connections are not available.");
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](char *p, size_t, size_t n, void *self) -> size_t {
        auto &reply = static_cast<Request *>(self)->reply;
        if (reply.size() + n > MAX_REPLY) return 0;
        reply.append(p, n);
        return n;
    });
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &r);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, +[](void *self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
        return static_cast<Request *>(self)->proceed() ? 0 : 1;
    });
    const CURLcode e = curl_easy_perform(c);
    if (e == CURLE_ABORTED_BY_CALLBACK) throw Stopped{};
    if (e != CURLE_OK) throw Error(std::string("Connection failed: ") + curl_easy_strerror(e));
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (status == 404 || status == 403) return "";
    if (status != 200) throw Error("Connection failed (" + std::to_string(status) + ").");
    return std::move(r.reply);
}
} // namespace net
