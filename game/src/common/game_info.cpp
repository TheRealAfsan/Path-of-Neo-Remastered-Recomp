#include "app/app.h"
#include "app/coop_settings.h"  // LOCAL (PON): p2diag
#include "common/features.h"
#include "gpu/backend.h"
#include "core/log.h"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>
#include "core/input.h"
#include "common/haptics_engine.h"  // LOCAL (PON) agent/haptics
#include "game/skip.h"  // LOCAL (PON) agent/skip
#include <cstdlib>
#include <cstring>
#include <thread>

// keyboard.cpp
std::vector<app::Option> PonKeyboardOptions();
// keyboard.cpp and features.cpp
namespace { std::vector<app::Option> Options(); }
static std::vector<app::Option> PonOptions() {
    auto o = Options();
    for (const app::Option& f : features::Options()) o.push_back(f);
    return o;
}
void PonKeyboardLoad(const void* table);
void PonKeySave(void* table);
void PonKeyboardPad(int, input::Pad&);
void PonBootPad(int, input::Pad&);  // src/game/boot.cpp
namespace pon_net { void Pad(int, input::Pad&); }  // LOCAL (PON): src/game/netplay.cpp
bool PonKeyboardMessage(void*, uint32_t, uintptr_t, intptr_t, intptr_t*);
// shortcuts.cpp: the H menu
extern bool pon_shortcut_menu;
extern bool pon_remaster_effects;  // LOCAL (PON): the remaster switch's start state (F6 flips it per session)
void PonFxPairsInit();             // LOCAL (PON): fx_pairs.cpp, PON_FX_PAIRS before/after captures (dev only)
extern uint32_t etm_pad_paddles;  // sdk/runtime/core/input.cpp
extern bool etm_pad_generic;      // LOCAL (PON): sdk/runtime/core/input.cpp: DirectInput pads too
extern uint32_t etm_pad_rumble;   // LOCAL (PON) agent/launcher3: sdk/runtime/core/input.cpp, pad_rumble
extern bool pon_responsive_movement;  // src/game/movement.cpp
extern uint32_t pon_pad_layout;        // src/game/movement.cpp: 0 Original, 1 Modern
extern uint32_t pon_turn_speed;        // LOCAL (PON): src/game/movement.cpp: 0 Normal, 1 Fast, 2 Very fast
extern uint32_t pon_button_prompts;    // LOCAL (PON): sdk/runtime/gpu/pad_glyphs.cpp: 0 Auto, 1 Xbox, 2 PlayStation, 3 Nintendo
extern bool pon_menu_shape_fix;        // UWP PORT: local_stubs.cpp
extern uint32_t pon_film_aspect;       // UWP PORT: local_stubs.cpp: shape of full screen films in hundredths (143 = 10:7), 0 whole width
void PonShortcutsInit();
// levelselect_ui.cpp (LOCAL (PON): developer level select)
extern bool pon_developer_tools;
extern bool pon_dev_unlock_all;  // LOCAL (PON)
extern bool pon_unlimited_health;  // UWP PORT: unlimited.cpp
void PonLevelSelectInit();
void PonLevelSelectUi();
void PonLevelSelectPad(int, input::Pad&);
bool PonLevelSelectMessage(void*, uint32_t, uintptr_t, intptr_t, intptr_t*);
void PonShortcutsUi();
void PonNetUi();  // LOCAL (PON) agent/netdc: net_overlay.cpp, the online co-op message
void PonCoopUi();  // LOCAL (PON): src/game/coop.cpp, player 2's panel in split screen
bool PonShortcutsMessage(void*, uint32_t, uintptr_t, intptr_t, intptr_t*);

