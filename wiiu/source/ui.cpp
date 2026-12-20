#include "ui.h"
#include <algorithm>
#include <coreinit/cache.h>
#include <coreinit/foreground.h>
#include <coreinit/memfrmheap.h>
#include <coreinit/memheap.h>
#include <coreinit/screen.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <proc_ui/procui.h>
#include <vpad/input.h>
#include <whb/proc.h>

namespace {
constexpr uint32_t TAG = 0x57424D31;
constexpr uint32_t BACKGROUND = 0x10283C00;
void *tvBuffer, *drcBuffer;
uint32_t tvSize, drcSize;
bool alive = true;

uint32_t acquire(void *) {
    MEMHeapHandle heap = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1);
    MEMRecordStateForFrmHeap(heap, TAG);
    tvBuffer = MEMAllocFromFrmHeapEx(heap, tvSize, 0x100);
    drcBuffer = MEMAllocFromFrmHeapEx(heap, drcSize, 0x100);
    if (tvBuffer && drcBuffer) {
        OSScreenSetBufferEx(SCREEN_TV, tvBuffer);
        OSScreenSetBufferEx(SCREEN_DRC, drcBuffer);
    }
    return 0;
}

uint32_t release(void *) {
    MEMFreeByStateToFrmHeap(MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM1), TAG);
    tvBuffer = drcBuffer = nullptr;
    return 0;
}

void put(int row, const std::string &text) {
    // The console font only has ASCII; replace each other character with one '?'.
    std::string s;
    for (unsigned char c : text) {
        if (c >= 0x20 && c < 0x7F) s += (char) c;
        else if (c >= 0xC0) s += '?';
    }
    s.resize(std::min<size_t>(s.size(), ui::COLS));
    OSScreenPutFontEx(SCREEN_TV, 4, row + 3, s.c_str());
    OSScreenPutFontEx(SCREEN_DRC, 0, row, s.c_str());
}
} // namespace

namespace ui {
void init() {
    WHBProcInit();
    OSScreenInit();
    tvSize = OSScreenGetBufferSizeEx(SCREEN_TV);
    drcSize = OSScreenGetBufferSizeEx(SCREEN_DRC);
    acquire(nullptr);
    OSScreenEnableEx(SCREEN_TV, TRUE);
    OSScreenEnableEx(SCREEN_DRC, TRUE);
    ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, acquire, nullptr, 100);
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, release, nullptr, 100);
}

void shutdown() {
    if (tvBuffer) {
        OSScreenShutdown();
        release(nullptr);
    }
    WHBProcShutdown();
}

bool running() {
    if (alive) alive = WHBProcIsRunning();
    return alive;
}

void allowHome(bool on) { OSEnableHomeButtonMenu(on); }

uint32_t show(const std::string &title, const Lines &body, const std::string &footer) {
    if (!running()) return 0;
    if (tvBuffer && drcBuffer) {
        OSScreenClearBufferEx(SCREEN_TV, BACKGROUND);
        OSScreenClearBufferEx(SCREEN_DRC, BACKGROUND);
        put(0, "WiiBeam  |  " + title);
        put(1, std::string(COLS, '-'));
        for (size_t i = 0; i < body.size() && i < ROWS - 4; i++) put(2 + i, body[i]);
        put(ROWS - 1, footer);
        DCFlushRange(tvBuffer, tvSize);
        DCFlushRange(drcBuffer, drcSize);
        OSScreenFlipBuffersEx(SCREEN_TV);
        OSScreenFlipBuffersEx(SCREEN_DRC);
    }
    OSSleepTicks(OSMillisecondsToTicks(16));
    VPADStatus pad{};
    VPADReadError error;
    VPADRead(VPAD_CHAN_0, &pad, 1, &error);
    if (error != VPAD_READ_SUCCESS) return 0;

    // Repeat a held direction so long lists stay quick to move through.
    static int held = 0;
    constexpr uint32_t DIRS = VPAD_BUTTON_UP | VPAD_BUTTON_DOWN | VPAD_BUTTON_LEFT | VPAD_BUTTON_RIGHT;
    held = (pad.hold & DIRS) ? held + 1 : 0;
    return pad.trigger | (held > 20 && held % 4 == 0 ? pad.hold & DIRS : 0);
}

