// Direct3D 8 (XDK 4831, 5659 and 5849) entry points the title calls, implemented on the host renderer.
// Resource creation, locking and the XG helpers stay recompiled: they only manage memory.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cstdlib>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "app/pace_stats.h"  // LOCAL (ETM)
#include "core/diag.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/simple_dirty.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
#include "xdk/layout.h"
#include "app/test_dialog.h"  // LOCAL (PON): no modal dialogs in self tests

float etm_present_aspect();  // LOCAL (PON): src/common/local_stubs.cpp
extern bool pon_menu_shape_fix;  // UWP PORT: src/common/local_stubs.cpp

using namespace kernel;

namespace dispatch {
bool InCode(uint32_t va);  // cpu/dispatch.cpp
}

// configs written before the SDK knew the name
#ifndef SYM_D3DDevice_BeginPush
#define SYM_D3DDevice_BeginPush FFFFFE00
#define HAS_D3DDevice_BeginPush 0
#endif
#ifndef SYM_D3DDevice_EndPush
#define SYM_D3DDevice_EndPush FFFFFE01
#define HAS_D3DDevice_EndPush 0
#endif
#ifndef HAS_D3D_FvfShader
#define SYM_D3D_FvfShader 0
#define HAS_D3D_FvfShader 0
#endif
#ifndef HAS_D3D_InternalAddRef
#define SYM_D3D_InternalAddRef 0
#define HAS_D3D_InternalAddRef 0
#endif
#ifndef HAS_D3D_InternalRelease
#define SYM_D3D_InternalRelease 0
#define HAS_D3D_InternalRelease 0
#endif
#ifndef HAS_D3D_InitDefaultState
#define SYM_D3D_InitDefaultState 0
#define HAS_D3D_InitDefaultState 0
#endif
#ifndef SYM_D3DDevice_SetPalette
#define SYM_D3DDevice_SetPalette FFFFFE02
#define HAS_D3DDevice_SetPalette 0
#endif
#ifndef SYM_D3DDevice_GetVertexShaderFunction
#define SYM_D3DDevice_GetVertexShaderFunction FFFFFE03
#define HAS_D3DDevice_GetVertexShaderFunction 0
#endif
#ifndef SYM_D3DDevice_GetTile
#define SYM_D3DDevice_GetTile FFFFFE04
#define HAS_D3DDevice_GetTile 0
#endif
#ifndef SYM_D3DDevice_SetRenderTargetFast
#define SYM_D3DDevice_SetRenderTargetFast FFFFFE05
#define HAS_D3DDevice_SetRenderTargetFast 0
#endif
#ifndef SYM_D3DDevice_LoadVertexShaderProgram
#define SYM_D3DDevice_LoadVertexShaderProgram FFFFFE06
#define HAS_D3DDevice_LoadVertexShaderProgram 0
#endif
#ifndef SYM_D3DDevice_GetRasterStatus
#define SYM_D3DDevice_GetRasterStatus FFFFFE07
#define HAS_D3DDevice_GetRasterStatus 0
#endif
#ifndef SYM_D3DDevice_Reset
#define SYM_D3DDevice_Reset FFFFFE08
#define HAS_D3DDevice_Reset 0
#endif
#ifndef SYM_D3DDevice_RunPushBuffer
#define SYM_D3DDevice_RunPushBuffer FFFFFE09
#define HAS_D3DDevice_RunPushBuffer 0
#endif
#ifndef SYM_D3D_BlockOnNonSurfaceResource
#define SYM_D3D_BlockOnNonSurfaceResource FFFFFE0A
#define HAS_D3D_BlockOnNonSurfaceResource 0
#endif
#ifndef SYM_D3DDevice_SetBackBufferScale
#define SYM_D3DDevice_SetBackBufferScale FFFFFE0B
#define HAS_D3DDevice_SetBackBufferScale 0
#endif
#ifndef SYM_D3DDevice_DrawIndexedVerticesUP
#define SYM_D3DDevice_DrawIndexedVerticesUP FFFFFE0C
#define HAS_D3DDevice_DrawIndexedVerticesUP 0
#endif

namespace d3d {

namespace {

// D3D globals of this build
constexpr hle::Va kDevice = SYM(D3D_Device);        // the static CDevice, g_pDevice points at it
constexpr hle::Va kDevicePtr = SYM(D3D_pDevice);
constexpr hle::Va kIndexData = SYM(D3D_IndexData);  // index data base the inline draws read
constexpr hle::Va kDirtyFlags = SYM(D3D_DirtyFlags);
constexpr hle::Va kTextureState = SYM(D3D_DeferredTextureState);  // [4][32]
constexpr hle::Va kRenderState = SYM(D3D_RenderState);            // [166]
constexpr hle::Va kStreams = SYM(D3D_Streams);                    // [16] stride, offset, buffer
constexpr hle::Va kSimpleEncode = SYM(D3D_SimpleRenderStateEncode);

// CDevice fields mirrored so the recompiled getters and resource code see what the XDK would
constexpr uint32_t kDevPush = XDK_CDevice_Push, kDevThreshold = XDK_CDevice_PushThreshold,
                   kDevBaseVertex = XDK_CDevice_BaseVertex, kDevIndexBuffer = XDK_CDevice_IndexBuffer,
                   kDevTextures = XDK_CDevice_Textures, kDevRenderTarget = XDK_CDevice_RenderTarget,
                   kDevDepth = XDK_CDevice_Depth, kDevSwapCount = XDK_CDevice_SwapCount,
                   kDevBackBuffer = XDK_CDevice_BackBuffer, kDevFrontBuffer = XDK_CDevice_FrontBuffer,
                   kDevZScale = XDK_CDevice_ZScale, kDevSuperX = XDK_CDevice_SuperSampleX,
                   kDevSuperY = XDK_CDevice_SuperSampleY, kDevTransforms = XDK_CDevice_Transforms,
                   kDevPalettes = XDK_CDevice_Palettes;
constexpr uint32_t kStageStates = XDK_TextureState_Stage, kStreamSize = XDK_Stream_Size;

gpu::State g_state;
std::unique_ptr<gpu::Backend> g_backend;
std::recursive_mutex g_lock;

// every write to g_state.simple goes through here or marks it
void SetSimple(uint32_t method, uint32_t v) {
    g_state.simple[method >> 2] = v;
    gpu::MarkSimple(method >> 2);
}

std::unordered_map<uint32_t, std::shared_ptr<gpu::VertexShader>> g_vs;
std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> g_ps;
std::array<uint32_t, 3> g_buffers{};  // front, back surfaces
uint32_t g_buffer_count = 2;
uint32_t g_depth = 0;
// the console's frame buffers are the multisample factor times the asked size, and after SetBackBufferScale it draws
// to only their top-left part; CopyRects blits those pixels as they lie
uint32_t g_ms_x = 1, g_ms_y = 1;
float g_bb_x = 1, g_bb_y = 1;
uint32_t g_scratch_push = 0, g_scratch_size = 0;
// LOCAL (ETM): the title's own display buffer when it made its frame buffers, and whether a BYPASSCOPY swap moved
// drawing onto it for the title's own copy into it
uint32_t g_title_display = 0, g_title_saved_rt = 0;
uint32_t g_title_saved_texture = 0;
bool g_title_bypass = false;
uint32_t g_walk = 0;  // first scratch command not read yet
uint32_t g_walk_site = 0;  // LOCAL (PON): guest return address of the call that reads the pushed commands (PON_PUSHLOG)
void PushLogSummary(uint32_t swaps);

uint32_t Dev(uint32_t off) { return R32(kDevice + off); }
void SetDev(uint32_t off, uint32_t v) { W32(kDevice + off, v); }

// The device's own references: a count in bits 19 to 22 of the resource's first dword. A surface's first one
// also holds its parent. The library's functions do it when the image has them, inlined ones are done here.
void AddRef(X86Context& ctx, uint32_t res) {
    if (!res) return;
    if (HAS(D3D_InternalAddRef)) {
        GUEST_CALL(D3D_InternalAddRef, ctx, {res});
        return;
    }
    uint32_t common = R32(res);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) W32(parent, R32(parent) + 0x80000);
    W32(res, R32(res) + 0x80000);
}
void Release(X86Context& ctx, uint32_t res) {
    if (!res) return;
    if (HAS(D3D_InternalRelease)) {
        GUEST_CALL(D3D_InternalRelease, ctx, {res});
        return;
    }
    // the library frees a resource nothing holds any more; without its function the memory stays
    auto drop = [](uint32_t r) {
        W32(r, R32(r) - 0x80000);
        if (!(R32(r) & 0x78FFFF)) LOG_FIRST(8, "d3d: resource %08X is not freed, the image has no D3D_InternalRelease", r);
    };
    uint32_t common = R32(res);
    if ((common & 0x780000) == 0x80000 && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) drop(parent);
    drop(res);
}

void Walk(uint32_t end);

// Hardware commands a caller still pushes go to a scratch buffer, rewound at every request once Walk has read it
uint32_t ScratchPush(uint32_t bytes = 0) {
    Walk(Dev(kDevPush));
    uint32_t need = std::max<uint32_t>(0x10000, (bytes + 0x1FFF) & ~0xFFFu);
    if (need > g_scratch_size) {
        if (g_scratch_push) mem::FreeContiguous(g_scratch_push);
        g_scratch_push = mem::AllocContiguous(need, 0, 0xFFFFFFFF, 0x1000);
        g_scratch_size = need;
    }
    SetDev(kDevPush, g_scratch_push);
    SetDev(kDevThreshold, g_scratch_push + g_scratch_size - 0x1000);
    g_walk = g_scratch_push;
    return g_scratch_push;
}

gpu::Surface SurfaceOf(uint32_t header) {
    gpu::Surface s;
    s.header = header;
    if (header) {
        s.data = R32(header + 4);
        s.format = R32(header + 12);
        s.size = R32(header + 16);
    }
    return s;
}

uint32_t NewSurface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp) {
    uint32_t pitch = (w * bpp + 63) & ~63u;
    uint32_t data = mem::AllocContiguous(pitch * h, 0, 0xFFFFFFFF, 0x1000);
    uint32_t hdr = mem::AllocSystem(24);
    W32(hdr + 0, 0x000D0001);  // surface, one reference, one internal reference held by the device
    W32(hdr + 4, mem::PhysicalFromVirtual(data));
    W32(hdr + 8, 0);
    W32(hdr + 12, 0x00010021 | (fmt << 8));  // dma A, 2D, one level
    W32(hdr + 16, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24);
    W32(hdr + 20, 0);
    return hdr;
}

void SyncDeferred() {
    // deferred states live in the title's memory, the inline SetRenderState and SetTextureStageState write them
    for (uint32_t i = gpu::kRsDeferredFirst; i < gpu::kRsComplexFirst; i++) g_state.rs[i] = R32(kRenderState + i * 4);
    for (int s = 0; s < 4; s++)
        for (uint32_t i = 0; i < gpu::kTssBumpEnvMat00; i++) g_state.tss[s][i] = R32(kTextureState + (s * kStageStates + i) * 4);
}

float ZScale(const gpu::Surface& zs) {
    uint32_t f = zs.header ? (zs.format >> 8) & 0xFF : 0x2E;
    return f == 0x2C || f == 0x30 ? 65535.0f : 16777215.0f;
}

bool g_own_constants = false;  // D3DSCM_NORESERVEDCONSTANTS: c-38 and c-37 are the title's

// c-38 and c-37 hold the viewport scale and offset, as D3D_GetViewportOffsetAndScale computes them
void UpdateViewportConstants() {
    auto& v = g_state.viewport;
    g_state.zscale = ZScale(g_state.zs);
    float hw = v.w * 0.5f, hh = v.h * 0.5f;
    if (!g_own_constants) {
        g_state.vsc[58] = {hw, -hh, (v.max_z - v.min_z) * g_state.zscale, 0};
        g_state.vsc[59] = {v.x + g_state.ss_offset_x + hw, v.y + g_state.ss_offset_y + hh, v.min_z * g_state.zscale, 0};
        gpu::MarkVsc(58, 2);  // LOCAL (PON) agent/opt
    }
    // the viewport as the library's SetViewport stores it, for inlined readers
    if (XDK_CDevice_Viewport != xdk::kUnknown) {
        uint32_t p = kDevice + XDK_CDevice_Viewport;
        W32(p, v.x);
        W32(p + 4, v.y);
        W32(p + 8, v.w);
        W32(p + 12, v.h);
        std::memcpy(HostPtr(p + 16), &v.min_z, 4);
        std::memcpy(HostPtr(p + 20), &v.max_z, 4);
    }
}

void SetComplex(uint32_t rs, uint32_t v) {
    g_state.rs[rs] = v;
    W32(kRenderState + rs * 4, v);
}

// The library's default render and texture stage states; its pushes land in the scratch buffer
void ApplyDefaultStates(X86Context& ctx) {
    if (HAS(D3D_InitDefaultState)) GUEST_CALL(D3D_InitDefaultState, ctx, {});
    else LOG_FIRST(1, "d3d: the image has no D3D_InitDefaultState, default states were not applied");
}

