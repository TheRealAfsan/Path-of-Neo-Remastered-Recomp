// controllers through SDL: Xbox, PlayStation and Switch pads read into the console controller's report
#include "core/input.h"

#include <deque>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "app/coop_settings.h"  // LOCAL (PON): local co-op keeps each pad on its own port
#include "core/diag.h"
#include "core/log.h"

// LOCAL (ETM): settings.toml keys (game_info.cpp option table; launcher rows in launcher.cpp and
// src/game/pad_feedback.cpp). research/input_pad.md has the whole list.
bool etm_pad_adaptive = false;      // pad_adaptive_triggers
uint32_t etm_pad_bind[16] = {};   // LOCAL (ETM): pad_bind_<button>: 0 = the button itself, else the button it acts as + 1
uint32_t etm_key_bind[16] = {};   // LOCAL (ETM): key_bind_<action>: 0 = the default key, else a Windows virtual key (keyboard.cpp)
uint32_t etm_pad_paddles = 0;       // pad_paddles: 0 off, 1 A X Y B, 2 combat (jump, focus, first person, throw)
uint32_t etm_pad_rumble = 100;      // pad_rumble: percent of the game's vibration, 0 off
extern bool etm_ps2_controls;       // ps2_controls (src/game/ps2_controls.cpp): Focus is on L1
bool etm_pad_health_light = true;   // pad_health_light: PlayStation light bar follows health
bool etm_pad_follow = true;         // pad_follow: the controller last used plays on port 1
// LOCAL (PON) agent/prompts: pad_generic: generic USB / DirectInput pads too (SDL's DirectInput driver). Xbox pads then go
// through XInput instead of WGI, so DirectInput never takes them (it would merge their triggers). Read once, at start.
bool etm_pad_generic = false;
uint32_t etm_pad_deadzone_left = 10;   // pad_deadzone_left: percent of stick range, radial, rescaled (LOCAL (ETM) input_drift.md)
uint32_t etm_pad_deadzone_right = 10;  // pad_deadzone_right

namespace gpu { extern std::atomic<bool> g_capture; }  // LOCAL (PON) agent/cutcomposite: LiveScript

namespace input {

namespace {

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
// LOCAL (ETM): ... unless pad_follow moves the controller last used onto port 1 (FollowActive)
std::mutex g_lock;
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};
// LOCAL (ETM): ETM_PAD_FAKE=ps5[,xbox...]: simulated pads, their family (1 Xbox, 2 PS4, 3 PS5, 4 Switch) per port,
// 0 none. They take the port like a real pad, report connected with neutral input (XBE_PAD_SCRIPT drives port 1),
// and go through the same family, light bar, rumble, remap and switch code; only the SDL calls are left out.
int g_fake[4] = {};
uint16_t g_rumble[4][2] = {};  // LOCAL (ETM): what the game last asked of each port's motors, before the strength
uint32_t g_sent[4] = {~0u, ~0u, ~0u, ~0u};  // LOCAL (ETM): motor values last sent (left << 16 | right), for the log
uint32_t g_led[4] = {~0u, ~0u, ~0u, ~0u};   // LOCAL (ETM): light bar colour last sent, ~0 none yet
// LOCAL (PON): rumble safety net (ApplyRumble, RefreshRumble, StopAllFeedback)
constexpr uint32_t kRumbleMs = 500, kRumbleRefreshMs = 200;
uint64_t g_rumble_ms[4] = {};              // SDL ticks of the last rumble sent or renewed per port
std::atomic<bool> g_feedback_stopped{false};  // set on crash and exit: nothing more goes to the motors
bool g_adaptive_sent[4] = {};              // a DualSense trigger effect was sent to that port
bool g_rumbled[4] = {};                    // this process has sent a rumble to that port's pad (StopAllFeedback leaves
                                           // other pads alone: a second instance or a test must not stop the player's)
// LOCAL (ETM): from the script (ScriptedPad, outside g_lock): extra buttons held (bit = SDL_GamepadButton) and "pad2"
std::atomic<uint32_t> g_script_extra{0};
std::atomic<bool> g_script_pad2{false};

void AdaptiveTriggers(SDL_Gamepad* pad);

// LOCAL (ETM): feedback log, XBE_PERF set or ETM_PAD_LOG=1. Lines start "pad:".
bool PadLog() {
    static const bool on = diag::Perf() || (std::getenv("ETM_PAD_LOG") && std::strcmp(std::getenv("ETM_PAD_LOG"), "0"));
    return on;
}

void InitFake() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* env = std::getenv("ETM_PAD_FAKE");
    if (!env && app::MakingPreviews()) env = "xbox";  // LOCAL (PON): see NoRealPads
    if (!env) return;
    std::string list = env;
    int port = 0;
    for (char* tok = std::strtok(list.data(), ", "); tok && port < 4; tok = std::strtok(nullptr, ", ")) {
        int f = !std::strcmp(tok, "xbox") ? 1 : !std::strcmp(tok, "ps4") ? 2 : !std::strcmp(tok, "ps5") ? 3
              : !std::strcmp(tok, "switch") ? 4 : 0;
        // LOCAL (PON) agent/prompts: the pad names too (dualsense, ds4, switchpro; generic = an SDL pad without a family)
        if (!f) f = !std::strcmp(tok, "dualsense") ? 3 : !std::strcmp(tok, "ds4") || !std::strcmp(tok, "dualshock") ? 2
                  : !std::strcmp(tok, "switchpro") ? 4 : !std::strcmp(tok, "generic") ? 1 : 0;
        if (!f) continue;
        g_fake[port] = f;
        LOGR("input: simulated %s pad on port %d (ETM_PAD_FAKE)", tok, port + 1);
        port++;
    }
}

int SlotFamily(int i) {
    if (g_fake[i]) return g_fake[i];
    if (!g_pads[i]) return 0;
    switch (SDL_GetGamepadType(g_pads[i])) {
        case SDL_GAMEPAD_TYPE_PS3:
        case SDL_GAMEPAD_TYPE_PS4: return 2;
        case SDL_GAMEPAD_TYPE_PS5: return 3;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return 4;
        default: return 1;
    }
}

const char* SlotName(int i) {
    static const char* kFake[] = {"", "simulated Xbox", "simulated PS4", "simulated PS5", "simulated Switch"};
    if (g_fake[i]) return kFake[g_fake[i]];
    const char* n = g_pads[i] ? SDL_GetGamepadName(g_pads[i]) : nullptr;
    return n ? n : "controller";
}

// a light bar: DualSense, DualSense Edge, DualShock 4 (not PS3)
bool HasLightBar(int i) {
    if (g_fake[i]) return g_fake[i] == 2 || g_fake[i] == 3;
    if (!g_pads[i]) return false;
    SDL_GamepadType t = SDL_GetGamepadType(g_pads[i]);
    return t == SDL_GAMEPAD_TYPE_PS5 || t == SDL_GAMEPAD_TYPE_PS4;
}

bool Scripted() {
    static const bool on = std::getenv("XBE_PAD_SCRIPT") != nullptr;
    return on;
}

// LOCAL (ETM): rumble strength, settings pad_rumble or ETM_PAD_RUMBLE=0..200 (percent)
uint32_t RumbleStrength() {
    static const char* env = std::getenv("ETM_PAD_RUMBLE");
    if (env) return uint32_t(std::clamp(std::atoi(env), 0, 200));
    return std::min<uint32_t>(etm_pad_rumble, 200);
}

uint16_t g_extra[4][4] = {};  // LOCAL (PON) agent/haptics: SetExtraRumble (low, high, left trigger, right trigger)

// UWP PORT: no rumble during a film or a skipped scene. The game counts its rumble down in its own frames, which stand still there, so
// what it had set last went on through the film and after it. That old value stays silent until the game sets another one.
bool Quiet() { return app::FilmIsOn() || app::g_skip_turbo.load() != 0; }
bool GameMuted(int port) {
    static struct { bool on; uint16_t l, r; } old[4];
    auto& o = old[port];
    if (Quiet()) { o = {true, g_rumble[port][0], g_rumble[port][1]}; return true; }
    if (o.on && (o.l != g_rumble[port][0] || o.r != g_rumble[port][1])) o.on = false;
    return o.on;
}

