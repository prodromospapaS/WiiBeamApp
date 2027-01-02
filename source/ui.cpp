#include "ui.h"
#include "pool.h"
#include <SDL.h>
#include <SDL_image.h>
#include <SDL_ttf.h>
#undef main // SDL only needs to wrap main on other systems
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <exception>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <thread>
#ifdef __WIIU__
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memory.h>
#include <coreinit/systeminfo.h>
#include <vpad/input.h>
#else
#include "preview.h"
#endif

namespace {
constexpr int W = 1280, H = 720, HEADER = 92, FOOTER = 64;
constexpr int SMALL = 24, NORMAL = 28, LARGE = 34, TITLE = 42;

constexpr SDL_Color rgb(uint32_t v) { return {(Uint8) (v >> 16), (Uint8) (v >> 8), (Uint8) v, 255}; }
constexpr SDL_Color BACK = rgb(0x0D141E), BAR = rgb(0x141F2D), PANEL = rgb(0x1C2A3C), RAISED = rgb(0x2A3E57),
                    ACCENT = rgb(0x00B4F0), TEXT = rgb(0xF3F7FB), DIM = rgb(0xA9BACB), GOOD = rgb(0x74DE92),
                    BAD = rgb(0xFF9388), DARK = rgb(0x06121A), TRACK = rgb(0x4A617E);

SDL_Window *window;
SDL_Renderer *renderer;
SDL_Texture *disc; // a smooth white circle, used for every rounded corner
std::map<int, TTF_Font *> fonts;
std::atomic<bool> alive{true};
uint32_t frame = 0;
std::atomic<int> artworkDoneCount{0}, artworkTotalCount{0};
std::atomic<bool> workIsActive{false};

// -- Input ---------------------------------------------------------------------

enum Key { A = 1, B = 2, X = 4, Y = 8, L = 16, R = 32, ZL = 64, ZR = 128, PLUS = 256, MINUS = 512,
           LEFT = 1024, UP = 2048, RIGHT = 4096, DOWN = 8192 };
constexpr uint32_t DIRECTIONS = LEFT | UP | RIGHT | DOWN;

struct {
    uint32_t pressed = 0, held = 0, repeatAt = 0;
    bool tap = false, touching = false, dragging = false;
    int x = 0, y = 0, startX = 0, startY = 0, dy = 0;
    float fling = 0;
} in;

uint32_t joystickKey(int button) {
    // SDL numbers the buttons of every Wii U controller the same way; 16-19 are the left stick.
    static const uint32_t map[] = {A, B, X, Y, 0, 0, L, R, ZL, ZR, PLUS, MINUS, LEFT, UP, RIGHT, DOWN, LEFT, UP, RIGHT, DOWN};
    return button < (int) SDL_arraysize(map) ? map[button] : 0;
}

void press(uint32_t k, bool down) {
    if (!down) {
        in.held &= ~k;
        return;
    }
    in.pressed |= k;
    in.held |= k;
    in.repeatAt = SDL_GetTicks() + 380;
}

void touch(Uint32 type, float fx, float fy) {
    const int x = (int) (fx * W), y = (int) (fy * H);
    if (type == SDL_FINGERDOWN) {
        in.touching = true;
        in.dragging = false;
        in.startX = x;
        in.startY = y;
        in.fling = 0;
    } else if (type == SDL_FINGERMOTION && in.touching) {
        if (!in.dragging && std::abs(x - in.startX) + std::abs(y - in.startY) > 22) in.dragging = true;
        if (in.dragging) in.dy += y - in.y;
    } else if (type == SDL_FINGERUP && in.touching) {
        in.touching = false;
        in.tap = !in.dragging;
    }
    in.x = x;
    in.y = y;
}

void readInput() {
    in.pressed = 0;
    in.tap = false;
    in.dy = 0;
#ifndef __WIIU__
    preview::step(renderer);
#endif
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
            case SDL_QUIT: alive = false; break;
            case SDL_JOYDEVICEADDED: SDL_JoystickOpen(e.jdevice.which); break;
            case SDL_JOYDEVICEREMOVED:
                if (auto *j = SDL_JoystickFromInstanceID(e.jdevice.which)) SDL_JoystickClose(j);
                in.held = 0;
                break;
            case SDL_JOYBUTTONDOWN:
            case SDL_JOYBUTTONUP: press(joystickKey(e.jbutton.button), e.type == SDL_JOYBUTTONDOWN); break;
            case SDL_FINGERDOWN:
            case SDL_FINGERMOTION:
            case SDL_FINGERUP: touch(e.type, e.tfinger.x, e.tfinger.y); break;
            case SDL_APP_DIDENTERFOREGROUND: in.held = 0; break;
        }
    }
    if ((in.held & DIRECTIONS) && SDL_TICKS_PASSED(SDL_GetTicks(), in.repeatAt)) {
        in.pressed |= in.held & DIRECTIONS;
        in.repeatAt = SDL_GetTicks() + 90;
    }
}

// -- Drawing -------------------------------------------------------------------

void fill(SDL_Rect r, SDL_Color c, int radius = 0) {
    if (radius <= 0) {
        SDL_SetRenderDrawColor(renderer, c.r, c.g, c.b, c.a);
        SDL_RenderFillRect(renderer, &r);
        return;
    }
    radius = std::min({radius, r.w / 2, r.h / 2});
    SDL_SetTextureColorMod(disc, c.r, c.g, c.b);
    for (int i = 0; i < 4; i++) {
        SDL_Rect from{(i & 1) * 32, (i >> 1) * 32, 32, 32};
        SDL_Rect to{(i & 1) ? r.x + r.w - radius : r.x, (i >> 1) ? r.y + r.h - radius : r.y, radius, radius};
        SDL_RenderCopy(renderer, disc, &from, &to);
    }
    fill({r.x + radius, r.y, r.w - 2 * radius, r.h}, c);
    fill({r.x, r.y + radius, radius, r.h - 2 * radius}, c);
    fill({r.x + r.w - radius, r.y + radius, radius, r.h - 2 * radius}, c);
}

SDL_Rect grow(SDL_Rect r, int by) { return {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by}; }

struct Label {
    SDL_Texture *texture;
    int w, h;
    uint32_t used;
};
std::map<std::string, Label> labels;

int textWidth(const std::string &s, int size) {
    int w = 0;
    TTF_SizeUTF8(fonts[size], s.c_str(), &w, nullptr);
    return w;
}

std::string shorten(std::string s, int size, int width) {
    if (textWidth(s, size) <= width) return s;
    while (!s.empty()) {
        while (!s.empty() && ((unsigned char) s.back() & 0xC0) == 0x80) s.pop_back();
        if (!s.empty()) s.pop_back();
        while (!s.empty() && s.back() == ' ') s.pop_back();
        if (textWidth(s + "...", size) <= width) return s + "...";
    }
    return s;
}

// width > 0 limits the text: to one shortened line, or to a wrapped block when wrap is set.
const Label &label(const std::string &s, int size, SDL_Color c, int width, bool wrap) {
    std::string key = std::to_string(size) + (wrap ? "w" : "l") + std::to_string(width) + "," +
                      std::to_string(c.r << 16 | c.g << 8 | c.b) + ":" + s;
    auto it = labels.find(key);
    if (it == labels.end()) {
        SDL_Surface *surface =
            s.empty() ? nullptr
            : wrap    ? TTF_RenderUTF8_Blended_Wrapped(fonts[size], s.c_str(), c, width)
                      : TTF_RenderUTF8_Blended(fonts[size], (width ? shorten(s, size, width) : s).c_str(), c);
        Label l{nullptr, 0, 0, frame};
        if (surface) {
            l = {SDL_CreateTextureFromSurface(renderer, surface), surface->w, surface->h, frame};
            SDL_FreeSurface(surface);
        }
        it = labels.emplace(std::move(key), l).first;
    }
    it->second.used = frame;
    return it->second;
}

enum Align { Left, Center, Right };
SDL_Rect text(const std::string &s, int x, int y, int size, SDL_Color c = TEXT, Align align = Left, int width = 0,
              bool wrap = false) {
    const Label &l = label(s, size, c, width, wrap);
    SDL_Rect r{align == Left ? x : align == Center ? x - l.w / 2 : x - l.w, y, l.w, l.h};
    if (l.texture) SDL_RenderCopy(renderer, l.texture, nullptr, &r);
    return r;
}

// Text centred vertically around y.
SDL_Rect middle(const std::string &s, int x, int y, int size, SDL_Color c = TEXT, Align align = Left, int width = 0) {
    return text(s, x, y - label(s, size, c, width, false).h / 2, size, c, align, width);
}

void bar(SDL_Rect r, double part, SDL_Color col = ACCENT) {
    fill(r, TRACK, r.h / 2);
    int w = (int) (r.w * std::clamp(part, 0.0, 1.0));
    if (w > 0) fill({r.x, r.y, std::max(w, r.h), r.h}, col, r.h / 2);
}

// An on/off switch, 62 pixels wide and centred on y.
void drawSwitch(int x, int y, bool on) {
    fill({x, y - 17, 62, 34}, on ? GOOD : TRACK, 17);
    fill({on ? x + 33 : x + 5, y - 12, 24, 24}, TEXT, 12);
}

void spinner(int x, int y, SDL_Color col = ACCENT) {
    for (int i = 0; i < 8; i++) {
        double a = i * M_PI / 4;
        int age = (int) ((SDL_GetTicks() / 90 + 8 - i) % 8);
        SDL_Color c = age == 0 ? col : age < 3 ? DIM : RAISED;
        fill({x + (int) (cos(-a) * 30) - 7, y + (int) (sin(-a) * 30) - 7, 14, 14}, c, 7);
    }
}

// -- Covers --------------------------------------------------------------------

struct Cover {
    enum { Waiting, Loaded, Missing } state = Waiting;
    SDL_Surface *surface = nullptr;
    SDL_Texture *texture = nullptr;
    uint32_t used = 0;
};
std::map<std::string, Cover> covers; // guarded by coverLock, except textures, which only the main thread uses
std::list<std::string> coverQueue;
SDL_mutex *coverLock;
SDL_cond *coverSignal;
constexpr int COVER_THREADS = 2; // leave CPU headroom for the UI thread on Wii U
constexpr size_t COVER_QUEUE_MAX = 24;
SDL_Thread *coverThreads[COVER_THREADS]{};
std::atomic<bool> coverDone[COVER_THREADS]{}; // set by each thread as it leaves
SDL_cond *coverExited;
bool coversAbandoned = false; // a thread was still busy when the app quit
std::atomic<bool> coverStop{false};
std::atomic<bool> coverPaused{false};
std::atomic<bool> coverQueueBusy{false};
std::function<std::string(const std::string &)> coverSource;
std::function<void(const ui::Game &, const std::function<bool()> &, const std::function<void(const std::string &)> &)>
    screenshotSource;
std::function<int(const ui::Game &)> screenshotCountSource;

// Single reusable screenshot worker (256 KB stack, low priority) so opening/closing game pages never
// leaks detached std::threads or competes with the UI thread on CafeOS's cooperative scheduler.
SDL_mutex *shotLock = nullptr;
SDL_cond *shotSignal = nullptr;
SDL_cond *shotExited = nullptr;
SDL_Thread *shotThread = nullptr;
std::atomic<bool> shotStop{false};
std::atomic<bool> shotDone{true};
std::atomic<uint32_t> shotGen{0};
bool shotHasRequest = false;
uint32_t shotReqGen = 0;
ui::Game shotReqGame;
std::vector<std::pair<uint32_t, SDL_Surface *>> shotPending;

SDL_Surface *decodeCoverSurface(const std::string &data);

int loadScreenshots(void *) {
    background(22);
    SDL_LockMutex(shotLock);
    while (!shotStop) {
        if (!shotHasRequest) {
            SDL_CondWait(shotSignal, shotLock);
            continue;
        }
        const uint32_t gen = shotReqGen;
        ui::Game gameCopy = shotReqGame;
        shotHasRequest = false;
        SDL_UnlockMutex(shotLock);

        SDL_LockMutex(coverLock);
        auto src = screenshotSource;
        SDL_UnlockMutex(coverLock);

        if (src && !shotStop && alive && shotGen.load() == gen) {
            auto proceed = [&]() { return !shotStop && alive && shotGen.load() == gen; };
            auto onPhoto = [&](const std::string &blob) {
                if (!proceed()) return;
                SDL_Surface *sf = decodeCoverSurface(blob);
                if (!sf) return;
                SDL_LockMutex(shotLock);
                if (shotGen.load() == gen && !shotStop) shotPending.push_back({gen, sf});
                else SDL_FreeSurface(sf);
                SDL_UnlockMutex(shotLock);
            };
            try {
                src(gameCopy, proceed, onPhoto);
            } catch (...) {
            }
        }
        SDL_LockMutex(shotLock);
    }
    shotDone = true;
    SDL_CondBroadcast(shotExited);
    SDL_UnlockMutex(shotLock);
    return 0;
}

SDL_Surface *decodeCoverSurface(const std::string &data) {
    if (data.size() < 18) return nullptr;
    SDL_RWops *rw = SDL_RWFromConstMem(data.data(), (int) data.size());
    if (!rw) return nullptr;
    if (data.rfind("\x89PNG", 0) == 0 ||
        (data.size() >= 3 && (unsigned char) data[0] == 0xFF && (unsigned char) data[1] == 0xD8 &&
         (unsigned char) data[2] == 0xFF))
        return IMG_Load_RW(rw, 1);
    SDL_Surface *surface = IMG_LoadTGA_RW(rw);
    SDL_RWclose(rw);
    return surface;
}

int loadCovers(void *slot) {
    background(20); // never preempt the main UI thread on Wii U's cooperative scheduler
    const int index = (int) (intptr_t) slot;
    SDL_LockMutex(coverLock);
    while (!coverStop) {
        if (coverPaused || coverQueue.empty()) {
            SDL_CondWait(coverSignal, coverLock);
            continue;
        }
        std::string id = coverQueue.front();
        coverQueue.pop_front();
        coverQueueBusy = !coverQueue.empty();
        auto source = coverSource;
        SDL_UnlockMutex(coverLock);
        SDL_Surface *surface = nullptr;
        bool failed = false;
        try {
            std::string data = source ? source(id) : "";
            surface = decodeCoverSurface(data);
        } catch (...) {
            failed = true; // connection trouble: the cover is asked for again when it is next shown
        }
        SDL_LockMutex(coverLock);
        if (failed) {
            if (auto it = covers.find(id); it != covers.end() && !it->second.texture && !it->second.surface) covers.erase(it);
            if (!coverStop) SDL_CondWaitTimeout(coverSignal, coverLock, 2000);
        } else {
            auto &c = covers[id];
            if (c.surface) SDL_FreeSurface(c.surface);
            c.surface = surface;
            c.state = surface ? Cover::Loaded : Cover::Missing;
        }
    }
    coverDone[index] = true;
    SDL_CondBroadcast(coverExited);
    SDL_UnlockMutex(coverLock);
    return 0;
}