// The frame buffers a D3DPRESENT_PARAMETERS asks for become the device's targets, the viewport covers them. The
// renderer is made at the first ones' size.
void SetFrameBuffers(const char* caller, uint32_t pp) {
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8), count = std::max<uint32_t>(R32(pp + 12), 1);
    uint32_t auto_depth = R32(pp + 0x20), depth_fmt = R32(pp + 0x24), interval = R32(pp + 0x30);
    if (!w) w = 640;
    if (!h) h = 480;
    uint32_t ms = R32(pp + 0x10);  // D3DMULTISAMPLE_TYPE: samples across in bits 4-7, down in bits 0-3
    g_ms_x = std::max<uint32_t>(ms >> 4 & 0xF, 1);
    g_ms_y = std::max<uint32_t>(ms & 0xF, 1);
    LOGI("d3d: %s %ux%u format %X buffers %u depth %u format %X interval %X flags %X", caller, w, h, fmt, count,
         auto_depth, depth_fmt, interval, R32(pp + 0x28));
    uint32_t color_fmt = gpu::LinearColorFormat(fmt);
    uint32_t zf = auto_depth ? gpu::LinearDepthFormat(depth_fmt) : 0;
    // surfaces of the same shape are kept: a title wraps their memory in textures of its own across a Reset
    static std::array<uint32_t, 5> made{};
    std::array<uint32_t, 5> asked{w, h, color_fmt, std::min<uint32_t>(count + 1, 3), zf};
    if (asked != made) {
        made = asked;
        g_buffer_count = asked[3];
        for (uint32_t i = 0; i < g_buffer_count; i++) g_buffers[i] = NewSurface(w, h, color_fmt, 4);
        g_depth = zf ? NewSurface(w, h, zf, zf == 0x30 || zf == 0x31 ? 2 : 4) : 0;  // 0x30 LIN_D16, 0x31 LIN_F16
    }
    // LOCAL (ETM): D3DPRESENT_PARAMETERS.BufferSurfaces[3] (+0x34) and DepthStencilSurface (+0x40) are frame buffers
    // the title made itself (Enter the Matrix 0x1FB49B). The XDK uses them in place of its own, so the title's
    // drawing reaches the screen only if these are the device's buffers.
    g_title_display = 0;
    g_title_bypass = false;
    if (uint32_t first = R32(pp + 0x34)) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < 3; i++)
            if (uint32_t s = R32(pp + 0x34 + i * 4)) g_buffers[n++] = s;
        g_buffer_count = std::max<uint32_t>(n, 2);
        if (n == 1) g_buffers[1] = first;
        // the display buffer is the one of the asked size (ETM: 640x480; its 960x480 one is drawn and shrunk into it)
        g_title_display = first;
        for (uint32_t i = 0; i < n; i++)
            if ((R32(g_buffers[i] + 16) & 0xFFF) + 1 == w && (R32(g_buffers[i] + 16) >> 12 & 0xFFF) + 1 == h)
                g_title_display = g_buffers[i];
        if (uint32_t ds = R32(pp + 0x40)) g_depth = ds;
        made = {};  // a later call without title surfaces makes the host's own again
        for (uint32_t i = 0; i < n; i++)
            LOGI("d3d: title frame buffer %u: header %08X data %08X format %08X size %08X", i, g_buffers[i],
                 R32(g_buffers[i] + 4), R32(g_buffers[i] + 12), R32(g_buffers[i] + 16));
        LOGI("d3d: title depth buffer: header %08X data %08X format %08X size %08X", g_depth, g_depth ? R32(g_depth + 4) : 0,
             g_depth ? R32(g_depth + 12) : 0, g_depth ? R32(g_depth + 16) : 0);
    }
    if (!g_backend) {
        app::Renderer renderer = gpu::Renderer(app::Get().renderer);
        // the threaded backend keeps the size for a renderer swapped in later
        g_backend = gpu::CreateThreadedBackend(gpu::CreateRenderer(renderer), renderer);
        if (!g_backend->Init(w, h)) {
            LOGE("d3d: renderer init failed");
            wchar_t text[160];
            swprintf(text, std::size(text),
                     L"%hs could not be started. Make sure your graphics card supports it and its driver is up to "
                     L"date.",
                     app::RendererName(renderer));
            // no owner window: this runs on the title's thread and the window may already be fullscreen over the box
            app::TestSafeMessageBoxW(nullptr, text, app::kGame.short_title, MB_ICONERROR | MB_TOPMOST);
            kernel::Shutdown(1);
        }
    }
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    SetDev(kDevRenderTarget, g_buffers[1]);
    SetDev(kDevDepth, g_depth);
    SetDev(kDevBackBuffer, g_buffers[1]);
    SetDev(kDevFrontBuffer, g_buffers[1]);
    float one = 1.0f, zs = g_depth && (R32(g_depth + 12) >> 8 & 0xFF) == 0x30 ? 65535.0f : 16777215.0f;
    std::memcpy(HostPtr(kDevice + kDevSuperX), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevSuperY), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevZScale), &zs, 4);
    // fields the library's init sets that inlined library code and the default states read
    if (XDK_CDevice_AutoDepth != xdk::kUnknown) SetDev(XDK_CDevice_AutoDepth, g_depth);
    if (XDK_CDevice_BackBufferScale != xdk::kUnknown) {
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale), &one, 4);
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale + 4), &one, 4);
    }
    g_state.rt = SurfaceOf(g_buffers[1]);
    g_state.zs = SurfaceOf(g_depth);
    UpdateViewportConstants();
}

constexpr bool kVBlank = XDK_CDevice_VBlankCount != xdk::kUnknown && XDK_CDevice_VBlankEvent != xdk::kUnknown &&
                         XDK_CDevice_VBlankCallback != xdk::kUnknown;

// LOCAL (ETM): vertical blanks delivered, counted after the title's callback has run, for BlockUntilVerticalBlank
std::mutex g_blank_lock;
std::condition_variable g_blank_cv;
uint64_t g_blanks = 0;

// what the library's vertical blank interrupt leaves for the title: count, event, callback
void VerticalBlank(X86Context& ctx) {
    using clock = std::chrono::steady_clock;
    uint32_t info = mem::AllocSystem(12), shown = 0;
    // LOCAL (PON) agent/opt: the blank paces the game (60 Hz cutscenes wait on it) and a late one costs a whole frame. So
    // it runs at HIGHEST priority and sleeps on a high-resolution waitable timer aimed at each deadline of the fixed
    // schedule (no yield spin at that priority). PON_OPT_OFF=1: the old normal-priority sleep + yield.
    static const bool opt_off = std::getenv("PON_OPT_OFF") != nullptr;
    HANDLE hr_timer = nullptr;
    if (!opt_off) {
        hr_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
        // TIME_CRITICAL by default: measured (research/log_opt.md result 4) 0 blanks >= 1 ms late in 12:2 cutscene windows
        // at 93-94% CPU vs 9-28 with HIGHEST and ~23% >= 2 ms with the old thread. It only sleeps. PON_VBLANK_PRIO=highest
        static const bool tc = [] { const char* v = std::getenv("PON_VBLANK_PRIO"); return !(v && std::strcmp(v, "highest") == 0); }();
        SetThreadPriority(GetCurrentThread(), tc ? THREAD_PRIORITY_TIME_CRITICAL : THREAD_PRIORITY_HIGHEST);
        LOGI("vblank: %s timer, priority %s", hr_timer ? "high-resolution" : "plain (no high-resolution timer)", tc ? "time critical" : "highest");
    }
    uint64_t hist[6] = {}, hist_n = 0;  // late by <0.25, <0.5, <1, <2, <4, >=4 ms
    auto hist_t = clock::now();
    auto next = clock::now();
    for (;;) {
        // LOCAL (PON) agent/pace60: with vsync on, the blanks follow the screen's own (src/common/display_clock.cpp)
        const bool locked = !app::g_skip_turbo.load() && app::DisplayClockWait(2.0 * app::GameFps());  // LOCAL (PON) agent/skip
        if (locked) next = clock::now();
        // LOCAL (PON): two blanks per game frame, so the blank runs at twice the game's rate (60 Hz at 30 fps)
        if (!locked) {
            // the schedule is kept when a blank is a little late, so the rate does not settle under the cap (the game
            // counts its time in blanks); only a real stall restarts it
            const auto period = std::chrono::nanoseconds(int64_t(500000000.0 / app::GameFps()));
            next += period;
            if (next < clock::now() - period * 4) next = clock::now();
        }
        // LOCAL (ETM): sleep to just short of the blank, then yield to it: a plain sleep_until overshoots by up to a
        // millisecond, which shows as uneven frame times at 60 Hz. ETM_PRECISE_VBLANK=0 for the plain sleep.
        static const bool precise = [] {
            const char* v = std::getenv("ETM_PRECISE_VBLANK");
            return !v || std::strcmp(v, "0") != 0;
        }();
        if (locked) {
            // LOCAL (PON) agent/pace60: waited on the screen's own blank (PON_VBLANK_LOCK=1, src/common/display_clock.cpp)
        } else if (!opt_off) {
            // relative due time computed from the absolute deadline: no drift, a late wake does not move the schedule
            for (;;) {
                const auto left = next - clock::now();
                if (left <= std::chrono::nanoseconds(0)) break;
                if (hr_timer) {
                    LARGE_INTEGER due;
                    due.QuadPart = -int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(left).count() / 100);
                    if (due.QuadPart == 0) break;
                    if (!SetWaitableTimerEx(hr_timer, &due, 0, nullptr, nullptr, nullptr, 0)) { hr_timer = nullptr; continue; }
                    WaitForSingleObject(hr_timer, 50);
                } else {
                    std::this_thread::sleep_until(next);
                }
            }
        } else if (precise) {
            std::this_thread::sleep_until(next - std::chrono::microseconds(1500));
            while (clock::now() < next) std::this_thread::yield();
        } else {
            std::this_thread::sleep_until(next);
        }
        // LOCAL (ETM): XBE_PERF=1 pace line: how late this blank is, and the title's callback time
        const bool perf = diag::Perf();
        clock::time_point cb_start{};
        if (perf) {
            cb_start = clock::now();
            uint64_t late = cb_start > next ? app::pace::Us(next, cb_start) : 0;
            app::pace::Max(app::pace::vblank_late_max, late);
            if (late >= 1000) app::pace::vblank_late_1ms++;
            // LOCAL (PON) agent/opt: late-blank histogram every 5 s
            hist[late < 250 ? 0 : late < 500 ? 1 : late < 1000 ? 2 : late < 2000 ? 3 : late < 4000 ? 4 : 5]++;
            hist_n++;
            if (cb_start - hist_t >= std::chrono::seconds(5)) {
                LOGI("vblank late: %llu blanks at %.0f Hz: <0.25ms %llu, <0.5 %llu, <1 %llu, <2 %llu, <4 %llu, >=4 %llu%s",
                     (unsigned long long)hist_n, 2.0 * app::GameFps(), (unsigned long long)hist[0], (unsigned long long)hist[1],
                     (unsigned long long)hist[2], (unsigned long long)hist[3], (unsigned long long)hist[4], (unsigned long long)hist[5],
                     app::CutsceneActive() ? " (cutscene)" : "");
                for (auto& h : hist) h = 0;
                hist_n = 0;
                hist_t = cb_start;
            }
        }
        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);
        SetDev(XDK_CDevice_VBlankCount, count);
        ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);
        SetEvent(*event);
        if (uint32_t callback = Dev(XDK_CDevice_VBlankCallback)) {
            // blank count, swaps shown, 1 when this blank showed one
            W32(info, count);
            W32(info + 4, swaps);
            W32(info + 8, swaps != shown);
            CallGuest(ctx, callback, {info});
        }
        if (perf) app::pace::Max(app::pace::vblank_cb_max, app::pace::Us(cb_start));  // LOCAL (ETM)
        shown = swaps;
        {
            std::lock_guard<std::mutex> lock(g_blank_lock);
            g_blanks++;
        }
        g_blank_cv.notify_all();
        // the title clears the event in its own memory before a wait, which the host object does not see
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ResetEvent(*event);
    }
}

}  // namespace

// LOCAL (PON) agent/opt: sleeps until done(arg) holds, woken by every vertical blank after the title's callback has run
// (so a counter the callback keeps is current); false after timeout_ms without it. For the title's frame limiter, which
// spun a whole core on its blank counter (src/game/hooks.cpp pon_frame_wait).
bool PonWaitBlank(bool (*done)(void*), void* arg, uint32_t timeout_ms) {
    if (!kVBlank) return false;
    std::unique_lock<std::mutex> lock(g_blank_lock);
    return g_blank_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return done(arg); });
}

gpu::State& State() { return g_state; }
std::recursive_mutex& Lock() { return g_lock; }

// LOCAL (PON): D3DDevice_SetDepthClipPlanes's near and far (float bits, depth buffer units) as NV097_SET_CLIP_MIN and MAX
// for the draws after it (the title's hook in src/game/hooks.cpp)
void PonSetDepthClip(uint32_t near_bits, uint32_t far_bits) {
    SetSimple(0x394, near_bits);
    SetSimple(0x398, far_bits);
}

}  // namespace d3d

using namespace d3d;

// device

HLE_STDCALL(Direct3D_CreateDevice, 6) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_Device), XDK_DATA(D3D_pDevice), XDK_DATA(D3D_DirtyFlags),
                XDK_DATA(D3D_DeferredTextureState), XDK_DATA(D3D_RenderState), XDK_DATA(D3D_Streams),
                XDK_DATA(D3D_SimpleRenderStateEncode));
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Push), XDK_KEY(CDevice_PushThreshold), XDK_KEY(CDevice_BaseVertex),
                XDK_KEY(CDevice_IndexBuffer), XDK_KEY(CDevice_ZScale), XDK_KEY(CDevice_SuperSampleX),
                XDK_KEY(CDevice_SuperSampleY), XDK_KEY(CDevice_Transforms), XDK_KEY(CDevice_Textures),
                XDK_KEY(CDevice_RenderTarget), XDK_KEY(CDevice_Depth), XDK_KEY(CDevice_BackBuffer),
                XDK_KEY(CDevice_FrontBuffer), XDK_KEY(CDevice_SwapCount), XDK_KEY(CDevice_Size),
                XDK_KEY(DirtyFlags_Texture), XDK_KEY(TextureState_Stage), XDK_KEY(Stream_Size),
                XDK_KEY(Stream_Stride), XDK_KEY(Stream_Buffer));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::memset(HostPtr(kDevice), 0, XDK_CDevice_Size);
    W32(kDevicePtr, kDevice);
    ScratchPush();
    g_state = gpu::State{};
    gpu::MarkAllSimple();
    gpu::g_simple_tracked = true;
    gpu::MarkAllVsc();  // LOCAL (PON) agent/opt: vsc writes are marked too (PON_OPT_OFF=1: compared every draw)
    gpu::g_vsc_tracked = !std::getenv("PON_OPT_OFF");
    SetFrameBuffers("CreateDevice", a[4]);
    // 60 Hz, widescreen
    if (XDK_CDevice_DisplayFlags != xdk::kUnknown) SetDev(XDK_CDevice_DisplayFlags, 0x400000 | (app::Widescreen() ? 0x10000 : 0));
    // the miniport's hardware init leaves an identity ramp in slot 0, which GetGammaRamp reads until one is set
    if (XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint8_t* ramp = static_cast<uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps));  // red, green, blue
        for (uint32_t i = 0; i < 256; i++) ramp[i] = ramp[256 + i] = ramp[512 + i] = uint8_t(i);
    }
    if (HAS(D3D_FvfShader) && XDK_CDevice_VertexShader != xdk::kUnknown) SetDev(XDK_CDevice_VertexShader, SYM(D3D_FvfShader));
    if (kVBlank) {
        // notification event, signalled
        SetDev(XDK_CDevice_VBlankEvent, 0x00040000);
        SetDev(XDK_CDevice_VBlankEvent + 4, 1);
        static bool started = false;
        if (!started) StartHostThread("vertical blank", VerticalBlank);
        started = true;
    }
    ApplyDefaultStates(ctx);
    if (a[5]) W32(a[5], kDevice);
    return 0;
}

HLE_STDCALL(D3DDevice_Release, 0) { return 1; }

// synchronisation, the renderer never runs behind

