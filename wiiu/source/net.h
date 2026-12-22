#pragma once
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct Stopped {}; // the user cancelled, or the app is closing
struct Unpaired : Error {
    using Error::Error;
};

using Rows = std::vector<std::vector<std::string>>;
using Tick = std::function<bool(uint64_t done, uint64_t total)>; // return false to stop

// Requests block, so screens call them through ui::work. Connections are kept and reused.
class Server {
public:
    std::string url; // up to and including "/v1"
    std::string token;

    static void init();
    static void cleanup();

    void find(const std::string &address); // sets url, throws if nothing answers
    Rows get(const std::string &path);
    Rows post(const std::string &path, const std::string &json = "{}");
    void remove(const std::string &path);
    std::string picture(const std::string &path); // empty if there is none
    void upload(const std::string &path, const std::string &file, uint64_t size, const Tick &tick);
    // Resumes a partial file and checks size and SHA-256 at the end.
    void download(const std::string &path, const std::string &file, uint64_t size, const std::string &sha256,
                  const Tick &tick);
    // Download /v1/speedtest into memory (no SD card write) and return MB/s.
    double speedTest(const Tick &tick);

private:
    Rows request(const char *method, const std::string &path, const std::string *body);
};

std::string jsonText(const std::string &s);
std::string encodePath(const std::string &s);