uint32_t lastUploadFrame = 0;
int uploadsThisFrame = 0;

void drawCover(const std::string &id, const std::string &title, SDL_Rect r, int size = SMALL) {
    if (lastUploadFrame != frame) {
        lastUploadFrame = frame;
        uploadsThisFrame = 0;
    }
    SDL_Texture *texture = nullptr;
    SDL_Surface *pending = nullptr;
    SDL_LockMutex(coverLock);
    auto it = covers.find(id);
    if (it == covers.end()) {
        it = covers.emplace(id, Cover{}).first;
        coverQueue.push_front(id); // what is on screen now matters most
        coverQueueBusy = true;
        // Drop old off-screen requests when scrolling fast so background threads stay responsive.
        while (coverQueue.size() > COVER_QUEUE_MAX) {
            std::string dropped = coverQueue.back();
            coverQueue.pop_back();
            if (auto dit = covers.find(dropped); dit != covers.end() && dit->second.state == Cover::Waiting)
                covers.erase(dit);
        }
        SDL_CondSignal(coverSignal);
    }
    Cover &c = it->second;
    c.used = frame;
    if (c.surface && uploadsThisFrame < 4) {
        // Upload outside coverLock and cap at 4 textures per frame for snappy pop-in with no hitches.
        pending = c.surface;
        c.surface = nullptr;
        uploadsThisFrame++;
    }
    texture = c.texture;
    SDL_UnlockMutex(coverLock);
    if (pending) {
        SDL_Texture *tex = SDL_CreateTextureFromSurface(renderer, pending);
        SDL_FreeSurface(pending);
        SDL_LockMutex(coverLock);
        if (auto uit = covers.find(id); uit != covers.end()) {
            if (uit->second.texture) SDL_DestroyTexture(uit->second.texture);
            uit->second.texture = tex;
            texture = tex;
        } else if (tex) {
            SDL_DestroyTexture(tex);
        }
        SDL_UnlockMutex(coverLock);
    }
    if (texture) {
        int tw = 0, th = 0;
        SDL_QueryTexture(texture, nullptr, nullptr, &tw, &th);
        if (tw > 0 && th > 0 && tw == th && r.h > r.w + 16) {
            // Square IDBE icon inside a portrait cover slot: draw on a clean card instead of stretching it.
            fill(r, RAISED, 10);
            fill({r.x, r.y + r.h - 12, r.w, 12}, ACCENT);
            const int side = std::min(r.w - 20, r.h - 40);
            SDL_Rect dst{r.x + (r.w - side) / 2, r.y + (r.h - 12 - side) / 2, side, side};
            SDL_RenderCopy(renderer, texture, nullptr, &dst);
        } else {
            SDL_RenderCopy(renderer, texture, nullptr, &r);
        }
        return;
    }
    fill(r, RAISED, 10);
    fill({r.x, r.y + r.h - 12, r.w, 12}, ACCENT);
    SDL_Rect clip = grow(r, -12), before;
    SDL_bool clipped = SDL_RenderIsClipEnabled(renderer);
    SDL_RenderGetClipRect(renderer, &before);
    if (clipped) SDL_IntersectRect(&clip, &before, &clip);
    if (clip.w > 0 && clip.h > 0) {
        SDL_RenderSetClipRect(renderer, &clip);
        text(title, r.x + r.w / 2, r.y + r.h / 2 - 28, size, TEXT, Center, r.w - 28, true);
        SDL_RenderSetClipRect(renderer, clipped ? &before : nullptr);
    }
}

