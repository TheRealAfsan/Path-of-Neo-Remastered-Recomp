// Keyboard and mouse for Path of Neo (the original is pad only). The keys feed the game's polled pad
// (app::kGame.pad -> KeyboardPad), so the game sees an ordinary Xbox pad. research/controls.md has the design and the
// pad layout the defaults assume.
//
// Defaults (settings.toml [keys], every one rebindable by name, see kActions):
//   The PC game's own: W A S D, mouse look, Space jump, LMB strike (with a gun in hand also fire), RMB special attack, Ctrl evade,
//   Shift Focus, Tab action, Q weapon strip, T throw, F draw / holster, 3 4 2 weapons, C code vision; numpad 4 5 6 Enter and
//   7 9 8 2 (camera) as alternates. Ours: MMB lock on, Esc pause, M Back, Enter / Backspace / arrows in menus, F9 mouse on/off.
// Keys count only while the game window has the focus and the launcher (F1) is closed. Real pad input is kept: keys are
// added to it (buttons OR, sticks added when the pad's are at rest).
// Self-test: PON_KB_SCRIPT="97:shift+w:2,101:mr:1.5" = at:name[+name]:seconds, seconds after the first pad read.
//   names: the key names of kActions' defaults (w space lmb ...), mr ml mu md = the mouse at 600 counts a second.
#define NOMINMAX
#include <windows.h>

#include <toml++/toml.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "app/app.h"
#include "app/coop_settings.h"
#include "app/launcher_api.h"
#include "common/features.h"
#include "core/input.h"
#include "core/log.h"

bool PonShortcutsOpen();  // shortcuts.cpp
bool PonLevelSelectOpen();  // levelselect_ui.cpp (LOCAL (PON))
int PonLayoutAnalog(int analog);  // src/game/movement.cpp: pad_layout
bool PonGunInHand(int player);    // src/game/haptics.cpp

