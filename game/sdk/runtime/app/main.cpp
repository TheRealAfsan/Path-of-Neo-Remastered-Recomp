// the host: window, message loop, crash dumps; the game is described by app::kGame
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <intrin.h>  // LOCAL (PON): _ReturnAddress for the display log
#include <timeapi.h>

#include <algorithm>
#include <cstring>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cwchar>
#include <cstdio>
#include <functional>  // LOCAL (PON)
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>  // LOCAL (PON)

#include <imgui.h>
#include <backends/imgui_impl_win32.h>

#ifdef PON_UWP
#include "uwp.h"  // UWP PORT
#endif
#include "app/app.h"
#include "app/coop_settings.h"  // LOCAL (PON)
#include "app/game_setup.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/streamline.h"  // LOCAL (PON)
#include "image_symbols.h"
#include "kernel/kernel.h"
#include "app/test_dialog.h"  // LOCAL (PON): no modal dialogs in self tests

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
std::wstring PonDevHddName(const std::wstring& hdd);  // LOCAL (PON): levelselect_ui.cpp

namespace app::launcher {  // UWP PORT: src/launcher/art.cpp
struct Blob {
    const char* name;
    const unsigned char* data;
    size_t size;
};
extern const Blob kArt[];
extern const size_t kArtCount;
}  // namespace app::launcher
namespace app {
bool ConsoleLook() {
#ifdef PON_UWP
    return true;
#else
    static const bool on = [] { const char* v = std::getenv("PON_CONSOLE_LOOK"); return v && *v == '1'; }();
    return on;
#endif
}
}  // namespace app

namespace app {
bool Background() {
    static const bool on = [] {
        for (const char* k : {"XBE_BACKGROUND", "XBE_MUTE", "XBE_NO_DIALOGS", "PON_TEST_BIN", "PON_TEST_SETTINGS",
                              "PON_LAUNCHER_PLAY_TEST", "ETM_LAUNCHER_SCRIPT", "ETM_LAUNCHER_SHOT", "ETM_PAD_FAKE", "PON_NET_SIM"}) {
            const char* v = std::getenv(k);
            if (v && *v && *v != '0') return true;
        }
        const wchar_t* cl = GetCommandLineW();
        return cl && (std::wcsstr(cl, L"--instance") || std::wcsstr(cl, L"--net-") || std::wcsstr(cl, L"--warp"));
    }();
    return on;
}

namespace {

HWND g_hwnd = nullptr;
constexpr UINT kApplyDisplay = WM_APP + 1, kOpenWindow = WM_APP + 2;
bool g_mode_changed = false;
bool g_apply_posted = false;  // a display apply is waiting in the queue or running

// crash dump in CrashDumps beside the exe
LONG WINAPI WriteCrashDump(EXCEPTION_POINTERS* e) {
    // LOCAL (PON): the pad's motors first (crash 2026-12-22 left the DualSense vibrating); SDL sends on its own thread
    // while the dump is written, and the wait below gives it the rest of its time
    const ULONGLONG stop_at = GetTickCount64();
    input::StopAllFeedback("crash");
    // the dump holds no guest memory: the guest registers and return addresses go to the log
    if (kernel::Thread* t = kernel::Current(); e && t && t->ctx) {
        auto* r = e->ExceptionRecord;
        LOGE("exception %08lX at %p on guest thread %X", r->ExceptionCode, r->ExceptionAddress, t->id);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
            uint64_t va = r->ExceptionInformation[1], g = uint64_t(reinterpret_cast<uintptr_t>(kernel::g_base));
            LOGE("  %s %llX, guest %08llX", r->ExceptionInformation[0] ? "write" : "read", (unsigned long long)va,
                 (unsigned long long)(va - g));
        }
        kernel::LogGuestStack(*t->ctx, 256);
    }
    auto dir = ExeDir() / "CrashDumps";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"%ls.%04u.%02u.%02u_%02u.%02u.%02u.dmp", kGame.name, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    HANDLE f = CreateFileW((dir / name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        Sleep(150);  // LOCAL (PON): time for the pad's stop to go out
        return EXCEPTION_CONTINUE_SEARCH;
    }
    MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), e, FALSE};
    // LOCAL (ETM): ETM_CRASH_DUMP_FULL=1 writes all committed memory (guest RAM included, hundreds of MB; guest VA = base 0x100000000 + VA)
    const char* full = std::getenv("ETM_CRASH_DUMP_FULL");
    MINIDUMP_TYPE dump_type = MINIDUMP_TYPE(MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
                                            MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory);
    if (full && full[0] == '1') dump_type = MINIDUMP_TYPE(dump_type | MiniDumpWithFullMemory);
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, dump_type,
                      e ? &info : nullptr, nullptr, nullptr);
    CloseHandle(f);
    logx::Flush();
    if (const ULONGLONG spent = GetTickCount64() - stop_at; spent < 150) Sleep(DWORD(150 - spent));  // LOCAL (PON)
    return EXCEPTION_CONTINUE_SEARCH;
}

void DumpThreads() {
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGI("thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 32);
        }
}

// window thread only
RECT g_windowed_rect{};  // LOCAL (PON): where the window was before fullscreen, put back by Alt+Enter / F11
bool g_have_windowed_rect = false;