namespace {
// self-test aid: PON_CAPTURE_AT="30,60,80" asks the renderer for a frame capture at those seconds (needs XBE_CAPTURE_DIR),
// since a posted F3 key does not reach a window that was never activated
void CaptureTimer() {
    // LOCAL (PON) agent/controls2: PON_CAPTURE_SCRIPT_AT="30.4,30.8": the same, in seconds of the XBE_PAD_SCRIPT clock
    if (const char* sv = std::getenv("PON_CAPTURE_SCRIPT_AT"); sv && *sv)
        std::thread([s = std::string(sv)] {
            for (size_t pos = 0; pos < s.size();) {
                const double t = std::atof(s.c_str() + pos);
                while (input::ScriptSeconds() < t) std::this_thread::sleep_for(std::chrono::milliseconds(2));
                gpu::g_capture = true;
                LOGI("test: capture at script %.2f s", t);
                pos = s.find(',', pos);
                if (pos == std::string::npos) break;
                pos++;
            }
        }).detach();
    const char* v = std::getenv("PON_CAPTURE_AT");
    if (!v || !*v) return;
    std::thread([s = std::string(v)] {
        size_t pos = 0;
        double last = 0;
        while (pos < s.size()) {
            double t = std::atof(s.c_str() + pos);
            std::this_thread::sleep_for(std::chrono::milliseconds(int((t - last) * 1000)));
            gpu::g_capture = true;
            last = t;
            pos = s.find(',', pos);
            if (pos == std::string::npos) break;
            pos++;
        }
    }).detach();
}
// self-test aid: PON_TEST_TOGGLE_AT="40,55r,70w" at those seconds: a bare time = Alt+Enter (the same message a key press
// sends), r = resize the window (not activated) to 2/3 of the monitor's work area, w = back to a 1280x720 client
void ToggleTimer() {
    const char* v = std::getenv("PON_TEST_TOGGLE_AT");
    if (!v || !*v) return;
    std::thread([s = std::string(v)] {
        size_t pos = 0;
        double last = 0;
        while (pos < s.size()) {
            char* end = nullptr;
            double t = std::strtod(s.c_str() + pos, &end);
            char kind = end && *end && *end != ',' ? *end : 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(int((t - last) * 1000)));
            last = t;
            HWND w = static_cast<HWND>(app::Window());
            if (w) {
                if (!kind) {
                    LOGI("test: Alt+Enter at %.1f s", t);
                    PostMessageW(w, WM_SYSKEYDOWN, VK_RETURN, LPARAM(1) | (LPARAM(1) << 29));
                } else {
                    HMONITOR mon = MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY);
                    MONITORINFO mi{sizeof(mi)};
                    GetMonitorInfoW(mon, &mi);
                    RECT r{0, 0, 1280, 720};
                    if (kind == 'r')
                        r = {0, 0, (mi.rcWork.right - mi.rcWork.left) * 2 / 3, (mi.rcWork.bottom - mi.rcWork.top) * 2 / 3};
                    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
                    LOGI("test: window resize '%c' to %ldx%ld at %.1f s", kind, r.right - r.left, r.bottom - r.top, t);
                    SetWindowPos(w, nullptr, 0, 0, r.right - r.left, r.bottom - r.top,
                                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                }
            }
            pos = s.find(',', pos);
            if (pos == std::string::npos) break;
            pos++;
        }
    }).detach();
}
// a person playing (not a self test): the screenshot watcher runs beside the game (scripts/watch_shots.ps1)
void StartWatcher(const wchar_t* name) {
#ifndef PON_DEV_WATCHERS  // LOCAL (PON): never in a released build: it ran a script found by a path outside the game folder
    (void)name;
#else
    if (std::getenv("XBE_BACKGROUND")) return;
    const auto script = app::ExeDir() / L"../../../../scripts" / name;
    std::error_code ec;
    if (!std::filesystem::exists(script, ec)) return;
    std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                       script.wstring() + L"\" -GamePid " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#endif
}