namespace {

enum Target : uint8_t { kNone, kLX, kLY, kRX, kRY, kBtn, kAna, kSpecial };
enum Special { kMouseToggle };

struct Action {
    const char* name;  // settings key under [keys]
    const char* def;   // default key name
    Target kind;
    int a;             // stick: +1/-1 direction; button: bit in Pad::buttons; analog: index in Pad::analog
};
// Pad::buttons bits: up down left right start back l3 r3. analog: A B X Y black white LT RT
constexpr Action kActions[] = {
    // LOCAL (PON) agent/coopsweep: the PC game's own default keys (the user's table and its manual, "CONTROLS"), on the Xbox pad
    // the port has: Strike = Y, Special = B, Evade = X, Focus = LT, Action / link-up = Black, throw = RT.
    {"forward", "W", kLY, +1},      {"back", "S", kLY, -1},        {"left", "A", kLX, -1},       {"right", "D", kLX, +1},
    {"jump", "Space", kAna, 0},     {"attack", "LMB", kAna, 3},    {"kick", "RMB", kAna, 1},     {"interact", "Q", kAna, 1},
    {"focus", "Shift", kAna, 6},    {"guard", "Ctrl", kAna, 2},    {"dodge", "Tab", kAna, 4},    {"special", "F", kBtn, 1},
    {"left_stick_click", "C", kBtn, 6}, {"right_stick_click", "MMB", kBtn, 7},
    {"pause", "Esc", kBtn, 4},      {"back_button", "M", kBtn, 5},
    {"accept", "Enter", kAna, 0},   {"cancel", "Backspace", kAna, 1},
    {"dpad_up", "Up", kBtn, 0},     {"dpad_down", "Down", kBtn, 1}, {"dpad_left", "Left", kBtn, 2}, {"dpad_right", "Right", kBtn, 3},
    {"throw", "T", kAna, 7},        {"weapon_left", "3", kBtn, 2},  {"weapon_right", "4", kBtn, 3}, {"weapon_swap", "2", kBtn, 0},
    {"mouse_toggle", "F9", kSpecial, kMouseToggle},
};
constexpr int kCount = int(sizeof kActions / sizeof kActions[0]);

bool g_keyboard = true;               // keyboard_mouse
uint32_t g_sensitivity = 100;         // mouse_sensitivity, percent
bool g_invert_y = false;              // mouse_invert_y
bool g_mouse_on = true;               // mouse_look, F9 flips it while playing
uint32_t g_vk[kCount] = {};           // resolved virtual keys
std::string g_names[kCount];          // names as written in the settings file

constexpr float kStickCounts = 1400.0f;  // counts a second that push the stick all the way, at 100 %

std::mutex g_mu;
double g_total_x = 0, g_total_y = 0;  // raw mouse counts ever
std::atomic<bool> g_grab{false};
std::atomic<bool> g_num_enter{false};  // LOCAL (PON): numpad Enter is down

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool Focused() { return app::Window() && GetForegroundWindow() == static_cast<HWND>(app::Window()); }

struct Named { const char* n; int vk; };
constexpr Named kNamed[] = {{"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Return", VK_RETURN}, {"Esc", VK_ESCAPE}, {"Escape", VK_ESCAPE},
                            {"Tab", VK_TAB}, {"Backspace", VK_BACK}, {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL}, {"Control", VK_CONTROL},
                            {"Alt", VK_MENU}, {"CapsLock", VK_CAPITAL}, {"Up", VK_UP}, {"Down", VK_DOWN}, {"Left", VK_LEFT},
                            {"Right", VK_RIGHT}, {"Insert", VK_INSERT}, {"Delete", VK_DELETE}, {"Home", VK_HOME}, {"End", VK_END},
                            {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT}, {"LMB", VK_LBUTTON}, {"RMB", VK_RBUTTON}, {"MMB", VK_MBUTTON},
                            {"Mouse4", VK_XBUTTON1}, {"Mouse5", VK_XBUTTON2}, {"LShift", VK_LSHIFT}, {"RShift", VK_RSHIFT},
                            {"LCtrl", VK_LCONTROL}, {"RCtrl", VK_RCONTROL}, {"Num0", VK_NUMPAD0}, {"Num1", VK_NUMPAD1}, {"Num2", VK_NUMPAD2},
                            {"Num3", VK_NUMPAD3}, {"Num4", VK_NUMPAD4}, {"Num5", VK_NUMPAD5}, {"Num6", VK_NUMPAD6}, {"Num7", VK_NUMPAD7},
                            {"Num8", VK_NUMPAD8}, {"Num9", VK_NUMPAD9}, {"None", 0}};

int ParseKey(const std::string& s, bool& ok) {
    ok = true;
    for (const Named& n : kNamed)
        if (!_stricmp(s.c_str(), n.n)) return n.vk;
    if (s.size() == 1 && std::isalnum(uint8_t(s[0]))) return std::toupper(uint8_t(s[0]));
    if ((s[0] == 'F' || s[0] == 'f') && s.size() >= 2 && s.size() <= 3) {
        int f = std::atoi(s.c_str() + 1);
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    if (s.size() > 1 && s.size() <= 4 && std::isdigit(uint8_t(s[0]))) return std::atoi(s.c_str());  // a raw virtual key code
    ok = false;
    return 0;
}

void ResolveKeys() {
    for (int i = 0; i < kCount; i++) {
        bool ok;
        const std::string& n = g_names[i].empty() ? std::string(kActions[i].def) : g_names[i];
        g_vk[i] = uint32_t(ParseKey(n, ok));
        if (!ok) {
            LOGW("keyboard: key '%s' for %s is not known, using %s", n.c_str(), kActions[i].name, kActions[i].def);
            g_vk[i] = uint32_t(ParseKey(kActions[i].def, ok));
        }
    }
}

// LOCAL (PON): self-test: PON_KB_FAKE="5:space:0.3,9:lmb:1" stands in for GetAsyncKeyState and the window focus only, so
// the real read path runs (unlike PON_KB_SCRIPT). Seconds on the XBE_PAD_SCRIPT clock (input::ScriptSeconds).
const char* FakeSpec() { static const char* s = std::getenv("PON_KB_FAKE"); return s; }
bool KeyDown(int vk) {
    if (!FakeSpec()) return (GetAsyncKeyState(vk) & 0x8000) != 0;
    const double now = input::ScriptSeconds();
    for (const char* s = FakeSpec(); s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
        double at = 0, len = 0.12;
        char names[64] = {};
        if (std::sscanf(s, "%lf:%63[A-Za-z0-9+]:%lf", &at, names, &len) < 2 || now < at || now >= at + len) continue;
        for (char* n = names; n && *n;) {
            char* plus = std::strchr(n, '+');
            if (plus) *plus = 0;
            bool ok;
            if (ParseKey(n, ok) == vk && ok) return true;
            n = plus ? plus + 1 : nullptr;
        }
    }
    return false;
}
bool KeysOn() { return FakeSpec() || Focused(); }

// the keys held now (a bit per action); a script replaces the real keyboard
uint32_t HeldKeys() {
    static const char* script = std::getenv("PON_KB_SCRIPT");
    uint32_t held = 0;
    if (script) {
        static const double start = Now();
        static double last = start;
        const double now = Now() - start, dt = std::min(Now() - last, 0.1);
        last = Now();
        for (const char* s = script; s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
            double at = 0, len = 0.12;
            char names[64] = {};
            if (std::sscanf(s, "%lf:%63[A-Za-z0-9+]:%lf", &at, names, &len) < 2 || now < at || now >= at + len) continue;
            for (char* n = names; n && *n;) {
                char* plus = std::strchr(n, '+');
                if (plus) *plus = 0;
                const double step = 600.0 * dt;
                std::lock_guard lock(g_mu);
                if (!_stricmp(n, "mr")) g_total_x += step;
                else if (!_stricmp(n, "ml")) g_total_x -= step;
                else if (!_stricmp(n, "md")) g_total_y += step;
                else if (!_stricmp(n, "mu")) g_total_y -= step;
                else
                    for (int i = 0; i < kCount; i++) {
                        bool ok;
                        if (g_vk[i] && int(g_vk[i]) == ParseKey(n, ok) && ok) held |= 1u << i;
                    }
                n = plus ? plus + 1 : nullptr;
            }
        }
        return held;
    }
    if (!KeysOn() || KeyDown(VK_MENU)) return 0;  // Alt+Tab, Alt+Enter belong to Windows
    if (PonShortcutsOpen() || PonLevelSelectOpen()) return 0;  // the H menu has the keys (shortcuts.cpp); the pad still plays
    for (int i = 0; i < kCount; i++)
        if (g_vk[i] && KeyDown(int(g_vk[i]))) held |= 1u << i;
    return held;
}

// mouse speed as a stick, smoothed over a couple of reads. g_mu held
void MouseStick(float& x, float& y) {
    static double at = 0, px = 0, py = 0;
    static float vx = 0, vy = 0;
    const double now = Now(), dt = now - at;
    if (dt > 0.012) {
        const float gain = float(std::clamp(g_sensitivity, 10u, 400u) / 100.0 / kStickCounts);
        const float nx = dt > 0.2 ? 0.0f : float((g_total_x - px) / dt) * gain, ny = dt > 0.2 ? 0.0f : float((g_total_y - py) / dt) * gain;
        vx += (nx - vx) * 0.6f;
        vy += (ny - vy) * 0.6f;
        if (std::fabs(vx) < 0.01f) vx = 0;
        if (std::fabs(vy) < 0.01f) vy = 0;
        at = now; px = g_total_x; py = g_total_y;
    }
    x = std::clamp(vx, -1.0f, 1.0f);
    y = std::clamp(vy, -1.0f, 1.0f);
}

int16_t Axis(float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f); }

// LOCAL (PON): local co-op, player 2 on the keyboard (coop_p2_pad = keyboard, or automatic with one controller, which is player 1's).
// Player 1 has a controller: player 2 gets the WHOLE keyboard and mouse, the same keys as in a one-player game ([keys], mouse look).
//   While player 2 is not being played (menus, pause, cutscenes, before the level) the keys go to port 0 as always, so they still work there;
//   Pause and the menu keys' Start / Back always go to port 0, whose owner the game's pause menu follows.
// No controller at all: the two share the keyboard: player 1 WASD + mouse, player 2 the fixed map of Keyboard2Pad (arrows, right Shift
//   Focus, numpad acts); the arrow keys are then no longer P1's D-pad.
// Self-test: PON_KB2_SCRIPT="30:up:3,34:num1:1" (key names as above, seconds after the first read).
std::atomic<bool> g_pad_there[4];         // a controller (real or simulated) is on that port, seen at the last poll
std::atomic<uint64_t> g_p2_played{0};     // GetTickCount64 of player 2's last update (PonP2Played)
// LOCAL (PON), the user: in local co-op the keyboard and mouse stay player 2's for the whole session: once player 1 had a
// controller beside her, losing it (a Bluetooth pad asleep) does not hand the keys or mouse to player 1
std::atomic<bool> g_p1_locked{false};
bool P2Keyboard() {
    static const bool env = std::getenv("PON_COOP_P2_PAD") && !_stricmp(std::getenv("PON_COOP_P2_PAD"), "keyboard");
    if (env) return true;
    if (app::coop::Get().mode != app::coop::kLocal) return false;
    const uint32_t pad = app::coop::P2PadPlay();
    if (pad == app::coop::kP2Auto) return (g_pad_there[0] || g_p1_locked) && !g_pad_there[1] && !g_pad_there[2] && !g_pad_there[3];
    return pad == app::coop::kP2Keyboard;
}
// player 2 owns the whole keyboard and mouse (player 1 is on a controller)
bool P2WholeKeyboard() { return P2Keyboard() && (g_pad_there[0] || g_p1_locked); }
std::atomic<uint32_t> g_polls_since_p2{1000};  // reads of port 0 since then
std::atomic<bool> g_p1_keys{false};        // LOCAL (PON) agent/coopsweep: player 1 last used the keyboard or mouse (his prompts)
input::Pad g_pad1_state{};                 // the first controller, when it is player 2's (coop_p2_pad = pad1)
// LOCAL (PON) agent/coopsweep: player 2 chosen to have the first controller: player 1 plays keyboard and mouse. The controller's
// state then goes to port 1 (hers), port 0 keeps the keys alone
bool P2OnPad1() { return app::coop::Get().mode == app::coop::kLocal && app::coop::P2PadPlay() == app::coop::kP2Pad1; }
// LOCAL (PON): the player's own choice in the launcher (coop_p1_pad): the keyboard and mouse alone, or (online) a controller alone
bool P1OnlyKeys() { return app::coop::P1PadPlay() == app::coop::kP2Keyboard && !P2OnPad1(); }
bool P1OnlyPad() { return app::coop::OnlineSide() >= 0 && app::coop::P1PadPlay() == app::coop::kP2Pad1; }
bool PadUsed(const input::Pad& p) {
    bool used = p.buttons != 0;
    for (int i = 0; i < 8; i++) used |= p.analog[i] > 60;
    for (int v : {int(p.lx), int(p.ly), int(p.rx), int(p.ry)}) used |= v > 14000 || v < -14000;
    return used;
}
// both must run out: after one long frame (a hitch) the time alone would hand a held key to player 1 for a frame (run k2auto, 42.95 s)
// LOCAL (PON), the user: "locked to that controller always": both players on controllers. Player 1 had one, so the keys and mouse
// never play him, also when it drops; they still work the menus
bool P1BoundTwoPads() { return app::coop::Get().mode == app::coop::kLocal && g_p1_locked && !P2Keyboard() && !P2OnPad1(); }
bool P2PlayedNow() { return GetTickCount64() - g_p2_played.load(std::memory_order_relaxed) < 250 || g_polls_since_p2.load(std::memory_order_relaxed) < 20; }
void Keyboard2Pad(input::Pad& p) {
    struct K { int vk; Target kind; int a; };
    static const K kMap[] = {{VK_UP, kLY, +1}, {VK_DOWN, kLY, -1}, {VK_LEFT, kLX, -1}, {VK_RIGHT, kLX, +1},
                             // LOCAL (PON): the PC game's numpad alternates: 4 strike, 5 special, 6 evade, 7 9 8 2 camera
                             {VK_NUMPAD0, kAna, 0}, {VK_NUMPAD4, kAna, 3}, {VK_NUMPAD5, kAna, 1}, {VK_NUMPAD6, kAna, 2},
                             {VK_RSHIFT, kAna, 6}, {VK_RCONTROL, kAna, 7}, {VK_NUMPAD1, kAna, 4}, {VK_NUMPAD3, kBtn, 1},
                             {VK_NUMPAD7, kRX, -1}, {VK_NUMPAD9, kRX, +1}, {VK_NUMPAD8, kRY, +1}, {VK_NUMPAD2, kRY, -1},
                             {VK_DECIMAL, kBtn, 4}};
    static const char* script = std::getenv("PON_KB2_SCRIPT");
    static const double start = Now();
    float lx = 0, ly = 0;
    for (const K& k : kMap) {
        bool down = false;
        if (script) {
            const double now = Now() - start;
            for (const char* s = script; s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
                double at = 0, len = 0.12;
                char name[32] = {};
                bool ok;
                if (std::sscanf(s, "%lf:%31[A-Za-z0-9]:%lf", &at, name, &len) < 2 || now < at || now >= at + len) continue;
                if (k.vk == ParseKey(name, ok) && ok) down = true;
                if (!_stricmp(name, "rshift") && k.vk == VK_RSHIFT) down = true;
            }
        } else {
            down = KeysOn() && !KeyDown(VK_MENU) && KeyDown(k.vk);
        }
        if (!down) continue;
        switch (k.kind) {
            case kLX: lx += float(k.a); break;
            case kLY: ly += float(k.a); break;
            case kRX: p.rx = Axis(float(k.a)); break;
            case kRY: p.ry = Axis(float(k.a)); break;
            case kBtn: p.buttons |= uint16_t(1 << k.a); break;
            case kAna:
                p.analog[PonLayoutAnalog(k.a)] = 0xFF;
                if (k.vk == VK_NUMPAD4 && PonGunInHand(1)) p.analog[PonLayoutAnalog(7)] = 0xFF;
                break;
            default: break;
        }
    }
    const float len = std::sqrt(lx * lx + ly * ly);
    if (len > 0 && p.lx == 0 && p.ly == 0) { p.lx = Axis(lx / len); p.ly = Axis(ly / len); }
    p.connected = true;
}

}  // namespace
// LOCAL (PON) agent/split60: player 2's button pictures (gpu/pad_glyphs.cpp)
bool PonP2OnKeyboard() { return P2Keyboard(); }
bool PonP1PadLost() { return app::coop::Get().mode == app::coop::kLocal && g_p1_locked && !g_pad_there[0] && !P2OnPad1(); }
bool PonP2TookPad1() { return P2OnPad1(); }
#ifdef PON_UWP  // UWP PORT: no keyboard player on the Xbox (it kept the rumble off)
bool PonP1OnKeyboard() { return false; }
#else
bool PonP1OnKeyboard() { return g_keyboard && !P2WholeKeyboard() && !P1BoundTwoPads() && !P1OnlyPad() && (g_p1_keys || !g_pad_there[0]); }
#endif
int PonP1Key(int glyph) {
    static const int kAnaOf[] = {0, 1, 2, 3, 5, 4, 6, 7}, kBtnOf[] = {5, 4, -1, 0, 1, -1};
    if (glyph < 0 || glyph >= 14) return 0;
    const Target kind = glyph < 8 ? kAna : kBtn;
    const int want = glyph < 8 ? kAnaOf[glyph] : kBtnOf[glyph - 8];
    for (int i = 0; want >= 0 && i < kCount; i++)
        if (kActions[i].kind == kind && g_vk[i] && (kind == kAna ? PonLayoutAnalog(kActions[i].a) : kActions[i].a) == want) return int(g_vk[i]);
    return 0;
}
int PonP2Key(int glyph) {
    // gpu::padglyphs::Glyph -> analog index (A B X Y black white LT RT) or button bit
    static const int kAnaOf[] = {0, 1, 2, 3, 5, 4, 6, 7}, kBtnOf[] = {5, 4, -1, 0, 1, -1};
    if (glyph < 0 || glyph >= 14) return 0;
    const Target kind = glyph < 8 ? kAna : kBtn;
    const int want = glyph < 8 ? kAnaOf[glyph] : kBtnOf[glyph - 8];
    if (want < 0) return 0;
    if (P2WholeKeyboard()) {
        for (int i = 0; i < kCount; i++)
            if (kActions[i].kind == kind && g_vk[i] && (kind == kAna ? PonLayoutAnalog(kActions[i].a) : kActions[i].a) == want) return int(g_vk[i]);
        return 0;
    }
    static const struct { int vk; Target kind; int a; } kMap2[] = {{VK_NUMPAD0, kAna, 0}, {VK_NUMPAD4, kAna, 3}, {VK_NUMPAD5, kAna, 1}, {VK_NUMPAD6, kAna, 2},
        {VK_RSHIFT, kAna, 6}, {VK_RCONTROL, kAna, 7}, {VK_NUMPAD1, kAna, 4}, {VK_NUMPAD3, kBtn, 1}, {VK_DECIMAL, kBtn, 4}};  // Keyboard2Pad's
    for (const auto& k : kMap2) if (k.kind == kind && (kind == kAna ? PonLayoutAnalog(k.a) : k.a) == want) return k.vk;
    return 0;
}
const char* PonKeyLabel(int vk);
const char* PonStartKeyName() {  // LOCAL (PON) agent/skip: the key of the pad's Start, for the skip hint
    if (!g_keyboard) return "";
    for (int i = 0; i < kCount; i++)
        if (kActions[i].kind == kBtn && kActions[i].a == 4) return PonKeyLabel(int(g_vk[i]));
    return "";
}
const char* PonKeyLabel(int vk) {
    static const struct { int vk; const char* s; } kShort[] = {{VK_SPACE, "SPACE"}, {VK_RETURN, "ENTER"}, {VK_ESCAPE, "ESC"}, {VK_TAB, "TAB"}, {VK_BACK, "BKSP"},
        {VK_SHIFT, "SHIFT"}, {VK_LSHIFT, "SHIFT"}, {VK_RSHIFT, "SHIFT"}, {VK_CONTROL, "CTRL"}, {VK_LCONTROL, "CTRL"}, {VK_RCONTROL, "CTRL"}, {VK_CAPITAL, "CAPS"},
        {VK_UP, "UP"}, {VK_DOWN, "DOWN"}, {VK_LEFT, "LEFT"}, {VK_RIGHT, "RIGHT"}, {VK_INSERT, "INS"}, {VK_DELETE, "DEL"}, {VK_HOME, "HOME"}, {VK_END, "END"},
        {VK_PRIOR, "PGUP"}, {VK_NEXT, "PGDN"}, {VK_LBUTTON, "LMB"}, {VK_RBUTTON, "RMB"}, {VK_MBUTTON, "MMB"}, {VK_XBUTTON1, "M4"}, {VK_XBUTTON2, "M5"},
        {VK_NUMPAD0, "NUM0"}, {VK_NUMPAD1, "NUM1"}, {VK_NUMPAD2, "NUM2"}, {VK_NUMPAD3, "NUM3"}, {VK_NUMPAD4, "NUM4"}, {VK_NUMPAD5, "NUM5"}, {VK_NUMPAD6, "NUM6"},
        {VK_NUMPAD7, "NUM7"}, {VK_NUMPAD8, "NUM8"}, {VK_NUMPAD9, "NUM9"}, {VK_F1, "F1"}, {VK_F2, "F2"}, {VK_F3, "F3"}, {VK_F4, "F4"}, {VK_F5, "F5"}, {VK_F6, "F6"}};
    for (const auto& k : kShort) if (k.vk == vk) return k.s;
    static char one[256][2] = {};
    if (vk > 0 && vk < 256 && std::isalnum(vk)) { one[vk][0] = char(vk); return one[vk]; }
    return "";
}
namespace {

void KeyboardPad(int port, input::Pad& p) {
    if (port < 0 || port > 3) return;
    g_pad_there[port] = p.connected;  // LOCAL (PON): before any key makes the port look connected
    if (app::coop::Get().mode != app::coop::kLocal) g_p1_locked = false;
    else if (g_keyboard && g_pad_there[0] && !P2OnPad1() && !g_p1_locked.exchange(true))
        LOGR("keyboard: player 1 is bound to the controller");
    if (port == 0 && g_polls_since_p2.load(std::memory_order_relaxed) < 1000) g_polls_since_p2.fetch_add(1, std::memory_order_relaxed);
    if (!g_keyboard || app::LauncherOverGame()) { g_grab = false; return; }
    if (port == 0 && P1OnlyKeys()) {  // the controllers play nobody
        p = input::Pad{};
        p.connected = true;
        g_p1_keys = true;
    }
    if (P2OnPad1()) {
        if (port == 0) {
            g_pad1_state = p;
            p = input::Pad{};
            p.connected = true;
            g_p1_keys = true;
        } else if (port == 1 && g_pad1_state.connected) p = g_pad1_state;
    } else if (port == 0 && !P2PlayedNow() && PadUsed(p)) g_p1_keys = false;
    // LOCAL (PON): whose the keys are now (see P2Keyboard)
    const bool whole = P2WholeKeyboard(), to_p2 = whole && P2PlayedNow();
    if (port == 0 && app::coop::Get().mode == app::coop::kLocal) {  // LOCAL (PON): for a player's report: why the keys are whose
        static int was = -1;
        static int n = 0;
        const int now = int(app::coop::P2PadPlay()) | g_pad_there[0] << 4 | g_pad_there[1] << 5 | g_pad_there[2] << 6 | g_pad_there[3] << 7 | to_p2 << 8;
        if (now != was && n++ < 100)
            LOGR("keyboard: co-op route: p2_pad %u, controllers on ports %d%d%d%d, player 2 on the keyboard %d, has it now %d", app::coop::P2PadPlay(),
                 int(g_pad_there[0]), int(g_pad_there[1]), int(g_pad_there[2]), int(g_pad_there[3]), int(P2Keyboard()), int(to_p2));
        was = now;
    }
    if (port == 1 && whole) p.connected = true;  // also while the keys are player 1's: the port must not come and go
    if (port == 1 && !whole && P2Keyboard()) { Keyboard2Pad(p); return; }
    static uint32_t start_back = 0;  // Start / Back held on the keys while player 2 plays
    // LOCAL (PON): player 1's controller is gone: port 0 stays there with nothing pressed, and the game is paused once (Start
    // for 150 ms, only while the level plays: in a cutscene Start would skip it)
    const bool two = P1BoundTwoPads(), only_pad = P1OnlyPad(), lost = (whole || two) && !g_pad_there[0];
    if (port == 0) {
        static bool was_there = false;
        static uint64_t press_until = 0;
        if (was_there && !g_pad_there[0] && (whole || two)) {
            LOGR("keyboard: player 1's controller is gone (the keys never play him, pause %d)", int(P2PlayedNow()));
            if (P2PlayedNow()) press_until = GetTickCount64() + 150;
        } else if (!was_there && g_pad_there[0] && g_p1_locked)
            LOGR("keyboard: player 1's controller is there");
        was_there = g_pad_there[0];
        if (lost) p.connected = true;
        if (GetTickCount64() < press_until) p.buttons |= 0x10;
    }
    if (port == 0 && to_p2) {
        for (int i = 0; i < kCount; i++)
            if ((start_back >> i & 1) && kActions[i].kind == kBtn) p.buttons |= uint16_t(1 << kActions[i].a);
        return;
    }
    if (port != (to_p2 ? 1 : 0)) return;
    uint32_t held = HeldKeys();
    if (!std::getenv("PON_KB_SCRIPT")) {  // LOCAL (PON) agent/coopsweep: the PC game's numpad alternates (4 strike, 5 special, 6 evade, Enter Focus)
        static const struct { int vk; const char* action; } kAlt[] = {{VK_NUMPAD4, "attack"}, {VK_NUMPAD5, "kick"}, {VK_NUMPAD6, "guard"}, {0, "focus"}};
        const bool numpad_is_p2 = P2Keyboard() && !whole, num_enter = g_num_enter && KeysOn();
        for (int i = 0; i < kCount; i++) {
            if (num_enter && !std::strcmp(kActions[i].name, "accept")) held &= ~(1u << i);
            for (const auto& a : kAlt)
                if (!numpad_is_p2 && !std::strcmp(kActions[i].name, a.action) && (a.vk ? KeysOn() && KeyDown(a.vk) : num_enter)) held |= 1u << i;
        }
    }
    if (port == 0 && (lost || only_pad || (two && P2PlayedNow())))  // LOCAL (PON): menus only, never player 1's movement or actions
        for (int i = 0; i < kCount; i++) {
            const char* a = kActions[i].name;
            if (std::strcmp(a, "pause") && std::strcmp(a, "back_button") && std::strcmp(a, "accept") && std::strcmp(a, "cancel") && std::strncmp(a, "dpad_", 5)) held &= ~(1u << i);
        }
    if (P2Keyboard() && !whole) for (int i = 0; i < kCount; i++) if (!std::strncmp(kActions[i].name, "dpad_", 5)) held &= ~(1u << i);  // LOCAL (PON): arrows are player 2's
    start_back = 0;
    if (to_p2)  // LOCAL (PON): Start and Back open the game's own menus: player 1's port
        for (int i = 0; i < kCount; i++)
            if ((held >> i & 1) && kActions[i].kind == kBtn && (kActions[i].a == 4 || kActions[i].a == 5)) { start_back |= 1u << i; held &= ~(1u << i); }
    {   // LOCAL (PON)
        static int was = -1;
        if (was != int(to_p2)) { was = int(to_p2); static int n = 0; if (n++ < 40) LOGR("keyboard: the keys and mouse now play player %d", to_p2 ? 2 : 1); }
    }
    if (!to_p2 && held) g_p1_keys = true;
    if (app::coop::Get().mode == app::coop::kLocal && (to_p2 || port == 1)) {  // LOCAL (PON): p2diag, a player's report
        static uint32_t was = 0;
        static uint64_t at = 0;
        static int n = 0;
        if (held != was && GetTickCount64() - at >= 100 && n < 1500) {
            was = held, at = GetTickCount64(), n++;
            LOGR("p2diag: keys %07x (bit = action in keyboard.cpp's table) go to port %d", held, port);
        }
    }
    static uint32_t last_held = 0;
    static int logged = 0;
    if (held != last_held && logged++ < 300) LOGI("keyboard: keys %06x -> %06x", last_held, held);
    last_held = held;
    // F9 flips the mouse on a press
    static bool toggle_was = false;
    const bool toggle = held >> (kCount - 1) & 1;
    if (toggle && !toggle_was) {
        g_mouse_on = !g_mouse_on;
        LOGI("keyboard: mouse look %s", g_mouse_on ? "on" : "off");
    }
    toggle_was = toggle;
    float lx = 0, ly = 0;
    for (int i = 0; i < kCount; i++) {
        if (!(held >> i & 1)) continue;
        const Action& a = kActions[i];
        // LOCAL (PON) agent/coopsweep: the PC game's one button "strike / draw and fire": with a gun in hand it fires too
        if (!std::strcmp(a.name, "attack") && PonGunInHand(to_p2)) p.analog[PonLayoutAnalog(7)] = 0xFF;
        switch (a.kind) {
            case kLX: lx += float(a.a); break;
            case kLY: ly += float(a.a); break;
            case kBtn: p.buttons |= uint16_t(1 << a.a); break;
            case kAna: p.analog[PonLayoutAnalog(a.a)] = 0xFF; break;  // LOCAL (PON): the key keeps its action (pad_layout)
            default: break;
        }
    }
    const float len = std::sqrt(lx * lx + ly * ly);
    if (len > 0 && p.lx == 0 && p.ly == 0) {  // diagonals are not faster
        p.lx = Axis(lx / len);
        p.ly = Axis(ly / len);
    }
    // LOCAL (PON) agent/coopsweep: the PC game's numpad camera (7 9 rotate, 8 2 pitch)
    if (Focused() && !std::getenv("PON_KB_SCRIPT") && p.rx == 0 && p.ry == 0 && !(P2Keyboard() && !whole) && !(port == 0 && (lost || two || only_pad))) {
        const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        p.rx = Axis(float(down(VK_NUMPAD9)) - float(down(VK_NUMPAD7)));
        p.ry = Axis(float(down(VK_NUMPAD8)) - float(down(VK_NUMPAD2)));
    }
    float mx = 0, my = 0;
    {
        std::lock_guard lock(g_mu);
        MouseStick(mx, my);
    }
    // LOCAL (PON) agent/split60, the user's report: with player 1 on a controller and player 2 on the keyboard the mouse is player 2's
    // alone: also while the keys are on port 0 (before she is in, menus, cutscenes) it never turns player 1's camera
    static const bool old_mouse = std::getenv("PON_KB_OLD") != nullptr;  // test hook: as it was before
    if (g_mouse_on && p.rx == 0 && p.ry == 0 && (old_mouse || !(port == 0 && (whole || two || only_pad)))) {
        if (port == 0 && std::fabs(mx) + std::fabs(my) > 0.3f) g_p1_keys = true;
        p.rx = Axis(mx);
        p.ry = Axis(g_invert_y ? my : -my);  // pad y is up; the mouse's is down
        if (port == 0 && (p.rx || p.ry) && app::coop::Get().mode == app::coop::kLocal) {  // LOCAL (PON): should only be player 1 on keyboard and mouse
            static int n = 0;
            if (n++ < 20) LOGI("keyboard: the mouse is turning PLAYER 1 (controller on port 1: %d, player 2 on the keyboard %d)", int(g_pad_there[0]), int(P2Keyboard()));
        }
    }
    // a game that has no pad plugged in still sees one while keys are in use
    p.connected = true;
    static uint16_t lb = 0xFFFF; static int lx_ = 0, ly_ = 0, rx_ = 0, ry_ = 0;
    if ((p.buttons != lb || p.lx != lx_ || p.ly != ly_ || p.rx != rx_ || p.ry != ry_) && logged < 300) {
        LOGI("keyboard: pad now buttons %02x A%02x B%02x X%02x Y%02x sticks L %d,%d R %d,%d", p.buttons, p.analog[0], p.analog[1], p.analog[2],
             p.analog[3], p.lx, p.ly, p.rx, p.ry);
        lb = p.buttons; lx_ = p.lx; ly_ = p.ly; rx_ = p.rx; ry_ = p.ry; logged++;
    }
    g_grab = g_mouse_on && !features::MenuOpen() && Focused() && !std::getenv("PON_KB_SCRIPT") && !FakeSpec();
}

void Grab(HWND window, bool on) {
    static bool have = false;
    // LOCAL (PON): in a window the cursor stays free; it is only held while the right button is down (mouse look)
    if (on && (GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000)) on = false;
    if (on) {
        RECT r;
        GetClientRect(window, &r);
        MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&r), 2);
        ClipCursor(&r);
        SetCursor(nullptr);
    } else if (have) {
        ClipCursor(nullptr);  // also on loss of focus: WM_ACTIVATE inactive calls Grab(false)
    }
    have = on;
}