void ApplyNow() {
    const Settings& s = Get();
    {  // LOCAL (PON) diagnosis: who changes the window (a 1920x1080 test window became the desktop's size at a level load)
        RECT c{};
        GetClientRect(g_hwnd, &c);
        LOGI("display: apply mode %d settings %ux%u, client now %ldx%ld, caller %p", int(s.display_mode), s.width, s.height,
             c.right, c.bottom, _ReturnAddress());
    }
    // LOCAL (PON): remember the window's place before it goes fullscreen
    if (IsWindowVisible(g_hwnd) && (GetWindowLongPtrW(g_hwnd, GWL_STYLE) & WS_CAPTION) && !IsIconic(g_hwnd)) {
        GetWindowRect(g_hwnd, &g_windowed_rect);
        g_have_windowed_rect = true;
    }
    // LOCAL (PON): a window already on screen keeps its z-order (HWND_BOTTOM here sank it behind everything on Alt+Enter / F11)
    const bool shown = IsWindowVisible(g_hwnd) != 0;
    const UINT zflag = shown ? SWP_NOZORDER : 0;
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    if (g_mode_changed) {
        ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
        g_mode_changed = false;
    }
    Mode out = Output();
    LONG_PTR visible = IsWindowVisible(g_hwnd) ? WS_VISIBLE : 0;  // a window held back for a splash or handover stays so
    DEVMODEW desktop{};
    desktop.dmSize = sizeof(desktop);
    EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &desktop);
    // the desktop's own size is no mode change: switching to it anyway blanks the screen for nothing
    // LOCAL (PON): never a display mode change: fullscreen is the desktop's own mode (see Output()); the old switch to the
    // settings' width/height turned an ultrawide monitor into a letterboxed 16:9 one
    if (false && s.display_mode == DisplayMode::Fullscreen && s.width && s.height &&
        (s.width != desktop.dmPelsWidth || s.height != desktop.dmPelsHeight)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = s.width;
        dm.dmPelsHeight = s.height;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        g_mode_changed = ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr) == DISP_CHANGE_SUCCESSFUL;
        GetMonitorInfoW(mon, &mi);
    }
    if (s.display_mode == DisplayMode::Windowed) {
        RECT r{0, 0, LONG(out.width), LONG(out.height)};
        // LOCAL (ETM): no size chosen: the desktop's own size does not fit in a window (its frame was off the screen, so
        // leaving fullscreen looked as if nothing had happened); 3/4 of it, in its shape
        if (!s.width || !s.height) r = {0, 0, LONG(out.width * 3 / 4), LONG(out.height * 3 / 4)};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        int w = r.right - r.left, h = r.bottom - r.top;
        const RECT& a = mi.rcWork;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | visible);
        // LOCAL (ETM): XBE_BACKGROUND: behind every other window, not activated
        int px = a.left + (a.right - a.left - w) / 2, py = a.top + (a.bottom - a.top - h) / 2;
        if (g_have_windowed_rect && shown) { px = g_windowed_rect.left; py = g_windowed_rect.top; w = g_windowed_rect.right - px; h = g_windowed_rect.bottom - py; }
        SetWindowPos(g_hwnd, Background() ? HWND_BOTTOM : HWND_NOTOPMOST, px, py, w, h,
                     SWP_FRAMECHANGED | zflag | (Background() ? SWP_NOACTIVATE : 0));
    } else {
        const RECT& m = mi.rcMonitor;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_POPUP | visible);
        SetWindowPos(g_hwnd, Background() ? HWND_BOTTOM : HWND_NOTOPMOST, m.left, m.top, m.right - m.left,
                     m.bottom - m.top, SWP_FRAMECHANGED | zflag | (Background() ? SWP_NOACTIVATE : 0));
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    {
        std::lock_guard lock(UiLock());
        if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    }
    if (intptr_t result = 0; kGame.message && kGame.message(hwnd, msg, wp, lp, &result)) return result;
    switch (msg) {
        case WM_SIZE: {  // LOCAL (PON) diagnosis: every client size change, logged once per new size
            static LPARAM last = -1;
            if (lp != last) LOGI("display: WM_SIZE type %u client %ux%u", unsigned(wp), unsigned(LOWORD(lp)), unsigned(HIWORD(lp)));
            last = lp;
            break;
        }
        case WM_SYSKEYDOWN:  // LOCAL (PON): Alt+Enter = fullscreen/windowed, like F11, in every window (tests included)
            if (wp == VK_RETURN) {
                if (!(lp & (1 << 30))) {
                    Get().display_mode = Get().display_mode == DisplayMode::Fullscreen ? DisplayMode::Windowed : DisplayMode::Fullscreen;
                    Save();
                    PostMessageW(hwnd, kApplyDisplay, 0, 0);
                }
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wp == VK_F3 && (GetKeyState(VK_CONTROL) & 0x8000)) DumpThreads();  // LOCAL (ETM): F3 is frame generation
            if (wp == VK_F3 && !(GetKeyState(VK_CONTROL) & 0x8000) && !(lp & (1 << 30))) {  // LOCAL (PON): F3 switches frame generation while you play
                Get().frame_generation = !Get().frame_generation;
                Save();
                LOGR("Frame generation %s (F3)", Get().frame_generation ? "on" : "off");
                if (g_toast) {  // LOCAL (PON) agent/int: on-screen note
                    const std::string t = "Frame generation: " + FgKindName(Get().fg_kind) + (Get().frame_generation ? " on" : " off");
                    g_toast(t.c_str());
                }
            }
            if (wp == VK_F8 && (GetKeyState(VK_CONTROL) & 0x8000) && !(lp & (1 << 30))) {  // LOCAL (PON): motion vector debug view
                gpu::g_mv_debug.store(!gpu::g_mv_debug.load());
                LOGR("Motion vector debug view %s (Ctrl+F8)", gpu::g_mv_debug.load() ? "on" : "off");
            }
            if (wp == VK_F2 && !(lp & (1 << 30))) {  // LOCAL (ETM): camera motion blur, not on key repeat
                Get().motion_blur = !Get().motion_blur;
                Save();
                LOGR("Motion blur %s", Get().motion_blur ? "on" : "off");
            }
            // LOCAL (ETM): shortcuts. F1 help (logged), F5 quick save, F9 quick load (hooks, set by the quick-save code),
            // F11 fullscreen/windowed
            if (wp == VK_F1 && !(lp & (1 << 30)) && !OpenLauncherOverGame())  // LOCAL (PON): F1 opens the launcher over the game
                LOGR("Keys: F1 help, F2 motion blur, F3 frame generation (Ctrl+F3 thread dump), F5 quick save, F9 quick load, F11 fullscreen. Pad: "
                     "ETM_PAD_REMAP maps paddles/misc1/touchpad, ETM_PAD_ADAPTIVE=1 right-trigger click");
            if (wp == VK_F5 && !(lp & (1 << 30))) { if (input::g_quick_save) input::g_quick_save(); else LOGR("Quick save: not available yet"); }
            if (wp == VK_F9 && !(lp & (1 << 30))) { if (input::g_quick_load) input::g_quick_load(); else LOGR("Quick load: not available yet"); }
            if (wp == VK_F11 && !(lp & (1 << 30))) {
                Get().display_mode = Get().display_mode == DisplayMode::Fullscreen ? DisplayMode::Windowed : DisplayMode::Fullscreen;
                Save();
                PostMessageW(hwnd, kApplyDisplay, 0, 0);
            }
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                // a changed display mode steps aside for the desktop, minimized, and comes back on return; not while
                // handing over to the next instance, which runs in the same mode
                if (g_mode_changed && !kernel::g_relaunching) {
                    MONITORINFOEXW mi{};
                    mi.cbSize = sizeof(mi);
                    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
                    ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
                    g_mode_changed = false;
                    ShowWindow(hwnd, SW_MINIMIZE);
                }
            } else if (Get().display_mode == DisplayMode::Fullscreen && Get().width && Get().height && !g_mode_changed &&
                       IsWindowVisible(hwnd) && !g_apply_posted) {
                // once: restoring the window activates it again from inside the apply, and a second apply switched
                // the mode back and forth, after which presents were not taken for a while (the game stood still
                // until the next alt-tab)
                g_apply_posted = true;
                PostMessageW(hwnd, kApplyDisplay, 0, 0);
            }
            break;
        case kApplyDisplay:
            if (IsIconic(hwnd)) ShowWindow(hwnd, Background() ? SW_SHOWNOACTIVATE : SW_RESTORE);  // LOCAL (ETM)
            ApplyNow();
            g_apply_posted = false;
            return 0;
        case kOpenWindow:
            CloseSplash();
            if (wp) ApplyNow();
            if (Background()) {  // LOCAL (ETM): XBE_BACKGROUND
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                return 0;
            }
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            return 0;
        case WM_CLOSE:
            input::StopAllFeedback("window closed");  // LOCAL (PON); Shutdown waits for it to go out
            gpu::nvsl::QuitBeforeWindowGone(500);     // LOCAL (PON): DLSS-G off before its window is destroyed
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

std::filesystem::path ExeDir() {
#ifdef PON_UWP  // UWP PORT: the package cannot be written to
    return uwp::LocalState();
#endif
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
}

int Instance() {
    static const int n = [] {
        const wchar_t* p = std::wcsstr(GetCommandLineW(), L"--instance");
        return p ? std::max(0, std::min(199, _wtoi(p + 10))) : 0;  // LOCAL (PON): was 8, then 99 (instances 100+ ran as 99); now 199
    }();
    return n;
}

void* Window() { return g_hwnd; }

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

void ApplyDisplay() { PostMessageW(g_hwnd, kApplyDisplay, 0, 0); }
void OpenGameWindow(bool apply) { SendMessageW(g_hwnd, kOpenWindow, apply, 0); }

namespace {

// the game window's monitor's refresh rate, read again each second (a mode change, a move to another monitor); 0
// when unreadable
uint32_t RefreshRate() {
    static std::atomic<uint32_t> rate = 0;  // LOCAL (ETM): frame generation's thread asks too
    static std::atomic<ULONGLONG> next = 0;
    if (ULONGLONG now = GetTickCount64(); now >= next) {
        next = now + 1000;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        rate = GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi) &&
                       EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1
                   ? mode.dmDisplayFrequency
                   : 0;
    }
    return rate;
}

}  // namespace

uint32_t ScreenRefreshRate() { return RefreshRate(); }  // LOCAL (ETM)