HLE_STDCALL(D3D_BlockOnResource, 1) {
    uint32_t res = a[0];
    if (res && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint32_t type = R32(res) & 0x70000;  // 0x40000 texture, 0x50000 surface
        if (type == 0x40000 || type == 0x50000) {
            uint32_t data = mem::VirtualFromPhysical(R32(res + 4));
            // perf diagnostic: who blocks on which surface, once each
            static std::unordered_set<uint32_t> seen;
            if (diag::Perf() && seen.insert(data).second) {
                uint32_t code[4] = {}, n = 0;
                for (uint32_t i = 0; i < 32 && n < 4; i++) {
                    uint32_t v = R32(ctx.esp + i * 4);
                    if (dispatch::InCode(v)) code[n++] = v;
                }
                LOGI("d3d: BlockOnResource on surface %08X, stack %08X %08X %08X %08X", data, code[0], code[1], code[2], code[3]);
            }
            // LOCAL (PON): the console blocks until the GPU is past every draw that reads the resource; with the
            // render thread behind, a texture refilled right after its draw was recorded (the film frames: a lock of the
            // texture bound earlier in the frame) was drawn with the new picture, then the old one: films stepped back
            g_backend->WaitResource(res);
            g_backend->Sync(data, 0);
        } else {
            g_backend->WaitResource(res);
        }
    }
    gpu::MarkDirty(res);
    return 0;
}
// lock(resource, face, level, locked, rect, flags): D3DLOCK_NOOVERWRITE skips the block above, yet a
// title may read what the GPU drew
HLE_WRAP(Lock2DSurface, 6) {
    uint32_t res = a[0];
    if ((a[5] & 0x20) && res && g_backend) {  // D3DLOCK_NOOVERWRITE
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->SyncLate(mem::VirtualFromPhysical(R32(res + 4)));
    }
}
HLE_STDCALL(D3DResource_BlockUntilNotBusy, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
// (resource): Lock2 of a vertex buffer or palette. The library waits on GPU time stamps, which the host does not keep
// (BlockOnTime returns at once), so a title refilling a buffer would overwrite draws not yet taken.
HLE_STDCALL(D3D_BlockOnNonSurfaceResource, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
HLE_STDCALL(D3DResource_IsBusy, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t res = a[0];
    if (!res) return 0;
    // set on the device, a surface also through its texture
    uint32_t common = R32(res), parent = (common & 0x70000) == 0x50000 ? R32(res + 0x14) : 0;
    if ((common & 0x780000) || (parent && (R32(parent) & 0x780000))) return 1;  // internal reference count
    return g_backend && g_backend->Busy(res) ? 1 : 0;
}
HLE_STDCALL(D3D_BlockOnTime, 2) { return 0; }
HLE_STDCALL(D3DDevice_BlockOnFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->WaitFence(a[0]);
    return 0;
}
HLE_STDCALL(D3DDevice_InsertFence, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3DDevice_IsFencePending, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend && g_backend->FencePending(a[0]) ? 1 : 0;
}
HLE_STDCALL(D3D_SetFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3D_KickOffAndWaitForIdle, 0) {
    // LOCAL (PON): the title's frame end (0x161249, returning to 0x16124E) drains the GPU before it waits for the blank. Here
    // that drains the render thread too, so game and drawing run one after the other and a frame over two blanks becomes
    // four (the title rounds 3 up). The threaded backend paces itself; PON_FRAME_IDLE=1 for the old drain.
    static const bool drain = std::getenv("PON_FRAME_IDLE") != nullptr;
    if (!drain && R32(ctx.esp) == 0x16124E) return 0;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->Flush();
    return 0;
}
HLE_FASTCALL(CDevice_KickOff, 0) { return 0; }

HLE_STDCALL(D3DDevice_MakeSpace, 0) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    LOG_FIRST(16, "d3d: MakeSpace from %08X, some caller still pushes hardware commands", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}
HLE_STDCALL(D3D_MakeRequestedSpace, 2) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    LOG_FIRST(16, "d3d: MakeRequestedSpace from %08X", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}

// LOCAL (ETM): a thread that must not wait for vertical blank (the title's loading screen)
thread_local bool g_etm_no_vblank_wait = false;
// LOCAL (ETM): this thread waited for a vertical blank since its last swap
thread_local bool g_etm_vblank_waited = false;
// LOCAL (ETM): when this thread last came back from a vertical blank wait (XBE_PERF=1 pace line)
thread_local app::pace::Clock::time_point g_etm_pace_wake{};

// LOCAL (ETM): the title's frame just ended (first blank wait after a swap): its time on this thread, split
static void EtmPaceFrameEnd() {
    namespace pace = app::pace;
    if (g_etm_vblank_waited || g_etm_pace_wake == pace::Clock::time_point{}) return;
    uint64_t busy = pace::Us(g_etm_pace_wake);
    uint64_t rec = pace::frame_record.load(std::memory_order_relaxed);
    uint64_t wait = pace::frame_wait.load(std::memory_order_relaxed);
    uint64_t game = busy > rec + wait ? busy - rec - wait : 0;
    pace::Max(pace::title_busy_max, busy);
    pace::Max(pace::title_game_max, game);
    pace::Max(pace::title_record_max, rec);
    pace::Max(pace::title_wait_max, wait);
    if (busy >= 16000) pace::late_frames++;
}

HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {
    if (g_etm_no_vblank_wait) return 0;
    // LOCAL (ETM): end at the next vertical blank as the console does; ETM_FIX_VBLANK=0 for the old flat sleep
    static const bool wait = [] {
        const char* v = std::getenv("ETM_FIX_VBLANK");
        return !v || std::strcmp(v, "0") != 0;
    }();
    std::unique_lock<std::mutex> lock(g_blank_lock);
    // g_blanks stays 0 until the blank thread runs
    if (wait && g_blanks) {
        const bool perf = diag::Perf();  // LOCAL (ETM): pace line
        if (perf) EtmPaceFrameEnd();
        uint64_t seen = g_blanks;
        g_blank_cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return g_blanks != seen; });
        // LOCAL (PON): the blank runs at twice the game's rate above 30 fps, but the movie library's loop (0x1BFB50, one
        // picture per blank) must see 60 Hz: wait on until a 1/60 s boundary
        if (app::GameFps() > 30.0 && !app::g_skip_turbo.load()) {  // LOCAL (PON) agent/skip
            using clk = std::chrono::steady_clock;
            static thread_local clk::time_point next60{};
            const auto period = std::chrono::microseconds(16667);
            const auto half_blank = std::chrono::nanoseconds(int64_t(250000000.0 / app::GameFps()));
            auto now = clk::now();
            if (next60 == clk::time_point{} || now > next60 + period * 3) next60 = now;
            else next60 += period;
            while (clk::now() + half_blank < next60) {
                uint64_t was = g_blanks;
                g_blank_cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return g_blanks != was; });
            }
        }
        g_etm_vblank_waited = true;
        if (perf) g_etm_pace_wake = app::pace::Clock::now();
        return 0;
    }
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    return 0;
}
// (status): D3DRASTER_STATUS {InVBlank, ScanLine} on a 60 Hz frame clock. The library reads the GPU's scanline,
// which counts the front buffer's lines, then the blank: 45 lines per 480 shown, as on NTSC.
HLE_STDCALL(D3DDevice_GetRasterStatus, 1) {
    constexpr int64_t kFrameMicroseconds = 16667;
    constexpr uint32_t kBlankLines = 45;
    constexpr uint32_t kShownLines = 480;
    uint32_t shown = g_buffers[0] ? (R32(g_buffers[0] + 0x10) >> 12 & 0xFFF) + 1 : kShownLines;
    uint32_t lines = shown + shown * kBlankLines / kShownLines;
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    int64_t into_frame = std::chrono::duration_cast<std::chrono::microseconds>(now).count() % kFrameMicroseconds;
    uint32_t line = uint32_t(into_frame * lines / kFrameMicroseconds);
    W32(a[0], line >= shown);
    W32(a[0] + 4, line < shown ? line : 0);
    return 0;
}
HLE_STDCALL(D3DDevice_SetFlickerFilter, 1) { return 0; }
HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) { return 0; }
// (x, y): the console draws to a scaled-down part of the back buffer and enlarges it on display; the host draws
// every frame at its own render scale, and only a copy out of the back buffer places it as the console would
HLE_STDCALL(D3DDevice_SetBackBufferScale, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_bb_x = ArgF(a, 0);
    g_bb_y = ArgF(a, 1);
    return 0;
}
HLE_STDCALL(D3DDevice_EnableOverlay, 1) { return 0; }
// the front buffer, read back at the guest size, is kept for the next instance after a quick reboot, which may
// fade from it at its first frames
HLE_STDCALL(D3DDevice_PersistDisplay, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t front = g_buffers[0], size = R32(front + 0x10);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64, height = (size >> 12 & 0xFFF) + 1, bytes = pitch * height;
    uint32_t data = mem::VirtualFromPhysical(R32(front + 4));
    if (g_backend) g_backend->Sync(data, bytes);
    kernel::SavePersistedDisplay(R32(front), R32(front + 0xC), size, HostPtr(data), bytes);
    LOGI("d3d: PersistDisplay, %u bytes", bytes);
    return 0;
}
HLE_STDCALL(D3DDevice_FlushVertexCache, 0) { return 0; }