void ApplyRumble(int port) {
    if (!g_pads[port] && !g_fake[port]) return;
    const uint32_t k = GameMuted(port) ? 0 : RumbleStrength();
    const bool quiet = Quiet();
    // LOCAL (PON) agent/haptics: the haptics engine's pulses on top of the game's rumble (the stronger of the two)
    const uint16_t l = std::max(uint16_t(std::min<uint32_t>(g_rumble[port][0] * k / 100, 0xFFFF)), quiet ? uint16_t(0) : g_extra[port][0]);
    const uint16_t r = std::max(uint16_t(std::min<uint32_t>(g_rumble[port][1] * k / 100, 0xFFFF)), quiet ? uint16_t(0) : g_extra[port][1]);
    const uint32_t both = uint32_t(l) << 16 | r;
    if (PadLog() && both != g_sent[port])
        LOGR("pad: rumble port %d left %u right %u (game %u %u, strength %u%%) on %s", port + 1, unsigned(l), unsigned(r),
             unsigned(g_rumble[port][0]), unsigned(g_rumble[port][1]), k, SlotName(port));
    g_sent[port] = both;
    // DualSense: SDL drives the haptic actuators in their rumble-emulation mode (SDL_hidapi_ps5.c); trigger rumble is
    // Xbox One only in SDL, the game has none anyway.
    // LOCAL (PON): the console's motors run until set again, but a 0 ms (endless) rumble kept going when the game thread
    // died (crash 2026-12-22: the window and SDL's threads lived on and SDL resent it). Each rumble now lasts kRumbleMs and
    // RefreshRumble renews it from the game's own pad reads, so a game that stops reading its pad stops the motors.
    if (g_feedback_stopped) return;
    if (g_pads[port]) SDL_RumbleGamepad(g_pads[port], l, r, both ? kRumbleMs : 0);
    if (both) g_rumbled[port] = true;
    g_rumble_ms[port] = SDL_GetTicks();
}

// LOCAL (PON): renew a running rumble (same values: SDL only moves its end time, nothing is sent). Called from Poll, i.e.
// the game's XInputGetState, under g_lock.
void RefreshRumble(int port) {
    if (port >= 0 && port < 4 && g_sent[port] && g_sent[port] != ~0u && Quiet()) { ApplyRumble(port); return; }  // UWP PORT
    if (port < 0 || port >= 4 || !g_pads[port] || g_feedback_stopped || !g_sent[port] || g_sent[port] == ~0u) return;
    const uint64_t now = SDL_GetTicks();
    if (now - g_rumble_ms[port] < kRumbleRefreshMs) return;
    SDL_RumbleGamepad(g_pads[port], uint16_t(g_sent[port] >> 16), uint16_t(g_sent[port]), kRumbleMs);
    g_rumble_ms[port] = now;
}