// LOCAL (PON)
static std::atomic<bool> g_hold30{false};
void SetFrameRateHold30(bool hold) { g_hold30 = hold; }
static std::atomic<int64_t> g_film_ms{-100000};
static int64_t NowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static std::atomic<uint32_t> g_film_frame{0}, g_bars_frame{0};  // LOCAL (PON): netplay: the same in game frames
void NoteFilmPicture() { g_film_ms = NowMs(); g_film_frame = g_net_frame.load(); }  // film picture written: hold 30 fps while they keep coming
static std::atomic<int64_t> g_bars_ms{-100000};
int64_t FilmFreshMs() { return NowMs() - g_film_ms.load(); }  // LOCAL (PON) cutscene: film pacing (d3d12 FilmPace)
bool FilmIsOn() {  // LOCAL (PON) agent/skip
    if (Deterministic()) return g_film_ms.load() > 0 && g_net_frame.load() - g_film_frame.load() <= 8;
    return NowMs() - g_film_ms.load() < 300;
}
int64_t CutsceneFreshMs() {
    if (Deterministic()) return (int64_t(g_net_frame.load()) - int64_t(std::max(g_film_frame.load(), g_bars_frame.load()))) * 100 / 3;  // LOCAL (PON): game frames, the same on every PC
    return NowMs() - std::max(g_film_ms.load(), g_bars_ms.load());
}  // LOCAL (PON): ms since a film picture or letterbox bars were last drawn
static std::atomic<bool> g_bars_this_present{false};
static std::atomic<int64_t> g_hud_last{-100000}, g_hud_from{0};
void NoteHudDrawn() {  // LOCAL (PON)
    const int64_t now = NowMs();
    if (now - g_hud_last.load() > 500) g_hud_from = now;
    g_hud_last = now;
}
int64_t HudFreshMs() { return NowMs() - g_hud_last.load(); }  // LOCAL (PON)
static std::atomic<int64_t> g_light_last{-100000}, g_light_from{0};
void NoteLightPanel() {  // LOCAL (PON)
    const int64_t now = NowMs();
    if (now - g_light_last.load() > 500) g_light_from = now;
    g_light_last = now;
}
void NoteLetterbox() { g_bars_ms = NowMs(); g_bars_frame = g_net_frame.load(); g_bars_this_present = true; }  // in-engine cutscene bars drawn: hold 30 fps while they keep coming

// LOCAL (PON): cutscene state with hysteresis. Bars must be drawn on 3 presents in a row to count (a single full width
// quad in play is not a cutscene); a film picture counts at once. It ends 1.5 s after the last bar or film picture, so the
// fades and black frames between shots of one cutscene never switch it off and on (the old 300/400 ms windows did).
static std::atomic<int> g_bar_run{0};
static std::atomic<int64_t> g_cs_seen_ms{-100000};
static std::atomic<bool> g_cs_on{false};
void NotePresent() {
    const bool bars = g_bars_this_present.exchange(false);
    const int run = bars ? g_bar_run.load() + 1 : 0;
    g_bar_run = run;
    const int64_t now = NowMs();
    if (run >= 3 || now - g_film_ms.load() < 100) g_cs_seen_ms = now;
}
bool CutsceneActive() {
    const int64_t now = NowMs();
    if (now - g_film_ms.load() < 100) g_cs_seen_ms = now;  // films also run before the first present of a level
    const bool on = now - g_cs_seen_ms.load() < 1500;
    if (on != g_cs_on.exchange(on)) LOGR("cutscene %s (%s)", on ? "starts" : "ends", now - g_film_ms.load() < 1600 ? "film" : "letterbox bars");
    return on;
}

// LOCAL (PON): launcher art. The launcher shows launcher_art\<name>.jpg beside the exe when it is there (else its own
// drawings). Those pictures are made here from the player's own game, never shipped: some time into a chosen level, out of
// cutscenes and films, the HUD is left out for a few frames and one frame is saved (gpu backend, WriteJpeg). A picture
// that exists is kept; delete launcher_art\ to make new ones. PON_LAUNCHER_ART=0 turns it off.
namespace {
struct ArtSpot {
    const char* level;
    const char* slot;  // "bg" (the launcher's background and the display preview) or "bg_paused"
    double after;      // seconds of the level without cutscene bars or films
};
// the dream lobby's pillars; the Rat Maze's green code; the dojo; the hotel lobby
// (1.5 s after the level's first checkpoint and any cutscene: the player is in play, the camera behind Neo)
constexpr ArtSpot kArtSpots[] = {{"B1_Lobby_Dream", "bg", 1.5}, {"B2_Rat_Maze", "bg_paused", 1.5}, {"B3_Dojo", "bg_paused", 1.5},
                                 {"B5_Lobby", "bg", 1.5}, {"B3_Dojo", "bg", 1.5}};
std::mutex g_art_mu;
std::string g_art_level;
int64_t g_art_level_ms = 0;
int64_t g_art_calm_since = 0;  // the last time a cutscene or film was seen, or the level started
int64_t g_art_play_ms = 0;  // a checkpoint was set in this level (the player is in play); 0 not yet
std::atomic<int> g_art_hide{0};
const ArtSpot* g_art_pending = nullptr;
bool ArtOn() {
    static const bool on = [] { const char* v = std::getenv("PON_LAUNCHER_ART"); return !(v && v[0] == '0'); }();
    return on;
}
}  // namespace

void NoteLevel(const std::string& p) {
    if (!ArtOn()) return;
    const size_t slash = p.find_last_of("\\/"), dot = p.find('.', slash == std::string::npos ? 0 : slash);
    const std::string name = p.substr(slash == std::string::npos ? 0 : slash + 1, dot == std::string::npos ? std::string::npos : dot - slash - 1);
    std::lock_guard<std::mutex> lk(g_art_mu);
    if (name == g_art_level || name.empty() || name[0] == '_') return;
    g_art_level = name;
    g_art_level_ms = g_art_calm_since = NowMs();
    g_art_play_ms = 0;
    g_art_pending = nullptr;
    g_art_hide = 0;
}

bool PvHideHud();  // LOCAL (PON): previews, below
bool ArtHideHud() { return g_art_hide.load() > 0 || PvHideHud(); }

void NoteLevelPlay() {
    std::lock_guard<std::mutex> lk(g_art_mu);
    if (!g_art_play_ms) g_art_play_ms = NowMs();
}