void trimCaches() {
    for (auto it = labels.begin(); it != labels.end();) {
        if (frame - it->second.used > 240) {
            if (it->second.texture) SDL_DestroyTexture(it->second.texture);
            it = labels.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<SDL_Texture *> deadTextures;
    std::vector<SDL_Surface *> deadSurfaces;
    SDL_LockMutex(coverLock);
    if (covers.size() > 96) {
        for (auto it = covers.begin(); it != covers.end();) {
            if (it->second.state == Cover::Loaded && frame - it->second.used > 120) {
                if (it->second.texture) deadTextures.push_back(it->second.texture);
                if (it->second.surface) deadSurfaces.push_back(it->second.surface);
                it = covers.erase(it);
            } else {
                ++it;
            }
        }
    }
    SDL_UnlockMutex(coverLock);
    for (SDL_Texture *t : deadTextures) SDL_DestroyTexture(t);
    for (SDL_Surface *s : deadSurfaces) SDL_FreeSurface(s);
}

// -- Screen: one frame with items that can be focused, tapped and scrolled -------

// Progress of the background download, apart from the foreground job so neither overwrites the other.
struct {
    SDL_mutex *lock = nullptr;
    std::string name;
    ui::ProgressDetails details;
    uint64_t done = 0, total = 0;
    int step = -1;
    std::atomic<bool> cancel{false}, active{false};
} bgJob;
std::atomic<SDL_threadID> engineThread{0};
bool onEngineThread() {
    const SDL_threadID id = engineThread.load();
    return id && SDL_ThreadID() == id;
}
bool showBackgroundBar = true; // off on the Downloads screen, which shows the same in full

std::function<void()> frameHook;
void runFrameHook() {
    static bool inside = false; // the hook may open a dialog, which draws frames of its own
    if (inside || !frameHook || workIsActive) return;
    inside = true;
    frameHook();
    inside = false;
}

struct StepStyle {
    const char *label;
    const char *col1;
    const char *col2;
    const char *col3;
    SDL_Color accent;
};

const StepStyle &stepStyle(int step) {
    static const StepStyle STYLES[5] = {
        {"Download", "DOWNLOADED", "SPEED", "SOURCE", rgb(0x00B4F0)}, // cyan
        {"Extract", "EXTRACTED", "SPEED", "STEP", rgb(0xF5B942)},     // amber
        {"Prepare", "PROGRESS", "STATUS", "TARGET", rgb(0xA78BFA)},   // violet
        {"Convert", "CONVERTED", "SPEED", "OUTPUT", rgb(0x2DD4BF)},   // teal
        {"Install", "PROGRESS", "TARGET", "STATUS", rgb(0x74DE92)},   // green
    };
    return STYLES[std::clamp(step, 0, 4)];
}

// Progress of the background download along the bottom left: name, step and time left over a bar with its percentage.
void drawBackgroundStatus(int x, int width) {
    SDL_LockMutex(bgJob.lock);
    const std::string name = bgJob.name;
    std::string eta = bgJob.details.eta;
    const uint64_t done = bgJob.done, total = bgJob.total;
    const int step = bgJob.step;
    SDL_UnlockMutex(bgJob.lock);

    const bool isWiiU = step >= 10;
    const int at = isWiiU ? step - 10 : step;
    const SDL_Color accent = stepStyle(isWiiU ? (at > 0 ? 4 : 0) : std::max(at, 0)).accent;
    if (eta == "—" || eta == "Measuring..." || eta == "0s") eta.clear();
    std::string info = bgJob.cancel ? "Cancelling" : at < 0 ? "Getting ready"
                                                   : "Step " + std::to_string(at + 1) + "/" + (isWiiU ? "2" : "5");
    if (at >= 0 && !bgJob.cancel && !eta.empty()) info += "  ·  " + eta + " left";

    const int w = std::min(480, width), infoW = textWidth(info, SMALL), top = H - FOOTER;
    middle(name, x, top + 18, SMALL, TEXT, Left, std::max(60, w - infoW - 20));
    middle(info, x + w, top + 18, SMALL, DIM, Right);

    const SDL_Rect r{x, top + 35, w, 23};
    fill(r, TRACK, r.h / 2);
    if (bgJob.cancel) return;
    if (!total) { // a sliding piece says "busy" while the length is unknown
        const int piece = w / 5;
        fill({x + (int) (SDL_GetTicks() / 3 % (Uint32) (w - piece)), r.y, piece, r.h}, accent, r.h / 2);
        return;
    }
    const int filled = std::max(r.h, (int) (w * std::min(1.0, (double) done / (double) total)));
    fill({x, r.y, filled, r.h}, accent, r.h / 2);
    // The percentage is dark where the bar is filled and light where it is not, so it can always be read.
    const std::string percent = std::to_string(std::min(done, total) * 100 / total) + "%";
    const SDL_Rect left{x, r.y, filled, r.h}, right{x + filled, r.y, w - filled, r.h};
    if (right.w > 0) {
        SDL_RenderSetClipRect(renderer, &right);
        middle(percent, x + w / 2, r.y + r.h / 2 - 1, SMALL, TEXT, Center);
    }
    SDL_RenderSetClipRect(renderer, &left);
    middle(percent, x + w / 2, r.y + r.h / 2 - 1, SMALL, DARK, Center);
    SDL_RenderSetClipRect(renderer, nullptr);
}

struct Hint {
    uint32_t key;
    const char *glyph;
    std::string text;
};

class Screen {
public:
    int focus = 0;
    double scroll = 0;

    // Starts a frame. Returns false when the app is closing.
    bool begin() {
        runFrameHook();
        readInput();
        if (!alive) return false;
        keys = in.pressed | hinted;
        hinted = 0;
        tapped = in.tap;
        move();
        items.clear();
        SDL_RenderSetClipRect(renderer, nullptr);
        SDL_SetRenderDrawColor(renderer, BACK.r, BACK.g, BACK.b, 255);
        SDL_RenderClear(renderer);
        return true;
    }

    void end() {
        SDL_RenderSetClipRect(renderer, nullptr);
        SDL_RenderPresent(renderer);
        if (++frame % 120 == 0) trimCaches();
#ifndef __WIIU__
        SDL_Delay(4);
#endif
    }

    bool pressed(uint32_t k) const { return keys & k; }

    // Registers something selectable. Returns true when it was activated this frame.
    bool item(int id, SDL_Rect r, bool scrolls = false) {
        items.push_back({id, r, scrolls});
        if (scrolls) {
            SDL_Rect seen;
            if (!SDL_IntersectRect(&r, &area, &seen)) return false;
            r = seen;
        }
        SDL_Point p{in.x, in.y};
        if (tapped && SDL_PointInRect(&p, &r)) {
            focus = id;
            tapped = false;
            return true;
        }
        return focus == id && pressed(A);
    }

    // For things that can be touched but never take the focus.
    bool tap(SDL_Rect r) {
        SDL_Point p{in.x, in.y};
        if (!tapped || !SDL_PointInRect(&p, &r)) return false;
        tapped = false;
        return true;
    }

    // Everything drawn until endScroll moves with the scroll position.
    int beginScroll(SDL_Rect visible, int contentHeight) {
        area = visible;
        limit = std::max(0, contentHeight - visible.h);
        SDL_Point start{in.startX, in.startY};
        if (in.dy && SDL_PointInRect(&start, &area)) {
            scroll -= in.dy;
            in.fling = in.fling * 0.5f - in.dy * 0.5f;
            target = -1;
        } else if (!in.touching && std::abs(in.fling) > 0.5f) {
            scroll += in.fling;
            in.fling *= 0.94f;
            target = -1;
        }
        if (target >= 0) {
            scroll += (target - scroll) * 0.28;
            if (std::abs(target - scroll) < 1) scroll = target, target = -1;
        }
        scroll = std::clamp(scroll, 0.0, (double) limit);
        SDL_RenderSetClipRect(renderer, &area);
        return visible.y - (int) scroll;
    }

    void endScroll() {
        SDL_RenderSetClipRect(renderer, nullptr);
        if (!limit) return;
        int h = std::max(50, area.h * area.h / (area.h + limit));
        fill({W - 14, area.y + (int) ((area.h - h) * scroll / limit), 6, h}, RAISED, 3);
    }

    // Bring the focused item into view, with some of its neighbour showing.
    void reveal(bool now = false) {
        for (auto &i : items) {
            if (i.id != focus || !i.scrolls) continue;
            int top = i.rect.y - area.y + (int) scroll, bottom = top + i.rect.h;
            double to = target >= 0 ? target : scroll;
            if (top - 24 < to) to = top - 24;
            else if (bottom + 24 > to + area.h) to = bottom + 24 - area.h;
            else return;
            target = std::clamp(to, 0.0, (double) limit);
            if (now) scroll = target, target = -1;
        }
    }

    void title(const std::string &s) {
#ifndef __WIIU__
        preview::screen = s;
#endif
        fill({0, 0, W, HEADER}, BAR);
        fill({0, HEADER - 3, W, 3}, ACCENT);
        middle(s, 48, HEADER / 2, TITLE, TEXT, Left, W - 96);
    }

    // Button hints along the bottom. They can be tapped too.
    void hints(const std::vector<Hint> &list) {
        fill({0, H - FOOTER, W, FOOTER}, BAR);
        int x = W - 32;
        for (auto h = list.rbegin(); h != list.rend(); ++h) {
            int w = textWidth(h->text, SMALL), g = std::max(34, textWidth(h->glyph, SMALL) + 16);
            SDL_Rect r{x - w - g - 24, H - FOOTER + 6, w + g + 24, FOOTER - 12};
            if (tap(r)) hinted = h->key; // acts like the button in the next frame
            fill({r.x + 8, r.y + 7, g, 38}, RAISED, 19);
            middle(h->glyph, r.x + 8 + g / 2, r.y + 26, SMALL, TEXT, Center);
            middle(h->text, r.x + g + 16, r.y + 26, SMALL, DIM);
            x = r.x - 2;
        }
        const int artTotal = artworkTotalCount.load();
        const int artDone = artworkDoneCount.load();
        const int availW = x - 36; // never overlap the right-side button hints
        if (bgJob.active && showBackgroundBar && availW >= 80) {
            drawBackgroundStatus(24, availW);
        } else if (artTotal > 0 && artDone < artTotal && availW >= 80) {
            std::string status = "Downloading artwork " + std::to_string(artDone) + "/" + std::to_string(artTotal);
            if (textWidth(status, SMALL) > availW) status = "Artwork " + std::to_string(artDone) + "/" + std::to_string(artTotal);
            if (textWidth(status, SMALL) > availW) status = std::to_string(artDone) + "/" + std::to_string(artTotal);
            middle(status, 24, H - FOOTER + 22, SMALL, DIM, Left, availW);
            const int bw = std::min(260, availW);
            const int fillW = std::clamp((int) ((int64_t) bw * artDone / artTotal), 4, bw);
            fill({24, H - 16, bw, 6}, TRACK, 3);
            fill({24, H - 16, fillW, 6}, ACCENT, 3);
        }
    }

    bool button(int id, SDL_Rect r, const std::string &s, bool strong = false, int size = NORMAL) {
        bool hit = item(id, r);
        if (focus == id) fill(grow(r, 5), TEXT, 19);
        fill(r, strong ? ACCENT : RAISED, 14);
        middle(s, r.x + r.w / 2, r.y + r.h / 2, size, strong ? DARK : TEXT, Center, r.w - 16);
        return hit;
    }

private:
    struct Item {
        int id;
        SDL_Rect rect;
        bool scrolls;
    };
    std::vector<Item> items;
    uint32_t keys = 0, hinted = 0;
    bool tapped = false;
    SDL_Rect area{0, 0, W, H};
    int limit = 0;
    double target = -1;

    // Move the focus to the nearest item in the pressed direction.
    void move() {
        uint32_t d = keys & DIRECTIONS;
        if (!d || items.empty()) return;
        in.fling = 0;
        const Item *from = nullptr;
        for (auto &i : items)
            if (i.id == focus) from = &i;
        if (!from) {
            focus = items.front().id;
            return;
        }
        const bool sideways = d & (LEFT | RIGHT), back = d & (LEFT | UP);
        auto center = [](const SDL_Rect &r, bool across) { return across ? r.x * 2 + r.w : r.y * 2 + r.h; };
        const Item *best = nullptr;
        long bestScore = 0;
        for (auto &i : items) {
            int along = center(i.rect, sideways) - center(from->rect, sideways);
            if (back) along = -along;
            int off = std::abs(center(i.rect, !sideways) - center(from->rect, !sideways));
            int reach = sideways ? (i.rect.h + from->rect.h) : 1 << 20; // left and right stay in the same row
            if (along <= 8 || off >= reach) continue;
            long score = (long) along + off * 2L;
            if (!best || score < bestScore) best = &i, bestScore = score;
        }
        if (best) {
            focus = best->id;
            reveal();
        }
    }
};

const char *TABS[] = {"Wii", "Wii U", "Installed", "Downloads", "Settings"};
constexpr int TAB_COUNT = 5;
std::atomic<size_t> queueBadgeCount{0};
int tabsEnd = 0; // where the tabs stop, so a page can write next to them

// Returns the tab the user switched to, or NoTab.
int tabBar(Screen &s, int current) {
    fill({0, 0, W, HEADER}, BAR);
    fill({0, HEADER - 3, W, 3}, PANEL);
    int x = 40, chosen = ui::NoTab;
#ifndef __WIIU__
    preview::screen = TABS[current];
#endif
    for (int i = 0; i < TAB_COUNT; i++) {
        const std::string label =
            (i == ui::QueueTab && queueBadgeCount > 0) ? ("Downloads (" + std::to_string(queueBadgeCount.load()) + ")") : TABS[i];
        int w = textWidth(label, LARGE) + 48;
        if (s.tap({x, 0, w, HEADER})) chosen = i;
        middle(label, x + w / 2, HEADER / 2, LARGE, i == current ? TEXT : DIM, Center);
        if (i == current) fill({x + 16, HEADER - 7, w - 32, 7}, ACCENT, 3);
        x += w;
    }
    tabsEnd = x;
    if (s.pressed(L)) chosen = (current + TAB_COUNT - 1) % TAB_COUNT;
    if (s.pressed(R)) chosen = (current + 1) % TAB_COUNT;
    return chosen == current ? (int) ui::NoTab : chosen;
}

std::string sizeText(uint64_t n) {
    char s[24];
    snprintf(s, sizeof s, n >= 1000000000 ? "%.1f GB" : "%.0f MB", n >= 1000000000 ? n / 1e9 : n / 1e6);
    return s;
}

std::string lower(std::string s) {
    for (char &c : s)
        if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

std::vector<std::string> split(const std::string &s) {
    std::vector<std::string> out;
    for (size_t at = 0; at < s.size();) {
        size_t end = std::min(s.find(',', at), s.size());
        size_t from = s.find_first_not_of(' ', at);
        if (from < end) out.push_back(s.substr(from, end - from));
        at = end + 1;
    }
    return out;
}

// Map the noisy, region-inconsistent GameTDB genres (106+ on Wii, 26 on Wii U) into one clean set
// shared across both consoles (e.g. "Survival Horror" and "Horror" both become "Horror").
std::string canonicalGenre(const std::string &raw) {
    const std::string k = lower(raw);
    if (k.empty()) return "";
    if (k == "sci-fi" || k == "fantasy" || k == "historic" || k == "modern day" || k == "traditional") return "";
    if (k.find("horror") != std::string::npos) return "Horror";
    if (k.find("platform") != std::string::npos) return "Platformer";
    if (k.find("shoot") != std::string::npos || k == "run and gun") return "Shooter";
    if (k.find("fighting") != std::string::npos || k == "martial arts" || k == "wrestling" || k == "boxing")
        return "Fighting";
    if (k.find("rpg") != std::string::npos || k.find("role-play") != std::string::npos || k == "mmorpg" ||
        k == "roguelike")
        return "Role-Playing";
    if (k.find("racing") != std::string::npos) return "Racing";
    if (k == "music" || k == "rhythm" || k == "karaoke" || k == "dance") return "Music & Rhythm";
    if (k == "health" || k == "fitness" || k == "exercise" || k == "coaching") return "Fitness & Health";
    if (k == "party" || k == "board game" || k == "cards" || k == "chess" || k == "poker" || k == "trivia" ||
        k == "pinball" || k.find("tanque") != std::string::npos)
        return "Party & Board";
    if (k == "sports" || k == "football" || k == "soccer" || k == "golf" || k == "baseball" || k == "basketball" ||
        k == "hockey" || k == "tennis" || k == "table tennis" || k == "volleyball" || k == "cricket" ||
        k == "rugby" || k == "skateboarding" || k == "snowboarding" || k == "surfing" || k == "ski" ||
        k == "fishing" || k == "hunting" || k == "bowling" || k == "billiards" || k == "darts")
        return "Sports";
    if (k == "puzzle" || k == "hidden object") return "Puzzle";
    if (k.find("strategy") != std::string::npos || k == "wargame" || k == "tower defense") return "Strategy";
    if (k.find("simulation") != std::string::npos || k == "cooking" || k == "virtual pet") return "Simulation";
    if (k == "adventure" || k == "point-and-click" || k == "interactive fiction") return "Adventure";
    if (k == "action" || k == "beat 'em up" || k == "stealth action" || k == "interactive movie") return "Action";
    if (k == "arcade" || k == "compilation") return "Arcade";
    if (k == "educational" || k == "drawing") return "Educational";
    if (k == "software" || k == "multimedia" || k == "emulator" || k == "apps & media") return "Apps & Media";
    if (k == "demo" || k == "sampler") return "Demo";
    return raw;
}

std::vector<std::string> normalizeGenres(const std::string &raw) {
    std::vector<std::string> out;
    for (const auto &part : split(raw)) {
        const std::string g = canonicalGenre(part);
        if (!g.empty() && std::find(out.begin(), out.end(), g) == out.end()) out.push_back(g);
    }
    return out;
}

// -- Work thread ---------------------------------------------------------------

struct {
    SDL_mutex *lock;
    std::string text;
    ui::ProgressDetails details;
    uint64_t done = 0, total = 0;
    int step = -1;
    std::atomic<bool> cancel{false}, finished{false};
    std::exception_ptr error;
    const std::function<void()> *action = nullptr;
    bool *shutdownFlag = nullptr;
    std::function<void()> onShutdownChange;
} job;

int runJob(void *) {
    background(20); // let the UI thread draw smoothly while background work runs
    try {
        (*job.action)();
    } catch (...) {
        job.error = std::current_exception();
    }
    job.finished = true;
    return 0;
}
} // namespace

namespace ui {
void init() {
#ifdef __WIIU__
    VPADSetLcdMode(VPAD_CHAN_0, VPAD_LCD_ON);
#endif
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK) || TTF_Init()) throw std::runtime_error(SDL_GetError());
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
    window = SDL_CreateWindow("WiiBeam", 0, 0, W, H, 0);
    renderer = window ? SDL_CreateRenderer(window, -1, 0) : nullptr;
    if (!renderer) throw std::runtime_error(SDL_GetError());
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    for (int i = 0; i < SDL_NumJoysticks(); i++) SDL_JoystickOpen(i);

    for (int size : {SMALL, NORMAL, LARGE, TITLE}) {
#ifdef __WIIU__
        // The console's own font also covers accented and Japanese titles.
        void *data = nullptr;
        uint32_t bytes = 0;
        OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &data, &bytes);
        fonts[size] = TTF_OpenFontRW(SDL_RWFromConstMem(data, (int) bytes), 1, size);
#else
        fonts[size] = TTF_OpenFont(preview::font(), size);
#endif
        if (!fonts[size]) throw std::runtime_error(TTF_GetError());
    }

    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, 64, 64, 32, SDL_PIXELFORMAT_RGBA32);
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            double d = std::hypot(x - 31.5, y - 31.5);
            Uint8 *p = (Uint8 *) s->pixels + y * s->pitch + x * 4;
            p[0] = p[1] = p[2] = 255;
            p[3] = (Uint8) (std::clamp(32.0 - d, 0.0, 1.0) * 255);
        }
    disc = SDL_CreateTextureFromSurface(renderer, s);
    SDL_FreeSurface(s);
    SDL_SetTextureBlendMode(disc, SDL_BLENDMODE_BLEND);

    job.lock = SDL_CreateMutex();
    bgJob.lock = SDL_CreateMutex();
    coverLock = SDL_CreateMutex();
    coverSignal = SDL_CreateCond();
    coverExited = SDL_CreateCond();
    coverStop = false;
    for (int i = 0; i < COVER_THREADS; i++) {
        coverDone[i] = false;
        coverThreads[i] = SDL_CreateThreadWithStackSize(loadCovers, "covers", 256 * 1024, (void *) (intptr_t) i);
    }
    shotLock = SDL_CreateMutex();
    shotSignal = SDL_CreateCond();
    shotExited = SDL_CreateCond();
    shotStop = false;
    shotDone = false;
    shotThread = SDL_CreateThreadWithStackSize(loadScreenshots, "screens", 256 * 1024, nullptr);
}

// Asks the cover threads to stop and waits at most `limitMs` for them. A thread still busy after that (for example
// stuck in a network call) is detached so quitting never waits on it. Returns true if every thread has ended.
bool stopCovers(Uint32 limitMs) {
    bool any = false;
    for (auto *t : coverThreads)
        if (t) any = true;
    if (!any) return !coversAbandoned;
    SDL_LockMutex(coverLock);
    coverStop = true;
    SDL_CondBroadcast(coverSignal);
    const Uint32 until = SDL_GetTicks() + limitMs;
    for (;;) {
        bool allDone = true;
        for (int i = 0; i < COVER_THREADS; i++)
            if (coverThreads[i] && !coverDone[i]) allDone = false;
        const Uint32 now = SDL_GetTicks();
        if (allDone || now >= until) break;
        SDL_CondWaitTimeout(coverExited, coverLock, until - now);
    }
    SDL_UnlockMutex(coverLock);
    for (int i = 0; i < COVER_THREADS; i++) {
        if (!coverThreads[i]) continue;
        if (coverDone[i]) {
            SDL_WaitThread(coverThreads[i], nullptr);
        } else {
            SDL_DetachThread(coverThreads[i]);
            coversAbandoned = true;
        }
        coverThreads[i] = nullptr;
    }
    return !coversAbandoned;
}

bool shutdown() {
    bool clean = stopCovers(1000);
    if (shotThread) {
        SDL_LockMutex(shotLock);
        shotStop = true;
        shotGen.fetch_add(1);
        SDL_CondBroadcast(shotSignal);
        const Uint32 until = SDL_GetTicks() + 500;
        while (!shotDone) {
            const Uint32 now = SDL_GetTicks();
            if (now >= until) break;
            SDL_CondWaitTimeout(shotExited, shotLock, until - now);
        }
        for (auto &p : shotPending) SDL_FreeSurface(p.second);
        shotPending.clear();
        SDL_UnlockMutex(shotLock);
        if (shotDone) {
            SDL_WaitThread(shotThread, nullptr);
        } else {
            SDL_DetachThread(shotThread);
            clean = false;
        }
        shotThread = nullptr;
    }
    for (auto &l : labels)
        if (l.second.texture) SDL_DestroyTexture(l.second.texture);
    SDL_LockMutex(coverLock); // a detached cover thread may still write here
    for (auto &c : covers) {
        if (c.second.texture) SDL_DestroyTexture(c.second.texture);
        if (c.second.surface && clean) SDL_FreeSurface(c.second.surface);
    }
    labels.clear();
    covers.clear();
    SDL_UnlockMutex(coverLock);
    for (auto &f : fonts)
        if (f.second) TTF_CloseFont(f.second);
    if (disc) SDL_DestroyTexture(disc);
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    IMG_Quit();
    TTF_Quit();
    SDL_Quit();
    return clean;
}

bool running() { return alive; }

SDL_Surface *textImage(const std::string &s, int width) {
    return TTF_RenderUTF8_Blended_Wrapped(fonts[TITLE], s.c_str(), TEXT, (Uint32) width);
}

void allowHome(bool on) {
#ifdef __WIIU__
    OSEnableHomeButtonMenu(on);
#else
    (void) on;
#endif
}

void setCoverSource(std::function<std::string(const std::string &)> source) {
    SDL_LockMutex(coverLock);
    coverSource = std::move(source);
    for (auto it = covers.begin(); it != covers.end();) it = it->second.state == Cover::Missing ? covers.erase(it) : std::next(it);
    SDL_UnlockMutex(coverLock);
}