bool KeyboardMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    // LOCAL (PON) agent/coopsweep: numpad Enter is Focus (the PC game's alternate of Shift), Enter is accept: only the message's
    // "extended key" bit tells them apart
    if ((msg == WM_KEYDOWN || msg == WM_KEYUP) && wp == VK_RETURN && (lp & 0x01000000)) g_num_enter = msg == WM_KEYDOWN;
    if (msg == WM_ACTIVATE) g_num_enter = false;
    const HWND window = static_cast<HWND>(hwnd);
    if (!window || !g_keyboard) return false;
    static bool registered = false;
    if (!registered) {
        registered = true;
        RAWINPUTDEVICE d{0x01, 0x02, 0, window};  // generic desktop, mouse
        if (!RegisterRawInputDevices(&d, 1, sizeof d)) LOGW("keyboard: raw mouse input refused (%lu)", GetLastError());
        else LOGI("keyboard: keyboard and mouse ready");
    }
    switch (msg) {
        case WM_INPUT: {
            RAWINPUT raw;
            UINT size = sizeof raw;
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == UINT(-1)) break;
            if (raw.header.dwType != RIM_TYPEMOUSE || !Focused()) break;
            if (!(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                std::lock_guard lock(g_mu);
                g_total_x += raw.data.mouse.lLastX;
                g_total_y += raw.data.mouse.lLastY;
            }
            Grab(window, g_grab);
            break;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && g_grab && Focused() &&
                (!(GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) || (GetAsyncKeyState(VK_RBUTTON) & 0x8000))) {  // LOCAL (PON)
                SetCursor(nullptr);
                *result = 1;
                return true;
            }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) { g_grab = false; Grab(window, false); }
            break;
    }
    return false;
}

}  // namespace

