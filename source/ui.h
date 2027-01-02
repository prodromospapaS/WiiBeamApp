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
bool confirm(const std::string &title, const std::string &text, const std::string &yes = "Continue",
             const std::string &no = "Cancel");

// A full-screen on-screen keyboard. `done` is the confirm button's label. With `fullCharset` the user can reach
// uppercase letters and symbols (needed for an email or password); `password` hides what is typed.
bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max,
              const std::string &done = "Search", bool password = false, bool fullCharset = false);

struct Choice {
    std::string title, detail = {};
    int percent = -1; // 0-100 shows a progress bar
    enum Tone { Normal, Good, Bad } tone = Normal;
    int toggle = -1; // -1 = none, 0 = Off switch, 1 = On switch
    bool indent = false; // draws as an indented sub-item under the previous row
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
    bool installed = false; // hidden by "Hide installed games"
    bool vc = false;    // a Virtual Console title (NES/SNES/N64/GBA/DS/Wii VC)
};
struct LibraryState { // remembered between visits
    std::string search, genre, region, focusKey;
    bool favoritesOnly = false;
    bool hideInstalled = true;
    bool hideDemos = true; // demos, trials and event previews are hidden until the user chooses to show them
    bool hideApps = true;  // non-game apps (streaming/media/utilities) are hidden until the user chooses to show them
    bool hideVC = false;   // Virtual Console titles shown by default; toggleable in Filter / Settings
    std::set<std::string> favorites;
    std::set<std::string> installed;
};
// What the Download button of a game shows.
enum class DownloadState { None, Checking, Waiting, Downloading, Installing, Cancelling };
struct GamePageResult {
    int mode = -1; // chosen mode, or -1 if backed out
    bool favoriteToggled = false;
    bool modePickerRequested = false;
    bool variantPickerRequested = false;
    bool queueToggled = false;
    bool wasQueued = false; // what the button showed when it was pressed
};
Result library(const std::vector<Game> &games, LibraryState &state, Tab tab = GamesTab, const std::string &emptyText = "");
// `remote` turns the primary action into a download. `variant`, when set, adds a Version row for picking a release.
GamePageResult gamePage(const Game &game, const std::vector<std::string> &modes, int start,
                        bool isFavorite, bool isInstalled, uint64_t sdFreeBytes,
                        const std::string &players = "", const std::string &synopsis = "",
                        bool remote = false, const std::string &variant = "",
                        const std::function<DownloadState()> &download = {}); // asked every frame, as it changes

// Covers are fetched on their own thread. The source returns PNG data, or nothing if there is no cover.
void setCoverSource(std::function<std::string(const std::string &gameId)> source);
// Gameplay screenshots are fetched on demand when a game page opens, streaming each blob via `onPhoto`.
void setScreenshotSource(
    std::function<void(const Game &game, const std::function<bool()> &proceed,
                       const std::function<void(const std::string &)> &onPhoto)>
        source);
// Fast 0 ms lookup returning how many screenshots a game has (so the Photos tab shows immediately on frame 0).
void setScreenshotCountSource(std::function<int(const Game &game)> source);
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

// -- Background downloads ---------------------------------------------------------
// The engine (main.cpp) installs one queued game at a time on its own thread, between begin- and endBackgroundItem().
// On that thread work() runs its action directly, and report()/reportProgress() feed a separate progress slot.
void beginBackgroundItem(const std::string &name);
void endBackgroundItem();
void cancelBackgroundItem();
bool backgroundInstalling(); // the system is writing the game, which cannot be cancelled
bool isBackgroundItem(); // true on the engine's thread

// Progress and cancelling for the job of the calling thread. Take it on the thread that owns the job; the copy then
// works from any thread, which matters because downloads and package writing call back from helper threads.
struct Reporter {
    bool background = false;
    void progress(const ProgressDetails &details, uint64_t done, uint64_t total, int step) const;
    bool cancelled() const;
};
Reporter reporter();

struct DownloadRow {
    enum State { Active, Waiting, Failed, Done } state = Waiting;
    std::string id, name, detail, cover;
    bool isWiiU = false;
};
struct DownloadsAction {
    enum Kind { Cancel, Remove, MoveUp, Retry } kind = Remove;
    std::string id; // rows can move between frames, so actions name the row instead of its position
};
// `provide` is called every frame for the current rows; `act` performs what the user asked for.
Result downloads(const std::function<std::vector<DownloadRow>()> &provide,
                 const std::function<void(const DownloadsAction &)> &act);
// Called on the UI thread at the start of every frame, except while work() shows its own screen. It may open dialogs.
void setFrameHook(std::function<void()> hook);
// Optional hook so the downloading window can toggle "Turn off when done" right in place.
void setQueueCount(size_t count);
void setArtworkProgress(int done, int total); // 0,0 hides the slim top progress bar
bool workActive();                            // true while ui::work() is running a foreground task
bool coversBusy();                            // true while visible covers are queued for decoding
void setShutdownToggle(bool *flag, std::function<void()> onChange = nullptr);
} // namespace ui