// LOCAL (PON): launcher previews (--make-previews, or PON_MAKE_PREVIEWS=1). The launcher shows each setting off and on in a
// picture from the player's own game: launcher_art\pv_<setting>_<value>.jpg, never shipped. The launcher starts this run once
// per scene (PON_PV_SCENE, PON_PV_IDX, PON_WARP: the level warp puts the game in a level that shows the effects well). A run
// stops the game's logic (no tick: the same picture is drawn again each frame) at two moments and saves that one frame once
// per setting value:
//   - an in-engine cutscene, 1.5 s into its bars: IMAX mode, depth of field (best looking of up to four rounds);
//   - level play, the HUD left out: everything else; the first scene (PON_PV_EXTRAS=1) also takes the same frame at three
//     screen shapes and three window sizes, and measures the frame rate for the cap, V-sync and frame generation rows.
// Every setting starts at the Remastered values; one is changed at a time and put back. Each pair's two frames are compared
// (gpu::PvDiff) and the result written to pv_report.txt; PreviewsFinish picks, per row, the scene where it shows best.
namespace {
struct PvShot {
    std::string stem;  // empty: nothing saved (a measurement)
    std::function<void()> set;
    int settle;  // presents to wait after the change
    bool hud = false;  // the HUD stays in this one
    std::function<void()> done;
    int min_ms = 0;  // LOCAL (PON): at least this long after the change (pace: presents run at any rate)
};
struct Pv {
    bool on = false;
    int phase = 0;  // 0 waiting, 1 shooting, 2 done
    bool cut_done = false, play_done = false;
    int cut_rounds = 0;  // cutscene frames are taken up to four times; the best looking round is kept (art_jpeg.cpp scores them)
    int64_t round_bars = -1, round_end = 0;
    int64_t bars_from = 0, last_bars = -100000, wait_from = 0;
    std::vector<PvShot> shots;
    size_t at = 0;
    int wait = 0;
    int64_t applied_ms = 0;  // LOCAL (PON)
    bool applied = false;
    bool hide_play = false;
    int play_rounds = 0;
    std::vector<std::string> round_tags;  // scene names of the level play rounds taken
    Settings saved{};
    uint32_t saved_dof = 0;
    bool saved_imax = false;
    std::atomic<bool> freeze{false}, hide{false}, blur{false};
};
Pv g_pv;
bool PvOn() {
    static const bool on = [] {
        const char* v = std::getenv("PON_MAKE_PREVIEWS");
        return (v && v[0] == '1') || std::wcsstr(GetCommandLineW(), L"--make-previews") != nullptr;
    }();
    return on;
}
std::string PvEnv(const char* k, const char* def) {
    const char* v = std::getenv(k);
    return v && *v ? v : def;
}
std::string PvScene() { return PvEnv("PON_PV_SCENE", "play"); }
int PvIdx() { return std::atoi(PvEnv("PON_PV_IDX", "0").c_str()); }
bool PvExtras() { return PvEnv("PON_PV_EXTRAS", "0") == "1"; }
bool PvWarp() { return !PvEnv("PON_WARP", "").empty(); }
void PvBase() {  // the Remastered look, every effect at its usual value, the HUD as is
    Settings& s = Get();
    s.render_percent = 100;
    s.aniso = 16;
    s.custom_textures = true;
    s.fx_bloom = 30;
    s.fx_ssao = 0;
    s.fx_antialiasing = true;
    s.fx_sharpen = 30;
    s.fx_colour_grade = ColourGrade::Original;
    s.light_shafts = true;
    s.light_beams = true;
    s.motion_blur = false;
    s.light_shafts_strength = 60;
    gpu::g_dof = 2;
    gpu::g_imax = false;
    g_pv.blur = false;
}
std::string PvOnly() { return PvEnv("PON_PV_ONLY", ""); }  // LOCAL (PON): asp:21x9, rn:720, pace:cap30 ...
std::vector<PvShot> PvPlayShots(uint32_t window_h, const std::string& tag, bool extras);
std::vector<PvShot> PvCutsceneShots(int k, uint32_t h) {
    std::vector<PvShot> v;
    const std::string c = "_c" + std::to_string(k);
    for (int i = 0; i < 2; i++) v.push_back({"pv_imax_" + std::to_string(i) + c, [i] { PvBase(); gpu::g_imax = i != 0; }, 8});
    for (int i = 0; i < 4; i++) v.push_back({"pv_dof_" + std::to_string(i) + c, [i] { PvBase(); gpu::g_dof = uint32_t(i); }, 6});
    // PON_PV_CUTFX=1 (agent harness): the effect rows too, on the same held cutscene frame (the office cutscene has the
    // ceiling light panels in view, which level play rarely does)
    if (PvEnv("PON_PV_CUTFX", "0") == "1")
        for (PvShot& s : PvPlayShots(h, c, false)) v.push_back(std::move(s));
    return v;
}
// the window at a size, 16:9 or wider: Windowed, so the output follows it
void PvWindow(uint32_t w, uint32_t h) {
    Settings& s = Get();
    s.display_mode = DisplayMode::Windowed;
    s.width = w;
    s.height = h;
    ApplyDisplay();
}
void PvPaceLine(const std::string& name) {
    const LiveStats ls = ReadLiveStats();
    float ms[120];
    uint32_t n = ReadFrameTimes(ms, 120);
    {  // LOCAL (PON): only frames after the change settled (the ring's last 120 presents reached back into the previous condition)
        const double room = double(NowMs() - g_pv.applied_ms) - 1500.0;
        double sum = 0;
        uint32_t keep = 0;
        while (keep < n && sum + ms[n - 1 - keep] <= room) sum += ms[n - 1 - keep++];
        std::memmove(ms, ms + (n - keep), keep * sizeof(float));
        n = keep;
    }
    if (FILE* f = _wfopen((ExeDir() / "launcher_art" / "pv_pace.txt").c_str(), L"a")) {
        std::fprintf(f, "%s %.1f %.1f %.2f %.2f %u", name.c_str(), ls.fps, ls.shown, ls.ms, ls.low, n);
        for (uint32_t i = 0; i < n; i++) std::fprintf(f, " %.2f", ms[i]);
        std::fprintf(f, "\n");
        std::fclose(f);
    }
    LOGR("previews: pace %s: %.1f game fps, %.1f shown, %.2f ms, %u frame times", name.c_str(), ls.fps, ls.shown, ls.ms, n);
}
std::vector<PvShot> PvPlayShots(uint32_t window_h, const std::string& tag, bool extras) {
    std::vector<PvShot> v;
    auto add = [&](std::string stem, std::function<void(Settings&)> f, int settle = 6) {
        v.push_back({std::move(stem) + tag, [f] { PvBase(); f(Get()); }, settle});
    };
    const uint32_t xbox = window_h ? (48000 + window_h / 2) / window_h : 44;  // 480 lines, as the launcher's Original look
    add("pv_render_xbox", [xbox](Settings& s) { s.render_percent = xbox; }, 20);
    for (uint32_t r : {50u, 75u, 100u, 150u, 200u}) add("pv_render_" + std::to_string(r), [r](Settings& s) { s.render_percent = r; }, 20);
    for (uint32_t a : {0u, 2u, 4u, 8u, 16u}) add("pv_aniso_" + std::to_string(a), [a](Settings& s) { s.aniso = a; });
    v.push_back({"", [] { PvBase(); }, 40});  // the pack's pictures bound first
    add("pv_tex_0", [](Settings& s) { s.custom_textures = false; }, 240);  // the pack's pictures are let go and the game's come back: it needs time
    add("pv_tex_1", [](Settings& s) { s.custom_textures = true; }, 300);   // loaded again, the same frame as the first
    for (uint32_t b : {0u, 30u, 60u, 100u}) add("pv_bloom_" + std::to_string(b), [b](Settings& s) { s.fx_bloom = b; });
    for (uint32_t a : {0u, 50u, 100u}) add("pv_ao_" + std::to_string(a), [a](Settings& s) { s.fx_ssao = a; });
    for (int i = 0; i < 2; i++) add("pv_shafts_" + std::to_string(i), [i](Settings& s) { s.light_shafts = i != 0; s.light_beams = false; });
    for (uint32_t k : {0u, 60u, 100u})
        add("pv_shstr_" + std::to_string(k), [k](Settings& s) { s.light_shafts = true, s.light_beams = false, s.light_shafts_strength = k; });
    for (int i = 0; i < 2; i++) add("pv_beams_" + std::to_string(i), [i](Settings& s) { s.light_beams = i != 0; s.light_shafts = false; });
    for (int i = 0; i < 2; i++) add("pv_aa_" + std::to_string(i), [i](Settings& s) { s.fx_antialiasing = i != 0; });
    for (uint32_t k : {0u, 50u, 100u}) add("pv_sharpen_" + std::to_string(k), [k](Settings& s) { s.fx_sharpen = k; });
    for (int i = 0; i < 3; i++) add("pv_grade_" + std::to_string(i), [i](Settings& s) { s.fx_colour_grade = ColourGrade(i); });
    for (int i = 0; i < 2; i++) add("pv_blur_" + std::to_string(i), [i](Settings& s) { s.motion_blur = i != 0; g_pv.blur = i != 0; });
    {  // LOCAL (PON) agent/launcher3: the Upscaling page's pictures (the same frame with each upscaler; a temporal one gets a second
       // to settle on the held frame), then one clean frame of this scene for the pages with nothing to compare (Display mode,
       // Audio, Controls, Saves, Co-op ...): pv_ph-<scene>.jpg. PvBase leaves the upscaler alone, so the last shot puts it back.
        const uint32_t own_up = Get().upscaler;
        for (uint32_t u : {0u, 1u, 2u, 4u, 6u, 7u, 9u}) add("pv_up_" + std::to_string(u), [u](Settings& s) { s.upscaler = u; }, 70);
        add("pv_ph-" + PvScene(), [own_up](Settings& s) { s.upscaler = own_up; }, 70);
    }
    if (PvOnly() != "") {  // LOCAL (PON): one extras shot per run, the window already at its size from settings.toml
        v.clear();
        const std::string o = PvOnly();
        if (o.rfind("asp:", 0) == 0) v.push_back({"pv_asp_" + o.substr(4) + tag, [] { PvBase(); }, 60, true});
        else if (o.rfind("rn:", 0) == 0) v.push_back({"pv_rn_" + o.substr(3) + tag, [] { PvBase(); }, 60});
        // LOCAL (PON) agent/launcher3: lvl:<name>, one clean frame of the warped level (no HUD) for the level-select tiles
        else if (o.rfind("lvl:", 0) == 0) v.push_back({"pv_lvl_" + o.substr(4) + tag, [] { PvBase(); }, 60});
        else if (o.rfind("pace:", 0) == 0) {
            const std::string name = o.substr(5);
            std::error_code ec;
            const auto pf = ExeDir() / "launcher_art" / "pv_pace.txt";
            const uint32_t cap = name == "cap30" ? 30 : name == "cap60" ? 60 : name == "cap144" ? 144 : name == "fg_refresh" ? kFpsCapRefresh : 0;
            const bool vs = name != "unl_novsync", fg = name == "fg_refresh";
            v.push_back({"", [cap, vs, fg] {
                             PvBase();
                             Settings& st = Get();
                             st.fps_cap = cap, st.vsync = vs, st.frame_generation = fg;
                         }, 10, true, [name] { PvPaceLine(name); }, 6000});
        }
        return v;
    }
    if (!extras) return v;
    // the same frame at three screen shapes (HUD in, to show where the bars sit) and three window sizes (the middle of
    // the picture at the pixels the game drew)
    const std::pair<const char*, std::pair<uint32_t, uint32_t>> shapes[] = {{"16x9", {1600, 900}}, {"21x9", {2100, 900}}, {"32x9", {3200, 900}}};
    for (auto& [n, wh] : shapes) {
        const auto [w, h] = wh;
        PvShot s{std::string("pv_asp_") + n + tag, [w, h] { PvBase(); PvWindow(w, h); }, 60, true};
        v.push_back(s);
    }
    for (uint32_t h : {720u, 900u, 1080u}) {
        const uint32_t w = h * 16 / 9;
        v.push_back({"pv_rn_" + std::to_string(h) + tag, [w, h] { PvBase(); PvWindow(w, h); }, 60});
    }
    // the frame rate, measured: each condition held for a while, the frame times and the counters read
    v.push_back({"", [] {
                     PvBase();
                     PvWindow(1600, 900);
                     std::error_code ec;
                     std::filesystem::remove(ExeDir() / "launcher_art" / "pv_pace.txt", ec);
                     Settings& s = Get();
                     s.fps_cap = 30, s.vsync = true, s.frame_generation = false;
                 }, 110, true, [] { PvPaceLine("cap30"); }, 6000});
    struct Cond {
        const char* name;
        uint32_t cap;
        bool vsync, fg;
    };
    const Cond conds[] = {{"cap60", 60, true, false}, {"cap144", 144, true, false}, {"unl_vsync", 0, true, false}, {"unl_novsync", 0, false, false},
                          {"fg_refresh", kFpsCapRefresh, true, true}};
    for (const Cond& c : conds) {
        const std::string name = c.name;
        const uint32_t cap = c.cap;
        const bool vs = c.vsync, fg = c.fg;
        v.push_back({"", [cap, vs, fg] {
                         Settings& s = Get();
                         s.fps_cap = cap, s.vsync = vs, s.frame_generation = fg;
                     }, 130, true, [name] { PvPaceLine(name); }, 6000});
    }
    return v;
}
void PvStart(std::vector<PvShot> shots, bool hide_hud) {
    g_pv.saved = Get();
    g_pv.saved_dof = gpu::g_dof;
    g_pv.saved_imax = gpu::g_imax;
    g_pv.shots = std::move(shots);
    g_pv.at = 0;
    g_pv.wait = 0;
    g_pv.applied = false;
    g_pv.phase = 1;
    g_pv.freeze = true;
    g_pv.hide_play = hide_hud;
    g_pv.hide = hide_hud;
    LOGR("previews: %zu pictures at %s (scene %s)", g_pv.shots.size(), hide_hud ? "level play" : "a cutscene", PvScene().c_str());
}
// every pair of this run's frames compared; one line each in pv_report.txt and the log
void PvVerify() {
    const auto dir = ExeDir() / "launcher_art";
    struct Pair {
        const char *key, *off, *usual, *max;
    };
    const Pair pairs[] = {{"render", "xbox", "100", "200"}, {"aniso", "0", "16", "16"}, {"tex", "0", "1", "1"},      {"bloom", "0", "100", "100"},
                          {"ao", "0", "100", "100"},         {"shafts", "0", "1", "1"},  {"shstr", "0", "60", "100"}, {"beams", "0", "1", "1"},    {"aa", "0", "1", "1"},
                          {"sharpen", "0", "100", "100"},    {"grade", "0", "1", "2"},   {"blur", "0", "1", "1"},
                          {"up", "0", "2", "1"}};  // LOCAL (PON) agent/launcher3: native against DLSS Quality and DLAA
    FILE* rep = _wfopen((dir / "pv_report.txt").c_str(), L"a");
    auto line = [&](const std::string& scene, const std::string& key, const std::string& off, const std::string& usual, const std::string& mx,
                    const std::string& suffix) {
        double su = 0, mu = 0, sm = 0, mm = 0, fx = 0.5, fy = 0.5, gx, gy;
        const bool a = gpu::PvDiff("pv_" + key + "_" + off + suffix, "pv_" + key + "_" + usual + suffix, su, mu, fx, fy);
        const bool b = gpu::PvDiff("pv_" + key + "_" + off + suffix, "pv_" + key + "_" + mx + suffix, sm, mm, gx, gy);
        if (!a) return;
        if (!b) sm = su, mm = mu;
        if (rep) std::fprintf(rep, "R %s %s %.4f %.3f %.4f %.3f %.3f %.3f\n", scene.c_str(), key.c_str(), su, mu, sm, mm, fx, fy);
        const bool ok = su >= 0.10 || mu >= 0.30;
        LOGR("preview %s in %s: %s (%.3f%% of the picture changed, mean %.2f)", key.c_str(), scene.c_str(), ok ? "ok" : "no visible difference", su, mu);
    };
    for (const std::string& scene : g_pv.round_tags)
        for (const Pair& p : pairs) line(scene, p.key, p.off, p.usual, p.max, "_x" + scene);
    for (int r = 0; r < 4; r++) {
        const std::string suffix = "_c" + std::to_string(PvIdx() * 4 + r);
        line("c" + std::to_string(PvIdx() * 4 + r), "imax", "0", "1", "1", suffix);
        line("c" + std::to_string(PvIdx() * 4 + r), "dof", "0", "2", "3", suffix);
    }
    if (rep) std::fclose(rep);
}
void PvEnd() {
    Get() = g_pv.saved;
    ApplyDisplay();
    gpu::g_dof = g_pv.saved_dof;
    gpu::g_imax = g_pv.saved_imax;
    g_pv.blur = false;
    g_pv.hide = false;
    g_pv.freeze = false;
    g_pv.phase = 0;
    g_pv.wait_from = g_pv.round_end = NowMs();
    if (g_pv.cut_done && g_pv.play_done) {
        g_pv.phase = 2;
        LOGR("previews: done, closing");
        std::thread([] {  // the pictures are written on their own threads: give them time
            std::this_thread::sleep_for(std::chrono::seconds(5));
            PvVerify();
            if (HWND w = static_cast<HWND>(Window())) PostMessageW(w, WM_CLOSE, 0, 0);
        }).detach();
    }
}
// once per present, with the art lock held; the stem to save this frame as, or nullptr
const char* PvTick(uint32_t h) {
    static std::string out;
    const int64_t now = NowMs();
    if (g_pv.phase == 2) return nullptr;
    if (g_pv.phase == 0) {
        const bool bars = now - g_bars_ms.load() < 200, film = now - g_film_ms.load() < 500;
        if (bars && now - g_pv.last_bars > 400) g_pv.bars_from = now;
        if (bars) g_pv.last_bars = now;
        if (bars || film) g_art_calm_since = now;  // LOCAL (PON): the loading screen draws bars too
        const bool same_bars = g_pv.bars_from == g_pv.round_bars;
        if (!PvOnly().empty()) g_pv.cut_done = true;  // LOCAL (PON): a single-shot run takes no cutscene frames
        const bool warp = PvWarp();
        // with the warp there is no checkpoint to wait for: the health bar has been on screen for 3 s (the player has control)
        bool in_play = warp ? !g_art_level.empty() && now - g_art_level_ms > 8000 && now - g_art_calm_since > 3000 && now - g_hud_last.load() < 300 &&
                                  now - g_hud_from.load() > 3000
                            : g_art_play_ms && now - g_art_calm_since > 2500 && now - g_art_play_ms > 2500;
        // PON_PV_LIGHTS=1: a scene for the light shafts and beams: the level play rounds wait until the ceiling light panels
        // (LightTextures, d3d12.cpp) have been in view for a second and a half, so the pair shows the effect
        static const bool want_lights = PvEnv("PON_PV_LIGHTS", "0") == "1";
        const bool lights_ok = !want_lights || (now - g_light_last.load() < 300 && now - g_light_from.load() > 1500);
        // LOCAL (PON) agent/launcher3: the Rat Maze office (the verified light panels) shows no health bar at the warp: with the
        // panels in view for 1.5 s, the level in for 20 s and calm for 5 s, the play round goes ahead without the HUD
        if (want_lights && warp && lights_ok && !g_art_level.empty() && now - g_art_level_ms > 20000 && now - g_art_calm_since > 5000) in_play = true;
        in_play = in_play && lights_ok;
        // LOCAL (PON): a single-shot run (PON_PV_ONLY) on a warped level: 25 s in and calm for 10 s is enough, with or without the HUD
        if (!PvOnly().empty() && warp) in_play = in_play || !g_art_level.empty() && now - g_art_level_ms > 100000 && now - g_art_calm_since > 10000;
        // LOCAL (PON) agent/launcher3: a level-select tile shot (lvl:) takes the level once it is in and calm, HUD or not
        if (PvOnly().rfind("lvl:", 0) == 0 && warp)
            in_play = in_play || !g_art_level.empty() && now - g_art_level_ms > 30000 && now - g_art_calm_since > 6000;
        // PON_PV_ROUNDS: how many level play rounds this scene takes (1 to 3, default 3)
        static const int max_rounds = std::clamp(std::atoi(PvEnv("PON_PV_ROUNDS", "3").c_str()), 1, 3);
        static int64_t last_note = 0;
        if (now - last_note > 10000) {  // what the harness is waiting for, every 10 s
            last_note = now;
            LOGR("previews: waiting (level %s %lld ms, calm %lld ms, hud last %lld ms / for %lld ms, lights last %lld ms / for %lld ms, bars %d)",
                 g_art_level.c_str(), (long long)(now - g_art_level_ms), (long long)(now - g_art_calm_since), (long long)(now - g_hud_last.load()),
                 (long long)(now - g_hud_from.load()), (long long)(now - g_light_last.load()), (long long)(now - g_light_from.load()), int(bars));
        }
        // with the warp, not the loading screen's bars: the level has been in for 2 s
        if (!g_pv.cut_done && lights_ok && (g_art_play_ms || (warp && !g_art_level.empty() && now - g_art_level_ms > 2000)) && bars && !film && now - (same_bars ? g_pv.round_end : g_pv.bars_from) > (same_bars ? 4500 : 1500)) {
            g_pv.round_bars = g_pv.bars_from;
            g_pv.cut_done = ++g_pv.cut_rounds >= 4;
            PvStart(PvCutsceneShots(PvIdx() * 4 + g_pv.cut_rounds - 1, h), false);
        } else if (!g_pv.play_done && in_play && now - g_pv.wait_from > (g_pv.play_rounds ? 9000 : 1000)) {
            // up to three rounds, some seconds apart: the camera and the fight move on, and each effect keeps the round it shows best in
            g_pv.cut_done = true;
            const std::string scene = PvScene() + "r" + std::to_string(g_pv.play_rounds);
            g_pv.round_tags.push_back(scene);
            g_pv.play_done = ++g_pv.play_rounds >= max_rounds;
            PvStart(PvPlayShots(h, "_x" + scene, PvExtras() && g_pv.play_rounds == 1), true);
        }
        return nullptr;
    }
    PvShot& shot = g_pv.shots[g_pv.at];
    if (!g_pv.applied) {
        g_pv.hide = g_pv.hide_play && !shot.hud;
        shot.set();
        g_pv.applied_ms = NowMs();
        g_pv.applied = true;
        g_pv.wait = shot.settle;
        return nullptr;
    }
    if (--g_pv.wait > 0 || NowMs() - g_pv.applied_ms < shot.min_ms) return nullptr;
    out = shot.stem;
    if (shot.done) shot.done();
    g_pv.applied = false;
    if (++g_pv.at >= g_pv.shots.size()) PvEnd();
    return out.empty() ? nullptr : out.c_str();
}
}  // namespace