// The library keeps the ramp in one of two device slots for GetGammaRamp: both get it, whichever one its index names
HLE_STDCALL(D3DDevice_SetGammaRamp, 2) {
    uint8_t ramp[768];
    std::memcpy(ramp, HostPtr(a[1]), 768);
    LOG_FIRST(8, "d3d8: gamma ramp r %u %u %u %u g %u %u %u %u b %u %u %u %u", ramp[0], ramp[64], ramp[128], ramp[255], ramp[256], ramp[320], ramp[384], ramp[511], ramp[512], ramp[576], ramp[640], ramp[767]);  // LOCAL (PON)
    if (XDK_CDevice_GammaRamps != xdk::kUnknown)
        for (uint32_t slot = 0; slot < 2; slot++)
            std::memcpy(HostPtr(kDevice + XDK_CDevice_GammaRamps + slot * sizeof(ramp)), ramp, sizeof(ramp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->SetGamma(ramp);
    return 0;
}

// targets and presentation

// LOCAL (PON): every colour target's memory (physical), for the ultrawide 2D squeeze: a picture drawn from one is a
// full-frame wallpaper or a frame copy, never a HUD element. With its size (w << 16 | h, the last target there): the game
// reuses the memory. A film's second 512x256 picture buffer lies at 83F28000, a 64x64 face of the menu pill's cube: every
// other film picture was taken for a wallpaper and stretched over the whole wide frame (the Extras films, 2026-12-24).
std::unordered_map<uint32_t, uint32_t> g_pon_target_mem;
static bool PonIsTargetPicture(const gpu::TextureDesc& d) {
    static const bool old = [] { const char* v = std::getenv("PON_FILM_ALIAS_OLD"); return v && *v == '1'; }();  // test: the old way
    const auto it = g_pon_target_mem.find(d.data & 0x7FFFFFFFu);
    return it != g_pon_target_mem.end() && (old || (d.width <= it->second >> 16 && d.height <= (it->second & 0xFFFFu)));
}

namespace {
// the device's targets become rt and zs, the references move from the old ones
void ApplyRenderTarget(X86Context& ctx, uint32_t rt, uint32_t zs) {
    AddRef(ctx, rt);
    uint32_t old_rt = Dev(kDevRenderTarget);
    uint32_t old_zs = Dev(kDevDepth);
    SetDev(kDevRenderTarget, rt);
    SetDev(kDevDepth, zs);
    AddRef(ctx, zs);
    Release(ctx, old_rt);
    Release(ctx, old_zs);
    g_state.rt = SurfaceOf(rt);
    g_state.zs = SurfaceOf(zs);
    if (g_state.rt.data) {  // LOCAL (PON)
        uint32_t w = 0, h = 0;
        gpu::SurfaceSize(g_state.rt, w, h);
        g_pon_target_mem[g_state.rt.data & 0x7FFFFFFFu] = w << 16 | (h & 0xFFFFu);
    }
}
}  // namespace

HLE_STDCALL(D3DDevice_SetRenderTarget, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t rt = a[0] ? a[0] : Dev(kDevRenderTarget);
    ApplyRenderTarget(ctx, rt, a[1]);
    // SetRenderTarget resets the viewport to the whole target
    uint32_t w, h;
    gpu::SurfaceSize(g_state.rt, w, h);
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    UpdateViewportConstants();
    return 0;
}

// (rt, zs, flags): the surfaces alone, the viewport stays as it was
HLE_STDCALL(D3DDevice_SetRenderTargetFast, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ApplyRenderTarget(ctx, a[0], a[1]);
    return 0;
}

HLE_STDCALL(D3DDevice_GetBackBuffer2, 1) {
    int32_t i = int32_t(a[0]);
    uint32_t s = i < 0 ? g_buffers[0] : g_buffers[std::min<uint32_t>(uint32_t(i) + 1, g_buffer_count - 1)];
    W32(s, R32(s) + 1);
    return s;
}

HLE_STDCALL(D3DDevice_GetRenderTarget2, 0) {
    uint32_t s = Dev(kDevRenderTarget);
    if (s) W32(s, R32(s) + 1);
    return s;
}

HLE_STDCALL(D3DDevice_GetDepthStencilSurface2, 0) {
    uint32_t s = Dev(kDevDepth);
    if (s) W32(s, R32(s) + 1);
    return s;
}

namespace {
std::atomic<uint32_t> g_presents{0};
}  // namespace

// LOCAL (ETM): D3DSWAP_BYPASSCOPY (2) with the title's own frame buffers. The library shows nothing and points the
// render target at the display buffer; the title then draws its frame into it (Enter the Matrix shrinks its 960x480
// buffer to 640x480 with one quad, 0x1FAD26 to 0x1FAFA5) and shows it with the next swap (FINISH, 4).
bool TitleBypassSwap(uint32_t flags) {
    if (!g_title_display || !(flags & 2)) return false;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    if (!g_title_bypass) g_title_saved_rt = Dev(kDevRenderTarget);
    SetDev(kDevRenderTarget, g_title_display);
    g_state.rt = SurfaceOf(g_title_display);
    // as SetRenderTarget, the viewport covers the whole new target (else the 960 wide one shrinks the picture)
    uint32_t w, h;
    gpu::SurfaceSize(g_state.rt, w, h);
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    UpdateViewportConstants();
    // the library's swap also leaves the frame it did not copy as stage 0's texture: the title's shrink quad names
    // none, its texture coordinates are the 960x480 buffer's texels
    if (!g_title_bypass) g_title_saved_texture = g_state.textures[0];
    g_state.textures[0] = g_title_saved_rt;
    g_title_bypass = true;
    return true;
}

// LOCAL (ETM): a frame the title has already held to the 60 Hz blank is not limited a second time. Two 60 Hz limiters
// with their own phases make single 33 ms frames, after which the title runs two ticks. ETM_FIX_PACE=0 for both.
// LOCAL (PON): PON_FRAMELOG=1: once a second the swaps seen and the engine's frame-rate variables
static void PonFrameLog() {
    static const bool on = std::getenv("PON_FRAMELOG") != nullptr;
    if (!on) return;
    using clock = std::chrono::steady_clock;
    static auto t0 = clock::now();
    static uint32_t frames = 0;
    frames++;
    auto now = clock::now();
    double secs = std::chrono::duration<double>(now - t0).count();
    if (secs < 1.0) return;
    auto F = [](uint32_t a) { float f; uint32_t v = R32(a); std::memcpy(&f, &v, 4); return f; };
    LOGI("framelog: %.1f swaps/s | unit(2eeca4)=%.3f denom(2eeca8)=%.1f step(2eecb0)=%.3f target(2eecb4)=%.1f fps(2eeccc)=%.2f dt(2e14a4)=%.4f vblank(328328)=%u",
         frames / secs, F(0x2eeca4), F(0x2eeca8), F(0x2eecb0), F(0x2eecb4), F(0x2eeccc), F(0x2e14a4), R32(0x328328));
    frames = 0;
    t0 = now;
}

static void EtmPace() {
    PonFrameLog();
    app::SmoothEndFrame();  // LOCAL (PON) agent/pace60: the frame's draws are done
    static const bool fix = [] {
        const char* v = std::getenv("ETM_FIX_PACE");
        return !v || std::strcmp(v, "0") != 0;
    }();
    if (app::GameFps() > 30.0 || std::getenv("PON_FPS")) { g_etm_vblank_waited = false; return; }  // LOCAL (PON): the blank thread is the limiter
    const bool waited = g_etm_vblank_waited;
    g_etm_vblank_waited = false;
    const uint32_t cap = app::Get().fps_cap;  // a cap under 60 still applies
    if (fix && waited && (cap == 0 || cap == app::kFpsCapRefresh || cap >= 60)) return;
    app::Pace();
}

// LOCAL (PON): the scene's view-projection: rows c-92 and c-91 (registers 4 and 5) are the projection's z and w rows,
// both the camera's forward direction in a perspective camera (an orthographic HUD has w = 0,0,0,1)
static std::array<float, 4> g_pon_cam{};
static std::array<std::array<float, 4>, 4> g_pon_vp{};  // LOCAL (PON): rows 2..5 when the camera row matched
static void PonCamNote(uint32_t reg, uint32_t count) {
    if (reg > 4 || reg + count < 6) return;
    const auto &z = g_state.vsc[4], &w = g_state.vsc[5];
    if (std::fabs(z[0] - w[0]) + std::fabs(z[1] - w[1]) + std::fabs(z[2] - w[2]) < 0.01f && std::fabs(w[0]) + std::fabs(w[2]) > 0.1f)
        g_pon_cam = w, g_pon_vp = {g_state.vsc[2], g_state.vsc[3], z, w};
}
// LOCAL (PON): PON_CAMLOG=1: every 100 ms the camera row the title keeps in vertex constant c-92 (register 4) and the
// logic ticks so far, to compare camera turn speed between frame rates (research/framerate_audit.md)
static void PonCamLog() {
    static const bool on = std::getenv("PON_CAMLOG") != nullptr;
    if (!on) return;
    using clock = std::chrono::steady_clock;
    static auto last = clock::now();
    auto now = clock::now();
    // LOCAL (PON): PON_CAMLOG=2: every present, with the time in microseconds and the whole view-projection (rows 2..5),
    // to measure how evenly a cutscene camera moves from present to present
    static const bool every = std::getenv("PON_CAMLOG")[0] == '2';
    if (every) {
        static const auto t0 = now;
        const auto& m = g_pon_vp;
        LOGI("campres: us %lld ticks %llu cs %d r2 %.5f %.5f %.5f %.4f r3 %.5f %.5f %.5f %.4f r5 %.5f %.5f %.5f %.4f",
             (long long)std::chrono::duration_cast<std::chrono::microseconds>(now - t0).count(), (unsigned long long)app::g_game_ticks.load(),
             int(app::CutsceneActive()), m[0][0], m[0][1], m[0][2], m[0][3], m[1][0], m[1][1], m[1][2], m[1][3], m[3][0], m[3][1], m[3][2], m[3][3]);
        return;
    }
    if (now - last < std::chrono::milliseconds(100)) return;
    last = now;
    const auto& v = g_pon_cam;
    LOGI("camlog: ticks %llu c-92 %.4f %.4f %.4f %.1f", (unsigned long long)app::g_game_ticks.load(), v[0], v[1], v[2], v[3]);
}

static void S60Swap();  // LOCAL (PON) agent/split60 diag
static uint32_t BurstHash(uint32_t va) {  // LOCAL (PON) diagnosis
    return uint32_t(std::hash<std::string_view>{}(std::string_view(static_cast<const char*>(HostPtr(va)), 512 * 256 * 4)));
}
HLE_STDCALL(D3DDevice_Swap, 1) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    if (TitleBypassSwap(a[0])) return Dev(kDevSwapCount);
    S60Swap();  // LOCAL (PON) agent/split60 diag
    app::SmoothNoteSwap();  // LOCAL (PON) agent/smooth: pacing log, the frame is handed over now
    app::NotePresent();  // LOCAL (PON): cutscene state (bars on presents in a row)
    PonCamLog();
    app::SplashFirstFrame();
    // handed over from the previous instance: the window opens on the second frame, the first picture with
    // anything drawn over it right after
    if (app::HandingOver() && g_presents >= 2) {
        {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            if (g_backend) g_backend->Flush();
        }
        app::FinishHandover();
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_presents++;
    // the kept display is shown until the title presents its own
    kernel::SetSavedDataAddress(0);
    // the ramp an inlined SetGammaRamp left for the vertical blank that shows this swap
    if (g_backend && XDK_CDevice_GammaPending != xdk::kUnknown && XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint32_t i = Dev(kDevSwapCount) & 1;
        if (Dev(XDK_CDevice_GammaPending + i * 4) == 1) {
            SetDev(XDK_CDevice_GammaPending + i * 4, 0);
            g_backend->SetGamma(static_cast<const uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps + i * 0x300)));
        }
    }
    Walk(Dev(kDevPush));  // reports asked for at the end of the frame
    if (g_title_display) {
        // LOCAL (ETM): after a bypass copy show the 960x480 frame itself: the title's quad shrinks it to 640x480, which
        // loses width the window can show. ETM_PRESENT_DISPLAY=1 shows the 640x480 display buffer as the console does.
        static const bool present_display = std::getenv("ETM_PRESENT_DISPLAY") != nullptr;
        uint32_t shown = Dev(kDevRenderTarget);
        if (g_title_bypass) shown = present_display || !g_title_saved_rt ? g_title_display : g_title_saved_rt;
        if (g_backend) g_backend->Present(SurfaceOf(shown));
        if (g_title_bypass && g_title_saved_rt) {  // back to the target the title drew its frame into
            SetDev(kDevRenderTarget, g_title_saved_rt);
            g_state.rt = SurfaceOf(g_title_saved_rt);
            uint32_t w, h;
            gpu::SurfaceSize(g_state.rt, w, h);
            g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
            UpdateViewportConstants();
        }
        if (g_title_bypass) g_state.textures[0] = g_title_saved_texture;
        g_title_bypass = false;
        EtmPace();
        uint32_t n = Dev(kDevSwapCount) + 1;
        SetDev(kDevSwapCount, n);
        PushLogSummary(n);  // LOCAL (PON)
        return n;
    }
    if (g_backend) g_backend->Present(SurfaceOf(g_buffers[1]));
    EtmPace();
    // like the XDK, the surfaces stay put and their memory rotates: titles keep back buffer pointers and copy its data
    uint32_t last = g_buffers[g_buffer_count - 1], data = R32(last + 4), lk = R32(last + 8);
    for (uint32_t i = g_buffer_count - 1; i > 0; i--) {
        W32(g_buffers[i] + 4, R32(g_buffers[i - 1] + 4));
        W32(g_buffers[i] + 8, R32(g_buffers[i - 1] + 8));
    }
    W32(g_buffers[0] + 4, data);
    W32(g_buffers[0] + 8, lk);
    g_state.rt = SurfaceOf(Dev(kDevRenderTarget));
    uint32_t n = Dev(kDevSwapCount) + 1;
    SetDev(kDevSwapCount, n);
    PushLogSummary(n);  // LOCAL (PON)
    return n;
}

HLE_STDCALL(D3DDevice_Clear, 6) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const uint8_t* rects = a[0] && a[1] ? static_cast<const uint8_t*>(HostPtr(a[1])) : nullptr;
    if (g_backend) g_backend->Clear(g_state, a[0], rects, a[2], a[3], ArgF(a, 4), a[5]);
    return 0;
}

// (pp): the frame buffers pp asks for, the targets on them and cleared, as the library's Reset leaves the device.
// The device's references move back to the frame buffers first, so kept ones hold theirs as CreateDevice made them.
HLE_STDCALL(D3DDevice_Reset, 1) {
    constexpr uint32_t kClearTargetAndZ = 3;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ApplyRenderTarget(ctx, g_buffers[1], g_depth);
    SetFrameBuffers("Reset", a[0]);
    if (g_backend) g_backend->Clear(g_state, 0, nullptr, kClearTargetAndZ, 0, 1.0f, 0);
    return 0;
}

HLE_STDCALL(D3DDevice_CopyRects, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    bool frame = std::find(g_buffers.begin(), g_buffers.end(), a[0]) != g_buffers.end();
    float kx = frame ? g_ms_x * g_bb_x : 1, ky = frame ? g_ms_y * g_bb_y : 1;
    if (g_backend) g_backend->Copy(SurfaceOf(a[0]), SurfaceOf(a[3]), a[2], a[1], a[4], kx, ky);
    return 0;
}

HLE_STDCALL(D3DDevice_SetViewport, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t v = a[0];
    // null keeps the stored viewport, as the library does
    if (v) g_state.viewport = {R32(v), R32(v + 4), R32(v + 8), R32(v + 12), GF(v + 16), GF(v + 20)};
    g_state.scissor_count = 0;
    UpdateViewportConstants();
    // LOCAL (PON): IMAX mode. An in-engine cutscene draws its scene into a letterbox viewport (720x480 frame: y 60, h 360,
    // centred, full width) with black above and below. The scale and offset constants above stay the game's; only the
    // rows drawn and cleared grow to the whole frame, so the view gets taller and nothing is stretched.
    auto& vp = g_state.viewport;
    const uint32_t fw = R32(0x2EF24C), fh = R32(0x2EF250);
    vp.full_h = 0;
    if (gpu::g_imax && fh >= 64 && vp.x == 0 && vp.w == fw && vp.y > 0 && vp.y * 2 + vp.h == fh && vp.h * 10 >= fh * 6) {
        vp.full_h = fh;
        LOG_FIRST(4, "d3d: IMAX mode draws the letterbox viewport y %u h %u over the whole %ux%u frame", vp.y, vp.h, fw, fh);
    }
    return 0;
}

HLE_STDCALL(D3DDevice_SetScissors, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.scissor_count = std::min<uint32_t>(a[0], 8);
    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) g_state.scissors[i] = R32(a[2] + i * 4);
    return 0;
}

HLE_STDCALL(D3DDevice_SetScreenSpaceOffset, 2) {
    g_state.ss_offset_x = ArgF(a, 0);
    g_state.ss_offset_y = ArgF(a, 1);
    UpdateViewportConstants();
    return 0;
}

// render states

HLE_FASTCALL(D3DDevice_SetRenderState_Simple, 0) {
    uint32_t method = a[0] & 0x1FFC, value = a[1];
    SetSimple(method, value);
    return 0;
}

HLE_STDCALL(D3DDevice_SetRenderStateNotInline, 2) {
    uint32_t rs = a[0], v = a[1];
    if (rs < gpu::kRsDeferredFirst) {
        uint32_t method = R32(kSimpleEncode + rs * 4) & 0x1FFC;
        SetSimple(method, v);
        W32(kRenderState + rs * 4, v);  // titles read their states back from the library's table
    } else if (rs < gpu::kRsMax) {
        SetComplex(rs, v);
    }
    return 0;
}

#define COMPLEX_STATE(name, rs)                       \
    HLE_STDCALL(D3DDevice_SetRenderState_##name, 1) { \
        SetComplex(rs, a[0]);                         \
        return 0;                                     \
    }
COMPLEX_STATE(PSTextureModes, gpu::kRsPsTextureModes)
COMPLEX_STATE(VertexBlend, gpu::kRsVertexBlend)
COMPLEX_STATE(FogColor, gpu::kRsFogColor)
COMPLEX_STATE(FillMode, gpu::kRsFillMode)
COMPLEX_STATE(BackFillMode, gpu::kRsBackFillMode)
COMPLEX_STATE(TwoSidedLighting, gpu::kRsTwoSidedLighting)
COMPLEX_STATE(NormalizeNormals, gpu::kRsNormalizeNormals)
COMPLEX_STATE(ZEnable, gpu::kRsZEnable)
COMPLEX_STATE(StencilEnable, gpu::kRsStencilEnable)
COMPLEX_STATE(StencilFail, gpu::kRsStencilFail)
COMPLEX_STATE(FrontFace, gpu::kRsFrontFace)
COMPLEX_STATE(CullMode, gpu::kRsCullMode)
COMPLEX_STATE(TextureFactor, gpu::kRsTextureFactor)
COMPLEX_STATE(LogicOp, gpu::kRsLogicOp)
COMPLEX_STATE(EdgeAntiAlias, gpu::kRsEdgeAntiAlias)
COMPLEX_STATE(MultiSampleAntiAlias, gpu::kRsMultiSampleAntiAlias)
COMPLEX_STATE(MultiSampleMask, gpu::kRsMultiSampleMask)
COMPLEX_STATE(MultiSampleMode, gpu::kRsMultiSampleMode)
COMPLEX_STATE(MultiSampleRenderTargetMode, gpu::kRsMultiSampleRenderTargetMode)
COMPLEX_STATE(ShadowFunc, gpu::kRsShadowFunc)
COMPLEX_STATE(LineWidth, gpu::kRsLineWidth)
COMPLEX_STATE(SampleAlpha, gpu::kRsSampleAlpha)
COMPLEX_STATE(Dxt1NoiseEnable, gpu::kRsDxt1NoiseEnable)
COMPLEX_STATE(YuvEnable, gpu::kRsYuvEnable)
COMPLEX_STATE(OcclusionCullEnable, gpu::kRsOcclusionCullEnable)
COMPLEX_STATE(StencilCullEnable, gpu::kRsStencilCullEnable)
COMPLEX_STATE(RopZCmpAlwaysRead, gpu::kRsRopZCmpAlwaysRead)
COMPLEX_STATE(RopZRead, gpu::kRsRopZRead)
COMPLEX_STATE(DoNotCullUncompressed, gpu::kRsDoNotCullUncompressed)