void setScreenshotSource(
    std::function<void(const ui::Game &, const std::function<bool()> &, const std::function<void(const std::string &)> &)>
        source) {
    SDL_LockMutex(coverLock);
    screenshotSource = std::move(source);
    SDL_UnlockMutex(coverLock);
}

void setScreenshotCountSource(std::function<int(const ui::Game &)> source) {
    SDL_LockMutex(coverLock);
    screenshotCountSource = std::move(source);
    SDL_UnlockMutex(coverLock);
}

void preloadCover(const std::string &id, const std::string &data) {
    if (id.empty() || !coverLock) return;
    SDL_LockMutex(coverLock);
    auto it = covers.find(id);
    if (it != covers.end() && it->second.state == Cover::Loaded) {
        SDL_UnlockMutex(coverLock);
        return;
    }
    SDL_UnlockMutex(coverLock);
    SDL_Surface *surface = decodeCoverSurface(data);
    if (!surface) return;
    SDL_LockMutex(coverLock);
    auto &c = covers[id];
    if (c.state == Cover::Loaded || c.texture) {
        SDL_FreeSurface(surface);
    } else {
        c.surface = surface;
        c.state = Cover::Loaded;
        c.used = frame;
    }
    SDL_UnlockMutex(coverLock);
}

static bool dialog(const std::string &title, const std::string &body, const std::string &yes, const std::string &no) {
    Screen s;
    while (s.begin()) {
        s.title(title);
        SDL_Rect panel{140, 130, 1000, 390};
        fill(panel, PANEL, 20);
        const int size = label(body, LARGE, TEXT, panel.w - 88, true).h <= panel.h - 64 ? LARGE : NORMAL;
        text(body, panel.x + 44, panel.y + 32, size, TEXT, Left, panel.w - 88, true);
        bool ok, cancel = false;
        if (no.empty()) {
            ok = s.button(0, {W / 2 - 170, 550, 340, 76}, yes, true, LARGE);
            s.hints({{A, "A", yes}});
        } else {
            cancel = s.button(1, {W / 2 - 370, 550, 340, 76}, no, false, LARGE);
            ok = s.button(0, {W / 2 + 30, 550, 340, 76}, yes, true, LARGE);
            s.hints({{A, "A", "Select"}, {B, "B", no}});
        }
        cancel = cancel || s.pressed(B);
        s.end();
        if (cancel) return no.empty();
        if (ok) return true;
    }
    return false;
}

void message(const std::string &title, const std::string &text, const std::string &button) { dialog(title, text, button, ""); }

bool confirm(const std::string &title, const std::string &text, const std::string &yes, const std::string &no) {
    return dialog(title, text, yes, no);
}

bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max, const std::string &done,
              bool password, bool fullCharset) {
    static const std::vector<std::string> lowerRows{"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm'&."};
    static const std::vector<std::string> upperRows{"1234567890", "QWERTYUIOP", "ASDFGHJKL_", "ZXCVBNM@.-"};
    static const std::vector<std::string> symbolRows{"1234567890", "@._-+=/:;,", "!?#$%&*()~", "'\"<>[]{}^`"};
    const std::vector<std::string> *layers[] = {&lowerRows, &upperRows, &symbolRows};
    int layer = 0;
    const int columns = 10, kw = 104, kh = 66, gap = 10;
    const int left = (W - columns * (kw + gap) + gap) / 2, top = 258;
    std::string typed = value;
    Screen s;
    s.focus = columns; // first key of the second row
    while (s.begin()) {
#ifndef __WIIU__
        if (!password) typed += preview::typed();
#endif
        const std::vector<std::string> &rows = *layers[layer];
        s.title(title);
        text(hint, 48, HEADER + 14, SMALL, DIM, Left, W - 96, true);
        SDL_Rect field{left, 178, columns * (kw + gap) - gap, 64};
        fill(grow(field, 3), ACCENT, 15);
        fill(field, PANEL, 12);
        std::string shown = password ? std::string(typed.size(), '*') : typed;
        while (textWidth(shown, LARGE) > field.w - 60) shown.erase(0, 1);
        SDL_Rect end = middle(shown, field.x + 22, field.y + field.h / 2, LARGE);
        if (SDL_GetTicks() / 500 % 2 == 0) fill({end.x + end.w + 4, field.y + 13, 3, field.h - 26}, TEXT);

        for (int r = 0; r < (int) rows.size(); r++)
            for (int c = 0; c < (int) rows[r].size(); c++) {
                SDL_Rect key{left + c * (kw + gap), top + r * (kh + gap), kw, kh};
                if (s.button(r * columns + c, key, std::string(1, rows[r][c]), false, LARGE) && typed.size() < max)
                    typed += rows[r][c];
            }
        const int y = top + 4 * (kh + gap);
        bool del = false, confirm = false, cycle = false;
        if (fullCharset) {
            const int w = (field.w - 3 * gap) / 4;
            static const char *MODE[] = {"abc", "ABC", "#+="};
            cycle = s.button(99, {left, y, w, kh}, MODE[layer]) || s.pressed(Y);
            del = s.button(100, {left + w + gap, y, w, kh}, "Delete") || s.pressed(X);
            if (s.button(101, {left + 2 * (w + gap), y, w, kh}, "Space") && typed.size() < max) typed += ' ';
            confirm = s.button(102, {left + field.w - w, y, w, kh}, done, true) || s.pressed(PLUS);
            s.hints({{A, "A", "Type"}, {Y, "Y", "Shift"}, {X, "X", "Delete"}, {PLUS, "+", done}, {B, "B", "Cancel"}});
        } else {
            const int w = (field.w - 2 * gap) / 3;
            del = s.button(100, {left, y, w, kh}, "Delete") || s.pressed(X);
            if (s.button(101, {left + w + gap, y, w, kh}, "Space") && typed.size() < max) typed += ' ';
            confirm = s.button(102, {left + field.w - w, y, w, kh}, done, true) || s.pressed(PLUS);
            s.hints({{A, "A", "Type"}, {X, "X", "Delete"}, {PLUS, "+", done}, {B, "B", "Cancel"}});
        }
        bool cancel = s.pressed(B);
        s.end();
        if (cancel) return false;
        if (cycle) layer = (layer + 1) % 3;
        if (del && !typed.empty()) typed.pop_back();
        if (confirm) {
            value = typed;
            return true;
        }
    }
    return false;
}

Result list(const std::string &title, const std::vector<Choice> &items, int start, Tab tab, const std::string &empty) {
    Screen s;
    s.focus = std::clamp(start, 0, std::max(0, (int) items.size() - 1));
    const bool moving = std::any_of(items.begin(), items.end(), [](const Choice &c) { return c.percent >= 0; });
    Uint32 quiet = SDL_GetTicks();
    const int row = 96, gap = 14;
    for (bool first = true; s.begin(); first = false) {
        Result out;
        if (tab == NoTab) s.title(title);
        else out.tab = tabBar(s, tab);
        SDL_Rect area{0, HEADER, W, H - HEADER - FOOTER};
        int y = s.beginScroll(area, (int) items.size() * (row + gap) + 48) + 28;
        for (int i = 0; i < (int) items.size(); i++, y += row + gap) {
            const Choice &c = items[i];
            SDL_Rect r{60, y, W - 120, row};
            if (c.indent) {
                if (y <= H && y + row >= 0) {
                    const int lineX = 60 + 20;
                    const SDL_Color lineCol = {90, 102, 120, 255};
                    fill({lineX, y - gap, 2, row / 2 + gap}, lineCol, 1);
                    fill({lineX, y + row / 2 - 1, 16, 2}, lineCol, 1);
                }
                r.x += 44;
                r.w -= 44;
            }
            if (s.item(i, r, true)) out.index = i;
            if (y > H || y + row < 0) continue;
            bool on = s.focus == i;
            if (on) fill(grow(r, 5), ACCENT, 21);
            fill(r, on ? RAISED : PANEL, 16);
            SDL_Color tone = c.tone == Choice::Good ? GOOD : c.tone == Choice::Bad ? BAD : DIM;
            const bool two = !c.detail.empty();
            const int textRightPad = c.toggle >= 0 ? 116 : 64;
            middle(c.title, r.x + 32, r.y + (two ? 32 : row / 2), LARGE, TEXT, Left, r.w - textRightPad);
            if (c.toggle >= 0) {
                drawSwitch(r.x + r.w - 92, r.y + row / 2, c.toggle == 1);
            }
            if (c.percent >= 0) {
                bar({r.x + r.w - 372, r.y + 62, 340, 14}, c.percent / 100.0);
                middle(c.detail, r.x + 32, r.y + 70, SMALL, tone, Left, r.w - 440);
            } else if (two) {
                middle(c.detail, r.x + 32, r.y + 70, SMALL, tone, Left, r.w - 64);
            }
        }
        s.endScroll();
        if (first) s.reveal(true);
        if (items.empty()) text(empty, W / 2, 300, LARGE, DIM, Center, 900, true);
        std::vector<Hint> hints;
        if (tab != NoTab) hints.push_back({R, "L R", "Tabs"});
        if (tab == InstalledTab) hints.push_back({Y, "Y", "Refresh"});
        if (!items.empty()) hints.push_back({A, "A", "Select"});
        if (tab == NoTab) hints.push_back({B, "B", "Back"});
        s.hints(hints);
        if (in.held || in.touching || std::abs(in.fling) > 0.5f) quiet = SDL_GetTicks();
        out.refresh = (tab == InstalledTab) && (s.pressed(Y) || (moving && SDL_GetTicks() - quiet > 4000));
        out.focus = s.focus;
        bool back = tab == NoTab && s.pressed(B);
        s.end();
        if (out.index >= 0 || out.tab != NoTab || out.refresh || back) return out;
    }
    return {};
}

static std::string canonicalRegion(const std::string &raw) {
    const std::string k = lower(raw);
    if (k.empty()) return "";
    if (k == "usa" || k == "us" || k == "na" || k == "north america" || k == "ntsc") return "USA";
    if (k == "eur" || k == "eu" || k == "europe" || k == "pal") return "Europe";
    if (k == "jpn" || k == "jp" || k == "japan") return "Japan";
    if (k == "kor" || k == "kr" || k == "korea") return "Korea";
    if (k == "aus" || k == "au" || k == "australia") return "Australia";
    if (k == "wld" || k == "world") return "World";
    if (k == "twn" || k == "taiwan") return "Taiwan";
    if (k == "hkg" || k == "hong kong") return "Hong Kong";
    if (k == "chn" || k == "china") return "China";
    if (k == "bra" || k == "brazil") return "Brazil";
    if (k == "rus" || k == "russia") return "Russia";
    if (k == "deu" || k == "ger" || k == "germany") return "Germany";
    if (k == "fra" || k == "france") return "France";
    if (k == "esp" || k == "spa" || k == "spain") return "Spain";
    if (k == "ita" || k == "italy") return "Italy";
    if (k == "nld" || k == "hol" || k == "netherlands") return "Netherlands";
    if (k == "gbr" || k == "uk" || k == "united kingdom") return "UK";
    if (k == "swe" || k == "scandinavia") return "Scandinavia";
    return raw;
}

static std::string regionName(const std::string &id) {
    if (id.size() < 4) return "";
    switch (id[3]) {
    case 'E': return "USA";
    case 'N': return "USA";
    case 'P': return "Europe";
    case 'X': case 'Y': case 'Z': case 'D': case 'F': case 'S': case 'I': case 'H': return "Europe";
    case 'U': return "Australia";
    case 'J': return "Japan";
    case 'K': case 'Q': case 'T': return "Korea";
    default: return "";
    }
}

static std::string gameRegion(const Game &g) {
    return g.region.empty() ? regionName(g.id) : canonicalRegion(g.region);
}
static const std::string &coverKey(const Game &g) { return g.cover.empty() ? g.id : g.cover; }