// LOCAL (PON): the launcher, once every scene's run has ended: per row the scene where its pair differs most, cutscene
// rows from the best looking round whose pairs differ; the chosen frames become pv_<row>_<value>.jpg, the rest are deleted,
// pv_status.txt says per row what was found
void PreviewsFinish() {
    namespace fs = std::filesystem;
    const fs::path dir = ExeDir() / "launcher_art";
    struct Rec {
        std::string scene;
        double su, mu, sm, mm, fx, fy;
    };
    std::map<std::string, std::vector<Rec>> by_key;
    if (FILE* f = _wfopen((dir / "pv_report.txt").c_str(), L"r")) {
        char tag[4], scene[64], key[64];
        double su, mu, sm, mm, fx, fy;
        while (std::fscanf(f, "%3s %63s %63s %lf %lf %lf %lf %lf %lf", tag, scene, key, &su, &mu, &sm, &mm, &fx, &fy) == 9) by_key[key].push_back({scene, su, mu, sm, mm, fx, fy});
        std::fclose(f);
    }
    std::map<std::string, double> score;  // cutscene candidates
    if (FILE* f = _wfopen((dir / "pv_scores.txt").c_str(), L"r")) {
        char name[128];
        double sc;
        while (std::fscanf(f, "%127s %lf", name, &sc) == 2)
            if (std::string(name).rfind("pv_dof_2_c", 0) == 0) score["c" + std::to_string(std::atoi(name + 10))] = sc;
        std::fclose(f);
    }
    std::error_code ec;
    FILE* status = _wfopen((dir / "pv_status.txt").c_str(), L"w");
    auto ok_of = [](const Rec& r) { return r.su >= 0.10 || r.mu >= 0.30; };
    auto copy_set = [&](const std::string& key, const std::vector<std::string>& values, const std::string& suffix) {
        for (const std::string& v : values) {
            const std::string stem = "pv_" + key + "_" + v;
            fs::copy_file(dir / (stem + suffix + ".jpg"), dir / (stem + ".jpg"), fs::copy_options::overwrite_existing, ec);
        }
    };
    const std::map<std::string, std::vector<std::string>> values = {
        {"render", {"xbox", "50", "75", "100", "150", "200"}}, {"aniso", {"0", "2", "4", "8", "16"}}, {"tex", {"0", "1"}}, {"bloom", {"0", "30", "60", "100"}},
        {"ao", {"0", "50", "100"}}, {"shafts", {"0", "1"}}, {"shstr", {"0", "60", "100"}}, {"beams", {"0", "1"}}, {"aa", {"0", "1"}}, {"sharpen", {"0", "50", "100"}},
        {"grade", {"0", "1", "2"}}, {"blur", {"0", "1"}}, {"imax", {"0", "1"}}, {"dof", {"0", "1", "2", "3"}},
        {"up", {"0", "1", "2", "4", "6", "7", "9"}}};  // LOCAL (PON) agent/launcher3
    for (auto& [key, vals] : values) {
        auto it = by_key.find(key);
        if (it == by_key.end()) {
            LOGR("preview %s: no picture made", key.c_str());
            if (status) std::fprintf(status, "%s none 0 0\n", key.c_str());
            continue;
        }
        const Rec* best = nullptr;
        const bool cut = key == "imax" || key == "dof";
        for (const Rec& r : it->second) {
            if (cut) {  // the cutscene round: both pairs must differ, then the better scored picture
                bool both = true;
                for (const char* other : {"imax", "dof"}) {
                    bool found = false;
                    for (const Rec& o : by_key[other])
                        if (o.scene == r.scene && ok_of(o)) found = true;
                    both = both && found;
                }
                const double sc = score.count(r.scene) ? score[r.scene] : 0, bsc = best && score.count(best->scene) ? score[best->scene] : -1;
                if (!best || (both && sc > bsc) || (!both && !ok_of(*best) && r.su > best->su)) best = &r;
                if (both && best != &r && sc > bsc) best = &r;
            } else if (!best || r.su > best->su) {
                best = &r;
            }
        }
        if (!best) continue;
        copy_set(key, vals, cut ? "_" + best->scene : "_x" + best->scene);
        const bool ok = ok_of(*best);
        LOGR("preview %s: %s (scene %s, %.3f%% changed, mean %.2f)", key.c_str(), ok ? "ok" : "no visible difference", best->scene.c_str(), best->su, best->mu);
        if (status) std::fprintf(status, "%s %s %.4f %.3f %s %.3f %.3f\n", key.c_str(), ok ? "ok" : "none", best->su, best->mu, best->scene.c_str(), best->fx, best->fy);
    }
    if (status) std::fclose(status);
    // the screen shapes and sizes come from the first scene
    for (const char* stem : {"pv_asp_16x9", "pv_asp_21x9", "pv_asp_32x9", "pv_rn_720", "pv_rn_900", "pv_rn_1080"})
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.path().filename().string().rfind(std::string(stem) + "_x", 0) == 0) {
                fs::copy_file(e.path(), dir / (std::string(stem) + ".jpg"), fs::copy_options::overwrite_existing, ec);
                break;
            }
    // LOCAL (PON) agent/launcher3: each scene's clean frame (pv_ph-<scene>_x<scene>r<n>.jpg): the first round's becomes pv_ph-<scene>.jpg
    {
        std::vector<fs::path> ph;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.path().filename().string().rfind("pv_ph-", 0) == 0 && e.path().filename().string().find("_x") != std::string::npos) ph.push_back(e.path());
        std::sort(ph.begin(), ph.end());
        for (const fs::path& f : ph) {
            const std::string n = f.filename().string();
            const fs::path to = dir / (n.substr(0, n.find("_x")) + ".jpg");
            if (!fs::exists(to, ec)) fs::copy_file(f, to, ec);
        }
    }
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("pv_", 0) == 0 && (n.find("_x") != std::string::npos || n.find("_c") != std::string::npos)) fs::remove(e.path(), ec);
    }
    fs::remove(dir / "pv_report.txt", ec);
    fs::remove(dir / "pv_scores.txt", ec);
}