HLE_STDCALL(D3DDevice_SetTextureState_TexCoordIndex, 2) {
    g_state.tss[a[0] & 3][gpu::kTssTexCoordIndex] = a[1];
    W32(kTextureState + ((a[0] & 3) * kStageStates + gpu::kTssTexCoordIndex) * 4, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BumpEnv, 3) {
    if (a[1] >= gpu::kTssBumpEnvMat00 && a[1] <= gpu::kTssBumpEnvLOffset) g_state.tss[a[0] & 3][a[1]] = a[2];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BorderColor, 2) {
    g_state.tss[a[0] & 3][gpu::kTssBorderColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_ColorKeyColor, 2) {
    g_state.tss[a[0] & 3][gpu::kTssColorKeyColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureStageStateNotInline, 3) {
    uint32_t stage = a[0] & 3, type = a[1], v = a[2];
    if (type < gpu::kTssCount) {
        g_state.tss[stage][type] = v;
        W32(kTextureState + (stage * kStageStates + type) * 4, v);
    }
    return 0;
}

// the XDK's transform types: view 0, projection 1, texture 2-5, world 6-9; the renderer keeps Direct3D 8's numbers
// (view 2, projection 3, texture 16, world 256). The device copy is what GetTransform reads.
HLE_STDCALL(D3DDevice_SetTransform, 2) {
    uint32_t t = a[0];
    if (t >= 10) return 0;
    std::memcpy(HostPtr(kDevice + kDevTransforms + t * 64), HostPtr(a[1]), 64);
    uint32_t pc = t < 2 ? t + 2 : t < 6 ? t + 14 : t + 250;
    std::memcpy(g_state.transforms[pc].data(), HostPtr(a[1]), 64);
    return 0;
}

HLE_STDCALL(D3DDevice_SetMaterial, 1) {
    std::memcpy(g_state.material.data(), HostPtr(a[0]), 17 * 4);
    return 0;
}

// the XDK keeps its own light lists, the renderer gets a copy
HLE_WRAP(D3DDevice_SetLight, 2) {
    uint32_t i = a[0], l = a[1];
    if (i < 8 && l) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        std::memcpy(g_state.lights[i].data(), HostPtr(l), 26 * 4);
    }
}
HLE_WRAP(D3DDevice_LightEnable, 2) {
    uint32_t i = a[0], on = a[1];
    if (i < 8) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_state.light_enable = on ? g_state.light_enable | 1u << i : g_state.light_enable & ~(1u << i);
    }
}

// resources in use

HLE_STDCALL(D3DDevice_SetTexture, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t stage = a[0] & 3, tex = a[1];
    uint32_t old = Dev(kDevTextures + stage * 4);
    // bound again: the AddRef and Release would cancel out
    bool same = tex == old;
    if (!same) AddRef(ctx, tex);
    SetDev(kDevTextures + stage * 4, tex);
    if (!same) Release(ctx, old);
    g_state.textures[stage] = tex;
    W32(kDirtyFlags, R32(kDirtyFlags) | XDK_DirtyFlags_Texture);
    return 0;
}

// SetPalette(stage, palette): the colours a P8 texture of the stage looks up
HLE_STDCALL(D3DDevice_SetPalette, 2) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Palettes));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t stage = a[0] & 3, pal = a[1];
    uint32_t old = Dev(kDevPalettes + stage * 4);
    AddRef(ctx, pal);
    SetDev(kDevPalettes + stage * 4, pal);
    Release(ctx, old);
    g_state.palettes[stage] = pal;
    return 0;
}

// SwitchTexture(method, data, format), fastcall: a swizzled texture of the bound one's shape replaces it. It is
// bound through a header of the stage's own holding the bound texture's fields with the new data and format.
HLE_FASTCALL(D3DDevice_SwitchTexture, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    static uint32_t headers[4];
    // texture methods from 0x1B00, 0x40 per stage
    uint32_t stage = (((a[0] & 0x1FFC) - 0x1B00) >> 6) & 3, cur = g_state.textures[stage];
    uint32_t& h = headers[stage];
    if (!h) h = mem::AllocSystem(20);
    if (cur && cur != h) std::memcpy(HostPtr(h), HostPtr(cur), 20);
    W32(h + 4, a[1]);
    W32(h + 12, a[2]);
    g_state.textures[stage] = h;
    return 0;
}

HLE_STDCALL(D3DDevice_SetStreamSource, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t n = a[0] & 15, vb = a[1], stride = a[2];
    uint32_t old = R32(kStreams + n * kStreamSize + XDK_Stream_Buffer);
    bool same = vb == old;
    if (!same) AddRef(ctx, vb);
    W32(kStreams + n * kStreamSize + XDK_Stream_Stride, stride);
    W32(kStreams + n * kStreamSize + XDK_Stream_Buffer, vb);
    if (!same) Release(ctx, old);
    g_state.streams[n] = {vb, stride};
    return 0;
}

HLE_STDCALL(D3DDevice_SetIndices, 2) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_IndexData));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t ib = a[0];
    uint32_t old = Dev(kDevIndexBuffer);
    bool same = ib == old;
    if (!same) AddRef(ctx, ib);
    W32(kIndexData, ib ? R32(ib + 4) : 0);
    SetDev(kDevIndexBuffer, ib);
    SetDev(kDevBaseVertex, a[1]);
    if (!same) Release(ctx, old);
    g_state.index_buffer = ib;
    g_state.index_data = ib ? R32(ib + 4) : 0;
    g_state.base_vertex = a[1];
    return 0;
}

// shaders

HLE_STDCALL(D3DDevice_CreateVertexShader, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t decl = a[0], func = a[1], out = a[2];
    auto vs = std::make_shared<gpu::VertexShader>();
    if (decl) {
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t t = R32(decl + i * 4);
            vs->decl.push_back(t);
            if (t == 0xFFFFFFFF) break;
        }
    }
    if (func) {
        uint32_t hdr = R32(func);
        vs->program_type = hdr & 0xFFFF;
        uint32_t n = hdr >> 16;
        for (uint32_t i = 0; i < n * 4; i++) vs->program.push_back(R32(func + 4 + i * 4));
    }
    gpu::ParseDeclaration(*vs);
    uint32_t rec = mem::AllocSystem(16, 16);
    vs->handle = rec | 1;
    g_vs[vs->handle] = vs;
    W32(out, vs->handle);
    LOG_FIRST(64, "d3d: vertex shader %08X, %zu decl tokens, %zu instructions, type %X", vs->handle, vs->decl.size(),
              vs->program.size() / 4, vs->program_type);
    return 0;
}

HLE_STDCALL(D3DDevice_DeleteVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it != g_vs.end()) {
        mem::FreeSystem(a[0] & ~1u);
        g_vs.erase(it);
    }
    return 0;
}

// (handle, data, size in and out): the program as it was given, the size alone without data or room
HLE_STDCALL(D3DDevice_GetVertexShaderFunction, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    uint32_t words = it == g_vs.end() ? 0 : uint32_t(it->second->program.size());
    uint32_t need = words ? 4 + words * 4 : 0, room = R32(a[2]);
    W32(a[2], need);
    if (need > room) return a[1] ? 0x88760867 : 0;  // D3DERR_MOREDATA
    if (!a[1] || !need) return 0;
    W32(a[1], it->second->program_type | words / 4 << 16);
    for (uint32_t i = 0; i < words; i++) W32(a[1] + 4 + i * 4, it->second->program[i]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t h = a[0];
    g_state.vs_handle = h;
    g_state.vs = nullptr;
    if (h & 1) {
        auto it = g_vs.find(h);
        if (it != g_vs.end()) {
            g_state.vs = it->second;
            // constants declared with the shader load when it is selected
            for (auto& [reg, v] : it->second->constants)
                if (reg < 192) g_state.vsc[reg] = v, gpu::MarkVsc(reg);  // LOCAL (PON) agent/opt: MarkVsc
        } else {
            LOG_FIRST(8, "d3d: SetVertexShader with unknown handle %08X", h);
        }
    }
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1Fast, 0) {
    uint32_t reg = a[0];
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16);
    gpu::MarkVsc(reg);  // LOCAL (PON) agent/opt
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1, 0) {
    uint32_t reg = a[0];
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16);
    gpu::MarkVsc(reg);  // LOCAL (PON) agent/opt
    if (reg == 5) PonCamNote(4, 2);  // LOCAL (PON)
    return 0;
}

static void S60CallSite(X86Context& ctx, uint32_t reg, uint32_t src, uint32_t rows);  // LOCAL (PON) agent/split60 diag
HLE_FASTCALL(D3DDevice_SetVertexShaderConstant4, 0) {
    uint32_t reg = a[0], src = a[1];
    S60CallSite(ctx, reg, src, 4);
    for (uint32_t i = 0; i < 4 && reg + i < 192; i++) std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
    gpu::MarkVsc(reg, 4);  // LOCAL (PON) agent/opt
    PonCamNote(reg, 4);  // LOCAL (PON)
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstantNotInlineFast, 1) {
    uint32_t reg = a[0], src = a[1], dwords = a[2];
    S60CallSite(ctx, reg, src, dwords / 4);  // LOCAL (PON) agent/split60 diag
    for (uint32_t i = 0; i < dwords / 4 && reg + i < 192; i++) std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
    gpu::MarkVsc(reg, dwords / 4);  // LOCAL (PON) agent/opt
    PonCamNote(reg, dwords / 4);  // LOCAL (PON)
    return 0;
}

// Vertex program memory: Load writes instructions at a slot, Select runs the program that starts at one
namespace {
constexpr uint32_t kProgramSlots = 136;
constexpr uint32_t kInstructionDwords = 4;
constexpr uint32_t kLastInstruction = 1;  // bit 0 of an instruction's fourth dword
constexpr uint32_t kVertexProgramType = 0x2078;
constexpr uint32_t kInputRegisters = 16;

// guest vertex shader object, the record a handle points at
constexpr uint32_t kShaderInputs = 0x14;  // 16 inputs of {stream, offset, D3DVSDT type, unused}
constexpr uint32_t kShaderInputBytes = 16;
constexpr uint32_t kTypeNone = 0x02;  // D3DVSDT_NONE

std::array<uint32_t, kProgramSlots * kInstructionDwords> g_program_memory{};
std::map<uint64_t, std::shared_ptr<gpu::VertexShader>> g_selected;  // kept alive, the render thread keys by pointer

// bytes of one D3DVSDT element: kind in the low nibble, count in the next
uint32_t ElementBytes(uint32_t type) {
    uint32_t kind = type & 15;
    uint32_t count = (type >> 4) & 15;
    if (kind == 0 || kind == 6) return 4;          // D3DCOLOR, packed 11:11:10
    if (kind == 1 || kind == 5) return 2 * count;  // shorts
    if (kind == 4) return count;                   // bytes
    return 4 * count;                              // floats
}

void StoreProgram(uint32_t slot, const std::vector<uint32_t>& words) {
    if (slot >= kProgramSlots) return;
    size_t room = g_program_memory.size() - slot * kInstructionDwords;
    std::copy_n(words.begin(), std::min(words.size(), room), g_program_memory.begin() + slot * kInstructionDwords);
}

// a {type | count << 16, instructions} function's instructions
std::vector<uint32_t> FunctionWords(uint32_t function) {
    uint32_t count = R32(function) >> 16;
    std::vector<uint32_t> words(count * kInstructionDwords);
    for (uint32_t i = 0; i < words.size(); i++) words[i] = R32(function + 4 + i * 4);
    return words;
}

// the instructions from slot to the last one
std::vector<uint32_t> ProgramAt(uint32_t slot) {
    std::vector<uint32_t> program;
    for (; slot < kProgramSlots; slot++) {
        const uint32_t* insn = &g_program_memory[slot * kInstructionDwords];
        program.insert(program.end(), insn, insn + kInstructionDwords);
        if (insn[3] & kLastInstruction) break;
    }
    return program;
}

// a guest made shader's inputs, as its object holds them
void ApplyGuestInputs(uint32_t handle, gpu::VertexShader& vs) {
    uint32_t inputs = (handle & ~1u) + kShaderInputs;
    for (uint32_t reg = 0; reg < kInputRegisters; reg++) {
        uint32_t entry = inputs + reg * kShaderInputBytes;
        uint32_t stream = R32(entry);
        uint32_t offset = R32(entry + 4);
        uint32_t type = R32(entry + 8);
        if (type == kTypeNone || stream >= vs.stream_stride.size()) continue;
        vs.inputs[reg] = {int(stream), offset, type};
        uint32_t end = offset + ElementBytes(type);
        vs.stream_stride[stream] = std::max(vs.stream_stride[stream], end);
    }
}

// the vertex inputs a selected program reads: a host made shader's, else the guest object's
void ApplyShaderInputs(uint32_t handle, gpu::VertexShader& vs) {
    auto it = g_vs.find(handle);
    if (it == g_vs.end()) {
        ApplyGuestInputs(handle, vs);
        return;
    }
    vs.inputs = it->second->inputs;
    vs.stream_stride = it->second->stream_stride;
}

// one shader object per program and input layout; handle 0 keeps the bound shader's inputs
std::shared_ptr<gpu::VertexShader> SelectedShader(uint32_t handle, uint32_t slot) {
    // LOCAL (PON) agent/opt: the program is hashed where it lies in program memory (contiguous from slot to its last
    // instruction) and copied only for a new shader: this runs per object and was a vector build + free per call
    static const bool opt_off = std::getenv("PON_OPT_OFF") != nullptr;
    if (!opt_off && slot < kProgramSlots) {
        uint32_t end = slot;
        while (end < kProgramSlots && !(g_program_memory[end * kInstructionDwords + 3] & kLastInstruction)) end++;
        if (end == kProgramSlots) end--;  // ran off the end: ProgramAt keeps every slot to the last
        const uint32_t* first = &g_program_memory[slot * kInstructionDwords];
        const size_t words = size_t(end - slot + 1) * kInstructionDwords;
        gpu::VertexShader vs;
        vs.program_type = kVertexProgramType;
        if (handle) {
            ApplyShaderInputs(handle, vs);
        } else {
            vs.inputs = g_state.vs->inputs;
            vs.stream_stride = g_state.vs->stream_stride;
        }
        uint64_t key = gpu::Hash(first, words * 4);
        key = gpu::Hash(vs.inputs.data(), sizeof(vs.inputs), key);
        key = gpu::Hash(vs.stream_stride.data(), sizeof(vs.stream_stride), key);
        auto& kept = g_selected[key];
        if (!kept) {
            vs.program.assign(first, first + words);
            kept = std::make_shared<gpu::VertexShader>(std::move(vs));
        }
        return kept;
    }
    gpu::VertexShader vs;
    vs.program = ProgramAt(slot);
    vs.program_type = kVertexProgramType;
    if (handle) {
        ApplyShaderInputs(handle, vs);
    } else {
        vs.inputs = g_state.vs->inputs;
        vs.stream_stride = g_state.vs->stream_stride;
    }
    uint64_t key = gpu::Hash(vs.program.data(), vs.program.size() * 4);
    key = gpu::Hash(vs.inputs.data(), sizeof(vs.inputs), key);
    key = gpu::Hash(vs.stream_stride.data(), sizeof(vs.stream_stride), key);
    auto& kept = g_selected[key];
    if (!kept) kept = std::make_shared<gpu::VertexShader>(std::move(vs));
    return kept;
}
}  // namespace

