#pragma once
#include <SDL.h>
#include <string>

// Stands in for the console when the interface runs on a PC: plays a script of button presses and touches
// through SDL's normal input path, and saves pictures of the screen.
namespace preview {
extern std::string screen; // title of the screen being shown
const char *font();
void step(SDL_Renderer *renderer);
std::string typed();
} // namespace preview
