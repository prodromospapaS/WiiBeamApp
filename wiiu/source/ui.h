#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Text interface shown on both the TV and the GamePad.
namespace ui {
constexpr int COLS = 62, ROWS = 17;
using Lines = std::vector<std::string>;

void init();
void shutdown();
bool running();          // false once the app has to close
void allowHome(bool on); // the HOME Menu is blocked during transfers and installs

// Draw one screen. Returns the newly pressed buttons, or 0 when the app is closing.
uint32_t show(const std::string &title, const Lines &body, const std::string &footer);

void message(const std::string &title, const std::string &text);
bool confirm(const std::string &title, const std::string &text, const std::string &yes = "Continue");
int menu(const std::string &title, const Lines &items, int start = 0, const std::string &back = "Back"); // -1 = back
bool keyboard(const std::string &title, const std::string &hint, std::string &value, size_t max);

// Progress screen for long work. Returns false if the user cancelled or the app is closing.
bool progress(const std::string &title, const std::string &text, uint64_t done, uint64_t total, bool canCancel = true);
Lines wrap(const std::string &text);
} // namespace ui