// LOCAL (ETM): radial dead zone with rescale (no jump at the edge), on the raw SDL range -32768..32767. ETM_PAD_DEADZONE=l,r
// (percent) wins over the settings. Applied to the real pad's sticks before anything else reads them.
void Radial(int16_t& x, int16_t& y, float dead) {
    if (dead <= 0.0f) return;
    const float fx = std::clamp(x / 32767.0f, -1.0f, 1.0f), fy = std::clamp(y / 32767.0f, -1.0f, 1.0f);
    const float len = std::sqrt(fx * fx + fy * fy);
    if (len <= dead) { x = y = 0; return; }
    const float k = std::min((len - dead) / (1.0f - dead), 1.0f) / len;
    x = int16_t(std::clamp(fx * k, -1.0f, 1.0f) * 32767.0f);
    y = int16_t(std::clamp(fy * k, -1.0f, 1.0f) * 32767.0f);
}
float DeadZone(bool right) {
    static const char* env = std::getenv("ETM_PAD_DEADZONE");
    uint32_t l = etm_pad_deadzone_left, r = etm_pad_deadzone_right;
    if (env) { unsigned a = l, b = r; int n = std::sscanf(env, "%u,%u", &a, &b); if (n == 1) b = a; l = a; r = b; }
    return std::min<uint32_t>(right ? r : l, 50) / 100.0f;
}
// LOCAL (ETM): ETM_PAD_DRIFT=lx,ly,rx,ry (percent of range) adds a fake stick offset, for the drift test (ETM_PAD_FAKE pads too)
void Drift(Pad& p) {
    static int v[4]; static bool on = false, done = false;
    if (!done) {
        done = true;
        if (const char* e = std::getenv("ETM_PAD_DRIFT")) on = std::sscanf(e, "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) >= 1;
        if (on) LOGR("pad: ETM_PAD_DRIFT %d,%d,%d,%d percent added to the sticks", v[0], v[1], v[2], v[3]);
    }
    if (!on) return;
    auto add = [](int16_t& a, int pct) { a = int16_t(std::clamp(int(a) + pct * 327, -32768, 32767)); };
    add(p.lx, v[0]); add(p.ly, v[1]); add(p.rx, v[2]); add(p.ry, v[3]);
}
// LOCAL (ETM): ETM_PAD_LOG=1: once a second while both sticks have been near rest for over a second, the raw axes
// (before our dead zone): non-zero values here mean the controller itself reports drift.
void RestLog(int port, int lx, int ly, int rx, int ry, int lt, int rt) {
    if (!PadLog() || port < 0 || port > 3) return;
    static uint64_t rest_since[4] = {}, logged[4] = {};
    const uint64_t now = SDL_GetTicks();
    const bool rest = std::abs(lx) < 12000 && std::abs(ly) < 12000 && std::abs(rx) < 12000 && std::abs(ry) < 12000;
    if (!rest) { rest_since[port] = 0; return; }
    if (!rest_since[port]) rest_since[port] = now;
    if (now - rest_since[port] < 1000 || now - logged[port] < 1000) return;
    logged[port] = now;
    LOGR("pad: rest port %d raw L %d,%d (%.1f%%) R %d,%d (%.1f%%) triggers %d,%d (dead zones %.0f%% / %.0f%%)", port + 1, lx, ly,
         std::sqrt(double(lx) * lx + double(ly) * ly) / 327.67, rx, ry, std::sqrt(double(rx) * rx + double(ry) * ry) / 327.67,
         lt, rt, DeadZone(false) * 100.0, DeadZone(true) * 100.0);
}

// LOCAL (PON): a launcher previews run (--make-previews) or PON_NO_REAL_PADS=1: the player's own controllers are never opened
// (nothing they press reaches the run, nothing rumbles or lights them); a simulated Xbox pad takes port 1 instead
bool NoRealPads() {
    static const bool on = app::MakingPreviews() ||
                           (std::getenv("PON_NO_REAL_PADS") && std::getenv("PON_NO_REAL_PADS")[0] == '1') ||
                           // LOCAL (PON): a self test never opens the user's real controller (tests took the DualSense, its
                           // light and rumble, and the presses meant for the user's own game); PON_TEST_REALPAD=1 allows it
                           (app::Background() && !(std::getenv("PON_TEST_REALPAD") && std::getenv("PON_TEST_REALPAD")[0] == '1'));
    return on;
}

void AddPad(SDL_JoystickID id) {
    if (NoRealPads()) return;
    for (SDL_Gamepad* pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    int port = 0;
    while (port < 4 && (g_pads[port] || g_fake[port])) port++;  // LOCAL (ETM): a simulated pad holds its port
    if (port == 4) return;
    SDL_Gamepad*& slot = g_pads[port];
    slot = SDL_OpenGamepad(id);
    const char* name = slot ? SDL_GetGamepadName(slot) : SDL_GetError();
    LOGR("input: controller %d %s: %s", port + 1, slot ? "plugged in" : "failed to open", name ? name : "");
    if (slot) {  // LOCAL (ETM): connection, battery, for drift / Bluetooth reports
        const SDL_JoystickConnectionState cs = SDL_GetGamepadConnectionState(slot);
        int pct = -1;
        const SDL_PowerState ps = SDL_GetGamepadPowerInfo(slot, &pct);
        static const char* kPower[] = {"error", "unknown", "on battery", "no battery", "charging", "charged"};
        LOGR("input: controller %d connection %s, power %s%s, vendor %04X product %04X, id %u", port + 1,
             cs == SDL_JOYSTICK_CONNECTION_WIRED ? "USB (wired)" : cs == SDL_JOYSTICK_CONNECTION_WIRELESS ? "Bluetooth / wireless" : "unknown",
             unsigned(ps + 1) < 6 ? kPower[ps + 1] : "?", pct >= 0 ? (" " + std::to_string(pct) + "%").c_str() : "",
             unsigned(SDL_GetGamepadVendor(slot)), unsigned(SDL_GetGamepadProduct(slot)), unsigned(id));
    }
    if (slot) {  // LOCAL (PON): capability probe
        SDL_PropertiesID pr = SDL_GetGamepadProperties(slot);
        std::string btn, ax;
        static const char* bn[] = {"south","east","west","north","back","guide","start","lstick","rstick","lshoulder","rshoulder","up","down","left","right","misc1","rpaddle1","lpaddle1","rpaddle2","lpaddle2","touchpad"};
        for (int b = 0; b < 21; b++) if (SDL_GamepadHasButton(slot, SDL_GamepadButton(b))) btn += std::string(bn[b]) + " ";
        static const char* an[] = {"lx","ly","rx","ry","lt","rt"};
        for (int a = 0; a < 6; a++) if (SDL_GamepadHasAxis(slot, SDL_GamepadAxis(a))) ax += std::string(an[a]) + " ";
        LOGR("probe: pad %d '%s' type %d (PS5=%d) rumble %d triggerRumble %d led %d mono-led %d playerled %d touchpads %d",
             port + 1, SDL_GetGamepadName(slot), int(SDL_GetGamepadType(slot)), int(SDL_GAMEPAD_TYPE_PS5),
             SDL_GetBooleanProperty(pr, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false),
             SDL_GetBooleanProperty(pr, SDL_PROP_GAMEPAD_CAP_TRIGGER_RUMBLE_BOOLEAN, false),
             SDL_GetBooleanProperty(pr, SDL_PROP_GAMEPAD_CAP_RGB_LED_BOOLEAN, false),
             SDL_GetBooleanProperty(pr, SDL_PROP_GAMEPAD_CAP_MONO_LED_BOOLEAN, false),
             SDL_GetBooleanProperty(pr, SDL_PROP_GAMEPAD_CAP_PLAYER_LED_BOOLEAN, false), SDL_GetNumGamepadTouchpads(slot));
        LOGR("probe: buttons: %s| axes: %s", btn.c_str(), ax.c_str());
        LOGR("probe: mapping: %s", SDL_GetGamepadMapping(slot) ? SDL_GetGamepadMapping(slot) : "none");
    }
    // LOCAL (ETM): Matrix green on a PlayStation pad's light bar (DualSense, DualSense Edge, DualShock 4); the health
    // colour takes over in UpdateLights
    if (slot) {
        g_led[port] = ~0u;
        g_sent[port] = ~0u;
        if (HasLightBar(port)) SDL_SetGamepadLED(slot, 0, 255, 64);
        AdaptiveTriggers(slot);
        ApplyRumble(port);
        if (std::getenv("PON_PAD_PULSE")) {  // LOCAL (PON): user-visible check, 1 s of both motors and a magenta bar
            SDL_RumbleGamepad(slot, 40000, 40000, 1000);
            if (HasLightBar(port)) SDL_SetGamepadLED(slot, 255, 0, 255);
        }
    }
}

// LOCAL (ETM): two ports trade controllers; the motors stop on the one leaving and the port's rumble goes on the new
void SwapPorts(int a, int b) {
    for (int p : {a, b})
        if (g_pads[p]) SDL_RumbleGamepad(g_pads[p], 0, 0, 0);
    std::swap(g_pads[a], g_pads[b]);
    std::swap(g_fake[a], g_fake[b]);
    g_led[a] = g_led[b] = ~0u;
    g_sent[a] = g_sent[b] = ~0u;
    ApplyRumble(a);
    ApplyRumble(b);
    LOGR("input: %s now plays on port %d, %s on port %d", SlotName(a), a + 1, SlotName(b), b + 1);
}

bool Follow() {
    // LOCAL (PON): in local co-op pad 2 plays player 2: never move it onto port 1
    if (app::coop::EffectiveMode() == app::coop::kLocal) return false;
    // LOCAL (PON): a chosen controller stays; in the launcher the ports keep their order, so "controller 2" stays the same one
    if (Raw() || app::coop::P1PadPlay() != app::coop::kP2Auto) return false;
    // (between the launcher and BindPads: a button held on another controller must not renumber them)
    if (app::coop::Get().p1_pad != app::coop::kP2Auto && app::coop::EffectiveMode() != app::coop::kOff) return false;
    static const char* env = std::getenv("ETM_PAD_FOLLOW");
    if (env) return std::strcmp(env, "0") != 0;
    return etm_pad_follow;
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        g_led[i] = ~0u;
        g_sent[i] = ~0u;
        LOGI("input: controller %d unplugged", i + 1);
        // LOCAL (ETM): port 1 lost its pad: another one plugged in takes over, so the game never sees port 1 empty.
        // With no other pad the game shows its own "controller removed" pause (TXeStc.bin text, XPP changed bits).
        if (i == 0 && Follow())
            for (int j = 1; j < 4; j++)
                if (g_pads[j] || g_fake[j]) {
                    SwapPorts(0, j);
                    break;
                }
    }
}

// LOCAL (ETM): a button down, a stick pushed well past its rest, or a trigger pulled
bool Active(SDL_Gamepad* pad) {
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++)
        if (SDL_GetGamepadButton(pad, SDL_GamepadButton(b))) return true;
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; a++)
        if (std::abs(int(SDL_GetGamepadAxis(pad, SDL_GamepadAxis(a)))) > 20000) return true;
    return false;
}

// LOCAL (ETM): the controller used last plays on port 1 (one-player game). Port 1's own pad keeps it while in use.
// Under XBE_PAD_SCRIPT the real pads are ignored; the script's "pad2" stands for "the other pad was used": each new
// press swaps ports 1 and 2 (give two pads, e.g. ETM_PAD_FAKE=ps5,xbox).
void FollowActive() {
    if (!Follow()) return;
    if (Scripted()) {
        static bool before = false;
        const bool now = g_script_pad2.load();
        if (now && !before && (g_pads[1] || g_fake[1])) SwapPorts(0, 1);
        before = now;
        return;
    }
    if (g_pads[0] && Active(g_pads[0])) return;
    for (int i = 1; i < 4; i++)
        if (g_pads[i] && Active(g_pads[i])) {
            SwapPorts(0, i);
            return;
        }
}

// LOCAL (ETM): light bar. Matrix green; with pad_health_light, port 1's pad goes green -> amber -> red with the
// player's health (pad_feedback.cpp) and pulses under 25 % (where the HUD flashes). Health that stopped coming
// (menus, movies, driving) gives green again. 20 updates a second at most, only on a change.
uint32_t HealthColour(uint64_t now, float& shown) {
    static uint32_t seen_seq = 0;
    static uint64_t seen_at = 0;
    const uint32_t seq = g_health_seq.load(std::memory_order_acquire);
    if (seq != seen_seq) {
        seen_seq = seq;
        seen_at = now;
    }
    const float f = g_health.load(std::memory_order_relaxed);
    shown = -1.0f;
    if (!seen_at || now - seen_at > 700 || f < 0.0f) return 0x00FF40;
    shown = f;
    float r = f >= 0.5f ? (1.0f - f) * 2.0f : 1.0f;
    float g = f >= 0.5f ? 1.0f : f * 2.0f;
    float b = 0.25f * f;
    if (f > 0.0f && f < 0.25f) {
        const float k = 0.35f + 0.65f * (0.5f + 0.5f * std::cos(float(now % 700) / 700.0f * 6.2831853f));
        r *= k; g *= k; b *= k;
    }
    auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return byte(r) << 16 | byte(g) << 8 | byte(b);
}