// (handle, slot): the program a shader was made with, stored at the slot
HLE_STDCALL(D3DDevice_LoadVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it == g_vs.end()) {
        LOG_FIRST(8, "d3d: LoadVertexShader with unknown handle %08X", a[0]);
        return 0;
    }
    StoreProgram(a[1], it->second->program);
    return 0;
}

// (function, slot)
HLE_STDCALL(D3DDevice_LoadVertexShaderProgram, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    // LOCAL (PON) agent/opt: straight into program memory, no vector per call (same words, same clipping as StoreProgram)
    static const bool opt_off = std::getenv("PON_OPT_OFF") != nullptr;
    if (!opt_off) {
        const uint32_t slot = a[1];
        if (slot >= kProgramSlots) return 0;
        const size_t count = size_t(R32(a[0]) >> 16) * kInstructionDwords;
        const size_t room = g_program_memory.size() - slot * kInstructionDwords;
        const size_t n = std::min(count, room);
        std::memcpy(&g_program_memory[slot * kInstructionDwords], HostPtr(a[0] + 4), n * 4);
        return 0;
    }
    StoreProgram(a[1], FunctionWords(a[0]));
    return 0;
}

// (handle, slot): the program at the slot runs with the handle's inputs; handle 0 only moves the start
HLE_STDCALL(D3DDevice_SelectVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t handle = a[0];
    bool program_bound = (g_state.vs_handle & 1) && g_state.vs;
    if (!handle && !program_bound) {
        LOG_FIRST(8, "d3d: SelectVertexShader at slot %u without a bound vertex shader", a[1]);
        return 0;
    }
    g_state.vs = SelectedShader(handle, a[1]);
    if (handle) g_state.vs_handle = handle;
    return 0;
}
HLE_STDCALL(D3DDevice_SetShaderConstantMode, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_own_constants = a[0] & 0x10;  // D3DSCM_NORESERVEDCONSTANTS
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_CreatePixelShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto ps = std::make_shared<gpu::PixelShader>();
    std::memcpy(ps->def, HostPtr(a[0]), sizeof(ps->def));
    uint32_t rec = mem::AllocSystem(16, 16);
    ps->handle = rec;
    g_ps[rec] = ps;
    W32(a[1], rec);
    return 0;
}

HLE_STDCALL(D3DDevice_DeletePixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_ps.erase(a[0])) mem::FreeSystem(a[0]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.ps = nullptr;
    if (!a[0]) return 0;
    auto it = g_ps.find(a[0]);
    if (it != g_ps.end()) {
        g_state.ps = it->second;
    } else if (XDK_PixelShader_Definition != xdk::kUnknown) {
        // made by library code the title inlined: the object points at its definition, handles are reused
        static std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> made;
        const void* def = HostPtr(R32(a[0] + XDK_PixelShader_Definition));
        auto& ps = made[a[0]];
        if (!ps || std::memcmp(ps->def, def, sizeof(ps->def))) {
            ps = std::make_shared<gpu::PixelShader>();
            ps->handle = a[0];
            std::memcpy(ps->def, def, sizeof(ps->def));
        }
        g_state.ps = ps;
    } else {
        LOG_FIRST(8, "d3d: SetPixelShader with unknown handle %08X", a[0]);
        return 0;
    }
    // the definition loads the combiner state like the XDK pushes it
    const uint32_t* d = g_state.ps->def;
    for (int i = 0; i < 8; i++) {
        SetSimple(gpu::kMPsAlphaInputs + i * 4, d[0 + i]);
        SetSimple(gpu::kMPsConstant0 + i * 4, d[10 + i]);
        SetSimple(gpu::kMPsConstant1 + i * 4, d[18 + i]);
        SetSimple(gpu::kMPsAlphaOutputs + i * 4, d[26 + i]);
        SetSimple(gpu::kMPsRgbInputs + i * 4, d[34 + i]);
        SetSimple(gpu::kMPsRgbOutputs + i * 4, d[45 + i]);
    }
    SetSimple(gpu::kMPsFinalAbcd, d[8]);
    SetSimple(gpu::kMPsFinalEfgh, d[9]);
    SetSimple(gpu::kMPsCompareMode, d[42]);
    SetSimple(gpu::kMPsFinalConstant0, d[43]);
    SetSimple(gpu::kMPsFinalConstant1, d[44]);
    SetSimple(gpu::kMPsCombinerCount, d[53]);
    SetSimple(gpu::kMPsDotMapping, d[55]);
    SetSimple(gpu::kMPsInputTexture, d[56]);
    SetComplex(gpu::kRsPsTextureModes, d[54]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShaderConstant, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t reg = a[0], src = a[1], n = a[2];
    for (uint32_t i = 0; i < n && reg + i < 16; i++) std::memcpy(g_state.psc[reg + i].data(), HostPtr(src + i * 16), 16);
    gpu::ApplyPixelConstants(g_state, reg, n);
    gpu::MarkAllSimple();  // it writes the combiner constants into simple
    return 0;
}

// LOCAL (PON): ultrawide. Path of Neo's HUD, menus and text are drawn from 0..1 screen positions that the vertex shader
// scales by constant register 1 (hardware slot 97) = (frame w, frame h, 0, 0). Past 16:9 that is squeezed into the centre
// 16:9 for one draw. Full width quads (fades, cutscene bars) keep the whole frame.
// LOCAL (PON): an in-engine cutscene draws its letterbox bars as full width 2D quads at the top / bottom edge (positions 0..1
// through c1). Seeing one tells the frame rate code to present at 30 (app::NoteLetterbox): cutscenes tick at 30 and their cuts
// and scripted moves show doubled frames above that. PON_CSLOG=1 logs the thin full width quads seen.
// LOCAL (PON): IMAX mode (gpu::g_imax): a bar is noted first (the 30 fps hold), then not drawn. The scene under it is drawn
// full height already, so the picture fills the frame.
static bool g_pon_skip_draw = false;  // the draw being made is a letterbox bar that IMAX mode leaves out
static bool PonBarCheck(const uint8_t* v, uint32_t used, uint32_t stride) {
    if (used < 3 || used > 8 || stride < 8) return false;
    float c[4];
    std::memcpy(c, g_state.vsc[97].data(), 16);
    const float fw = float(R32(0x2EF24C)), fh = float(R32(0x2EF250));
    // LOCAL (PON) agent/cutcomposite: c1 may also map 0..1 to a letterbox viewport (frame w, 360, 0, 60): its bars lie outside 0..1.
    // The rows are taken in the whole frame. (15:0's first picture after the load, before the game's 16:9 flag reaches the view)
    if (fw < 64.0f || fh < 64.0f || c[0] != fw || c[2] != 0.0f || c[1] <= 0.0f || c[3] < 0.0f || c[1] + c[3] > fh + 0.5f) return false;
    float xl = 1e9f, xh = -1e9f, yl = 1e9f, yh = -1e9f;
    for (uint32_t i = 0; i < used; i++) {
        float p[2];
        std::memcpy(p, v + size_t(i) * stride, 8);
        xl = std::min(xl, p[0]); xh = std::max(xh, p[0]);
        yl = std::min(yl, p[1]); yh = std::max(yh, p[1]);
    }
    if (xl > 0.002f || xh < 0.998f) return false;
    yl = (yl * c[1] + c[3]) / fh, yh = (yh * c[1] + c[3]) / fh;
    const float band = yh - yl;
    if (!(band > 0.03f && band < 0.2f)) return false;
    const bool top = yl <= 0.002f, bottom = yh >= 0.998f;
    static const bool log = std::getenv("PON_CSLOG") != nullptr;
    if (log) LOG_FIRST(40, "d3d: full width band y %.3f..%.3f (%u verts)", yl, yh, used);
    if (!top && !bottom) return false;
    app::NoteLetterbox();
    if (gpu::g_imax) LOG_FIRST(4, "d3d: IMAX mode leaves out a cutscene bar y %.3f..%.3f", yl, yh);
    return true;
}

// LOCAL (PON): films on a screen wider than 16:9 (gpu::g_film_fill). The film files hold the whole picture; the game draws it as a
// 2.35:1 strip in its 16:9 frame, so 3440x1440 showed 2560x1090 with black all around. The strip is zoomed evenly about its
// centre until it fills the width, or the height if that comes first, with at most 2 % cut off. A film drawn over the full
// height (z = 1) keeps its size. True: c1 is set for this draw.
static bool PonFilmFill(const uint8_t* v, uint32_t used, uint32_t stride, float s) {
    static const int env = [] { const char* e = std::getenv("PON_FILM_FILL"); return e && *e ? (*e != '0') : -1; }();
    if (!(env >= 0 ? env != 0 : gpu::g_film_fill) || used < 3 || used > 8 || stride < 8 || app::FilmFreshMs() > 1000) return false;
    gpu::TextureDesc d;
    if (!g_state.textures[0] || !gpu::Describe(g_state.textures[0], d) || d.width != 512 || d.height != 256) return false;
    const uint32_t mem_at = d.data & 0x7FFFFFFFu;
    if (mem_at != app::g_film_tex[0].load() && mem_at != app::g_film_tex[1].load()) return false;
    float c[4];
    std::memcpy(c, g_state.vsc[97].data(), 16);
    const float fw = float(R32(0x2EF24C)), fh = float(R32(0x2EF250));
    if (fw < 64.0f || fh < 64.0f || c[1] != fh || c[3] != 0.0f) return false;
    float xl = 1e9f, xh = -1e9f, yl = 1e9f, yh = -1e9f;
    for (uint32_t i = 0; i < used; i++) {
        float p[2];
        std::memcpy(p, v + size_t(i) * stride, 8);
        xl = std::min(xl, p[0]); xh = std::max(xh, p[0]);
        yl = std::min(yl, p[1]); yh = std::max(yh, p[1]);
    }
    const float band = yh - yl, z = band > 0.1f && band < 0.97f ? std::min(1.0f / s, 1.02f / band) : 1.0f;
    LOG_FIRST(6, "d3d: film drawn at x %.4f..%.4f y %.4f..%.4f, c1 %.1f %.1f %.1f %.1f, zoom %.4f", xl, xh, yl, yh, c[0], c[1], c[2], c[3], z);
    if (xl > 0.002f || xl < -0.05f || xh < 0.998f || xh > 1.05f || z < 1.01f) return false;
    c[0] = fw * s * z;
    c[2] = fw * 0.5f - (xl + xh) * 0.5f * c[0];
    c[1] = fh * z;
    c[3] = fh * 0.5f - (yl + yh) * 0.5f * c[1];
    std::memcpy(g_state.vsc[97].data(), c, 16);
    gpu::MarkVsc(97);
    return true;
}

static bool PonSqueeze2D(const uint8_t* v, uint32_t used, uint32_t stride) {
    g_pon_skip_draw = PonBarCheck(v, used, stride) && gpu::g_imax;
    g_state.hud_both = gpu::g_hud_half == 2;  // LOCAL (PON) agent/coopsweep
    g_state.hud2 = gpu::g_hud_half == 1;  // LOCAL (PON) agent/split60
    if (g_pon_skip_draw) return false;
    float s = (16.0f / 9.0f) / ::etm_present_aspect();
    // LOCAL (PON) agent/split60: under split screen the game's HUD (player 1's) is fitted into player 1's half (it ran across
    // the split line on a 21:9 screen, the user's 3440x1440 report): its box keeps its shape, scaled to the half
    const int split_view = gpu::g_split_view.load(std::memory_order_relaxed);
    const bool split = split_view >= 0 && gpu::g_hud_half != 2;  // 2: subtitles and prompts, once over both halves
    const bool wide = s <= 0.995f;
    // UWP PORT: at 16:9 the 2D pieces are drawn at 3/4 of the width, about the middle: they are made for 4:3
    const bool fit = !wide && !split && ::pon_menu_shape_fix;
    if (fit) s = 0.75f;
    if (!wide && !split && !fit) return false;
    if (wide && !split && PonFilmFill(v, used, stride, s)) return true;
    float c[4];
    std::memcpy(c, g_state.vsc[97].data(), 16);
    // c1 maps 0..1 to pixels: (frame w, frame h, 0, 0), or a narrower centred region (some films: 368, 480, 176, 0)
    const float fw = float(R32(0x2EF24C));
    if (c[1] != float(R32(0x2EF250)) || c[0] < 64.0f || c[2] < 0.0f || c[0] + c[2] > fw + 0.5f || c[3] != 0.0f) return false;
    float lo = 1e9f, hi = -1e9f, ylo = 1e9f, yhi = -1e9f;
    for (uint32_t i = 0; i < used; i++) {
        float x, y;
        std::memcpy(&x, v + size_t(i) * stride, 4);
        std::memcpy(&y, v + size_t(i) * stride + 4, 4);
        lo = std::min(lo, x);
        hi = std::max(hi, x);
        ylo = std::min(ylo, y);
        yhi = std::max(yhi, y);
    }
    // UWP PORT: the aim marker lies on its target in the 3D picture: made round about its own middle, not moved to the screen's
    if (fit && gpu::g_mark_x > -50.0f) {
        c[2] += c[0] * gpu::g_mark_x * (1.0f - s);
        c[0] *= s;
        std::memcpy(g_state.vsc[97].data(), c, 16);
        gpu::MarkVsc(97);
        return true;
    }
    // the game already pillarboxed this draw for the wide frame (its films and the loading screen: c1 = frame * s, centred)
    if (wide && std::fabs(c[0] - fw * s) < 1.5f && std::fabs(c[2] - fw * (1.0f - s) * 0.5f) < 1.5f) {
        if (hi * c[0] + c[2] > 1.2f * fw && lo <= 0.001f) {  // an oversized wallpaper triangle (loading rain): fill the frame
            c[0] = fw;
            c[2] = 0.0f;
            std::memcpy(g_state.vsc[97].data(), c, 16);
            gpu::MarkVsc(97);  // LOCAL (PON) agent/opt
            return true;
        }
        return false;
    }
    // a picture read from a render target that reaches an edge of the frame (the loading screen's rain tiles, 0..1.2 wide,
    // and its glow, an oversized 0..2 triangle) belongs to the whole frame: squeezed, it left a black bar at the left
    {
        gpu::TextureDesc d;
        if (g_state.textures[0] && gpu::Describe(g_state.textures[0], d) && PonIsTargetPicture(d) &&
            (lo * c[0] + c[2] <= 0.002f * fw || hi * c[0] + c[2] >= 0.998f * fw))
            return false;
    }
    if (lo * c[0] + c[2] <= 0.002f * fw && hi * c[0] + c[2] >= 0.998f * fw) {
        // full width: fades and bars stay full, but a picture (a film, 128 or more wide) keeps its shape. Films are decoded
        // into swizzled textures; frame copies and post effects read linear render targets (720x480) and must stay full.
        if (split && gpu::g_hud_own) {  // LOCAL (PON) agent/split60: one player's hit flash / vignette: exactly his half, not both
            const bool tb = gpu::g_split_layout.load(std::memory_order_relaxed) == 1, second = gpu::g_hud_half == 1;
            const float fh = float(R32(0x2EF250));
            if (tb) c[3] = c[3] * 0.5f + (second ? 0.5f * fh : 0.0f), c[1] *= 0.5f;
            else c[2] = c[2] * 0.5f + (second ? 0.5f * fw : 0.0f), c[0] *= 0.5f;
            std::memcpy(g_state.vsc[97].data(), c, 16);
            gpu::MarkVsc(97);
            return true;
        }
        if (fit) return false;  // UWP PORT: films and full screen pictures keep the whole width, no black sides
        gpu::TextureDesc d;
        if (!g_state.textures[0] || !gpu::Describe(g_state.textures[0], d) || d.width < 128 || d.linear) return false;
    }
    // LOCAL (PON) agent/coopsweep: the counter / combo prompt is read in the middle of a fight: as large as in single player (at half size it
    // was a speck). The game draws it around (0.11, 0.83) of the frame; here that point goes into its player's half.
    if (split && gpu::g_hud_prompt) {
        const bool tb = gpu::g_split_layout.load(std::memory_order_relaxed) == 1;
        const float second = gpu::g_hud_half == 1 ? 0.5f : 0.0f, k = tb ? 0.8f : 1.0f, kx = k * std::min(s, 1.0f);
        const float px = tb ? 0.11f : second + 0.1f, py = tb ? second + 0.4f : 0.83f, fh = float(R32(0x2EF250));
        c[2] = c[2] * kx + fw * (px - 0.11f * kx);
        c[0] *= kx;
        c[3] = c[3] * k + fh * (py - 0.83f * k);
        c[1] *= k;
        std::memcpy(g_state.vsc[97].data(), c, 16);
        gpu::MarkVsc(97);
        return true;
    }
    if (split) {
        // the HUD's box as a fraction of the window: wide screens a centred 16:9 box (s of the width), else the whole frame.
        // Side by side: half the width, its height so the box keeps its shape, centred in height; top / bottom: half the height.
        const float ks = std::min(s, 1.0f);
        const bool tb = gpu::g_split_layout.load(std::memory_order_relaxed) == 1;
        const float bw = tb ? 0.5f * ks : 0.5f, bh = tb ? 0.5f : std::min(1.0f, 0.5f / ks);
        const float second = gpu::g_hud_half == 1 ? 0.5f : 0.0f;  // player 2's own HUD, in the second half
        const float x0 = tb ? (1.0f - bw) * 0.5f : second, mid = (ylo + yhi) * 0.5f,
                    // the box is lower than the half: its top part belongs to the top edge, its bottom part to the bottom edge
                    y0 = tb ? second : (1.0f - bh) * (!gpu::g_hud_anchor ? 0.5f : mid < 0.4f ? 0.0f : mid > 0.6f ? 1.0f : 0.5f);
        const float fh = float(R32(0x2EF250));
        c[2] = c[2] * bw + fw * x0;
        c[0] *= bw;
        c[3] = c[3] * bh + fh * y0;
        c[1] *= bh;
        std::memcpy(g_state.vsc[97].data(), c, 16);
        gpu::MarkVsc(97);
        return true;
    }
    c[2] = c[2] * s + fw * (1.0f - s) * 0.5f;
    c[0] *= s;
    std::memcpy(g_state.vsc[97].data(), c, 16);
    gpu::MarkVsc(97);  // LOCAL (PON) agent/opt
    return true;
}

// LOCAL (PON) agent/pace60: every draw goes through here. smooth_60 (src/common/smooth60.cpp) blends the draw's vertex
// constants between the last two logic ticks for the frames in between; src: the vertex data's guest address for an UP draw.
// LOCAL (PON) agent/split60 diag: PON_S60_DRAWDIAG=1: the camera position of every perspective draw (from c-94..c-91), counted per
// step of the split-screen frame (g_pon_s60_phase, set by src/game/split.cpp) and target, logged for 3 presents in a row of
// every 150. "made" = the game's constants, "drawn" = after smooth_60.
int g_pon_s60_phase = 0;
static bool S60Diag() { static const bool on = std::getenv("PON_S60_DRAWDIAG") != nullptr; return on; }
static std::map<std::array<int, 7>, int> g_s60_eyes;
static void S60Note(int drawn) {
    if (!S60Diag()) return;
    const auto &x = g_state.vsc[2], &y = g_state.vsc[3], &z = g_state.vsc[4], &w = g_state.vsc[5];
    if (!(std::fabs(z[0] - w[0]) + std::fabs(z[1] - w[1]) + std::fabs(z[2] - w[2]) < 0.01f && std::fabs(w[0]) + std::fabs(w[2]) > 0.1f)) return;
    const auto det3 = [](float a, float b, float c, float d, float e, float f, float g, float h, float i) { return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g); };
    const float det = det3(x[0], x[1], x[2], y[0], y[1], y[2], w[0], w[1], w[2]);
    if (!(std::fabs(det) > 1e-9f)) return;
    const float ex = -det3(x[3], x[1], x[2], y[3], y[1], y[2], w[3], w[1], w[2]) / det;
    const float ey = -det3(x[0], x[3], x[2], y[0], y[3], y[2], w[0], w[3], w[2]) / det;
    const float ez = -det3(x[0], x[1], x[3], y[0], y[1], y[3], w[0], w[1], w[3]) / det;
    g_s60_eyes[{g_pon_s60_phase, gpu::g_split_view.load(std::memory_order_relaxed), drawn, int(g_state.rt.data), int(std::lround(ex)), int(std::lround(ey)), int(std::lround(ez))}]++;
}
// who loads the camera rows (register 4 and 5) in the draw steps: one guest stack per caller, step and source
static void S60CallSite(X86Context& ctx, uint32_t reg, uint32_t src, uint32_t rows) {
    if (!S60Diag() || reg > 4 || reg + rows < 6 || (g_pon_s60_phase != 7 && g_pon_s60_phase != 3) || gpu::g_split_view.load(std::memory_order_relaxed) < 0) return;
    static std::unordered_set<uint64_t> seen;
    static int n = 0;
    if (n >= 24 || !seen.insert(uint64_t(R32(ctx.esp)) << 32 | uint32_t(g_pon_s60_phase) << 28 | (R32(ctx.esp + 16) & 0xFFFFFF)).second) return;
    n++;
    LOGI("s60call: step %d ret %08X reg %u src %08X rows %u", g_pon_s60_phase, R32(ctx.esp), reg, src, rows);
    kernel::LogGuestStack(ctx, 160);
}
static void S60Swap() {
    if (!S60Diag()) return;
    static uint32_t n = 0;
    if (gpu::g_split_view.load(std::memory_order_relaxed) >= 0 && n++ % 150 < 3)
        for (const auto& [k, c] : g_s60_eyes)
            if (c >= 25) LOGI("s60draw: n %u step %d view %d %s rt %08X eye %d %d %d: %d draws", n, k[0], k[1], k[2] ? "drawn" : "made", unsigned(k[3]), k[4], k[5], k[6], c);
    g_s60_eyes.clear();
}
static void PonDraw(uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices, uint64_t src = 0) {
    // LOCAL (PON) agent/skip: a skipped cutscene is run through under a cover: no draws (PON_SKIP_DRAWS=1: draw them)
    static const bool skip_draws = [] { const char* v = std::getenv("PON_SKIP_DRAWS"); return v && *v == '1'; }();
    if (app::g_skip_turbo.load(std::memory_order_relaxed) && !skip_draws) return;
    S60Note(0);  // LOCAL (PON) agent/split60 diag
    if (!app::SmoothFrameActive()) {
        if (app::PaceLogOn()) app::SmoothNoteDrawn(reinterpret_cast<const float (*)[4]>(g_state.vsc.data()));  // LOCAL (PON) agent/smooth
        g_backend->Draw(g_state, prim, start, count, indices);
        return;
    }
    const uint64_t id[] = {uint64_t(g_state.vs_handle) | uint64_t(g_state.streams[0].stride) << 32, g_state.vs ? g_state.vs->hash : 0,
                           uint64_t(g_state.streams[0].vb) | uint64_t(g_state.streams[1].vb) << 32, src ? src : uint64_t(uintptr_t(indices)),
                           uint64_t(start) | uint64_t(count) << 32, uint64_t(prim) | uint64_t(g_state.rt.data) << 32,
                           uint64_t(g_state.textures[0]) | uint64_t(g_state.index_data) << 32, uint64_t(g_state.base_vertex)};
    uint64_t key = 1469598103934665603ull;
    for (uint64_t v : id) key = (key ^ v) * 1099511628211ull, key ^= key >> 29;
    const int changed = app::SmoothBeforeDraw(reinterpret_cast<float (*)[4]>(g_state.vsc.data()), key);
    // LOCAL (PON) int merge + agent/smooth: agent/opt sends only marked registers and the blend writes vsc unmarked: mark the
    // pieces it changed (PON_SMOOTH_MARKALL=1: all of them, the merge's first fix)
    static const bool mark_all = std::getenv("PON_SMOOTH_MARKALL") != nullptr;
    const uint64_t pieces = changed ? (mark_all ? ~0ull : app::SmoothSavedPieces()) : 0;
    gpu::g_vsc_dirty |= pieces;
    if (app::PaceLogOn()) app::SmoothNoteDrawn(reinterpret_cast<const float (*)[4]>(g_state.vsc.data()));  // LOCAL (PON) agent/smooth: as drawn
    S60Note(1);  // LOCAL (PON) agent/split60 diag
    g_backend->Draw(g_state, prim, start, count, indices);
    if (changed) app::SmoothAfterDraw(reinterpret_cast<float (*)[4]>(g_state.vsc.data())), gpu::g_vsc_dirty |= pieces;  // LOCAL (PON) int merge: restored values must be sent too
}