bool PvHideHud() { return g_pv.hide.load(); }
void PvSetHide(bool hide) { g_pv.hide = hide; }  // LOCAL (PON): fx_pairs.cpp hud@0/1 shots (launcher Game page pictures)
bool PreviewFreeze() { return g_pv.freeze.load(); }
bool PreviewBlur() { return g_pv.blur.load(); }
bool MakingPreviews() { return PvOn(); }

const char* ArtTick(uint32_t w, uint32_t h) {  // w: the width shown
#ifdef PON_UWP
    // UWP PORT: no launcher here to show it, and taking it left the HUD out for 4 frames and stopped the game for a moment, seen as a
    // flicker about a minute into a level
    return nullptr;
#endif
    if (!ArtOn() || !w || !h) return nullptr;
    if (PvOn() && w && h) {
        std::lock_guard<std::mutex> lk(g_art_mu);
        return PvTick(h);
    }
    static std::string out;
    std::lock_guard<std::mutex> lk(g_art_mu);
    const int64_t now = NowMs();
    if (now - g_film_ms.load() < 500 || now - g_bars_ms.load() < 500) {
        g_art_calm_since = now;
        g_art_pending = nullptr;
        g_art_hide = 0;
        return nullptr;
    }
    const float shape = float(w) / float(h);
    const char* tag = shape > 3.0f ? "32x9" : shape > 2.0f ? "21x9" : "16x9";
    auto file = [&](const char* slot) {
        return std::string(slot) == "bg" ? "bg_" + std::string(tag) : std::string(slot);
    };
    if (g_art_pending) {  // the HUD has been left out for a few frames: this one is saved
        if (--g_art_hide > 0) return nullptr;
        out = file(g_art_pending->slot);
        g_art_pending = nullptr;
        LOGR("launcher art: saving %s from %s", out.c_str(), g_art_level.c_str());
        return out.c_str();
    }
    if (g_art_level.empty()) return nullptr;
    for (const ArtSpot& s : kArtSpots) {
        if (g_art_level != s.level || now - g_art_calm_since < int64_t(s.after * 1000)) continue;
        if (!g_art_play_ms || now - g_art_play_ms < int64_t(s.after * 1000)) continue;
        static std::vector<std::string> tried;  // one try per picture and run
        if (std::find(tried.begin(), tried.end(), file(s.slot)) != tried.end()) continue;
        std::error_code ec;
        if (std::filesystem::exists(ExeDir() / "launcher_art" / (file(s.slot) + ".jpg"), ec)) continue;
        tried.push_back(file(s.slot));
        g_art_pending = &s;
        g_art_hide = 4;
        return nullptr;
    }
    return nullptr;
}
// LOCAL (PON): netplay / determinism mode (src/game/netplay.cpp): --net host|join, --net-det, PON_NET, PON_DET.
// Both games must run the same logic on the same frames, so the frame rate is the console's 30 (one tick a frame).
bool Deterministic() {
    static const bool on = [] {
        const wchar_t* cl = GetCommandLineW();
        const char* e1 = std::getenv("PON_DET");
        const char* e2 = std::getenv("PON_NET");
        return (e1 && *e1 && *e1 != '0') || (e2 && *e2) || std::wcsstr(cl, L"--net ") || std::wcsstr(cl, L"--net-det");
    }();
    return on;
}
void (*g_toast)(const char*) = nullptr;  // LOCAL (PON) agent/int
std::string FgKindName(uint32_t k) {
    if (k == 7) return "DLSS Dynamic";
    if (k >= 2 && k <= 6) return "DLSS " + std::to_string(k) + "x";
    return "AMD FSR";
}

