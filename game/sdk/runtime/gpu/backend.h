#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>  // LOCAL (PON)
#include <vector>  // LOCAL (PON)

#include "app/app.h"
#include "gpu/state.h"

namespace gpu {

// D3DCLEAR flags as the XDK defines them
enum : uint32_t {
    kClearTarget = 0xF0,  // ARGB channels
    kClearZ = 0x01,
    kClearStencil = 0x02,
};

// LOCAL (PON): the storm (gpu/storm_hlsl.h): the level the game is in (level * 256 + section, -1 none; set by the game's code
// every frame end) and the scene's camera, the level geometry's own matrix (render_thread.cpp StormCamera)
inline std::atomic<int> g_pon_level{-1};
struct StormCam {
    float m[4][4] = {};  // rows x, y, z, w
    float vp[2][4] = {}; // c-96, c-95
};
// LOCAL (ETM): the built-in post effects wanted this frame
struct Effects {
    bool fxaa = false;
    uint32_t grade = 0;                // app::ColourGrade
    uint32_t sharpen = 0, bloom = 0;   // 0 to 100
    uint32_t ao = 0;                   // LOCAL (ETM): ambient occlusion, 0 to 100
    uint32_t shafts = 0;               // LOCAL (PON): light shafts strength 0 to 100, 0 off (screen space)
    bool beams = false;                // LOCAL (PON): beams from the light panels (strength from shafts_strength)
    uint32_t beam_strength = 0;        // LOCAL (PON)
    uint32_t haze = 0;                 // LOCAL (PON): depth haze strength 0 to 100, 0 off (research\fx_audit.md)
    bool weather = false;              // LOCAL (PON): wet look and lightning kick (the Weather setting, masked by the master switch)
    Surface zs;                        // the scene's depth buffer, for ao and the light shafts
    bool storm = false;  // LOCAL (PON): cam below is filled, the storm may draw
    StormCam cam;
    bool Any() const { return fxaa || grade || sharpen || bloom || ao || shafts || beams || haze || weather; }
};

// LOCAL (PON): camera motion vectors (research/dlss_plan.md stage A, upscale_inputs.h). Decided on the title's thread at the
// end of the 3D scene (render_thread.cpp SceneEndAfter), drawn by the backend before the HUD. The matrices are one static
// draw's world-view-projection (vertex constants c-94..c-91, rows x, y, z, w) this real frame and the last real frame; the
// same draw in both, so its world matrix cancels out and only the camera's motion is left. vp/pvp: c-96 and c-95, the
// shader's own viewport (guest pixel = c-96.xy * (x / w) + c-95.xy; the w buffer holds c-96.w * w).
struct SceneMotionArgs {
    enum Flags : uint32_t {
        kReal = 1u << 0,      // a frame the game's logic advanced (otherwise a redraw: only the debug view is drawn)
        kHavePrev = 1u << 1,  // pm/pvp are the same draw last real frame
        kReset = 1u << 2,     // camera cut, level load, pause exit, first frame: history must be dropped
        kCutscene = 1u << 3,
    };
    uint32_t flags = 0;
    float m[4][4] = {}, pm[4][4] = {};
    float vp[2][4] = {}, pvp[2][4] = {};
    uint64_t frame_index = 0;  // real frames so far
    double frame_ms = 0;       // since the last real frame
};
// LOCAL (PON): the motion pass runs once something asks for the upscale inputs (gpu::CurrentUpscaleInputs) or PON_MV,
// PON_MVDEBUG, PON_MVDUMP is set. Any thread.
bool UpscaleInputsWanted();
struct UpscaleInputs;
void PublishUpscaleInputs(const UpscaleInputs* in);  // LOCAL (PON): what CurrentUpscaleInputs returns, null between real frames
void UpscaleJitter(float& x, float& y);              // LOCAL (PON): SetUpscaleJitter's last offset (render pixels)
inline std::atomic<bool> g_mv_debug{false};  // LOCAL (PON): Ctrl+F8 / PON_MVDEBUG=1: motion shown in colour over the scene
struct SceneUpscaleArgs;
bool CallSceneUpscaler(const SceneUpscaleArgs& a);  // LOCAL (PON) agent/hud: false when none is set or it declined
bool HaveSceneUpscaler();                           // LOCAL (PON) agent/hud

class Backend {
public:
    virtual ~Backend() = default;
    // the title's back buffer size, the output window may differ
    virtual bool Init(uint32_t width, uint32_t height) = 0;
    // rects: count D3DRECTs (4 x int32), null for the whole viewport
    virtual void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                       uint32_t stencil) = 0;
    // indices: the title's 16 bit indices, null for non indexed draws, then start is the first vertex
    virtual void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) = 0;
    // src_kx, src_ky: the source's guest pixels per pixel of its image, above 1 where the console's frame buffer is
    // multisampled or drawn scaled down
    virtual void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects_va,
                      uint32_t dst_points_va, float src_kx, float src_ky) = 0;
    virtual void Present(const Surface& front) = 0;
    // LOCAL (ETM): blur the frame drawn so far by the camera's turn, in fractions of the picture; default none
    virtual void MotionBlur(const Surface& /*rt*/, float /*dx*/, float /*dy*/) {}
    // LOCAL (ETM): post effects over the frame drawn so far, the HUD not yet on it; default none
    virtual void PostEffects(const Surface& /*rt*/, const Effects& /*fx*/) {}
    // LOCAL (PON): camera motion vectors and the upscale inputs of the scene in rt (depth zs), the HUD not yet on it
    virtual void SceneMotion(const Surface& /*rt*/, const Surface& /*zs*/, const SceneMotionArgs& /*m*/) {}
    // LOCAL (PON): split screen (src/game/split.cpp): rt holds view's picture (0 player 1, 1 player 2): keep a copy of it,
    // then draw both views' latest pictures into rt: layout 0 left / right, 1 top / bottom, each half the middle half of
    // its picture. Default none.
    virtual void SplitMark(int /*view*/, int /*layout*/, const Surface& /*rt*/) {}
    // the CPU is about to touch this resource's memory: write GPU results back first
    virtual void Sync(uint32_t data_va, uint32_t size) = 0;
    // a lock that does not wait for the GPU (NOOVERWRITE): a result a frame or two old is what the console gives too
    virtual void SyncLate(uint32_t data_va) = 0;
    // SyncLate in two for the render thread: DeliverLate (any thread) writes the newest finished copy to guest memory,
    // false when there is none recent; RecordLate (in order with the draws) starts a copy for a later lock
    virtual bool DeliverLate(uint32_t) { return false; }
    virtual void RecordLate(uint32_t) {}
    virtual void Flush() = 0;
    virtual void SetGamma(const uint8_t* ramp /*3 x 256*/) = 0;
    // visibility tests: draws count passing pixels while simple[kMCountEnable / 4] is set, ClearReport zeroes the
    // count, GetReport writes it to a 16 byte report once the GPU is past those draws; without them it stays pending
    virtual void ClearReport() {}
    virtual void GetReport(uint32_t /*report*/) {}

    // the XDK's fences and busy checks against the render thread; a backend that draws at once is never behind
    virtual uint32_t Fence() { return ++fence_; }
    virtual bool FencePending(uint32_t) { return false; }
    virtual void WaitFence(uint32_t) {}
    virtual bool Busy(uint32_t /*resource*/) { return false; }
    virtual void WaitResource(uint32_t /*resource*/) {}
    // until the GPU has drawn present number n, counted from 0; any thread
    virtual void WaitGpuFrame(uint64_t /*n*/) {}
    // the GPU was removed, hung or reset: nothing drawn shows again; any thread
    virtual bool Lost() { return false; }