Result library(const std::vector<Game> &games, LibraryState &state, Tab tab, const std::string &emptyText) {
    const int columns = 6, coverW = 160, coverH = 224, cellW = 196, cellH = 290, left = (W - columns * cellW) / 2;
    while (alive) {
        std::vector<int> shown;
        std::string wanted = lower(state.search);
        const bool installedView = (tab == InstalledTab);
        if (!installedView && !state.genre.empty()) {
            const std::string norm = canonicalGenre(state.genre);
            if (!norm.empty()) state.genre = norm;
        }
        if (!state.region.empty()) {
            const std::string norm = canonicalRegion(state.region);
            if (!norm.empty()) state.region = norm;
        }
        // Hidden by a category filter set in Settings (not by the user's current search/region/genre pick). The same
        // test gates the grid and the filter option lists, so a hidden category never offers its genre or region.
        auto hiddenByCategory = [&](const Game &g) {
            return (state.hideInstalled && g.installed) || (state.hideDemos && g.demo) || (state.hideApps && g.app) ||
                   (state.hideVC && g.vc);
        };
        for (int i = 0; i < (int) games.size(); i++) {
            const std::string favKey = games[i].id.empty() ? games[i].key : games[i].id;
            if (state.favoritesOnly && state.favorites.find(favKey) == state.favorites.end()) continue;
            if (hiddenByCategory(games[i])) continue;
            auto genres = installedView ? split(games[i].genre) : normalizeGenres(games[i].genre);
            if (!state.genre.empty() && std::find(genres.begin(), genres.end(), state.genre) == genres.end()) continue;
            if (!state.region.empty() && gameRegion(games[i]) != state.region) continue;
            if (lower(games[i].title + " " + games[i].id).find(wanted) == std::string::npos) continue;
            shown.push_back(i);
        }
        Screen s;
        for (int n = 0; n < (int) shown.size(); n++)
            if (games[shown[n]].key == state.focusKey) s.focus = n;
        bool search = false, genre = false, region = false, clear = false;
        for (bool first = true; !search && !genre && !region && !clear; first = false) {
            if (!s.begin()) return {};
            Result out;
            SDL_Rect area{0, HEADER, W, H - HEADER - FOOTER};
            int rows = ((int) shown.size() + columns - 1) / columns;
            int top = s.beginScroll(area, rows * cellH + 40) + 28;
            for (int pass = 0; pass < 2; pass++) // the focused game is drawn last, on top
                for (int n = 0; n < (int) shown.size(); n++) {
                    const bool on = s.focus == n;
                    const Game &g = games[shown[n]];
                    SDL_Rect cover{left + n % columns * cellW + (cellW - coverW) / 2, top + n / columns * cellH, coverW, coverH};
                    if (!pass && s.item(n, {cover.x, cover.y, coverW, cellH - 20}, true)) out.index = shown[n];
                    if (on != (bool) pass || cover.y > H || cover.y + cellH < 0) continue;
                    if (on) {
                        cover = grow(cover, 7);
                        fill(grow(cover, 6), ACCENT, 12);
                    }
                    drawCover(coverKey(g), g.title, cover);
                    const std::string favKey = g.id.empty() ? g.key : g.id;
                    if (state.favorites.find(favKey) != state.favorites.end()) {
                        // Crisp small gold star badge on top-right corner of favorited cover tiles.
                        const float cx = (float) (cover.x + cover.w - 18);
                        const float cy = (float) (cover.y + 18);
                        fill({cover.x + cover.w - 32, cover.y + 4, 28, 28}, DARK, 14);
                        const float outerR = 9.0f, innerR = 4.0f;
                        const SDL_Color col = rgb(0xF5B942);
                        SDL_Vertex verts[11];
                        verts[0] = {{cx, cy}, col, {0, 0}};
                        for (int i = 0; i < 10; i++) {
                            const float rad = (i % 2 == 0) ? outerR : innerR;
                            const float ang = (-90.0f + i * 36.0f) * 3.14159265f / 180.0f;
                            verts[i + 1] = {{cx + std::cos(ang) * rad, cy + std::sin(ang) * rad}, col, {0, 0}};
                        }
                        int indices[30];
                        for (int i = 0; i < 10; i++) {
                            indices[i * 3 + 0] = 0;
                            indices[i * 3 + 1] = i + 1;
                            indices[i * 3 + 2] = (i == 9) ? 1 : (i + 2);
                        }
                        SDL_RenderGeometry(renderer, nullptr, verts, 11, indices, 30);
                    }
                    middle(g.title, cover.x + cover.w / 2, top + n / columns * cellH + coverH + 32, SMALL, on ? TEXT : DIM, Center,
                           cellW - 12);
                }
            s.endScroll();
            if (first) s.reveal(true);
            if (games.empty())
                text(emptyText.empty() ? "No games." : emptyText, W / 2, 290, LARGE, DIM, Center, 900, true);
            else if (shown.empty()) {
                text("No games match.", W / 2, 300, LARGE, DIM, Center);
                text("Press B to show all games.", W / 2, 348, SMALL, DIM, Center);
            }

            out.tab = tabBar(s, tab);
            std::string filter;
            if (state.favoritesOnly) filter = "Favorites";
            if (!state.search.empty()) filter += (filter.empty() ? "" : ", ") + std::string("\"") + state.search + "\"";
            if (!state.genre.empty()) filter += (filter.empty() ? "" : ", ") + state.genre;
            if (!state.region.empty()) filter += (filter.empty() ? "" : ", ") + state.region;
            std::string count = std::to_string(shown.size()) + (shown.size() == 1 ? " game" : " games");
            const int room = W - 40 - tabsEnd - 16;
            if (filter.empty()) {
                middle(count, W - 40, HEADER / 2, SMALL, DIM, Right, room);
            } else { // two lines, so a long filter is shortened and the count stays readable
                middle(filter, W - 40, HEADER / 2 - 16, SMALL, ACCENT, Right, room);
                middle(count, W - 40, HEADER / 2 + 15, SMALL, DIM, Right, room);
            }

            std::vector<Hint> hints{{R, "L R", "Tabs"}, {ZR, "ZL ZR", "Page"}};
            if (!filter.empty()) hints.push_back({B, "B", "Show all"});
            hints.push_back({X, "X", "Filters"});
            hints.push_back({Y, "Y", "Search"});
            hints.push_back({A, "A", "Select"});
            s.hints(hints);
            if (s.pressed(ZL) && !shown.empty()) {
                s.focus = std::max(0, s.focus - columns * 2);
                s.reveal();
            }
            if (s.pressed(ZR) && !shown.empty()) {
                s.focus = std::min((int) shown.size() - 1, s.focus + columns * 2);
                s.reveal();
            }
            search = s.pressed(Y);
            genre = s.pressed(X);
            region = s.pressed(MINUS);
            clear = s.pressed(B) && !filter.empty();
            if (s.focus >= 0 && s.focus < (int) shown.size()) state.focusKey = games[shown[s.focus]].key;
            s.end();
            if (out.index >= 0 || out.tab != NoTab) return out;
        }
        if (clear) state.search.clear(), state.genre.clear(), state.region.clear(), state.favoritesOnly = false;
        if (search) keyboard("Search", "Part of a game's title or ID. Leave it empty to show every game.", state.search, 40);
        if (region) {
            std::set<std::string> names;
            for (auto &g : games) {
                if (hiddenByCategory(g)) continue;
                std::string reg = gameRegion(g);
                if (!reg.empty()) names.insert(reg);
            }
            std::vector<Choice> choices{{"All regions"}};
            int at = 0;
            for (auto &n : names) {
                if (n == state.region) at = (int) choices.size();
                choices.push_back({n});
            }
            int pick = list("Region", choices, at).index;
            if (pick == 0) state.region.clear();
            if (pick > 0) state.region = *std::next(names.begin(), pick - 1);
        }
        if (genre) {
            if (installedView) {
                std::set<std::string> names;
                for (auto &g : games) {
                    if (hiddenByCategory(g)) continue;
                    for (auto &n : split(g.genre)) names.insert(n);
                }
                std::vector<Choice> choices{{"All consoles"}};
                int at = 0, gi = 0;
                for (auto &n : names) {
                    if (n == state.genre) at = 1 + gi;
                    choices.push_back({(char) SDL_toupper(n[0]) + n.substr(1)});
                    gi++;
                }
                const int pick = list("Console", choices, at).index;
                if (pick == 0) state.genre.clear();
                else if (pick > 0) state.genre = *std::next(names.begin(), pick - 1);
            } else {
                std::set<std::string> genreNames, regionNames;
                for (auto &g : games) {
                    if (hiddenByCategory(g)) continue;
                    for (auto &n : normalizeGenres(g.genre)) genreNames.insert(n);
                    std::string r = gameRegion(g);
                    if (!r.empty()) regionNames.insert(r);
                }
                auto sw = [](bool on, const std::string &lbl, const std::string &det) -> Choice {
                    return {lbl, det, -1, on ? Choice::Good : Choice::Normal, on ? 1 : 0};
                };
                int at = 0;
                while (alive) {
                    enum Act { Region, Genre, Fav, ClearAll };
                    std::vector<Choice> choices;
                    std::vector<Act> acts;
                    auto add = [&](Act a, Choice c) {
                        choices.push_back(std::move(c));
                        acts.push_back(a);
                    };
                    if (!regionNames.empty())
                        add(Region, {"Region", state.region.empty() ? "All regions" : state.region});
                    if (!genreNames.empty())
                        add(Genre, {"Genre", state.genre.empty() ? "All genres" : state.genre});
                    add(Fav, sw(state.favoritesOnly, "Favorites only", "Show only starred games."));
                    const bool anyActive = state.favoritesOnly || !state.genre.empty() || !state.region.empty() ||
                                           !state.search.empty();
                    if (anyActive) add(ClearAll, {"Clear filters", "Show all games.", -1, Choice::Bad});

                    const Result fr = list("Filters", choices, at);
                    if (fr.index < 0) break;
                    at = fr.focus;
                    switch (acts[fr.index]) {
                    case Region: {
                        std::vector<Choice> rc{{"All regions"}};
                        int rat = 0, ri = 0;
                        for (auto &n : regionNames) {
                            if (n == state.region) rat = 1 + ri;
                            rc.push_back({n});
                            ri++;
                        }
                        const int rp = list("Region", rc, rat).index;
                        if (rp == 0) state.region.clear();
                        else if (rp > 0) state.region = *std::next(regionNames.begin(), rp - 1);
                        break;
                    }
                    case Genre: {
                        std::vector<Choice> gc{{"All genres"}};
                        int gat = 0, gi = 0;
                        for (auto &n : genreNames) {
                            if (n == state.genre) gat = 1 + gi;
                            gc.push_back({(char) SDL_toupper(n[0]) + n.substr(1)});
                            gi++;
                        }
                        const int gp = list("Genre", gc, gat).index;
                        if (gp == 0) state.genre.clear();
                        else if (gp > 0) state.genre = *std::next(genreNames.begin(), gp - 1);
                        break;
                    }
                    case Fav: state.favoritesOnly = !state.favoritesOnly; break;
                    case ClearAll:
                        state.search.clear();
                        state.genre.clear();
                        state.region.clear();
                        state.favoritesOnly = false;
                        break;
                    }
                }
            }
        }
    }
    return {};
}

static void drawPill(int x, int y, const std::string &labelText, SDL_Color bg, SDL_Color fg, int &outW) {
    int tw = textWidth(labelText, SMALL);
    SDL_Rect r{x, y, tw + 24, 34};
    fill(r, bg, 17);
    middle(labelText, r.x + r.w / 2, r.y + r.h / 2, SMALL, fg, Center);
    outW = r.w;
}