// drawing
HLE_STDCALL(D3DDevice_DrawVertices, 3) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));  // a visibility test begun since the last draw counts this one
    SyncDeferred();
    if (g_backend) {
        const auto c1 = g_state.vsc[97];  // LOCAL (PON)
        const auto st = g_state.streams[0];
        bool sq = false;
        g_pon_skip_draw = false;
        if (st.vb && st.stride) sq = PonSqueeze2D(static_cast<const uint8_t*>(HostPtr(mem::VirtualFromPhysical(R32(st.vb + 4)))) + size_t(a[1]) * st.stride, a[2], st.stride);
        if (sq) LOG_FIRST(4, "d3d: ultrawide 2D squeeze in DrawVertices (%u verts)", a[2]);  // LOCAL (PON)
        if (!g_pon_skip_draw) PonDraw(a[0], a[1], a[2], nullptr);  // LOCAL (PON) agent/pace60
        if (sq) g_state.vsc[97] = c1, gpu::MarkVsc(97);  // LOCAL (PON) agent/opt: MarkVsc
    }
    return 0;
}

HLE_STDCALL(D3DDevice_DrawIndexedVertices, 3) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    SyncDeferred();
    const uint8_t* indices = a[2] ? static_cast<const uint8_t*>(HostPtr(a[2])) : nullptr;
    if (g_backend) {
        const auto c1 = g_state.vsc[97];  // LOCAL (PON)
        const auto st = g_state.streams[0];
        bool sq = false;
        g_pon_skip_draw = false;
        if (indices && st.vb && st.stride) {
            const uint16_t* ix = reinterpret_cast<const uint16_t*>(indices);
            uint32_t hi = *std::max_element(ix, ix + a[1]) + 1u;
            sq = PonSqueeze2D(static_cast<const uint8_t*>(HostPtr(mem::VirtualFromPhysical(R32(st.vb + 4)))), hi, st.stride);
        }
        if (sq) LOG_FIRST(4, "d3d: ultrawide 2D squeeze in DrawIndexedVertices (%u indices)", a[1]);  // LOCAL (PON)
        if (!g_pon_skip_draw) PonDraw(a[0], 0, a[1], indices);  // LOCAL (PON) agent/pace60
        if (sq) g_state.vsc[97] = c1, gpu::MarkVsc(97);  // LOCAL (PON) agent/opt: MarkVsc
    }
    return 0;
}

// DrawVerticesUP(prim, count, vertices, stride): the vertices are copied to a ring the render thread reads, stream 0
// points there through a vertex buffer header for the draw. A half of the ring is written again once the draws
// that read it are done.
namespace {
constexpr uint32_t kUpRing = 4u << 20, kUpHalf = kUpRing / 2;
uint32_t g_up_ring = 0, g_up_pos = 0, g_up_header = 0, g_up_fence[2] = {};

uint32_t UpVertices(const void* src, uint32_t bytes) {
    if (!g_up_ring) {
        g_up_ring = mem::AllocContiguous(kUpRing, 0, 0xFFFFFFFF, 0x1000);
        g_up_header = mem::AllocSystem(20);
        std::memset(HostPtr(g_up_header), 0, 20);
        W32(g_up_header, 1);  // a vertex buffer, one reference
    }
    bytes = std::min(bytes, kUpHalf);
    uint32_t room = (bytes + 63) & ~63u;
    uint32_t pos = g_up_pos + room > kUpRing ? 0 : g_up_pos;
    uint32_t from = g_up_pos ? (g_up_pos - 1) / kUpHalf : 1, to = (pos + room - 1) / kUpHalf;
    if (to != from) {
        g_up_fence[from] = g_backend->Fence();
        g_backend->WaitFence(g_up_fence[to]);
    }
    std::memcpy(HostPtr(g_up_ring + pos), src, bytes);
    g_up_pos = pos + room;
    W32(g_up_header + 4, mem::PhysicalFromVirtual(g_up_ring + pos));
    return g_up_header;
}

void DrawUp(uint32_t prim, uint32_t count, const void* vertices, uint32_t stride, const uint16_t* indices = nullptr) {
    if (!g_backend || !count || !stride) return;
    SyncDeferred();
    // indexed: count is of indices, the ring takes the vertices up to the highest one
    uint32_t used = indices ? *std::max_element(indices, indices + count) + 1u : count;
    auto stream = g_state.streams[0];
    g_state.streams[0] = {UpVertices(vertices, used * stride), stride};
    const auto c1 = g_state.vsc[97];  // LOCAL (PON)
    const bool squeezed = PonSqueeze2D(static_cast<const uint8_t*>(vertices), used, stride);
    if (!g_pon_skip_draw) PonDraw(prim, 0, count, reinterpret_cast<const uint8_t*>(indices), uint64_t(uintptr_t(vertices)));  // LOCAL (PON) agent/pace60
    if (squeezed) g_state.vsc[97] = c1, gpu::MarkVsc(97);  // LOCAL (PON) agent/opt: MarkVsc
    g_state.streams[0] = stream;
}

// bytes per vertex of the bound format: stream 0 of the FVF or of the shader's declaration
uint32_t VertexBytes() {
    if (g_state.vs_handle & 1) return g_state.vs ? g_state.vs->stream_stride[0] : 0;
    gpu::VertexShader fvf;
    gpu::FvfInputs(g_state.vs_handle, fvf);
    return fvf.stream_stride[0];
}

uint32_t g_push_begin = 0;
}  // namespace