// settings.toml keys of this file, after the keyboard's
std::vector<app::Option> Options() {
    auto o = PonKeyboardOptions();
    o.push_back({"depth_of_field", nullptr, &gpu::g_dof});  // 0 off, 1 light, 2 original (default), 3 strong
    o.push_back({"imax_mode", &gpu::g_imax, nullptr});      // cutscenes without their letterbox bars
    o.push_back({"hd_movies", &gpu::g_hd_movies, nullptr});  // LOCAL (PON): hd_movies\<film>.mp4 beside the exe
    o.push_back({"film_fill", &gpu::g_film_fill, nullptr});  // LOCAL (PON): films fill an ultrawide screen
    o.push_back({"shortcut_menu", &pon_shortcut_menu, nullptr});  // H opens the shortcut menu (shortcuts.cpp)
    o.push_back({"remaster_effects", &pon_remaster_effects, nullptr});  // LOCAL (PON): remaster switch at start (F6)
    o.push_back({"soft_particles", &gpu::g_soft_particles, nullptr});    // LOCAL (PON): smoke, fog, rain and glow cards fade at geometry
    o.push_back({"weather", nullptr, &gpu::g_weather});  // LOCAL (PON): 0 Original, 1 Remastered rain, snow and lightning
    o.push_back({"pad_paddles", nullptr, &etm_pad_paddles});      // DualSense Edge back buttons: 0 off, 1 A X Y B
    o.push_back({"pad_rumble", nullptr, &etm_pad_rumble});        // LOCAL (PON) agent/launcher3: vibration strength, percent (launcher Controls page)
    o.push_back({"responsive_movement", &pon_responsive_movement, nullptr});  // stick follows the push (movement.cpp)
    o.push_back({"pad_layout", nullptr, &pon_pad_layout});        // 0 Original, 1 Modern (Focus L1, Cover / Action L2, Fire R2)
    o.push_back({"pad_generic", &etm_pad_generic, nullptr});  // LOCAL (PON): generic USB / DirectInput controllers (next start)
    o.push_back({"button_prompts", nullptr, &pon_button_prompts});  // LOCAL (PON): 0 Auto (the pad in use), 1 Xbox, 2 PlayStation, 3 Nintendo
    o.push_back({"haptic_strength", nullptr, &pon_haptic_strength});  // LOCAL (PON) agent/haptics: 0..150 %, 0 off (haptics_engine.cpp)
    o.push_back({"turn_speed", nullptr, &pon_turn_speed});        // LOCAL (PON): 0 Normal x1, 1 Fast x2 (default), 2 Very fast x4
    o.push_back({"menu_shape_fix", &pon_menu_shape_fix, nullptr});  // UWP PORT
    o.push_back({"film_aspect", nullptr, &pon_film_aspect});      // UWP PORT
    o.push_back({"unlimited_health", &pon_unlimited_health, nullptr});  // UWP PORT
    o.push_back({"lighting", nullptr, &gpu::g_lighting});  // UWP PORT
    o.push_back({"developer_tools", &pon_developer_tools, nullptr});  // LOCAL (PON): F7 level select overlay, off by default
    o.push_back({"dev_unlock_all", &pon_dev_unlock_all, nullptr});  // LOCAL (PON): developer tools: every shipped level / extra unlocked in the game's menus, saves go to a dev copy
    return o;
}

void Init() {
    // PON_DOF=off|light|original|strong (or 0..3) overrides the setting for tests
    if (const char* v = std::getenv("PON_DOF"); v && *v) {
        static const char* kNames[] = {"off", "light", "original", "strong"};
        for (uint32_t i = 0; i < 4; i++)
            if (!std::strcmp(v, kNames[i]) || (v[0] == char('0' + i) && !v[1])) gpu::g_dof = i;
    }
    if (gpu::g_dof > 3) gpu::g_dof = 0;
    if (const char* v = std::getenv("PON_IMAX"); v && *v) gpu::g_imax = v[0] != '0';
    // LOCAL (PON): the remaster switch starts as the launcher row has it; PON_REMASTER=0/1 overrides it for tests
    gpu::g_remaster = pon_remaster_effects;
    if (const char* v = std::getenv("PON_REMASTER"); v && *v) gpu::g_remaster = v[0] != '0';
    CaptureTimer();
    ToggleTimer();
    StartWatcher(L"watch_shots.ps1");
    StartWatcher(L"watch_perf.ps1");
    features::Init();
    if (etm_pad_paddles > 2) etm_pad_paddles = 0;
    if (pon_pad_layout > 1) pon_pad_layout = 1;
    if (pon_turn_speed > 2) pon_turn_speed = 1;  // LOCAL (PON)
    if (pon_button_prompts > 3) pon_button_prompts = 0;  // LOCAL (PON)
    if (pon_haptic_strength > 150) pon_haptic_strength = 150;  // LOCAL (PON) agent/haptics
    PonShortcutsInit();
    PonLevelSelectInit();
    PonFxPairsInit();  // LOCAL (PON)
}
}  // namespace