GamePageResult gamePage(const Game &game, const std::vector<std::string> &modes, int start,
                        bool isFavorite, bool isInstalled, uint64_t sdFreeBytes,
                        const std::string &players, const std::string &synopsis, bool remote, const std::string &variant,
                        const std::function<DownloadState()> &download) {
    (void) sdFreeBytes; // free-space readout was removed from the page
    Screen s;
    int mode = std::clamp(start, 0, std::max(0, (int) modes.size() - 1));
    s.focus = 100; // primary action button

    std::string cleanSyn = synopsis;
    { // decode the handful of HTML entities GameTDB leaves in synopses (e.g. "Mario &amp; Sonic")
        auto sub = [&](const std::string &from, const std::string &to) {
            for (size_t p = 0; (p = cleanSyn.find(from, p)) != std::string::npos; p += to.size()) cleanSyn.replace(p, from.size(), to);
        };
        sub("&lt;", "<"), sub("&gt;", ">"), sub("&quot;", "\""), sub("&#039;", "'"), sub("&#39;", "'");
        sub("&apos;", "'"), sub("&nbsp;", " "), sub("&amp;", "&"); // &amp; last, so "&amp;lt;" is not double-decoded
    }
    std::string synLow = lower(cleanSyn);
    if (synLow.find("games database") != std::string::npos || synLow.find("gametdb") != std::string::npos) {
        cleanSyn.clear();
    }

    auto shortMode = [](const std::string &m) -> std::string {
        if (m == "GamePad as Classic Controller") return "Classic (GamePad)";
        if (m == "GamePad as Classic Controller, L/R on ZL/ZR") return "Classic (L/R on ZL/ZR)";
        if (m == "GamePad as Wii Remote (upright)") return "Wii Remote (Upright)";
        if (m == "GamePad as Wii Remote (sideways)") return "Wii Remote (Sideways)";
        if (m == "Real Wii Remotes only") return "Wii Remotes only";
        return m;
    };

    std::vector<std::string> badges;
    if (std::string reg = gameRegion(game); !reg.empty()) badges.push_back(reg);
    if (!game.id.empty()) badges.push_back(game.id);
    if (!game.format.empty()) {
        std::string fmt = lower(game.format);
        if (fmt != "zip") {
            for (char &c : fmt) c = (char) SDL_toupper(c);
            badges.push_back(fmt);
        }
    }
    if (!players.empty()) badges.push_back(players + "P");
    if (isInstalled) badges.push_back("Installed");

    double synScroll = 0;

    // On-demand gameplay screenshots fetched on the single reusable screenshot worker thread.
    struct Slide {
        SDL_Texture *tex = nullptr;
        int w = 0, h = 0;
    };
    std::vector<Slide> slides;
    const uint32_t myShotGen = shotGen.fetch_add(1) + 1;
    struct SlideGuard {
        std::vector<Slide> &slides;
        ~SlideGuard() {
            shotGen.fetch_add(1); // immediately cancels any in-flight screenshot fetch for this page
            if (shotLock) {
                SDL_LockMutex(shotLock);
                for (auto &p : shotPending) SDL_FreeSurface(p.second);
                shotPending.clear();
                SDL_UnlockMutex(shotLock);
            }
            for (auto &sl : slides)
                if (sl.tex) SDL_DestroyTexture(sl.tex);
        }
    };
    SlideGuard slideGuard{slides};
    int expectedPhotos = 0;
    {
        SDL_LockMutex(coverLock);
        auto countSrc = screenshotCountSource;
        const bool hasSrc = (bool) screenshotSource;
        SDL_UnlockMutex(coverLock);
        if (countSrc) expectedPhotos = std::max(0, countSrc(game));
        if (hasSrc && shotLock) {
            SDL_LockMutex(shotLock);
            for (auto &p : shotPending) SDL_FreeSurface(p.second);
            shotPending.clear();
            shotReqGen = myShotGen;
            shotReqGame = game;
            shotHasRequest = true;
            SDL_CondSignal(shotSignal);
            SDL_UnlockMutex(shotLock);
        }
    }
    int curSlide = 0, prevSlide = -1;
    Uint32 slideChangeAt = SDL_GetTicks();
    Uint32 lastAutoAt = SDL_GetTicks();
    bool lightbox = false;
    bool mediaTab = false;

    auto drawSlideFit = [](const Slide &sl, SDL_Rect box, Uint8 alpha) {
        if (!sl.tex || sl.w <= 0 || sl.h <= 0 || box.w <= 0 || box.h <= 0) return;
        const double sx = (double) box.w / sl.w;
        const double sy = (double) box.h / sl.h;
        const double sc = std::min(sx, sy);
        const int dw = std::max(1, (int) std::lround(sl.w * sc));
        const int dh = std::max(1, (int) std::lround(sl.h * sc));
        SDL_Rect dst{box.x + (box.w - dw) / 2, box.y + (box.h - dh) / 2, dw, dh};
        SDL_SetTextureBlendMode(sl.tex, alpha < 255 ? SDL_BLENDMODE_BLEND : SDL_BLENDMODE_NONE);
        SDL_SetTextureAlphaMod(sl.tex, alpha);
        SDL_RenderCopy(renderer, sl.tex, nullptr, &dst);
        SDL_SetTextureAlphaMod(sl.tex, 255);
    };

    auto stepSlide = [&](int delta) {
        if (slides.size() < 2) return;
        prevSlide = curSlide;
        curSlide = (curSlide + delta + (int) slides.size()) % (int) slides.size();
        slideChangeAt = lastAutoAt = SDL_GetTicks();
    };

    auto drawCarousel = [&](SDL_Rect box, bool drawDots) {
        if (slides.empty()) return;
        const Uint32 now = SDL_GetTicks();
        const float u = std::clamp((now - slideChangeAt) / 320.0f, 0.0f, 1.0f);
        const float eased = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
        if (prevSlide >= 0 && prevSlide < (int) slides.size() && prevSlide != curSlide && u < 1.0f) {
            drawSlideFit(slides[prevSlide], box, 255);
            drawSlideFit(slides[curSlide], box, (Uint8) std::lround(eased * 255.0f));
        } else {
            prevSlide = -1;
            drawSlideFit(slides[curSlide], box, 255);
        }
        if (drawDots && slides.size() > 1) {
            const int count = (int) slides.size();
            const int dotR = 4, dotGap = 14;
            const int totalW = (count - 1) * dotGap + dotR * 2;
            const int dx0 = box.x + (box.w - totalW) / 2;
            const int dy = box.y + box.h - 14;
            fill({dx0 - 10, dy - 6, totalW + 20, dotR * 2 + 12}, {16, 20, 28, 255}, 10);
            for (int i = 0; i < count; i++) {
                const bool on = i == curSlide;
                fill({dx0 + i * dotGap, dy, dotR * 2, dotR * 2}, on ? ACCENT : DIM, dotR);
            }
        }
    };

    while (s.begin()) {
        // Upload any newly decoded screenshot surfaces to GPU textures on the main thread.
        if (shotLock) {
            std::vector<std::pair<uint32_t, SDL_Surface *>> ready;
            SDL_LockMutex(shotLock);
            ready.swap(shotPending);
            SDL_UnlockMutex(shotLock);
            for (auto &[gen, sf] : ready) {
                if (gen == myShotGen) {
                    SDL_Texture *tx = SDL_CreateTextureFromSurface(renderer, sf);
                    if (tx) {
                        slides.push_back({tx, sf->w, sf->h});
                        if (slides.size() == 1) slideChangeAt = lastAutoAt = SDL_GetTicks();
                    }
                }
                SDL_FreeSurface(sf);
            }
        }
        if (!lightbox && !slides.empty() && slides.size() >= 2 && SDL_GetTicks() - lastAutoAt >= 5500) {
            stepSlide(1);
        }

        if (lightbox && !slides.empty()) {
            fill({0, 0, W, H}, {8, 10, 14, 255});
            SDL_Rect fullBox{48, 56, W - 96, H - 148};
            fill(grow(fullBox, 2), RAISED, 14);
            fill(fullBox, {12, 15, 22, 255}, 12);
            drawCarousel(fullBox, true);
            const std::string counter = std::to_string(curSlide + 1) + " / " + std::to_string(slides.size());
            int cw = 0;
            drawPill((W - (textWidth(counter, SMALL) + 22)) / 2, 16, counter, RAISED, TEXT, cw);
            std::vector<Hint> lhints;
            if (slides.size() > 1) lhints.push_back({R, "L R", "Prev / Next"});
            lhints.push_back({B, "B", "Close"});
            s.hints(lhints);
            if (s.pressed(L) || s.pressed(LEFT)) stepSlide(-1);
            if (s.pressed(R) || s.pressed(RIGHT)) stepSlide(1);
            if (in.tap && slides.size() > 1) stepSlide(in.x >= W / 2 ? 1 : -1);
            if (s.pressed(B) || s.pressed(Y)) lightbox = false;
            s.end();
            continue;
        }

        const DownloadState state = download ? download() : DownloadState::None;
        const bool inQueue = state == DownloadState::Waiting || state == DownloadState::Downloading;
        const bool canPress = inQueue || state == DownloadState::None;
        s.title(game.title);

        // Left card: cover art + clean pill badges
        SDL_Rect card{44, 112, 336, 524};
        fill(card, PANEL, 20);
        SDL_Rect coverRect{card.x + (card.w - 252) / 2, card.y + 22, 252, 353};
        fill(grow(coverRect, 4), RAISED, 12);
        drawCover(coverKey(game), game.title, coverRect, LARGE);

        int py = coverRect.y + coverRect.h + 18;
        int rowX = card.x + 16, maxRowW = card.w - 32;
        std::vector<std::vector<std::string>> rows;
        int curW = 0;
        for (const auto &b : badges) {
            int pw = textWidth(b, SMALL) + 22;
            if (!rows.empty() && curW + 8 + pw <= maxRowW) {
                rows.back().push_back(b);
                curW += 8 + pw;
            } else {
                rows.push_back({b});
                curW = pw;
            }
        }
        for (const auto &rlist : rows) {
            if (py + 34 > card.y + card.h - 10) break;
            int totalW = 0;
            for (size_t i = 0; i < rlist.size(); i++)
                totalW += textWidth(rlist[i], SMALL) + 22 + (i ? 6 : 0);
            int px = rowX + (maxRowW - totalW) / 2;
            for (const auto &b : rlist) {
                SDL_Color tc = b == "Installed" ? GOOD : (b == gameRegion(game) ? ACCENT : TEXT);
                int w = 0;
                drawPill(px, py, b, RAISED, tc, w);
                px += w + 8;
            }
            py += 42;
        }

        // Right unified card: Details (scrollable synopsis) + sleek selector rows + primary actions
        SDL_Rect mainCard{404, 112, 832, 524};
        fill(mainCard, PANEL, 20);

        // Header tabs: Details (always full-width description) | Photos (shown instantly on frame 0 via local index)
        const bool hasPhotosTab = expectedPhotos > 0 || !slides.empty();
        const int tabPhotoCount = std::max(expectedPhotos, (int) slides.size());
        bool tabDetailsHit = false, tabPhotosHit = false;
        if (hasPhotosTab) {
            const int tx = mainCard.x + 26, ty = mainCard.y + 12, th = 44;
            const std::string detLbl = "Details";
            const std::string phoLbl = "Photos (" + std::to_string(tabPhotoCount) + ")";
            const int detW = textWidth(detLbl, NORMAL) + 32;
            const int phoW = textWidth(phoLbl, NORMAL) + 32;
            SDL_Rect detRect{tx, ty, detW, th};
            SDL_Rect phoRect{tx + detW + 10, ty, phoW, th};
            tabDetailsHit = s.item(94, detRect);
            tabPhotosHit = s.item(95, phoRect);
            if (!mediaTab) {
                fill(detRect, RAISED, 10);
                fill({detRect.x + 12, detRect.y + detRect.h - 4, detRect.w - 24, 3}, ACCENT, 2);
            } else if (s.focus == 94) {
                fill(grow(detRect, 2), ACCENT, 12);
                fill(detRect, BAR, 10);
            }
            if (mediaTab) {
                fill(phoRect, RAISED, 10);
                fill({phoRect.x + 12, phoRect.y + phoRect.h - 4, phoRect.w - 24, 3}, ACCENT, 2);
            } else if (s.focus == 95) {
                fill(grow(phoRect, 2), ACCENT, 12);
                fill(phoRect, BAR, 10);
            }
            middle(detLbl, detRect.x + detRect.w / 2, detRect.y + detRect.h / 2, NORMAL, !mediaTab ? TEXT : DIM, Center);
            middle(phoLbl, phoRect.x + phoRect.w / 2, phoRect.y + phoRect.h / 2, NORMAL, mediaTab ? TEXT : DIM, Center);
        } else {
            mediaTab = false;
            text("Details", mainCard.x + 30, mainCard.y + 20, LARGE);
        }
        // Star favorite button in the top-right corner of the Details header (tappable or X).
        SDL_Rect starBtn{mainCard.x + mainCard.w - 78, mainCard.y + 12, 48, 48};
        bool favHit = s.item(99, starBtn) || s.pressed(X);
        if (s.focus == 99) fill(grow(starBtn, 2), ACCENT, 12);
        fill(starBtn, s.focus == 99 ? RAISED : BAR, 12);
        {
            const float cx = starBtn.x + starBtn.w * 0.5f;
            const float cy = starBtn.y + starBtn.h * 0.5f + 1.0f;
            const float outerR = 14.0f, innerR = 6.0f;
            const SDL_Color col = isFavorite ? rgb(0xF5B942) : DIM;
            SDL_Vertex verts[11];
            verts[0] = {{cx, cy}, col, {0, 0}};
            for (int i = 0; i < 10; i++) {
                const float r = (i % 2 == 0) ? outerR : innerR;
                const float ang = (-90.0f + i * 36.0f) * 3.14159265f / 180.0f;
                verts[i + 1] = {{cx + std::cos(ang) * r, cy + std::sin(ang) * r}, col, {0, 0}};
            }
            if (isFavorite) {
                int indices[30];
                for (int i = 0; i < 10; i++) {
                    indices[i * 3 + 0] = 0;
                    indices[i * 3 + 1] = i + 1;
                    indices[i * 3 + 2] = (i == 9) ? 1 : (i + 2);
                }
                SDL_RenderGeometry(renderer, nullptr, verts, 11, indices, 30);
            } else {
                SDL_SetRenderDrawColor(renderer, col.r, col.g, col.b, 255);
                for (int i = 0; i < 10; i++) {
                    const SDL_FPoint &a = verts[i + 1].position;
                    const SDL_FPoint &b = verts[(i == 9) ? 1 : (i + 2)].position;
                    SDL_RenderDrawLineF(renderer, a.x, a.y, b.x, b.y);
                }
            }
        }
        fill({mainCard.x + 30, mainCard.y + 64, mainCard.w - 60, 2}, RAISED);

        // Genre + players + size subtitle
        int iy = mainCard.y + 78;
        std::string metaLine;
        if (!game.genre.empty()) {
            const auto normG = normalizeGenres(game.genre);
            if (!normG.empty()) {
                for (size_t i = 0; i < normG.size() && i < 3; i++)
                    metaLine += (i ? ", " : "") + normG[i];
            } else {
                metaLine = game.genre;
            }
        }
        if (!players.empty()) metaLine += (metaLine.empty() ? "" : "  ·  ") + players + " player" + (players == "1" ? "" : "s");
        if (game.size > 0) metaLine += (metaLine.empty() ? "" : "  ·  ") + sizeText(game.size);
        if (!metaLine.empty()) {
            SDL_Rect gRect = text(metaLine, mainCard.x + 30, iy, NORMAL, TEXT, Left, mainCard.w - 60, true);
            iy = gRect.y + gRect.h + 12;
        }

        // Selector rows reserve height at the bottom of the card (Controller when modes are present, plus Version when online)
        const bool versionRow = remote && !variant.empty();
        const bool modeRow = !modes.empty();
        const int selCount = (versionRow ? 1 : 0) + (modeRow ? 1 : 0);
        const int selRowH = 50, selGap = 10;
        const int bottomControlsH = 74 + selCount * (selRowH + selGap) + (selCount ? 18 : 8);
        const int synBottom = mainCard.y + mainCard.h - bottomControlsH;

        // Middle region: full-width scrollable synopsis on Details, or full-width 16:9 gallery on Photos
        const int midH = std::max(40, synBottom - iy);
        bool mediaHit = false;
        if (mediaTab && hasPhotosTab) {
            SDL_Rect mediaRect{mainCard.x + 30, iy, mainCard.w - 60, midH};
            mediaHit = s.item(98, mediaRect);
            if (s.focus == 98) fill(grow(mediaRect, 3), ACCENT, 14);
            fill(mediaRect, {12, 15, 22, 255}, 12);
            if (!slides.empty()) {
                drawCarousel(mediaRect, true);
                if (slides.size() > 1) {
                    if (s.pressed(L) || s.pressed(LEFT)) stepSlide(-1);
                    if (s.pressed(R) || s.pressed(RIGHT)) stepSlide(1);
                }
            } else {
                spinner(mediaRect.x + mediaRect.w / 2, mediaRect.y + mediaRect.h / 2 - 14);
                middle("Loading photos...", mediaRect.x + mediaRect.w / 2, mediaRect.y + mediaRect.h / 2 + 24, SMALL,
                       DIM, Center);
            }
        } else {
            SDL_Rect synArea{mainCard.x + 30, iy, mainCard.w - 76, midH};
            std::string synToShow = !cleanSyn.empty() ? cleanSyn
                                  : (metaLine.empty() ? "Converts on this console and installs to your Wii U Menu." : "");
            if (!synToShow.empty()) {
                const Label &synLbl = label(synToShow, SMALL, DIM, synArea.w, true);
                int maxScroll = std::max(0, synLbl.h - synArea.h);
                SDL_Point startPt{in.startX, in.startY};
                if (maxScroll > 0 && in.dy && SDL_PointInRect(&startPt, &synArea)) {
                    synScroll -= in.dy;
                }
                if (maxScroll > 0 && !hasPhotosTab) {
                    if (s.pressed(ZL)) synScroll -= 80;
                    if (s.pressed(ZR)) synScroll += 80;
                }
                synScroll = std::clamp(synScroll, 0.0, (double) maxScroll);

                SDL_RenderSetClipRect(renderer, &synArea);
                text(synToShow, synArea.x, synArea.y - (int) synScroll, SMALL, DIM, Left, synArea.w, true);
                SDL_RenderSetClipRect(renderer, nullptr);

                if (maxScroll > 0) {
                    int trackX = mainCard.x + mainCard.w - 34;
                    fill({trackX, synArea.y, 6, synArea.h}, BAR, 3);
                    int thumbH = std::max(28, synArea.h * synArea.h / synLbl.h);
                    int thumbY = synArea.y + (int) ((synArea.h - thumbH) * (synScroll / maxScroll));
                    fill({trackX, thumbY, 6, thumbH}, ACCENT, 3);
                }
            }
        }

        // Subtle divider above selector controls
        int cy = synBottom + 8;
        if (selCount > 0) {
            fill({mainCard.x + 30, cy, mainCard.w - 60, 2}, RAISED);
            cy += 14;
        }

        // Compact dropdown-style selector helper
        auto selectorRow = [&](int id, const std::string &lbl, const std::string &val, SDL_Color valColor) -> bool {
            SDL_Rect r{mainCard.x + 30, cy, mainCard.w - 60, selRowH};
            bool hit = s.item(id, r);
            if (s.focus == id) fill(grow(r, 3), ACCENT, 14);
            fill(r, s.focus == id ? RAISED : BAR, 12);
            middle(lbl, r.x + 20, r.y + r.h / 2, SMALL, DIM, Left);
            int valMaxW = r.w - 220;
            int triX = r.x + r.w - 28, triY = r.y + r.h / 2;
            middle(val, triX - 20, triY, NORMAL, valColor, Right, valMaxW);
            SDL_SetRenderDrawColor(renderer, valColor.r, valColor.g, valColor.b, 255); // a drawn caret, since the font has no ▾
            for (int i = 0; i <= 5; i++) SDL_RenderDrawLine(renderer, triX - (5 - i), triY - 2 + i, triX + (5 - i), triY - 2 + i);
            cy += selRowH + selGap;
            return hit;
        };

        bool variantHit = versionRow && selectorRow(96, "Version", variant, ACCENT);
        bool modeHit = modeRow && selectorRow(97, "Controller", shortMode(modes[mode]), TEXT);

        // Bottom primary action bar (Favorite moved to the star icon top-right next to Details). One action for
        // downloadable titles: "Download" adds the game to the Downloads list; pressing it again removes it.
        bool queueHit = false, go = false;
        if (remote) {
            SDL_Rect dlBtn{mainCard.x + 30, mainCard.y + mainCard.h - 74, mainCard.w - 60, 56};
            const char *label = state == DownloadState::Checking      ? ""
                                : state == DownloadState::Waiting     ? "In queue"
                                : state == DownloadState::Downloading ? "Downloading"
                                : state == DownloadState::Installing  ? "Installing"
                                : state == DownloadState::Cancelling  ? "Cancelling..."
                                                                      : "Download";
            const bool strong = state == DownloadState::None || state == DownloadState::Checking;
            queueHit = (s.button(100, dlBtn, label, strong, LARGE) || s.pressed(PLUS)) && canPress;
            if (state == DownloadState::Checking) // three pulsing dots while the free space is read
                for (int i = 0; i < 3; i++) {
                    const double wave = std::sin(SDL_GetTicks() / 160.0 - i * 0.9);
                    const int d = 10 + (int) std::lround(4 * wave);
                    fill({dlBtn.x + dlBtn.w / 2 + (i - 1) * 28 - d / 2, dlBtn.y + (dlBtn.h - d) / 2, d, d}, DARK, d / 2);
                }
        } else {
            SDL_Rect goBtn{mainCard.x + 30, mainCard.y + mainCard.h - 74, mainCard.w - 60, 56};
            go = s.button(100, goBtn, "Convert and install", true, LARGE) || s.pressed(PLUS);
        }

        std::vector<Hint> hints;
        if (canPress)
            hints.push_back({PLUS, "+", !remote                                 ? "Install"
                                        : state == DownloadState::Waiting     ? "Remove"
                                        : state == DownloadState::Downloading ? "Cancel"
                                                                              : "Download"});
        if (hasPhotosTab) {
            hints.push_back({ZL, "ZL ZR", "Details / Photos"});
            if (mediaTab && slides.size() > 1) hints.push_back({R, "L R", "Prev / Next"});
        }
        hints.push_back({X, "X", isFavorite ? "Unfavorite" : "Favorite"});
        hints.push_back({A, "A", "Select"});
        hints.push_back({B, "B", "Back"});
        s.hints(hints);

        if (tabDetailsHit) mediaTab = false;
        if (tabPhotosHit) mediaTab = true;
        if (hasPhotosTab) {
            if (s.pressed(ZL)) mediaTab = false;
            if (s.pressed(ZR)) mediaTab = true;
        }
        if (!slides.empty() && mediaTab && mediaHit) lightbox = true;
        bool back = s.pressed(B);
        s.end();
        if (variantHit) return {-1, false, false, true, false};
        if (modeHit) return {-1, false, true, false, false};
        if (favHit) return {-1, true, false, false, false};
        if (queueHit) return {-1, false, false, false, true, inQueue};
        if (back) return {-1, false, false, false, false};
        if (go) return {mode, false, false, false, false};
    }
    return {-1, false, false, false};
}