void UpdateLights(uint64_t now) {
    static uint64_t last = 0;
    if (now - last < 50) return;
    last = now;
    static const bool env_off = std::getenv("ETM_PAD_HEALTH_LIGHT") && !std::strcmp(std::getenv("ETM_PAD_HEALTH_LIGHT"), "0");
    float f = -1.0f;
    const uint32_t health = etm_pad_health_light && !env_off ? HealthColour(now, f) : 0x00FF40;
    for (int i = 0; i < 4; i++) {
        if (!HasLightBar(i)) continue;
        const uint32_t c = i == 0 ? health : 0x00FF40;
        if (c == g_led[i]) continue;
        g_led[i] = c;
        // the pulse changes the colour every 50 ms: in the log only the first of each second while pulsing
        static uint64_t logged_at = 0;
        const bool pulsing = i == 0 && f > 0.0f && f < 0.25f;
        if (PadLog() && (!pulsing || now - logged_at >= 1000)) {
            logged_at = now;
            if (i == 0 && f >= 0.0f)
                LOGR("pad: light bar port 1 #%06X health %.3f%s on %s", c, f, pulsing ? " (pulsing)" : "", SlotName(i));
            else
                LOGR("pad: light bar port %d #%06X (%s) on %s", i + 1, c,
                     i ? "not port 1" : !etm_pad_health_light || env_off ? "health light off" : "no health", SlotName(i));
        }
        if (g_pads[i]) SDL_SetGamepadLED(g_pads[i], uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c));
    }
}

// LOCAL (PON): a tap shorter than the game's pad poll (the game runs 17-30 fps; DualSense taps can be 20-40 ms) was never
// seen, since the pad state is read only when the game asks. A button-down event keeps its button held for 70 ms.
uint64_t g_tap_until[4][SDL_GAMEPAD_BUTTON_COUNT] = {};
constexpr uint64_t kTapHoldMs = 70;

// LOCAL (PON) agent/cutcomposite: see Pump below. PON_PAD_THREAD=0: the caller asks SDL itself, as before
bool Threaded() {
    static const bool on = [] { const char* v = std::getenv("PON_PAD_THREAD"); return !(v && *v == '0'); }();
    return on && g_sdl;
}

std::atomic<uint32_t> g_listing_ms{0};  // for LogListing: how long SDL was busy in this round, 0 = not worth a line

// once a millisecond at most, however many ports and threads read
void UpdatePads() {
    static uint64_t last = 0;
    uint64_t now = SDL_GetTicks();
    if (!g_sdl || now == last) return;
    last = now;
    // LOCAL (PON) agent/cutcomposite: how long SDL took: it lists every HID device again when one comes, goes or resets. In the log with
    // the PC's time, in the old mode (PON_PAD_THREAD=0) too. PON_PAD_HOLD=ms,s (test): act as such a listing of ms every s seconds
    static const std::pair<int, int> hold = [] {
        std::pair<int, int> h{0, 0};
        if (const char* v = std::getenv("PON_PAD_HOLD")) std::sscanf(v, "%d,%d", &h.first, &h.second);
        return h;
    }();
    if (hold.first > 0) {
        static uint64_t next_hold = now + uint64_t(hold.second) * 1000;
        if (now >= next_hold) {
            next_hold = now + uint64_t(hold.second) * 1000;
            SDL_Delay(uint32_t(hold.first));
        }
    }
    SDL_PumpEvents();
    const uint64_t from = now;
    now = SDL_GetTicks();  // a tap found after a long listing counts from now, not from before it
    if (now - from >= 30 && Threaded()) {
        g_listing_ms = uint32_t(now - from);  // the pump thread writes the line, with what the readers saw meanwhile
    } else if (now - from >= 30) {
        static uint32_t n = 0;
        if (n++ < 500) {
            const std::time_t at = std::time(nullptr);
            std::tm w{};
            localtime_s(&w, &at);
            LOGR("input: device listing %u: the controller library was busy for %llu ms until %02d:%02d:%02d, the caller stood still", n,
                 (unsigned long long)(now - from), w.tm_hour, w.tm_min, w.tm_sec);
        }
    }
    SDL_Event e;
    while (SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1) {
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) AddPad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.button < SDL_GAMEPAD_BUTTON_COUNT) {  // LOCAL (PON)
            SDL_Gamepad* gp = SDL_GetGamepadFromID(e.gbutton.which);
            for (int i = 0; i < 4; i++)
                if (gp && g_pads[i] == gp) g_tap_until[i][e.gbutton.button] = now + kTapHoldMs;
        }
    }
    FollowActive();
    UpdateLights(now);
}

// LOCAL (ETM): remap table. ETM_PAD_REMAP="paddle1=y,paddle2=x,misc1=back,touchpad=start" (wins over the setting): an
// extra pad button (DualSense Edge paddles and so on) presses one of the console buttons; a source may be listed twice
// (paddle4=y,paddle4=b is throw). Targets: a b x y white black lt rt start back l3 r3 up down left right.
// Settings pad_paddles: 1 face buttons, 2 combat. DualSense Edge in SDL 3.4: paddle1 = right back button, paddle2 = left
// back button, paddle3 = right Fn, paddle4 = left Fn (SDL_gamepad.c "paddle1:b16,paddle2:b15,paddle3:b14,paddle4:b13").
// Runs under g_lock, so the table can be rebuilt here.
struct ExtraName { const char* n; SDL_GamepadButton b; };
constexpr ExtraName kExtra[] = {{"paddle1", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1}, {"paddle2", SDL_GAMEPAD_BUTTON_LEFT_PADDLE1},
    {"paddle3", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2}, {"paddle4", SDL_GAMEPAD_BUTTON_LEFT_PADDLE2},
    {"misc1", SDL_GAMEPAD_BUTTON_MISC1}, {"touchpad", SDL_GAMEPAD_BUTTON_TOUCHPAD}, {"guide", SDL_GAMEPAD_BUTTON_GUIDE}};
struct Remap { SDL_GamepadButton from; std::string from_name, to; bool down[4]; };
std::vector<Remap> g_remap;
void LoadRemap() {
    static const char* env = std::getenv("ETM_PAD_REMAP");
    static uint32_t loaded_for = ~0u;  // the setting can change in the launcher after the first read
    const uint32_t key = env ? 1000u : etm_pad_paddles + (etm_ps2_controls ? 100u : 0u);
    if (key == loaded_for) return;
    loaded_for = key;
    g_remap.clear();
    const char* text = env;
    if (!text && etm_pad_paddles == 1) text = "paddle1=a,paddle2=x,paddle3=y,paddle4=b";
    if (!text && etm_pad_paddles == 2) text = etm_ps2_controls ? "paddle1=a,paddle2=white,paddle3=r3,paddle4=y,paddle4=b" : "paddle1=a,paddle2=lt,paddle3=r3,paddle4=y,paddle4=b";
    if (text) {
        std::string keep = text;
        for (char* tok = std::strtok(keep.data(), ", "); tok; tok = std::strtok(nullptr, ", ")) {
            char* eq = std::strchr(tok, '=');
            if (!eq) continue;
            *eq = 0;
            for (const ExtraName& n : kExtra)
                if (!std::strcmp(n.n, tok)) g_remap.push_back({n.b, n.n, eq + 1, {}});
        }
    }
    LOGR("input: %zu extra buttons mapped (%s)", g_remap.size(), env ? "ETM_PAD_REMAP" : text ? text : "off");
}
// LOCAL (ETM): the player's own button assignments. Index 0..7 the digital buttons (up down left right start back l3
// r3), 8..15 the analog ones (a b x y rb lb lt rt). The launcher reads the raw pad, so it switches this off.
std::atomic<bool> g_raw{false};
void ApplyBinds(Pad& p) {
    bool any = false;
    for (uint32_t b : etm_pad_bind) any |= b != 0;
    if (!any) return;
    bool down[16];
    uint8_t trig[2] = {p.analog[6], p.analog[7]};
    for (int i = 0; i < 8; i++) down[i] = (p.buttons >> i) & 1;
    for (int i = 0; i < 8; i++) down[8 + i] = p.analog[i] > 40;
    p.buttons = 0;
    for (int i = 0; i < 8; i++) p.analog[i] = 0;
    for (int i = 0; i < 16; i++) {
        if (!down[i]) continue;
        const int t = etm_pad_bind[i] && etm_pad_bind[i] <= 16 ? int(etm_pad_bind[i]) - 1 : i;
        if (t < 8) p.buttons |= uint16_t(1 << t);
        else p.analog[t - 8] = (i >= 14 && t >= 14) ? trig[i - 14] : 0xFF;  // a trigger on a trigger keeps its travel
    }
}

