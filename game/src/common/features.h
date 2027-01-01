// Path of Neo Remastered's own options and the in-game settings overlay (common/features.cpp).
//
// To add a row to the overlay, from anywhere in the executable, at static initialisation or in init():
//   features::Add(features::Toggle("Label", "Help line.", &flag, /*default*/ true));
//   features::Add(features::Choice("Label", "Help line.", &value, {{0, "Off"}, {1, "On"}}, /*default*/ 0));
// and put the same variable in the settings file (app::Option in Options() below, or the SDK's Settings).
// Changes are saved when the menu closes. The Default button puts every row back to its default.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "app/app.h"

namespace input { struct Pad; }

namespace features {

// settings.toml keys
struct Config {
    bool keep_checkpoint = true;  // keep the last checkpoint between runs
    bool skip_intro = true;       // past the start-up logos
    uint32_t language = 0;        // XC_LANGUAGE: 0 the PC's, 1 English, 4 French, 5 Spanish
    uint32_t hud_opacity = 100;   // percent: health, Focus, weapon selector, reticle, enemy health (src/game/hud.cpp)
};
Config& Cfg();
std::vector<app::Option> Options();
void Init();  // after the settings load, before boot

struct Item {
    std::string label, help;
    std::function<std::string()> show;
    std::function<void(int dir)> step;  // -1 or +1
    std::function<void()> reset;        // back to what a new install has
    bool button = false;                // UWP PORT: A does something, left and right do nothing
    std::function<float()> bar;         // UWP PORT: 0..1 a progress bar behind the row, below 0 none
    std::function<std::string()> note;  // UWP PORT: a help line that changes
};
void Add(Item item);
Item Toggle(const char* label, const char* help, bool* value, bool def);
Item Choice(const char* label, const char* help, uint32_t* value, std::vector<std::pair<uint32_t, std::string>> choices,
            uint32_t def);

bool MenuOpen();  // any thread
// app::GameInfo hooks
void Pad(int port, input::Pad& pad);
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
void Ui(double fps);

}  // namespace features
