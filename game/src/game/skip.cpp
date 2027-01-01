// LOCAL (PON) agent/skip: OPTIONS (Xbox Start) skips in-level cutscenes. Full screen films: films.cpp (PonFilmPad / SkipFilm);
// here they only get the hint and end a fast run.
//
// In-level (scripted) scenes: nothing is cut. The game runs its own frames, one logic tick of 1/30 s each, as fast as the PC
// can (app::g_skip_turbo: the blank rate is raised, the draws are dropped, the mixer takes a tick's worth of sound per tick
// and plays silence, the picture is covered), until the cutscene ends. Every script, spawn, objective and checkpoint runs
// as when watched. The fast run also ends when the scene stands still (it waits for the player), a film starts or the level
// changes. Off online. All decisions are made from game state at the frame end and from the pad the game reads (the frame's
// input; either player's Start in local co-op).
//   PON_SKIP=0          off (Start pauses, as before)
//   PON_SKIP_AUTO=<n>   test: port 1 presses Start n frames after something became skippable (PON_SKIP_AUTO_PORT=1: player 2 does)
//   PON_SKIP_FPS=<fps>  the fast run's frame rate target (default 240)
//   PON_SKIP_SHOTS=a,b  test: pictures (with the overlay) at those frame ends; in deterministic runs the same moments in both
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "common/features.h"
#include "common/matrix_rain.h"  // UWP PORT
#include "core/input.h"
#include "core/log.h"
#include "game/coop.h"
#include "game/skip.h"
#include "gpu/backend.h"
#include "gpu/pad_glyphs.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace pon_net { bool Online(); bool OnGameThread(); bool FilmShared(); }
namespace {
constexpr uint32_t kGame = 0x2EEC54;
constexpr uint16_t kStartBit = 0x10;

bool On() {
    static const bool on = [] { const char* v = std::getenv("PON_SKIP"); return !(v && *v == '0'); }();
    return on;
}
double TurboFps() {
    static const double f = [] { const char* v = std::getenv("PON_SKIP_FPS"); return v && *v ? std::clamp(std::atof(v), 60.0, 960.0) : 240.0; }();
    return f;
}
bool Net() { return pon_net::Online(); }  // an online session (Active() is every deterministic run)
bool Ptr(uint32_t p) { return (p >= 0x10000 && p < 0x08000000) || (p >= 0x80000000u && p < mem::PhysicalEnd()); }
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---- state (game thread; the atomics are read by the overlay) ----------------------------------------------------------
std::atomic<bool> g_scene_skippable{false}, g_turbo{false};
std::atomic<int> g_cover{0};            // frames the cover stays after a fast run
std::atomic<double> g_hint_from{0};     // when the skippable state began, or a button was last pressed in it
std::atomic<bool> g_film_on{false};     // a full screen film is playing (for the hint)
bool g_want_turbo = false;              // asked by the pad, taken at the frame end
bool g_swallow[4] = {}, g_was_start[4] = {};

struct Track { int last = -1, top = -1; uint64_t seen = 0; };
std::unordered_map<uint32_t, Track> g_scripts;
uint64_t g_frame = 0, g_moved = 0, g_newmax = 0, g_seen_cut = 0;
uint32_t g_level = 0;
int g_cut_run = 0;
// the fast run
uint64_t g_t_frame = 0, g_t_tick = 0;
double g_t_wall = 0;

// a full screen film is being shown
bool FilmFresh() { return app::FilmIsOn(); }

// the running scripts: did any move, did any get further than ever
void WatchScripts(uint32_t gs, bool& moved, bool& further) {
    moved = further = false;
    const uint32_t mgr = kernel::R32(gs + 0x410);
    if (!Ptr(mgr)) return;
    uint32_t node = kernel::R32(mgr + 4);
    for (int i = 0; i < 4096 && Ptr(node); i++, node = kernel::R32(node)) {
        const uint32_t script = kernel::R32(node + 8);
        if (!Ptr(script)) continue;
        const int fr = int(int16_t(kernel::R16(script + 0xC)));
        auto [it, fresh] = g_scripts.try_emplace(script);
        Track& t = it->second;
        t.seen = g_frame;
        if (fresh) t.last = t.top = fr, further = moved = true;
        if (fr != t.last) t.last = fr, moved = true;
        if (fr > t.top) t.top = fr, further = true;
    }
    // a script that left the list: its object is used again for a later one, which starts its own count
    std::erase_if(g_scripts, [](const auto& e) { return e.second.seen != g_frame; });
}

void EndTurbo(const char* why) {
    if (!g_turbo.load()) return;
    g_turbo = false;
    app::g_skip_turbo = 0;
    g_cover = 6;
    LOGR("skip: fast run ends (%s) at net frame %u: %llu frames, %llu ticks (%.1f s of the game) in %.2f s", why, app::g_net_frame.load(), (unsigned long long)(g_frame - g_t_frame),
         (unsigned long long)(app::g_game_ticks.load() - g_t_tick), double(app::g_game_ticks.load() - g_t_tick) / 30.0, Now() - g_t_wall);
}
}  // namespace