// LOCAL (PON): input::Extras, filled as the port is read
std::atomic<uint32_t> g_extras[4];
template <class Pressed>
void NoteExtras(int port, Pressed pressed) {
    static const SDL_GamepadButton kBits[] = {SDL_GAMEPAD_BUTTON_GUIDE, SDL_GAMEPAD_BUTTON_TOUCHPAD, SDL_GAMEPAD_BUTTON_MISC1,
        SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1, SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, SDL_GAMEPAD_BUTTON_LEFT_PADDLE2};
    uint32_t bits = 0;
    for (int i = 0; i < 7; i++)
        if (pressed(kBits[i])) bits |= 1u << i;
    if (port >= 0 && port < 4) g_extras[port] = bits;
}

// pressed(button) says whether the pad holds that extra button
template <class Pressed>
void ApplyRemap(int port, Pressed pressed, Pad& p) {
    LoadRemap();
    static const char* digital[] = {"up", "down", "left", "right", "start", "back", "l3", "r3"};
    static const char* analog[] = {"a", "b", "x", "y", "black", "white", "lt", "rt"};
    for (Remap& r : g_remap) {
        const bool down = pressed(r.from);
        if (PadLog() && port >= 0 && port < 4 && down != r.down[port])
            LOGR("pad: port %d %s %s -> %s", port + 1, r.from_name.c_str(), down ? "pressed" : "let go", r.to.c_str());
        if (port >= 0 && port < 4) r.down[port] = down;
        if (!down) continue;
        for (int i = 0; i < 8; i++) {
            if (r.to == digital[i]) p.buttons |= uint16_t(1 << i);
            if (r.to == analog[i]) p.analog[i] = 0xFF;
        }
    }
}

// LOCAL (ETM): self-test input on port 1, real controllers ignored while it is set.
//   XBE_PAD_SCRIPT="31:start,35:a,40:r3,41:walk:3,50:y+b"  = at:name[+name...][:seconds held, default 0.12]
// times are seconds after the first read. Names (full list in research/input_pad.md):
//   buttons  a b x y black(rb r1) white(lb l1) lt(l2) rt(r2) start back l3 r3 up down left right
//   sticks   walk walkb walkl walkr (left stick full), look lookl looku lookd (right stick 3/4; look = right)
//   extra    paddle1..paddle4 misc1 touchpad guide (go through the remap table, as a real pad's would)
//   pad2     "the other controller was used": swaps ports 1 and 2 (pad_follow; needs a 2nd pad, ETM_PAD_FAKE=ps5,xbox)
// LOCAL (PON): XBE_PAD_SCRIPT_ANCHOR=1: the script waits (neutral pad) until SetScriptAnchor() and counts from there
static std::atomic<uint64_t> g_script_anchor{0};
static std::atomic<uint64_t> g_script_start{0};  // LOCAL (PON) agent/controls2
// LOCAL (PON) agent/cutcomposite: PON_PAD_LIVE=file: the script is read from that file again while the game runs (same syntax, same clock),
// so a menu can be walked step by step in one run. "<file>.now" holds the script clock. Token "shot" = a capture (PON_BURST long).
void LiveScript(const char*& script) {
    static const char* file = std::getenv("PON_PAD_LIVE");
    if (!file) return;
    // the files on a thread of their own: opened 20 times a second here, they held the game thread up (gaps of 0.1 to 1.9 s in the film runs)
    static std::atomic<const char*> latest{nullptr};
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            std::deque<std::string> kept;  // other threads may still read the text before
            for (;;) {
                if (FILE* f = std::fopen(file, "rb")) {
                    char b[4096];
                    const size_t n = std::fread(b, 1, sizeof b - 1, f);
                    std::fclose(f);
                    std::string text(b, n);
                    while (!text.empty() && uint8_t(text.back()) <= ' ') text.pop_back();
                    if (kept.empty() || kept.back() != text) {
                        kept.push_back(std::move(text));
                        if (kept.size() > 64) kept.pop_front();
                        latest = kept.back().c_str();
                    }
                }
                if (FILE* f = std::fopen((std::string(file) + ".now").c_str(), "wb")) {
                    const uint64_t start = g_script_start.load();
                    std::fprintf(f, "%.2f", start ? double(SDL_GetTicks() - start) / 1000.0 : 0.0);
                    std::fclose(f);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }).detach();
    });
    if (const char* l = latest.load()) script = l;
    static double shot_done = -1;
    static std::mutex m;
    std::lock_guard lock(m);
    const double now = g_script_start.load() ? double(SDL_GetTicks() - g_script_start.load()) / 1000.0 : 0.0;
    for (const char* s = std::strstr(script, ":shot"); s; s = std::strstr(s + 1, ":shot")) {
        const char* a = s;
        while (a > script && a[-1] != ',') a--;
        const double at = std::atof(a);
        if (at <= shot_done || now < at || now > at + 1.0) continue;
        shot_done = at;
        gpu::g_capture = true;
        LOGR("pad script: shot at %.2f", at);
        break;
    }
}
void ScriptedPad(Pad& p) {
    static const char* script = std::getenv("XBE_PAD_SCRIPT");
    if (!script) return;
    LiveScript(script);
    static const uint64_t start = [] { LOGR("pad script: its clock starts now"); return SDL_GetTicks(); }();  // LOCAL (PON): log, to line up other timed tests
    g_script_start.store(start);  // LOCAL (PON) agent/controls2: ScriptSeconds
    double now = double(SDL_GetTicks() - start) / 1000.0;
    static const bool anchored = std::getenv("XBE_PAD_SCRIPT_ANCHOR") != nullptr;  // LOCAL (PON)
    if (anchored) {
        const uint64_t a = g_script_anchor.load();
        if (!a) { p = Pad{}; p.connected = true; return; }
        now = double(SDL_GetTicks() + 1 - a) / 1000.0;
    }
    p = Pad{};  // a held real controller does not disturb the run
    p.connected = true;
    uint32_t extra = 0;
    bool pad2 = false;
    for (const char* s = script; s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
        double at = 0;
        char names[64] = {};
        double held = 0.12;
        if (std::sscanf(s, "%lf:%63[a-z0-9+]:%lf", &at, names, &held) < 2 || now < at || now >= at + held) continue;
        // not strtok: other threads poll too
        for (char* name = names; name && *name;) {
            char* plus = std::strchr(name, '+');
            if (plus) *plus = 0;
            struct Stick { const char* n; int16_t Pad::*axis; int16_t v; };
            static const Stick kSticks[] = {{"walk", &Pad::ly, 32767}, {"walkb", &Pad::ly, -32768},
                                            {"walkl", &Pad::lx, -32768}, {"walkr", &Pad::lx, 32767},
                                            {"look", &Pad::rx, 24000}, {"lookl", &Pad::rx, -24000},
                                            {"looku", &Pad::ry, 24000}, {"lookd", &Pad::ry, -24000},
                                            {"lookh", &Pad::rx, 12000}, {"looklh", &Pad::rx, -12000}};  // LOCAL (PON) agent/smoothqa: half turn speed
            for (const Stick& k : kSticks)
                if (!std::strcmp(name, k.n)) p.*k.axis = k.v;
            static const char* kDigital[] = {"up", "down", "left", "right", "start", "back", "l3", "r3"};
            for (int i = 0; i < 8; i++)
                if (!std::strcmp(name, kDigital[i])) p.buttons |= uint16_t(1 << i);
            static const char* kAnalog[][3] = {{"a", "", ""},          {"b", "", ""},
                                               {"x", "", ""},          {"y", "", ""},
                                               {"black", "rb", "r1"}, {"white", "lb", "l1"},
                                               {"lt", "l2", ""},      {"rt", "r2", ""}};
            for (int i = 0; i < 8; i++)
                for (const char* alias : kAnalog[i])
                    if (*alias && !std::strcmp(name, alias)) p.analog[i] = 0xFF;
            for (const ExtraName& n : kExtra)
                if (!std::strcmp(name, n.n)) extra |= 1u << n.b;
            if (!std::strcmp(name, "pad2")) pad2 = true;
            name = plus ? plus + 1 : nullptr;
        }
    }
    g_script_extra.store(extra);
    NoteExtras(0, [&](SDL_GamepadButton b) { return (extra >> b) & 1; });  // LOCAL (PON)
    g_script_pad2.store(pad2);
    // LOCAL (PON) agent/cutcomposite: g_lock only when the script holds or lets go an extra button: the pump thread keeps it while SDL lists
    // the devices, and every scripted run stood still with it (runs h3_new, h4). A real player's reads never came here
    static std::atomic<bool> extra_was{false};
    if (!extra_was.exchange(extra != 0) && !extra && !std::getenv("ETM_PAD_DRIFT")) return;
    std::lock_guard lock(g_lock);
    ApplyRemap(0, [&](SDL_GamepadButton b) { return (extra >> b) & 1; }, p);
    // LOCAL (ETM) QA 2026-12-17: the drift test needs the script to reach a level, but the script replaces the pad
    // (and so the drift): with ETM_PAD_DRIFT set, add it to the scripted sticks and apply the dead zone after.
    static const bool drift = std::getenv("ETM_PAD_DRIFT") != nullptr;
    if (drift) {
        Drift(p);
        Radial(p.lx, p.ly, DeadZone(false));
        Radial(p.rx, p.ry, DeadZone(true));
    }
}

