// Widescreen and ultrawide (research\widescreen.md).
// The game has its own 16:9 mode (the Xbox video flag, set from the window shape by the SDK: [0x2EF5A4] != 0): the
// 720x480 frame is anamorphic and the engine's pixel aspect is 1.777 / (w/h). Past 16:9:
//   3D: the pixel aspect [0x2EF270] / [0x2EF274] is set for the window's shape (Hor+, same vertical view).
//   2D: every HUD / menu / text draw maps its 0..1 coordinates through vertex shader constant c1 (= frame size, offset 0);
//       the part of c1 for the main surface is squeezed into the centre 16:9 of the frame (the HUD's safe area).
//   Host: BlitFrame presents the frame at the window's shape (d3d12.cpp, LOCAL (PON)).
#define NOMINMAX
#include <windows.h>

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"

namespace pon_net { bool Online(); }  // netplay.cpp

namespace {

constexpr float k169 = 16.0f / 9.0f;
constexpr float kGameWide = 1.777f;  // the game's own constant at 0x288A84
constexpr uint32_t kAspectFlag = 0x2EF5A4;       // != 0: the game's 16:9 mode
constexpr uint32_t kFrameW = 0x2EF24C, kFrameH = 0x2EF250;  // the frame size the 2D code scales by (720x480)
constexpr uint32_t kPixAspect = 0x2EF270, kPixAspectInv = 0x2EF274;

float ReadF(uint32_t va) {
    uint32_t u = kernel::R32(va);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
void WriteF(uint32_t va, float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    kernel::W32(va, u);
}

// LOCAL (PON) agent/opt: PON_OPT_OFF=1 restores the uncached calls (A/B measurements)
bool OptOff() {
    static const bool off = std::getenv("PON_OPT_OFF") != nullptr;
    return off;
}

bool Enabled() {
    if (OptOff()) {
        const char* v = std::getenv("PON_ULTRAWIDE");
        return !v || std::strcmp(v, "0") != 0;
    }
    // LOCAL (PON) agent/opt: read once; getenv per call was 5% of the title thread (the view hook runs many times a frame)
    static const bool on = [] {
        const char* v = std::getenv("PON_ULTRAWIDE");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

float WindowAspect() {
    // LOCAL (PON) agent/opt: the window's shape at most every 50 ms per thread, not a GetClientRect per view
    thread_local uint64_t at = 0;
    thread_local float cached = k169;
    const uint64_t now = GetTickCount64();
    if (at && now - at < 50 && !OptOff()) return cached;
    at = now;
    RECT r{};
    if (!GetClientRect(static_cast<HWND>(app::Window()), &r) || r.bottom <= 0) return cached = k169;
    return cached = float(r.right) / float(r.bottom);
}

// the aspect the frame is made for: the window's when it is wider than 16:9, else 16:9
float Shape() {
    // LOCAL (PON) agent/online: online both games make 16:9 pictures, whatever the windows are: the pixel aspect is in the game's
    // memory and decides what is "in view", which the logic reads (an ultrawide and a 16:9 player would fall out of step)
    if (pon_net::Online()) return k169;
    float a = WindowAspect();
    if (!Enabled() || a < 1.80f) return k169;
    return std::fmin(a, 32.0f / 9.0f + 0.1f);
}

// The game keeps its own 4:3 / 16:9 setting (from its options, not the console flag): 4:3 unless forced, which shows as a
// picture stretched sideways and letterboxed cutscenes in a wide window. Follow the window's shape.
void ApplyWideFlag() {
    if (pon_net::Online() || WindowAspect() >= 1.5f) kernel::W32(kAspectFlag, 1);
}

// the game's pixel aspect for 3D: its wide branch gives 1.777 / (w/h) for the frame; here the window's shape stands in
void ApplyPixelAspect() {
    if (!kernel::R32(kAspectFlag)) return;
    float w = float(kernel::R32(kFrameW)), h = float(kernel::R32(kFrameH));
    if (w <= 0 || h <= 0) return;
    float v = Shape() / (w / h);
    WriteF(kPixAspect, v);
    WriteF(kPixAspectInv, 1.0f / v);
}

#ifdef PON_UWP
// LOCAL (PON) uwp: an in-engine cutscene draws into the middle 3/4 of the picture's height (720x480: y 60, h 360; the effects'
// 512x256 pictures: y 32, h 192) with a camera made for the whole 16:9 picture, so people came out 4/3 too wide, with the bars
// and without them (IMAX mode). IMAX mode gives the scene the whole height here: same camera, right shape, no bars.
// Called inside 0x160FED, which 0x161C18 (view: rect +0xA4 left, top, right, bottom; scale +0x1D8; offset +0x1E8) calls after
// it worked out the scale and before it makes the viewport from the rect and its local height [ebp-8]. PON_CUT_SHAPE=0: off.
void FullHeightCutscene(const X86Context& ctx) {
    static const bool off = [] { const char* v = std::getenv("PON_CUT_SHAPE"); return v && *v == '0'; }();
    if (off || !gpu::g_imax || pon_net::Online() || app::SplitSession()) return;
    if (kernel::R32(ctx.ebp + 4) != 0x161CAE) return;  // only from 0x161C18
    const uint32_t view = ctx.esi, caller = kernel::R32(ctx.ebp);
    const float left = ReadF(view + 0xA4), top = ReadF(view + 0xA8), right = ReadF(view + 0xAC), bottom = ReadF(view + 0xB0);
    const float whole = top + bottom, h = bottom - top;
    if (left != 0.0f || right < 64.0f || top < 8.0f || whole < 64.0f || std::fabs(h / whole - 0.75f) > 0.02f) return;
    if (std::fabs(ReadF(view + 0x1EC) - whole * 0.5f) > whole * 0.05f) return;  // not centred in its picture (camera shake moves it a little)
    LOG_FIRST(4, "view: a cutscene's %.0fx%.0f at y %.0f gets the whole height %.0f", right, h, top, whole);
    WriteF(view + 0xA8, 0.0f);
    WriteF(view + 0xB0, whole);
    WriteF(view + 0x1DC, -whole * 0.5f);
    WriteF(caller - 8, whole);
}
#endif
}  // namespace

// Mid function hooks, declared in config/game.toml ([[hook]]).

// 0xA7491, the start of 0xA748E, before it reads [0x2EF5A4]
void pon_wide_flag(X86Context&, uint8_t*) { ApplyWideFlag(); }

// 0xA7576, the end of the device's "set display aspect" callback 0xA748E, which wrote [0x2EF270] / [0x2EF274]
void pon_display_aspect(X86Context&, uint8_t*) { ApplyPixelAspect(); }

// 0x161161 in 0x160FED: the view sets the viewport constants (hardware slots 0 / 1); keeps the aspect current
void pon_view_constants([[maybe_unused]] X86Context& ctx, uint8_t*) {
    ApplyWideFlag();
    ApplyPixelAspect();
#ifdef PON_UWP
    FullHeightCutscene(ctx);
#endif
}
