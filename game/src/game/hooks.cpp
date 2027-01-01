// Hooks for default.xbe. A strong definition replaces the recompiled function at that address, for example:
//
// #include "xdk/hle.h"
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }

#include "xdk/hle.h"
#include <cstring>
#include "core/log.h"

namespace d3d {
void PonSetDepthClip(uint32_t near_bits, uint32_t far_bits);  // LOCAL (PON), xdk/d3d8.cpp
}

// D3DDevice_SetDepthClipPlanes (near, far, flags): the original writes NV2A clip registers through the pushbuffer, which
// the host does not have. The host takes the depth range from the viewport, so nothing is needed here.
HLE_STDCALL(D3DDevice_SetDepthClipPlanes, 3) {
    // LOCAL (PON) diagnosis: what the title asks for (near, far as floats, flags)
    float n, f;
    const uint32_t an = a[0], af = a[1];
    std::memcpy(&n, &an, 4);
    std::memcpy(&f, &af, 4);
    LOG_FIRST(8, "d3d: SetDepthClipPlanes near %g far %g flags %X", n, f, a[2]);
    d3d::PonSetDepthClip(an, af);
    return 0;
}

// ---- frame rate (LOCAL PON) ------------------------------------------------------------------------------------------
// The title's frame ends once two vertical blanks have passed (0x161208 waits for a count of 2, 4 when it sees 3) and its
// time step is vblanks/60 s, one tick of 2.0 units per frame (0x40D80, unit [0x2EECA4], target [0x2EECB4] = 30).
// With the host blank at twice the game rate (d3d8.cpp VerticalBlank, app::GameFps) a frame is two blanks at any rate.
// Two things then follow: the measured time step must be real seconds (scale by 60 / blank rate), and the game's logic
// must still run 30 times a second: a tick is given on every (F/30)th frame, the others only redraw.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "app/app.h"
#include "common/features.h"
#include <chrono>
#include "core/log.h"

namespace {
float RF(uint32_t a) { uint32_t v = kernel::R32(a); float f; std::memcpy(&f, &v, 4); return f; }
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(a, v); }
uint32_t g_blanks_last = 2;  // blanks the last frame took
double g_credit = 0;  // LOCAL (PON) fr60: tick credit of sub_00040D80 (was a static there), shared with the prediction

// PON_CSLOG=1: the level / game / camera words every 250 ms (cutscene research; the frame rate hold itself uses the letterbox
// bars, xdk/d3d8.cpp PonBarCheck, because these pointers are 0 in the intro scenes outside a level).
void UpdateCutsceneHold() {
    static const bool log = std::getenv("PON_CSLOG") != nullptr;
    if (!log) return;
    static uint64_t last = 0;
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - last < 250) return;
    last = now;
    const uint32_t level = kernel::R32(0x376FD0), game = kernel::R32(0x376EF0), camera = kernel::R32(0x376D30);
    LOGI("cslog level %08X game %08X camera %08X words %X %X %X fps %.0f", level, game, camera, level ? kernel::R32(level + 0xF8) : 0xFFFFFFFFu,
         game ? kernel::R32(game + 0x170) : 0xFFFFFFFFu, camera ? kernel::R32(camera + 0x2D4) : 0xFFFFFFFFu, app::GameFps());
}
}  // namespace

// LOCAL (PON): damage to an actor (thiscall, float amount): health -= |amount|, clamped. PON_HEALTHLOG=1 logs every hit
// on Neo with the caller, so a fight's damage can be traced to the code that dealt it.
namespace p2cam { void BeforeDamage(X86Context& ctx); }  // LOCAL (PON): p2cam.cpp: co-op, a killing hit -> respawn beside the partner
void PonHapticsDamage(uint32_t self, float amount, float before, float after, uint32_t ret, uint32_t up);  // LOCAL (PON) agent/haptics: haptics.cpp
float PonUnlimitedDamage(X86Context& ctx);  // UWP PORT: unlimited.cpp
void PonUnlimitedTick(X86Context& ctx);
X86_EXTERN_FUNC(__imp__sub_000B3F36);
X86_FUNC(sub_000B3F36) {
    p2cam::BeforeDamage(ctx);
    const float keep_full = PonUnlimitedDamage(ctx);  // UWP PORT
    static const bool on = std::getenv("PON_HEALTHLOG") != nullptr;
    const uint32_t self = ctx.ecx, ret = kernel::R32(ctx.esp), ebp = ctx.ebp;
    const float amount = RF(ctx.esp + 4), before = self ? RF(self + 0x3C0) : 0.f;
    __imp__sub_000B3F36(ctx, base);
    if (keep_full > 0.0f) WF(self + 0x3C4, keep_full);  // UWP PORT: a big loss also shortens the full bar for good (0xB40AC)
    PonHapticsDamage(self, amount, before, self ? RF(self + 0x3C0) : 0.f, ret, ebp ? kernel::R32(ebp + 4) : 0);  // LOCAL (PON) agent/haptics
    const uint32_t gs = kernel::R32(0x2EEC54);
    if (on && self && gs && self == kernel::R32(gs + 0x144))
        LOGI("healthlog: hit %.2f health %.2f -> %.2f caller %08X up %08X ticks %llu", amount, before, RF(self + 0x3C0), ret,
             ebp ? kernel::R32(ebp + 4) : 0, (unsigned long long)app::g_game_ticks.load());
}