// LOCAL (PON): co-op self-test: PON_PAD2_SCRIPT drives port 2 (index 1) the way XBE_PAD_SCRIPT drives port 1, same
// syntax and names (buttons, sticks; no extras / pad2). Needs a pad on port 2 (ETM_PAD_FAKE=xbox,xbox). Times count from
// the first read of port 2, or from the last Pad2ScriptRestart() (the co-op code calls it when player 2 is chosen).
std::atomic<uint64_t> g_pad2_origin{0};
void ScriptedPad2(Pad& p) {
    static const char* script = std::getenv("PON_PAD2_SCRIPT");
    if (!script) return;
    uint64_t start = g_pad2_origin.load();
    if (!start) { start = SDL_GetTicks(); g_pad2_origin.store(start); }
    const double now = double(SDL_GetTicks() - start) / 1000.0;
    p = Pad{};
    p.connected = true;
    for (const char* s = script; s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
        double at = 0, held = 0.12;
        char names[64] = {};
        if (std::sscanf(s, "%lf:%63[a-z0-9+]:%lf", &at, names, &held) < 2 || now < at || now >= at + held) continue;
        for (char* name = names; name && *name;) {
            char* plus = std::strchr(name, '+');
            if (plus) *plus = 0;
            struct Stick { const char* n; int16_t Pad::*axis; int16_t v; };
            static const Stick kSticks[] = {{"walk", &Pad::ly, 32767}, {"walkb", &Pad::ly, -32768},
                                            {"walkl", &Pad::lx, -32768}, {"walkr", &Pad::lx, 32767},
                                            {"look", &Pad::rx, 24000}, {"lookl", &Pad::rx, -24000},
                                            {"looku", &Pad::ry, 24000}, {"lookd", &Pad::ry, -24000}};
            for (const Stick& k : kSticks)
                if (!std::strcmp(name, k.n)) p.*k.axis = k.v;
            static const char* kDigital[] = {"up", "down", "left", "right", "start", "back", "l3", "r3"};
            for (int i = 0; i < 8; i++)
                if (!std::strcmp(name, kDigital[i])) p.buttons |= uint16_t(1 << i);
            static const char* kAnalog[][3] = {{"a", "", ""}, {"b", "", ""}, {"x", "", ""}, {"y", "", ""},
                                               {"black", "rb", "r1"}, {"white", "lb", "l1"}, {"lt", "l2", ""}, {"rt", "r2", ""}};
            for (int i = 0; i < 8; i++)
                for (const char* alias : kAnalog[i])
                    if (*alias && !std::strcmp(name, alias)) p.analog[i] = 0xFF;
            name = plus ? plus + 1 : nullptr;
        }
    }
}

// LOCAL (ETM): DualSense adaptive trigger, opt in with ETM_PAD_ADAPTIVE=1. Right trigger gets a "weapon" click
// (trigger effect mode 0x25). Raw DualSense output state (SDL_SendGamepadEffect); UNTESTED on hardware.
void AdaptiveTriggers(SDL_Gamepad* pad) {
    const bool on = etm_pad_adaptive || std::getenv("ETM_PAD_ADAPTIVE");
    if (!on || SDL_GetGamepadType(pad) != SDL_GAMEPAD_TYPE_PS5) return;
    uint8_t s[47] = {};
    s[0] = 0x04;  // enable right trigger effect
    s[10] = 0x25; s[11] = 0x50; s[12] = 0x00; s[13] = 0x04;
    if (!SDL_SendGamepadEffect(pad, s, sizeof s)) LOGW("input: adaptive trigger refused: %s", SDL_GetError());
    for (int i = 0; i < 4; i++)
        if (g_pads[i] == pad) g_adaptive_sent[i] = true;
}

}  // namespace

// LOCAL (PON): see ScriptedPad
void SetScriptAnchor() { uint64_t z = 0; g_script_anchor.compare_exchange_strong(z, SDL_GetTicks() + 1); }

void Init() {
    if (g_sdl) return;  // started already for the game code window
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    // LOCAL (PON) agent/prompts: pad_generic or PON_PAD_GENERIC=1 (see etm_pad_generic)
    const char* gen_env = std::getenv("PON_PAD_GENERIC");
    const bool generic = gen_env ? gen_env[0] == '1' : etm_pad_generic;
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, generic ? "1" : "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, generic ? "1" : "0");
    if (generic) LOGI("input: generic (DirectInput) controllers on; Xbox pads through XInput");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    std::lock_guard lock(g_lock);
    InitFake();  // LOCAL (ETM): simulated pads take their ports before the real ones
    g_sdl = true;
    if (PadLog()) LOGR("pad: feedback log on (XBE_PERF / ETM_PAD_LOG)");
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
}

namespace {

// one port's controller as SDL has it now, dead zones and button maps applied. Under g_lock, after UpdatePads
Pad ReadPort(int port) {
    Pad p;
    if (port >= 0 && port < 4 && g_fake[port]) {
        p.connected = true;  // LOCAL (ETM): simulated, neutral (ETM_PAD_DRIFT offsets it, the dead zone then applies)
        Drift(p);
        Radial(p.lx, p.ly, DeadZone(false));
        Radial(p.rx, p.ry, DeadZone(true));
    }
    if (SDL_Gamepad* pad = port >= 0 && port < 4 ? g_pads[port] : nullptr) {
        p.connected = true;
        constexpr SDL_GamepadButton kButtons[] = {
            SDL_GAMEPAD_BUTTON_DPAD_UP,   SDL_GAMEPAD_BUTTON_DPAD_DOWN,  SDL_GAMEPAD_BUTTON_DPAD_LEFT,
            SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,
            SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
        for (int i = 0; i < 8; i++) p.buttons |= uint16_t(SDL_GetGamepadButton(pad, kButtons[i]) << i);
        // A B X Y black white
        constexpr SDL_GamepadButton kAnalog[] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                                 SDL_GAMEPAD_BUTTON_WEST,  SDL_GAMEPAD_BUTTON_NORTH,
                                                 SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
        for (int i = 0; i < 6; i++) p.analog[i] = SDL_GetGamepadButton(pad, kAnalog[i]) ? 0xFF : 0;
        auto axis = [&](SDL_GamepadAxis a) { return int(SDL_GetGamepadAxis(pad, a)); };
        // 0 to 32767 into 0 to 255
        p.analog[6] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
        p.analog[7] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
        // SDL's sticks have y down
        // not plain negation: -32768 has no positive
        p.lx = int16_t(axis(SDL_GAMEPAD_AXIS_LEFTX));
        p.ly = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_LEFTY));
        p.rx = int16_t(axis(SDL_GAMEPAD_AXIS_RIGHTX));
        p.ry = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_RIGHTY));
        {  // LOCAL (PON): taps seen as events since the last poll stay pressed for kTapHoldMs
            const uint64_t t = SDL_GetTicks();
            auto held = [&](SDL_GamepadButton b) { return port >= 0 && port < 4 && t < g_tap_until[port][b]; };
            for (int i = 0; i < 8; i++) if (held(kButtons[i])) p.buttons |= uint16_t(1 << i);
            for (int i = 0; i < 6; i++) if (held(kAnalog[i])) p.analog[i] = 0xFF;
        }
        RestLog(port, p.lx, p.ly, p.rx, p.ry, axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        Drift(p);
        Radial(p.lx, p.ly, DeadZone(false));  // LOCAL (ETM): the game gets no raw drift
        Radial(p.rx, p.ry, DeadZone(true));
        if (!g_raw) ApplyBinds(p);
        ApplyRemap(port, [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(pad, b); }, p);
        NoteExtras(port, [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(pad, b); });  // LOCAL (PON)
    }
    return p;
}