double GameFps() {
    // LOCAL (PON) agent/objsmooth: tests with PON_DET_REDRAW=K show K pictures a tick: the clock for that
    static const double det_k = [] { const char* v = std::getenv("PON_DET_REDRAW"); return v ? std::clamp(std::atof(v), 1.0, 8.0) : 1.0; }();
    if (const int t = g_skip_turbo.load(std::memory_order_relaxed)) return double(t);  // LOCAL (PON) agent/skip
    if (Deterministic()) return 30.0 * det_k;  // LOCAL (PON)
    if (g_hold30) return 30.0;
    // films are 30 fps pictures and in-engine cutscenes tick at 30: above that they judder. LOCAL (PON): one state with
    // hysteresis (CutsceneActive), so the rate no longer flaps between 30 and 60 at fades inside a cutscene
    if (CutsceneActive()) return 60.0;  // LOCAL (PON): the user's call: cutscenes and films locked to 60, frame generation off (d3d12 FrameGenFrame)
    // frame generation draws the pictures between the game's: it needs each game picture to be a new one, so the game
    // stays at its own 30 (a redraw of the same tick would read as no motion, then a jump)
    if (Get().frame_generation && Get().renderer == Renderer::D3D12 && !SplitSession()) return 30.0;  // LOCAL (PON) agent/split60: no frame generation under split
    if (Get().fps_cap == 30) return 30.0;  // LOCAL (PON): a 30 cap runs the game at 30 (H menu, launcher), switched live like the cutscene hold
    static const char* env = std::getenv("PON_FPS");  // test override
    // LOCAL (PON) agent/pace60: with smooth_60 every frame is a new picture, so a cap above 60 (or the screen's refresh) is a
    // real frame rate: the game runs at it (the logic stays 30 a second, hooks.cpp). Without smooth_60 they only repeated pictures.
    if (!env && (SmoothSetting() || EngineSmoothMode())) {
        uint32_t want = Get().fps_cap;
        if (want == kFpsCapRefresh || want == 0) want = RefreshRate();
        if (want > 60) return want > 360 ? 360.0 : double(want);
    }
    // default 60 (L60c 2026-12-22: level one held 60 fps, 30 ticks/s, input works). Above 30 a button press that lands on a frame without a logic tick is lost
    if (!env) return 60.0;  // LOCAL (PON): 60 again: films and in-engine cutscenes hold 30 (film pictures, letterbox bars)
    uint32_t cap = uint32_t(std::atoi(env));
    if (cap == kFpsCapRefresh || cap == 0) cap = RefreshRate();
    if (cap < 30) cap = cap ? 30 : 60;
    return cap > 360 ? 360.0 : double(cap);
}