private:
    uint32_t fence_ = 0;
};

std::unique_ptr<Backend> CreateBackend();  // Direct3D 12
std::unique_ptr<Backend> CreateD3D11Backend();
std::unique_ptr<Backend> CreateVulkanBackend();
// a feature level 11_0 device on the hardware adapter the Direct3D 12 renderer uses
bool D3D12Supported();
// a Vulkan 1.3 device with what the Vulkan renderer needs
bool VulkanSupported();
// the renderer a setting gets: always Direct3D 12 with an extension, which is written for it
app::Renderer Renderer(app::Renderer setting);
std::unique_ptr<Backend> CreateRenderer(app::Renderer setting);  // Renderer(setting)'s backend
// the same backend driven from a thread of its own: calls return once recorded
std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner);
// as above; a present that finds the setting naming another renderer swaps inner for it, and one that fails to
// start or loses the GPU gives way to the first of the others that starts. renderer: inner's
std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner, app::Renderer renderer);

// perf diagnostic: the title's thread recording for the render thread, and waiting on it
inline std::atomic<uint64_t> g_perf_capture_ns{0}, g_perf_wait_ns{0}, g_perf_waits{0};
inline std::atomic<uint64_t> g_perf_wait_kind_ns[6];  // read-back, resource, fence, flush, copy, next frame
inline std::atomic<uint64_t> g_perf_sync_late{0}, g_perf_sync_block{0};  // read-backs the title waited for, by cause