// LOCAL (PON) agent/cutcomposite: SDL is asked by a thread of its own. When any HID device of the PC comes, goes or resets, SDL lists them
// all again inside SDL_PumpEvents (SDL_hid_enumerate, 0.1 to 1.9 s measured), and that ran in whatever thread asked for the pad: the
// game's (film and game stood still; run f3: 16 times in two minutes) or the renderer's (pad_glyphs.cpp, Family). Now a reader asks this
// thread and waits a few ms at most; while SDL is busy it gets the state from before. Motors go the same way, SDL holds its lock meanwhile.
// It works only when asked, so a game that stops reading its pad still stops the motors. PON_PAD_THREAD=0: as before
struct Pump {
    std::mutex m;  // short: never held across an SDL call
    std::condition_variable ask, done;
    uint64_t asked = 0, made = 0;  // rounds
    uint64_t made_ms = 0, busy_ms = 0;  // SDL ticks: last round's end; the running round's start, 0 none runs
    uint32_t fresh = 0;            // ports read since the last round
    Pad pads[4];
    int family[4] = {};
    bool motors_set[4] = {};
    uint16_t motors[4][2] = {};
    uint32_t old_reads = 0, longest_ms = 0;  // since the running round began: reads that were answered while it ran; the longest whole read
    bool line_due = false;  // a listing just ended, its line is not written yet
};
Pump& ThePump() { static Pump* p = new Pump; return *p; }

// at the end of a whole read (Poll with the script, keyboard and menu hooks behind it), without t.m
void NoteRead(uint64_t from) {
    Pump& t = ThePump();
    std::lock_guard l(t.m);
    const uint64_t now = SDL_GetTicks();
    if (t.busy_ms) t.old_reads++;
    t.longest_ms = std::max(t.longest_ms, uint32_t(now - from));
}

// 100 ms after a listing, so a read that hung until its end is in it too. "stood still" when any read took over 20 ms, or none came back
void LogListing(Pump& t) {
    static uint32_t n = 0, ms = 0, reads = 0;
    static uint64_t due = 0;
    static std::tm w{};
    if (g_listing_ms && !due) {
        const std::time_t at = std::time(nullptr);
        localtime_s(&w, &at);
        ms = g_listing_ms.exchange(0);
        due = SDL_GetTicks() + 100;
        std::lock_guard l(t.m);
        reads = t.old_reads;
        t.line_due = true;
        return;
    }
    g_listing_ms = 0;
    if (!due || SDL_GetTicks() < due) return;
    due = 0;
    uint32_t longest;
    {
        std::lock_guard l(t.m);
        longest = t.longest_ms;
        t.line_due = false;
    }
    if (n++ < 500)
        LOGR("input: device listing %u: the controller library was busy for %u ms until %02d:%02d:%02d; %u reads came back meanwhile, the longest read took %u ms: %s", n, ms,
             w.tm_hour, w.tm_min, w.tm_sec, reads, longest, longest > 20 ? "a reader STOOD STILL" : reads ? "the readers went on" : "nobody read");
}

void PumpThread() {
    Pump& t = ThePump();
    for (;;) {
        uint64_t round;
        uint32_t ports;
        bool set[4];
        uint16_t motors[4][2];
        {
            std::unique_lock l(t.m);
            // UWP PORT: motors run and nobody asks (a level loads): look every 100 ms, so their time can end
            while (!t.ask.wait_for(l, std::chrono::milliseconds(100), [&] { return t.asked != t.made; })) {
                l.unlock();
                {
                    std::lock_guard lock(g_lock);
                    bool on = false;
                    for (int i = 0; i < 4; i++) on = on || (g_pads[i] && ((g_sent[i] && g_sent[i] != ~0u) || g_extra[i][2] || g_extra[i][3]));
                    if (on) UpdatePads();
                }
                l.lock();
            }
            round = t.asked;
            ports = t.fresh;
            t.fresh = 0;
            t.old_reads = 0;
            if (!t.line_due) t.longest_ms = 0;
            t.busy_ms = std::max<uint64_t>(SDL_GetTicks(), 1);
            std::memcpy(set, t.motors_set, sizeof set);
            std::memcpy(motors, t.motors, sizeof motors);
            std::memset(t.motors_set, 0, sizeof t.motors_set);
        }
        Pad pads[4];
        int family[4];
        {
            std::lock_guard lock(g_lock);
            UpdatePads();
            for (int i = 0; i < 4; i++) {
                if (set[i]) {
                    g_rumble[i][0] = motors[i][0], g_rumble[i][1] = motors[i][1];
                    ApplyRumble(i);
                }
                if (ports >> i & 1) RefreshRumble(i);
                pads[i] = ReadPort(i);
                family[i] = SlotFamily(i);
            }
        }
        {
            std::lock_guard l(t.m);
            std::memcpy(t.pads, pads, sizeof pads);
            std::memcpy(t.family, family, sizeof family);
            t.made = round;
            t.made_ms = SDL_GetTicks();
            t.busy_ms = 0;
        }
        t.done.notify_all();
        LogListing(t);
    }
}

void StartPump() {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(PumpThread).detach(); });
}

// a round no older than a millisecond if SDL answers within 4 ms, else the last one. l holds t.m
void Fresh(Pump& t, std::unique_lock<std::mutex>& l) {
    StartPump();
    const uint64_t now = SDL_GetTicks();
    if (t.made && now == t.made_ms) return;
    const bool stuck = t.busy_ms && now - t.busy_ms > 4 && t.made;  // it is listing devices: no use to wait
    // a running round may have read the pads already: ask for one more
    const uint64_t want = t.asked == t.made || t.busy_ms ? t.asked + (t.asked == t.made || t.asked - t.made < 2 ? 1 : 0) : t.asked;
    t.asked = std::max(t.asked, want);
    t.ask.notify_one();
    if (stuck) return;
    t.done.wait_for(l, std::chrono::milliseconds(t.made ? 4 : 3000), [&] { return t.made >= want; });
}

}  // namespace

static Pad PollNow(int port);
Pad Poll(int port) {
    const uint64_t from = SDL_GetTicks();
    const Pad p = PollNow(port);
    if (Threaded()) NoteRead(from);
    return p;
}

static Pad PollNow(int port) {
    Pad p;
    if (Threaded()) {
        Pump& t = ThePump();
        std::unique_lock l(t.m);
        if (port >= 0 && port < 4) t.fresh |= 1u << port;
        Fresh(t, l);
        if (port >= 0 && port < 4) p = t.pads[port];
        // what was held when a listing began stays held; after 3 s of it everything is let go (the pad may be gone), still connected
        if (t.busy_ms && SDL_GetTicks() - t.busy_ms > 3000) {
            const bool on = p.connected;
            p = Pad{};
            p.connected = on;
        }
    } else {
        std::lock_guard lock(g_lock);
        UpdatePads();
        RefreshRumble(port);  // LOCAL (PON)
        p = ReadPort(port);
    }
    if (port == 0) {
        const Pad real = p;  // LOCAL (PON): under a script the real pad is merged on top, neutral real input changes nothing
        ScriptedPad(p);
        if (Scripted() && real.connected && g_pads[0]) {
            static bool logged = false;
            if (!logged) { logged = true; LOGR("input: real pad merged with XBE_PAD_SCRIPT (a real press adds to the script)"); }
            p.buttons |= real.buttons;
            for (int i = 0; i < 8; i++) p.analog[i] = std::max(p.analog[i], real.analog[i]);
            if (real.lx) p.lx = real.lx;
            if (real.ly) p.ly = real.ly;
            if (real.rx) p.rx = real.rx;
            if (real.ry) p.ry = real.ry;
        }
    }
    if (port == 1 && g_fake[1]) ScriptedPad2(p);  // LOCAL (PON): co-op self-test pad 2
    if (port == 0) {  // LOCAL (PON): self-test: PON_PAD_DROP="30:20": port 1's pad is unplugged at 30 s (script clock) for 20 s
        static const char* drop = std::getenv("PON_PAD_DROP");
        double at = 0, len = 0;
        if (drop && std::sscanf(drop, "%lf:%lf", &at, &len) == 2 && ScriptSeconds() >= at && ScriptSeconds() < at + len) p = Pad{};
    }
    // LOCAL (PON) agent/netroom: not in the launcher (raw): the game's pad hooks (netplay, determinism, F10 menu chord) must not
    // run, or settle their start-up state, before the launcher's online choice is armed (main.cpp ArmOnline)
    if (app::kGame.pad && !g_raw) app::kGame.pad(port, p);
    // LOCAL (PON) agent/netdc: in deterministic / online play the game must read the frame's agreed input on every PC; the F1
    // pause is a lockstep event there instead (netplay.cpp: the menu flag holds both games on the same frames)
    if (app::LauncherOverGame() && !app::Deterministic()) {  // LOCAL (ETM): F1 launcher open: the game gets nothing
        const bool on = p.connected;
        p = Pad{};
        p.connected = on;
    }
    return p;
}

