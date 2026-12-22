#include "ui.h"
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
#include <set>
#include <stdexcept>
#ifdef __WIIU__
#include <camera/camera.h>
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memory.h>
#include <coreinit/systeminfo.h>
#include <vpad/input.h>
extern "C" {
#include "quirc.h"
}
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

void bar(SDL_Rect r, double part) {
    fill(r, TRACK, r.h / 2);
    int w = (int) (r.w * std::clamp(part, 0.0, 1.0));
    if (w > 0) fill({r.x, r.y, std::max(w, r.h), r.h}, ACCENT, r.h / 2);
}

void spinner(int x, int y) {
    for (int i = 0; i < 8; i++) {
        double a = i * M_PI / 4;
        int age = (int) ((SDL_GetTicks() / 90 + 8 - i) % 8);
        SDL_Color c = age == 0 ? ACCENT : age < 3 ? DIM : RAISED;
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
constexpr int COVER_THREADS = 3;
SDL_Thread *coverThreads[COVER_THREADS]{};
std::atomic<bool> coverStop{false};
std::function<std::string(const std::string &)> coverSource;

int loadCovers(void *) {
    SDL_LockMutex(coverLock);
    while (!coverStop) {
        if (coverQueue.empty()) {
            SDL_CondWait(coverSignal, coverLock);
            continue;
        }
        std::string id = coverQueue.front();
        coverQueue.pop_front();
        auto source = coverSource;
        SDL_UnlockMutex(coverLock);
        SDL_Surface *surface = nullptr;
        bool failed = false;
        try {
            std::string png = source ? source(id) : "";
            if (!png.empty()) surface = IMG_Load_RW(SDL_RWFromConstMem(png.data(), (int) png.size()), 1);
        } catch (...) {
            failed = true; // connection trouble: the cover is asked for again when it is next shown
        }
        SDL_LockMutex(coverLock);
        if (failed) {
            covers.erase(id);
            if (!coverStop) SDL_CondWaitTimeout(coverSignal, coverLock, 2000);
        } else {
            covers[id].surface = surface;
            covers[id].state = surface ? Cover::Loaded : Cover::Missing;
        }
    }
    SDL_UnlockMutex(coverLock);
    return 0;
}

void drawCover(const std::string &id, const std::string &title, SDL_Rect r, int size = SMALL) {
    SDL_Texture *texture = nullptr;
    SDL_LockMutex(coverLock);
    auto it = covers.find(id);
    if (it == covers.end()) {
        it = covers.emplace(id, Cover{}).first;
        coverQueue.push_front(id); // what is on screen now matters most
        SDL_CondSignal(coverSignal);
    }
    Cover &c = it->second;
    c.used = frame;
    if (c.surface) {
        c.texture = SDL_CreateTextureFromSurface(renderer, c.surface);
        SDL_FreeSurface(c.surface);
        c.surface = nullptr;
    }
    texture = c.texture;
    SDL_UnlockMutex(coverLock);
    if (texture) {
        SDL_RenderCopy(renderer, texture, nullptr, &r);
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
        text(title, r.x + 14, r.y + 16, size, TEXT, Left, r.w - 28, true);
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
    SDL_LockMutex(coverLock);
    if (covers.size() > 96) {
        for (auto it = covers.begin(); it != covers.end();) {
            if (it->second.state == Cover::Loaded && frame - it->second.used > 120) {
                if (it->second.texture) SDL_DestroyTexture(it->second.texture);
                if (it->second.surface) SDL_FreeSurface(it->second.surface);
                it = covers.erase(it);
            } else {
                ++it;
            }
        }
    }
    SDL_UnlockMutex(coverLock);
}

// -- Screen: one frame with items that can be focused, tapped and scrolled -------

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
            int w = textWidth(h->text, SMALL), g = std::max(38, textWidth(h->glyph, SMALL) + 20);
            SDL_Rect r{x - w - g - 34, H - FOOTER + 6, w + g + 34, FOOTER - 12};
            if (tap(r)) hinted = h->key; // acts like the button in the next frame
            fill({r.x + 12, r.y + 7, g, 38}, RAISED, 19);
            middle(h->glyph, r.x + 12 + g / 2, r.y + 26, SMALL, TEXT, Center);
            middle(h->text, r.x + g + 22, r.y + 26, SMALL, DIM);
            x = r.x - 4;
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

const char *TABS[] = {"Library", "Downloads", "Settings"};

// Returns the tab the user switched to, or NoTab.
int tabBar(Screen &s, int current) {
    fill({0, 0, W, HEADER}, BAR);
    fill({0, HEADER - 3, W, 3}, PANEL);
    int x = 40, chosen = ui::NoTab;
#ifndef __WIIU__
    preview::screen = TABS[current];
#endif
    for (int i = 0; i < 3; i++) {
        int w = textWidth(TABS[i], LARGE) + 48;
        if (s.tap({x, 0, w, HEADER})) chosen = i;
        middle(TABS[i], x + w / 2, HEADER / 2, LARGE, i == current ? TEXT : DIM, Center);
        if (i == current) fill({x + 16, HEADER - 7, w - 32, 7}, ACCENT, 3);
        x += w;
    }
    if (s.pressed(L)) chosen = (current + 2) % 3;
    if (s.pressed(R)) chosen = (current + 1) % 3;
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

// -- Work thread ---------------------------------------------------------------

struct {
    SDL_mutex *lock;
    std::string text;
    uint64_t done = 0, total = 0;
    int step = -1;
    std::atomic<bool> cancel{false}, finished{false};
    std::exception_ptr error;
    const std::function<void()> *action = nullptr;
    bool *shutdownFlag = nullptr;
    std::function<void()> onShutdownChange;
} job;

int runJob(void *) {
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
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK) || TTF_Init()) throw std::runtime_error(SDL_GetError());
    IMG_Init(IMG_INIT_PNG);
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
    coverLock = SDL_CreateMutex();
    coverSignal = SDL_CreateCond();
    coverStop = false;
    for (int i = 0; i < COVER_THREADS; i++) {
        coverThreads[i] = SDL_CreateThreadWithStackSize(loadCovers, "covers", 256 * 1024, nullptr);
    }
}

void stopCovers() {
    bool any = false;
    for (auto *t : coverThreads)
        if (t) any = true;
    if (!any) return;
    SDL_LockMutex(coverLock);
    coverStop = true;
    SDL_CondBroadcast(coverSignal);
    SDL_UnlockMutex(coverLock);
    for (auto *&t : coverThreads) {
        if (t) {
            SDL_WaitThread(t, nullptr);
            t = nullptr;
        }
    }
}

void shutdown() {
    stopCovers();
    for (auto &l : labels)
        if (l.second.texture) SDL_DestroyTexture(l.second.texture);
    for (auto &c : covers) {
        if (c.second.texture) SDL_DestroyTexture(c.second.texture);
        if (c.second.surface) SDL_FreeSurface(c.second.surface);
    }
    labels.clear();
    covers.clear();
    for (auto &f : fonts)
        if (f.second) TTF_CloseFont(f.second);
    if (disc) SDL_DestroyTexture(disc);
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    IMG_Quit();
    TTF_Quit();
    SDL_Quit();
}

bool running() { return alive; }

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

bool confirm(const std::string &title, const std::string &text, const std::string &yes) {
    return dialog(title, text, yes, "Cancel");
}

bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max, Mode mode) {
    static const std::vector<std::string> LAYOUTS[] = {
        {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm.:/"},
        {"23456789", "ABCDEFGH", "JKMNPQRS", "TUVWXYZ"}, // only characters that pairing codes use
        {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm'&."}};
    const auto &rows = LAYOUTS[(int) mode];
    const int columns = (int) rows[0].size(), kw = 104, kh = 66, gap = 10;
    const int left = (W - columns * (kw + gap) + gap) / 2, top = 258;
    std::string typed = value;
    Screen s;
    s.focus = columns; // first key of the second row
    while (s.begin()) {
        const size_t before = typed.size();
#ifndef __WIIU__
        typed += preview::typed();
#endif
        s.title(title);
        text(hint, 48, HEADER + 14, SMALL, DIM, Left, W - 96, true);
        SDL_Rect field{left, 178, columns * (kw + gap) - gap, 64};
        fill(grow(field, 3), ACCENT, 15);
        fill(field, PANEL, 12);
        std::string shown = typed;
        while (textWidth(shown, LARGE) > field.w - 60) shown.erase(0, 1);
        SDL_Rect end = middle(shown, field.x + 22, field.y + field.h / 2, LARGE);
        if (SDL_GetTicks() / 500 % 2 == 0) fill({end.x + end.w + 4, field.y + 13, 3, field.h - 26}, TEXT);
        if (mode == Mode::Code) middle(std::to_string(typed.size()) + " of 8", field.x + field.w - 20, field.y + 32, SMALL, DIM, Right);

        for (int r = 0; r < (int) rows.size(); r++)
            for (int c = 0; c < (int) rows[r].size(); c++) {
                SDL_Rect key{left + c * (kw + gap), top + r * (kh + gap), kw, kh};
                if (s.button(r * columns + c, key, std::string(1, rows[r][c]), false, LARGE) && typed.size() < max)
                    typed += rows[r][c];
            }
        const int y = top + 4 * (kh + gap);
        const bool space = mode == Mode::Search;
        const int third = (field.w - 2 * gap) / 3, half = (field.w - gap) / 2;
        const int w = space ? third : half;
        bool del = s.button(100, {left, y, w, kh}, "Delete") || s.pressed(X);
        if (space && s.button(101, {left + third + gap, y, third, kh}, "Space") && typed.size() < max) typed += ' ';
        bool done = s.button(102, {left + field.w - w, y, w, kh}, space ? "Search" : "Done", true) || s.pressed(PLUS);
        if (mode == Mode::Code && typed.size() == max && before < max) s.focus = 102;
        s.hints({{A, "A", "Type"}, {X, "X", "Delete"}, {PLUS, "+", space ? "Search" : "Done"}, {B, "B", "Cancel"}});
        bool cancel = s.pressed(B);
        s.end();
        if (cancel) return false;
        if (del && !typed.empty()) typed.pop_back();
        if (done && (!typed.empty() || space)) {
            value = typed;
            return true;
        }
    }
    return false;
}

#ifdef __WIIU__
namespace {
constexpr int CAM_SURFACES = 4;

struct CamState {
    CAMHandle handle = -1;
    CAMSurface surfaces[CAM_SURFACES]{};
    SDL_mutex *lock = nullptr;
    uint8_t *latestY = nullptr;
    bool hasFrame = false;
    bool detached = false;
    bool stopping = false;
    std::atomic<uint32_t> cbCount{0};
    std::atomic<uint32_t> failCount{0};
    std::atomic<int> lastSubmitErr{0};
};
CamState gCam;

void camEventCallback(CAMEventData *ev) {
    if (!ev) return;
    if (ev->eventType == CAMERA_DRC_DETACH) {
        gCam.detached = true;
        return;
    }
    if (ev->eventType != CAMERA_DECODE_DONE) return;
    gCam.cbCount.fetch_add(1);
    void *buf = ev->decode.surfaceBuffer;
    if (!buf) return;
    if (ev->decode.failed) {
        gCam.failCount.fetch_add(1);
    } else if (!gCam.stopping && gCam.lock && gCam.latestY) {
        DCInvalidateRange(buf, CAMERA_YUV_BUFFER_SIZE);
        SDL_LockMutex(gCam.lock);
        const auto *src = static_cast<const uint8_t *>(buf);
        for (int y = 0; y < CAMERA_HEIGHT; y++) {
            std::memcpy(gCam.latestY + y * CAMERA_WIDTH, src + y * CAMERA_PITCH, CAMERA_WIDTH);
        }
        gCam.hasFrame = true;
        SDL_UnlockMutex(gCam.lock);
    }
    if (!gCam.stopping && gCam.handle >= 0) {
        for (auto &s : gCam.surfaces) {
            if (s.surfaceBuffer == buf) {
                DCInvalidateRange(buf, CAMERA_YUV_BUFFER_SIZE);
                CAMError se = CAMSubmitTargetSurface(gCam.handle, &s);
                if (se != CAMERA_ERROR_OK) gCam.lastSubmitErr.store(se);
                break;
            }
        }
    }
}

void rumblePulse() {
    uint8_t pattern[3] = {0xFF, 0xFF, 0x00};
    VPADControlMotor(VPAD_CHAN_0, pattern, 2);
}

bool decodeQrFrame(struct quirc *qr, const uint8_t *frameY, bool flipX, std::string &out) {
    int qw = 0, qh = 0;
    uint8_t *dst = quirc_begin(qr, &qw, &qh);
    if (!dst || qw != CAMERA_WIDTH || qh != CAMERA_HEIGHT) return false;
    if (!flipX) {
        std::memcpy(dst, frameY, CAMERA_WIDTH * CAMERA_HEIGHT);
    } else {
        for (int y = 0; y < CAMERA_HEIGHT; y++) {
            const uint8_t *sr = frameY + y * CAMERA_WIDTH;
            uint8_t *dr = dst + y * CAMERA_WIDTH;
            for (int x = 0; x < CAMERA_WIDTH; x++) dr[x] = sr[CAMERA_WIDTH - 1 - x];
        }
    }
    quirc_end(qr);
    int count = quirc_count(qr);
    for (int i = 0; i < count; i++) {
        struct quirc_code code;
        struct quirc_data data;
        quirc_extract(qr, i, &code);
        if (quirc_decode(&code, &data) == QUIRC_SUCCESS && data.payload_len > 0) {
            out.assign(reinterpret_cast<const char *>(data.payload), data.payload_len);
            return true;
        }
    }
    return false;
}
} // namespace

bool scanQr(const std::string &title, const std::string &hint, std::string &outText) {
    gCam.handle = -1;
    gCam.lock = SDL_CreateMutex();
    gCam.latestY = static_cast<uint8_t *>(std::calloc(CAMERA_WIDTH * CAMERA_HEIGHT, 1));
    gCam.hasFrame = false;
    gCam.detached = false;
    gCam.stopping = false;
    gCam.cbCount.store(0);
    gCam.failCount.store(0);
    gCam.lastSubmitErr.store(0);
    if (!gCam.lock || !gCam.latestY) {
        if (gCam.lock) SDL_DestroyMutex(gCam.lock);
        std::free(gCam.latestY);
        gCam.lock = nullptr;
        gCam.latestY = nullptr;
        message("Camera", "Out of memory starting the GamePad camera.");
        return false;
    }

    CAMSetupInfo setup{};
    setup.streamInfo.type = CAMERA_STREAM_TYPE_1;
    setup.streamInfo.width = CAMERA_WIDTH;
    setup.streamInfo.height = CAMERA_HEIGHT;
    setup.eventHandler = camEventCallback;
    setup.mode.forceDrc = FALSE;
    setup.mode.fps = CAMERA_FPS_15;
    setup.threadAffinity = OS_THREAD_ATTRIB_AFFINITY_ANY;

    int32_t memReq = CAMGetMemReq(&setup.streamInfo);
    if (memReq <= 0) {
        SDL_DestroyMutex(gCam.lock);
        std::free(gCam.latestY);
        gCam.lock = nullptr;
        gCam.latestY = nullptr;
        message("Camera", "Could not query GamePad camera memory.");
        return false;
    }
    void *workMem = MEMAllocFromDefaultHeapEx(memReq, CAMERA_YUV_BUFFER_ALIGNMENT);
    void *surfBufs[CAM_SURFACES]{};
    bool okMem = workMem != nullptr && CAMCheckMemSegmentation(workMem, memReq) == CAMERA_ERROR_OK;
    if (okMem) {
        std::memset(workMem, 0, memReq);
        DCFlushRange(workMem, memReq);
    }
    for (int i = 0; i < CAM_SURFACES && okMem; i++) {
        surfBufs[i] = MEMAllocFromDefaultHeapEx(CAMERA_YUV_BUFFER_SIZE, CAMERA_YUV_BUFFER_ALIGNMENT);
        okMem = surfBufs[i] != nullptr && CAMCheckMemSegmentation(surfBufs[i], CAMERA_YUV_BUFFER_SIZE) == CAMERA_ERROR_OK;
        if (okMem) {
            std::memset(surfBufs[i], 0, CAMERA_YUV_BUFFER_SIZE);
            DCFlushRange(surfBufs[i], CAMERA_YUV_BUFFER_SIZE);
            DCInvalidateRange(surfBufs[i], CAMERA_YUV_BUFFER_SIZE);
        }
    }
    if (!okMem) {
        for (auto *p : surfBufs)
            if (p) MEMFreeToDefaultHeap(p);
        if (workMem) MEMFreeToDefaultHeap(workMem);
        SDL_DestroyMutex(gCam.lock);
        std::free(gCam.latestY);
        gCam.lock = nullptr;
        gCam.latestY = nullptr;
        message("Camera", "Could not allocate memory for the GamePad camera.");
        return false;
    }

    setup.workMem.size = (uint32_t) memReq;
    setup.workMem.pMem = workMem;
    CAMError err = CAMERA_ERROR_OK;
    gCam.handle = CAMInit(0, &setup, &err);
    if (gCam.handle < 0 || err != CAMERA_ERROR_OK) {
        for (auto *p : surfBufs) MEMFreeToDefaultHeap(p);
        MEMFreeToDefaultHeap(workMem);
        SDL_DestroyMutex(gCam.lock);
        std::free(gCam.latestY);
        gCam.lock = nullptr;
        gCam.latestY = nullptr;
        message("Camera", "The GamePad front camera could not be opened (" + std::to_string(err) + ").");
        return false;
    }

    CAMError openErr = CAMOpen(gCam.handle);
    if (openErr != CAMERA_ERROR_OK) {
        CAMExit(gCam.handle);
        gCam.handle = -1;
        for (auto *p : surfBufs) MEMFreeToDefaultHeap(p);
        MEMFreeToDefaultHeap(workMem);
        SDL_DestroyMutex(gCam.lock);
        std::free(gCam.latestY);
        gCam.lock = nullptr;
        gCam.latestY = nullptr;
        message("Camera", "Could not start capturing from the GamePad front camera (" + std::to_string(openErr) + ").");
        return false;
    }

    for (int i = 0; i < CAM_SURFACES; i++) {
        gCam.surfaces[i].surfaceSize = CAMERA_YUV_BUFFER_SIZE;
        gCam.surfaces[i].surfaceBuffer = surfBufs[i];
        gCam.surfaces[i].height = CAMERA_HEIGHT;
        gCam.surfaces[i].width = CAMERA_WIDTH;
        gCam.surfaces[i].pitch = CAMERA_PITCH;
        gCam.surfaces[i].alignment = CAMERA_YUV_BUFFER_ALIGNMENT;
        gCam.surfaces[i].tileMode = 0;
        gCam.surfaces[i].pixelFormat = 0;
        CAMError se = CAMSubmitTargetSurface(gCam.handle, &gCam.surfaces[i]);
        if (se != CAMERA_ERROR_OK) gCam.lastSubmitErr.store(se);
    }

    struct quirc *qr = quirc_new();
    bool qrOk = qr && quirc_resize(qr, CAMERA_WIDTH, CAMERA_HEIGHT) == 0;
    SDL_Texture *previewTex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                                CAMERA_WIDTH, CAMERA_HEIGHT);
    auto *frameY = static_cast<uint8_t *>(std::calloc(CAMERA_WIDTH * CAMERA_HEIGHT, 1));
    auto *pixels = static_cast<uint32_t *>(std::calloc(CAMERA_WIDTH * CAMERA_HEIGHT, 4));
    bool gotAnyFrame = false;

    bool found = false;
    std::string decoded;
    Uint32 foundAt = 0;
    uint32_t frameNum = 0;
    Screen s;

    while (s.begin()) {
        if (gCam.detached) break;
        bool gotNew = false;
        if (frameY && gCam.hasFrame) {
            SDL_LockMutex(gCam.lock);
            std::memcpy(frameY, gCam.latestY, CAMERA_WIDTH * CAMERA_HEIGHT);
            gCam.hasFrame = false;
            SDL_UnlockMutex(gCam.lock);
            gotNew = true;
        }
        if (gotNew && pixels && previewTex) {
            gotAnyFrame = true;
            for (int i = 0; i < CAMERA_WIDTH * CAMERA_HEIGHT; i++) {
                uint32_t v = frameY[i];
                pixels[i] = 0xFF000000u | (v << 16) | (v << 8) | v;
            }
            SDL_UpdateTexture(previewTex, nullptr, pixels, CAMERA_WIDTH * 4);
            if (!found && qrOk) {
                // Alternate normal and mirrored orientation for reliable front-camera reads.
                bool flip = (frameNum++ & 1) != 0;
                if (decodeQrFrame(qr, frameY, flip, decoded) || decodeQrFrame(qr, frameY, !flip, decoded)) {
                    found = true;
                    foundAt = SDL_GetTicks();
                    rumblePulse();
                }
            }
        }

        s.title(title);
        text(hint, W / 2, HEADER + 14, SMALL, DIM, Center, W - 96, true);
        SDL_Rect box{(W - 560) / 2, 166, 560, 420};
        fill(grow(box, 6), found ? GOOD : ACCENT, 16);
        fill(box, DARK, 12);
        if (previewTex && gotAnyFrame) {
            SDL_RenderCopyEx(renderer, previewTex, nullptr, &box, 0.0, nullptr, SDL_FLIP_HORIZONTAL);
        } else {
            middle("Starting camera...", box.x + box.w / 2, box.y + box.h / 2 - 14, NORMAL, DIM, Center);
            std::string diag = "cb=" + std::to_string(gCam.cbCount.load()) +
                               " fail=" + std::to_string(gCam.failCount.load()) +
                               " err=" + std::to_string(gCam.lastSubmitErr.load());
            middle(diag, box.x + box.w / 2, box.y + box.h / 2 + 24, SMALL, DIM, Center);
        }

        // Targeting corner brackets
        const int g = 180, rx = box.x + (box.w - g) / 2, ry = box.y + (box.h - g) / 2, b = 32, t = 5;
        SDL_Color rc = found ? GOOD : ACCENT;
        fill({rx, ry, b, t}, rc);
        fill({rx, ry, t, b}, rc);
        fill({rx + g - b, ry, b, t}, rc);
        fill({rx + g - t, ry, t, b}, rc);
        fill({rx, ry + g - t, b, t}, rc);
        fill({rx, ry + g - b, t, b}, rc);
        fill({rx + g - b, ry + g - t, b, t}, rc);
        fill({rx + g - t, ry + g - b, t, b}, rc);

        middle(found ? "QR code detected!" : "Hold the QR code in front of the GamePad camera", W / 2, 616,
               NORMAL, found ? GOOD : TEXT, Center);
        s.hints({{B, "B", "Cancel"}});
        bool cancel = s.pressed(B);
        s.end();

        if (found && SDL_GetTicks() - foundAt > 350) break;
        if (cancel) break;
    }

    VPADStopMotor(VPAD_CHAN_0);
    gCam.stopping = true;
    CAMClose(gCam.handle);
    SDL_Delay(50);
    CAMExit(gCam.handle);
    gCam.handle = -1;
    if (previewTex) SDL_DestroyTexture(previewTex);
    if (qr) quirc_destroy(qr);
    std::free(frameY);
    std::free(pixels);
    for (auto *p : surfBufs) MEMFreeToDefaultHeap(p);
    MEMFreeToDefaultHeap(workMem);
    SDL_DestroyMutex(gCam.lock);
    std::free(gCam.latestY);
    gCam.lock = nullptr;
    gCam.latestY = nullptr;

    if (found) {
        outText = decoded;
        return true;
    }
    return false;
}
#else
bool scanQr(const std::string &, const std::string &, std::string &) { return false; }
#endif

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
            if (s.item(i, r, true)) out.index = i;
            if (y > H || y + row < 0) continue;
            bool on = s.focus == i;
            if (on) fill(grow(r, 5), ACCENT, 21);
            fill(r, on ? RAISED : PANEL, 16);
            SDL_Color tone = c.tone == Choice::Good ? GOOD : c.tone == Choice::Bad ? BAD : DIM;
            const bool two = !c.detail.empty();
            middle(c.title, r.x + 32, r.y + (two ? 32 : row / 2), LARGE, TEXT, Left, r.w - 64);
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
        if (tab != NoTab) hints.push_back({R, "L R", "Switch page"});
        if (tab == DownloadsTab) hints.push_back({Y, "Y", "Refresh"});
        if (!items.empty()) hints.push_back({A, "A", "Select"});
        if (tab == NoTab) hints.push_back({B, "B", "Back"});
        s.hints(hints);
        if (in.held || in.touching || std::abs(in.fling) > 0.5f) quiet = SDL_GetTicks();
        out.refresh = tab == DownloadsTab && (s.pressed(Y) || (moving && SDL_GetTicks() - quiet > 4000));
        out.focus = s.focus;
        bool back = tab == NoTab && s.pressed(B);
        s.end();
        if (out.index >= 0 || out.tab != NoTab || out.refresh || back) return out;
    }
    return {};
}

static std::string regionName(const std::string &id) {
    if (id.size() < 4) return "";
    switch (id[3]) {
    case 'E': return "USA";
    case 'N': return "USA";
    case 'P': return "Europe";
    case 'X': case 'Y': case 'Z': case 'D': case 'F': case 'S': case 'I': case 'H': case 'U': return "Europe";
    case 'J': return "Japan";
    case 'K': case 'Q': case 'T': return "Korea";
    default: return "";
    }
}

Result library(const std::vector<Game> &games, LibraryState &state) {
    const int columns = 6, coverW = 160, coverH = 224, cellW = 196, cellH = 290, left = (W - columns * cellW) / 2;
    while (alive) {
        std::vector<int> shown;
        std::string wanted = lower(state.search);
        for (int i = 0; i < (int) games.size(); i++) {
            const std::string favKey = games[i].id.empty() ? games[i].key : games[i].id;
            if (state.favoritesOnly && state.favorites.find(favKey) == state.favorites.end()) continue;
            if (state.hideInstalled && !games[i].id.empty() && state.installed.find(games[i].id) != state.installed.end())
                continue;
            auto genres = split(games[i].genre);
            if (!state.genre.empty() && std::find(genres.begin(), genres.end(), state.genre) == genres.end()) continue;
            if (!state.region.empty() && regionName(games[i].id) != state.region) continue;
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
                    drawCover(g.id, g.title, cover);
                    middle(g.title, cover.x + cover.w / 2, top + n / columns * cellH + coverH + 32, SMALL, on ? TEXT : DIM, Center,
                           cellW - 12);
                }
            s.endScroll();
            if (first) s.reveal(true);
            if (games.empty())
                text("No games yet.\nAdd your disc dumps on the WiiBeam page in Home Assistant.", W / 2, 290, LARGE, DIM, Center, 900, true);
            else if (shown.empty())
                text("No games match.", W / 2, 320, LARGE, DIM, Center);

            out.tab = tabBar(s, LibraryTab);
            std::string filter;
            if (state.favoritesOnly) filter = "Favorites";
            if (!state.search.empty()) filter += (filter.empty() ? "" : ", ") + std::string("\"") + state.search + "\"";
            if (!state.genre.empty()) filter += (filter.empty() ? "" : ", ") + state.genre;
            if (!state.region.empty()) filter += (filter.empty() ? "" : ", ") + state.region;
            std::string count = std::to_string(shown.size()) + (shown.size() == 1 ? " game" : " games");
            middle(filter.empty() ? count : filter + ": " + count, W - 40, HEADER / 2, SMALL, filter.empty() ? DIM : ACCENT, Right, 560);

            std::vector<Hint> hints{{R, "L R", "Switch page"}};
            if (!filter.empty()) hints.push_back({B, "B", "Show all"});
            hints.push_back({MINUS, "-", "Region"});
            hints.push_back({X, "X", "Genre"});
            hints.push_back({Y, "Y", "Search"});
            hints.push_back({A, "A", "Select"});
            s.hints(hints);
            search = s.pressed(Y);
            genre = s.pressed(X);
            region = s.pressed(MINUS);
            clear = s.pressed(B) && !filter.empty();
            for (int step : {s.pressed(ZL) ? -2 * columns : 0, s.pressed(ZR) ? 2 * columns : 0})
                if (step && !shown.empty()) {
                    s.focus = std::clamp(s.focus + step, 0, (int) shown.size() - 1);
                    s.reveal();
                }
            if (s.focus >= 0 && s.focus < (int) shown.size()) state.focusKey = games[shown[s.focus]].key;
            s.end();
            if (out.index >= 0 || out.tab != NoTab) return out;
        }
        if (clear) state.search.clear(), state.genre.clear(), state.region.clear(), state.favoritesOnly = false;
        if (search) keyboard("Search", "Part of a game's title or ID. Leave it empty to show every game.", state.search, 40, Mode::Search);
        if (region) {
            std::set<std::string> names;
            for (auto &g : games) {
                std::string reg = regionName(g.id);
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
            std::set<std::string> names;
            for (auto &g : games)
                for (auto &n : split(g.genre)) names.insert(n);
            std::vector<Choice> choices{{"All genres"}, {state.favoritesOnly ? "Favorites (active)" : "Favorites only"}};
            int at = state.favoritesOnly ? 1 : 0;
            for (auto &n : names) {
                if (!state.favoritesOnly && n == state.genre) at = (int) choices.size();
                choices.push_back({(char) SDL_toupper(n[0]) + n.substr(1)});
            }
            int pick = list("Filter", choices, at).index;
            if (pick == 0) state.genre.clear(), state.favoritesOnly = false;
            if (pick == 1) state.favoritesOnly = !state.favoritesOnly, state.genre.clear();
            if (pick > 1) state.genre = *std::next(names.begin(), pick - 2), state.favoritesOnly = false;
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
                        const std::string &players, const std::string &synopsis,
                        const std::string &versionLabel, int variantCount) {
    Screen s;
    int mode = std::clamp(start, 0, std::max(0, (int) modes.size() - 1));
    s.focus = 100; // primary action button

    std::string cleanSyn = synopsis;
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
    if (std::string reg = regionName(game.id); !reg.empty()) badges.push_back(reg);
    if (!game.id.empty()) badges.push_back(game.id);
    if (!game.format.empty()) {
        std::string fmt = lower(game.format);
        if (fmt != "zip") {
            for (char &c : fmt) c = (char) SDL_toupper(c);
            badges.push_back(fmt);
        }
    }
    if (game.size > 0) badges.push_back(sizeText(game.size));
    if (!players.empty()) badges.push_back(players + "P");
    if (isInstalled) badges.push_back("Installed");

    double synScroll = 0;

    while (s.begin()) {
        s.title(game.title);

        // Left card: cover art + clean pill badges
        SDL_Rect card{44, 112, 336, 524};
        fill(card, PANEL, 20);
        SDL_Rect coverRect{card.x + (card.w - 252) / 2, card.y + 22, 252, 353};
        fill(grow(coverRect, 4), RAISED, 12);
        drawCover(game.id, game.title, coverRect, LARGE);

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
                SDL_Color tc = b == "Installed" ? GOOD : (b == regionName(game.id) ? ACCENT : TEXT);
                int w = 0;
                drawPill(px, py, b, RAISED, tc, w);
                px += w + 8;
            }
            py += 42;
        }

        // Right unified card: Details (scrollable synopsis) + sleek selector rows + primary actions
        SDL_Rect mainCard{404, 112, 832, 524};
        fill(mainCard, PANEL, 20);

        text("Details", mainCard.x + 30, mainCard.y + 20, LARGE);
        if (sdFreeBytes != UINT64_MAX) {
            int pw = 0;
            std::string sdTxt = "SD free: " + sizeText(sdFreeBytes);
            int sw = textWidth(sdTxt, SMALL) + 24;
            drawPill(mainCard.x + mainCard.w - 30 - sw, mainCard.y + 20, sdTxt, BAR, DIM, pw);
        }
        fill({mainCard.x + 30, mainCard.y + 64, mainCard.w - 60, 2}, RAISED);

        // Genre + players subtitle
        int iy = mainCard.y + 78;
        std::string metaLine;
        if (!game.genre.empty()) metaLine = game.genre;
        if (!players.empty()) metaLine += (metaLine.empty() ? "" : "  ·  ") + players + " player" + (players == "1" ? "" : "s");
        if (!metaLine.empty()) {
            SDL_Rect gRect = text(metaLine, mainCard.x + 30, iy, NORMAL, TEXT, Left, mainCard.w - 60, true);
            iy = gRect.y + gRect.h + 12;
        }

        // Selector rows reserve height at the bottom of the card
        const bool hasVersions = variantCount > 1 && !versionLabel.empty();
        const int selRowH = 50, selGap = 10;
        const int bottomControlsH = 74 + selRowH + selGap + (hasVersions ? (selRowH + selGap) : 0) + 18;
        const int synBottom = mainCard.y + mainCard.h - bottomControlsH;

        // Scrollable synopsis region with subtle vertical scrollbar
        SDL_Rect synArea{mainCard.x + 30, iy, mainCard.w - 76, std::max(40, synBottom - iy)};
        std::string synToShow = !cleanSyn.empty() ? cleanSyn
                              : (metaLine.empty() ? "Ready to download and install to your Wii U Menu." : "");
        if (!synToShow.empty()) {
            const Label &synLbl = label(synToShow, SMALL, DIM, synArea.w, true);
            int maxScroll = std::max(0, synLbl.h - synArea.h);
            SDL_Point startPt{in.startX, in.startY};
            if (maxScroll > 0 && in.dy && SDL_PointInRect(&startPt, &synArea)) {
                synScroll -= in.dy;
            }
            if (maxScroll > 0) {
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

        // Subtle divider above selector controls
        int cy = synBottom + 8;
        fill({mainCard.x + 30, cy, mainCard.w - 60, 2}, RAISED);
        cy += 14;

        // Compact dropdown-style selector helper
        auto selectorRow = [&](int id, const std::string &lbl, const std::string &val, SDL_Color valColor) -> bool {
            SDL_Rect r{mainCard.x + 30, cy, mainCard.w - 60, selRowH};
            bool hit = s.item(id, r);
            if (s.focus == id) fill(grow(r, 3), ACCENT, 14);
            fill(r, s.focus == id ? RAISED : BAR, 12);
            middle(lbl, r.x + 20, r.y + r.h / 2, SMALL, DIM, Left);
            int valMaxW = r.w - 220;
            middle(val + "  ▾", r.x + r.w - 20, r.y + r.h / 2, NORMAL, valColor, Right, valMaxW);
            cy += selRowH + selGap;
            return hit;
        };

        bool modeHit = selectorRow(97, "Controller", modes.empty() ? "Default" : shortMode(modes[mode]), TEXT);
        bool verHit = false;
        if (hasVersions) {
            verHit = selectorRow(98, "Version (" + std::to_string(variantCount) + ")", versionLabel, ACCENT);
        }

        // Bottom primary action bar
        SDL_Rect favBtn{mainCard.x + 30, mainCard.y + mainCard.h - 74, 210, 56};
        SDL_Rect goBtn{mainCard.x + 254, mainCard.y + mainCard.h - 74, mainCard.w - 284, 56};
        bool favHit = s.button(99, favBtn, isFavorite ? "Favorited" : "Favorite", false, NORMAL) || s.pressed(X);
        bool go = s.button(100, goBtn, "Prepare and install", true, LARGE) || s.pressed(PLUS);

        std::vector<Hint> hints{{PLUS, "+", "Install"}};
        if (hasVersions) hints.push_back({Y, "Y", "Version"});
        hints.push_back({X, "X", isFavorite ? "Unfavorite" : "Favorite"});
        hints.push_back({A, "A", "Select"});
        hints.push_back({B, "B", "Back"});
        s.hints(hints);

        if (hasVersions && s.pressed(Y)) verHit = true;
        bool back = s.pressed(B);
        s.end();
        if (modeHit) return {-1, false, false, true};
        if (verHit) return {-1, false, true, false};
        if (favHit) return {-1, true, false, false};
        if (back) return {-1, false, false, false};
        if (go) return {mode, false, false, false};
    }
    return {-1, false, false, false};
}

void drawStepBar(int cx, int y, int width, int activeStep) {
    static const char *STEPS[] = {"Download", "Convert", "Pack", "Transfer", "Install"};
    constexpr int N = 5;
    int span = width - 100;
    int startX = cx - span / 2;
    int stepW = span / (N - 1);
    for (int i = 0; i < N - 1; i++) {
        SDL_Color lineCol = (i < activeStep) ? GOOD : TRACK;
        fill({startX + i * stepW, y - 2, stepW, 4}, lineCol, 2);
    }
    for (int i = 0; i < N; i++) {
        int dx = startX + i * stepW;
        if (i < activeStep) {
            fill({dx - 8, y - 8, 16, 16}, GOOD, 8);
        } else if (i == activeStep) {
            fill({dx - 13, y - 13, 26, 26}, {ACCENT.r, ACCENT.g, ACCENT.b, 80}, 13);
            fill({dx - 8, y - 8, 16, 16}, ACCENT, 8);
        } else {
            fill({dx - 7, y - 7, 14, 14}, TRACK, 7);
        }
        SDL_Color tc = i < activeStep ? GOOD : (i == activeStep ? TEXT : DIM);
        middle(STEPS[i], dx, y + 26, SMALL, tc, Center);
    }
}

void report(const std::string &text, uint64_t done, uint64_t total, int step) {
    SDL_LockMutex(job.lock);
    job.text = text;
    job.done = done;
    job.total = total;
    job.step = step;
    SDL_UnlockMutex(job.lock);
}

bool cancelled() { return job.cancel; }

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

void work(const std::string &title, const std::function<void()> &action, const std::string &stopLabel, const std::string &coverId) {
    job.cancel = !alive;
    job.finished = false;
    job.error = nullptr;
    job.action = &action;
    report("", 0, 0, -1);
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
        if (screenOff) {
            // Wake the GamePad LCD on any button press or tap (consume the wake input).
            if (in.pressed || in.tap) {
                screenOff = false;
                setGamepadScreen(true);
            }
            s.end();
            continue;
        }
        SDL_LockMutex(job.lock);
        std::string body = job.text;
        uint64_t done = job.done, total = job.total;
        int activeStep = job.step;
        SDL_UnlockMutex(job.lock);
        s.title(title);
        int x = W / 2, width = 900;
        if (!coverId.empty()) {
            SDL_Rect cr{56, 136, 260, 364};
            fill(grow(cr, 18), PANEL, 20);
            fill(grow(cr, 4), RAISED, 12);
            drawCover(coverId, "", cr);
            SDL_Rect pCard{376, 118, 860, 446};
            fill(pCard, PANEL, 20);
            x = pCard.x + pCard.w / 2;
            width = pCard.w - 84;
        }
        static const char *STEP_NAMES[] = {"Step 1 of 5 · Downloading game",
                                           "Step 2 of 5 · Converting disc",
                                           "Step 3 of 5 · Packing channel",
                                           "Step 4 of 5 · Transferring to Wii U",
                                           "Step 5 of 5 · Installing to console"};
        int barY = activeStep >= 0 ? 334 : 292;
        if (activeStep >= 0 && activeStep < 5) {
            drawStepBar(x, 196, width, activeStep);
            middle(STEP_NAMES[activeStep], x, 266, SMALL, ACCENT, Center, width);
        }
        if (total) {
            uint64_t pctVal = std::min(done, total) * 100 / total;
            bar({x - width / 2, barY, width, 18}, (double) done / (double) total);
            middle(std::to_string(pctVal) + "%", x + width / 2, barY - 22, NORMAL, TEXT, Right);
        } else {
            spinner(x, barY - 12);
        }
        TTF_SetFontWrappedAlign(fonts[NORMAL], TTF_WRAPPED_ALIGN_CENTER);
        text(body.empty() ? "Contacting your server..." : body, x, barY + 46, NORMAL, DIM, Center, width, true);
        TTF_SetFontWrappedAlign(fonts[NORMAL], TTF_WRAPPED_ALIGN_LEFT);
        if (job.cancel) {
            middle("One moment...", x, 590, NORMAL, TEXT, Center);
            s.hints({});
        } else {
            std::vector<Hint> hints;
            if (activeStep >= 0 && job.shutdownFlag) {
                bool on = *job.shutdownFlag;
                hints.push_back({X, "X", on ? "Auto-off: On" : "Auto-off: Off"});
                hints.push_back({Y, "Y", "Screen off"});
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
    if (screenOff) setGamepadScreen(true);
    SDL_WaitThread(thread, nullptr);
    if (job.error) std::rethrow_exception(job.error);
}
} // namespace ui
