// UWP PORT: the part of SDL3's gamepad API input.cpp uses, over Windows.Gaming.Input (SDL3 itself dropped UWP).
#include <windows.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>

#include "uwp.h"

struct SDL_Gamepad {
    SDL_JoystickID id = 0;
    uwp::PadState state;
    bool here = true;
    Uint16 low = 0, high = 0, left = 0, right = 0;
    Uint64 motors_until = 0, triggers_until = 0;
};

namespace {
std::recursive_mutex g_lock;
std::map<SDL_JoystickID, SDL_Gamepad> g_pads;  // never erased: input.cpp keeps pointers
std::deque<SDL_Event> g_events;
Uint64 g_next_list = 0;

void Send(SDL_Gamepad& p) {
    if (p.here) uwp::VibratePad(p.id, p.low / 65535.0f, p.high / 65535.0f, p.left / 65535.0f, p.right / 65535.0f);
}
void List() {
    uint32_t ids[uwp::kMaxPads];
    const uint32_t n = uwp::PadIds(ids);
    for (auto& [id, p] : g_pads) {
        const bool here = std::find(ids, ids + n, id) != ids + n;
        if (p.here && !here) {
            p.here = false;
            p.state = {};
            SDL_Event e{};
            e.type = SDL_EVENT_GAMEPAD_REMOVED;
            e.gdevice.which = id;
            g_events.push_back(e);
        }
    }
    for (uint32_t i = 0; i < n; i++)
        if (!g_pads.count(ids[i])) {
            g_pads[ids[i]].id = ids[i];
            SDL_Event e{};
            e.type = SDL_EVENT_GAMEPAD_ADDED;
            e.gdevice.which = ids[i];
            g_events.push_back(e);
        }
}
}  // namespace

extern "C" {
Uint64 SDL_GetTicks(void) {
    static const ULONGLONG start = GetTickCount64() - 1;
    LARGE_INTEGER f, c;
    static const LONGLONG c0 = [] { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }();
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    (void)start;
    return Uint64((c.QuadPart - c0) * 1000 / f.QuadPart) + 1;
}
void SDL_Delay(Uint32 ms) { Sleep(ms); }
void SDL_free(void* p) { std::free(p); }
const char* SDL_GetError(void) { return ""; }
int SDL_GetVersion(void) { return SDL_VERSION; }
bool SDL_SetHint(const char*, const char*) { return true; }
bool SDL_Init(SDL_InitFlags) { return true; }

void SDL_PumpEvents(void) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    const Uint64 now = SDL_GetTicks();
    if (now >= g_next_list) {
        g_next_list = now + 500;
        List();
    }
    for (auto& [id, p] : g_pads) {
        if (!p.here) continue;
        const uint32_t before = p.state.buttons;
        uwp::PadState s;
        if (!uwp::ReadPad(id, s)) continue;
        p.state = s;
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++)
            if ((s.buttons & ~before) >> b & 1) {
                SDL_Event e{};
                e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                e.gbutton.which = id;
                e.gbutton.button = Uint8(b);
                e.gbutton.down = true;
                g_events.push_back(e);
            }
        bool stop = false;
        if (p.motors_until && now >= p.motors_until) p.low = p.high = 0, p.motors_until = 0, stop = true;
        if (p.triggers_until && now >= p.triggers_until) p.left = p.right = 0, p.triggers_until = 0, stop = true;
        if (stop) Send(p);
    }
}
int SDL_PeepEvents(SDL_Event* e, int, SDL_EventAction, Uint32, Uint32) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    if (g_events.empty()) return 0;
    *e = g_events.front();
    g_events.pop_front();
    return 1;
}
SDL_JoystickID* SDL_GetGamepads(int* count) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    List();
    auto* ids = static_cast<SDL_JoystickID*>(std::calloc(g_pads.size() + 1, sizeof(SDL_JoystickID)));
    int n = 0;
    for (auto& [id, p] : g_pads)
        if (p.here) ids[n++] = id;
    if (count) *count = n;
    return ids;
}
SDL_Gamepad* SDL_GetGamepadFromID(SDL_JoystickID id) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    auto i = g_pads.find(id);
    return i == g_pads.end() ? nullptr : &i->second;
}
SDL_Gamepad* SDL_OpenGamepad(SDL_JoystickID id) { return SDL_GetGamepadFromID(id); }
void SDL_CloseGamepad(SDL_Gamepad*) {}
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad* p) { return p->id; }
const char* SDL_GetGamepadName(SDL_Gamepad*) { return "Xbox controller"; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad*) { return SDL_GAMEPAD_TYPE_XBOXONE; }
SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad*) { return SDL_JOYSTICK_CONNECTION_WIRELESS; }
SDL_PowerState SDL_GetGamepadPowerInfo(SDL_Gamepad*, int* percent) {
    if (percent) *percent = -1;
    return SDL_POWERSTATE_UNKNOWN;
}
Uint16 SDL_GetGamepadVendor(SDL_Gamepad*) { return 0x045E; }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad*) { return 0x0B12; }
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad*) { return 1; }
bool SDL_GetBooleanProperty(SDL_PropertiesID, const char* name, bool) {
    return !strcmp(name, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN) || !strcmp(name, SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN);
}
int SDL_GetNumGamepadTouchpads(SDL_Gamepad*) { return 0; }
char* SDL_GetGamepadMapping(SDL_Gamepad*) { return nullptr; }
bool SDL_GamepadHasButton(SDL_Gamepad*, SDL_GamepadButton b) { return b <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT && b != SDL_GAMEPAD_BUTTON_GUIDE; }
bool SDL_GamepadHasAxis(SDL_Gamepad*, SDL_GamepadAxis) { return true; }
bool SDL_GetGamepadButton(SDL_Gamepad* p, SDL_GamepadButton b) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    return b >= 0 && b < 32 && (p->state.buttons >> b & 1);
}
Sint16 SDL_GetGamepadAxis(SDL_Gamepad* p, SDL_GamepadAxis a) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    return a >= 0 && a < 6 ? p->state.axis[a] : Sint16(0);
}
bool SDL_RumbleGamepad(SDL_Gamepad* p, Uint16 low, Uint16 high, Uint32 ms) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    p->low = low, p->high = high;
    p->motors_until = low || high ? SDL_GetTicks() + ms : 0;
    Send(*p);
    return true;
}
bool SDL_RumbleGamepadTriggers(SDL_Gamepad* p, Uint16 left, Uint16 right, Uint32 ms) {
    std::lock_guard<std::recursive_mutex> guard(g_lock);
    p->left = left, p->right = right;
    p->triggers_until = left || right ? SDL_GetTicks() + ms : 0;
    Send(*p);
    return true;
}
bool SDL_SetGamepadLED(SDL_Gamepad*, Uint8, Uint8, Uint8) { return false; }
bool SDL_SendGamepadEffect(SDL_Gamepad*, const void*, int) { return false; }
}
