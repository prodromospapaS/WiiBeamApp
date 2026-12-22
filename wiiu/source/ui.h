#pragma once
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

// Graphical interface, the same picture on the TV and the GamePad. Every screen works with the touch screen
// and with the buttons of a GamePad, Pro Controller, Classic Controller or Wii Remote.
namespace ui {
void init();
void shutdown();
bool running();          // false once the app has to close
void allowHome(bool on); // the HOME Menu is blocked during transfers and installs

void message(const std::string &title, const std::string &text, const std::string &button = "OK");
bool confirm(const std::string &title, const std::string &text, const std::string &yes = "Continue");

enum class Mode { Address, Code, Search };
bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max, Mode mode);
// Auto-detects a QR code using the GamePad front camera and vibrates when found.
bool scanQr(const std::string &title, const std::string &hint, std::string &outText);

struct Choice {
    std::string title, detail = {};
    int percent = -1; // 0-100 shows a progress bar
    enum Tone { Normal, Good, Bad } tone = Normal;
};

// The three main pages share a tab bar. Other lists have none.
enum Tab { NoTab = -1, LibraryTab, DownloadsTab, SettingsTab };
struct Result {
    int index = -1;  // chosen item, or -1
    int tab = NoTab; // the user switched to this tab
    bool refresh = false;
    int focus = 0; // where the list was, to open it there again
};
Result list(const std::string &title, const std::vector<Choice> &items, int start = 0, Tab tab = NoTab,
            const std::string &empty = "");

struct Game {
    std::string key, id, title, genre, format;
    uint64_t size = 0;
};
struct LibraryState { // remembered between visits
    std::string search, genre, region, focusKey;
    bool favoritesOnly = false;
    bool hideInstalled = false;
    std::set<std::string> favorites;
    std::set<std::string> installed;
};
struct GamePageResult {
    int mode = -1; // chosen mode, or -1 if backed out
    bool favoriteToggled = false;
    bool versionToggled = false;
    bool modePickerRequested = false;
};
Result library(const std::vector<Game> &games, LibraryState &state);
GamePageResult gamePage(const Game &game, const std::vector<std::string> &modes, int start,
                        bool isFavorite, bool isInstalled, uint64_t sdFreeBytes,
                        const std::string &players = "", const std::string &synopsis = "",
                        const std::string &versionLabel = "", int variantCount = 1);

// Covers are fetched on their own thread. The source returns PNG data, or nothing if there is no cover.
void setCoverSource(std::function<std::string(const std::string &gameId)> source);

void stopCovers(); // before the network is shut down

// Run something slow on a second thread while the screen stays responsive. Exceptions come back to the caller.
// A progress screen appears if it takes more than a moment. An empty stopLabel means it cannot be stopped.
void work(const std::string &title, const std::function<void()> &action, const std::string &stopLabel = "Stop",
          const std::string &coverId = "");
void report(const std::string &text, uint64_t done = 0, uint64_t total = 0, int step = -1); // called from inside work
bool cancelled();                                                                          // called from inside work
// Optional hook so the downloading window can toggle "Turn off when done" right in place.
void setShutdownToggle(bool *flag, std::function<void()> onChange = nullptr);
} // namespace ui