// LOCAL (PON): physics world step (thiscall, float dt), called once per frame from 0x44C1F with dt = [0x2EECC4] * k.
// It stores dt at [this+8] and 1/dt at [this+0xC] and steps the world. Above 30 fps the frames without a logic tick zero
// [0x2EECC4] (sub_00040D80 below), so it ran with dt 0 and 1/dt = inf: the next body that came to life (an enemy's
// ragdoll right after a kill) got an infinite or NaN velocity and left the broad-phase world. The out-of-world callback
// (0xFB00F) then kills the characters it touches with 100000 damage, Neo among them: a sudden death after a kill or
// two, then the tutorial's fail path (B2_Rat_Maze, easy only). A step of 0 advances nothing, so skip it: physics steps
// on tick frames only, 1/30 s at 30 a second, as on the console. Also covers the settings menu (time scales zeroed).
void PonFr60Phys(float dt);  // LOCAL (PON): fr60_probe.cpp (PON_FR60LOG=1)
void PonFr60FrameEnd();
namespace fr60 { extern bool g_tick_frame; }
X86_EXTERN_FUNC(__imp__sub_0010592B);
X86_FUNC(sub_0010592B) {
    if (RF(ctx.esp + 4) > 0.0f) PonFr60Phys(RF(ctx.esp + 4));  // LOCAL (PON): fr60 probe
    if (!(RF(ctx.esp + 4) > 0.0f)) {
        static bool logged = false;
        if (!logged) { logged = true; LOGI("physics: step with dt 0 skipped (frame without a logic tick)"); }
        ctx.esp += 8;  // ret 4
        return;
    }
    static const bool log = std::getenv("PON_HEALTHLOG") != nullptr;
    static uint32_t n = 0;
    if (log && n++ % 300 == 0) LOGI("physics: step dt %.6f", RF(ctx.esp + 4));
    __imp__sub_0010592B(ctx, base);
}

void PonLevelSelectTick(X86Context& ctx);  // levelselect.cpp
void PonMusicTick();  // LOCAL (PON) agent/music: music.cpp
void PonRimPlayTick(X86Context& ctx);  // LOCAL (PON) agent/flicker: rimplay.cpp, test only
void PonHapticsFrame();  // LOCAL (PON) agent/haptics: haptics.cpp
float PonLevelSelectFastForward();  // levelselect.cpp: >1 while an in-engine cutscene is on after a warp
bool PonFxPairsFreeze();  // LOCAL (PON): src/common/fx_pairs.cpp, PON_FX_PAIRS captures hold the logic
namespace pon_skip { void FrameEnd(); }  // LOCAL (PON) agent/skip: skip.cpp
namespace pon_netload { void SetContext(X86Context* ctx); }  // LOCAL (PON): netload.cpp
namespace pon_net { bool Active(); void FrameStart(bool can_hold); bool HoldLogic(); bool RedrawFrame(float& alpha); }  // LOCAL (PON): netplay.cpp (agent/netdc: can_hold)
namespace pon_netdiff { void Tick(X86Context& ctx, bool before, uint32_t arg_byte, uint32_t out); }  // LOCAL (PON): agent/netdiff
void PonSplitFrameEnd();  // LOCAL (PON): split.cpp
bool PonSplitPass2();     // LOCAL (PON) agent/split60: split.cpp, player 2's pass is being drawn
bool PonSplitExtraFrame(); // LOCAL (PON) agent/split60: split.cpp, the extra (player 2, no logic) frame of a present

// LOCAL (PON) fr60: what sub_00040D80 will decide in the next frame, from the same credit, blanks and rate (it adds
// 15 * blanks / fps and ticks at 0.999). A game catch-up frame always ticks, the menu path never: neither is known here,
// so a catch-up tick may come unannounced (the press waits one tick) and the menu shows nothing to anyone.
static void PonPredictNextTick() {
    const double fps = app::GameFps();
    app::SetNextTick(fps <= 30.0 || g_credit + 15.0 * std::min<uint32_t>(g_blanks_last, 8) / fps >= 0.999);
}