// F3: save the next frame, every draw and target, under diag::CaptureDir
inline std::atomic<bool> g_capture{false};
inline std::atomic<bool> g_capture_next_present{false};  // LOCAL (PON): set on the title's thread, taken by its next Present (netplay shots)
inline std::atomic<int> g_burst{0};  // LOCAL (PON) diagnosis: presents left to save (PON_BURST)

// LOCAL (PON): depth of field strength, settings.toml depth_of_field (0 off, 1 light, 2 original, 3 strong); PON_DOF wins
inline uint32_t g_dof = 0;  // LOCAL (PON): off by default, cutscenes sharp (1 light, 2 original, 3 strong)
// LOCAL (PON): IMAX mode, settings.toml imax_mode: the in-engine cutscenes' letterbox bars are not drawn (xdk/d3d8.cpp
// PonBarCheck), so the scene fills the frame. PON_IMAX=0/1 wins for tests.
// LOCAL (PON): settings.toml film_fill: on a screen wider than 16:9 a widescreen film is zoomed evenly to fill it (xdk/d3d8.cpp
// PonFilmFill); off: it keeps the game's size, black on all four sides. PON_FILM_FILL=0/1 wins for tests.
inline bool g_film_fill = true;
// LOCAL (PON): settings.toml hd_movies: hd_movies\<film>.mp4 beside the exe is shown instead of the disc's picture (gpu/film_hd.h)
inline bool g_hd_movies = true;
inline bool g_imax = true;  // LOCAL (PON): the user's call: IMAX mode is the default (settings.toml imax_mode still overrides)
// LOCAL (PON): the remaster master switch (F6, H menu row, launcher "Remaster effects" = its starting state). It only masks
// the effect settings where they are read, never changes them. Any thread writes it; the title's thread takes it once per
// frame at Present (render_thread.cpp), so a flip lands between two frames. IMAX, HD textures, render scale, frame rate
// and frame generation do not follow it.
inline std::atomic<bool> g_remaster{true};
// LOCAL (PON): which remaster effects may run, one bit each (PON_FX_PAIRS tests pick single effects; all in normal play)
enum FxBit : uint32_t {
    kFxAa = 1u << 0, kFxGrade = 1u << 1, kFxSharpen = 1u << 2, kFxBloom = 1u << 3, kFxAo = 1u << 4, kFxShafts = 1u << 5,
    kFxBeams = 1u << 6, kFxHaze = 1u << 7, kFxBlur = 1u << 8, kFxDof = 1u << 9, kFxSoft = 1u << 10,
    kFxWeather = 1u << 11,  // LOCAL (PON): rain, snow, lightning (bit 10 is the soft particles')
    kFxAll = 0xFFFFFFFFu,
};
// LOCAL (PON): the Weather setting (settings.toml weather): 0 Original, 1 Remastered (denser rain and snow, a wet look in
// the rain levels, a bloom kick with the lightning). Masked by the master switch and kFxWeather.
inline uint32_t g_weather = 1;  // LOCAL (PON): on by default (the user, 2026-12-26)
#ifdef PON_UWP
inline uint32_t g_lighting = 1;  // UWP PORT: 0 Original, 1 PS2 mood, 2 In between, 3 Soft (settings key lighting, pass_hlsl.h)
#else
inline uint32_t g_lighting = 0;
#endif
inline std::atomic<uint32_t> g_fx_allow{kFxAll};
// LOCAL (PON): soft particles (settings.toml soft_particles): smoke, steam, fog, rain, splash and glow cards fade out where they
// meet geometry. Masked by the remaster switch (kFxSoft in g_fx_frame). research\fx_change_plan.md M1/M2
inline bool g_soft_particles = true;
// LOCAL (PON): the effect bits of the frame being drawn, as the render thread has them (Op::FxMaster, in stream order):
// draw-time effects read this, never g_remaster. 0 = the original look.
inline std::atomic<uint32_t> g_fx_frame{kFxAll};
// LOCAL (PON): split screen (src/game/split.cpp sets them each frame, title's thread): the view this frame is drawn for
// (-1 off, 0 player 1, 1 player 2) and the layout (0 left / right, 1 top / bottom). Frame generation stays off while on.
inline std::atomic<int> g_split_view{-1};
// LOCAL (PON) agent/split60: split screen draws BOTH views every frame (src/game/split.cpp): player 2's view is queued and
// drawn first (g_split_view 1), then player 1's (0), one present. smooth_60 keeps one record set per view.
inline std::atomic<bool> g_split_two_pass{false};
inline std::atomic<uint64_t> g_title_draws{0};  // LOCAL (PON) agent/split60: the title's draw calls so far (render_thread Draw), for logs
inline std::atomic<uint32_t> g_split_layout{0};
// LOCAL (PON) agent/split60: where the 2D overlay being drawn belongs under split screen (coop.cpp, per overlay file; title thread):
// 0 = player 1's half (also everything not drawn by the overlay loop), 1 = player 2's half, 2 = the whole picture (subtitles, prompts)
inline bool g_hud_own = false;  // LOCAL (PON) agent/split60: the 2D draw belongs to ONE player's HUD: its full screen layers (the red of a hit) stay in his half
inline int g_hud_half = 0;
inline float g_mark_x = -100.0f;  // UWP PORT: the 2D draw is the aim marker: its middle, 0..1 of the width (below -50: not the marker)
inline bool g_hud_prompt = false;  // LOCAL (PON) agent/coopsweep: the counter / combo prompt: normal size inside its player's half
inline bool g_hud_anchor = false;  // side by side: pieces near the top or bottom go to the top or bottom of the half (not the reticle)
// LOCAL (PON): the depth of field the draws use: the setting, or the game's own (2) when the remaster is off. Render thread.
inline uint32_t EffectiveDof() { return (g_fx_frame.load(std::memory_order_relaxed) & kFxDof) ? g_dof : 2u; }
// LOCAL (PON): launcher art (gpu/art_jpeg.cpp): BGRA rows written as launcher_art\<stem>.jpg beside the exe, on a thread
// out_w: the width it is shown at (the game draws 4:3-shaped targets that the window stretches)
void WriteArtJpeg(std::string stem, std::vector<uint8_t> px, uint32_t w, uint32_t h, uint32_t out_w);
bool PvDiff(const std::string& a, const std::string& b, double& share, double& mean, double& fx, double& fy);  // LOCAL (PON): previews, art_jpeg.cpp

}  // namespace gpu