// what the runtime asks of the game; strings must be set, hooks may stay null
void PonFilmPad(int port, input::Pad& pad);  // LOCAL (PON): src/game/films.cpp
void PonMusicPad(int, const input::Pad&);

const app::GameInfo app::kGame = {
    .title = L"The Matrix: Path of Neo Remastered",               // window and splash
    .short_title = L"Path of Neo Remastered",               // message boxes
    .name = L"PathOfNeoRemastered",                      // window classes, crash dumps, handover event
    .log = "pathofneo",                        // log file prefix
    .settings = "settings.toml",          // settings file beside the exe
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "PathOfNeoRemastered"}},  // each recompiled xbe and its exe, for title launches
    .options = PonOptions(),                        // game settings kept in the settings file
    .load = PonKeyboardLoad,                      // reads more from the settings file's toml::table
    .save = PonKeySave,                      // writes more into it
    .init = Init,                      // after the settings load, before the window and boot
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = nullptr,                    // the game window is up
    .message = [](void* w, uint32_t m, uintptr_t wp, intptr_t lp, intptr_t* r) {  // window messages first; true takes one
        return features::Message(w, m, wp, lp, r) || PonLevelSelectMessage(w, m, wp, lp, r) || PonShortcutsMessage(w, m, wp, lp, r) || PonKeyboardMessage(w, m, wp, lp, r);
    },
    .ui = [](double fps) {                 // ImGui drawing each frame
        features::Ui(fps);
        PonShortcutsUi();
        PonCoopUi();
        PonLevelSelectUi();  // shortcuts.cpp: the H menu, its toasts, the on-screen statistics
        pon_skip::Ui();  // LOCAL (PON) agent/skip: "OPTIONS: Skip", the cover
        PonNetUi();  // LOCAL (PON) agent/netdc: 'Connection lost, waiting...' and other online messages
    },
    .pad = [](int port, input::Pad& pad) {       // changes a polled pad
        PonKeyboardPad(port, pad);
        PonLevelSelectPad(port, pad);
        if (!app::Deterministic()) PonBootPad(port, pad);  // src/game/boot.cpp: answers the autosave notice at start-up (skip_intro); netplay: after the agreed input (netplay.cpp)
        features::Pad(port, pad);
        PonFilmPad(port, pad);  // LOCAL (PON): films.cpp, START skips a film
        app::LatchPad(port, pad);
        PonMusicPad(port, pad);  // LOCAL (PON): music.cpp, X closes a hint
        pon_net::Pad(port, pad);  // LOCAL (PON): netplay: the game reads the frame's agreed input, last in the chain
        pon_skip::Pad(port, pad);  // LOCAL (PON) agent/skip: after it only the skip: Start in a cutscene is taken out
        if (port == 1 && app::coop::Get().mode == app::coop::kLocal) {  // LOCAL (PON): p2diag, what the game gets on port 2
            static uint64_t was = 0;
            static unsigned n = 0;
            uint64_t now = pad.buttons;
            for (int i = 0; i < 8; i++) now |= uint64_t(pad.analog[i] > 32) << (16 + i);
            now |= uint64_t(pad.lx > 8000) << 24 | uint64_t(pad.lx < -8000) << 25 | uint64_t(pad.ly > 8000) << 26 | uint64_t(pad.ly < -8000) << 27;
            if (now != was && n < 1500) {
                was = now, n++;
                LOGR("p2diag: port 2 gets buttons %04x A%u B%u X%u Y%u black%u white%u LT%u RT%u stick %d,%d connected %d", pad.buttons, pad.analog[0],
                     pad.analog[1], pad.analog[2], pad.analog[3], pad.analog[4], pad.analog[5], pad.analog[6], pad.analog[7], pad.lx, pad.ly, int(pad.connected));
            }
        }
    },
    .rumble = [](int port, uint16_t& l, uint16_t& r) { if (app::g_skip_turbo.load()) { uint16_t a = 0, b = 0; hx::GameRumble(port, a, b); } else hx::GameRumble(port, l, r); /* UWP PORT: the motors: input.cpp Quiet() keeps the value, to know it as old */ },  // LOCAL (PON) agent/skip: silent  // LOCAL (PON) agent/haptics: DualSense HD hum
};