void drawStepRail(int x, int y, int width, int activeStep, int totalSteps = 5) {
    const int N = totalSteps == 2 ? 2 : 5;
    constexpr int gap = 10;
    const int segW = (width - gap * (N - 1)) / N;
    for (int i = 0; i < N; i++) {
        const int sx = x + i * (segW + gap);
        const StepStyle &st = stepStyle(N == 2 ? (i == 0 ? 0 : 4) : i);
        SDL_Color segCol = i < activeStep ? GOOD : (i == activeStep ? st.accent : TRACK);
        fill({sx, y, segW, 6}, segCol, 3);
        SDL_Color tc = i < activeStep ? GOOD : (i == activeStep ? TEXT : DIM);
        middle(st.label, sx, y + 26, SMALL, tc, Left, segW);
    }
}

void drawStatColumn(int x, int y, int w, const char *label, const std::string &value, SDL_Color valueColor,
                    int valueFont = NORMAL) {
    middle(label, x, y, SMALL, DIM, Left, w);
    middle(value.empty() ? "—" : value, x, y + 36, valueFont, valueColor, Left, w);
}

static void setJob(const std::string &text, uint64_t done, uint64_t total, int step) {
    SDL_LockMutex(job.lock);
    job.text = text;
    job.done = done;
    job.total = total;
    if (step >= 0) job.step = step;
    SDL_UnlockMutex(job.lock);
}

void report(const std::string &text, uint64_t done, uint64_t total, int step) {
    if (!onEngineThread()) return setJob(text, done, total, step);
    SDL_LockMutex(bgJob.lock);
    bgJob.done = done;
    bgJob.total = total;
    if (step >= 0) bgJob.step = step;
    SDL_UnlockMutex(bgJob.lock);
}

Reporter reporter() { return {onEngineThread()}; }

void Reporter::progress(const ProgressDetails &details, uint64_t done, uint64_t total, int step) const {
    if (!background) {
        SDL_LockMutex(job.lock);
        job.details = details;
        SDL_UnlockMutex(job.lock);
        return setJob(details.stage, done, total, step);
    }
    SDL_LockMutex(bgJob.lock);
    bgJob.details = details;
    bgJob.done = done;
    bgJob.total = total;
    if (step >= 0) bgJob.step = step;
    SDL_UnlockMutex(bgJob.lock);
}

bool Reporter::cancelled() const { return background ? bgJob.cancel || !alive : job.cancel.load(); }

void reportProgress(const ProgressDetails &details, uint64_t done, uint64_t total, int step) {
    reporter().progress(details, done, total, step);
}

bool cancelled() { return reporter().cancelled(); }

void beginBackgroundItem(const std::string &name) {
    SDL_LockMutex(bgJob.lock);
    bgJob.name = name;
    bgJob.details = {};
    bgJob.done = bgJob.total = 0;
    bgJob.step = -1;
    SDL_UnlockMutex(bgJob.lock);
    bgJob.cancel = false;
    engineThread = SDL_ThreadID();
    bgJob.active = true;
}
void endBackgroundItem() {
    bgJob.active = false;
    engineThread = 0;
}
void cancelBackgroundItem() { bgJob.cancel = true; }
bool backgroundInstalling() {
    SDL_LockMutex(bgJob.lock);
    const bool installing = bgJob.step == 4 || bgJob.step == 11;
    SDL_UnlockMutex(bgJob.lock);
    return installing;
}
bool isBackgroundItem() { return onEngineThread(); }
void setFrameHook(std::function<void()> hook) { frameHook = std::move(hook); }

void setShutdownToggle(bool *flag, std::function<void()> onChange) {
    job.shutdownFlag = flag;
    job.onShutdownChange = std::move(onChange);
}

static void setGamepadScreen(bool on) {
#ifdef __WIIU__
    VPADSetLcdMode(VPAD_CHAN_0, on ? VPAD_LCD_ON : VPAD_LCD_OFF);
#else
    (void) on;
#endif
}

static bool isGamepadScreenOn() {
#ifdef __WIIU__
    VPADLcdMode mode = VPAD_LCD_ON;
    if (VPADGetLcdMode(VPAD_CHAN_0, &mode) == 0) return mode == VPAD_LCD_ON;
#endif
    return true;
}

void setQueueCount(size_t count) { queueBadgeCount = count; }
void setArtworkProgress(int done, int total) {
    artworkDoneCount = done;
    artworkTotalCount = total;
}
bool workActive() { return workIsActive.load(); }
bool coversBusy() { return coverQueueBusy.load(); }

void splash(const std::string &status) {
    if (!renderer) return;
    SDL_SetRenderDrawColor(renderer, BACK.r, BACK.g, BACK.b, 255);
    SDL_RenderClear(renderer);
    middle("WiiBeam", W / 2, H / 2 - 70, TITLE, TEXT, Center);
    fill({W / 2 - 80, H / 2 - 20, 160, 4}, ACCENT, 2);
    spinner(W / 2, H / 2 + 26, ACCENT);
    if (!status.empty()) middle(status, W / 2, H / 2 + 72, NORMAL, DIM, Center);
    SDL_RenderPresent(renderer);
}

void splashRun(const std::string &status, const std::function<void()> &action) {
    if (!renderer) {
        action();
        return;
    }
    struct SplashTask {
        const std::function<void()> *fn;
        std::atomic<bool> done{false};
        std::exception_ptr error;
    } task{&action};
    SDL_Thread *t = SDL_CreateThreadWithStackSize(
        [](void *ptr) -> int {
            background(20);
            auto *st = static_cast<SplashTask *>(ptr);
            try {
                (*st->fn)();
            } catch (...) {
                st->error = std::current_exception();
            }
            st->done = true;
            return 0;
        },
        "splash", 512 * 1024, &task);
    if (!t) {
        splash(status);
        action();
        return;
    }
    while (!task.done) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
            if (ev.type == SDL_QUIT) alive = false;
        splash(status);
        SDL_Delay(16);
    }
    SDL_WaitThread(t, nullptr);
    if (task.error) std::rethrow_exception(task.error);
}

void launchScreen(const std::string &subtitle, const std::function<void()> &action) {
    if (!renderer) {
        action();
        return;
    }
    job.cancel = !alive;
    job.finished = false;
    job.error = nullptr;
    job.action = &action;
    SDL_LockMutex(job.lock);
    job.text.clear();
    job.details = {};
    job.done = 0;
    job.total = 100;
    job.step = -1;
    SDL_UnlockMutex(job.lock);
    SDL_Thread *thread = SDL_CreateThreadWithStackSize(runJob, "launch", 512 * 1024, nullptr);
    if (!thread) {
        action();
        return;
    }
    double shownPct = 0.0;
    Screen s;
    while (!job.finished) {
        if (!s.begin()) {
            job.cancel = true;
            break;
        }

        SDL_LockMutex(job.lock);
        const uint64_t d = job.done, t = job.total;
        SDL_UnlockMutex(job.lock);
        const double targetPct = t ? std::clamp((double) d / (double) t, 0.0, 1.0) : 0.0;
        shownPct += (targetPct - shownPct) * 0.12; // smooth ease-out fill, zero jerky jumps

        SDL_SetRenderDrawColor(renderer, BACK.r, BACK.g, BACK.b, 255);
        SDL_RenderClear(renderer);

        // Soft centered wordmark + single fluid accent progress bar.
        middle("WiiBeam", W / 2, H / 2 - 44, TITLE, TEXT, Center);
        const int bw = 260;
        const int bx = W / 2 - bw / 2, by = H / 2 + 8;
        fill({bx, by, bw, 4}, RAISED, 2);
        const int fw = std::max(12, (int) (bw * std::max(0.05, shownPct)));
        fill({bx, by, fw, 4}, ACCENT, 2);
        if (!subtitle.empty()) middle(subtitle, W / 2, H / 2 + 46, SMALL, DIM, Center);

        s.end();
    }
    SDL_WaitThread(thread, nullptr);
    if (job.error) std::rethrow_exception(job.error);
}