// settings.toml: keyboard_mouse, mouse_sensitivity, mouse_invert_y, mouse_look (flags and values), and a [keys] table
std::vector<app::Option> PonKeyboardOptions() {
    return {{"keyboard_mouse", &g_keyboard, nullptr},
            {"mouse_sensitivity", nullptr, &g_sensitivity},
            {"mouse_invert_y", &g_invert_y, nullptr},
            {"mouse_look", &g_mouse_on, nullptr}};
}

void PonKeyboardLoad(const void* table) {
    const auto& t = *static_cast<const toml::table*>(table);
    if (const toml::table* keys = t["keys"].as_table()) {
        for (int i = 0; i < kCount; i++)
            if (auto v = (*keys)[kActions[i].name].value<std::string>()) g_names[i] = *v;
        // LOCAL (PON) agent/coopsweep: a file saved before the PC game's keys became the default: a key that is still the old
        // default takes the new one, a key the player chose stays
        if (!(*keys)["layout"].value<int64_t>()) {
            static const char* const old[][2] = {{"attack", "LMB"}, {"kick", "RMB"}, {"interact", "E"}, {"guard", "Ctrl"},
                                                 {"dodge", "Q"}, {"special", "F"}, {"left_stick_click", "V"}, {"back_button", "Tab"}};
            for (int i = 0; i < kCount; i++)
                for (const auto& o : old)
                    if (!std::strcmp(kActions[i].name, o[0]) && !_stricmp(g_names[i].c_str(), o[1])) g_names[i].clear();
        }
    }
    ResolveKeys();
}