void Pace() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    uint32_t cap = Get().fps_cap;
    if (cap == kFpsCapRefresh) cap = RefreshRate();
    // LOCAL (PON): without frame generation the game's own pictures top out at 60; a higher cap (up to 360) is for the shown frames
    if (!Get().frame_generation && cap > 60) cap = 60;
    auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) Sleep(1);
    while (clock::now() < next) std::this_thread::yield();
}

}  // namespace app

namespace {

// relaunched: the previous instance's window (kernel::Relaunch), so this one opens on the same monitor
RECT StartRect() {
    RECT r{0, 0, 1280, 720};
    RECT from{};
    const wchar_t* p = std::wcsstr(GetCommandLineW(), L" --window ");
    if (p && swscanf(p + 10, L"%ld,%ld,%ld,%ld", &from.left, &from.top, &from.right, &from.bottom) == 4) r = from;
    return r;
}

}  // namespace

#ifdef PON_UWP  // UWP PORT: uwp/uwp_app.cpp has the app's entry and calls this on its own thread
int PonGameMain() {
    HINSTANCE inst = nullptr;
#else
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
#endif
    // LOCAL (ETM): F1 in game starts this program again with --after-pid <the old one>: it waits for it to be gone, so
    // the two never hold the saves and the settings together, then shows the launcher
    const bool in_game_launcher = std::wcsstr(GetCommandLineW(), L"--in-game-launcher") != nullptr;
    if (const wchar_t* a = std::wcsstr(GetCommandLineW(), L"--after-pid ")) {
        if (HANDLE old = OpenProcess(SYNCHRONIZE, FALSE, DWORD(_wtoi(a + 12)))) {
            WaitForSingleObject(old, 20000);
            CloseHandle(old);
        }
    }
    SetUnhandledExceptionFilter(app::WriteCrashDump);
    std::signal(SIGABRT, [](int) { app::WriteCrashDump(nullptr); });
    timeBeginPeriod(1);
    // LOCAL (PON) agent/opt: Windows 11 drops the 1 ms timer resolution of a process whose window is minimised or
    // covered (sleeps round up to 15.6 ms: late vertical blanks, missed 60 Hz frames when alt-tabbed or in tests). Ask
    // to keep it. PON_OPT_OFF=1 leaves the default.
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
    if (!std::getenv("PON_OPT_OFF")) {
        PROCESS_POWER_THROTTLING_STATE pt{};
        pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        pt.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION | PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        pt.StateMask = 0;  // neither throttled: timer requests honoured, no EcoQoS
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt));
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // one log a session: a relaunch into another image carries on its predecessor's
    bool relaunched = std::wcsstr(GetCommandLineW(), L"--relaunched") != nullptr;
    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    if (in_game_launcher) log += "-launcher";
    logx::Init((app::ExeDir() / "logs").string(), log, relaunched);
    app::Load();
    if (std::wcsstr(GetCommandLineW(), L"--prepare")) {  // LOCAL (ETM): RecompLauncher Easy Setup; ends at once, without the game's normal shutdown
        const int code = app::setup::RunPrepare();
        TerminateProcess(GetCurrentProcess(), UINT(code));
        return code;
    }
    if (in_game_launcher) {  // LOCAL (ETM): F1 in game: only the launcher, over the running game
        app::RunLauncher();
        return app::g_quit_game ? 3 : 0;  // LOCAL (PON): 3 = Quit game was chosen: the game closes too
    }
    if (app::kGame.init) app::kGame.init();
    if (relaunched && !logx::kVerbose) LOGR("Relaunched: %s", IMAGE_XBE);
    else app::LogSystem();

    app::GameFiles game;
    if (!app::RunLauncher()) return 0;  // LOCAL (ETM): first, so a missing game file can be loaded in it
    app::coop::LogSettings();  // LOCAL (PON): the Multiplayer page's choices, as the game starts with them
    app::coop::BindPads();     // LOCAL (PON): the players' choice of controller
    app::coop::ArmOnline();    // LOCAL (PON): an online start becomes a netplay session (one-shot)
    if (!app::FindGame(game)) return 1;
    if (!app::PrepareGameCode(game)) return 1;

    bool splash = app::OpenSplash(), handover = app::StartHandover();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = app::WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = app::kGame.name;
    RegisterClassExW(&wc);
    RECT start = StartRect();
    app::g_hwnd = CreateWindowExW(0, wc.lpszClassName, app::kGame.title, WS_POPUP, start.left, start.top,
                                  start.right - start.left, start.bottom - start.top, nullptr, nullptr, inst, nullptr);
    // behind a splash the window stays hidden until the game's first frame; handed over, it is set up hidden
    if (handover) {
        app::ApplyNow();
    } else if (!splash) {
        app::ApplyNow();
        ShowWindow(app::g_hwnd, app::Background() ? SW_SHOWNOACTIVATE : SW_SHOW);  // LOCAL (ETM): XBE_BACKGROUND
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    if (app::ConsoleLook())  // UWP PORT: a smooth font for the on-screen words instead of ImGui's small pixel font
        for (size_t i = 0; i < app::launcher::kArtCount; i++)
            if (!std::strcmp(app::launcher::kArt[i].name, "Barlow-SemiBold.ttf")) {
                ImFontConfig fc;
                fc.FontDataOwnedByAtlas = false;
                io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(app::launcher::kArt[i].data), int(app::launcher::kArt[i].size), 36.0f, &fc);
            }
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplWin32_Init(app::g_hwnd);

    input::Init();
    if (app::kGame.window) app::kGame.window(app::g_hwnd);
    std::wstring hdd = app::Instance() > 1 ? L"hdd" + std::to_wstring(app::Instance()) : L"hdd";
    hdd = PonDevHddName(hdd);  // LOCAL (PON): developer tools "unlock all" run on a copy of the save drive
    if (app::Instance())
        SetWindowTextW(app::g_hwnd, (std::wstring(app::kGame.title) + L" [" + std::to_wstring(app::Instance()) + L"]").c_str());
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / hdd).string())) {
        app::TestSafeMessageBoxW(app::g_hwnd, L"The game failed to start, see the log in the logs folder.", app::kGame.short_title,
                    MB_ICONERROR);
        return 1;
    }

    app::StartTitleStats();  // LOCAL (ETM)

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (app::g_mode_changed) ChangeDisplaySettingsW(nullptr, 0);
    logx::Flush();
    kernel::Shutdown(0);
}