namespace pon_skip {
bool Turbo() { return g_turbo.load(std::memory_order_relaxed); }

void Pad(int port, input::Pad& pad) {
    if (!On() || port < 0 || port > 3) return;
    static const int autopress = [] { const char* v = std::getenv("PON_SKIP_AUTO"); return v ? std::atoi(v) : 0; }();
    static const int autoport = [] { const char* v = std::getenv("PON_SKIP_AUTO_PORT"); return v ? std::atoi(v) : 0; }();
    if (autopress > 0 && port == autoport) {  // test: a real press on this port's pad, held for a few frames
        static uint64_t since = 0;
        const bool can = g_scene_skippable.load();
        if (!can) since = 0;
        else if (!since) since = g_frame + 1;
        if (since && g_frame >= since + uint64_t(autopress) && g_frame < since + uint64_t(autopress) + 4) pad.buttons |= kStartBit;
    }
    // LOCAL (PON): online: the skip is part of the lockstep (the agreed input, the game's own state, game frames), so both PCs run the
    // scene through from the same frame. Only the game thread looks for the press: other threads poll at their own times
    if (Net() && !pon_net::OnGameThread()) {
        if (g_turbo.load()) pad = input::Pad{.connected = pad.connected};
        else if (g_scene_skippable.load() || g_swallow[port]) pad.buttons &= uint16_t(~kStartBit);
        return;
    }
    const bool start = (pad.buttons & kStartBit) != 0;
    const bool edge = start && !g_was_start[port];
    g_was_start[port] = start;
    if (!start) g_swallow[port] = false;
    bool any = pad.buttons != 0;
    for (int i = 0; i < 8; i++) any = any || pad.analog[i] > 64;
    if (g_turbo.load()) {  // nothing reaches the game while the scene is run through
        pad.buttons = 0;
        for (uint8_t& a : pad.analog) a = 0;
        pad.lx = pad.ly = pad.rx = pad.ry = 0;
        g_swallow[port] = start;
        return;
    }
    const bool film = FilmFresh(), scene = g_scene_skippable.load();
    if (film && start && pon_net::FilmShared()) g_swallow[port] = true;  // LOCAL (PON): the press is the film's (films.cpp), not the pause menu's
    if ((film || scene) && any) g_hint_from = Now();
    if (scene && !film && (Net() || !app::LauncherOverGame())) {  // LOCAL (PON): online: nothing of this PC alone
        if (edge) {
            g_want_turbo = true;
            g_swallow[port] = true;
            LOGR("skip: Start on port %d during a scene (frame %llu)", port + 1, (unsigned long long)g_frame);
        }
        pad.buttons &= uint16_t(~kStartBit);
    }
    if (g_swallow[port]) pad.buttons &= uint16_t(~kStartBit);
}

void FrameEnd() {
    if (!On()) return;
    // LOCAL (PON): online: counted in lockstep frames (calls between two of them differ from PC to PC: loading loops)
    if (Net()) {
        const uint32_t f = app::g_net_frame.load();
        if (f == g_frame) return;
        g_frame = f;
    } else {
        g_frame++;
    }
    if (g_cover > 0) g_cover--;
    static const std::vector<uint64_t> shots = [] {
        std::vector<uint64_t> v;
        for (const char* p = std::getenv("PON_SKIP_SHOTS"); p && *p;) {
            v.push_back(std::strtoull(p, nullptr, 10));
            p = std::strchr(p, ',');
            if (p) p++;
        }
        return v;
    }();
    for (uint64_t s : shots)
        if (s == g_frame) gpu::g_capture = true, LOGR("skip: picture at frame %llu", (unsigned long long)g_frame);
    const bool film = FilmFresh();
    if (film && !g_film_on.load()) g_hint_from = Now();
    g_film_on = film;
    const uint32_t gs = kernel::R32(kGame);
    const int l = Ptr(gs) ? int(kernel::R32(gs + 0x120)) : -1;
    const uint32_t level = Ptr(gs) ? kernel::R32(gs + 0x13C) : 0;
    if (level != g_level) {
        g_level = level;
        g_scripts.clear();
        g_cut_run = 0;
        g_want_turbo = false;
        EndTurbo("the level changed");
    }
    bool mode = false, bars = false, moved = false, further = false;
    if (Ptr(level) && Ptr(kernel::R32(gs + 0x144)) && l > 0 && l != 19) {  // in a level, not in the menus
        mode = coop::CutsceneMode();
        bars = !film && app::CutsceneFreshMs() < 150;
        WatchScripts(gs, moved, further);
    }
    if (moved) g_moved = g_frame;
    if (further) g_newmax = g_frame;
    const bool cut = mode || bars;
    g_cut_run = cut ? g_cut_run + 1 : 0;
    if (cut) g_seen_cut = g_frame;
    // skippable: a cutscene that goes on (its scripts move). A scene that waits for the player, or the pause menu over one, does not.
    // LOCAL (PON): online too (the load gate, netload.cpp, keeps the loads on the same frames): there this PC's own menus do not count
    const bool skippable = !film && g_cut_run >= 3 && g_frame - g_moved <= 20 && (Net() || (!app::LauncherOverGame() && !features::MenuOpen()));
    if (skippable != g_scene_skippable.load()) {
        if (skippable) g_hint_from = Now();
        g_scene_skippable = skippable;
        LOGR("skip: scene %s (frame %llu tick %llu level %d mode %d bars %d)", skippable ? "can be skipped" : "no longer skippable",
             (unsigned long long)g_frame, (unsigned long long)app::g_game_ticks.load(), l, int(mode), int(bars));
    }
    if (g_want_turbo) {
        g_want_turbo = false;
        if (skippable && !g_turbo.load()) {
            g_turbo = true;
            app::g_skip_turbo = int(TurboFps());
            g_t_frame = g_frame, g_t_tick = app::g_game_ticks.load(), g_t_wall = Now();
            g_newmax = g_frame;
            LOGR("skip: fast run starts (level %d, frame %llu)", l, (unsigned long long)g_frame);
        }
    }
    if (g_turbo.load()) {
        if (film) EndTurbo("a film starts");
        else if (!cut && g_frame - g_seen_cut >= 6) EndTurbo("the cutscene is over");
        else if (g_frame - g_newmax > 150) EndTurbo("the scene stands still: it waits for something");
        else if (g_frame - g_t_frame > 30 * 600) EndTurbo("ten minutes of the game");
    }
}

// ---- overlay ------------------------------------------------------------------------------------------------------------
void Ui() {
    if (!On()) return;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float w = io.DisplaySize.x, h = io.DisplaySize.y, size = std::max(16.0f, h / 38.0f);
    ImFont* font = ImGui::GetFont();
    if (g_turbo.load() || g_cover.load() > 0) {
        if (app::ConsoleLook()) return pon_rain::Draw(dl, w, h, Now(), 1.0f);  // UWP PORT: falling code instead of "Skipping..."
        dl->AddRectFilled(ImVec2(0, 0), ImVec2(w, h), IM_COL32(0, 0, 0, 255));
        const char* t = "Skipping...";
        const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, t);
        dl->AddText(font, size, ImVec2((w - ts.x) * 0.5f, (h - ts.y) * 0.5f), IM_COL32(200, 200, 200, 255), t);
        return;
    }
    if (!(g_scene_skippable.load() || (g_film_on.load() && (!Net() || pon_net::FilmShared()))) || app::LauncherOverGame()) return;
    const double age = Now() - g_hint_from.load();
    if (age > 5.0) return;
    const float alpha = float(std::clamp(5.0 - age, 0.0, 1.0));
    if (app::ConsoleLook()) {  // UWP PORT: the controller's Menu button (a round button with three lines) and "Skip"
        const float fs = std::max(18.0f, h / 23.0f), r = fs * 0.58f, gap = fs * 0.42f, in = fs * 0.42f, edge = h * 0.05f;
        const ImVec2 word = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, "Skip");
        const float bh = r * 2 + in, bw = in * 0.5f + r * 2 + gap + word.x + in * 1.6f;
        const ImVec2 a(w - edge - bw, h - edge - bh), b(w - edge, h - edge), c(a.x + in * 0.5f + r, a.y + bh * 0.5f);
        auto col = [&](int r8, int g8, int b8, int a8) { return IM_COL32(r8, g8, b8, int(float(a8) * alpha)); };
        dl->AddRectFilled(a, b, col(16, 16, 16, 190), bh * 0.5f);
        dl->AddCircleFilled(c, r, col(58, 58, 58, 255), 40);
        dl->AddCircle(c, r, col(215, 215, 215, 255), 40, std::max(1.0f, fs * 0.055f));
        for (int i = -1; i <= 1; i++) {
            const float y = c.y + float(i) * r * 0.36f, half = r * 0.46f, t = std::max(1.0f, r * 0.075f);
            dl->AddRectFilled(ImVec2(c.x - half, y - t), ImVec2(c.x + half, y + t), col(255, 255, 255, 255));
        }
        dl->AddText(font, fs, ImVec2(c.x + r + gap, c.y - word.y * 0.5f), col(255, 255, 255, 255), "Skip");
        return;
    }
    // the button's name on the pad in use, and the keyboard's key
    const int family = pon_button_prompts == 1 ? 1 : pon_button_prompts == 2 ? 3 : pon_button_prompts == 3 ? 4 : input::Family(0);
    const char* button = family == 2 || family == 3 ? "OPTIONS" : family == 4 ? "+" : family == 1 ? "MENU" : nullptr;
    const char* key = PonStartKeyName();
    std::string t = button ? std::string(button) : std::string();
    if (key && *key) t += (t.empty() ? "" : " / ") + std::string(key);
    if (t.empty()) t = "START";
    t += ": Skip";
    const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, t.c_str());
    const float m = h * 0.04f, pad = size * 0.4f;
    const ImVec2 at(w - ts.x - m, h - ts.y - m);
    dl->AddRectFilled(ImVec2(at.x - pad, at.y - pad * 0.5f), ImVec2(at.x + ts.x + pad, at.y + ts.y + pad * 0.5f), IM_COL32(0, 0, 0, int(150 * alpha)), pad);
    dl->AddText(font, size, at, IM_COL32(235, 235, 235, int(255 * alpha)), t.c_str());
}
}  // namespace pon_skip