void SetRaw(bool on) { g_raw = on; }
void Swap(int a, int b) {  // LOCAL (PON): coop::BindPads
    std::lock_guard lock(g_lock);
    if (a != b) SwapPorts(a, b);
}
// LOCAL (PON) agent/controls2: seconds on the XBE_PAD_SCRIPT clock, -1 before it starts (captures timed to scripted presses)
double ScriptSeconds() {
    // LOCAL (PON) agent/smoothqa: with XBE_PAD_SCRIPT_ANCHOR the script clock counts from the anchor (-1 before it)
    static const bool anchored = std::getenv("XBE_PAD_SCRIPT_ANCHOR") != nullptr;
    const uint64_t s = anchored ? g_script_anchor.load() : g_script_start.load();
    if (!s) return -1.0;
    const int64_t d = int64_t(SDL_GetTicks()) - int64_t(s);  // the anchor is stored one ms ahead: no wrap
    return d < 0 ? 0.0 : double(d) / 1000.0;
}
bool Raw() { return g_raw; }  // LOCAL (PON)
void Pad2ScriptRestart() { g_pad2_origin.store(SDL_GetTicks()); }  // LOCAL (PON): co-op self-test

uint32_t Extras(int port) { return port >= 0 && port < 4 ? g_extras[port].load() : 0; }  // LOCAL (PON)

int Family(int port) {
    if (Threaded()) {  // LOCAL (PON) agent/cutcomposite: the renderer asks this too
        Pump& t = ThePump();
        const uint64_t from = SDL_GetTicks();
        std::unique_lock l(t.m);
        Fresh(t, l);
        const int f = port >= 0 && port < 4 ? t.family[port] : 0;
        l.unlock();
        NoteRead(from);
        return f;
    }
    std::lock_guard lock(g_lock);
    UpdatePads();
    return port >= 0 && port < 4 ? SlotFamily(port) : 0;
}

uint16_t HeldOnAnyController() {
    constexpr std::pair<SDL_GamepadButton, uint16_t> kFaceButtons[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, 0x1000}, {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
        {SDL_GAMEPAD_BUTTON_WEST, 0x4000},  {SDL_GAMEPAD_BUTTON_NORTH, 0x8000}};
    std::lock_guard lock(g_lock);
    UpdatePads();
    uint16_t held = 0;
    for (SDL_Gamepad* pad : g_pads)
        for (auto [button, mask] : kFaceButtons)
            if (pad && SDL_GetGamepadButton(pad, button)) held |= mask;
    return held;
}

// the motors run until set again
// LOCAL (ETM): the game's values are kept per port (a controller plugged in or switched to picks them up) and scaled
// by the rumble strength. Caller: XInputSetState HLE (xdk/xapi.cpp), from the game's pad loop at 0x209EE5.
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    if (Threaded() && port >= 0 && port < 4) {  // LOCAL (PON) agent/cutcomposite: the pump thread hands it to SDL
        Pump& t = ThePump();
        std::unique_lock l(t.m);
        t.motors[port][0] = left, t.motors[port][1] = right;
        t.motors_set[port] = true;
        if (t.asked == t.made || (t.busy_ms && t.asked - t.made < 2)) t.asked++;  // at once, not with the next pad read; no wait for it
        StartPump();
        t.ask.notify_one();
        return;
    }
    std::lock_guard lock(g_lock);
    if (port < 0 || port >= 4) return;
    if (PadLog() && !g_pads[port] && !g_fake[port] && (left != g_rumble[port][0] || right != g_rumble[port][1]))
        LOGR("pad: rumble port %d left %u right %u asked, no controller there", port + 1, unsigned(left), unsigned(right));
    g_rumble[port][0] = left;
    g_rumble[port][1] = right;
    ApplyRumble(port);
}

// LOCAL (PON) agent/haptics: see input.h (src/common/haptics_engine.cpp)
PadKind Kind(int port) {
    PadKind k;
    if (port < 0 || port >= 4) return k;
    std::lock_guard lock(g_lock);  // no UpdatePads: the haptics worker only reads what the game's polls found
    k.family = SlotFamily(port);
    k.fake = g_fake[port] != 0;
    if (SDL_Gamepad* pad = g_pads[port]) {
        k.real = true;
        k.bluetooth = SDL_GetGamepadConnectionState(pad) == SDL_JOYSTICK_CONNECTION_WIRELESS;
        k.vendor = SDL_GetGamepadVendor(pad);
        k.product = SDL_GetGamepadProduct(pad);
    }
    return k;
}

bool SendPadEffect(int port, const uint8_t* state, int size) {
    if (port < 0 || port >= 4 || g_feedback_stopped) return false;
    std::lock_guard lock(g_lock);
    SDL_Gamepad* pad = g_pads[port];
    if (!pad || SDL_GetGamepadType(pad) != SDL_GAMEPAD_TYPE_PS5) return false;
    g_adaptive_sent[port] = true;  // StopAllFeedback frees the triggers on exit and crash
    return SDL_SendGamepadEffect(pad, state, size);
}

void SetExtraRumble(int port, uint16_t low, uint16_t high, uint16_t trig_left, uint16_t trig_right) {
    if (port < 0 || port >= 4) return;
    std::lock_guard lock(g_lock);
    uint16_t* e = g_extra[port];
    const bool motors = e[0] != low || e[1] != high, triggers = e[2] != trig_left || e[3] != trig_right;
    e[0] = low; e[1] = high; e[2] = trig_left; e[3] = trig_right;
    if (motors) ApplyRumble(port);
    if (triggers && g_pads[port] && !g_feedback_stopped) {
        SDL_RumbleGamepadTriggers(g_pads[port], trig_left, trig_right, (trig_left || trig_right) ? kRumbleMs : 0);
        if (trig_left || trig_right) g_rumbled[port] = true;
    }
}

// LOCAL (PON): motors and trigger effects off on every pad, for crash and exit paths. No wait for g_lock if another thread
// holds it (a crash may have left it taken); SDL writes PlayStation reports on its own thread, so wait_ms gives it time
// to send before the process ends.
void StopAllFeedback(const char* why, uint32_t wait_ms) {
    if (g_feedback_stopped.exchange(true)) return;
    if (!g_sdl) return;
    std::unique_lock lock(g_lock, std::try_to_lock);
    int n = 0;
    for (int i = 0; i < 4; i++) {
        SDL_Gamepad* pad = g_pads[i];
        if (!pad || !(g_rumbled[i] || g_adaptive_sent[i])) continue;
        SDL_RumbleGamepad(pad, 0, 0, 0);
        SDL_RumbleGamepadTriggers(pad, 0, 0, 0);
        if (g_adaptive_sent[i] && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5) {
            uint8_t s[47] = {};
            s[0] = 0x04 | 0x08;  // right and left trigger effects
            s[10] = 0x05;        // right: off
            s[21] = 0x05;        // left: off
            SDL_SendGamepadEffect(pad, s, sizeof s);
        }
        g_sent[i] = 0;
        n++;
    }
    LOGI("pad: feedback stopped on %d controller(s) (%s)%s", n, why ? why : "", lock.owns_lock() ? "" : ", input lock was held");
    if (n && wait_ms) SDL_Delay(wait_ms);
}

}  // namespace input