void PonKeySave(void* table) {
    auto& t = *static_cast<toml::table*>(table);
    toml::table keys;
    for (int i = 0; i < kCount; i++) keys.insert(kActions[i].name, g_names[i].empty() ? std::string(kActions[i].def) : g_names[i]);
    keys.insert("layout", 2);
    t.insert_or_assign("keys", std::move(keys));
}


// The launcher's Controls page: a row for each key a player would change (the menu keys, the D-pad and F9 stay in
// settings.toml). A key already used by another row is allowed and both rows say so in amber.
namespace {
struct KeyRow { int action; const char* label; };
// LOCAL (PON): the rows are named by what the game does with the key (the settings keys keep their old names). "special"
// (F, the White button, which the Xbox layout leaves unused) has no row.
constexpr KeyRow kKeyRows[] = {{0, "Move forward"}, {1, "Move back"}, {2, "Move left"}, {3, "Move right"}, {4, "Jump"},
                               {5, "Strike / shoot"}, {6, "Special attack"}, {7, "Weapon strip"}, {8, "Focus"}, {9, "Evade"},
                               {10, "Action / link-up"}, {11, "Draw / holster"}, {22, "Throw weapon"}, {23, "Inventory left"},
                               {24, "Inventory right"}, {25, "Swap weapon"}, {12, "Code vision"}, {14, "Pause"}};
std::string KeyText(int vk) {
    for (const Named& n : kNamed)
        if (n.vk == vk && vk) {
            if (vk == VK_LBUTTON) return "Mouse 1";
            if (vk == VK_RBUTTON) return "Mouse 2";
            if (vk == VK_MBUTTON) return "Mouse 3";
            return n.n;
        }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, char(vk));
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    return vk ? std::to_string(vk) : "None";
}
std::string KeySaveName(int vk) {
    for (const Named& n : kNamed)
        if (n.vk == vk) return n.n;
    return KeyText(vk);
}
bool AddKeyRows() {
    ResolveKeys();  // the defaults, until the settings file is read
    using namespace app::launcher;
    bool first = true;
    for (const KeyRow& k : kKeyRows) {
        const int i = k.action;
        Row r = Bind(k.label, [i] { return KeyText(int(g_vk[i])); },
                     [i](int vk) {
                         g_names[i] = KeySaveName(vk);
                         ResolveKeys();
                     },
                     "Select, then press the new key or mouse button. Esc keeps the old one.");
        r.warn = [i]() -> std::string {
            for (const KeyRow& o : kKeyRows)
                if (o.action != i && g_vk[o.action] == g_vk[i]) return std::string("Also used for ") + o.label + "; choose another key for one of them";
            return {};
        };
        if (first) r.head = "Key bindings";
        first = false;
        AddRow("Controls", r);
    }
    // LOCAL (PON) agent/launcher3: the keys alone back to their defaults (Reset to defaults puts everything back)
    AddRow("Controls", app::launcher::Action("Reset key bindings", "Reset keys", [] {
        for (std::string& n : g_names) n.clear();
        ResolveKeys();
    }, "Puts every key above back to its default. Your other settings stay. Save settings to keep it."));
    AddResetter([] {
        for (std::string& n : g_names) n.clear();
        ResolveKeys();
    });
    return true;
}
const bool g_key_rows = AddKeyRows();
}  // namespace

void PonKeyboardInit() { ResolveKeys(); }

void PonKeyboardPad(int port, input::Pad& pad) { KeyboardPad(port, pad); }
void PonP2Played() { g_p2_played.store(GetTickCount64(), std::memory_order_relaxed); g_polls_since_p2.store(0, std::memory_order_relaxed); }  // LOCAL (PON): coop.cpp, each update of player 2
bool PonKeyboardMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    return KeyboardMessage(hwnd, msg, wp, lp, result);
}