void work(const std::string &title, const std::function<void()> &action, const std::string &stopLabel, const std::string &coverId) {
    if (onEngineThread()) return action(); // the Downloads screen shows the progress
    // Pause background cover downloads while a foreground task runs so they never contend for
    // sockets, CPU, or SD card I/O (a common cause of stalls/freezes on Wii U).
    struct CoverPauseGuard {
        CoverPauseGuard() {
            workIsActive = true;
            coverPaused = true;
        }
        ~CoverPauseGuard() {
            coverPaused = false;
            workIsActive = false;
            if (coverLock && coverSignal) {
                SDL_LockMutex(coverLock);
                SDL_CondBroadcast(coverSignal);
                SDL_UnlockMutex(coverLock);
            }
        }
    } pauseGuard;
    job.cancel = !alive;
    job.finished = false;
    job.error = nullptr;
    job.action = &action;
    SDL_LockMutex(job.lock);
    job.text.clear();
    job.details = {};
    job.done = 0;
    job.total = 0;
    job.step = -1;
    SDL_UnlockMutex(job.lock);
    SDL_Thread *thread = SDL_CreateThreadWithStackSize(runJob, "work", 512 * 1024, nullptr);
    if (!thread) throw std::runtime_error("The console is out of memory.");
    const Uint32 began = SDL_GetTicks();
    bool screenOff = false;
    Screen s;
    while (!job.finished) {
        // Quick requests finish without a progress screen flashing up.
        if (SDL_GetTicks() - began < 350) {
            SDL_Delay(5);
            continue;
        }
        if (!s.begin()) {
            job.cancel = true;
            break;
        }
        bool wokeThisFrame = false;
        if (in.pressed || in.tap) {
            // Wake the GamePad LCD whether WE turned it off (screenOff) OR CafeOS turned it off automatically.
            if (screenOff || !isGamepadScreenOn()) {
                screenOff = false;
                wokeThisFrame = true;
                setGamepadScreen(true);
            }
        }
        SDL_LockMutex(job.lock);
        std::string body = job.text;
        ProgressDetails det = job.details;
        uint64_t done = job.done, total = job.total;
        int activeStep = job.step;
        SDL_UnlockMutex(job.lock);
        const bool rich = !det.heading.empty();
        s.title(rich && activeStep >= 0 ? "Installing game" : title);
        int x = W / 2, width = 900;
        if (rich) {
            // Editorial two-column layout aligned cleanly on one horizontal baseline and left edge.
            const int left = coverId.empty() ? (W - 818) / 2 : 398;
            const int colW = 818;
            if (!coverId.empty()) {
                SDL_Rect cr{64, 178, 276, 386};
                fill(grow(cr, 3), RAISED, 12);
                drawCover(coverId, "", cr);
            }
            const bool wiiuFlow = activeStep >= 10 && activeStep <= 11;
            const bool stepped = wiiuFlow || (activeStep >= 0 && activeStep < 5);
            const int totalSteps = wiiuFlow ? 2 : 5;
            const int shownStep = wiiuFlow ? (activeStep - 10) : activeStep;
            const StepStyle &st = stepStyle(wiiuFlow ? (shownStep == 0 ? 0 : 4) : (stepped ? activeStep : 0));
            const SDL_Color stageCol = stepped ? st.accent : ACCENT;
            if (stepped) {
                middle("STEP " + std::to_string(shownStep + 1) + " OF " + std::to_string(totalSteps) + "  ·  " + st.label,
                       left, 196, SMALL, stageCol, Left, colW);
            }
            middle(det.heading, left, 242, LARGE, TEXT, Left, colW);
            if (stepped) {
                drawStepRail(left, 294, colW, shownStep, totalSteps);
            }
            const int barY = 442;
            const bool hasEta = !det.eta.empty() && det.eta != "—";
            if (total) {
                const uint64_t pctVal = std::min(done, total) * 100 / total;
                middle(std::to_string(pctVal) + "%", left, barY - 34, TITLE, pctVal >= 100 ? GOOD : TEXT, Left);
                if (hasEta) {
                    const std::string etaLabel = det.eta == "Measuring..." ? det.eta : det.eta + " left";
                    middle(etaLabel, left + colW, barY - 26, NORMAL, DIM, Right);
                }
                bar({left, barY, colW, 16}, (double) done / (double) total, stageCol);
            } else {
                spinner(left + 20, barY + 6, stageCol);
                middle(det.stage.empty() ? "One moment..." : det.stage, left + 56, barY + 6, NORMAL, DIM, Left, colW - 60);
            }
            fill({left, 492, colW, 2}, RAISED, 1);
            const std::string progressVal = !det.amount.empty() ? det.amount
                                            : total             ? sizeText(done) + " / " + sizeText(total)
                                                                : "—";
            const bool hasSpeed = !det.speed.empty() && det.speed != "—";
            const std::string statusVal = det.stage.empty() ? title : det.stage;
            drawStatColumn(left, 520, 360, st.col1, progressVal, TEXT, NORMAL);
            drawStatColumn(left + 384, 520, 200, st.col2, det.speed.empty() ? "—" : det.speed, hasSpeed ? stageCol : DIM,
                           NORMAL);
            drawStatColumn(left + 608, 520, 210, st.col3, statusVal, TEXT, NORMAL);
            x = left + colW / 2;
        } else {
            if (!coverId.empty()) {
                SDL_Rect cr{64, 178, 276, 386};
                fill(grow(cr, 3), RAISED, 12);
                drawCover(coverId, "", cr);
                x = 807;
                width = 818;
            }
            int barY = activeStep >= 0 ? 334 : 292;
            if (activeStep >= 10 && activeStep <= 11) {
                drawStepRail(x - width / 2, 224, width, activeStep - 10, 2);
            } else if (activeStep >= 0 && activeStep < 5) {
                drawStepRail(x - width / 2, 224, width, activeStep, 5);
            }
            if (total) {
                uint64_t pctVal = std::min(done, total) * 100 / total;
                bar({x - width / 2, barY, width, 16}, (double) done / (double) total);
                middle(std::to_string(pctVal) + "%", x + width / 2, barY - 24, NORMAL, TEXT, Right);
            } else {
                spinner(x, barY - 12);
            }
            TTF_SetFontWrappedAlign(fonts[NORMAL], TTF_WRAPPED_ALIGN_CENTER);
            text(body.empty() ? "One moment..." : body, x, barY + 46, NORMAL, DIM, Center, width, true);
            TTF_SetFontWrappedAlign(fonts[NORMAL], TTF_WRAPPED_ALIGN_LEFT);
        }
        if (job.cancel) {
            middle("One moment...", x, 590, NORMAL, TEXT, Center);
            s.hints({});
        } else if (screenOff || wokeThisFrame) {
            // Keep the TV progress screen clean and ignore buttons until woken.
            s.hints({});
        } else {
            std::vector<Hint> hints;
            if (activeStep >= 0 && job.shutdownFlag) {
                bool on = *job.shutdownFlag;
                hints.push_back({X, "X", on ? "Auto-off: On" : "Auto-off: Off"});
                hints.push_back({Y, "Y", "GamePad off"});
                if (s.pressed(X)) {
                    *job.shutdownFlag = !on;
                    if (job.onShutdownChange) job.onShutdownChange();
                }
                if (s.pressed(Y)) {
                    screenOff = true;
                    setGamepadScreen(false);
                }
            }
            if (!stopLabel.empty()) {
                hints.push_back({B, "B", stopLabel});
                if (s.pressed(B)) job.cancel = true;
            } else {
                middle("Do not turn off the console.", x, 590, NORMAL, TEXT, Center);
            }
            s.hints(hints);
        }
        s.end();
    }
    if (screenOff || !isGamepadScreenOn()) setGamepadScreen(true);
    SDL_WaitThread(thread, nullptr);
    if (job.error) std::rethrow_exception(job.error);
}

// -- Downloads screen ----------------------------------------------------------

static void drawActiveCard(const SDL_Rect &rc, const DownloadRow &r) {
    SDL_LockMutex(bgJob.lock);
    const ProgressDetails det = bgJob.details;
    const uint64_t done = bgJob.done, total = bgJob.total;
    const int step = bgJob.step;
    SDL_UnlockMutex(bgJob.lock);

    const SDL_Rect cr{rc.x + 24, rc.y + 24, 172, 240};
    drawCover(r.cover, r.name, cr);
    const int left = cr.x + cr.w + 32, w = rc.x + rc.w - 32 - left;

    // Wii games go through five steps, Wii U games only download and install.
    const int steps = r.isWiiU ? 2 : 5;
    const int at = step < 0 ? -1 : r.isWiiU ? step - 10 : step;
    const StepStyle &st = stepStyle(r.isWiiU ? (at > 0 ? 4 : 0) : std::max(at, 0));
    const std::string platform = r.isWiiU ? "Wii U" : "Wii";
    middle(at < 0 ? platform + "  ·  Getting ready"
                  : platform + "  ·  Step " + std::to_string(at + 1) + " of " + std::to_string(steps),
           left, rc.y + 30, SMALL, st.accent, Left, w);
    middle(r.name, left, rc.y + 66, LARGE, TEXT, Left, w);
    drawStepRail(left, rc.y + 98, w, at, steps);

    const int barY = rc.y + 210;
    if (bgJob.cancel) {
        middle("Cancelling...", left, barY - 26, NORMAL, DIM, Left, w);
        bar({left, barY, w, 14}, 0, st.accent);
    } else if (total) {
        middle(std::to_string(std::min(done, total) * 100 / total) + "%", left, barY - 26, LARGE, TEXT, Left);
        if (!det.eta.empty() && det.eta != "—")
            middle(det.eta == "Measuring..." ? det.eta : det.eta + " left", left + w, barY - 24, NORMAL, DIM, Right);
        bar({left, barY, w, 14}, (double) done / (double) total, st.accent);
    } else {
        middle(at < 0 ? "Getting ready..." : std::string(st.label) + "...", left, barY - 26, NORMAL, DIM, Left, w);
        // A sliding piece says "busy" while the length is unknown.
        const int piece = w / 5, x = (int) (SDL_GetTicks() / 3 % (Uint32) (w - piece));
        fill({left, barY, w, 14}, TRACK, 7);
        fill({left + x, barY, piece, 14}, st.accent, 7);
    }
    const std::string amount = !det.amount.empty() ? det.amount : total ? sizeText(done) + " / " + sizeText(total) : "";
    middle(amount, left, rc.y + 250, SMALL, DIM, Left, w / 2);
    if (!det.speed.empty() && det.speed != "—") middle(det.speed, left + w, rc.y + 250, SMALL, DIM, Right, w / 3);
}

static void drawDownloadRow(const SDL_Rect &rc, const DownloadRow &r) {
    drawCover(r.cover, "", {rc.x + 16, rc.y + 10, 54, 76});
    const bool failed = r.state == DownloadRow::Failed, done = r.state == DownloadRow::Done;
    const SDL_Color tone = failed ? BAD : done ? GOOD : DIM;
    middle(r.name, rc.x + 92, rc.y + 32, LARGE, TEXT, Left, rc.w - 290);
    middle(r.detail, rc.x + 92, rc.y + 70, SMALL, failed ? BAD : DIM, Left, rc.w - 290);
    middle(failed ? "Failed" : done ? "Installed" : "Waiting", rc.x + rc.w - 32, rc.y + rc.h / 2, NORMAL, tone, Right, 160);
}

Result downloads(const std::function<std::vector<DownloadRow>()> &provide,
                 const std::function<void(const DownloadsAction &)> &act) {
    struct BarOff {
        BarOff() { showBackgroundBar = false; }
        ~BarOff() { showBackgroundBar = true; }
    } barOff;
    // If the system takes over the screen meanwhile, such as for the HOME Menu, the GamePad has to be visible.
    struct GamepadGuard {
        static int SDLCALL wake(void *, SDL_Event *e) {
            if (e->type == SDL_APP_WILLENTERBACKGROUND || e->type == SDL_APP_DIDENTERBACKGROUND) setGamepadScreen(true);
            return 0;
        }
        GamepadGuard() { SDL_AddEventWatch(wake, nullptr); }
        ~GamepadGuard() {
            setGamepadScreen(true);
            SDL_DelEventWatch(wake, nullptr);
        }
    } gamepadGuard;
    bool screenOff = false;
    Screen s;
    while (s.begin()) {
        bool wokeThisFrame = false;
        if (in.pressed || in.tap) {
            // Wake the GamePad LCD whether we turned it off or CafeOS turned it off automatically.
            if (screenOff || !isGamepadScreenOn()) {
                screenOff = false;
                wokeThisFrame = true;
                setGamepadScreen(true);
            }
        }
        const bool ignoreInput = screenOff || wokeThisFrame;
        Result out;
        out.tab = tabBar(s, QueueTab);
        if (ignoreInput) out.tab = NoTab;
        const std::vector<DownloadRow> rows = provide();
        const int n = (int) rows.size();
        s.focus = std::clamp(s.focus, 0, std::max(0, n - 1));
        auto height = [](const DownloadRow &r) { return r.state == DownloadRow::Active ? 288 : 96; };
        int content = 48;
        for (const auto &r : rows) content += height(r) + 14;

        const bool busy = std::any_of(rows.begin(), rows.end(), [](const DownloadRow &r) {
            return r.state == DownloadRow::Active || r.state == DownloadRow::Waiting;
        });
        int y = s.beginScroll({0, HEADER, W, H - HEADER - FOOTER}, content) + 28;
        for (int i = 0; i < n; i++) {
            const SDL_Rect rc{60, y, W - 120, height(rows[i])};
            y += rc.h + 14;
            s.item(i, rc, true); // a touch only selects, so it never removes a game by accident
            if (rc.y > H || rc.y + rc.h < 0) continue;
            if (s.focus == i) fill(grow(rc, 5), ACCENT, 21);
            fill(rc, s.focus == i ? RAISED : PANEL, 16);
            if (rows[i].state == DownloadRow::Active) drawActiveCard(rc, rows[i]);
            else drawDownloadRow(rc, rows[i]);
        }
        s.endScroll();

        bool sleep = false;
        bool wanted = false;
        DownloadsAction action;
        if (!n) {
            middle("Nothing is downloading", W / 2, 330, LARGE, TEXT, Center);
            middle("Press Download on any Wii or Wii U game. It installs while you keep browsing.", W / 2, 382, NORMAL, DIM,
                   Center, W - 120);
        }
        if (ignoreInput) {
            // Keep the TV progress screen live and ignore buttons until a press or tap wakes the GamePad.
            s.hints({});
        } else {
            std::vector<Hint> hints{{R, "L R", "Tabs"}};
            if (job.shutdownFlag) { // the same setting as in Settings
                if (s.pressed(PLUS)) {
                    *job.shutdownFlag = !*job.shutdownFlag;
                    if (job.onShutdownChange) job.onShutdownChange();
                }
                hints.push_back({PLUS, "+", *job.shutdownFlag ? "Turn off when done: On" : "Turn off when done: Off"});
            }
            if (busy) hints.push_back({X, "X", "GamePad off"});
            sleep = busy && s.pressed(X);
            if (n) {
                const DownloadRow &r = rows[s.focus];
                action.id = r.id;
                auto offer = [&](DownloadsAction::Kind kind, uint32_t key, const char *glyph, const char *label) {
                    hints.push_back({key, glyph, label});
                    if (s.pressed(key)) action.kind = kind, wanted = true;
                };
                if (r.state == DownloadRow::Active) {
                    if (!backgroundInstalling() && !bgJob.cancel) offer(DownloadsAction::Cancel, A, "A", "Cancel");
                } else if (r.state == DownloadRow::Waiting) {
                    if (s.focus > 0 && rows[s.focus - 1].state == DownloadRow::Waiting)
                        offer(DownloadsAction::MoveUp, Y, "Y", "Move up");
                    offer(DownloadsAction::Remove, A, "A", "Remove");
                } else {
                    if (r.state == DownloadRow::Failed) offer(DownloadsAction::Retry, Y, "Y", "Try again");
                    // An installed game stays installed: only its line goes away.
                    offer(DownloadsAction::Remove, A, "A", r.state == DownloadRow::Done ? "Clear from list" : "Remove");
                }
            }
            s.hints(hints);
        }
        s.end();
        if (sleep) {
            screenOff = true;
            setGamepadScreen(false);
        }
        if (wanted) {
            act(action);
            if (action.kind == DownloadsAction::MoveUp) s.focus--;
        }
        if (out.tab != NoTab) return out;
    }
    return {};
}
} // namespace ui