// ---- late frame start (LOCAL PON agent/smooth) ----------------------------------------------------------------------
// The frame end 0x161208 waits for the frame's second blank (loop at 0x161265, pon_frame_wait below) and only THEN swaps
// (0x221020); the next frame starts, and reads the pad, right after the swap. A frame whose work takes 5 ms of its 16.7
// therefore sits ~11 ms with its picture finished, and that picture was made from a pad read a whole frame before it is
// handed over. Late start moves the idle time in front of the next frame instead: after the swap the game thread sleeps
// until (this blank pair + one frame) - (the longest work of the last 32 frames) - margin, then reads the pad and makes the
// frame. The swaps stay on the same blanks (pacing unchanged), the pad is read (frame - work - margin) ms later, and the
// picture carries that much fresher input. A frame that still misses its blank pair after a sleep (3 or more blanks)
// turns the sleep off for 120 frames and widens the margin by 1 ms (up to 6); 600 frames on time narrow it by 0.5 ms.
// Setting late_frame_start (default on), PON_LATE_START=0/1 overrides; PON_LATE_START_MARGIN_MS (default 2). Off with
// frame generation (its pacer and Reflex own the frame start then).
namespace app {
bool LateStartSetting() {
    static const int env = [] {
        const char* v = std::getenv("PON_LATE_START");
        return v && *v ? int(*v != '0') : -1;
    }();
    return env >= 0 ? env == 1 : Get().late_frame_start;
}
}  // namespace app
namespace {
using LsClock = std::chrono::steady_clock;
double LsMs(LsClock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
struct LateStart {
    LsClock::time_point start{}, release{};
    bool started = false;    // start is the beginning of the current frame's work
    bool work_seen = false;  // this frame reached its blank wait
    float work[32] = {};     // ms from the frame's start to its blank wait, last 32 frames
    uint32_t n = 0;
    double base = 2.0, margin = 2.0;
    int hold = 0, clean = 0;
    bool slept = false;  // the current frame started after a sleep
    double sum_sleep = 0, sum_slack = 0, max_work = 0;
    uint32_t frames = 0, sleeps = 0, misses = 0;
};
LateStart g_ls;
}  // namespace

// at the end of the frame end hook: the swap is done, the next frame (and its pad read) starts when this returns
static void PonLateStart() {
    LateStart& L = g_ls;
    const bool seen = L.work_seen;
    L.work_seen = false;
    const auto now = LsClock::now();
    bool slept = false;
    const bool fg = app::Get().frame_generation && app::Get().renderer == app::Renderer::D3D12;
    if (app::LateStartSetting() && seen && !fg) {
        static const double base = [] {
            const char* v = std::getenv("PON_LATE_START_MARGIN_MS");
            return v && *v ? std::clamp(std::atof(v), 0.25, 10.0) : 2.0;
        }();
        if (L.base != base) L.base = L.margin = base;
        // the frame that just ended began after a sleep and still missed its blank pair: back off
        if (L.slept && g_blanks_last > 2) {
            L.misses++;
            L.hold = 120;
            L.margin = std::min(L.margin + 1.0, std::max(6.0, L.base));
            L.clean = 0;
        } else if (++L.clean >= 600) {
            L.clean = 0;
            L.margin = std::max(L.base, L.margin - 0.5);
        }
        const double period = 1000.0 / app::GameFps();  // a game frame is two of the title's blanks
        float w = 0;
        for (uint32_t i = 0; i < std::min<uint32_t>(L.n, 32); i++) w = std::max(w, L.work[i]);
        const double lead = w + L.margin;
        const auto at = L.release + std::chrono::microseconds(int64_t((period - lead) * 1000.0));
        if (L.hold > 0) {
            L.hold--;
        } else if (L.n >= 32 && period - lead > 0.5 && at - now > std::chrono::microseconds(300)) {
            app::PreciseWaitUntil(at);  // src/common/display_clock.cpp: high-resolution waitable timer, then a short spin
            slept = true;
            L.sleeps++;
            L.sum_sleep += LsMs(LsClock::now() - now);
        }
        L.max_work = std::max<double>(L.max_work, w);
        if (++L.frames >= 3600) {
            LOGI("latestart: %u frames at %.0f fps: slept in %u (mean %.2f ms), mean slack at the blank wait %.2f ms, longest work %.2f ms, margin %.1f ms, %u misses",
                 L.frames, app::GameFps(), L.sleeps, L.sleeps ? L.sum_sleep / L.sleeps : 0.0, L.sum_slack / L.frames, L.max_work, L.margin,
                 L.misses);
            L.frames = L.sleeps = L.misses = 0;
            L.sum_sleep = L.sum_slack = L.max_work = 0;
        }
    } else {
        L.n = 0;  // relearn the work when it comes back on
        L.hold = 0;
    }
    L.slept = slept;
    L.started = true;
    L.start = LsClock::now();
}

// LOCAL (PON) agent/cutcomposite: set by pon_frame_wait: this frame took 3 blanks and the guest was told 4 (its loop never ends on 3)
static bool g_three_blanks = false;
// frame end of the title's renderer: measures the elapsed blanks, writes the time step [0x2E14A4]
X86_EXTERN_FUNC(__imp__sub_00161208);
X86_FUNC(sub_00161208) {
    // LOCAL (PON) agent/split60: player 2's pass of a split-screen frame (split.cpp sub_000A8647) ends here with the game's
    // skip-swap byte set: no wait, no swap, so none of the frame-end bookkeeping below (blanks, pacing, late start, warp)
    if (PonSplitPass2()) {
        __imp__sub_00161208(ctx, base);
        return;
    }
    const uint32_t before = kernel::R32(0x32C534);  // blank count at the last frame end
    g_three_blanks = false;
    app::ProfFrame(true, 0);
    __imp__sub_00161208(ctx, base);
    PonSplitFrameEnd();  // LOCAL (PON): split screen: player 1's view back for the logic (split.cpp)
    const uint32_t blanks = kernel::R32(0x32C534) - before;
    app::ProfFrame(false, blanks);
    if (blanks) g_blanks_last = blanks;
    app::g_title_blanks.store(blanks, std::memory_order_relaxed);  // LOCAL (PON) agent/pace60: pacing log
    PonPredictNextTick();  // LOCAL (PON) fr60: the pad latch learns the next frame's tick decision now (BUG-23/24)
    UpdateCutsceneHold();
    PonFr60FrameEnd();  // LOCAL (PON): fr60 probe (PON_FR60LOG=1)
    PonLevelSelectTick(ctx);  // LOCAL (PON): developer warp / god mode (levelselect.cpp)
    PonUnlimitedTick(ctx);  // UWP PORT
    PonMusicTick();  // LOCAL (PON) agent/music: the player's own fight music
    PonRimPlayTick(ctx);  // LOCAL (PON) agent/flicker: test only: starts a chosen scripted sequence (rimplay.cpp)
    PonHapticsFrame();  // LOCAL (PON) agent/haptics: haptics.cpp (weapon in hand, Focus)
    {   // LOCAL (PON): PON_HEALTHLOG=1: Neo's health ([[0x2EEC54]+0x144]+0x3C0) on every change and once a second
        static const bool on = std::getenv("PON_HEALTHLOG") != nullptr;
        if (on) {
            static float last = -1; static auto t0 = std::chrono::steady_clock::now(), tl = t0;
            const uint32_t pl = kernel::R32(0x2EEC54) ? kernel::R32(kernel::R32(0x2EEC54) + 0x144) : 0;
            if (pl) {
                const float h = RF(pl + 0x3C0);
                const auto now = std::chrono::steady_clock::now();
                if (h != last || now - tl > std::chrono::seconds(1)) {
                    LOGI("healthlog: t %.2f health %.2f ticks %llu frame %u", std::chrono::duration<double>(now - t0).count(), h,
                         (unsigned long long)app::g_game_ticks.load(), kernel::R32(0x2EEC8C));
                    last = h; tl = now;
                }
            }
        }
    }
    pon_skip::FrameEnd();  // LOCAL (PON) agent/skip: whether a cutscene can be / is being skipped (skip.cpp)
    if (app::g_skip_turbo.load()) app::SetNextTick(true);  // LOCAL (PON) agent/skip: every frame of a skipped scene ticks
    if (pon_net::Active() || app::g_skip_turbo.load()) {  // LOCAL (PON): netplay: the time step is the console's 1/30 s whatever the host's blanks did; agent/skip: the same while skipping
        WF(0x2E14A4, 1.0f / 30.0f);
        return;
    }
    if (kernel::R32(0x32C534) != before) {
        const double fps = app::GameFps();
        if (g_three_blanks) WF(0x2E14A4, RF(0x2E14A4) * 0.75f);  // LOCAL (PON) agent/cutcomposite: pon_frame_wait
        if (fps != 30.0) WF(0x2E14A4, float(RF(0x2E14A4) * 30.0 / fps));  // blanks / 60 -> blanks / (2 fps)
    }
    PonLateStart();  // LOCAL (PON) agent/smooth: the next frame starts as late as it can still be on time
}

// LOCAL (PON) agent/opt: the frame limiter in 0x161208 spins at 0x161265 until the blank counter [0x328328] minus the last
// frame end (eax) differs from its value at entry (edx), is at least 2 (signed) and is not 3. That spin was ~25% of the
// title thread's samples in capped frames and kept a core (and its SMT sibling) busy. [[hook]] at 0x161265 (config/
// game.toml) runs at the loop head: it sleeps on the blank signal until the same condition holds, so the guest loop then
// exits on its first read. The blank callback (0x1613BD) increments the counter before the host signals. 100 ms without
// it: back to the guest loop, which calls this again. PON_OPT_OFF=1 or PON_SPIN_WAIT=1: the original spin.
namespace d3d { bool PonWaitBlank(bool (*done)(void*), void* arg, uint32_t timeout_ms); }
void pon_frame_wait(X86Context& ctx, uint8_t*) {
    {   // LOCAL (PON) agent/smooth: late frame start (PonLateStart): the first pass of a frame ends its work
        LateStart& L = g_ls;
        if (!L.work_seen) {
            L.work_seen = true;
            const auto now = LsClock::now();
            if (L.started) L.work[L.n++ % 32] = float(LsMs(now - L.start));
            // slack: how long before the blank pair the work was done (from the last release, one frame on)
            if (L.release != LsClock::time_point{}) L.sum_slack += std::max(0.0, 1000.0 / app::GameFps() - LsMs(now - L.release));
        }
    }
    static const bool off = std::getenv("PON_OPT_OFF") != nullptr || std::getenv("PON_SPIN_WAIT") != nullptr;
    if (off) { g_ls.release = LsClock::now(); return; }  // LOCAL (PON) agent/smooth: the guest spins: the last pass is the release
    // LOCAL (PON) agent/cutcomposite: films: each picture is held to an even time on the render thread (d3d12.cpp FilmPace), so a
    // frame often ends just after its second blank. The loop then wants another blank and no third one: four blanks, 48 frames
    // a second instead of 60 from the first late picture to the film's end. While a film plays, a frame that has had its two
    // blanks goes on at once. The picture's own time comes from FilmPace either way. PON_FILM_FRAME=0: as before
    static const bool film_on = [] { const char* v = std::getenv("PON_FILM_FRAME"); return !v || *v != '0'; }();
    if (film_on && app::FilmFreshMs() < 250) {
        const uint32_t e = kernel::R32(0x328328) - ctx.eax;
        if (e >= 2 && e < 8) {
            if (e == 3) ctx.eax--, g_three_blanks = true;  // the guest reads 4; last + blanks stays the real count
            ctx.edx = 0xFFFFFFFFu;  // not the value at entry any more
            g_ls.release = LsClock::now();
            return;
        }
    }
    struct W { uint32_t last, entry; } w{ctx.eax, ctx.edx};
    d3d::PonWaitBlank([](void* p) {
        const W& w = *static_cast<const W*>(p);
        const uint32_t e = kernel::R32(0x328328) - w.last;
        return e != w.entry && int32_t(e) >= 2 && e != 3;
    }, &w, 100);
    g_ls.release = LsClock::now();  // LOCAL (PON) agent/smooth: the blank pair came (or 100 ms passed: the guest loops back)
}

// LOCAL (PON) fr60, BUG-26: [0x2EED2C] = game seconds of a frame, written once per frame by 0x44F29 = 0x3FBB4():
// (1 / measured fps [0x2EECCC]) * (game speed [gc+0x2B0] / unit), 0 while [0x2EED30] & 1. The tick logic reads it as the
// length of ITS step: focus energy drain 0xB10A8 and refill 0xB2114 (and its delay 0xB20D4), countdowns at 0x5E424,
// 0xBFF85 / 0xC0021, 0x221B6 / 0x22957, effects at 0x1715AC / 0x174CB6 / 0x17512A. Above 30 fps the measured fps is the
// real one (sub_00161208), so each 30 Hz tick got 1/60 s (60 fps) or 1/144 s: focus drained at half speed and refilled
// while held. It belongs to the tick like [0x2EECC4] / [0x2EECC8]: speed / 30 on a frame that ticks (exactly the
// console value at 30 fps), 0 on a frame without a tick. PON_FR60_OLDDT=1 keeps the old value (A/B tests).
static void PonTickSeconds(bool ticks) {
    static const bool old = std::getenv("PON_FR60_OLDDT") != nullptr;
    if (old) return;
    float v = 0.0f;
    if (ticks && !(kernel::R32(0x2EED30) & 1)) {
        const uint32_t gc = kernel::R32(0x2EEC5C);
        const float unit = RF(0x2EECA4);
        v = (gc && unit > 0.0f ? RF(gc + 0x2B0) / unit : 1.0f) / 30.0f;
    }
    WF(0x2EED2C, v);
}

// LOCAL (PON) agent/flicker: "do not draw this frame" ([gc+0x4C0], counted down by the frame draw 0x15B7F1). At the console's 30
// every frame runs logic and the logic sets it again, so the screen stays black at a scene's end. Above 30 a frame without a tick
// found 0 and drew the HUD on that black: HUD on every other picture. So a frame without a tick is skipped like its tick's frame,
// and the count goes down once a tick. PON_BLACK_HOLD=0: as before
namespace {
bool g_draw_skipped = false;  // the last tick's frame was not drawn
int g_redraws_skipped = 0;
}
static void PonSkipRedraw() {
    static const bool on = [] { const char* v = std::getenv("PON_BLACK_HOLD"); return !(v && *v == '0'); }();
    const uint32_t gc = kernel::R32(0x2EEC5C);
    if (on && gc && g_draw_skipped && ++g_redraws_skipped < 8) kernel::W32(gc + 0x4C0, kernel::R32(gc + 0x4C0) + 1);  // 8: 240 fps
}
X86_EXTERN_FUNC(__imp__sub_0015B7F1);
X86_FUNC(sub_0015B7F1) {
    const uint32_t gc = kernel::R32(0x2EEC5C);
    if (fr60::g_tick_frame) g_draw_skipped = gc && kernel::R32(gc + 0x4C0) != 0, g_redraws_skipped = 0;
    __imp__sub_0015B7F1(ctx, base);
}

// tick count of a frame (cdecl: float, int* second count); returns the ticks
X86_EXTERN_FUNC(__imp__sub_00040D80);
static void TickCount(X86Context& ctx, uint8_t* base);
void PonSplitFrameStart(bool tick);  // LOCAL (PON): split.cpp: the frame's view is chosen once its tick is known
void PonObjsFrameStart();  // LOCAL (PON) agent/objsmooth: objsmooth.cpp
X86_FUNC(sub_00040D80) {
    PonObjsFrameStart();  // LOCAL (PON) agent/objsmooth: the tick's values are back before the logic
    TickCount(ctx, base);
    PonSplitFrameStart(ctx.eax != 0);
}
static void TickCount(X86Context& ctx, uint8_t* base) {
    const uint32_t out = kernel::R32(ctx.esp + 8);
    // LOCAL (PON): whether this frame runs logic (ticks or second count), for the once-per-frame code (fr60)
    struct TickNote { X86Context& c; uint32_t o; ~TickNote() { fr60::g_tick_frame = c.eax != 0 || (o && kernel::R32(o) != 0); } } tick_note{ctx, out};
    pon_netload::SetContext(&ctx);  // LOCAL (PON)
    pon_net::FrameStart(out != 0);  // LOCAL (PON): netplay: state hash of the last frame, this frame's inputs (may wait for the other PC; agent/netdc: or hold this frame)
    const uint32_t netdiff_arg = kernel::R32(ctx.esp + 4);  // LOCAL (PON): agent/netdiff (netdiff.cpp, PON_NET_DIFF)
    pon_netdiff::Tick(ctx, true, netdiff_arg, out);  // LOCAL (PON)
    __imp__sub_00040D80(ctx, base);
    pon_netdiff::Tick(ctx, false, netdiff_arg, out);  // LOCAL (PON)
    if (pon_net::Active()) {  // LOCAL (PON): netplay: one tick a frame; a hold comes from the frame's inputs (same on both PCs)
        const bool hold = pon_net::HoldLogic() && out;
        if (hold) {
            ctx.eax = 0;
            kernel::W32(out, 0);
            WF(0x2EECC4, 0.0f);
            WF(0x2EECC8, 0.0f);
            kernel::W32(0x2EEC8C, kernel::R32(0x2EEC8C) - 1);
        }
        app::NoteFrameTick(!hold && ctx.eax != 0, true);
        float redraw_alpha = 1.0f;  // LOCAL (PON) agent/objsmooth: PON_DET_REDRAW tests only; 1 in netplay
        pon_net::RedrawFrame(redraw_alpha);
        app::SmoothNoteFrame(!hold && ctx.eax != 0, redraw_alpha);  // LOCAL (PON) agent/mp: 30 fps in netplay, no blend
        return;
    }
    if (ctx.eax) {  // LOCAL (PON) agent/smooth: log the tick's time scale when it changes (Focus slow-mo proof in tests)
        static float last_scale = -1.0f;
        static int lines = 0;
        const float v = RF(0x2EECC4);
        if (lines < 200 && std::fabs(v - last_scale) > 0.15f * std::max(std::fabs(last_scale), 1e-4f)) {
            LOGI("timescale: tick scale %.4f (was %.4f) at %.3f fps", v, last_scale, app::GameFps());
            lines++;
        }
        last_scale = v;
    }
    if (const float ff = PonLevelSelectFastForward(); ff > 1.0f && ctx.eax) {  // LOCAL (PON): warp: cutscenes run faster
        WF(0x2EECC4, RF(0x2EECC4) * ff);
        WF(0x2EECC8, RF(0x2EECC8) * ff);
    }
    // the settings menu is up: no logic tick, nothing advances
    // LOCAL (PON) agent/split60: or the extra frame of a two-view split-screen present (split.cpp route B): her view, no logic
    if ((features::MenuOpen() || app::PreviewFreeze() || PonFxPairsFreeze() || app::LauncherOverGame() || PonSplitExtraFrame()) && out) {  // LOCAL (PON): or launcher previews / fx pairs; agent/int: or the launcher over the game (F1) is open
        ctx.eax = 0;
        kernel::W32(out, 0);
        WF(0x2EECC4, 0.0f);
        WF(0x2EECC8, 0.0f);
        PonTickSeconds(false);  // LOCAL (PON) fr60
        app::NoteFrameTick(false, false);  // LOCAL (PON) fr60: no logic, so no press is shown to it now
        kernel::W32(0x2EEC8C, kernel::R32(0x2EEC8C) - 1);
        return;
    }
    double& credit = g_credit;  // LOCAL (PON) fr60
    const double fps = app::GameFps();
    const bool ran = ctx.eax != 0;
    // a step above the unit means the game is running behind (it asks for more ticks to catch up): leave that alone
    const bool skipping = app::g_skip_turbo.load() != 0;  // LOCAL (PON) agent/skip: one 1/30 s tick a frame, as fast as the PC can
    if (skipping) PonTickSeconds(ran);
    if (skipping || fps <= 30.0 || !out || RF(0x2EECB0) > RF(0x2EECA4) * 1.01f) {
        credit = 0;
        // LOCAL (PON) fr60, BUG-23/24: the next frame ticks only if a frame's credit (at least 30/fps) reaches 1 from 0, so
        // above 30 fps after a catch-up frame it does NOT. "true" here made the pad latch (pad_latch.cpp) show a new
        // button state on that frame without a tick, and the press was gone before the logic saw it: on a loaded PC at a
        // 144 cap 126 of 8098 frames were such misses, and 1 of 3 A and 1 of 14 X presses were lost (test fr60_fixb144).
        app::NoteFrameTick(ran, skipping || fps <= 30.0 || !out);  // LOCAL (PON) fr60: above 30 the frame end decides (PonPredictNextTick)
        // LOCAL (PON) agent/objsmooth: a catch-up tick above 30 fps starts its tick like any other (the credit is 0 now, the next frame's place is
        // one step on). 1.0 here showed the finished tick at once and the next frame stepped back to 0.2: one picture back and forth after a hitch
        const double fr = fps / 30.0;
        const bool on_step = std::fabs(fr - std::round(fr)) < 1e-3;
        // PON_SMOOTH_CATCHUP=1: the same for smooth_60 alone, 0: not (the old way); not set: only with the engine's interpolation
        static const int catchup = [] { const char* v = std::getenv("PON_SMOOTH_CATCHUP"); return v && *v ? std::atoi(v) : -1; }();
        app::SmoothNoteFrame(ran, !(catchup >= 0 ? catchup > 0 : app::EngineSmoothMode() != 0) || fps <= 30.0 || !out ? 1.0f : float(on_step ? 30.0 / fps : 0.0));  // LOCAL (PON) agent/pace60
        return;
    }
    // by the blanks the frame really took (2 at full rate), so ticks stay 30 a second when frames are late
    credit += 15.0 * std::min<uint32_t>(g_blanks_last, 8) / fps;
    // LOCAL (PON) agent/pace60: smooth_60's blend factor, the frame's place between the last two ticks. When fps/30 is whole
    // (60, 120, 240) the tick frame is 1/k of the way and the frame before the next tick shows the tick itself; otherwise
    // (144, 165) the place is the credit itself, which steps evenly across ticks (one frame more behind).
    const double step = 30.0 / fps;  // LOCAL (PON) agent/smooth: credit a frame adds at full rate
    const double k = fps / 30.0;
    const bool whole = std::fabs(k - std::round(k)) < 1e-3;
    if (credit >= 0.999) {
        credit = std::max(credit - 1.0, 0.0);
        app::NoteFrameTick(ran, false);  // LOCAL (PON) fr60: the frame end decides (PonPredictNextTick)
        PonTickSeconds(true);  // LOCAL (PON) fr60
        app::SmoothNoteFrame(ran, ran ? float(whole ? credit + step : credit) : 1.0f);  // LOCAL (PON) agent/pace60
        return;
    }
    app::NoteFrameTick(false, false);  // LOCAL (PON) fr60: the frame end decides (PonPredictNextTick)
    app::SmoothNoteFrame(false, float(whole ? credit + step : credit));  // LOCAL (PON) agent/pace60
    ctx.eax = 0;
    kernel::W32(out, 0);
    // the per-frame time scales (animation clocks, camera: 0x2EECC4 / 0x2EECC8) belong to the tick too: on a frame
    // without one they advance nothing, so they see 1/30 s steps at 30 a second, as on the console
    WF(0x2EECC4, 0.0f);
    WF(0x2EECC8, 0.0f);
    PonTickSeconds(false);  // LOCAL (PON) fr60
    PonSkipRedraw();  // LOCAL (PON) agent/flicker
    // the frame counter [0x2EEC8C] (44A8D, bumped at the top of every frame, read for 3/4/60 frame cadences at 0x3A5CB,
    // 0xC597A, 0xAED4F ...) counts ticks too
    kernel::W32(0x2EEC8C, kernel::R32(0x2EEC8C) - 1);
}

// ---- disk manager request race (LOCAL PON) ---------------------------------------------------------------------------
// Crash 2026-12-22 (B1_Lobby_Dream, 602 s): strcmp (0x1FA580) read a null filename in CDiskManFront::captureFile (0xF469A),
// called from requestStateReady (0xF49ED) on the disk update loop (0xF4ECB). CDiskManFront::requestRead (0xF5044) builds
// the request on its stack with state 1 (ready) and filename 0, inserts a copy into the shared list (addRequest 0xF4913,
// which holds the list lock only for the insert) and only then sets the filename on the list slot (setFilename 0xF588F,
// which frees the old name, allocates the new one, publishes the pointer and copies the text). The update loop does not
// take that lock, so another thread updating the disk manager in between sees a ready request with no name (or a name
// that is still being copied). The window is a few hundred instructions; on the single-core console a thread switch had
// to land exactly there, on the PC both threads run at once. An original-game race, not one of our changes.
// Guard: a ready request that captures its file by name (handle byte +0xF = 0xFF, the only path that reads the name)
// with no name yet, or while any setFilename is running, is left as it is for this update (the
// handler returns success without changing the state, so the loop moves on and takes it next time). Cancelled requests
// (flag bit 0 at +4) still go through, as in the original.
#include <atomic>
#include <mutex>
#include <thread>
namespace {
std::atomic<int> g_dm_setname_busy{0};
}
X86_EXTERN_FUNC(__imp__sub_000F588F);
// PON_DM_RACE_TEST=1 (tests only): wait 3 ms before and inside every setFilename, so the update loop meets the window
// often; PON_DM_NOGUARD=1 turns the guard off, to see the original crash come back.
static bool DmRaceTest() { static const bool on = std::getenv("PON_DM_RACE_TEST") != nullptr; return on; }
X86_FUNC(sub_000F588F) {  // CDiskManRequestFront::setFilename (thiscall, const char*)
    if (DmRaceTest()) std::this_thread::sleep_for(std::chrono::milliseconds(3));
    g_dm_setname_busy.fetch_add(1, std::memory_order_seq_cst);
    if (DmRaceTest()) std::this_thread::sleep_for(std::chrono::milliseconds(3));
    __imp__sub_000F588F(ctx, base);
    g_dm_setname_busy.fetch_sub(1, std::memory_order_seq_cst);
}
X86_EXTERN_FUNC(__imp__sub_000F49ED);
X86_FUNC(sub_000F49ED) {  // CDiskManFront::requestStateReady (thiscall, request*), ret 4
    static const bool guard = std::getenv("PON_DM_NOGUARD") == nullptr;
    const uint32_t req = kernel::R32(ctx.esp + 4);
    // only requests that capture their file by name (file handle byte +0xF = 0xFF); the others read through a handle
    // and have no name (the first version deferred those for ever: a StartScreen request, 8000+ times)
    if (guard && req && !(kernel::R32(req + 4) & 1) && (kernel::R32(req + 0xC) >> 24) == 0xFF) {
        const uint32_t name = kernel::R32(req + 0x2C);
        std::atomic_thread_fence(std::memory_order_seq_cst);  // the name first, then the busy count (store order: count, name)
        if (!name || g_dm_setname_busy.load(std::memory_order_seq_cst) != 0) {
            // bounded: the same request is put off for 2 s at most, then the original runs (as without the guard), so
            // a request that never gets a name can never hold a load up
            static std::mutex m;
            static uint32_t held_req = 0;
            static std::chrono::steady_clock::time_point held_since;
            bool give_up = false;
            {
                std::lock_guard lock(m);
                const auto now = std::chrono::steady_clock::now();
                if (held_req != req) { held_req = req; held_since = now; }
                else if (now - held_since > std::chrono::seconds(2)) give_up = true;
            }
            if (give_up) {
                static std::atomic<uint32_t> w{0};
                if (w.fetch_add(1) < 8)
                    LOGW("diskman: request %08X still %s after 2 s (flags %08X key %08X), handing it to the original", req,
                         name ? "being named" : "without a filename", kernel::R32(req + 4), kernel::R32(req + 8));
                __imp__sub_000F49ED(ctx, base);
                return;
            }
            static std::atomic<uint32_t> n{0};
            const uint32_t k = n.fetch_add(1);
            if (k < 8 || (k & (k - 1)) == 0) LOGI("diskman: ready request %08X %s, deferred to the next update (%u so far)", req,
                                                 name ? "while a filename is being set" : "without a filename yet", k + 1);
            ctx.eax = 1;
            ctx.esp += 8;  // ret 4
            return;
        }
    }
    __imp__sub_000F49ED(ctx, base);
}
