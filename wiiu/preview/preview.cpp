#include "preview.h"
#include <SDL_image.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <utility>

namespace {
std::string pendingText;

void finger(Uint32 type, float x, float y) {
    SDL_Event e{};
    e.type = type;
    e.tfinger.x = x / 1280;
    e.tfinger.y = y / 720;
    SDL_PushEvent(&e);
}
} // namespace

namespace preview {
std::string screen;
const char *font() { return getenv("PREVIEW_FONT"); }
std::string typed() { return std::exchange(pendingText, ""); }

// Commands: until SCREEN TITLE (fails after 40 seconds) | key NAME | tap X Y | drag X Y DY | type TEXT | wait MILLISECONDS | shot NAME | quit
void step(SDL_Renderer *renderer) {
    static std::ifstream script(getenv("PREVIEW_SCRIPT"));
    static SDL_Joystick *pad = SDL_JoystickOpen(SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 4, 20, 0));
    static const std::map<std::string, int> buttons = {
        {"A", 0}, {"B", 1}, {"X", 2}, {"Y", 3}, {"L", 6}, {"R", 7}, {"ZL", 8}, {"ZR", 9}, {"PLUS", 10}, {"MINUS", 11},
        {"LEFT", 12}, {"UP", 13}, {"RIGHT", 14}, {"DOWN", 15}, {"STICKDOWN", 19}};
    static int held = -1, dragLeft = 0;
    static float x = 0, y = 0, dy = 0;
    static Uint32 until = 400, deadline = 0;
    static std::string expected;
    if (held >= 0) {
        SDL_JoystickSetVirtualButton(pad, held, 0);
        held = -1;
        return;
    }
    if (dragLeft) {
        y += dy;
        finger(SDL_FINGERMOTION, x, y);
        if (!--dragLeft) finger(SDL_FINGERUP, x, y);
        return;
    }
    if (!expected.empty()) {
        if (screen == expected) {
            expected.clear();
            until = SDL_GetTicks() + 250;
        } else if (SDL_TICKS_PASSED(SDL_GetTicks(), deadline)) {
            fprintf(stderr, "expected the screen \"%s\" but \"%s\" is shown\n", expected.c_str(), screen.c_str());
            exit(3);
        }
        return;
    }
    if (!SDL_TICKS_PASSED(SDL_GetTicks(), until)) return;
    until = SDL_GetTicks() + 60;
    std::string line, command, name;
    if (!std::getline(script, line)) line = "quit";
    std::istringstream in(line);
    in >> command;
    if (command == "key") {
        in >> name;
        SDL_JoystickSetVirtualButton(pad, held = buttons.at(name), 1);
    } else if (command == "until") {
        std::getline(in >> std::ws, expected);
        deadline = SDL_GetTicks() + 40000;
    } else if (command == "tap") {
        in >> x >> y;
        finger(SDL_FINGERDOWN, x, y);
        finger(SDL_FINGERUP, x, y);
    } else if (command == "drag") {
        in >> x >> y >> dy;
        dy /= 10;
        dragLeft = 10;
        finger(SDL_FINGERDOWN, x, y);
    } else if (command == "type") {
        in >> pendingText;
    } else if (command == "wait") {
        int ms = 0;
        in >> ms;
        until = SDL_GetTicks() + ms;
    } else if (command == "shot") {
        in >> name;
        SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, 1280, 720, 24, SDL_PIXELFORMAT_RGB24);
        SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_RGB24, s->pixels, s->pitch);
        IMG_SavePNG(s, (std::string(getenv("PREVIEW_OUT")) + "/" + name + ".png").c_str());
        SDL_FreeSurface(s);
    } else if (command == "quit") {
        SDL_Event e{};
        e.type = SDL_QUIT;
        SDL_PushEvent(&e);
    } else if (!command.empty() && command[0] != '#') {
        fprintf(stderr, "unknown command: %s\n", line.c_str());
        exit(2);
    }
}
} // namespace preview