Lines wrap(const std::string &text) {
    Lines out;
    std::string line, word;
    auto flushWord = [&] {
        if (!line.empty() && line.size() + 1 + word.size() > COLS) {
            out.push_back(line);
            line.clear();
        }
        if (!word.empty()) line += (line.empty() ? "" : " ") + word;
        word.clear();
    };
    for (char c : text + "\n") {
        if (c == ' ' || c == '\n') {
            flushWord();
            if (c == '\n') {
                out.push_back(line);
                line.clear();
            }
        } else {
            word += c;
        }
    }
    return out;
}

void message(const std::string &title, const std::string &text) {
    while (running())
        if (show(title, wrap(text), "A: OK") & (VPAD_BUTTON_A | VPAD_BUTTON_B)) return;
}

bool confirm(const std::string &title, const std::string &text, const std::string &yes) {
    while (running()) {
        uint32_t b = show(title, wrap(text), "A: " + yes + "    B: Cancel");
        if (b & VPAD_BUTTON_A) return true;
        if (b & VPAD_BUTTON_B) return false;
    }
    return false;
}

int menu(const std::string &title, const Lines &items, int start, const std::string &back) {
    constexpr int PAGE = ROWS - 5;
    const int n = (int) items.size();
    if (!n) return -1;
    int at = std::clamp(start, 0, n - 1);
    while (running()) {
        Lines body;
        const int top = at / PAGE * PAGE;
        for (int i = top; i < n && i < top + PAGE; i++) body.push_back((i == at ? "> " : "  ") + items[i]);
        std::string foot = "A: Select";
        if (!back.empty()) foot += "    B: " + back;
        if (n > PAGE) foot += "    L/R: Page    " + std::to_string(at + 1) + " of " + std::to_string(n);
        uint32_t b = show(title, body, foot);
        if (b & VPAD_BUTTON_UP) at = (at + n - 1) % n;
        if (b & VPAD_BUTTON_DOWN) at = (at + 1) % n;
        if (b & (VPAD_BUTTON_L | VPAD_BUTTON_LEFT)) at = std::max(0, at - PAGE);
        if (b & (VPAD_BUTTON_R | VPAD_BUTTON_RIGHT)) at = std::min(n - 1, at + PAGE);
        if (b & VPAD_BUTTON_A) return at;
        if ((b & VPAD_BUTTON_B) && !back.empty()) return -1;
    }
    return -1;
}

bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max) {
    static const Lines KEYS = {"1234567890", "abcdefghij", "klmnopqrst", "uvwxyz.-:/"};
    int x = 0, y = 0;
    std::string text = value;
    while (running()) {
        Lines body = wrap(hint);
        std::string shown = text + "_";
        if (shown.size() > COLS) shown = shown.substr(shown.size() - COLS);
        body.push_back("");
        body.push_back(shown);
        body.push_back("");
        for (int r = 0; r < (int) KEYS.size(); r++) {
            std::string line = "   ";
            for (int c = 0; c < (int) KEYS[r].size(); c++) {
                bool on = r == y && c == x;
                line += on ? "[" : " ";
                line += KEYS[r][c];
                line += on ? "]" : " ";
            }
            body.push_back(line);
        }
        uint32_t b = show(title, body, "A: Type    X: Delete    +: Done    B: Cancel");
        if (b & VPAD_BUTTON_UP) y = (y + 3) % 4;
        if (b & VPAD_BUTTON_DOWN) y = (y + 1) % 4;
        if (b & VPAD_BUTTON_LEFT) x = (x + 9) % 10;
        if (b & VPAD_BUTTON_RIGHT) x = (x + 1) % 10;
        if ((b & VPAD_BUTTON_A) && text.size() < max) text += KEYS[y][x];
        if ((b & VPAD_BUTTON_X) && !text.empty()) text.pop_back();
        if (b & VPAD_BUTTON_B) return false;
        if ((b & VPAD_BUTTON_PLUS) && !text.empty()) {
            value = text;
            return true;
        }
    }
    return false;
}

bool progress(const std::string &title, const std::string &text, uint64_t done, uint64_t total, bool canCancel) {
    Lines body = wrap(text);
    if (total) {
        int filled = (int) (std::min(done, total) * 50 / total);
        body.push_back("");
        body.push_back("[" + std::string(filled, '#') + std::string(50 - filled, '.') + "] " +
                       std::to_string(std::min(done, total) * 100 / total) + "%");
    }
    uint32_t b = show(title, body, canCancel ? "B: Stop" : "Do not turn off the console");
    return alive && !(canCancel && (b & VPAD_BUTTON_B));
}
} // namespace ui
