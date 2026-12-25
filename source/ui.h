#pragma once
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

// Graphical interface, the same picture on the TV and the GamePad. Every screen works with the touch screen
// and with the buttons of a GamePad, Pro Controller, Classic Controller or Wii Remote.
struct SDL_Surface;

namespace ui {
void init();
// Frees the screen and hands it back to the system (SDL_Quit, which shuts down ProcUI). Waits at most a second for
// the cover threads. Returns false if one was still busy and had to be left running.
bool shutdown();
bool running();          // false once the app has to close
void allowHome(bool on); // the HOME Menu is blocked during transfers and installs

void message(const std::string &title, const std::string &text, const std::string &button = "OK");
bool confirm(const std::string &title, const std::string &text, const std::string &yes = "Continue");

// A full-screen on-screen keyboard. `done` is the confirm button's label. With `fullCharset` the user can reach
// uppercase letters and symbols (needed for an email or password); `password` hides what is typed.
bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max,
              const std::string &done = "Search", bool password = false, bool fullCharset = false);

struct Choice {
    std::string title, detail = {};
    int percent = -1; // 0-100 shows a progress bar
    enum Tone { Normal, Good, Bad } tone = Normal;
    int toggle = -1; // -1 = none, 0 = Off switch, 1 = On switch
};

// The main pages share a tab bar. Other lists have none.
enum Tab { NoTab = -1, GamesTab, WiiUTab, InstalledTab, QueueTab, SettingsTab };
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
    std::string region; // set for online games; local games derive it from the id
    std::string cover;  // optional cover-art key; defaults to id (used for Wii U "wiiu-<GameTDB id>" box art)
    bool demo = false;  // a demo/trial/beta/event-preview title, hidden by the "Hide demos" filter
    bool app = false;   // a non-game app (streaming, channel, utility), hidden by the "Hide apps" filter
    bool vc = false;    // a Virtual Console title (NES/SNES/N64/GBA/DS/Wii VC)
};
struct LibraryState { // remembered between visits
    std::string search, genre, region, focusKey;
    bool favoritesOnly = false;
    bool hideInstalled = false;
    bool hideDemos = true; // demos, trials and event previews are hidden until the user chooses to show them
    bool hideApps = true;  // non-game apps (streaming/media/utilities) are hidden until the user chooses to show them
    bool hideVC = false;   // Virtual Console titles shown by default; toggleable in Filter / Settings
    bool hideOversized = false; // hide Wii games >= 4 GB that cannot fit as a single file on FAT32 SD
    std::set<std::string> favorites;
    std::set<std::string> installed;
};
struct GamePageResult {
    int mode = -1; // chosen mode, or -1 if backed out
    bool favoriteToggled = false;
    bool modePickerRequested = false;
    bool variantPickerRequested = false;
    bool queueToggled = false;
};
Result library(const std::vector<Game> &games, LibraryState &state, Tab tab = GamesTab, const std::string &emptyText = "");
// `remote` turns the primary action into a download. `variant`, when set, adds a Version row for picking a release.
GamePageResult gamePage(const Game &game, const std::vector<std::string> &modes, int start,
                        bool isFavorite, bool isInstalled, uint64_t sdFreeBytes,
                        const std::string &players = "", const std::string &synopsis = "",
                        bool remote = false, const std::string &variant = "", bool inQueue = false);

// Covers are fetched on their own thread. The source returns PNG data, or nothing if there is no cover.
void setCoverSource(std::function<std::string(const std::string &gameId)> source);
// Decode an already-cached cover image into the UI texture queue (safe from a background thread; never blocks on I/O).
void preloadCover(const std::string &gameId, const std::string &data);

// Text as a picture, for the boot screens. Only call this from the main thread. The caller frees it.
SDL_Surface *textImage(const std::string &s, int width);

bool stopCovers(uint32_t limitMs = 1000); // false if a thread was left running

// Draw an immediate loading screen (used during app startup before the main UI loop begins).
void splash(const std::string &status = "Loading...");
// Run a startup step on a background thread while keeping the splash spinner animating smoothly.
void splashRun(const std::string &status, const std::function<void()> &action);
// Minimalist full-screen launch screen with a fluid progress bar (pass 0..100 via report).
void launchScreen(const std::string &subtitle, const std::function<void()> &action);

// Run something slow on a second thread while the screen stays responsive. Exceptions come back to the caller.
// A progress screen appears if it takes more than a moment. An empty stopLabel means it cannot be stopped.
void work(const std::string &title, const std::function<void()> &action, const std::string &stopLabel = "Stop",
          const std::string &coverId = "");
struct ProgressDetails {
    std::string heading; // game title shown at the top of the card
    std::string stage;   // e.g. "Downloading", "Extracting", "Converting"
    std::string amount;  // e.g. "1.2 GB / 3.6 GB"
    std::string speed;   // e.g. "2.4 MB/s"
    std::string eta;     // e.g. "16m 40s"
};
void report(const std::string &text, uint64_t done = 0, uint64_t total = 0, int step = -1); // called from inside work
void reportProgress(const ProgressDetails &details, uint64_t done = 0, uint64_t total = 0, int step = -1);
bool cancelled();                                                                          // called from inside work
// Optional hook so the downloading window can toggle "Turn off when done" right in place.
void setQueueCount(size_t count);
void setArtworkProgress(int done, int total); // 0,0 hides the slim top progress bar
bool workActive();                            // true while ui::work() is running a foreground task
void setShutdownToggle(bool *flag, std::function<void()> onChange = nullptr);
} // namespace ui