// Begin/End immediate mode. Titles inline Begin and the vertex data calls, so their commands are read from the scratch buffer.
namespace d3d {
namespace {
uint32_t g_im_prim = 0, g_im_mask = 0;  // open primitive, slots it wrote
float g_im_attr[64];                    // 16 slots of x y z w
std::vector<float> g_im_vertices;       // every slot per vertex

// visibility tests: depth passing pixels are counted while enabled, a report gets the count since the clear,
// at a physical address in the first 16 MB
void ApplyVisibilityMethod(uint32_t m, uint32_t v) {
    constexpr uint32_t kReportAddressMask = 0xFFFFFF;
    if (m == gpu::kMCountEnable) SetSimple(gpu::kMCountEnable, v);
    if (!g_backend) return;
    if (m == gpu::kMClearReport) g_backend->ClearReport();
    if (m == gpu::kMGetReport) g_backend->GetReport(mem::VirtualFromPhysical(v & kReportAddressMask));
}

// draws the open primitive: the slots it wrote are FLOAT4 inputs of the bound program, or of the fixed pipeline
void EndPrimitive() {
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per program and slot set, the program kept alive
    static std::map<std::pair<gpu::VertexShader*, uint32_t>, Made> made;
    static std::vector<float> packed;
    uint32_t prim = g_im_prim, count = uint32_t(g_im_vertices.size() / 64), handle = g_state.vs_handle;
    g_im_prim = 0;
    if (!prim || !count) return;
    if (!(handle & 1) && (handle & 0xE) == 4) LOG_FIRST(1, "d3d: pretransformed immediate mode vertices are not supported");
    auto bound = g_state.vs, from = handle & 1 ? bound : nullptr;
    Made& m = made[{from.get(), g_im_mask}];
    if (!m.vs) {
        m.from = from;
        m.vs = std::make_shared<gpu::VertexShader>();
        if (from) {
            m.vs->program = from->program;
            m.vs->program_type = from->program_type;
        }
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) {
                m.vs->inputs[s] = {0, m.vs->stream_stride[0], 0x42};
                m.vs->stream_stride[0] += 16;
            }
    }
    packed.clear();
    for (uint32_t v = 0; v < count; v++)
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) packed.insert(packed.end(), &g_im_vertices[v * 64 + s * 4], &g_im_vertices[v * 64 + s * 4] + 4);
    g_state.vs = m.vs;
    g_state.vs_handle = handle | 1;
    DrawUp(prim, count, packed.data(), m.vs->stream_stride[0]);
    g_state.vs = bound;
    g_state.vs_handle = handle;
}

// a begin/end or vertex data method opens, feeds or draws the immediate primitive; false for any other method
bool ApplyImmediate(uint32_t m, uint32_t v) {
    float f;
    float* a = g_im_attr;
    bool last = true;  // the slot's last component
    std::memcpy(&f, &v, 4);
    if (m == 0x17FC) {  // begin/end, 0 ends
        if (v) {
            g_im_prim = v;
            g_im_mask = 0;
            g_im_vertices.clear();
        } else {
            EndPrimitive();
        }
        return true;
    } else if (m >= 0x1880 && m < 0x1900) {  // 2 floats, z = 0 and w = 1
        a += (m - 0x1880) / 8 * 4;
        last = (m - 0x1880) / 4 & 1;
        a[last] = f;
        a[2] = 0;
        a[3] = 1;
    } else if (m >= 0x1940 && m < 0x1980) {  // 4 bytes
        a += (m - 0x1940) / 4 * 4;
        for (int c = 0; c < 4; c++) a[c] = (v >> c * 8 & 0xFF) / 255.0f;
    } else if (m >= 0x1A00 && m < 0x1B00) {  // 4 floats
        a += (m - 0x1A00) / 16 * 4;
        last = ((m - 0x1A00) / 4 & 3) == 3;
        a[(m - 0x1A00) / 4 & 3] = f;
    } else if (m >= 0x1500 && m < 0x150C) {  // position, 3 floats and w = 1
        last = m == 0x1508;
        a[(m - 0x1500) / 4] = f;
        a[3] = 1;
    } else if (m >= 0x1518 && m < 0x1528) {  // position, 4 floats
        last = m == 0x1524;
        a[(m - 0x1518) / 4] = f;
    } else {
        return false;
    }
    if (!g_im_prim) return true;
    g_im_mask |= 1u << (a - g_im_attr) / 4;
    if (a == g_im_attr && last) g_im_vertices.insert(g_im_vertices.end(), g_im_attr, g_im_attr + 64);
    return true;
}

// Vertex constants a title pushes itself (007 does a skinned mesh's ambient and material colour so): a load
// register, then four dwords per register from it on
constexpr uint32_t kConstantLoad = 0x1EA4;
constexpr uint32_t kConstantData = 0x0B80;
constexpr uint32_t kConstantDataEnd = 0x0C00;
constexpr uint32_t kConstantRegisters = 192;
uint32_t g_constant_register = 0;
uint32_t g_constant_component = 0;

// a constant load or data method updates the vertex constants; false for any other method
bool ApplyConstant(uint32_t m, uint32_t v) {
    if (m == kConstantLoad) {
        g_constant_register = v;
        g_constant_component = 0;
        return true;
    }
    if (m < kConstantData || m >= kConstantDataEnd) return false;
    if (g_constant_register < kConstantRegisters) {
        std::memcpy(&g_state.vsc[g_constant_register][g_constant_component], &v, 4);
        gpu::MarkVsc(g_constant_register);  // LOCAL (PON) agent/opt
    }
    if (++g_constant_component == 4) {
        g_constant_component = 0;
        g_constant_register++;
    }
    return true;
}

// LOCAL (PON): PON_PUSHLOG=1 lists every hardware method the title pushes itself that this layer does not apply:
// method, count, last value and the guest return address of the call that read it (g_walk_site)
struct PushSeen {
    uint64_t count = 0;
    uint32_t last = 0, site = 0;
    std::unordered_set<uint32_t> values;
};
std::map<uint32_t, PushSeen> g_push_seen;
bool PushLog() {
    static const bool on = std::getenv("PON_PUSHLOG") != nullptr;
    return on;
}
void NotePushed(uint32_t m, uint32_t v) {
    PushSeen& s = g_push_seen[m];
    if (!s.count) LOGI("pushlog: new method %04X value %08X site %08X", m, v, g_walk_site);
    s.count++;
    s.last = v;
    s.site = g_walk_site;
    if (s.values.size() < 64) s.values.insert(v);
}
uint64_t g_push_walked = 0;  // method values read by Walk
void PushLogSummary(uint32_t swaps) {
    if (!PushLog() || swaps % 300 != 0) return;
    LOGI("pushlog: %llu values walked so far", (unsigned long long)g_push_walked);
    LOGI("pushlog: summary at swap %u, %zu methods", swaps, g_push_seen.size());
    for (auto& [m, s] : g_push_seen)
        LOGI("pushlog:   %04X count %llu values %zu last %08X site %08X", m, (unsigned long long)s.count, s.values.size(),
             s.last, s.site);
}

// reads the commands pushed since the last call: vertex data between a begin and an end is drawn, visibility tests
// are run, constants are stored, the rest is skipped
void Walk(uint32_t end) {
    if (!g_walk || end < g_walk || end > g_scratch_push + g_scratch_size) return;
    for (uint32_t p = g_walk; p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) {  // anything but a method header
            if (PushLog()) LOG_FIRST(16, "pushlog: walk stops at %08X site %08X, %u bytes left", head, g_walk_site, end - p);
            break;
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4;
            uint32_t v = R32(p);
            g_push_walked++;
            ApplyVisibilityMethod(m, v);
            bool used = m == gpu::kMCountEnable || m == gpu::kMClearReport || m == gpu::kMGetReport;
            if (ApplyConstant(m, v)) used = true;
            else if (ApplyImmediate(m, v)) used = true;
            if (!used && PushLog()) NotePushed(m, v);
        }
    }
    g_walk = end;
}
}  // namespace
}  // namespace d3d

HLE_STDCALL(D3DDevice_DrawVerticesUP, 4) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[2]), a[3]);
    return 0;
}
// (prim, index count, 16 bit indices, vertices, stride)
HLE_STDCALL(D3DDevice_DrawIndexedVerticesUP, 5) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[3]), a[4], static_cast<const uint16_t*>(HostPtr(a[2])));
    return 0;
}

// BeginPush(dwords) hands out room for raw hardware commands, EndPush(end) runs what the title wrote there:
// a primitive between two begin/end writes with its vertices inline or as vertex data, other methods as simple states.
HLE_STDCALL(D3DDevice_BeginPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_push_begin = ScratchPush(a[0] * 4);
    return g_push_begin;
}

// a primitive whose vertices came as an inline array, in the bound vertex format
static void DrawInline(uint32_t prim, const std::vector<uint32_t>& vertices) {
    if (vertices.empty()) return;
    uint32_t stride = VertexBytes();
    uint32_t bytes = uint32_t(vertices.size()) * 4;
    if (stride && bytes % stride == 0) DrawUp(prim, bytes / stride, vertices.data(), stride);
    else LOG_FIRST(8, "d3d: EndPush primitive %u dropped, %u bytes of vertices of %u", prim, bytes, stride);
}

static void RunCommands(uint32_t begin, uint32_t end) {
    constexpr uint32_t kBeginEnd = 0x17FC, kInlineArray = 0x1818;
    // vertex array offsets and formats, then index elements and draw arrays up to the inline array
    constexpr uint32_t kArrayOffsets = 0x1720, kArrayFormatsEnd = 0x17A0, kArrayDraws = 0x1800;
    static std::vector<uint32_t> vertices;
    uint32_t prim = 0;
    for (uint32_t p = begin; begin && p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) {  // anything but a method header
            LOG_FIRST(8, "d3d: pushed commands stop at %08X, %u bytes before the end", head, end - p);
            break;
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4, v = R32(p);
            ApplyVisibilityMethod(m, v);
            if (m == kInlineArray) {
                if (prim) vertices.push_back(v);
            } else if (m == kBeginEnd) {
                if (!v && prim) DrawInline(prim, vertices);
                prim = v;
                vertices.clear();
                ApplyImmediate(m, v);
            } else if ((m >= kArrayOffsets && m < kArrayFormatsEnd) || (m >= kArrayDraws && m < kInlineArray)) {
                LOG_FIRST(16, "d3d: pushed commands draw from vertex arrays (method %04X), which is not run", m);
            } else if (!ApplyConstant(m, v) && !ApplyImmediate(m, v) && m >> 2 < g_state.simple.size()) {
                SetSimple(m, v);
            }
        }
    }
}

HLE_STDCALL(D3DDevice_EndPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    RunCommands(g_push_begin, a[0]);
    g_push_begin = 0;
    ScratchPush();
    return a[0];
}

// (push buffer, fixup): its commands run as EndPush runs a title's, after the ones pushed before it. D3DPushBuffer is
// Common, Data, Lock, Size; the library runs Size less its last dword.
HLE_STDCALL(D3DDevice_RunPushBuffer, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t data = R32(a[0] + 4), size = R32(a[0] + 12);
    LOG_FIRST(8, "d3d: RunPushBuffer %08X, %u bytes, first command %08X", data, size, size ? R32(data) : 0);
    if (a[1]) LOG_FIRST(1, "d3d: RunPushBuffer fixups are not applied");
    Walk(Dev(kDevPush));
    if (size >= 4) RunCommands(data, data + size - 4);
    return 0;
}

// frame buffer compression tiles are the console's memory controller's business
HLE_STDCALL(D3DDevice_SetTile, 2) { return 0; }

// D3DTILE: flags, memory, size, pitch, z start tag, z offset
constexpr uint32_t kTileMemory = 4;
constexpr uint32_t kTileSize = 8;
constexpr uint32_t kTilePitch = 12;
constexpr uint32_t kTileBytes = 24;
// tiles the library's CreateDevice sets
constexpr uint32_t kBackBufferTile = 0;
constexpr uint32_t kDepthTile = 1;
// surface header fields
constexpr uint32_t kSurfaceData = 4;
constexpr uint32_t kSurfaceSize = 16;

// (index, tile): the frame buffer memory a title wraps in its own textures, as 007 does for a depth texture
HLE_STDCALL(D3DDevice_GetTile, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t tile = a[1];
    std::memset(HostPtr(tile), 0, kTileBytes);
    uint32_t surface = 0;
    if (a[0] == kBackBufferTile) surface = g_buffers[1];
    if (a[0] == kDepthTile) surface = g_depth;
    if (!surface) return 0;
    uint32_t size = R32(surface + kSurfaceSize);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64;
    uint32_t height = (size >> 12 & 0xFFF) + 1;
    W32(tile + kTileMemory, mem::VirtualFromPhysical(R32(surface + kSurfaceData)));
    W32(tile + kTileSize, pitch * height);
    W32(tile + kTilePitch, pitch);
    return 0;
}

// the library's Begin pushes the start of the primitive, here it is opened
HLE_STDCALL(D3DDevice_Begin, 1) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    g_im_prim = a[0];
    g_im_mask = 0;
    g_im_vertices.clear();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) | 0x800);
    return 0;
}
// the library's End pushes the end of the primitive, here it is drawn
HLE_STDCALL(D3DDevice_End, 0) {
    g_walk_site = R32(ctx.esp);  // LOCAL (PON)
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    EndPrimitive();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) & ~0x1800u);
    return 0;
}
