// The title's Direct3D 8 calls drawn with Direct3D 12
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "gpu_timer.h"  // LOCAL (PON, agent perf): PON_GPU_TIME=1
#include <bit>
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <functional>  // LOCAL (PON)
#include <string_view>  // LOCAL (PON)
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>  // LOCAL (PON) agent/pso
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <map>  // LOCAL (PON) cutscene: FilmPace
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui.h>
#include <backends/imgui_impl_dx12.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "app/pace_stats.h"  // LOCAL (ETM)
#include "core/diag.h"
#include "core/log.h"
#include "kernel/disc.h"    // LOCAL (PON) agent/shaders: the shader prep reads the player's game files
#include "kernel/kernel.h"  // LOCAL (PON) agent/shaders: GameDir
#include "gpu/film_hd.h"  // LOCAL (PON)
#include "gpu/framegen.h"  // LOCAL (ETM)
#include "gpu/streamline.h"  // LOCAL (PON)
#include "gpu/objmv.h"  // LOCAL (PON)
#include "gpu/fsr_backend.h"  // LOCAL (PON)
#include "gpu/upscale_inputs.h"  // LOCAL (PON)
#include "gpu/backend.h"
#include "gpu/backend_common.h"
#include "gpu/ext.h"
#include "gpu/pass_hlsl.h"
#include "gpu/storm_hlsl.h"  // LOCAL (PON)
#include "gpu/shaders.h"
#include "gpu/soft_classes.h"  // LOCAL (PON)
#include "gpu/texture.h"
#include "gpu/pad_glyphs.h"  // LOCAL (PON)
#include "gpu/texturedumper.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"

#ifdef PON_UWP
#include "uwp.h"  // UWP PORT
#endif
// UWP PORT: older Windows SDKs (10.0.19041) lack this name. After every include, so newer SDKs' own enum is left alone
#define D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE D3D12_RESOURCE_STATES(0xC0)

using Microsoft::WRL::ComPtr;

float etm_present_aspect();  // LOCAL (ETM): src/game/ultrawide.cpp
namespace gpu { extern std::atomic<uint32_t> g_scene_faults[5]; }  // LOCAL (PON) agent/flicker: uncapped counts for scene checks (src/game/rimplay.cpp)
bool etm_present_fill();
bool etm_present_film(float* uv, float& aspect);

namespace gpu {

namespace {

constexpr int kFrames = 3;
constexpr uint64_t kStaleFrames = 8;  // frames a target may go unused and still be read back
constexpr uint64_t kUploadSize = 64ull << 20;
// a draw starting with less than this left in the frame's ring waits for the GPU and starts the ring over
constexpr uint64_t kUploadReserve = 8ull << 20;
constexpr uint32_t kSrvCount = 3 * 32768;
constexpr uint32_t kSamplerCount = 2048;
constexpr uint32_t kRtvCount = 1024;
constexpr uint32_t kDsvCount = 256;
constexpr uint32_t kQueries = 8192;  // occlusion queries in flight, several frames of counted draws
constexpr uint32_t kNoQuery = ~0u;

// LOCAL (ETM): the shader disk cache (Compile) and the pipeline pre-warm share shadercache\ next to the exe.
// ETM_SHADER_CACHE=0 turns both off, ETM_PSO_PREWARM=0 only the pre-warm.
bool ShaderDiskCache() {
    static const bool on = [] {
        const char* v = std::getenv("ETM_SHADER_CACHE");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}
bool PsoPrewarm() {
    static const bool on = [] {
        const char* v = std::getenv("ETM_PSO_PREWARM");
        return ShaderDiskCache() && (!v || std::strcmp(v, "0") != 0);
    }();
    return on;
}
const std::filesystem::path& ShaderCacheDir() {
    // LOCAL (PON) agent/shaders: PON_SHADER_CACHE_DIR = another folder (agent test runs, never the player's cache)
    static const std::filesystem::path dir = [] {
        const char* v = std::getenv("PON_SHADER_CACHE_DIR");
        return v && *v ? std::filesystem::u8path(v) : app::ExeDir() / "shadercache";
    }();
    return dir;
}
// LOCAL (PON) agent/shaders: the first-start prep's progress, for the on-screen line (RenderUi)
std::atomic<uint32_t> g_prep_done{0}, g_prep_total{0};
std::atomic<bool> g_prep_running{false};
constexpr uint32_t kRecipeVs = 0x31525356u;  // "VSR1"
constexpr uint32_t kRecipePs = 0x31525350u;  // "PSR1"
constexpr uint32_t kShipMagic = 0x4D4E4F50u;  // "PONM"
constexpr uint32_t kShipVersion = 1;
enum : uint32_t { kRecipeProg = 1, kRecipeQuad = 2, kRecipePre = 8 };
struct VsRecipeHead {
    uint32_t tag;
    uint32_t flags;
    uint64_t hash;       // Compile's hash of the source
    uint64_t decode;
    uint64_t prog_hash;  // EnsureProgramHash of the microcode, 0 for fixed function
    FixedKey fk;
    uint32_t regs;
    uint32_t words;      // microcode dwords that follow (recipes.bin only; the shipped file has chunks instead)
};
// the vertex shader's source exactly as EnsureVertexShader makes it
std::string RecipeVertexHlsl(uint32_t flags, const std::vector<uint32_t>& words, uint32_t regs, uint64_t decode,
                             const FixedKey& fk) {
    std::string src = (flags & kRecipeProg) ? VertexProgramHlsl(words, uint16_t(regs), decode)
                                            : FixedVertexHlsl(uint16_t(regs), (flags & kRecipePre) != 0, decode, fk);
    src = ReversedDepthHlsl(std::move(src));
    return (flags & kRecipeQuad) ? QuadHlsl(std::move(src)) : src;
}
uint64_t CompileHash(const std::string& src, const char* entry, const char* profile) {
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    return Hash(src.data(), src.size(), entry_seed);
}
// LOCAL (ETM): pso_manifest.bin: header, then one record per pipeline a run made: its key and the cache files of its
// two shaders. Read at boot, made again on a background thread before the title asks for them.
constexpr uint32_t kManifestMagic = 0x504D5445u;  // "ETMP"
constexpr uint32_t kManifestVersion = 1;
constexpr size_t kManifestMax = 8192;  // records; a larger file is started over
struct ManifestRecord {
    PsoKey key;
    char vs[32];
    char ps[32];
};

D3D12_BLEND Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 0x300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 0x301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 0x302: return D3D12_BLEND_SRC_ALPHA;
        case 0x303: return D3D12_BLEND_INV_SRC_ALPHA;
        case 0x304: return D3D12_BLEND_DEST_ALPHA;
        case 0x305: return D3D12_BLEND_INV_DEST_ALPHA;
        case kBlendDestColor: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 0x307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 0x308: return D3D12_BLEND_SRC_ALPHA_SAT;
        case 0x8001: case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
        case 0x8002: case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
        default: return D3D12_BLEND_ONE;
    }
}

// D3DBLENDOP, GL values
D3D12_BLEND_OP BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
        case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
        case 0x8007: return D3D12_BLEND_OP_MIN;
        case 0x8008: return D3D12_BLEND_OP_MAX;
        default: return D3D12_BLEND_OP_ADD;
    }
}

D3D12_COMPARISON_FUNC Cmp(uint32_t v) { return D3D12_COMPARISON_FUNC(CmpFunc(v)); }

// D3DSTENCILOP, GL values
D3D12_STENCIL_OP StencilOp(uint32_t v) {
    switch (v) {
        case 0: return D3D12_STENCIL_OP_ZERO;
        case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
        case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
        case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
        case 0x150A: return D3D12_STENCIL_OP_INVERT;
        case 0x8507: return D3D12_STENCIL_OP_INCR;
        case 0x8508: return D3D12_STENCIL_OP_DECR;
        default: return D3D12_STENCIL_OP_KEEP;
    }
}

// D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 clamp to edge
D3D12_TEXTURE_ADDRESS_MODE Address(uint32_t v) {
    switch (v) {
        case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
}

// rows of a texture upload start D3D12_TEXTURE_DATA_PITCH_ALIGNMENT apart
uint32_t UploadPitch(uint32_t row_bytes) { return (row_bytes + 255) & ~255u; }

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes) {
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return bd;
}

// one level, one sample: callers set Flags where they differ
D3D12_RESOURCE_DESC Texture2DDesc(DXGI_FORMAT fmt, uint64_t w, uint32_t h) {
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    return td;
}

struct Tex {
    ComPtr<ID3D12Resource> res;
    TextureDesc d;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t levels = 1;
    uint64_t sig = 0;
    uint64_t frame = 0;
    uint64_t palette = 0;  // hash of the colours a P8 texture was decoded with
    uint8_t flags = 0;  // Extension::Decoded's
    const Tex* swap = nullptr;  // the texture pack's image drawn in its place
    uint64_t pack_key = 0;      // its pack image is still loading
    uint32_t pack_gen = 0;      // texturedumper::Generation the key was taken at, 0 after new bytes
    uint64_t name = 0;          // LOCAL (PON): texturedumper::Key of the bytes (light shafts' light textures)
};

// Shrink's settings past the source and the size
struct ShrinkOptions {
    uint32_t taps = 1;
    // into: a copy from an earlier call to draw over again, in state into_state
    ID3D12Resource* into = nullptr;
    D3D12_RESOURCE_STATES into_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    float mul = 1;
};

// a draw's four texture stages: BindStageTexturesAndTargets fills them, the constants, views and samplers read them
struct DrawTextures : StageInfo {
    D3D12_SHADER_RESOURCE_VIEW_DESC sv[4];
    ID3D12Resource* res[4];
};

// what the last draw set on the command list, so the next one sets only what differs; anything else that sets them
// clears it
struct DrawBinds {
    ID3D12PipelineState* pso = nullptr;
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool rasterizer = false;  // viewport and scissor hold
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    bool output = false;  // blend and stencil hold
    float blend[4] = {};
    uint32_t stencil = 0;
    D3D12_GPU_VIRTUAL_ADDRESS vsc = 0;  // root constant buffers
    D3D12_GPU_VIRTUAL_ADDRESS dc = 0;
    uint32_t views = UINT32_MAX;  // root descriptor table slots
    uint32_t samplers = UINT32_MAX;
};

class D3D12Backend final : public Backend, public Context {
public:
    ~D3D12Backend() override;
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
              float src_kx, float src_ky) override;
    void Present(const Surface& front) override;
    void MotionBlur(const Surface& rt, float dx, float dy) override;  // LOCAL (ETM)
    void PostEffects(const Surface& rt, const Effects& fx) override;  // LOCAL (ETM)
    // LOCAL (PON): camera motion vectors and the upscale inputs (upscale_inputs.h, research/mv_status.md)
    void SceneMotion(const Surface& rt, const Surface& zs, const SceneMotionArgs& m) override;
    bool MvEnsure(Target& t);
    void MvDebug(Target& t);
    void MvDump(Target& t, const SceneMotionArgs& a);
    ComPtr<ID3D12DescriptorHeap> mv_heap_;  // RTVs: 0 motion, 1 depth copy
    ComPtr<ID3D12Resource> mv_, mv_depth_, mv_color_;
    D3D12_RESOURCE_STATES mv_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET, mv_depth_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET,
                          mv_color_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    uint32_t mv_w_ = 0, mv_h_ = 0;
    DXGI_FORMAT mv_color_fmt_ = DXGI_FORMAT_UNKNOWN;
    bool mv_ready_ = false;  // mv_ holds a real frame's motion of this size (the debug view on redraws)
    UpscaleInputs mv_in_;
    float mv_range_ = 1;
    // LOCAL (PON): sub-pixel jitter (SetUpscaleJitter), latched at each Present for the next frame: the viewport of the draws to
    // last frame's scene target (or its depth) is moved by it until this frame's scene ends (SceneMotion)
    float jit_x_ = 0, jit_y_ = 0;
    uint32_t jit_layer_rt_[4] = {}, jit_layer_n_ = 0;  // LOCAL (PON) agent/flicker: colour targets drawn jittered this frame (not the scene's)
    bool jit_draw_pretr_ = false, jit_draw_reads_layer_ = false;  // LOCAL (PON) agent/flicker: this draw, for SetViewportScissor
    uint32_t mv_scene_rt_ = 0, mv_scene_zs_ = 0;
    bool mv_scene_done_ = false;
    bool mv_real_ = false;  // LOCAL (PON) agent/hud: this present published its upscale inputs (a real frame)
    // LOCAL (PON) agent/hud: HUD split (upscale_inputs.h SetHudSplit, research/hud_status.md). Draws of the HUD onto the scene
    // target after the scene ends (SceneMotion) go into a layer at output size instead: hud_t_ (RGBA16F, how much of the scene
    // shows through, per channel) and hud_c_ (RGBA16F, what the HUD adds): picture = C + T * scene. Present puts them back.
    bool HudClassify(const State& s, const Assembled& a);  // true: this draw goes into the layer
    bool HudBlendOk(const State& s, const char*& why) const;
    void HudSize(const Target& scene, uint32_t& w, uint32_t& h) const;
    bool HudMake(Target& t, uint32_t w, uint32_t h, const Target& like, DXGI_FORMAT fmt, const float clear[4]);
    bool HudEnsure(Target& scene);  // the layer at this frame's size, cleared once a frame
    void HudMerge(const char* why, bool keep = false);  // the layer onto the scene target (exact), layer cleared unless keep
    void HudSnap(Target& scene);
    void HudReadOut(uint32_t dst_data, uint32_t dst_gw, uint32_t dst_gh, bool full);
    ComPtr<ID3D12Resource> hud_snap_;  // the scene without HUD when the game copied it to its front buffer
    D3D12_RESOURCE_STATES hud_snap_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    bool hud_snapped_ = false, hud_copied_ = false;  // this frame
    uint32_t hud_copy_rt_ = 0;                       // the front buffer the scene was copied to this frame
    const char* hud_final_bad_ = nullptr;            // why this frame can't show our own composite
    void HudPass(const char* entry, Target& dst, ID3D12Resource* base, DXGI_FORMAT base_fmt);
    void HudTDraw(const PsoKey& k, const DrawShaders& sh, const Assembled& a, ID3D12PipelineState* pso);
    void HudRefDraw(const PsoKey& k, const DrawShaders& sh, const Assembled& a, ID3D12PipelineState* pso);
    void HudFinalLog(bool dropped);
    std::string HudDrawText(const State& s, const Assembled& a) const;
    std::string hud_bad_draw_;        // the draw that set hud_final_bad_ this frame
    uint32_t scene_gap_ = 0;          // presents in a row without a finished 3D scene
    uint64_t hud_drop_from_ = 0, hud_drop_n_ = 0;  // the running stretch of presents without our composite
    std::string hud_drop_why_;
    Target* HudPresent(const Surface& front);  // the picture to show instead of the front target, or null
    void HudRestoreState();
    void HudDump(Target& scene, Target* shown);
    Target* HudScene();
    bool hud_on_ = false;     // latched at Present for the next frame
    bool hud_draw_ = false;   // the draw being made goes into the layer
    bool hud_dirty_ = false;  // the layer holds HUD not yet put onto the scene
    bool hud_cleared_ = false, hud_merged_ = false;  // this frame: layer cleared; a conflict put HUD onto the scene
    bool hud_views_ = false;
    Target hud_c_, hud_t_, hud_ref_, hud_final_;
    ComPtr<ID3D12DescriptorHeap> hud_heap_;  // RTVs: 0 premultiplied, 1 hudless
    ComPtr<ID3D12Resource> hud_pm_, hud_less_, hud_out_;
    D3D12_RESOURCE_STATES hud_pm_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET, hud_less_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET,
                          hud_out_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    uint32_t hud_pm_w_ = 0, hud_pm_h_ = 0, hud_out_w_ = 0, hud_out_h_ = 0;
    DXGI_FORMAT hud_less_fmt_ = DXGI_FORMAT_UNKNOWN;
    uint32_t rim_draws_ = 0;  // LOCAL (PON) agent/flicker
    uint32_t hud_frame_draws_ = 0, hud_frame_merges_ = 0;  // this frame
    uint32_t flk_draw_ = 0;  // LOCAL (PON) agent/flicker: draws this present (PON_FLK_LOG)
    uint64_t hud_draws_total_ = 0, hud_frames_ = 0, hud_frames_merged_ = 0, hud_merges_total_ = 0;
    bool hud_proof_ = false, hud_ref_on_ = false, hud_ref_ok_ = false;  // PON_HUDPROOF=1: hud_ref_ = the frame drawn as before
    const char* hud_ref_bad_ = nullptr;
    void SplitMark(int phase, int layout, const Surface& rt) override;  // LOCAL (PON): split screen
    ComPtr<ID3D12Resource> split_stash_[2];                             // LOCAL (PON): each view's latest picture
    D3D12_RESOURCE_STATES split_stash_state_[2] = {D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST};
    bool split_have_[2] = {false, false};
    uint64_t split_last_ = 0;  // LOCAL (PON) agent/split60: the present of the last SplitMark
    ID3D12Resource* Bloom(Target& t);
    void AmbientOcclusion(Target& t, Target& z, float strength);  // LOCAL (ETM)
    void DepthHaze(Target& t, Target& z, uint32_t strength);
    bool SoftCandidate(const State& s, uint32_t prim) const;  // LOCAL (PON): soft particles
    void SoftScene(const State& s, const PsoKey& k);
    void SoftBind();      // LOCAL (PON): research\fx_audit.md
    // LOCAL (PON): weather (research\fx_change_plan.md M5-M7): extra layers of the game's own rain and snow cards, a wet look
    // on the ground while it rains, a bloom kick with the lightning. Kept apart from the draw path on purpose.
    void WeatherLayers(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices, bool rain_lines);
    void WeatherShiftViewport();
    void WeatherPost(Target& t, Target& z);
    // LOCAL (PON): the storm (storm_hlsl.h): the remastered weather of the rain levels
    int StormWanted() const;  // 0 none, 1 rain, 2 snow
    void StormPass(Target& t, Target& z, const Effects& fx);
    bool StormPipelines(DXGI_FORMAT fmt);
    void StormDraw(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, uint32_t verts, uint32_t instances);
    void StormReactive();
    ComPtr<ID3D12RootSignature> storm_root_;
    ComPtr<ID3D12PipelineState> storm_surface_pso_, storm_drop_pso_, storm_splash_pso_, storm_drop_mask_, storm_splash_mask_;
    DXGI_FORMAT storm_fmt_ = DXGI_FORMAT_UNKNOWN;
    bool storm_active_ = false;  // the storm drew last (the old extra rain layers stay off then)
    float storm_ = 0;            // 0 to 1, ramps in and out
    struct { bool valid = false; uint64_t present = 0; D3D12_GPU_VIRTUAL_ADDRESS cb = 0; uint32_t srv = 0; Target* t = nullptr; Target* z = nullptr; } storm_mask_;
    float storm_up_[3] = {}, storm_pos_[3] = {}, storm_vel_[3] = {};
    double storm_pos_time_ = 0, storm_time_last_ = 0;
    int storm_strike_ = -1;
    float storm_bolt_dir_[2] = {1, 0};
    uint32_t weather_pass_ = 0;        // 0: a normal draw, else the layer (shaders.cpp WeatherUv) this draw is
    uint64_t wet_frame_ = 0;           // the last frame a rain card was drawn in
    uint64_t snow_frame_ = 0;          // the last frame a snow card was drawn in
    uint64_t flash_frame_ = 0;         // the last frame a lightning card was drawn in
    uint64_t weather_post_frame_ = 0;
    float wet_ = 0, flash_ = 0;        // smoothed amounts, 0 to 1
    // LOCAL (PON): light shafts (research\light_shafts.md)
    void LightShafts(Target& t, Target& z, const Effects& fx);
    void CollectLight(const State& s, const Assembled& a, const DrawConstants& c);
    void BigPass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
                 uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float* p, uint32_t n);
    void WaitGpuFrame(uint64_t n) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data) override;
    bool DeliverLate(uint32_t data) override;
    void RecordLate(uint32_t data) override;
    void Flush() override;
    void SetGamma(const uint8_t* ramp) override;
    void ClearReport() override { counted_.clear(); }
    // done once the list being recorded, the next fence value, has run
    void GetReport(uint32_t report) override { reports_.push_back({report, counted_, fence_value_ + 1}); }
    bool Lost() override { return swap_lost_ || (dev_ && FAILED(dev_->GetDeviceRemovedReason())); }  // LOCAL (PON): swap_lost_

    ID3D12Device* Device() override { return dev_.Get(); }
    ID3D12GraphicsCommandList* List() override { return cl_.Get(); }
    void Release(ComPtr<ID3D12Resource> r) override { CurrentFrame().garbage.push_back(std::move(r)); }
    D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) override { return Cpu(rtv_heap_.Get(), t.view, rtv_inc_); }
    void Unbind() override { bound_rt_ = bound_ds_ = nullptr; }
    void Capture(Target& t, const char* tag, float mul) override;
    float Scale() const override { return scale_; }
    void GuestSize(uint32_t& w, uint32_t& h) const override {
        w = guest_w_;
        h = guest_h_;
    }
    uint64_t Presents() const override { return presents_; }

private:
    struct Frame {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12Resource> upload;
        uint8_t* map = nullptr;
        uint64_t used = 0;
        uint64_t fence = 0;
        std::vector<ComPtr<ID3D12Resource>> garbage;
        uint32_t srv = 0;
    };
    struct Alloc {
        ID3D12Resource* res;
        uint64_t off;
        uint8_t* cpu;
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
    };

    Alloc Upload(uint64_t size, uint64_t align = 256);
    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    uint32_t AllocSrvSlots(uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(ID3D12DescriptorHeap* h, uint32_t i, uint32_t inc) {
        auto c = h->GetCPUDescriptorHandleForHeapStart();
        c.ptr += size_t(i) * inc;
        return c;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(ID3D12DescriptorHeap* h, uint32_t i, uint32_t inc) {
        auto g = h->GetGPUDescriptorHandleForHeapStart();
        g.ptr += uint64_t(i) * inc;
        return g;
    }
    void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) override;
    void Begin();
    void LogDebugMessages();
    void Submit(bool wait);
    void WaitFence(uint64_t value);
    void SetFullViewport(uint32_t w, uint32_t h);
    void SetBlitTarget(D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h);
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps = 1,
              float mul = 1, DXGI_FORMAT rtv = kBgra) override {
        Blit(src, fmt, uvrect, BlitOptions{.gamma = gamma, .alpha = alpha, .taps = taps, .mul = mul, .rtv = rtv});
    }
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], const BlitOptions& o);
    uint32_t EnsureBlitSamplers();
    void DrawFullScreen(ID3D12PipelineState* pso, D3D12_GPU_VIRTUAL_ADDRESS cb, uint32_t srv_slot,
                        std::optional<uint32_t> sampler_slot = {});
    ID3D12Resource* Feedback(Target& t) override;
    void Resolve(Target& t) {
        if (t.range != 1 && ext_) ext_->Resolve(*this, t);
    }
    // Pass, then its step
    void Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
              uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float p[8],
              float blend) override;
    ID3D12PipelineState* EnsurePassPipeline(const char* hlsl, const char* entry, DXGI_FORMAT rtv, float blend);
    // Draw, in call order, each callee right after its caller
    bool DepthCopy(const State& s);
    ID3D12PipelineState* EnsureDepthCopyPipeline();
    void DrawDepthCopy(Target& src, Target& dst, ID3D12PipelineState* pso);
    bool AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                      Assembled& a);
    bool BindTargets(const State& s);
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh, bool may_skip = false, bool* pending = nullptr);
    bool BindStageTexturesAndTargets(const State& s, DrawTextures& stages);
    ID3D12Resource* BindTexture(const State& s, int stage, DrawTextures& stages);
    ID3D12Resource* BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box,
                                      DrawTextures& stages);
    // LOCAL (PON): a cube map whose six faces the title rendered as targets
    ID3D12Resource* BindTargetCube(const TextureDesc& d, DrawTextures& stages, int stage);
    ID3D12Resource* BindDepthAsColour(const TextureDesc& d, DrawTextures& stages, int stage);
    ID3D12Resource* BindFarRamp(const TextureDesc& d, const FormatInfo& fi, DrawTextures& stages, int stage);  // LOCAL (PON)
    // LOCAL (PON): each depth target's w buffer scale, and its colour copy for BindDepthAsColour
    struct DepthColour {
        ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        uint32_t w = 0;
        uint32_t h = 0;
    };
    std::unordered_map<uint32_t, DepthColour> depth_colours_;
    std::unordered_map<uint32_t, float> depth_wscale_;
    std::unordered_map<uint32_t, float> depth_wzy_;  // LOCAL (PON): the same depth buffer's zparam y (depth haze)
    // LOCAL (PON): depth haze's 2x1 statistics (far colour, backdrop distance) (agent/tune), smoothed over frames
    ComPtr<ID3D12DescriptorHeap> haze_heap_;
    ComPtr<ID3D12Resource> haze_avg_;
    D3D12_RESOURCE_STATES haze_avg_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    bool haze_avg_fresh_ = true;
    uint64_t haze_avg_frame_ = 0;
    bool depth_colour_bound_ = false;  // this draw reads a depth buffer as colour
    struct CubeFromTargets {
        ComPtr<ID3D12Resource> res;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
        uint32_t w = 0, h = 0;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    };
    std::unordered_map<uint32_t, CubeFromTargets> target_cubes_;
    ID3D12Resource* BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                     DrawTextures& stages);
    bool CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key);
    void UploadTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p, const uint32_t* colours,
                       bool same);
    void UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px, uint32_t pitch);
    void LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours);
    void LatchPackImage(Tex& tx);
    void CreatePackTexture(Tex& r, const texturedumper::Image& img);
    void ReleasePackTextures();
    const Tex* HdFilm(uint32_t data);  // LOCAL (PON)
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh, bool may_skip = false, bool* pending = nullptr);
    void BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k);
    // LOCAL (PON) agent/pso: may_skip = a draw into the title's frame buffers, which a missing pipeline skips (null,
    // *pending set) while the workers make it; any other draw waits for it as before
    ID3D12PipelineState* EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, bool may_skip = false, bool* pending = nullptr);
    struct AsyncJob {
        uint64_t h = 0;
        PsoKey k{};
        ComPtr<ID3DBlob> vs, ps;  // a pipeline job
        std::string src, entry, profile, file;  // a shader job when src is set
    };
    std::mutex async_lock_;
    std::condition_variable async_cv_, async_done_cv_;
    std::deque<AsyncJob> async_jobs_;
    std::unordered_set<uint64_t> async_pending_;  // pipelines and shaders queued or being made
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> async_psos_;
    std::unordered_map<uint64_t, std::pair<ComPtr<ID3DBlob>, std::string>> async_blobs_;  // blob, its cache file name
    std::vector<std::thread> async_threads_;
    bool async_stop_ = false;
    struct SkipInfo { app::pace::Clock::time_point since; uint32_t draws = 0; };
    std::unordered_map<uint64_t, SkipInfo> skips_;  // render thread: what the skipped draws wait for
    std::unordered_map<uint64_t, app::pace::Clock::time_point> async_done_at_;  // when a worker finished it
    uint64_t async_skipped_ = 0, async_made_ = 0, async_logged_ = 0;
    double async_wait_max_ms_ = 0;
    uint32_t frame_data_[4] = {};  // guest addresses of the last surfaces presented
    void StartAsync();
    void StopAsync();
    void AsyncWorker();
    bool MainFrameDraw() const;
    void SkipNote(uint64_t h);
    void SkipDone(uint64_t h, const char* what);
    // a job a waiting draw needs: one not started yet is taken off the queue (false: the caller makes it now, rather than
    // wait behind the queue), one being made is waited for (true: the result is then in async_psos_ / async_blobs_)
    bool AsyncWait(uint64_t h);
    static PsoKey DofBlendKey(PsoKey k, uint32_t dst);  // LOCAL (PON)
    void StartPsoPrewarm();                               // LOCAL (ETM)
    void PrewarmPsos(std::vector<ManifestRecord> records);  // LOCAL (ETM): the pre-warm thread
    void RecordPso(const PsoKey& k, uint64_t h);          // LOCAL (ETM): adds a new pipeline to the manifest
    // LOCAL (PON) agent/shaders: pre-built shaders. Collection runs (PON_SHADER_RECIPES=1) write what each shader is made
    // from (recipes.bin, local only); the shipped manifest (pon_shaders.manifest beside the exe, keys only, no shader
    // code) is compiled on this PC's workers at the first start, from the player's own disc (ShaderPrep).
    void RecordVsRecipe(const State& s, const Assembled& a, const DrawShaders& sh);
    void RecordPsRecipe(const PixelKey& pk, uint64_t ph);
    void StartShaderPrep();
    void ShaderPrep(std::filesystem::path manifest, std::string stamp);
    std::mutex manifest_lock_;  // manifest_ and manifest_keys_: render thread and the prep
    FILE* recipes_ = nullptr;
    std::unordered_set<uint64_t> recipe_keys_;
    std::thread prep_thread_;
    std::atomic<bool> prep_stop_{false};
    void FillPipelineDesc(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const;
    void ExpandPoints(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, bool sprite);
    float TargetScale() const;  // host pixels per console pixel of the bound target
    uint8_t* UploadVertexConstants(const State& s);
    void UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                         GuestExtent size, DrawConstants& c);
    void CaptureTextures(const State& s, const DrawTextures& stages);
    void SetTextureViewsAndSamplers(const State& s, const Assembled& a, DrawTextures& stages);
    uint32_t EnsureViewSet(const DrawTextures& stages);
    uint32_t EnsureStageSamplers(const State& s, const DrawTextures& stages, uint32_t clamp, bool fixed);
    void SetViewportScissor(const State& s, uint32_t gw, uint32_t gh = 0);  // LOCAL (PON): gh
    void SetBlendFactorStencilRef(const State& s);
    void UpdateTargetUsed(uint32_t data);
    void DrawGeometry(const Assembled& a);
    void UploadVertexBuffers(const Assembled& a);
    // visibility tests
    bool EnsureQueries();
    uint32_t BeginCountedDraw(const State& s);
    void EndCountedDraw(uint32_t query);
    float SamplesPerPixel() const;
    void DeliverReports();
    // shaders by source hash: Compile returns the bytecode and sets hash
    ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash);
    // LOCAL (PON) agent/pso: Compile, or with may_skip a compile on the workers (null, *pending set) when it is not on disk
    ID3DBlob* CompileFor(const std::string& src, const char* entry, const char* profile, uint64_t& hash, bool may_skip, bool* pending);
    // Blit's pipeline
    ID3D12PipelineState* EnsureBlitPipeline(DXGI_FORMAT rtv, bool over = false);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC FullScreenPipelineDesc(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtv) const;
    // Init, in order, each callee right after its caller
    bool CreateDevice();
    bool CreateSwapChain(HWND hwnd);
    void CreateHeaps();
    uint32_t CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& out);
    void CreateBackBufferViews();
    bool CreateRootSignature();
    void CreateFrames();
    void CreateGammaLut();
    void LoadSettings();
    // Present, in call order, each callee right after its caller; DrawFrame runs the two after it
    void FinishCapture(const Surface& front);
    void ResizeSwap();
    void UploadGammaRamp();
    void DrawFrame(Target* t, uint32_t bi);
    void BlitFrame(Target& t);
    void RenderUi(ID3D12GraphicsCommandList* cl);
    bool FrameGenFrame(Target* t);  // LOCAL (ETM): the picture goes to frame generation, not to the swap chain
    void StopFrameGen();
    void FrameGenScene(Target& t);
    std::unique_ptr<FrameGen> framegen_;
    bool framegen_on_ = false;  // it has the swap chain
    // LOCAL (PON): NVIDIA DLSS Frame Generation / DLAA through Streamline (gpu/streamline.h, research/dlss_status.md)
    bool DlssFgWanted() const;     // the settings ask for DLSS-G and the card has it (else ours is used)
    bool DlssFgLoadWanted() const; // LOCAL (PON) agent/int: a DLSS kind is chosen (on or off): DLSS-G stays loaded, F3 needs no new swap chain
    bool DlssFgFrame() const;      // and this frame is a game frame for it (no film, no cutscene)
    void DlssSwapCheck();          // the swap chain made again when DLSS-G is loaded / unloaded (DLSS-G guide 18)
    void DlssScene(Target& t, const Surface& zs, uint32_t parts = 3);  // LOCAL (PON): parts 1 constants + DLAA, 2 frame generation tags;  // end of the 3D scene: hud-less picture, depth, motion, constants
    void DlssPresent();            // before the swap chain's Present: options, constants of a frame without a scene
    bool EnsureDlssTextures(uint32_t rw, uint32_t rh);
    void DlssUpscale(Target& t, Target* z);  // DLAA on the scene, before the HUD
    bool swap_lost_ = false;       // the swap chain could not be made again: the renderer gives way
    bool sl_on_ = false;           // Streamline has the device
    ComPtr<ID3D12Device> sl_dev_;  // its device proxy (the queue is made through it)
    ComPtr<IDXGIFactory2> sl_factory_;  // its factory proxy (the swap chain is made through it)
    bool sl_fg_swap_ = false;      // the swap chain was made with DLSS-G loaded
    bool dlss_scene_ = false;      // this frame tagged its scene
    bool dlss_have_mv_ = false;    // LOCAL (PON): this frame's scene had agent/mv's motion vectors
    bool dlss_ran_ = false;        // LOCAL (PON): DLAA ran this present (so the next scene is jittered)
    bool dlss_jitter_on_ = false;  // LOCAL (PON): a non-zero jitter was asked for
    uint32_t dlss_jitter_n_ = 0;
    uint32_t dlss_noscene_ = 0;    // LOCAL (PON): presents in a row where DLSS-G was wanted but no scene was tagged
    ComPtr<ID3D12DescriptorHeap> dlss_rtv_;  // 0 hud-less, 1 zero motion
    ComPtr<ID3D12Resource> dlss_hudless_, dlss_zero_mv_, dlss_out_;
    D3D12_RESOURCE_STATES dlss_hudless_state_ = D3D12_RESOURCE_STATE_COMMON, dlss_out_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES dlss_zero_state_ = D3D12_RESOURCE_STATE_COMMON;
    uint32_t dlss_hl_w_ = 0, dlss_hl_h_ = 0, dlss_mv_w_ = 0, dlss_mv_h_ = 0, dlss_out_w_ = 0, dlss_out_h_ = 0;
    uint64_t dlss_scene_frames_ = 0;
    bool dlss_redraw_ = false;  // LOCAL (PON) agent/flicker: this present showed the last upscale again (a redraw of the same tick)
    // LOCAL (PON) agent/int: one upscaler hook (agent/hud SetSceneUpscaler) for DLSS / DLAA / FSR, and one owner of the swap
    // chain for frame generation (0 none / ours, 1 DLSS-G, 2 FSR), both switched live (H menu, launcher over the game)
    float UpscaleFactor() const;   // render scale of the chosen upscaler (1 = none / DLAA / FSR native)
    bool UpscalerUsable() const;   // the chosen upscaler can run on this card / build
    bool RunUpscaler(const SceneUpscaleArgs& a);
    uint32_t FgOwnerWanted();
    void UpscalerSettings();       // at each present: hook on / off, FSR made when first chosen
    bool hook_set_ = false, fsr_failed_ = false, fg_fallback_logged_ = false, fsr_wrap_failed_ = false;
    bool up_valid_ = false;        // the hook's output holds the last real frame's upscale (redraws keep it)
    float up_factor_ = 1.0f;       // UpscaleFactor() the targets were last sized for (HudSize: no output at a new ratio before the rescale)
    Target* dlss_z_ = nullptr;     // this frame's scene depth buffer (DlssScene), for DLSS in the hook; null after Present
    uint32_t up_w_ = 0, up_h_ = 0, up_kind_ = ~0u, up_logged_ = ~0u, dlss_sr_jitter_n_ = 0;
    // LOCAL (PON): AMD FSR upscaling / frame generation (gpu/fsr_backend.cpp)
    void FsrScene(Target& t, const Effects& fx);
    void FsrBeforeDraw(Target* t);
    void FsrFrameGen(Target* t, uint32_t bi);
    std::unique_ptr<fsr::Backend> fsr_;
    Target* fsr_zs_ = nullptr;           // the scene's depth at PostEffects
    bool fsr_scene_ = false;             // this present's scene is with FSR
    ID3D12Resource* fsr_blit_src_ = nullptr;  // BlitFrame shows this (FSR's picture + the HUD) instead of the target
    DXGI_FORMAT fsr_blit_fmt_ = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_STATES* fsr_blit_state_ = nullptr;
    uint64_t fsr_presents_ = 0, fsr_upscaled_ = 0, fsr_untagged_ = 0, fsr_last_tick_ = 0, fsr_inputs_present_ = ~0ull >> 1;
    fsr::Backend::Image fsr_hudless_src_;  // FSR's upscale without the HUD, for frame generation
    void ReleaseOldTextures();
    void ResetFrame();
    void CountFps();
    void ApplySettings();
    ComPtr<ID3D12Resource> Shrink(ID3D12Resource* src, D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt, uint32_t w,
                                  uint32_t h, const ShrinkOptions& o = {});
    bool ReadBack(ID3D12Resource* res, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    void CapStep(const Surface& rt);
    // a resource CapSave shrinks to w x h and writes, in state *state, colour times mul
    struct CapImage {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES* state;
        DXGI_FORMAT fmt;
        uint32_t w;
        uint32_t h;
        float mul = 1;
    };
    void CapSave(const CapImage& img, const char* name);
    void CapSave(Target& t, const char* name);
    // a surface's place in targets_: its key, console size and entry, end when it has none
    struct TargetSlot {
        uint32_t data;
        uint64_t key;
        uint32_t gw;
        uint32_t gh;
        std::unordered_map<uint64_t, Target>::iterator it;
        bool sized;  // the entry is there at the surface's size
    };
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    // EnsureTarget's steps, in call order
    TargetSlot FindTargetSlot(const Surface& s, bool depth, uint64_t alt);
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    bool TargetStale(uint32_t data) const;
    void ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it);
    bool CreateTargetResource(Target& t, const Surface& s);
    bool CreateTargetView(Target& t);
    void RescaleTargets();  // LOCAL (PON)
    std::unordered_map<uint32_t, uint64_t> lost_targets_;  // LOCAL (PON) diagnosis: dropped by a scale change, not drawn since
    // UploadTarget, then its step
    void UploadTarget(Target& t, const Surface& s);
    ComPtr<ID3D12Resource> CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h);
    // Clear's arguments past the state
    struct ClearArgs {
        uint32_t count;
        const uint8_t* rects;
        uint32_t flags;
        uint32_t color;
        float z;
        uint32_t stencil;
    };
    void ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<D3D12_RECT>& rs);
    void ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<D3D12_RECT>& rs);
    ID3D12PipelineState* EnsureClearPipeline(DXGI_FORMAT rtv, uint8_t mask);
    // Copy's guest lists: count src_rects, dst_points 0 or one per rect
    struct CopyList {
        uint32_t count;
        uint32_t src_rects;
        uint32_t dst_points;
        float kx = 1, ky = 1;  // Copy's src_kx, src_ky
    };
    void CopyByDraw(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state, Target& dst_t,
                    const CopyList& l);
    void CopyByRegion(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state, Target& dst_t,
                      const CopyList& l);
    // the target as a guest sized BGRA copy source, and the shrunk copy that holds it when it is not one already
    struct CopySource {
        ID3D12Resource* res;
        ComPtr<ID3D12Resource> down;
    };
    CopySource PrepareCopySource(Target& t, const ShrinkOptions& o);
    // RecordLate's steps, under late_lock_
    struct Late;
    void ResetLate(Late& l, const Target& t);
    ID3D12Resource* PrepareLateSource(Target& t, Late& l);
    void RecordLateCopy(Late& l, uint32_t slot, ID3D12Resource* src);

    ComPtr<IDXGIFactory4> factory_;
    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12CommandQueue> queue_;
    // LOCAL (PON) agent/int: queue_ is Streamline's proxy while Streamline runs; DXGI's own factory and FidelityFX get the
    // native queue under it (Streamline ProgrammingGuide 5.3: no SL proxies into third-party code; crash in D3D12Core on
    // the render thread when FSR frame generation was given the proxy, run 20261223_075335_int_fgcycle3)
    ComPtr<ID3D12CommandQueue> native_queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12Resource> bb_[kFrames];
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    bool ready_ = false;  // Init got as far as ImGui's renderer
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    // texture view sets made since the descriptor ring last started over, by a hash of their resources and views, to
    // their first slot; resources freed in that time go to the frame's garbage, so no other one takes their address
    std::unordered_map<uint64_t, uint32_t> view_sets_;
    uint64_t view_sets_frame_ = UINT64_MAX;
    // the constants last uploaded in this command list, reused while a draw's are the same; 0 after a submit
    decltype(State::vsc) last_vsc_{};
    D3D12_GPU_VIRTUAL_ADDRESS last_vsc_gpu_ = 0;
    DrawConstants last_dc_{};
    D3D12_GPU_VIRTUAL_ADDRESS last_dc_gpu_ = 0;
    ComPtr<ID3D12GraphicsCommandList> cl_;
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    ComPtr<ID3D12DescriptorHeap> smp_heap_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> dsv_heap_;
    ComPtr<ID3D12DescriptorHeap> ui_heap_;
    // LOCAL (ETM): the two small targets the bloom is made in
    ComPtr<ID3D12DescriptorHeap> bloom_heap_;
    ComPtr<ID3D12Resource> bloom_[2];
    D3D12_RESOURCE_STATES bloom_state_[2] = {};
    uint32_t bloom_w_ = 0, bloom_h_ = 0;
    ComPtr<ID3D12DescriptorHeap> ao_heap_;  // LOCAL (ETM): ambient occlusion, half size
    ComPtr<ID3D12Resource> ao_[2];
    D3D12_RESOURCE_STATES ao_state_[2] = {};
    uint32_t ao_w_ = 0, ao_h_ = 0;
    // LOCAL (PON): volumetric light: 0 half size (light rgb, view w); 1 and 2 unused
    ComPtr<ID3D12DescriptorHeap> shaft_heap_;
    ComPtr<ID3D12Resource> shaft_[3];
    D3D12_RESOURCE_STATES shaft_state_[3] = {};
    uint32_t shaft_w_ = 0, shaft_h_ = 0;
    struct LightPanel {
        float c[3], a[3], b[3], n[3];  // centre, half axes, unit normal (object space of the draw)
        float size;
        uint64_t tex;  // LOCAL (PON): the draw's stage 0 texture name
    };
    std::vector<LightPanel> lights_;  // this frame's, from draws with a light texture
    float light_m_[4][4] = {};        // their draw's matrix (rows x, y, z, w), the first one's
    float light_z_[2] = {};           // its w buffer's zparams x, y
    float light_inv_[3][3] = {};      // inverse of its rows x, y, w (3x3 part)
    bool light_have_m_ = false;
    uint64_t light_vh_ = 0;     // LOCAL (PON): the light draw's vertex shader and blend (PON_LIGHT_LOG)
    uint32_t light_blend_ = 0;
    uint64_t stage0_name_ = 0;  // the draw's stage 0 texture name
    uint64_t stage_names_[4] = {};  // LOCAL (PON): every stage's texture name (PON_FXLOG diagnosis)
    ComPtr<ID3D12QueryHeap> shaft_ts_;
    ComPtr<ID3D12Resource> shaft_ts_rb_;
    double shaft_ms_sum_ = 0;
    uint32_t shaft_ms_n_ = 0;
    uint32_t srv_inc_ = 0;
    uint32_t smp_inc_ = 0;
    uint32_t rtv_inc_ = 0;
    uint32_t dsv_inc_ = 0;
    std::vector<uint32_t> free_rtv_;
    std::vector<uint32_t> free_dsv_;
    ComPtr<ID3D12RootSignature> root_;
    // LOCAL (PON): depth snapshot for soft particles; scene phase tracking (draws so far, the glow composite seen)
    uint64_t soft_scene_frame_ = ~0ull;
    uint32_t soft_scene_draws_ = 0;
    bool soft_scene_over_ = false;
    uint64_t soft_copies_ = 0;
    ComPtr<ID3D12Resource> soft_snap_;
    D3D12_RESOURCE_STATES soft_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    uint32_t soft_w_ = 0, soft_h_ = 0;
    uint64_t depth_writes_ = 0, soft_at_ = ~0ull, soft_frame_ = ~0ull, soft_slot_frame_ = ~0ull;
    const Target* soft_ds_ = nullptr;
    uint32_t soft_slot_ = 0;
    std::unordered_map<uint64_t, ComPtr<ID3DBlob>> blobs_;
    std::unordered_map<uint64_t, uint64_t> shader_src_;  // vertex and pixel program keys to source hash
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> psos_;
    // LOCAL (ETM): pipeline pre-warm. warm_ready_ is filled by the pre-warm thread, emptied into psos_ by Draw.
    std::unordered_map<uint64_t, std::string> blob_files_;  // compile hash to its shadercache file name
    std::unordered_set<uint64_t> manifest_keys_;            // Hash(PsoKey) already in the manifest
    FILE* manifest_ = nullptr;
    std::mutex warm_lock_;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> warm_ready_;
    std::atomic<bool> warm_stop_{false};
    std::thread warm_thread_;
    std::unordered_map<uint64_t, uint32_t> samplers_;
    uint32_t smp_used_ = 0;
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;  // target address to the frame it was last used
    std::array<UsedTarget, 4> recent_used_{};
    uint32_t recent_used_next_ = 0;
    DrawBinds binds_;
    std::unordered_map<uint64_t, Tex> textures_;  // by data address, a P8 texture's with its palette's above
    struct { uint32_t data = 0; uint64_t id = 0; bool hd = false; uint32_t w = 0, h = 0; Tex tex; } hd_film_[2];  // LOCAL (PON): see HdFilm
    std::vector<uint8_t> hd_film_px_;
    std::unordered_map<uint64_t, Tex> pack_textures_;  // texture pack images by key, kept for the run
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> blit_psos_;
    Extension* ext_ = nullptr;
    // one frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
    CaptureLog cap_;
    struct CapTex {
        ComPtr<ID3D12Resource> res;
        DXGI_FORMAT fmt;
        uint32_t data;
        uint32_t w;
        uint32_t h;
    };
    std::vector<CapTex> cap_tex_;
    ComPtr<ID3D12Resource> lut_;
    D3D12_RESOURCE_STATES lut_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    uint8_t ramp_[768] = {};
    bool ramp_dirty_ = false;
    bool gamma_ = false;
    Target* bound_rt_ = nullptr;
    Target* bound_ds_ = nullptr;
    Target* draw_rt_ = nullptr;  // the draw's targets, the bound ones go when a texture's copy is drawn
    Target* draw_ds_ = nullptr;
    uint32_t guest_w_ = 640;
    uint32_t guest_h_ = 480;
    uint32_t bb_w_ = 0;
    uint32_t bb_h_ = 0;
    float scale_ = 1.0f;
    // surfaces locked without a wait: copies in flight, the newest finished one goes to guest memory
    struct Late {
        ComPtr<ID3D12Resource> rb[kFrames];
        ComPtr<ID3D12Resource> down;
        D3D12_RESOURCE_STATES down_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        uint64_t fence[kFrames] = {};
        uint64_t frame[kFrames] = {};
        uint64_t delivered = 0;
        uint32_t gw = 0;
        uint32_t gh = 0;
        uint32_t row_pitch = 0;
        uint32_t next = 0;
    };
    std::unordered_map<uint32_t, Late> late_;
    std::mutex late_lock_;                      // DeliverLate runs on the title's thread
    std::atomic<uint64_t> presents_seen_{0};    // presents_ for DeliverLate
    std::atomic<uint64_t> present_fence_[kFrames + 1] = {};  // by presents_, for WaitGpuFrame
    Assembled asm_;  // kept between draws for its buffers
    // visibility tests: an occlusion query per counted draw, summed into report memory once the GPU is done
    struct Query {
        uint32_t index;
        float samples_per_pixel;  // host samples one console pixel covers
    };
    struct Report {
        uint32_t va;
        std::vector<Query> queries;
        uint64_t fence;
    };
    ComPtr<ID3D12QueryHeap> query_heap_;
    ComPtr<ID3D12Resource> query_rb_;
    const uint64_t* query_counts_ = nullptr;
    uint32_t query_next_ = 0;
    std::vector<Query> counted_;  // since the last ClearReport
    std::deque<Report> reports_;
    bool tearing_ = false;
    uint64_t presents_ = 0;
    // LOCAL (PON) cutscene: film pacing (FilmPace): a new film picture was uploaded for this present
    bool film_new_ = false;
    bool FilmPace();
    gputime::Timer gt_;  // LOCAL (PON, agent perf): PON_GPU_TIME=1
    double fps_ = 0;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
    uint64_t fps_n_ = 0;
    // LOCAL (PON): moving-thing motion vectors and the reactive mask (gpu/objmv.h, research/objmv_status.md)
    void ObjMvDraw(const State& s, const Assembled& a, const DrawShaders& sh, const PsoKey& k, const PixelKey& pk, uint32_t prim,
                   uint32_t start, uint32_t count);
    bool ObjMvFrameReal();
    bool ObjMvTargets(uint32_t w, uint32_t h);
    ID3D12PipelineState* ObjMvPso(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, int kind, bool dump);
    ID3DBlob* ObjMvVs(const State& s, const Assembled& a, const DrawShaders& sh);
    ID3DBlob* ObjMvPs(int kind, bool dump);
    ID3DBlob* ObjMvReactivePs(const PixelKey& pk, uint64_t pkey, const PsoKey& k);
    void ObjMvSceneEnd(Target& t);
    void ObjMvDump(Target& t);
    void ObjMvPresent();
    bool ObjMvComposite(Target& t);
    // PON_OBJMV_GPUTIME=1: GPU time of the passes, timestamps around each, summed per real frame
    void ObjMvStamp(int kind = 0);
    void ObjMvGpuTimes();
    ComPtr<ID3D12QueryHeap> objmv_qheap_;
    ComPtr<ID3D12Resource> objmv_qrb_[kFrames];
    uint64_t objmv_qfence_[kFrames] = {};
    uint32_t objmv_qcount_[kFrames] = {}, objmv_qn_ = 0;
    std::vector<uint8_t> objmv_qkind_[kFrames], objmv_qk_;  // per pair: 0 motion, 1 sentinel, 2 reactive
    double objmv_gpu_ms_ = 0, objmv_gpu_kind_ms_[3] = {};
    uint64_t objmv_gpu_frames_ = 0;  // into mv_ (agent/mv's motion target), after its camera motion
    bool ReadBackRaw(ID3D12Resource* res, uint32_t w, uint32_t h, uint32_t bpp, std::vector<uint8_t>& out);
    struct ObjMvTex {
        ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        uint32_t rtv = ~0u;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    };
    bool ObjMvMake(ObjMvTex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h, const float clear[4]);
    void ObjMvReplay();
    struct ObjMvRec {
        ID3D12PipelineState* pso = nullptr;
        int kind = 0;  // 0 motion, 2 reactive
        D3D12_VERTEX_BUFFER_VIEW vbv[16];
        uint32_t nvb = 0;
        D3D12_INDEX_BUFFER_VIEW ibv{};
        uint32_t index_count = 0, base_vertex = 0, draw_count = 0;
        D3D_PRIMITIVE_TOPOLOGY topo{};
        D3D12_GPU_VIRTUAL_ADDRESS b0 = 0, b1 = 0, b2 = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE t2{}, t3{}, t4{};
        D3D12_VIEWPORT vp{};
        D3D12_RECT sc{};
        uint64_t epoch = 0;
    };
    std::vector<ObjMvRec> objmv_recs_;
    D3D12_VERTEX_BUFFER_VIEW objmv_vbv_[16] = {};
    uint32_t objmv_nvb_ = 0;
    D3D12_INDEX_BUFFER_VIEW objmv_ibv_{};
    D3D12_GPU_DESCRIPTOR_HANDLE objmv_t4_{};
    uint64_t objmv_epoch_ = 0;  // Submit(true) count: recorded passes from before it are lost
    Target* objmv_ds_ = nullptr;
    bool objmv_replayed_ = false;
    ObjMvMatcher objmv_match_;
    ObjMvTex objmv_mv_, objmv_react_, objmv_dump_;
    uint32_t objmv_w_ = 0, objmv_h_ = 0;
    uint32_t objmv_scene_rt_ = 0;                         // guest address of the scene's colour target (last frame's pick)
    std::unordered_map<uint32_t, uint32_t> objmv_rt_draws_;  // this frame's depth tested draws per target
    // LOCAL (PON) agent/objmvpick: the colour target of this present's scene end (SceneMotion: the one jittered and fed to the
    // upscaler), 0 if none came; and per other depth tested target (PON_OBJMV_DIAG=1) its size and the scene draws reading it
    uint32_t objmv_sm_rt_ = 0;
    uint64_t objmv_picks_ = 0;
    std::unordered_map<uint32_t, uint32_t> objmv_rt_read_;
    uint64_t objmv_last_real_tick_ = ~0ull, objmv_tick_ = 0;
    bool objmv_checked_ = false, objmv_real_ = false, objmv_cleared_ = false, objmv_dumping_ = false, objmv_composited_ = false,
         objmv_scene_end_ = false, objmv_dumped_now_ = false;
    uint32_t objmv_draw_id_ = 0;
    bool objmv_last_matched_ = false, objmv_any_motion_ = false;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> objmv_psos_;
    std::unordered_map<uint64_t, ID3DBlob*> objmv_vs_, objmv_rps_;
    ID3DBlob* objmv_ps_[2][2] = {};  // [motion, sentinel][dump]
    std::string objmv_lines_;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> objmv_rhist_;
    std::unordered_map<uint64_t, std::array<uint32_t, 8>> objmv_rinfo_;  // PON_OBJMV_LOG: reactive draws, vertices        // dump: one line per motion draw
    struct {
        uint64_t frames = 0, real = 0, motion = 0, sentinel = 0, reactive = 0, nomv_vs = 0, lost = 0;
        double cpu_ms = 0;
    } objmv_stat_;
    int objmv_dump_left_ = 0, objmv_dump_n_ = 0;
    std::filesystem::path objmv_dump_dir_;
};

bool D3D12Backend::Init(uint32_t width, uint32_t height) {
    g_reversed_depth = true;
    guest_w_ = width;
    guest_h_ = height;
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!CreateDevice()) return false;
    // LOCAL (PON): AMD FSR (gpu/fsr_backend.cpp), made before the swap chain: FSR frame generation wraps it (CreateSwapChain)
    fsr_ = fsr::Backend::Create(dev_.Get(), native_queue_.Get());
    if (!CreateSwapChain(hwnd)) return false;
    if (!swap_) return false;
    CreateHeaps();
    CreateBackBufferViews();
    if (!CreateRootSignature()) return false;
    CreateFrames();
    CreateGammaLut();
    ready_ = ImGui_ImplDX12_Init(dev_.Get(), kFrames, DXGI_FORMAT_B8G8R8A8_UNORM, ui_heap_.Get(),
                                 ui_heap_->GetCPUDescriptorHandleForHeapStart(),
                                 ui_heap_->GetGPUDescriptorHandleForHeapStart());
    LoadSettings();
    Begin();
    StartPsoPrewarm();  // LOCAL (ETM)
    StartAsync();       // LOCAL (PON) agent/pso
    // LOCAL (PON) agent/shaders: the collection runs' recipes (appended; what an earlier run wrote is not written again)
    if (const char* v = std::getenv("PON_SHADER_RECIPES"); v && *v == '1' && ShaderDiskCache()) {
        const std::filesystem::path rf = ShaderCacheDir() / "recipes.bin";
        uint32_t want[5] = {0x31504352u, uint32_t(sizeof(PixelKey)), uint32_t(sizeof(PsoKey)), uint32_t(sizeof(FixedKey)),
                            uint32_t(sizeof(VsRecipeHead))};  // "RCP1"
        bool fresh = true;
        if (FILE* f = _wfopen(rf.c_str(), L"rb")) {
            uint32_t got[5] = {};
            if (fread(got, sizeof(got), 1, f) == 1 && std::memcmp(got, want, sizeof(want)) == 0) {
                fresh = false;
                for (;;) {
                    uint32_t tag[2];
                    if (fread(tag, 4, 1, f) != 1) break;
                    if (tag[0] == kRecipeVs) {
                        VsRecipeHead r;
                        r.tag = tag[0];
                        if (fread(reinterpret_cast<uint8_t*>(&r) + 4, sizeof(r) - 4, 1, f) != 1) break;
                        recipe_keys_.insert(r.hash);
                        fseek(f, long(r.words) * 4, SEEK_CUR);
                    } else if (tag[0] == kRecipePs) {
                        uint64_t h;
                        if (fread(&tag[1], 4, 1, f) != 1 || fread(&h, 8, 1, f) != 1) break;
                        recipe_keys_.insert(h ^ kPixelKeySalt);
                        fseek(f, long(tag[1]), SEEK_CUR);
                    } else {
                        break;
                    }
                }
            }
            fclose(f);
        }
        std::error_code ec;
        std::filesystem::create_directories(ShaderCacheDir(), ec);
        recipes_ = _wfopen(rf.c_str(), fresh ? L"wb" : L"ab");
        if (recipes_ && fresh) fwrite(want, sizeof(want), 1, recipes_);
        LOGI("shader recipes: %zu known, writing %s", recipe_keys_.size(), rf.string().c_str());
    }
    StartShaderPrep();  // LOCAL (PON) agent/shaders: the first start's prep of the shipped manifest
    LOGI("d3d12: %ux%u guest, %ux%u window, render scale %.3f", width, height, bb_w_, bb_h_, scale_);
    return true;
}

// another renderer may take the window next: the GPU finishes and ImGui lets go first
D3D12Backend::~D3D12Backend() {
    StopAsync();  // LOCAL (PON) agent/pso: the workers use the device too
    prep_stop_ = true;  // LOCAL (PON) agent/shaders: the prep uses the device too
    if (prep_thread_.joinable()) prep_thread_.join();
    if (recipes_) fclose(recipes_);
    // LOCAL (ETM): the pre-warm thread uses the device and this object's descriptions
    warm_stop_ = true;
    if (warm_thread_.joinable()) warm_thread_.join();
    if (manifest_) fclose(manifest_);
    StopFrameGen();  // LOCAL (ETM)
    if (ready_) {
        Flush();
        std::lock_guard lock(app::UiLock());
        ImGui_ImplDX12_Shutdown();
    }
    framegen_.reset();  // LOCAL (ETM)
    if (fsr_) {  // LOCAL (PON): FSR's contexts go before the swap chain (its proxy) is released
        if (ready_) Flush();
        fsr_.reset();
    }
    if (sl_on_) {  // LOCAL (PON): Streamline lets go before the device does (its proxies first)
        gpu::nvsl::SetFg(0, false);
        for (auto& b : bb_) b.Reset();
        swap_.Reset();
        sl_factory_.Reset();
        gpu::nvsl::Shutdown();
    }
    if (event_) CloseHandle(event_);
}

bool D3D12Backend::CreateDevice() {
    if (GetEnvironmentVariableW(L"XBE_D3D12_DEBUG", nullptr, 0)) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
    }
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) return false;
    // dedicated GPU first on hybrid laptops
    ComPtr<IDXGIFactory6> f6;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(factory_.As(&f6))) {
        // LOCAL (PON) agent/perflow: PON_ADAPTER_MIN_POWER=1 (tests) takes the integrated GPU instead, for low-end measurements
        f6->EnumAdapterByGpuPreference(0, std::getenv("PON_ADAPTER_MIN_POWER") ? DXGI_GPU_PREFERENCE_MINIMUM_POWER : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                       IID_PPV_ARGS(&adapter));
    }
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_))) &&
        FAILED(D3D12CreateDevice((adapter = nullptr).Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_)))) {
        LOGE("d3d12: no device");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    if (adapter) adapter->GetDesc1(&ad);
    LOGR("D3D12 adapter: %ls", adapter ? ad.Description : L"default");
    // LOCAL (PON): Streamline (DLSS, Reflex) on the native device; the queue through its device proxy and the swap chain
    // through its factory proxy (manual hooking guide 4.1). Any failure: the renderer goes on without it.
    sl_on_ = false;
    sl_dev_.Reset();
    sl_factory_.Reset();
    if (adapter && gpu::nvsl::Startup()) {
        gpu::nvsl::CheckAdapter(adapter.Get());
        if (gpu::nvsl::SetDevice(dev_.Get())) {
            ID3D12Device* pd = dev_.Get();
            IDXGIFactory2* pf = nullptr;
            factory_->QueryInterface(IID_PPV_ARGS(&pf));
            IDXGIFactory2* pf_base = pf;
            if (gpu::nvsl::Upgrade(reinterpret_cast<void**>(&pd)) && pf && gpu::nvsl::Upgrade(reinterpret_cast<void**>(&pf))) {
                sl_dev_.Attach(pd);
                sl_factory_.Attach(pf);
                sl_on_ = true;
            } else if (pd != dev_.Get()) {
                pd->Release();
            }
            if (pf_base) pf_base->Release();  // a proxy holds its own reference to the base
        }
        if (!sl_on_) gpu::nvsl::Shutdown();
    }
    if (adapter) gpu::nvsl::SaveCaps(adapter.Get());  // LOCAL (PON): gpu_caps.txt for the launcher (app/gpu_caps.h)
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    (sl_on_ ? sl_dev_ : dev_)->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_));
    if (queue_) {  // LOCAL (PON) agent/int: the native queue under Streamline's proxy (the proxy answers this IID with it)
        static const GUID kSlNative = {0xADEC44E2, 0x61F0, 0x45C3, {0xAD, 0x9F, 0x1B, 0x37, 0x37, 0x92, 0x84, 0xFF}};
        void* native = nullptr;
        if (sl_on_ && SUCCEEDED(queue_->QueryInterface(kSlNative, &native)) && native) {
            native_queue_.Attach(static_cast<ID3D12CommandQueue*>(native));
            LOGR("d3d12: native command queue under Streamline's proxy kept for DXGI / FidelityFX");
        } else {
            native_queue_ = queue_;
        }
    }
    ComPtr<IDXGIFactory5> f5;
    BOOL tear = FALSE;
    if (SUCCEEDED(factory_.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear));
    tearing_ = tear;
    return true;
}

bool D3D12Backend::CreateSwapChain(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (!swap_ && bb_w_ > 1 && IsIconic(hwnd)) {  // LOCAL (PON): made again (DLSS-G switch) while minimised: the size it had
        rc = {0, 0, LONG(bb_w_), LONG(bb_h_)};
    } else if (IsIconic(hwnd)) {  // LOCAL (PON): PON_BB_SIZE (see ResizeSwap) from the start for a minimised test window
        int fw = 0, fh = 0;
        if (const char* v = std::getenv("PON_BB_SIZE")) std::sscanf(v, "%dx%d", &fw, &fh);
        if (fw > 1 && fh > 1) rc = {0, 0, fw, fh};
    }
    bb_w_ = std::max<LONG>(rc.right - rc.left, 1);
    bb_h_ = std::max<LONG>(rc.bottom - rc.top, 1);
    // LOCAL (PON): DLSS-G attaches to a swap chain made while it is loaded, and costs a copy per frame when it is
    // loaded but off: loaded only when the settings ask for it (DLSS-G guide 4.0, 18.0)
    if (sl_on_) {
        gpu::nvsl::SetFgLoaded(DlssFgLoadWanted());  // LOCAL (PON) agent/int
        sl_fg_swap_ = gpu::nvsl::FgLoaded();
    }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = bb_w_;
    sd.Height = bb_h_;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    // LOCAL (PON) agent/int: FSR frame generation wraps a plain swap chain (not Streamline's proxy on top of it)
    const uint32_t owner = FgOwnerWanted();
    IDXGIFactory2* make = sl_on_ && owner != 2 ? static_cast<IDXGIFactory2*>(sl_factory_.Get()) : static_cast<IDXGIFactory2*>(factory_.Get());
    // LOCAL (PON) agent/int: Streamline's factory takes its proxy queue, DXGI's own factory the native one
    ID3D12CommandQueue* q = make == static_cast<IDXGIFactory2*>(factory_.Get()) ? native_queue_.Get() : queue_.Get();
#ifdef PON_UWP  // UWP PORT
    if (FAILED(uwp::CreateSwapChain(make, q, &sd, &sc1))) {
#else
    if (FAILED(make->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &sc1))) {
#endif
        LOGE("d3d12: no swap chain");
        return false;
    }
    if (owner == 2) LOGR("d3d12: swap chain %ux%u (plain, for FSR frame generation)", bb_w_, bb_h_);  // LOCAL (PON) agent/int
    else if (sl_on_) LOGR("d3d12: swap chain %ux%u through Streamline, DLSS-G %s", bb_w_, bb_h_, sl_fg_swap_ ? "attached" : "not loaded");
#ifndef PON_UWP
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
#endif
    sc1.As(&swap_);
    // LOCAL (PON) agent/int: FSR's proxy must hold the only reference to the real swap chain (sc1 would make the wrap fail
    // with code 3 and FFX would let the swap chain go: crash, run 20261223_045948_int_fgcycle)
    sc1.Reset();
    if (owner == 2 && fsr_ && !fsr_->WrapSwapChain(swap_)) {  // LOCAL (PON): FSR frame generation replaces the swap chain before its buffers are taken
        fsr_wrap_failed_ = true;
        if (!swap_) {  // FFX let it go: a plain one again, frame generation off (logged by fsr_backend)
            IDXGIFactory2* plain = sl_on_ ? static_cast<IDXGIFactory2*>(sl_factory_.Get()) : static_cast<IDXGIFactory2*>(factory_.Get());
#ifdef PON_UWP  // UWP PORT
            if (FAILED(uwp::CreateSwapChain(plain, native_queue_.Get(), &sd, &sc1)) || FAILED(sc1.As(&swap_))) {
#else
            if (FAILED(plain->CreateSwapChainForHwnd(sl_on_ ? queue_.Get() : native_queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1)) || FAILED(sc1.As(&swap_))) {
#endif
                LOGE("d3d12: no swap chain after FSR frame generation failed");
                return false;
            }
            LOGR("d3d12: swap chain %ux%u made again without FSR frame generation", bb_w_, bb_h_);
        }
    }
    return true;
}

uint32_t D3D12Backend::CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible,
                                  ComPtr<ID3D12DescriptorHeap>& out) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = t;
    hd.NumDescriptors = n;
    hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out));
    return dev_->GetDescriptorHandleIncrementSize(t);
}

void D3D12Backend::CreateBackBufferViews() {
    for (int i = 0; i < kFrames; i++) {
        swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
        dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), kRtvCount + i, rtv_inc_));
    }
}

void D3D12Backend::CreateHeaps() {
    srv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCount, true, srv_heap_);
    smp_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerCount, true, smp_heap_);
    rtv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvCount + kFrames, false, rtv_heap_);
    dsv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvCount, false, dsv_heap_);
    CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true, ui_heap_);
    for (uint32_t i = kRtvCount; i-- > 0;) free_rtv_.push_back(i);
    for (uint32_t i = kDsvCount; i-- > 0;) free_dsv_.push_back(i);
}

bool D3D12Backend::CreateRootSignature() {
    D3D12_DESCRIPTOR_RANGE ranges[3] = {};
    ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;  // LOCAL (PON): t4 = depth snapshot
    ranges[2].NumDescriptors = 1;
    ranges[2].BaseShaderRegister = 4;
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    ranges[1].NumDescriptors = 4;
    D3D12_ROOT_PARAMETER params[6] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1;
    for (int i = 0; i < 2; i++) {
        params[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[2 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
        params[2 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable.NumDescriptorRanges = 1;
    params[4].DescriptorTable.pDescriptorRanges = &ranges[2];
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;  // LOCAL (PON): b2, the motion pass's previous constants (objmv.h)
    params[5].Descriptor.ShaderRegister = 2;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 6;
    rsd.pParameters = params;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> rs;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &err))) return false;
    dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_));
    return true;
}

void D3D12Backend::CreateFrames() {
    for (auto& f : frames_) {
        dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd = BufferDesc(kUploadSize);
        dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&f.upload));
        f.upload->Map(0, nullptr, reinterpret_cast<void**>(&f.map));
    }
    dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cl_));
}

// gamma ramp as a 256 x 1 lookup
void D3D12Backend::CreateGammaLut() {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, 256, 1);
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&lut_));
}

void D3D12Backend::LoadSettings() {
    scale_ = app::RenderScale(guest_h_);
    up_factor_ = UpscaleFactor();
    scale_ *= up_factor_;  // LOCAL (PON) agent/int: DLSS / FSR draw the scene smaller
    texturedumper::Update();
    ext_ = g_extension.get();
    if (ext_) {
        ext_->Settings();
        ext_->Reset(*this);
    }
}

void D3D12Backend::Begin() {
    if (gt_.On(dev_.Get(), queue_.Get())) gt_.ListStart(cl_.Get());  // LOCAL (PON, agent perf)
    ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get(), smp_heap_.Get()};
    cl_->SetDescriptorHeaps(2, heaps);
    cl_->SetGraphicsRootSignature(root_.Get());
    {   // LOCAL (PON): t4 always valid
        uint32_t slot = AllocSrvSlots(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(nullptr, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
        cl_->SetGraphicsRootDescriptorTable(4, Gpu(srv_heap_.Get(), slot, srv_inc_));
        objmv_t4_ = Gpu(srv_heap_.Get(), slot, srv_inc_);  // LOCAL (PON)
    }
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
}

// LOCAL (ETM): the debug layer's errors into the log, the first few; without XBE_D3D12_DEBUG there is no queue
void D3D12Backend::LogDebugMessages() {
    ComPtr<ID3D12InfoQueue> q;
    if (!dev_ || FAILED(dev_.As(&q))) return;
    static int logged = 0;
    UINT64 n = q->GetNumStoredMessages();
    for (UINT64 i = 0; i < n && logged < 24; i++) {
        SIZE_T len = 0;
        if (FAILED(q->GetMessage(i, nullptr, &len)) || !len) continue;
        std::vector<uint8_t> buf(len);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(q->GetMessage(i, m, &len)) || m->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
        LOGE("d3d12: debug %d: %s", int(m->ID), m->pDescription);
        logged++;
    }
    q->ClearStoredMessages();
}

void D3D12Backend::Submit(bool wait) {
    last_vsc_gpu_ = 0;
    last_dc_gpu_ = 0;
    // LOCAL (ETM): a list that fails to close holds an invalid call, and running it removes the device
    // (DXGI_ERROR_INVALID_CALL). XBE_D3D12_DEBUG=1 names the call.
    gt_.ListEnd(cl_.Get());  // LOCAL (PON, agent perf)
    HRESULT closed = cl_->Close();
    if (FAILED(closed)) {
        LOG_FIRST(4, "d3d12: command list failed to close %08X, frame %llu", unsigned(closed), (unsigned long long)frame_);
        LogDebugMessages();
    }
    ID3D12CommandList* lists[] = {cl_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_.Get(), ++fence_value_);
    gt_.Submitted(fence_value_);  // LOCAL (PON, agent perf)
    Frame& f = CurrentFrame();
    f.fence = fence_value_;
    if (wait) {
        objmv_epoch_++;  // LOCAL (PON): objmv's recorded passes point into the buffers reused now
        WaitFence(fence_value_);
        f.alloc->Reset();
        f.garbage.clear();
        f.used = 0;
        f.srv = 0;
        view_sets_.clear();
        cl_->Reset(f.alloc.Get(), nullptr);
        Begin();
    }
}

// the GPU is idle after it: every report asked for so far is written, as a title waiting on one expects
void D3D12Backend::Flush() {
    Submit(true);
    DeliverReports();
}

void D3D12Backend::WaitFence(uint64_t value) {
    fence_->SetEventOnCompletion(value, event_);
    WaitForSingleObject(event_, INFINITE);
}

void D3D12Backend::SetFullViewport(uint32_t w, uint32_t h) {
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(w), LONG(h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    binds_ = {};
}

// one w x h colour target for a Blit, the draw's bound targets forgotten
void D3D12Backend::SetBlitTarget(D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h) {
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    SetFullViewport(w, h);
}

D3D12Backend::Alloc D3D12Backend::Upload(uint64_t size, uint64_t align) {
    Frame& f = CurrentFrame();
    g_perf.upload += size;
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) {
        f.used = o + size;
        return {f.upload.Get(), o, f.map + o, f.upload->GetGPUVirtualAddress() + o};
    }
    // too big for the ring: a buffer of its own, released with the frame
    g_perf.overflow++;
    ComPtr<ID3D12Resource> r;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    constexpr uint64_t kOwnAlign = 0x10000;  // a committed buffer's size granularity
    D3D12_RESOURCE_DESC bd = BufferDesc((size + kOwnAlign - 1) & ~(kOwnAlign - 1));
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                  IID_PPV_ARGS(&r));
    uint8_t* p = nullptr;
    r->Map(0, nullptr, reinterpret_cast<void**>(&p));
    f.garbage.push_back(r);
    return {r.Get(), 0, p, r->GetGPUVirtualAddress()};
}

uint32_t D3D12Backend::AllocSrvSlots(uint32_t n) {
    Frame& f = CurrentFrame();
    const uint32_t per = kSrvCount / kFrames;
    if (f.srv + n > per) {
        LOG_FIRST(4, "d3d12: descriptor ring wrapped within a frame");
        f.srv = 0;
        view_sets_.clear();
    }
    uint32_t i = uint32_t(frame_ % kFrames) * per + f.srv;
    f.srv += n;
    return i;
}

void D3D12Backend::Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) {
    if (cur == want) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = want;
    cl_->ResourceBarrier(1, &b);
    cur = want;
}

// a resized target gives back its view and its resources
void D3D12Backend::ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it) {
    if (bound_rt_ == &it->second || bound_ds_ == &it->second) bound_rt_ = bound_ds_ = nullptr;
    (it->second.depth ? free_dsv_ : free_rtv_).push_back(it->second.view);
    CurrentFrame().garbage.push_back(it->second.res);
    if (it->second.fb) CurrentFrame().garbage.push_back(it->second.fb);
    targets_.erase(it);
}

// LOCAL (ETM): ETM_SHADOW_RES, shadow target resolution factor
float EtmShadowRes() {
    static const float v = [] {
        const char* e = std::getenv("ETM_SHADOW_RES");
        return e ? std::clamp(float(std::atof(e)), 1.0f, 8.0f) : 6.0f;
    }();
    return v;
}

// LOCAL (ETM): ETM_FIX_SHADOWS=0 turns the shadow receiver depth bias off
bool EtmFixShadows() {
    static const bool on = [] {
        const char* e = std::getenv("ETM_FIX_SHADOWS");
        return !e || std::strcmp(e, "0") != 0;
    }();
    return on;
}

// LOCAL (ETM) 2026-12-17 floor strips A/B: ETM_FIX_SHADOWS=2 keeps the constant bias but drops the slope part (slope 2.0
// on a floor seen at a grazing angle pulls the receiver many depth steps forward, over pillar bases and feet).
bool EtmShadowNoSlope() {
    static const bool on = [] {
        const char* e = std::getenv("ETM_FIX_SHADOWS");
        return e && std::strcmp(e, "2") == 0;
    }();
    return on;
}

// LOCAL (ETM) 2026-12-17 floor strips A/B (diagnostic only): ETM_SHADOW_RECEIVERS=0 skips every shadow receiver draw
// (the projected silhouette pass of sub_00201B90). Strips gone with it = they are the game's projected shadows; still
// there = something else draws them.
bool EtmShadowReceiversOff();

// LOCAL (ETM) 2026-12-18: a shadow only lands on sides turned to its light (shaders.cpp etmface). ETM_SHADOW_FACING=0 = off,
// 2 = the other way round (wrong, kept to prove which is which)
uint32_t EtmShadowFacing() {
    static const uint32_t v = [] {
        const char* e = std::getenv("ETM_SHADOW_FACING");
        // LOCAL (PON): off by default. Path of Neo's receiver program (vs program 34) gates facing itself: it zeroes the
        // light-space UV on faces turned away from the light, so those faces read the mask's white corner. etmface on a
        // constant UV has no winding (0), which zeroed the sample; the receivers multiply the frame (DST_COLOR * src), so
        // walls and ceiling went black, flickering as Neo moved. ETM_SHADOW_FACING=1 restores ETM's behaviour.
        return e ? uint32_t(std::clamp(std::atoi(e), 0, 2)) : 0u;
    }();
    return v;
}

bool EtmShadowReceiversOff() {
    static const bool off = [] {
        const char* e = std::getenv("ETM_SHADOW_RECEIVERS");
        return e && std::strcmp(e, "0") == 0;
    }();
    return off;
}

// the host texture of a new target, at render scale or the extension's
bool D3D12Backend::CreateTargetResource(Target& t, const Surface& s) {
    float sc = scale_;
    if (ext_) ext_->MakeTarget(s, t.depth, t.gw, t.gh, sc, t.fmt);
    // LOCAL (ETM): the game's character shadow silhouettes are 256x256 and 128x128 R5G6B5 targets (research\shadows.md);
    // ETM_SHADOW_RES=n (default 6, 1 = off) makes them n times finer than the render scale, at most 4096 wide
    if (!t.depth && s.format == 5 && ((t.gw == 256 && t.gh == 256) || (t.gw == 128 && t.gh == 128))) {
        sc = std::max(sc, std::min(sc * EtmShadowRes(), 16.0f));  // 16 x 256 = 4096; both sizes keep one factor
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOGI("etm shadow: %ux%u R5G6B5 target at %ux%u host", t.gw, t.gh, uint32_t(std::lround(t.gw * sc)),
                 uint32_t(std::lround(t.gh * sc)));
        }
    }
    t.w = std::max(1u, uint32_t(std::lround(t.gw * sc)));
    t.h = std::max(1u, uint32_t(std::lround(t.gh * sc)));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_UNKNOWN, t.w, t.h);
    D3D12_CLEAR_VALUE cv{};
    if (t.depth) {
        td.Format = kDepthTypeless;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        cv.Format = kDepthFormat;
        cv.DepthStencil.Depth = kDepthFar;
        t.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    } else {
        td.Format = t.fmt;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        cv.Format = td.Format;
        t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.state, &cv,
                                                   IID_PPV_ARGS(&t.res)));
}

// a view from the free pool, cleared; false when the pool is empty
bool D3D12Backend::CreateTargetView(Target& t) {
    auto& pool = t.depth ? free_dsv_ : free_rtv_;
    if (pool.empty()) return false;
    t.view = pool.back();
    pool.pop_back();
    if (t.depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = kDepthFormat;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(t.res.Get(), &dv, Cpu(dsv_heap_.Get(), t.view, dsv_inc_));
        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_),
                                   D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, kDepthFar, 0, 0, nullptr);
    } else {
        dev_->CreateRenderTargetView(t.res.Get(), nullptr, Cpu(rtv_heap_.Get(), t.view, rtv_inc_));
        float black[4] = {0, 0, 0, 0};
        cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), black, 0, nullptr);
    }
    return true;
}

// a smaller depth surface laid on the depth buffer's memory is a target of its own
uint64_t D3D12Backend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    bool small_depth = depth && (gw != guest_w_ || gh != guest_h_);
    if (!small_depth) return key;
    return key | uint64_t(gw) << kKeyWidthShift | uint64_t(gh) << kKeyHeightShift;
}

// alt: the extension's bits of the key
D3D12Backend::TargetSlot D3D12Backend::FindTargetSlot(const Surface& s, bool depth, uint64_t alt) {
    TargetSlot slot;
    slot.data = mem::VirtualFromPhysical(s.data);
    SurfaceSize(s, slot.gw, slot.gh);
    slot.key = SizedTargetKey(slot.data, depth, slot.gw, slot.gh) | alt;
    slot.it = targets_.find(slot.key);
    slot.sized = slot.it != targets_.end() && slot.it->second.gw == slot.gw && slot.it->second.gh == slot.gh;
    return slot;
}

// the surface's target at its size, null when there is none
Target* D3D12Backend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint64_t alt = 0;
    if (ext_ && !ext_->TargetKey(s, depth, alt)) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, alt);
    if (!slot.sized) return nullptr;
    UpdateTargetUsed(slot.data);
    return &slot.it->second;
}

// the surface's target, made again at its size when that changed
Target* D3D12Backend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint64_t alt = 0;
    if (ext_ && !ext_->TargetKey(s, depth, alt)) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, alt);
    UpdateTargetUsed(slot.data);
    if (slot.sized) return &slot.it->second;
    if (slot.it != targets_.end()) ReleaseTarget(slot.it);
    Target t;
    t.depth = depth;
    t.gw = slot.gw;
    t.gh = slot.gh;
    if (!CreateTargetResource(t, s)) return nullptr;
    if (!lost_targets_.empty()) lost_targets_.erase(slot.data);  // LOCAL (PON) diagnosis
    g_perf.targets++;
    // an empty pool drops the new resource with t
    if (!CreateTargetView(t)) return nullptr;
    t.data = slot.data;
    t.surface_format = s.format;  // LOCAL (PON)
    t.bytes = GuestPitch(slot.gw) * slot.gh;
    if (depth) t.bytes = slot.gw * slot.gh * 4;
    t.epoch = DirtyEpoch(slot.data);
    t.sig = MemSig(slot.data, t.bytes);
    auto& ref = targets_[slot.key] = std::move(t);
    return &ref;
}

void D3D12Backend::UpdateTargetUsed(uint32_t data) {
    for (const UsedTarget& u : recent_used_) {
        if (u.data == data && u.frame == frame_) return;
    }
    target_used_[data] = frame_;
    recent_used_[recent_used_next_++ % recent_used_.size()] = {data, frame_};
}

bool D3D12Backend::BindTargets(const State& s) {
    Target* rt = EnsureTarget(s.rt, false);
    Target* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && hud_draw_) {  // LOCAL (PON) agent/hud: the HUD layer stands in for the scene target (HudClassify)
        if (LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);
        rt->drawn = true;
        if (rt->data == mv_scene_rt_ && HudEnsure(*rt)) {
            rt = &hud_c_;
            hud_dirty_ = true;
        } else {
            hud_draw_ = false;
        }
    }
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;
    if (!rt && !ds) return false;
    if (rt) {
        if (rt != &hud_c_ && LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);  // LOCAL (PON) agent/hud: not the layer
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rt->drawn = true;
    }
    if (ds) {
        Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        ds->drawn = true;
    }
    if (rt != bound_rt_ || ds != bound_ds_) {
        D3D12_CPU_DESCRIPTOR_HANDLE rh = rt ? Cpu(rtv_heap_.Get(), rt->view, rtv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        D3D12_CPU_DESCRIPTOR_HANDLE dh = ds ? Cpu(dsv_heap_.Get(), ds->view, dsv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        cl_->OMSetRenderTargets(rt ? 1 : 0, rt ? &rh : nullptr, FALSE, ds ? &dh : nullptr);
        bound_rt_ = rt;
        bound_ds_ = ds;
    }
    return true;
}

constexpr uint64_t kDepthCopyKey = ~0ull;  // DepthCopy's pipeline in blit_psos_

// DepthCopy's pipeline, kept in blit_psos_: writes depth only, always passing; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsureDepthCopyPipeline() {
    auto& pso = blit_psos_[kDepthCopyKey];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(kDepthHlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(kDepthHlsl, "psmain", "ps_5_0", h);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = root_.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable = TRUE;
    p.DepthStencilState.DepthEnable = TRUE;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.DSVFormat = kDepthFormat;
    p.SampleDesc.Count = 1;
    if (FAILED(dev_->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

// src's depth drawn into dst's depth buffer
void D3D12Backend::DrawDepthCopy(Target& src, Target& dst, ID3D12PipelineState* pso) {
    if (cap_.file) fprintf(cap_.file, "%04u depth copy %08X to %08X\n", cap_.i++, src.data, dst.data);
    Transition(src.res.Get(), src.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), dst.view, dsv_inc_);
    cl_->OMSetRenderTargets(0, nullptr, FALSE, &dh);
    SetFullViewport(dst.w, dst.h);
    uint32_t slot = AllocSrvSlots(1);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = kDepthRead;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src.res.Get(), &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    Alloc cb = Upload(256, 256);
    DrawFullScreen(pso, cb.gpu, slot);
    dst.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

// a depth buffer drawn as colour into another depth buffer's memory: copied as depth
bool D3D12Backend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube ||
        d.depth != 1) {
        return false;
    }
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    Target& dst = di->second;
    Target& src = si->second;
    ID3D12PipelineState* pso = EnsureDepthCopyPipeline();
    if (!pso) return false;
    DrawDepthCopy(src, dst, pso);
    return true;
}

// BGRA pixels into a new w x h texture, left as a shader resource
ComPtr<ID3D12Resource> D3D12Backend::CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w,
                                                        uint32_t h) {
    ComPtr<ID3D12Resource> tex;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, w, h);
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&tex));
    uint32_t row = UploadPitch(w * 4);
    Alloc a = Upload(uint64_t(row) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    for (uint32_t y = 0; y < h; y++) std::memcpy(a.cpu + size_t(y) * row, &px[size_t(y) * pitch], w * 4);
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Offset = a.off;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, w, h, 1, row};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(tex.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return tex;
}

// CPU pixels of a color surface into its host target, scaled
void D3D12Backend::UploadTarget(Target& t, const Surface& s) {
    g_perf.rtups++;
    TextureDesc d;
    if (!Describe(s.header, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    // after a Sync only the pixels the CPU changed go over the picture, which stays at render scale
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        LOG_FIRST(4, "d3d12: CPU pixels drawn over target %08X", t.data);
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    ComPtr<ID3D12Resource> tex = CreatePixelTexture(px, pitch, d.width, d.height);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    SetBlitTarget(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h);
    float uv[4] = {0, 0, 1, 1};
    float mul = 1 / t.range;
    Blit(tex.Get(), kBgra, uv, {.alpha = true, .mul = mul, .rtv = t.fmt, .over = over});
    CurrentFrame().garbage.push_back(tex);
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
}

// samplers_ key of the full screen passes' samplers, apart from the stage samplers' hashed keys
constexpr uint64_t kBlitSamplerKey = 0xB117;

// four clamp samplers: linear at slot 0, point at slots 1 to 3
uint32_t D3D12Backend::EnsureBlitSamplers() {
    uint64_t key = kBlitSamplerKey;
    auto it = samplers_.find(key);
    uint32_t si;
    if (it == samplers_.end()) {
        if (smp_used_ + 4 > kSamplerCount) {
            samplers_.clear();
            smp_used_ = 0;
        }
        si = smp_used_;
        smp_used_ += 4;
        for (int i = 0; i < 4; i++) {
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            dev_->CreateSampler(&sd, Cpu(smp_heap_.Get(), si + i, smp_inc_));
        }
        samplers_[key] = si;
    } else {
        si = it->second;
    }
    return si;
}

// the full screen triangle: cb at b0 and b1, views at srv_slot; without a sampler slot EnsureBlitSamplers gives it
void D3D12Backend::DrawFullScreen(ID3D12PipelineState* pso, D3D12_GPU_VIRTUAL_ADDRESS cb, uint32_t srv_slot,
                                  std::optional<uint32_t> sampler_slot) {
    binds_ = {};
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(0, cb);
    cl_->SetGraphicsRootConstantBufferView(1, cb);
    cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), srv_slot, srv_inc_));
    // without a slot the passes take the blit samplers, looked up at this point as they always were
    uint32_t si = sampler_slot ? *sampler_slot : EnsureBlitSamplers();
    cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), si, smp_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(3, 1, 0, 0);
}

void D3D12Backend::Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], const BlitOptions& o) {
    uint32_t slot = AllocSrvSlots(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    sv.Format = kBgra;
    dev_->CreateShaderResourceView(lut_.Get(), &sv, Cpu(srv_heap_.Get(), slot + 1, srv_inc_));
    uint32_t si = EnsureBlitSamplers();
    Alloc cb = Upload(256, 256);
    float c[8] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3],
                  o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f, float(o.taps), o.mul};
    std::memcpy(cb.cpu, c, sizeof(c));
    DrawFullScreen(EnsureBlitPipeline(o.rtv, o.over), cb.gpu, slot, si);
}

ID3DBlob* D3D12Backend::Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash) {
    // one source can hold several entry points
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    hash = Hash(src.data(), src.size(), entry_seed);
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.Get();
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    PerfScope perf_compile{g_perf.compile};
    g_perf.shaders++;
    // LOCAL (ETM): compiled shaders kept on disk (shadercache\<hash>.dxbc next to the exe, our own generated HLSL only, no
    // game data): the first use of each shader after a clean start no longer stalls the frame. ETM_SHADER_CACHE=0 is off.
    const bool disk_cache = ShaderDiskCache();
    std::filesystem::path cache_file;
    char name[64] = {};
    if (disk_cache) {
        snprintf(name, sizeof(name), "%016llx_%08x.dxbc", (unsigned long long)hash, unsigned(src.size()));
        cache_file = ShaderCacheDir() / name;
        if (FILE* f = _wfopen(cache_file.c_str(), L"rb")) {
            uint32_t head[3] = {};  // magic, D3DCompile version salt, blob size
            std::vector<uint8_t> blob;
            bool ok = fread(head, sizeof(head), 1, f) == 1 && head[0] == 0x31435445u && head[1] == uint32_t(D3D_COMPILER_VERSION) &&
                      head[2] > 0 && head[2] < (64u << 20);
            if (ok) {
                blob.resize(head[2]);
                ok = fread(blob.data(), 1, blob.size(), f) == blob.size();
            }
            fclose(f);
            ComPtr<ID3DBlob> cached;
            if (ok && SUCCEEDED(D3DCreateBlob(blob.size(), &cached))) {
                std::memcpy(cached->GetBufferPointer(), blob.data(), blob.size());
                g_perf.shaders--;  // not compiled
                blob_files_[hash] = name;  // LOCAL (ETM): for the pipeline manifest
                blobs_[hash] = cached;
                return cached.Get();
            }
        }
    }
    HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry, profile,
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (FAILED(hr)) {
        LOGE("d3d12: %s compile failed: %s", profile, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        LOGE("%s", src.c_str());
        blobs_[hash] = nullptr;
        return nullptr;
    }
    if (disk_cache && !cache_file.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cache_file.parent_path(), ec);
        std::filesystem::path tmp = cache_file;
        tmp += L".tmp";
        if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
            uint32_t head[3] = {0x31435445u, uint32_t(D3D_COMPILER_VERSION), uint32_t(code->GetBufferSize())};
            bool ok = fwrite(head, sizeof(head), 1, f) == 1 &&
                      fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), f) == code->GetBufferSize();
            fclose(f);
            if (ok) std::filesystem::rename(tmp, cache_file, ec);
            else std::filesystem::remove(tmp, ec);
            if (ok && !ec) blob_files_[hash] = name;  // LOCAL (ETM): for the pipeline manifest
        }
    }
    blobs_[hash] = code;
    return code.Get();
}

// a full screen pass's pipeline: solid, no culling, one target, writing all channels; callers set the blend
D3D12_GRAPHICS_PIPELINE_STATE_DESC D3D12Backend::FullScreenPipelineDesc(ID3DBlob* vs, ID3DBlob* ps,
                                                                        DXGI_FORMAT rtv) const {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    d.SampleDesc.Count = 1;
    return d;
}

ID3D12PipelineState* D3D12Backend::EnsureBlitPipeline(DXGI_FORMAT rtv, bool over) {
    auto& pso = blit_psos_[uint64_t(rtv) | uint64_t(over) << 32];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(kBlitHlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(kBlitHlsl, "psmain", "ps_5_0", h);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    if (over) {
        auto& blend = d.BlendState.RenderTarget[0];
        // premultiplied colour, the target keeps its alpha
        blend.BlendEnable = TRUE;
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
        blend.DestBlendAlpha = D3D12_BLEND_ONE;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    return pso.Get();
}

// Pass's pipeline for the shader, kept in blit_psos_; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsurePassPipeline(const char* hlsl, const char* entry, DXGI_FORMAT rtv,
                                                      float blend) {
    uint64_t seed = uint64_t(rtv) << 1 | (blend >= 0 ? 1 : 0);
    uint64_t source_seed = Hash(hlsl, std::strlen(hlsl), seed);
    auto& pso = blit_psos_[Hash(entry, std::strlen(entry), source_seed)];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(hlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(hlsl, entry, "ps_5_0", h);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    if (blend >= 0) {
        auto& b = d.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

void D3D12Backend::Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                        uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3],
                        const float p[8], float blend) {
    ID3D12PipelineState* pso = EnsurePassPipeline(hlsl, entry, rtv, blend);
    if (!pso) return;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = i < 3 && src[i] ? fmt[i] : kBgra;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(i < 3 ? src[i] : nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, p, 8 * sizeof(float));
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(w, h);
    if (blend >= 0) {
        float f[4] = {blend, blend, blend, blend};
        cl_->OMSetBlendFactor(f);
        binds_ = {};
    }
    DrawFullScreen(pso, cb.gpu, slot);
    bound_rt_ = bound_ds_ = nullptr;
}

// a copy of the target to read while drawing to it
ID3D12Resource* D3D12Backend::Feedback(Target& t) {
    if (!t.fb) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = t.res->GetDesc();
        td.Flags = D3D12_RESOURCE_FLAG_NONE;
        t.fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.fb_state, nullptr,
                                                 IID_PPV_ARGS(&t.fb)))) {
            return nullptr;
        }
    }
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(t.fb.Get(), t.res.Get());
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return t.fb.Get();
}

// the key's vertex attributes, ATTR0 to ATTR15 in register order; returns how many
uint32_t FillInputLayout(const PsoKey& k, D3D12_INPUT_ELEMENT_DESC el[16]) {
    uint32_t n = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        uint32_t e = k.elements[r];
        el[n++] = {"ATTR", r, DXGI_FORMAT(e & 0xFF), (e >> 8) & 0xFF, e >> 16,
                   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    }
    return n;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType(uint32_t topo) {
    switch (topo) {
        case 0: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        case 1: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

// a D3DCMP test on reversed depth: less and greater trade places
D3D12_COMPARISON_FUNC ReversedCmp(uint32_t v) {
    static const uint8_t mirror[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    return D3D12_COMPARISON_FUNC(mirror[Cmp(v) - 1] + 1);
}

void FillDepthStencilDesc(const PsoKey& k, D3D12_DEPTH_STENCIL_DESC& ds) {
    ds.DepthEnable = k.zen;
    ds.DepthWriteMask = k.zwrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds.DepthFunc = ReversedCmp(k.zfunc);
    // LOCAL (PON) diagnosis: PON_DIAG_NOZ_BLEND=1 drops the depth test of blended draws that write no depth
    static const bool noz = std::getenv("PON_DIAG_NOZ_BLEND") != nullptr;
    if (noz && k.blend && !k.zwrite) ds.DepthEnable = FALSE;
    ds.StencilEnable = k.sten;
    ds.StencilReadMask = UINT8(k.smask);
    ds.StencilWriteMask = UINT8(k.swmask);
    D3D12_DEPTH_STENCILOP_DESC so{StencilOp(k.sfail), StencilOp(k.szfail), StencilOp(k.spass), Cmp(k.sfunc)};
    ds.FrontFace = ds.BackFace = so;
}

// everything of the pipeline but its input layout
void D3D12Backend::FillPipelineDesc(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps,
                                    D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const {
    d.pRootSignature = root_.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = k.blend;
    b.SrcBlend = Blend(k.src, false);
    b.DestBlend = Blend(k.dst, false);
    b.BlendOp = BlendOp(k.op);
    b.SrcBlendAlpha = Blend(k.src, true);
    b.DestBlendAlpha = Blend(k.dst, true);
    b.BlendOpAlpha = BlendOp(k.op);
    b.RenderTargetWriteMask = UINT8(k.wmask);
    // LOCAL (PON) agent/hud: the HUD layer's passes (research/hud_status.md). The picture is C + T * scene; a draw makes
    // final' = Fs * s + Fd * final, so C' = Fs * s + Fd * C (the game's own blend on C, 0x200) and T' = Fd * T (0x100), plus
    // s * T where Fs is the destination colour (subtracted for its inverse). Alpha is not kept (T stands for it).
    if (k.wmask & 0x300) {
        b.BlendEnable = TRUE;
        if (!k.blend) {
            b.SrcBlend = (k.wmask & 0x100) ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
            b.DestBlend = D3D12_BLEND_ZERO;
            b.BlendOp = D3D12_BLEND_OP_ADD;
        } else if (k.wmask & 0x100) {
            const bool dc = k.src == kBlendDestColor, idc = k.src == 0x307;
            D3D12_BLEND_OP op = BlendOp(k.op);
            if (idc) op = op == D3D12_BLEND_OP_ADD ? D3D12_BLEND_OP_REV_SUBTRACT : D3D12_BLEND_OP_ADD;  // HudBlendOk: ADD or REVSUB
            b.SrcBlend = dc || idc ? D3D12_BLEND_DEST_COLOR : D3D12_BLEND_ZERO;
            b.DestBlend = Blend(k.dst, false);
            b.BlendOp = op;
        }
        b.SrcBlendAlpha = D3D12_BLEND_ZERO;
        b.DestBlendAlpha = D3D12_BLEND_ONE;
        b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = UINT8(k.wmask & 7);
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = k.fill == kFillWireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = k.cull ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = k.ccw;
    d.RasterizerState.DepthBias = k.zbias;
    d.RasterizerState.SlopeScaledDepthBias = k.zslope;
    d.RasterizerState.DepthClipEnable = TRUE;
    FillDepthStencilDesc(k, d.DepthStencilState);
    d.PrimitiveTopologyType = TopologyType(k.topo);
    d.NumRenderTargets = k.has_rt ? 1 : 0;
    d.RTVFormats[0] = k.has_rt ? DXGI_FORMAT(k.rtfmt) : DXGI_FORMAT_UNKNOWN;
    d.DSVFormat = k.has_ds ? kDepthFormat : DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
}

// a point is drawn as its whole console pixel, or a sprite as its square, by a geometry shader, solid, front facing
// and never culled
void D3D12Backend::ExpandPoints(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, bool sprite) {
    uint64_t hash;
    ID3DBlob* gs = Compile(sprite ? SpriteHlsl() : PointHlsl(), "main", "gs_5_0", hash);
    if (!gs) return;
    d.GS = {gs->GetBufferPointer(), gs->GetBufferSize()};
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = FALSE;
}

float D3D12Backend::TargetScale() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw) return 1;
    return float(t->w) / float(t->gw);
}

ID3D12PipelineState* D3D12Backend::EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, bool may_skip, bool* pending) {
    uint64_t h = Hash(&k, sizeof(k));
    auto it = psos_.find(h);
    if (it != psos_.end()) return it->second.Get();
    // LOCAL (ETM): made already by the boot pre-warm thread
    if (manifest_ || warm_thread_.joinable()) {
        std::lock_guard lock(warm_lock_);
        auto w = warm_ready_.find(h);
        if (w != warm_ready_.end()) {
            ID3D12PipelineState* got = w->second.Get();
            psos_[h] = std::move(w->second);
            warm_ready_.erase(w);
            app::pace::pso_prewarm_hits++;
            return got;
        }
    }
    // LOCAL (PON) agent/pso: made by the workers, or to be. Points take a geometry shader Compile makes here: not queued.
    if (!async_threads_.empty()) {
        bool queued = false;
        {
            std::unique_lock lock(async_lock_);
            auto r = async_psos_.find(h);
            if (r != async_psos_.end()) {
                ComPtr<ID3D12PipelineState> got = std::move(r->second);
                async_psos_.erase(r);
                lock.unlock();
                if (got) RecordPso(k, h);
                SkipDone(h, "pipeline");
                psos_[h] = got;
                return got.Get();
            }
            queued = async_pending_.count(h) != 0;
            if (!queued && may_skip && k.topo != uint32_t(Topology::Points)) {
                async_pending_.insert(h);
                AsyncJob j;
                j.h = h;
                j.k = k;
                j.vs = vs;
                j.ps = ps;
                async_jobs_.push_back(std::move(j));
                async_cv_.notify_one();
                queued = true;
            }
        }
        if (queued && may_skip) {
            if (pending) *pending = true;
            SkipNote(h);
            return nullptr;
        }
        if (queued && AsyncWait(h)) return EnsurePipeline(k, vs, ps, false, pending);
        // not started: made here below
    }
    D3D12_INPUT_ELEMENT_DESC el[16];
    uint32_t n = FillInputLayout(k, el);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.InputLayout = {el, n};
    FillPipelineDesc(k, vs, ps, d);
    if (k.topo == uint32_t(Topology::Points)) ExpandPoints(d, k.sprite);
    ComPtr<ID3D12PipelineState> pso;
    g_perf.psos++;
    auto pso_t = app::pace::Clock::now();  // LOCAL (ETM): pace line, pipeline creation on the render thread
    HRESULT hr = dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (diag::Perf()) {
        uint64_t us = app::pace::Us(pso_t);
        app::pace::pso_creates++;
        app::pace::pso_us += us;
        app::pace::Max(app::pace::pso_max, us);
    }
    if (SUCCEEDED(hr)) RecordPso(k, h);  // LOCAL (ETM)
    if (FAILED(hr))  // LOCAL (ETM): say why, a removed device fails every one after it
    {
        LOGE("d3d12: pipeline creation failed %08X, device %08X", unsigned(hr), unsigned(dev_->GetDeviceRemovedReason()));
        LogDebugMessages();
    }
    psos_[h] = pso;
    return pso.Get();
}

// LOCAL (PON) agent/pso: a pipeline or shader the frame did not have stalled the render thread for its creation (a
// hitch when a new effect first shows). Draws into the title's frame buffers now skip it for the frames the workers take
// to make it; draws into any other target (cube maps, light and blur passes, the glow) wait for it as before, since
// they feed later frames. PON_ASYNC_PSO=0: everything made on the render thread as before.
static bool AsyncPsoOn() {
    static const bool on = [] { const char* v = std::getenv("PON_ASYNC_PSO"); return !v || std::strcmp(v, "0") != 0; }();
    return on;
}

void D3D12Backend::StartAsync() {
    if (!AsyncPsoOn() || !async_threads_.empty()) return;
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const unsigned n = std::clamp(hw / 4, 1u, 4u);
    async_stop_ = false;
    for (unsigned i = 0; i < n; i++) async_threads_.emplace_back([this] { AsyncWorker(); });
    LOGI("d3d12: %u pipeline workers (PON_ASYNC_PSO=0 for the render thread only)", n);
}

void D3D12Backend::StopAsync() {
    {
        std::lock_guard lock(async_lock_);
        async_stop_ = true;
        async_jobs_.clear();
    }
    async_cv_.notify_all();
    async_done_cv_.notify_all();
    for (auto& t : async_threads_) t.join();
    async_threads_.clear();
}

void D3D12Backend::AsyncWorker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        AsyncJob j;
        {
            std::unique_lock lock(async_lock_);
            async_cv_.wait(lock, [&] { return async_stop_ || !async_jobs_.empty(); });
            if (async_stop_) return;
            j = std::move(async_jobs_.front());
            async_jobs_.pop_front();
        }
        if (!j.src.empty()) {
            ComPtr<ID3DBlob> code, err;
            std::string file;
            if (FAILED(D3DCompile(j.src.data(), j.src.size(), nullptr, nullptr, nullptr, j.entry.c_str(), j.profile.c_str(),
                                  D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err))) {
                LOGE("d3d12: %s compile failed: %s", j.profile.c_str(), err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
                code = nullptr;
            } else if (!j.file.empty()) {  // the disk cache file as Compile writes it
                const std::filesystem::path cache_file = ShaderCacheDir() / j.file;
                std::error_code ec;
                std::filesystem::create_directories(cache_file.parent_path(), ec);
                std::filesystem::path tmp = cache_file;
                tmp += L".tmp";
                if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
                    uint32_t head[3] = {0x31435445u, uint32_t(D3D_COMPILER_VERSION), uint32_t(code->GetBufferSize())};
                    bool ok = fwrite(head, sizeof(head), 1, f) == 1 &&
                              fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), f) == code->GetBufferSize();
                    fclose(f);
                    if (ok) std::filesystem::rename(tmp, cache_file, ec);
                    else std::filesystem::remove(tmp, ec);
                    if (ok && !ec) file = j.file;
                }
            }
            std::lock_guard lock(async_lock_);
            async_blobs_[j.h] = {code, file};
            async_done_at_[j.h] = app::pace::Clock::now();
            async_pending_.erase(j.h);
        } else {
            D3D12_INPUT_ELEMENT_DESC el[16];
            uint32_t n = FillInputLayout(j.k, el);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.InputLayout = {el, n};
            FillPipelineDesc(j.k, j.vs.Get(), j.ps.Get(), d);
            ComPtr<ID3D12PipelineState> pso;
            if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
                LOGE("d3d12: pipeline creation failed on a worker");
                pso = nullptr;
            }
            std::lock_guard lock(async_lock_);
            async_psos_[j.h] = pso;
            async_done_at_[j.h] = app::pace::Clock::now();
            async_pending_.erase(j.h);
        }
        async_done_cv_.notify_all();
    }
}

bool D3D12Backend::AsyncWait(uint64_t h) {
    std::unique_lock lock(async_lock_);
    if (!async_pending_.count(h)) return async_psos_.count(h) || async_blobs_.count(h);
    for (auto it = async_jobs_.begin(); it != async_jobs_.end(); ++it) {
        if (it->h != h) continue;
        async_jobs_.erase(it);
        async_pending_.erase(h);
        return false;
    }
    auto t = app::pace::Clock::now();
    async_done_cv_.wait(lock, [&] { return async_stop_ || !async_pending_.count(h); });
    if (diag::Perf()) app::pace::Max(app::pace::pso_max, app::pace::Us(t));  // a wait on the render thread, as a creation was
    return !async_stop_;
}

// the title's frame buffers: the surfaces it presented lately, and the HUD layer drawn over them
bool D3D12Backend::MainFrameDraw() const {
    if (!bound_rt_) return false;
    if (bound_rt_ == &hud_c_) return true;
    for (uint32_t d : frame_data_)
        if (d && d == bound_rt_->data) return true;
    return false;
}

void D3D12Backend::SkipNote(uint64_t h) {
    async_skipped_++;
    auto [it, fresh] = skips_.try_emplace(h);
    if (fresh) it->second.since = app::pace::Clock::now();
    it->second.draws++;
}

void D3D12Backend::SkipDone(uint64_t h, const char* what) {
    async_made_++;
    app::pace::Clock::time_point done = app::pace::Clock::now();
    {
        std::lock_guard lock(async_lock_);
        auto d = async_done_at_.find(h);
        if (d != async_done_at_.end()) {
            done = d->second;
            async_done_at_.erase(d);
        }
    }
    auto it = skips_.find(h);
    if (it == skips_.end()) return;
    // from the first skipped draw to the worker's finish (not to the next draw that asks, which can be much later)
    const double ms = std::max(0.0, std::chrono::duration<double, std::milli>(done - it->second.since).count());
    async_wait_max_ms_ = std::max(async_wait_max_ms_, ms);
    LOG_FIRST(200, "pso async: %s %016llx ready after %.1f ms, %u draws skipped meanwhile", what, (unsigned long long)h, ms,
              it->second.draws);
    skips_.erase(it);
}

ID3DBlob* D3D12Backend::CompileFor(const std::string& src, const char* entry, const char* profile, uint64_t& hash,
                                   bool may_skip, bool* pending) {
    if (async_threads_.empty()) return Compile(src, entry, profile, hash);
    // the hash as Compile makes it
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    hash = Hash(src.data(), src.size(), entry_seed);
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.Get();
    bool queued = false;
    {
        std::unique_lock lock(async_lock_);
        auto r = async_blobs_.find(hash);
        if (r != async_blobs_.end()) {
            ComPtr<ID3DBlob> code = std::move(r->second.first);
            std::string file = std::move(r->second.second);
            async_blobs_.erase(r);
            lock.unlock();
            if (!file.empty()) blob_files_[hash] = file;
            blobs_[hash] = code;
            SkipDone(hash, "shader");
            return code.Get();
        }
        queued = async_pending_.count(hash) != 0;
    }
    if (queued && !may_skip) {
        if (AsyncWait(hash)) return CompileFor(src, entry, profile, hash, false, pending);
        return Compile(src, entry, profile, hash);  // taken off the queue
    }
    char name[64] = {};
    snprintf(name, sizeof(name), "%016llx_%08x.dxbc", (unsigned long long)hash, unsigned(src.size()));
    // on disk: Compile reads it here, as before (no compiler run)
    if (!queued && (!may_skip || (ShaderDiskCache() && std::filesystem::exists(ShaderCacheDir() / name))))
        return Compile(src, entry, profile, hash);
    if (!queued) {
        std::lock_guard lock(async_lock_);
        async_pending_.insert(hash);
        AsyncJob j;
        j.h = hash;
        j.src = src;
        j.entry = entry;
        j.profile = profile;
        if (ShaderDiskCache()) j.file = name;
        async_jobs_.push_back(std::move(j));
        async_cv_.notify_one();
    }
    if (pending) *pending = true;
    SkipNote(hash);
    return nullptr;
}

// LOCAL (ETM): reads the pipeline manifest, opens it to add to, and makes its pipelines on a background thread so the
// first draws of a level find them ready (research\perf\pacing.md). The driver's own cache makes repeats cheap; the
// point is that none of it runs on the render thread in the middle of a frame.
void D3D12Backend::StartPsoPrewarm() {
    if (!PsoPrewarm() || manifest_) return;
    std::error_code ec;
    std::filesystem::create_directories(ShaderCacheDir(), ec);
    const std::filesystem::path file = ShaderCacheDir() / "pso_manifest.bin";
    std::vector<ManifestRecord> records;
    bool valid = false;
    if (FILE* f = _wfopen(file.c_str(), L"rb")) {
        uint32_t head[3] = {};
        valid = fread(head, sizeof(head), 1, f) == 1 && head[0] == kManifestMagic && head[1] == kManifestVersion &&
                head[2] == sizeof(ManifestRecord);
        ManifestRecord r;
        while (valid && records.size() < kManifestMax && fread(&r, sizeof(r), 1, f) == 1) {
            r.vs[31] = r.ps[31] = 0;
            if (manifest_keys_.insert(Hash(&r.key, sizeof(r.key))).second) records.push_back(r);
        }
        if (records.size() >= kManifestMax) valid = false;
        fclose(f);
    }
    if (!valid) {
        records.clear();
        manifest_keys_.clear();
        manifest_ = _wfopen(file.c_str(), L"wb");
        if (manifest_) {
            uint32_t head[3] = {kManifestMagic, kManifestVersion, uint32_t(sizeof(ManifestRecord))};
            fwrite(head, sizeof(head), 1, manifest_);
            fflush(manifest_);
        }
    } else {
        manifest_ = _wfopen(file.c_str(), L"ab");
    }
    LOGI("d3d12: pipeline pre-warm: %zu pipelines in the manifest", records.size());
    if (!records.empty()) warm_thread_ = std::thread([this, r = std::move(records)]() mutable { PrewarmPsos(std::move(r)); });
}

void D3D12Backend::PrewarmPsos(std::vector<ManifestRecord> records) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    auto start = app::pace::Clock::now();
    std::unordered_map<std::string, ComPtr<ID3DBlob>> blobs;
    // a shader cache file as Compile writes it: magic, compiler version, size, bytes
    auto load = [&](const char* name) -> ID3DBlob* {
        auto it = blobs.find(name);
        if (it != blobs.end()) return it->second.Get();
        ComPtr<ID3DBlob> blob;
        if (FILE* f = _wfopen((ShaderCacheDir() / name).c_str(), L"rb")) {
            uint32_t head[3] = {};
            if (fread(head, sizeof(head), 1, f) == 1 && head[0] == 0x31435445u &&
                head[1] == uint32_t(D3D_COMPILER_VERSION) && head[2] > 0 && head[2] < (64u << 20) &&
                SUCCEEDED(D3DCreateBlob(head[2], &blob)) &&
                fread(blob->GetBufferPointer(), 1, head[2], f) != head[2]) {
                blob = nullptr;
            }
            fclose(f);
        }
        return (blobs[name] = blob).Get();
    };
    uint32_t made = 0, failed = 0, skipped = 0;
    for (const ManifestRecord& r : records) {
        if (warm_stop_) break;
        // points and sprites take a geometry shader that Compile makes on the render thread
        if (r.key.topo == uint32_t(Topology::Points)) {
            skipped++;
            continue;
        }
        ID3DBlob* vs = load(r.vs);
        ID3DBlob* ps = load(r.ps);
        if (!vs || !ps) {
            skipped++;
            continue;
        }
        D3D12_INPUT_ELEMENT_DESC el[16];
        uint32_t n = FillInputLayout(r.key, el);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.InputLayout = {el, n};
        FillPipelineDesc(r.key, vs, ps, d);
        ComPtr<ID3D12PipelineState> pso;
        if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
            failed++;
            continue;
        }
        made++;
        app::pace::pso_prewarmed++;
        std::lock_guard lock(warm_lock_);
        warm_ready_.emplace(Hash(&r.key, sizeof(r.key)), std::move(pso));
    }
    LOGI("d3d12: pipeline pre-warm: %u made, %u skipped, %u failed in %.0f ms", made, skipped, failed,
         app::pace::Us(start) / 1000.0);
}

void D3D12Backend::RecordPso(const PsoKey& k, uint64_t h) {
    std::lock_guard mlock(manifest_lock_);  // LOCAL (PON) agent/shaders: the prep adds to it too
    if (!manifest_ || k.topo == uint32_t(Topology::Points) || !manifest_keys_.insert(h).second) return;
    auto v = blob_files_.find(k.vs), p = blob_files_.find(k.ps);
    if (v == blob_files_.end() || p == blob_files_.end()) return;
    ManifestRecord r{};
    r.key = k;
    snprintf(r.vs, sizeof(r.vs), "%s", v->second.c_str());
    snprintf(r.ps, sizeof(r.ps), "%s", p->second.c_str());
    fwrite(&r, sizeof(r), 1, manifest_);
    fflush(manifest_);
}

// LOCAL (PON) agent/shaders: what a shader is made from, once per shader, for the collection runs (PON_SHADER_RECIPES=1).
// recipes.bin keeps the microcode itself: it stays on our PC; tools/make_shader_manifest.py turns it into the shipped
// manifest, which names where the microcode lies in the player's own game files instead.
void D3D12Backend::RecordVsRecipe(const State& s, const Assembled& a, const DrawShaders& sh) {
    if (sh.sprite || !recipe_keys_.insert(sh.vh).second) return;  // sprites: points, never pre-warmed
    VsRecipeHead r{};
    r.tag = kRecipeVs;
    r.flags = (sh.prog ? kRecipeProg : 0) | (sh.quad ? kRecipeQuad : 0) | (a.pretransformed ? kRecipePre : 0);
    r.hash = sh.vh;
    r.decode = a.decode;
    r.regs = a.regs;
    if (sh.prog) {
        r.prog_hash = s.vs->hash;
        r.words = uint32_t(s.vs->program.size());
    } else {
        r.fk = sh.fk;
    }
    fwrite(&r, sizeof(r), 1, recipes_);
    if (r.words) fwrite(s.vs->program.data(), 4, r.words, recipes_);
    fflush(recipes_);
}

void D3D12Backend::RecordPsRecipe(const PixelKey& pk, uint64_t ph) {
    if (!recipe_keys_.insert(ph ^ kPixelKeySalt).second) return;
    uint32_t tag[2] = {kRecipePs, uint32_t(sizeof(PixelKey))};
    fwrite(tag, sizeof(tag), 1, recipes_);
    fwrite(&ph, 8, 1, recipes_);
    fwrite(&pk, sizeof(pk), 1, recipes_);
    fflush(recipes_);
}

namespace {
// a file of the player's game: from the mounted disc image, else the extracted folder (D:)
bool ReadGameFile(const std::string& rel, std::vector<uint8_t>& out) {
    if (const kernel::Disc* disc = kernel::MountedDisc()) {
        if (disc->Load(rel, out)) return true;
        std::string back = rel;
        std::replace(back.begin(), back.end(), '/', '\\');
        if (disc->Load(back, out)) return true;
    }
    const std::string& dir = kernel::GameDir();
    if (dir.empty()) return false;
    FILE* f = _wfopen((std::filesystem::u8path(dir) / std::filesystem::u8path(rel)).c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(size_t(std::max(0L, n)));
    bool ok = n >= 0 && fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}
bool PrepOn() {
    static const bool on = [] { const char* v = std::getenv("PON_SHADER_PREP"); return !v || std::strcmp(v, "0") != 0; }();
    return on;
}
}  // namespace

// the shipped manifest, once per manifest and compiler: its stamp in the cache says it was done
void D3D12Backend::StartShaderPrep() {
    if (!PrepOn() || !ShaderDiskCache()) return;
    std::filesystem::path file;
    if (const char* v = std::getenv("PON_SHADER_MANIFEST"); v && *v) file = std::filesystem::u8path(v);
    else file = app::ExeDir() / "pon_shaders.manifest";
    std::vector<uint8_t> bytes;
    if (FILE* f = _wfopen(file.c_str(), L"rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) bytes.insert(bytes.end(), buf, buf + n);
        fclose(f);
    }
    if (bytes.size() < 36) {
        LOGI("shader prep: no manifest at %s", file.string().c_str());
        return;
    }
    char stamp[64];
    snprintf(stamp, sizeof(stamp), "prep2_%016llx_%08x.done", (unsigned long long)Hash(bytes.data(), bytes.size()),
             unsigned(D3D_COMPILER_VERSION));
    std::error_code ec;
    if (std::filesystem::exists(ShaderCacheDir() / stamp, ec)) {
        LOGI("shader prep: done before (%s), the pre-warm has it", stamp);
        return;
    }
    prep_thread_ = std::thread([this, file, s = std::string(stamp)] { ShaderPrep(file, s); });
}

void D3D12Backend::ShaderPrep(std::filesystem::path file, std::string stamp) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    auto start = app::pace::Clock::now();
    std::vector<uint8_t> m;
    if (FILE* f = _wfopen(file.c_str(), L"rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) m.insert(m.end(), buf, buf + n);
        fclose(f);
    }
    size_t at = 0;
    auto take = [&](void* out, size_t n) {
        if (at + n > m.size()) return false;
        std::memcpy(out, m.data() + at, n);
        at += n;
        return true;
    };
    uint32_t head[9] = {};
    if (!take(head, sizeof(head)) || head[0] != kShipMagic || head[1] != kShipVersion || head[2] != sizeof(PixelKey) ||
        head[3] != sizeof(PsoKey) || head[4] != sizeof(FixedKey)) {
        LOGW("shader prep: %s does not fit this build (sizes %u %u %u)", file.string().c_str(), head[2], head[3], head[4]);
        return;
    }
    g_prep_running = true;
    struct PrepEnd { ~PrepEnd() { g_prep_running = false; } } prep_end;
    const uint32_t nfiles = head[5], nvs = head[6], nps = head[7], npso = head[8];
    // the game files the microcode lies in; the game may still be starting (D: is mounted by the boot)
    std::vector<std::vector<uint8_t>> files(nfiles);
    std::vector<std::string> names(nfiles);
    std::vector<uint32_t> sizes(nfiles);
    for (uint32_t i = 0; i < nfiles; i++) {
        uint32_t fh[2];
        if (!take(fh, sizeof(fh)) || at + fh[1] > m.size()) return;
        sizes[i] = fh[0];
        names[i].assign(reinterpret_cast<const char*>(m.data() + at), fh[1]);
        at += fh[1];
    }
    for (int i = 0; i < 600 && !prep_stop_ && kernel::GameDir().empty() && !kernel::MountedDisc(); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint32_t missing_files = 0;
    for (uint32_t i = 0; i < nfiles; i++)
        if (!ReadGameFile(names[i], files[i]) || files[i].size() != sizes[i]) {
            files[i].clear();
            missing_files++;
            LOGW("shader prep: game file %s missing or another size", names[i].c_str());
        }
    struct Job {
        uint64_t hash;
        std::string src;
        const char* profile;
    };
    std::vector<Job> jobs;
    std::unordered_map<uint64_t, uint64_t> remap;  // the manifest's shader hash to this build's
    uint32_t bad = 0, changed = 0;
    for (uint32_t i = 0; i < nvs; i++) {
        VsRecipeHead r;
        if (!take(&r, sizeof(r))) return;
        std::vector<uint32_t> words;
        bool ok = true;
        if (r.flags & kRecipeProg) {
            for (uint32_t c = 0; c < r.words; c++) {
                uint32_t ch[3];  // file, byte offset, dwords
                if (!take(ch, sizeof(ch))) return;
                if (ch[0] >= nfiles || files[ch[0]].empty() || uint64_t(ch[1]) + uint64_t(ch[2]) * 4 > files[ch[0]].size()) {
                    ok = false;
                    continue;
                }
                const uint8_t* p = files[ch[0]].data() + ch[1];
                size_t was = words.size();
                words.resize(was + ch[2]);
                std::memcpy(words.data() + was, p, size_t(ch[2]) * 4);
            }
            if (ok && (Hash(words.data(), words.size() * 4) | 1) != r.prog_hash) ok = false;
        }
        if (!ok) {
            bad++;
            continue;
        }
        // the DLSS / FSR motion pass's copy of a program (ObjMvVs): it was compiled on the render thread at the draw's first
        // motion pass, 100 ms and more each for the skinned ones (the 0.6-1.6 s frames at level start and ~30 s in)
        if ((r.flags & kRecipeProg) && !(r.flags & (kRecipeQuad | kRecipePre))) {
            std::string mv = ObjMvVertexHlsl(VertexProgramHlsl(words, uint16_t(r.regs), r.decode));
            if (!mv.empty()) {
                mv = ReversedDepthHlsl(std::move(mv));
                uint64_t mh = CompileHash(mv, "main", "vs_5_0");
                jobs.push_back({mh, std::move(mv), "vs_5_0"});
            }
        }
        std::string src = RecipeVertexHlsl(r.flags, words, r.regs, r.decode, r.fk);
        uint64_t h = CompileHash(src, "main", "vs_5_0");
        if (h != r.hash) changed++;
        remap[r.hash] = h;
        jobs.push_back({h, std::move(src), "vs_5_0"});
    }
    for (uint32_t i = 0; i < nps; i++) {
        uint64_t mh;
        PixelKey pk;
        if (!take(&mh, 8) || !take(&pk, sizeof(pk))) return;
        std::string src = PixelHlsl(pk);
        if (!pk.quad)  // the motion pass's reactive copies (ObjMvReactivePs): additive or not, alpha scaled or not
            for (int mode = 0; mode < 2; mode++)
                for (int as = 0; as < 2; as++) {
                    std::string rs = ObjMvReactiveHlsl(src, mode, as != 0);
                    if (rs.empty()) continue;
                    uint64_t rh = CompileHash(rs, "main", "ps_5_0");
                    jobs.push_back({rh, std::move(rs), "ps_5_0"});
                }
        uint64_t h = CompileHash(src, "main", "ps_5_0");
        if (h != mh) changed++;
        remap[mh] = h;
        jobs.push_back({h, std::move(src), "ps_5_0"});
    }
    for (int kind = 0; kind < 2; kind++) {  // the motion pass's own pixel shaders (ObjMvPs, not dumping)
        std::string ms = kind == 0 ? ObjMvPixelHlsl(false) : ObjMvSentinelHlsl(false);
        uint64_t h = CompileHash(ms, "main", "ps_5_0");
        jobs.push_back({h, std::move(ms), "ps_5_0"});
    }
    std::vector<PsoKey> keys(npso);
    for (uint32_t i = 0; i < npso; i++)
        if (!take(&keys[i], sizeof(PsoKey))) return;
    {  // one job per shader: two workers must never write the same cache file
        std::unordered_set<uint64_t> seen;
        std::vector<Job> unique;
        for (Job& j : jobs)
            if (seen.insert(j.hash).second) unique.push_back(std::move(j));
        jobs = std::move(unique);
    }
    g_prep_total = uint32_t(jobs.size() + keys.size());
    LOGI("shader prep: %zu shaders and %u pipelines to make (%u unreadable, %u differ from the collection, %u game files missing)",
         jobs.size(), npso, bad, changed, missing_files);

    // compiled on this PC's cores, below normal priority: the game runs meanwhile
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    unsigned nthreads = std::clamp(hw / 2, 1u, 12u);
    if (const char* v = std::getenv("PON_SHADER_PREP_THREADS")) nthreads = std::clamp(unsigned(std::atoi(v)), 1u, 32u);
    std::mutex lock;
    std::unordered_map<uint64_t, std::pair<ComPtr<ID3DBlob>, std::string>> made;  // hash to blob and its cache file
    std::atomic<size_t> next{0};
    std::atomic<uint32_t> compiled{0}, from_disk{0}, failed{0};
    auto run = [&](auto&& body, size_t count) {
        next = 0;
        std::vector<std::thread> pool;
        for (unsigned t = 0; t < nthreads; t++)
            pool.emplace_back([&] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                for (size_t i; !prep_stop_ && (i = next++) < count;) {
                    body(i);
                    g_prep_done++;
                }
            });
        for (auto& t : pool) t.join();
    };
    std::filesystem::create_directories(ShaderCacheDir());
    run([&](size_t i) {
        const Job& j = jobs[i];
        char name[64];
        snprintf(name, sizeof(name), "%016llx_%08x.dxbc", (unsigned long long)j.hash, unsigned(j.src.size()));
        const std::filesystem::path cache_file = ShaderCacheDir() / name;
        ComPtr<ID3DBlob> code;
        if (FILE* f = _wfopen(cache_file.c_str(), L"rb")) {  // made before (an earlier start cut short, or a play)
            uint32_t h[3] = {};
            if (fread(h, sizeof(h), 1, f) == 1 && h[0] == 0x31435445u && h[1] == uint32_t(D3D_COMPILER_VERSION) && h[2] > 0 &&
                h[2] < (64u << 20) && SUCCEEDED(D3DCreateBlob(h[2], &code)) && fread(code->GetBufferPointer(), 1, h[2], f) != h[2])
                code = nullptr;
            fclose(f);
        }
        if (code) {
            from_disk++;
        } else {
            ComPtr<ID3DBlob> err;
            if (FAILED(D3DCompile(j.src.data(), j.src.size(), nullptr, nullptr, nullptr, "main", j.profile,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err))) {
                failed++;
                return;
            }
            compiled++;
            std::filesystem::path tmp = cache_file;
            tmp += L".prep.tmp";
            if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
                uint32_t h[3] = {0x31435445u, uint32_t(D3D_COMPILER_VERSION), uint32_t(code->GetBufferSize())};
                bool ok = fwrite(h, sizeof(h), 1, f) == 1 &&
                          fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), f) == code->GetBufferSize();
                fclose(f);
                std::error_code ec;
                if (ok) std::filesystem::rename(tmp, cache_file, ec);
                else std::filesystem::remove(tmp, ec);
            }
        }
        std::lock_guard l(lock);
        made[j.hash] = {code, name};
    }, jobs.size());
    const double shader_ms = app::pace::Us(start) / 1000.0;

    // the pipelines: made now (the driver keeps them in its own cache too), handed to the draws through warm_ready_,
    // and written to pso_manifest.bin so every later start's pre-warm makes them from the disk cache
    std::atomic<uint32_t> psos{0}, pso_skip{0}, pso_fail{0};
    run([&](size_t i) {
        PsoKey k = keys[i];
        auto v = remap.find(k.vs), p = remap.find(k.ps);
        if (v == remap.end() || p == remap.end() || k.topo == uint32_t(Topology::Points)) {
            pso_skip++;
            return;
        }
        k.vs = v->second;
        k.ps = p->second;
        std::pair<ComPtr<ID3DBlob>, std::string> vs, ps;
        {
            std::lock_guard l(lock);
            auto a = made.find(k.vs), b = made.find(k.ps);
            if (a == made.end() || b == made.end()) {
                pso_skip++;
                return;
            }
            vs = a->second;
            ps = b->second;
        }
        const uint64_t h = Hash(&k, sizeof(k));
        {
            std::lock_guard ml(manifest_lock_);
            if (manifest_keys_.count(h)) {  // in the manifest already: the pre-warm makes it
                pso_skip++;
                return;
            }
        }
        D3D12_INPUT_ELEMENT_DESC el[16];
        uint32_t n = FillInputLayout(k, el);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.InputLayout = {el, n};
        FillPipelineDesc(k, vs.first.Get(), ps.first.Get(), d);
        ComPtr<ID3D12PipelineState> pso;
        if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
            pso_fail++;
            return;
        }
        psos++;
        {
            std::lock_guard wl(warm_lock_);
            warm_ready_.emplace(h, std::move(pso));
        }
        std::lock_guard ml(manifest_lock_);
        if (manifest_ && manifest_keys_.insert(h).second) {
            ManifestRecord r{};
            r.key = k;
            snprintf(r.vs, sizeof(r.vs), "%s", vs.second.c_str());
            snprintf(r.ps, sizeof(r.ps), "%s", ps.second.c_str());
            fwrite(&r, sizeof(r), 1, manifest_);
        }
    }, keys.size());
    {
        std::lock_guard ml(manifest_lock_);
        if (manifest_) fflush(manifest_);
    }
    if (prep_stop_) {
        LOGI("shader prep: stopped at %u of %u", g_prep_done.load(), g_prep_total.load());
        return;
    }
    if (FILE* f = _wfopen((ShaderCacheDir() / stamp).c_str(), L"wb")) fclose(f);
    LOGI("shader prep: done in %.0f ms (shaders %.0f ms: %u compiled, %u from disk, %u failed; pipelines %u made, %u skipped, "
         "%u failed; %u threads)",
         app::pace::Us(start) / 1000.0, shader_ms, compiled.load(), from_disk.load(), failed.load(), psos.load(),
         pso_skip.load(), pso_fail.load(), nthreads);
}

ID3D12Resource* D3D12Backend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box,
                                                DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    if (&t == draw_ds_) return nullptr;
    bool feedback = &t == draw_rt_;
    stages.rt[stage] = true;
    info.flags |= kTexTarget;
    if (!t.depth && LatchCpuWrite(t)) {
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    // a pass shrinking it averages each tap over a console texel, else upscaled taps skip texels and ghost
    Target* rt = FindTarget(s.rt, false);
    float k = float(t.w) / (t.gw * stages.k[stage]);
    if (!t.depth && box && k > kUpscaledMin && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh)) {
        stages.wide[stage] = k;
        info.flags |= kTexWide;
    }
    if (ext_) ext_->Sampled(d, &t, 0, info);
    sv.Format = t.depth ? kDepthRead : t.fmt;
    // the console reads the pixels it is about to overwrite: give the draw a copy
    if (feedback) return Feedback(t);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    info.kind = kTex2D;
    return t.res.Get();
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.res && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height &&
           tx.d.depth == d.depth && tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

// false when the texture could not be made, its entry dropped
bool D3D12Backend::CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key) {
    g_perf.newtex++;
    if (tx.res) CurrentFrame().garbage.push_back(tx.res);
    tx = Tex{};
    tx.d = d;
    tx.fmt = HostFormat(fi.host);
    bool bc = fi.compressed;
    uint32_t w = d.width;
    uint32_t h = d.height;
    tx.levels = d.levels;
    if (bc && ((w & 3) || (h & 3))) {
        w = (w + 3) & ~3u;
        h = (h + 3) & ~3u;
        tx.levels = 1;
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = d.depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = UINT16(d.cube ? 6 : d.depth);
    td.MipLevels = UINT16(tx.levels);
    td.Format = tx.fmt;
    td.SampleDesc.Count = 1;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&tx.res)))) {
        textures_.erase(key);
        return false;
    }
    return true;
}

void CopyLevelRows(uint8_t* out, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT rows, UINT64 row_size,
                   const std::vector<uint8_t>& px, uint32_t pitch) {
    uint32_t slices = fp.Footprint.Depth;
    size_t src_rows = pitch ? px.size() / pitch / std::max(slices, 1u) : 0;
    for (uint32_t z = 0; z < slices; z++) {
        for (uint32_t y = 0; y < rows; y++) {
            uint8_t* dst = out + (size_t(z) * rows + y) * fp.Footprint.RowPitch;
            if (y < src_rows) {
                std::memcpy(dst, &px[(size_t(z) * src_rows + y) * pitch], std::min<size_t>(pitch, row_size));
            } else {
                std::memset(dst, 0, size_t(row_size));
            }
        }
    }
}

void D3D12Backend::UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px,
                                      uint32_t pitch) {
    D3D12_RESOURCE_DESC rd = tx.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    uint32_t sub = f * tx.levels + l;
    dev_->GetCopyableFootprints(&rd, sub, 1, 0, &fp, &rows, &row_size, &bytes);
    Alloc a = Upload(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    CopyLevelRows(a.cpu, fp, rows, row_size, px, pitch);
    fp.Offset = a.off;
    D3D12_TEXTURE_COPY_LOCATION dl{tx.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dl.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint = fp;
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
}

void D3D12Backend::UploadTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p,
                                 const uint32_t* colours, bool same) {
    D3D12_RESOURCE_STATES st = same ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(tx.res.Get(), st, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t faces = d.cube ? 6 : 1;
    std::vector<uint8_t> px;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch;
            DecodeLevel(d, l, f, p, colours, px, pitch);
            if (ext_) ext_->Decoded(d, fi, f, l, px, pitch, tx.flags);
            UploadTextureLevel(tx, f, l, px, pitch);
        }
    }
    Transition(tx.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

void FillTextureView(const Tex& tx, const TextureDesc& d, D3D12_SHADER_RESOURCE_VIEW_DESC& sv) {
    sv.Format = tx.fmt;
    if (d.cube) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = tx.levels;
    } else if (d.depth > 1) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D.MipLevels = tx.levels;
    } else {
        sv.Texture2D.MipLevels = tx.levels;
    }
}

// LOCAL (PON): a 32 bit colour texture lying on a depth buffer: the depth's bytes, drawn into a colour copy at the
// buffer's host size. Guest memory never holds the GPU's depth, so reading it gave zeros: Path of Neo's depth of field
// then took every pixel as closest to the camera and blurred the whole picture. PON_DEPTH_COLOUR=0 turns it off.
ID3D12Resource* D3D12Backend::BindDepthAsColour(const TextureDesc& d, DrawTextures& stages, int stage) {
    static const bool off = [] { const char* v = std::getenv("PON_DEPTH_COLOUR"); return v && std::strcmp(v, "0") == 0; }();
    auto it = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (off || it == targets_.end() || !it->second.depth || !it->second.drawn || &it->second == draw_ds_ ||
        TargetStale(d.data)) {
        return nullptr;
    }
    Target& t = it->second;
    DepthColour& c = depth_colours_[d.data];
    D3D12_CLEAR_VALUE cv{};
    cv.Format = kBgra;
    if (!c.res || c.w != t.w || c.h != t.h) {
        if (c.res) CurrentFrame().garbage.push_back(c.res);
        c = DepthColour{};
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, t.w, t.h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, c.state, &cv, IID_PPV_ARGS(&c.res))))
            return nullptr;
        c.w = t.w;
        c.h = t.h;
    }
    if (free_rtv_.empty()) return nullptr;
    // borrows the next free view without taking it, only for this recording
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), free_rtv_.back(), rtv_inc_);
    dev_->CreateRenderTargetView(c.res.Get(), nullptr, rh);
    Transition(c.res.Get(), c.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* src[3] = {t.res.Get(), nullptr, nullptr};
    const DXGI_FORMAT fmt[3] = {kDepthRead, kBgra, kBgra};
    const float p[8] = {depth_wscale_[d.data]};
    Pass(kDepthColourHlsl, "psmain", kBgra, rh, c.w, c.h, src, fmt, p, -1);
    Transition(c.res.Get(), c.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    depth_colour_bound_ = true;
    stages.rt[stage] = true;
    stages.info[stage].flags |= kTexTarget;
    stages.info[stage].kind = kTex2D;
    stages.sv[stage].Format = kBgra;
    return c.res.Get();
}

// LOCAL (PON): Path of Neo's depth of field ramp (1x512 AL8, indexed by the depth's middle byte: blur from 0 to 255 per
// depth) blurs both sides of the focus band, so close-ups and Neo nearer than the band went soft. A copy without the near
// side (each row before the first in-focus row is 0) keeps everything up to the band sharp; far stays as the game made it.
ID3D12Resource* D3D12Backend::BindFarRamp(const TextureDesc& d, const FormatInfo& fi, DrawTextures& stages, int stage) {
    if (TotalSize(d) != 512) return nullptr;
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    uint8_t m[512];
    uint8_t run = 255;
    for (int i = 0; i < 512; i++) {
        run = std::min(run, p[i]);
        m[i] = run <= 8 ? p[i] : 0;  // before the band (still falling toward 0): sharp
    }
    const uint64_t key = 0xFFFFFFFF00000000ull | d.data;  // apart from the guest copy (palette va << 32 | data)
    Tex& tx = textures_[key];
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi, key)) return nullptr;
    tx.frame = presents_ + 1;
    uint64_t sig = Hash(m, sizeof(m));
    if (sig != tx.sig || !same) {
        tx.sig = sig;
        UploadTexture(tx, d, fi, m, nullptr, same);
    }
    FillTextureView(tx, d, stages.sv[stage]);
    return tx.res.Get();
}

// LOCAL (PON): a cube map whose faces all lie on targets, face f at d.data + f * FaceSize(d): the six are copied into
// one cube texture at the targets' own (upscaled) size each time it is bound. Null when any face is no target.
ID3D12Resource* D3D12Backend::BindTargetCube(const TextureDesc& d, DrawTextures& stages, int stage) {
    Target* faces[6];
    const uint32_t stride = FaceSize(d);
    for (uint32_t f = 0; f < 6; f++) {
        auto it = targets_.find(SizedTargetKey(d.data + f * stride, false, d.width, d.height));
        if (it == targets_.end() || it->second.depth || &it->second == draw_rt_ || !it->second.res) return nullptr;
        faces[f] = &it->second;
        if (f && (faces[f]->w != faces[0]->w || faces[f]->h != faces[0]->h || faces[f]->fmt != faces[0]->fmt))
            return nullptr;
    }
    CubeFromTargets& c = target_cubes_[d.data];
    if (!c.res || c.w != faces[0]->w || c.h != faces[0]->h || c.fmt != faces[0]->fmt) {
        if (c.res) CurrentFrame().garbage.push_back(c.res);
        c = CubeFromTargets{};
        c.fmt = faces[0]->fmt;
        c.w = faces[0]->w;
        c.h = faces[0]->h;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = c.w;
        td.Height = c.h;
        td.DepthOrArraySize = 6;
        td.MipLevels = 1;
        td.Format = c.fmt;
        td.SampleDesc.Count = 1;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&c.res)))) {
            target_cubes_.erase(d.data);
            return nullptr;
        }
        c.state = D3D12_RESOURCE_STATE_COPY_DEST;
        LOG_FIRST(4, "d3d12: cube %08X made from six %ux%u targets", d.data, c.w, c.h);
    }
    Transition(c.res.Get(), c.state, D3D12_RESOURCE_STATE_COPY_DEST);
    for (uint32_t f = 0; f < 6; f++) {
        Resolve(*faces[f]);
        Transition(faces[f]->res.Get(), faces[f]->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dl{c.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dl.SubresourceIndex = f;
        D3D12_TEXTURE_COPY_LOCATION sl{faces[f]->res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        sl.SubresourceIndex = 0;
        cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    }
    Transition(c.res.Get(), c.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    stages.rt[stage] = true;
    stages.info[stage].kind = kTexCube;
    stages.info[stage].flags |= kTexTarget;
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    sv.Format = c.fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    sv.TextureCube.MipLevels = 1;
    sv.TextureCube.MostDetailedMip = 0;
    return c.res.Get();
}

// a texture in guest memory: made again when its layout changed, uploaded again when its bytes did
ID3D12Resource* D3D12Backend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                               DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    if (!lost_targets_.empty()) {  // LOCAL (PON) diagnosis: what a dropped target's picture was still needed for
        auto lt = lost_targets_.find(d.data);
        if (lt != lost_targets_.end()) {
            LOGI("d3d12: target %08X %ux%u, dropped by the scale change %llu presents ago, read as a texture from guest memory",
                 d.data, d.width, d.height, (unsigned long long)(presents_ - lt->second));
            lost_targets_.erase(lt);
        }
    }
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    const uint32_t* colours = palette.va ? palette.colours : nullptr;
    Tex& tx = textures_[key];
    uint32_t total = TotalSize(d);
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi, key)) return nullptr;
    // cheap change check once per frame: lock epochs plus a sample of the bytes
    if (tx.frame != presents_ + 1 || !same || tx.palette != palette.hash) {
        tx.frame = presents_ + 1;
        tx.palette = palette.hash;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        auto perf_t = PerfClock::now();
        uint64_t sig = MemSig(d.data, total) ^ DirtyEpoch(d.data) ^ palette.hash;
        g_perf.sig += PerfMs(perf_t);
        // LOCAL (PON) PON_FILMLOG: content of a film frame texture as drawn, matched against the game's writes
        static const bool filmlog = std::getenv("PON_FILMLOG") != nullptr;
        if (filmlog && d.width == 512 && d.height == 256 && total == 512 * 256 * 4)
            LOGI("film drawn present %llu data %08X hash %08X", (unsigned long long)presents_, d.data,
                 uint32_t(std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char*>(p), total))));
        if (g_burst > 0 && d.width == 512 && d.height == 256)  // LOCAL (PON) diagnosis: the film frame textures
            LOGI("burst tex %08X upload %d sig %016llX whole %016llX", d.data, int(sig != tx.sig || !same),
                 (unsigned long long)sig, (unsigned long long)Hash(p, total, 0));
        if (sig != tx.sig || !same) {
            if (d.width == 512 && d.height == 256 && total == 512 * 256 * 4) film_new_ = true;  // LOCAL (PON) cutscene: FilmPace
            PerfScope perf_up{g_perf.texup};
            g_perf.texups++;
            g_perf.texup_bytes += total;
            tx.sig = sig;
            UploadTexture(tx, d, fi, p, colours, same);
            tx.pack_gen = 0;
        }
    }
    if (tx.pack_gen != texturedumper::Generation()) LatchPackKey(tx, d, fi, colours);
    if (tx.pack_key) LatchPackImage(tx);
    const Tex* hd = d.width == 512 && d.height == 256 && total == 512 * 256 * 4 ? HdFilm(d.data) : nullptr;  // LOCAL (PON)
    const Tex* own = hd ? hd : tx.swap ? tx.swap : &tx;
    // LOCAL (PON) agent/split60: a button picture in player 2's own HUD shows player 2's device (pad_glyphs.cpp)
    if (const uint64_t k2 = s.hud2 ? padglyphs::ForPlayer2(tx.name) : s.hud_both ? padglyphs::ForBoth(tx.name) : 0; k2 == 1) own = &tx;
    else if (k2) {
        auto it = pack_textures_.find(k2);
        if (it == pack_textures_.end()) {
            texturedumper::Image img;
            it = pack_textures_.emplace(k2, Tex{}).first;
            if (texturedumper::Take(k2, img) == texturedumper::Lookup::Ready) CreatePackTexture(it->second, img);
        }
        if (it->second.res) own = &it->second;
    }
    const Tex& drawn = *own;
    if (stage == 0) stage0_name_ = tx.name;  // LOCAL (PON)
    if (stage < 4) stage_names_[stage] = tx.name;  // LOCAL (PON)
    FillTextureView(drawn, d, stages.sv[stage]);
    if (fi.depth) info.shadow = ShadowDepthKind(d.format);
    if (ext_) ext_->Sampled(d, nullptr, tx.flags, info);
    return drawn.res.Get();
}

// LOCAL (PON) agent/cutcomposite: the HD picture (gpu/film_hd.h) of the film picture that lies at data, null: draw the disc's. A picture
// first drawn from the disc stays so: its HD copy coming late would sharpen it while it stands
const Tex* D3D12Backend::HdFilm(uint32_t data) {
    const uint64_t id = filmhd::PictureAt(data);
    if (!id) return nullptr;
    auto& s = hd_film_[0].data == data || !hd_film_[0].data ? hd_film_[0] : hd_film_[1];
    if (s.data == data && s.id == id) return s.hd ? &s.tex : nullptr;
    s.data = data;
    s.id = id;
    uint32_t w = 0, h = 0;
    s.hd = filmhd::Take(id, hd_film_px_, w, h);
    if (s.hd) {
        const bool same = s.tex.res && s.w == w && s.h == h;
        if (!same) {
            if (s.tex.res) CurrentFrame().garbage.push_back(s.tex.res);
            s.tex = {};
            s.tex.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Texture2DDesc(s.tex.fmt, w, h);
            s.hd = SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.tex.res)));
            s.w = s.hd ? w : 0;
            s.h = s.hd ? h : 0;
        }
        if (s.hd) {
            D3D12_RESOURCE_STATES st = same ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
            Transition(s.tex.res.Get(), st, D3D12_RESOURCE_STATE_COPY_DEST);
            UploadTextureLevel(s.tex, 0, 0, hd_film_px_, w * 4);
            Transition(s.tex.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
    }
    static const bool filmlog = std::getenv("PON_FILMLOG") != nullptr;
    if (filmlog) LOGI("film hd: picture %u %s present %llu", uint32_t(id), s.hd ? "HD" : "from the disc", (unsigned long long)presents_);
    filmhd::Drawn(s.hd);
    return s.hd ? &s.tex : nullptr;
}

// after new bytes or a texture setting change: the name the pack and the dumps know the bytes by
void D3D12Backend::LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    tx.pack_gen = texturedumper::Generation();
    tx.swap = nullptr;
    uint64_t key = texturedumper::Key(d, fi, p, colours);
    tx.name = key;  // LOCAL (PON)
    texturedumper::Dump(key, d, p, colours);
    // dumping alone keys the bytes too: the pack image is not drawn then
    tx.pack_key = texturedumper::Replacing() ? key : 0;
}

// the pack image for tx's bytes once it has loaded; textures with the same bytes share its GPU copy
void D3D12Backend::LatchPackImage(Tex& tx) {
    auto it = pack_textures_.find(tx.pack_key);
    if (it == pack_textures_.end()) {
        texturedumper::Image img;
        texturedumper::Lookup got = texturedumper::Take(tx.pack_key, img);
        if (got == texturedumper::Lookup::Loading) return;
        if (got == texturedumper::Lookup::None) {
            tx.pack_key = 0;
            return;
        }
        it = pack_textures_.emplace(tx.pack_key, Tex{}).first;
        CreatePackTexture(it->second, img);
    }
    if (it->second.res) tx.swap = &it->second;
    tx.pack_key = 0;
}

void D3D12Backend::CreatePackTexture(Tex& r, const texturedumper::Image& img) {
    r.fmt = img.format;
    r.levels = uint32_t(img.levels.size());
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(r.fmt, img.width, img.height);
    td.MipLevels = UINT16(r.levels);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&r.res)))) {
        LOGE("texture pack: a %ux%u image could not be made", img.width, img.height);
        return;
    }
    for (uint32_t l = 0; l < r.levels; l++) UploadTextureLevel(r, 0, l, img.levels[l].px, img.levels[l].pitch);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(r.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

// the pack's files changed: each image is made again when next drawn; Generation moved on, so every texture lets
// go of its old copy before it draws
void D3D12Backend::ReleasePackTextures() {
    for (auto& entry : pack_textures_) CurrentFrame().garbage.push_back(entry.second.res);
    pack_textures_.clear();
}

ID3D12Resource* D3D12Backend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    info = {};
    sv = {};
    stages.rt[stage] = false;
    stages.k[stage] = 1;
    stages.wide[stage] = 0;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sv.Texture2D.MipLevels = 1;
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return nullptr;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKind(d);
    info.rect = d.linear;

    // rendered by the GPU: sample the target itself; DXT data loaded over a target's memory is not it
    uint64_t alt = 0;
    bool box = true;
    if (ext_) ext_->Sample(d.data, fi.depth, stage, alt, stages.k[stage], box);
    auto tit = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height) | alt);
    // LOCAL (PON) agent/qa: colour targets are keyed by address only, so a texture placed later at the address of an old,
    // smaller target was drawn as that target (the film after a save load: its second 512x256 picture buffer lies at
    // 83F28000, a 64x64 face of the menu pill's cube; every other picture showed blocky). A texture larger than the
    // target in either direction cannot be that target: read it as a texture.
    static const bool old_alias = [] { const char* v = std::getenv("PON_FLK_OLD_ALIAS"); return v && *v == '1'; }();  // LOCAL (PON) agent/flicker: the old lookup
    if (!old_alias && tit != targets_.end() && !tit->second.depth && tit->second.gw && (d.width > tit->second.gw || d.height > tit->second.gh)) {
        LOG_FIRST(8, "d3d12: %ux%u texture at %08X is not the %ux%u target there (stale target): read as a texture", d.width, d.height, d.data,
                  tit->second.gw, tit->second.gh);
        tit = targets_.end();
    }
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed) {
        return BindTargetTexture(s, stage, d, tit->second, box, stages);
    }
    // LOCAL (PON): Path of Neo's depth of field reads the depth buffer as colour to make its blur mask
    if (!fi.depth && !fi.compressed && !d.cube && d.depth == 1) {
        if (ID3D12Resource* r = BindDepthAsColour(d, stages, stage)) return r;
    }
    // LOCAL (PON): the depth of field mask's ramp (stage 0 read the depth buffer as colour): far blur only, see FarRamp.
    // Remaster switch off (EffectiveDof): the game's own ramp, both sides of the focus band blurred as on the Xbox
    if (stage > 0 && depth_colour_bound_ && g_dof != 0 && (g_fx_frame.load(std::memory_order_relaxed) & kFxDof) && d.width == 1 && d.height == 512 && fi.bits == 8 &&
        !fi.compressed && !d.cube && d.depth == 1) {
        if (ID3D12Resource* r = BindFarRamp(d, fi, stages, stage)) return r;
    }
    // LOCAL (PON): Path of Neo draws the pill's reflection into six 64x64 targets, one per face, then samples them as a cube
    if (d.cube && !fi.compressed && !fi.depth && d.depth == 1) {
        if (ID3D12Resource* r = BindTargetCube(d, stages, stage)) return r;
    }
    return BindGuestTexture(s, stage, d, fi, stages);
}

D3D12_SAMPLER_DESC StageSampler(const State& s, int i, const DrawTextures& stages, bool clamp, bool fixed,
                                uint32_t aniso) {
    D3D12_SAMPLER_DESC sd = {};
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter];
    uint32_t min = t[kTssMinFilter];
    uint32_t mip = t[kTssMipFilter];
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    D3D12_FILTER_TYPE fmin = lin(min) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmag = lin(mag) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmip = mip == kTexfLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_FILTER(fmin << 4 | fmag << 2 | fmip);
    bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    uint32_t an = anisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    if (aniso && lin(min) && mip && stages.sv[i].Texture2D.MipLevels > 1 && !stages.info[i].shadow) an = aniso;
    if (an > 1) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = std::min<uint32_t>(an, 16);
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap is read as clamp, unless the fixed
    // function moves this stage's out of that range with a texture matrix or generates them
    if (fixed && ((t[kTssTexCoordIndex] >> 16 & 7) || (t[kTssTextureTransformFlags] & 7))) clamp = false;
    sd.AddressU = Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]);
    sd.AddressV = Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]);
    sd.AddressW = Address(t[kTssAddressW]);
    // the title can ask past the range the hardware takes
    sd.MipLODBias = std::clamp(LodBias(t[kTssMipLodBias]), D3D12_MIP_LOD_BIAS_MIN, D3D12_MIP_LOD_BIAS_MAX);
    sd.MinLOD = float(t[kTssMaxMipLevel]);
    sd.MaxLOD = mip ? D3D12_FLOAT32_MAX : sd.MinLOD;
    Color(t[kTssBorderColor], sd.BorderColor);
    if (stages.info[i].shadow) {
        // the console tests texel OP r, D3D12 tests r OP texel; with both reversed (g_reversed_depth) it is the same OP
        sd.Filter = lin(min) || lin(mag) ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT
                                         : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        sd.ComparisonFunc = Cmp(s.rs[kRsShadowFunc]);
        sd.MaxAnisotropy = 0;
    }
    return sd;
}

uint32_t D3D12Backend::EnsureStageSamplers(const State& s, const DrawTextures& stages, uint32_t clamp, bool fixed) {
    D3D12_SAMPLER_DESC sd[4];
    uint32_t aniso = app::Get().aniso;
    for (int i = 0; i < 4; i++) sd[i] = StageSampler(s, i, stages, (clamp >> i) & 1, fixed, aniso);
    uint64_t key = Hash(sd, sizeof(sd));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    if (smp_used_ + 4 > kSamplerCount) {
        samplers_.clear();
        smp_used_ = 0;
    }
    uint32_t base = smp_used_;
    smp_used_ += 4;
    for (int i = 0; i < 4; i++) dev_->CreateSampler(&sd[i], Cpu(smp_heap_.Get(), base + i, smp_inc_));
    samplers_[key] = base;
    return base;
}

// sets sh.vh and sh.vs_code, compiling the shader on a cache miss
void D3D12Backend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh, bool may_skip, bool* pending) {
    auto vit = shader_src_.find(sh.vkey);
    if (vit != shader_src_.end()) {
        sh.vs_code = blobs_[vit->second].Get();
        sh.vh = vit->second;
        return;
    }
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    bool wait = false;  // LOCAL (PON) agent/pso: on the workers, the source is made again next time
    sh.vs_code = CompileFor(sh.quad ? QuadHlsl(std::move(src)) : src, "main", "vs_5_0", sh.vh, may_skip, &wait);
    if (recipes_) RecordVsRecipe(s, a, sh);  // LOCAL (PON) agent/shaders
    if (wait) {
        if (pending) *pending = true;
        return;
    }
    shader_src_[sh.vkey] = sh.vh;
}

bool D3D12Backend::BindStageTexturesAndTargets(const State& s, DrawTextures& stages) {
    draw_rt_ = bound_rt_;
    draw_ds_ = bound_ds_;
    depth_colour_bound_ = false;
    {
        PerfScope perf_bind{g_perf.bind};
        for (int i = 0; i < 4; i++) stages.res[i] = BindTexture(s, i, stages);
    }
    // textures may have recorded copies that unbound the targets or moved them out of their target states
    if (bound_rt_ != draw_rt_ || bound_ds_ != draw_ds_) return BindTargets(s);
    if (bound_rt_) Transition(bound_rt_->res.Get(), bound_rt_->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (bound_ds_) Transition(bound_ds_->res.Get(), bound_ds_->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    return true;
}

// sets sh.ph and sh.ps_code, compiling the shader on a cache miss
void D3D12Backend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh, bool may_skip, bool* pending) {
    // pixel shaders share the map with vertex shaders, the salt keeps their keys apart
    auto pit = shader_src_.find(sh.pkey ^ kPixelKeySalt);
    if (pit != shader_src_.end()) {
        sh.ps_code = blobs_[pit->second].Get();
        sh.ph = pit->second;
        return;
    }
    bool wait = false;  // LOCAL (PON) agent/pso
    sh.ps_code = CompileFor(PixelHlsl(pk), "main", "ps_5_0", sh.ph, may_skip, &wait);
    if (recipes_) RecordPsRecipe(pk, sh.ph);  // LOCAL (PON) agent/shaders
    if (wait) {
        if (pending) *pending = true;
        return;
    }
    shader_src_[sh.pkey ^ kPixelKeySalt] = sh.ph;
}

void D3D12Backend::BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k) {
    std::memset(&k, 0, sizeof(k));
    k.vs = vh;
    k.ps = ph;
    k.regs = a.regs;
    for (int r = 0; r < 16; r++) {
        if ((a.regs >> r) & 1) {
            const VertexElement& e = a.elements[size_t(r)];
            k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
        }
    }
    k.topo = uint32_t(a.topology);
    k.has_rt = bound_rt_ != nullptr;
    k.has_ds = bound_ds_ != nullptr;
    k.rtfmt = bound_rt_ ? bound_rt_->fmt : 0;
    KeyBlend(s, k);
    if (k.has_ds) KeyDepthStencil(s, a, bound_ds_, k);
    KeyRasterizer(s, a, k);
}

// a fresh copy of the draw's vertex constants, kept as the last upload
uint8_t* D3D12Backend::UploadVertexConstants(const State& s) {
    Alloc vc = Upload(sizeof(s.vsc), 256);
    std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc));
    std::memcpy(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc));
    last_vsc_gpu_ = vc.gpu;
    return vc.cpu;
}

void D3D12Backend::UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                                   GuestExtent size, DrawConstants& c) {
    // the extension edits the uploaded copy, so its draws always get their own
    bool same = !ext_ && last_vsc_gpu_ && !std::memcmp(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc));
    uint8_t* vsc = same ? nullptr : UploadVertexConstants(s);
    FillSurfaceConstants(s, size, c);
    // points: host pixels per console pixel, also keeps them off the far edge pull out of screen passes
    if (k.topo == uint32_t(Topology::Points)) c.surf[3] = TargetScale();
    FillFogConstants(s, sh.prog, c);
    FillCombinerConstants(s, c);
    if (ext_) ext_->Constants(reinterpret_cast<float(*)[4]>(vsc), c.ext, bound_rt_, k.blend ? k.src : 1);
    FillDepthConstants(s, sh, k, c);
    if (draw_ds_ && k.zen && k.zwrite) depth_wscale_[draw_ds_->data] = c.zparams[0], depth_wzy_[draw_ds_->data] = c.zparams[1];  // LOCAL (PON)
    static const bool fxlog = std::getenv("PON_FXLOG") != nullptr;  // LOCAL (PON) agent/opt: read once (getenv per draw was 12% of the render thread)
    static const bool fxlog_off = std::getenv("PON_OPT_OFF") != nullptr;  // A/B
    if (draw_ds_ && k.zen && k.zwrite && (fxlog_off ? std::getenv("PON_FXLOG") != nullptr : fxlog)) {  // LOCAL (PON) diagnosis: distinct w buffer parameters
        static std::unordered_set<uint64_t> zs;
        uint64_t key[2] = {uint64_t(std::bit_cast<uint32_t>(c.zparams[0])), uint64_t(std::bit_cast<uint32_t>(c.zparams[1]))};
        if (zs.insert(Hash(key, sizeof key)).second) LOGI("fxlog: zparams %g %g (ds %08X, stage0 %016llX)", c.zparams[0], c.zparams[1], draw_ds_->data, (unsigned long long)stage_names_[0]);
    }
    bool reads_target = stages.rt[0] || stages.rt[1] || stages.rt[2] || stages.rt[3];
    float rt_shift = reads_target ? RenderTargetShift(s, sh, TargetScale()) : 0.0f;
    FillTextureConstants(s, stages, rt_shift, c);
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    }
    if (!last_dc_gpu_ || std::memcmp(&last_dc_, &c, sizeof(c))) {
        Alloc dc = Upload(sizeof(DrawConstants), 256);
        std::memcpy(dc.cpu, &c, sizeof(c));
        last_dc_ = c;
        last_dc_gpu_ = dc.gpu;
    }
    if (last_vsc_gpu_ != binds_.vsc) cl_->SetGraphicsRootConstantBufferView(0, last_vsc_gpu_);
    if (last_dc_gpu_ != binds_.dc) cl_->SetGraphicsRootConstantBufferView(1, last_dc_gpu_);
    binds_.vsc = last_vsc_gpu_;
    binds_.dc = last_dc_gpu_;
}

void D3D12Backend::CaptureTextures(const State& s, const DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        ID3D12Resource* res = stages.res[i];
        TextureDesc d;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
        bool tg = targets_.count(SizedTargetKey(d.data, Format(d.format).depth, d.width, d.height));
        fprintf(cap_.file, " | t%d %08X fmt %X %ux%u%s%s", i, d.data, d.format, d.width, d.height,
                tg ? " target" : "", res ? "" : " unbound");
        if (res && !tg && stages.info[i].kind == kTex2D && cap_.seen.insert(d.data).second) {
            cap_tex_.push_back({res, stages.sv[i].Format, d.data, d.width, d.height});
        }
    }
}

D3D12_SRV_DIMENSION NullViewDimension(uint8_t kind) {
    if (kind == kTexCube) return D3D12_SRV_DIMENSION_TEXTURECUBE;
    if (kind == kTex3D) return D3D12_SRV_DIMENSION_TEXTURE3D;
    return D3D12_SRV_DIMENSION_TEXTURE2D;
}

// the first slot of the stages' four views, made only when this frame has not made the same set yet
uint32_t D3D12Backend::EnsureViewSet(const DrawTextures& stages) {
    if (view_sets_frame_ != frame_) {
        view_sets_.clear();
        view_sets_frame_ = frame_;
    }
    uint64_t key = Hash(stages.sv, sizeof(stages.sv), Hash(stages.res, sizeof(stages.res)));
    auto it = view_sets_.find(key);
    if (it != view_sets_.end()) return it->second;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        dev_->CreateShaderResourceView(stages.res[i], &stages.sv[i], Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    view_sets_[key] = slot;
    return slot;
}

// a stage without a texture gets a null view of its kind; the samplers read the views after
void D3D12Backend::SetTextureViewsAndSamplers(const State& s, const Assembled& a, DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        if (stages.res[i]) continue;
        stages.sv[i].ViewDimension = NullViewDimension(stages.info[i].kind);
        stages.sv[i].Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    }
    uint32_t views = EnsureViewSet(stages);
    if (views != binds_.views) cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), views, srv_inc_));
    binds_.views = views;
    bool fixed = !a.pretransformed && !((s.vs_handle & 1) && s.vs && !s.vs->program.empty());
    uint32_t samplers = EnsureStageSamplers(s, stages, WrapAsClampStages(s, a), fixed);  // LOCAL (PON): per stage
    if (samplers != binds_.samplers) cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), samplers, smp_inc_));
    binds_.samplers = samplers;
}

// viewport covers the target, the guest viewport is in the shader; scissor clips to it
void D3D12Backend::SetViewportScissor(const State& s, uint32_t gw, uint32_t gh) {
    float W = float(bound_rt_ ? bound_rt_->w : bound_ds_->w);
    float H = float(bound_rt_ ? bound_rt_->h : bound_ds_->h);
    D3D12_VIEWPORT vp{0, 0, W, H, 0, 1};
    D3D12_RECT rect = ViewportScissorRect(s, gw, W, H, gh);
    // LOCAL (PON) agent/flicker: the scene's 3D draws onto ANOTHER colour target with the scene's depth buffer (Path of Neo: an
    // additive layer drawn depth-tested against the scene, then added onto it by one full-screen draw) are jittered too: drawn
    // unjittered they tested against the jittered depth, and on grazing walls the layer came and went with the jitter's sign
    // every tick (research/log_flicker.md finding 15). A draw reading such a jittered picture (that full-screen add) is not
    // jittered again. Pretransformed (screen space) draws there stay as drawn. PON_JITTER_ZS=0: the old rule.
    static const bool jit_zs = [] {
        const char* e = std::getenv("PON_JITTER_ZS");
        const bool on = !(e && *e == '0');
        LOGR("upscaler jitter: %s (PON_JITTER_ZS=%s)", on ? "scene + its depth-tested layers" : "scene colour target only (old)", e ? e : "unset");
        return on;
    }();
    const bool on_rt = bound_rt_ && bound_rt_->data == mv_scene_rt_, on_zs = bound_ds_ && bound_ds_->data == mv_scene_zs_;
    const bool zs_layer = jit_zs && on_zs && bound_rt_ && !on_rt && !jit_draw_pretr_;
    if ((jit_x_ != 0 || jit_y_ != 0) && !mv_scene_done_ &&  // LOCAL (PON): upscaler jitter, the 3D scene only
        ((on_rt && !(jit_zs && jit_draw_reads_layer_)) || (!bound_rt_ && on_zs) || zs_layer)) {
        if (zs_layer) {  // LOCAL (PON) agent/flicker: remembered, so its reader is not jittered twice
            bool known = false;
            for (uint32_t i = 0; i < jit_layer_n_; i++) known |= jit_layer_rt_[i] == bound_rt_->data;
            if (!known && jit_layer_n_ < 4) jit_layer_rt_[jit_layer_n_++] = bound_rt_->data;
        }
        // LOCAL (PON) cutscene: a plain shift by the jitter left a strip of the clear colour on one side (the bottom row went
        // dark in DLAA / DLSS frames whenever the jitter pointed up: research\log_cutscene.md, runs *cs10_*). The viewport is
        // one pixel larger on every side instead: the picture is still shifted by exactly the jitter at the centre, and by
        // at most one pixel more at the edges, which now always draw. PON_JITTER_PAD=0 gives the old shift.
        static const float pad = [] { const char* e = std::getenv("PON_JITTER_PAD"); return e && *e == '0' ? 0.0f : 1.0f; }();
        vp.TopLeftX = jit_x_ - pad;
        vp.TopLeftY = jit_y_ - pad;
        vp.Width = W + 2 * pad;
        vp.Height = H + 2 * pad;
    }
    bool same = binds_.rasterizer && !std::memcmp(&vp, &binds_.viewport, sizeof(vp)) &&
                !std::memcmp(&rect, &binds_.scissor, sizeof(rect));
    if (same) return;
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &rect);
    binds_.rasterizer = true;
    binds_.viewport = vp;
    binds_.scissor = rect;
}

void D3D12Backend::SetBlendFactorStencilRef(const State& s) {
    float bf[4];
    Color(SimpleState(s, kMBlendColor), bf);
    uint32_t ref = SimpleState(s, kMStencilRef) & 0xFF;
    if (binds_.output && !std::memcmp(bf, binds_.blend, sizeof(bf)) && ref == binds_.stencil) return;
    cl_->OMSetBlendFactor(bf);
    cl_->OMSetStencilRef(ref);
    binds_.output = true;
    std::memcpy(binds_.blend, bf, sizeof(bf));
    binds_.stencil = ref;
}

void D3D12Backend::UploadVertexBuffers(const Assembled& a) {
    D3D12_VERTEX_BUFFER_VIEW vbv[16];
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        Alloc vb = Upload(b.bytes, 16);
        std::memcpy(vb.cpu, b.src, b.bytes);
        vbv[i] = {vb.gpu, b.bytes, b.stride};
    }
    cl_->IASetVertexBuffers(0, a.buffer_count, vbv);
    std::memcpy(objmv_vbv_, vbv, sizeof(vbv[0]) * a.buffer_count);  // LOCAL (PON): objmv records the draw
    objmv_nvb_ = a.buffer_count;
}

void D3D12Backend::DrawGeometry(const Assembled& a) {
    UploadVertexBuffers(a);
    D3D_PRIMITIVE_TOPOLOGY topology = PrimitiveTopology(a);
    if (topology != binds_.topology) cl_->IASetPrimitiveTopology(topology);
    binds_.topology = topology;
    if (a.index_count) {
        uint32_t ibytes = a.index_count * (a.index16 ? 2 : 4);
        Alloc ib = Upload(ibytes, 4);
        std::memcpy(ib.cpu, a.index_src, ibytes);
        D3D12_INDEX_BUFFER_VIEW ibv{ib.gpu, ibytes, a.index16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
        cl_->IASetIndexBuffer(&ibv);
        objmv_ibv_ = ibv;  // LOCAL (PON)
        cl_->DrawIndexedInstanced(a.index_count, 1, 0, a.base_vertex, 0);
    } else {
        cl_->DrawInstanced(a.draw_count, 1, 0, 0);
    }
}

// calls the extension's EndDraw on every return from Draw once made
struct DrawEnd {
    Extension* e;
    ~DrawEnd() {
        if (e) e->EndDraw();
    }
};

// Assemble, timed and counted
bool D3D12Backend::AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count,
                                const uint8_t* indices, Assembled& a) {
    bool assembled;
    {
        PerfScope perf_assemble{g_perf.assemble};
        assembled = Assemble(s, prim, start, count, indices, a);
    }
    g_perf.verts += a.vertex_count;
    g_perf.raw += a.vertices.empty();
    return assembled;
}

bool D3D12Backend::EnsureQueries() {
    if (query_counts_) return true;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueries, 0};
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(uint64_t(kQueries) * sizeof(uint64_t));
    void* p = nullptr;
    bool made = SUCCEEDED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&query_heap_))) &&
                SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                        nullptr, IID_PPV_ARGS(&query_rb_))) &&
                SUCCEEDED(query_rb_->Map(0, nullptr, &p));
    if (!made) {
        LOG_FIRST(1, "d3d12: no occlusion queries, visibility tests stay pending");
        return false;
    }
    query_counts_ = static_cast<const uint64_t*>(p);
    return true;
}

// a draw while the title counts visible pixels gets an occlusion query of its own, kNoQuery otherwise
uint32_t D3D12Backend::BeginCountedDraw(const State& s) {
    if (!s.simple[kMCountEnable >> 2] || !EnsureQueries()) return kNoQuery;
    uint32_t query = query_next_++ % kQueries;
    cl_->BeginQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query);
    return query;
}

void D3D12Backend::EndCountedDraw(uint32_t query) {
    if (query == kNoQuery) return;
    cl_->EndQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query);
    uint64_t at = uint64_t(query) * sizeof(uint64_t);
    cl_->ResolveQueryData(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query, 1, query_rb_.Get(), at);
    counted_.push_back({query, SamplesPerPixel()});
}

// the console counts its own pixels: the bound target's scale and multisampling come out
float D3D12Backend::SamplesPerPixel() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw || !t->gh) return 1;
    float area = float(t->w) * float(t->h) / (float(t->gw) * float(t->gh));
    return area * float(t->res->GetDesc().SampleDesc.Count);
}

// reports whose draws the GPU has finished, written as the console's GPU writes them: time, count, then 0 for done
void D3D12Backend::DeliverReports() {
    constexpr uint32_t kTime = 0;
    constexpr uint32_t kTimeHigh = 4;
    constexpr uint32_t kCount = 8;
    constexpr uint32_t kStatus = 12;
    uint64_t done = fence_->GetCompletedValue();
    while (!reports_.empty() && reports_.front().fence <= done) {
        const Report& r = reports_.front();
        double pixels = 0;
        for (const Query& q : r.queries) pixels += double(query_counts_[q.index]) / q.samples_per_pixel;
        kernel::W32(r.va + kTime, uint32_t(presents_));
        kernel::W32(r.va + kTimeHigh, 0);
        kernel::W32(r.va + kCount, uint32_t(std::lround(pixels)));
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(r.va + kStatus, 0);
        reports_.pop_front();
    }
}

// LOCAL (PON): weather. The cards the game draws for rain, snow and lightning, by texture name (index.csv): the game's own
// draws stay as they are; a rain or snow card gets one or two more layers of itself (the same quads, the texture read at
// another scale and offset, shaders.cpp WeatherUv), so the weather is denser and the streaks longer in the game's own look.
// Lightning cards, and rain cards of any kind, only note the frame for WeatherPost.
namespace {
enum class WeatherKind { None, RainStreak, RainOther, Snow, Lightning };
WeatherKind WeatherKindOf(uint64_t name) {
    switch (name) {
        case 0xA9BF487175B5C354ull:  // headrainb
        case 0xDB4A960B91354EA7ull:  // AI_RainSheetClouds
        case 0x6C03AD890D8DDBE5ull:  // raina
        case 0xF7188A486CC91A7Bull:  // rainb
        case 0xDCA3B852D28E9EAFull:  // fastdraw_rain
            return WeatherKind::RainStreak;
        case 0x4A27164C82258E74ull:  // rainsplattera
        case 0xF5569037CBEB5EACull:  // rainsplatterasmall
        case 0x91E4421E919A8229ull:  // raindrops
            return WeatherKind::RainOther;
        case 0x67C3BFB8DF214924ull:  // snowshower_distantb
            return WeatherKind::Snow;
        case 0x451B85D164804481ull:  // teaser_lightning_distant
        case 0x3CF826C556CE99B3ull:  // teaser_lightning_long03
        case 0x7F667E1A0126720Aull:  // SKY_lightningB
        case 0x6C24C9C7CF42648Eull:  // SKY_lightningA
            return WeatherKind::Lightning;
        default: return WeatherKind::None;
    }
}
bool WeatherOn() {
    static const int env = [] { const char* v = std::getenv("PON_FX_WEATHER"); return v && *v ? std::atoi(v) : -1; }();
    return (g_fx_frame.load(std::memory_order_relaxed) & kFxWeather) && (env >= 0 ? env > 0 : g_weather != 0);
}
}  // namespace

void D3D12Backend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (SpriteOnStage3(s, prim)) {
        Draw(SpriteStageZero(s), prim, start, count, indices);
        return;
    }
    PerfScope perf_draw{g_perf.draw};
    g_perf.draws++;
    if (cap_.file) CapStep(s.rt);
    // LOCAL (PON) diagnosis: PON_DIAG_SKIP_DRAWS="75,77" skips those draws of the captured frame (compare the picture without them)
    if (cap_.file) {
        static const std::string skip = [] { const char* v = std::getenv("PON_DIAG_SKIP_DRAWS"); return v ? "," + std::string(v) + "," : std::string(); }();
        if (!skip.empty() && skip.find("," + std::to_string(cap_.i) + ",") != std::string::npos) { cap_.i++; return; }
    }
    if (DepthCopy(s)) { depth_writes_++; return; }
    DrawEnd draw_end{ext_};
    if (ext_) ext_->BeginDraw(s);
    Assembled& a = asm_;
    // LOCAL (PON) diagnosis: draws the renderer drops before the capture's draw line, named in frame.txt
    auto dropped = [&](const char* why) { if (weather_pass_) LOG_FIRST(8, "weather: layer %u draw dropped: %s", weather_pass_, why); if (cap_.file) fprintf(cap_.file, "%04u dropped %s rt %08X prim %u count %u ps %08X\n", cap_.i, why, s.rt.data, prim, count, s.ps ? s.ps->handle : 0); };
    if (!AssembleDraw(s, prim, start, count, indices, a)) { dropped("assemble"); return; }
    // past the ring every upload is a buffer of its own: seconds lost on a frame that draws a whole level once
    if (CurrentFrame().used > kUploadSize - kUploadReserve) Submit(true);
    // LOCAL (PON) agent/hud: a HUD draw after the scene goes into the HUD layer (BindTargets binds it for the scene target)
    struct HudDrawEnd {
        bool& f;
        ~HudDrawEnd() { f = false; }
    } hud_draw_end{hud_draw_};
    hud_draw_ = HudClassify(s, a);
    if (!BindTargets(s)) { dropped("targets"); return; }
    if (ext_ && ext_->Bound(*this, s, bound_rt_, bound_ds_, a.pretransformed) && !BindTargets(s)) { dropped("targets2"); return; }

    // vertex shader
    stage0_name_ = 0;  // LOCAL (PON)
    for (auto& n : stage_names_) n = 0;  // LOCAL (PON)
    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    sh.vkey = VertexKey(s, a, sh);
    // LOCAL (PON) agent/pso: a draw into the title's frame buffers skips a shader or pipeline the workers still make
    const bool may_skip = !async_threads_.empty() && MainFrameDraw();
    bool pending = false;
    EnsureVertexShader(s, a, sh, may_skip, &pending);
    if (pending) { dropped("pending vs"); return; }

    // stage textures, then the pixel shader made for them
    DrawTextures stages;
    if (!BindStageTexturesAndTargets(s, stages)) { dropped("textures"); return; }
    // LOCAL (PON) agent/flicker diagnosis: PON_FLK_LOG=1 logs every draw of the burst presents: the target, each stage's guest
    // address and what was bound for it (t target, g guest copy, p pack image), and a hash of the drawn vertex constants
    // (compare two pictures of a held scene draw by draw: scripts/flicker_drawdiff.py)
    static const bool flk_log = std::getenv("PON_FLK_LOG") != nullptr;
    if (flk_log && g_burst > 0) {
        char st[4][40];
        for (int i = 0; i < 4; i++) {
            TextureDesc td;
            const bool have = s.textures[size_t(i)] && Describe(s.textures[size_t(i)], td);
            snprintf(st[i], sizeof(st[i]), "%08X:%c%05llX", have ? td.data : 0u, stages.res[i] ? (stages.rt[i] ? 't' : (stage_names_[i] && pack_textures_.count(stage_names_[i]) ? 'p' : 'g')) : '-',
                     (unsigned long long)(uintptr_t(stages.res[i]) & 0xFFFFF));
        }
        LOGI("flk d%u rt %08X ds %08X prim %u n %u vs %08X vc %016llX %s %s %s %s", flk_draw_, s.rt.data, s.zs.data, prim, count,
             s.vs_handle, (unsigned long long)Hash(s.vsc.data(), sizeof(float) * 4 * 192), st[0], st[1], st[2], st[3]);
    }
    flk_draw_++;
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    const bool soft_draw = SoftCandidate(s, prim);  // LOCAL (PON)
    // LOCAL (PON): the menu pill (cube map reflection on stage 1) and its ring sprite, remaster look
    // opt in (PON_PILL_STYLE=remaster): a stopgap tint until the real cause of the dark body is fixed; remove this block,
    // the pon_pill branch in shaders.cpp PixelHlsl and PixelKey::pon_pill to drop it
    static const bool pill_remaster = [] { const char* v = std::getenv("PON_PILL_STYLE"); return v && std::string(v) == "remaster"; }();
    if (pill_remaster && pk.programmable && !pk.quad) {
        TextureDesc pd;
        // stage modes project2d, cubemap, passthru, none; 4 combiners (low byte, the rest are PS_COMBINERCOUNT flags)
        if (pk.tex_modes == (1u | 3u << 5 | 4u << 10) && (pk.count & 0xFF) == 4) pk.pon_pill = 1;
        else if (pk.tex[0].kind == kTex2D && s.textures[0] && Describe(s.textures[0], pd) && pd.data == 0x82F6B000) pk.pon_pill = 2;
    }

    // pipeline. LOCAL (ETM): its key comes before the pixel shader, which differs for a shadow receiver
    PsoKey k;
    BuildPipelineKey(s, a, sh.vh, 0, k);
    k.sprite = sh.sprite;
    if (hud_draw_ && bound_rt_ == &hud_c_) k.wmask |= 0x200;  // LOCAL (PON) agent/hud: the HUD layer's C pass (FillPipelineDesc)
    SoftScene(s, k);
    const bool soft = soft_draw && !a.pretransformed && soft_scene_draws_ >= 100 && k.zen && !k.zwrite && k.blend && !k.sten && bound_ds_ &&
                      bound_rt_ && k.src == 0x302;  // LOCAL (PON): world space cards only: the HUD is drawn pretransformed (the glow composite is not the end of the scene: smoke follows it)
    if (soft_draw && !soft && soft_scene_draws_ >= 100) LOG_FIRST(12, "soft: skipped draw: pre %d draws %u zen %d zw %d blend %d sten %d src %X dst %X ds %d", a.pretransformed, soft_scene_draws_, k.zen, k.zwrite, k.blend, k.sten, unsigned(k.src), unsigned(k.dst), bound_ds_ != nullptr);
    if (soft) {  // class by the card's texture name (soft_classes.h), else additive = glow (short), else smoke
        uint32_t cls = k.dst == 1 ? 3 : 1;
        for (uint64_t n : kSoftFogNames) if (n == stage0_name_) cls = 2;
        for (uint64_t n : kSoftShortNames) if (n == stage0_name_) cls = 3;
        pk.pon_soft = cls;
    }
    if (k.has_ds && k.zwrite) depth_writes_++;
    // LOCAL (PON) diagnosis: PON_DIAG_NOZ_TEX=82F6B000 drops the depth test of draws whose stage 0 texture lies there
    static const uint32_t noz_tex = [] { const char* v = std::getenv("PON_DIAG_NOZ_TEX"); return v ? uint32_t(std::strtoul(v, nullptr, 16)) : 0u; }();
    if (noz_tex && s.textures[0]) {
        TextureDesc nd;
        if (Describe(s.textures[0], nd) && (nd.data | 0x80000000u) == (noz_tex | 0x80000000u)) k.zen = 0;
    }
    // LOCAL (PON): depth of field setting (gpu::g_dof). The pass that writes the blur mask (alpha only, from the depth
    // buffer read as colour; the composite later blends scene to blur by it): off clears the mask (all in focus), light
    // halves it (blend factor), strong draws it again on top at half weight (1.5x)
    const bool dof_mask = depth_colour_bound_ && bound_rt_ && k.wmask == D3D12_COLOR_WRITE_ENABLE_ALPHA && !k.blend;
    const uint32_t dof = EffectiveDof();  // LOCAL (PON): the setting, or the game's own (2) with the remaster switch off
    if (dof_mask && dof == 0) {
        const float zero[4] = {};
        ClearChannels(*bound_rt_, zero, D3D12_COLOR_WRITE_ENABLE_ALPHA, {{0, 0, LONG(bound_rt_->w), LONG(bound_rt_->h)}});
        return;
    }
    const bool dof_light = dof_mask && dof == 1, dof_strong = dof_mask && dof == 3;
    if (dof_light) k = DofBlendKey(k, 0);
    // LOCAL (ETM): shadow receivers re-draw floor polygons, blended, depth test only (LESSEQUAL), sampling a render target,
    // with no polygon offset. A different host vertex shader gives them a z that can differ from the floor's by rounding:
    // the shadow drops out where it loses. Pull them a hair toward the camera (reversed float depth: up).
    const bool etm_receiver = k.has_ds && k.zen && !k.zwrite && k.zfunc == 0x203 && k.blend &&
                              (stages.info[0].flags & kTexTarget) && !k.zbias && !k.zslope;  // LOCAL (ETM)
    if (etm_receiver && EtmShadowReceiversOff()) return;  // LOCAL (ETM): ETM_SHADOW_RECEIVERS=0 diagnostic
    if (etm_receiver) pk.etm_facing = EtmShadowFacing();
    pk.pon_weather = weather_pass_;  // LOCAL (PON): an extra rain or snow layer
    sh.pkey = Hash(&pk, sizeof(pk));
    EnsurePixelShader(pk, sh, may_skip, &pending);
    if (pending) { dropped("pending ps"); return; }  // LOCAL (PON) agent/pso
    if (!sh.vs_code || !sh.ps_code) { dropped("shader"); return; }
    k.ps = sh.ph;
    if (etm_receiver && EtmFixShadows()) {
        k.zbias = 256;
        k.zslope = EtmShadowNoSlope() ? 0.0f : 2.0f;  // LOCAL (ETM): ETM_FIX_SHADOWS=2 = no slope part
        g_perf.shadow_draws++;  // LOCAL (ETM): counter for XBE_PERF
    }
    ID3D12PipelineState* pso = EnsurePipeline(k, sh.vs_code, sh.ps_code, may_skip, &pending);
    if (pending) { dropped("pending pipeline"); return; }  // LOCAL (PON) agent/pso
    if (!pso) { dropped("pipeline"); return; }
    if (ext_) binds_ = {};  // the extension may set anything
    if (pso != binds_.pso) cl_->SetPipelineState(pso);
    binds_.pso = pso;

    // constants
    GuestExtent size;
    SurfaceSize(bound_rt_ ? s.rt : s.zs, size.w, size.h);
    DrawConstants c{};
    UploadConstants(s, sh, k, stages, size, c);
    if (ext_) binds_ = {};
    light_vh_ = sh.vh, light_blend_ = uint32_t(k.blend) | uint32_t(k.src) << 4 | uint32_t(k.dst) << 16;  // LOCAL (PON)
    if (stage0_name_ && sh.prog && k.zen && bound_rt_) CollectLight(s, a, c);  // LOCAL (PON)
    // LOCAL (PON) diagnosis (research\fx_audit.md): PON_FXLOG=1 logs each distinct draw once - texture names of all stages, blend,
    // depth use, target size, shaders - to find which effects a level really draws. "fxlog:" lines in the log, tools: scripts\fx_names.py
    rim_draws_++;  // LOCAL (PON) agent/flicker: draws in this frame (PON_RIM_LOG)
    static const bool fxlog = std::getenv("PON_FXLOG") != nullptr;
    if (fxlog) {
        static std::unordered_set<uint64_t> seen;
        uint64_t key[10] = {stage_names_[0], stage_names_[1], stage_names_[2], stage_names_[3], uint64_t(k.blend) | uint64_t(k.src) << 8 | uint64_t(k.dst) << 24 | uint64_t(k.zen) << 40 | uint64_t(k.zwrite) << 41,
                            uint64_t(bound_rt_ ? bound_rt_->w : 0) << 16 | (bound_rt_ ? bound_rt_->h : 0), sh.ph, uint64_t(s.rt.data), 0, 0};
        if (seen.size() < 200000 && seen.insert(Hash(key, sizeof(key))).second)
            LOGI("fxlog: t0 %016llX t1 %016llX t2 %016llX t3 %016llX blend %d %X %X zen %d zw %d rt %08X %ux%u ps %llX vs %llX prim %u n %u",
                 (unsigned long long)stage_names_[0], (unsigned long long)stage_names_[1], (unsigned long long)stage_names_[2],
                 (unsigned long long)stage_names_[3], int(k.blend), unsigned(k.src), unsigned(k.dst), int(k.zen), int(k.zwrite), s.rt.data,
                 bound_rt_ ? bound_rt_->w : 0u, bound_rt_ ? bound_rt_->h : 0u, (unsigned long long)sh.ph, (unsigned long long)sh.vh, prim, count);
    }

    if (cap_.file) {
        WriteDrawLine(cap_, s, {prim, count, bound_ds_ ? s.zs.data : 0}, k, c);
        CaptureTextures(s, stages);
        // LOCAL (PON) diagnosis: stages whose wrap is read as clamp (all four before the per-stage rule), input registers in 0..1
        if (uint32_t unit = AnyStageWraps(s) ? UnitTexcoords(a) : 0)
            fprintf(cap_.file, " | wrapclamp %X unit %X", WrapAsClampStages(s, a), unit);
        EndDrawLine(cap_, s, a, count, c);
        CaptureShaders(cap_, s, a, sh, pk);
    }

    // texture views and samplers, viewport and scissor, blend factor and stencil reference
    SetTextureViewsAndSamplers(s, a, stages);
    jit_draw_pretr_ = a.pretransformed;  // LOCAL (PON) agent/flicker: a draw reading a jittered layer is not jittered again
    jit_draw_reads_layer_ = false;
    for (int i = 0; i < 4 && jit_layer_n_ && !jit_draw_reads_layer_; i++) {
        TextureDesc td;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], td)) continue;
        for (uint32_t j = 0; j < jit_layer_n_; j++)
            jit_draw_reads_layer_ |= td.data == jit_layer_rt_[j] || mem::VirtualFromPhysical(td.data) == jit_layer_rt_[j];
    }
    SetViewportScissor(s, size.w, size.h);  // LOCAL (PON) cutscene: rows by the guest height
    if (weather_pass_ >= 4) WeatherShiftViewport();  // LOCAL (PON)
    SetBlendFactorStencilRef(s);
    if (dof_light || dof_strong) {  // LOCAL (PON): depth of field mask at half weight
        const float half[4] = {0.5f, 0.5f, 0.5f, 0.5f};
        cl_->OMSetBlendFactor(half);
        binds_.output = false;
    }

    if (soft) SoftBind();  // LOCAL (PON)
    // LOCAL (PON) agent/hud: before the draw itself, as they must not see its depth or stencil writes: the HUD layer's T pass,
    // and (PON_HUDPROOF) the same draw onto the reference copy of the frame as it was drawn before the split
    if (hud_ref_on_ && (bound_rt_ == &hud_c_ || (bound_rt_ && bound_rt_->data == mv_scene_rt_ && mv_scene_done_))) HudRefDraw(k, sh, a, pso);
    if (hud_draw_ && bound_rt_ == &hud_c_) HudTDraw(k, sh, a, pso);
    // geometry, counted while the title runs a visibility test
    uint32_t query = BeginCountedDraw(s);
    DrawGeometry(a);
    EndCountedDraw(query);
    if (dof_strong) {  // LOCAL (PON): the mask again, src * 0.5 + dest
        if (ID3D12PipelineState* pso2 = EnsurePipeline(DofBlendKey(k, 1), sh.vs_code, sh.ps_code)) {
            cl_->SetPipelineState(pso2);
            binds_.pso = pso2;
            DrawGeometry(a);
        }
    }
    ObjMvDraw(s, a, sh, k, pk, prim, start, count);  // LOCAL (PON): motion vectors / reactive mask (objmv.h)
    // LOCAL (PON): rain cards by texture name; the rain's lines (additive line lists of 800 vertices, no texture) in a rain level
    if (!weather_pass_ && bound_rt_ && (stage0_name_ || prim == 2))
        WeatherLayers(s, prim, start, count, indices, prim == 2 && count >= 200 && k.blend && k.dst == 1 && k.zen && !k.zwrite);
}

// LOCAL (PON): the depth of field mask draw's key, blended: alpha = src * blend factor + dest * (dst: 0 zero, 1 one)
PsoKey D3D12Backend::DofBlendKey(PsoKey k, uint32_t dst) {
    k.blend = 1;
    k.src = 0x8001;  // blend factor
    k.dst = dst;
    k.op = 0x8006;   // add
    return k;
}

// LOCAL (PON): moving-thing motion vectors (Stage B) and the reactive mask (Stage C), gpu/objmv.h, research/dlss_plan.md
namespace {
constexpr DXGI_FORMAT kObjMvFormat = DXGI_FORMAT_R16G16_FLOAT;  // the shared motion format (upscale_inputs.h)
constexpr DXGI_FORMAT kObjMvReactiveFormat = DXGI_FORMAT_R8_UNORM;
constexpr DXGI_FORMAT kObjMvDumpFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
const char* kObjMvCompositeHlsl = R"(
Texture2D<float2> om : register(t0);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float2 comp(O i) : SV_Target {
    float2 m = om.Load(int3(i.p.xy, 0));
    if (!(abs(m.x) < 30000)) discard;
    return m;
}
)";
const char* kObjMvDebugHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D scene : register(t0);
Texture2D<float2> mv : register(t1);
Texture2D<float> re : register(t2);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 dbg(O i) : SV_Target {
    int3 q = int3(i.p.xy, 0);
    float3 c = scene.Load(q).rgb * 0.3;
    float2 m = mv.Load(q);
    float r = re.Load(q);
    if (abs(m.x) < 30000) {
        float len = length(m);
        float3 hue = 0.5 + 0.5 * cos(atan2(m.y, m.x) + float3(0, 2.094, 4.188));
        c = lerp(c + float3(0, 0, 0.25), hue, saturate(len / p0.x));
    }
    c = lerp(c, float3(1, 1, 1), r * 0.6);
    return float4(c, 1);
}
)";
}  // namespace

static const auto g_objmv_t0 = std::chrono::steady_clock::now();  // LOCAL (PON): PON_OBJMV_DUMP_AT

bool D3D12Backend::ObjMvFrameReal() {
    objmv_tick_ = g_objmv_tick_fed.load(std::memory_order_relaxed) ? g_objmv_tick.load(std::memory_order_relaxed)
                                                                     : app::g_visual_ticks.load(std::memory_order_relaxed);  // LOCAL (PON) agent/pace60
    return objmv_tick_ != objmv_last_real_tick_;
}

bool D3D12Backend::ObjMvMake(ObjMvTex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h, const float clear[4]) {
    if (t.res) Release(std::move(t.res));
    t.res.Reset();
    if (t.rtv == ~0u) {
        if (free_rtv_.empty()) return false;
        t.rtv = free_rtv_.back();
        free_rtv_.pop_back();
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(fmt, w, h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    std::memcpy(cv.Color, clear, sizeof(cv.Color));
    t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    t.fmt = fmt;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.state, &cv, IID_PPV_ARGS(&t.res)))) return false;
    dev_->CreateRenderTargetView(t.res.Get(), nullptr, Cpu(rtv_heap_.Get(), t.rtv, rtv_inc_));
    return true;
}

// the targets at the scene's size, cleared once per real frame: motion to the sentinel, reactive to 0
bool D3D12Backend::ObjMvTargets(uint32_t w, uint32_t h) {
    static const float kSent[4] = {kObjMvSentinel, kObjMvSentinel, 0, 0}, kZero[4] = {};
    if (w != objmv_w_ || h != objmv_h_ || !objmv_mv_.res || (objmv_dumping_ && !objmv_dump_.res)) {
        LARGE_INTEGER q0, q1, qf;  // LOCAL (PON) agent/objmvpick: what a remake costs on this thread
        QueryPerformanceCounter(&q0);
        if (!ObjMvMake(objmv_mv_, kObjMvFormat, w, h, kSent) || !ObjMvMake(objmv_react_, kObjMvReactiveFormat, w, h, kZero)) {
            LOG_FIRST(4, "objmv: no motion targets (%ux%u)", w, h);
            objmv_w_ = objmv_h_ = 0;
            return false;
        }
        if (objmv_dumping_ && !ObjMvMake(objmv_dump_, kObjMvDumpFormat, w, h, kZero)) return false;
        objmv_w_ = w, objmv_h_ = h;
        objmv_match_.Reset();  // nothing to compare with at a new size
        QueryPerformanceCounter(&q1);
        QueryPerformanceFrequency(&qf);
        LOGI("objmv: motion targets %ux%u (made in %.2f ms)", w, h, double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(qf.QuadPart));
    }
    if (objmv_cleared_) return true;
    objmv_cleared_ = true;
    Transition(objmv_mv_.res.Get(), objmv_mv_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(objmv_react_.res.Get(), objmv_react_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), objmv_mv_.rtv, rtv_inc_), kSent, 0, nullptr);
    cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), objmv_react_.rtv, rtv_inc_), kZero, 0, nullptr);
    if (objmv_dumping_) {
        Transition(objmv_dump_.res.Get(), objmv_dump_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), objmv_dump_.rtv, rtv_inc_), kZero, 0, nullptr);
    }
    return true;
}

// kind 0 motion, 1 sentinel (both RG16F, depth test only), 2 reactive (R8, MAX blended)
ID3D12PipelineState* D3D12Backend::ObjMvPso(const PsoKey& k0, ID3DBlob* vs, ID3DBlob* ps, int kind, bool dump) {
    if (!vs || !ps) return nullptr;
    PsoKey k = k0;
    k.vs = uint64_t(uintptr_t(vs));  // blobs live in blobs_ for the run
    k.ps = uint64_t(uintptr_t(ps));
    k.has_rt = 1;
    k.zwrite = 0;
    k.sten = k.sfunc = k.smask = k.swmask = k.sfail = k.szfail = k.spass = 0;
    k.blend = k.src = k.dst = k.op = 0;
    if (kind < 2) {
        k.wmask = 0xF;
        k.zfunc = ObjMvConfig::Get().zequal ? 0x202 : 0x203;  // equal, or less-equal (greater-equal on reversed depth)
        k.rtfmt = kObjMvFormat;
    } else {
        k.wmask = D3D12_COLOR_WRITE_ENABLE_RED;
        k.rtfmt = kObjMvReactiveFormat;
    }
    const uint64_t key = Hash(&k, sizeof(k), uint64_t(kind) * 2 + (dump ? 1 : 0));
    auto it = objmv_psos_.find(key);
    if (it != objmv_psos_.end()) return it->second.Get();
    D3D12_INPUT_ELEMENT_DESC el[16];
    uint32_t n = FillInputLayout(k, el);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.InputLayout = {el, n};
    FillPipelineDesc(k, vs, ps, d);
    if (k.topo == uint32_t(Topology::Points)) ExpandPoints(d, k.sprite);
    if (kind == 2) {
        auto& b = d.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = b.DestBlend = b.SrcBlendAlpha = b.DestBlendAlpha = D3D12_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_MAX;
    } else if (dump) {
        d.NumRenderTargets = 2;
        d.RTVFormats[1] = kObjMvDumpFormat;
    }
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
        LOG_FIRST(8, "objmv: pipeline (kind %d) failed", kind);
        pso = nullptr;
    }
    objmv_psos_[key] = pso;
    return pso.Get();
}

ID3DBlob* D3D12Backend::ObjMvVs(const State& s, const Assembled& a, const DrawShaders& sh) {
    auto it = objmv_vs_.find(sh.vkey);
    if (it != objmv_vs_.end()) return it->second;
    ID3DBlob* blob = nullptr;
    std::string src = ObjMvVertexHlsl(VertexHlsl(s, a, sh));
    if (src.empty()) {
        LOG_FIRST(8, "objmv: a vertex program does not fit the motion pass (key %016llX)", (unsigned long long)sh.vkey);
    } else {
        uint64_t h;
        blob = Compile(ReversedDepthHlsl(std::move(src)), "main", "vs_5_0", h);
    }
    objmv_vs_[sh.vkey] = blob;
    return blob;
}

ID3DBlob* D3D12Backend::ObjMvPs(int kind, bool dump) {
    ID3DBlob*& b = objmv_ps_[kind][dump ? 1 : 0];
    if (!b) {
        uint64_t h;
        b = Compile(kind == 0 ? ObjMvPixelHlsl(dump) : ObjMvSentinelHlsl(dump), "main", "ps_5_0", h);
    }
    return b;
}

// the draw's own pixel shader writing how see-through it is: alpha blended by its alpha, additive by its brightness
ID3DBlob* D3D12Backend::ObjMvReactivePs(const PixelKey& pk, uint64_t pkey, const PsoKey& k) {
    const int mode = k.dst == 1 ? 1 : 0;      // destination ONE: additive
    const bool alpha_scaled = k.src == 0x302;  // source SRC_ALPHA
    const uint64_t key = pkey ^ (uint64_t(mode + 1) << 60) ^ (alpha_scaled ? 1ull << 59 : 0);
    auto it = objmv_rps_.find(key);
    if (it != objmv_rps_.end()) return it->second;
    ID3DBlob* blob = nullptr;
    std::string src = ObjMvReactiveHlsl(PixelHlsl(pk), mode, alpha_scaled);
    if (!src.empty()) {
        uint64_t h;
        blob = Compile(src, "main", "ps_5_0", h);
    }
    objmv_rps_[key] = blob;
    return blob;
}

void D3D12Backend::ObjMvDraw(const State& s, const Assembled& a, const DrawShaders& sh, const PsoKey& k, const PixelKey& pk,
                             uint32_t prim, uint32_t start, uint32_t count) {
    const ObjMvConfig& cfg = ObjMvConfig::Get();
    if (!cfg.on || !bound_rt_ || !bound_ds_ || !k.zen || cap_.file) return;
    if (!weather_pass_) objmv_rt_draws_[bound_rt_->data]++;
    if (bound_rt_->data != objmv_scene_rt_) return;
    static const bool diag = std::getenv("PON_OBJMV_DIAG") != nullptr;  // LOCAL (PON) agent/objmvpick
    if (diag) {
        for (int i = 0; i < 4; i++) {
            TextureDesc td;
            if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], td)) continue;
            for (uint32_t addr : {td.data, mem::VirtualFromPhysical(td.data)})
                if (addr != objmv_scene_rt_ && objmv_rt_draws_.count(addr)) objmv_rt_read_[addr]++;
        }
    }
    if (!objmv_checked_) {
        objmv_checked_ = true;
        objmv_real_ = ObjMvFrameReal();
    }
    if (!objmv_real_ || objmv_replayed_) return;  // a redraw of the same game moment: last real frame's motion stands
    const bool motion = k.zwrite && !weather_pass_ && !a.pretransformed && !sh.quad && k.topo != uint32_t(Topology::Points);
    // the remaster's extra weather layers (weather_pass_) lie over the game's own card, which marks the place already
    // Not see-through: darkening (multiplied: the shadow receivers, which draw the floor again) and decals laid on a surface with a
    // polygon offset; they move with the surface under them. Particles, rain, splashes, glows, hair cards, reflections are.
    const bool multiply = k.src == 0x306 || k.src == 0x307 || k.dst == 0x300 || k.dst == 0x301 || k.src == 0;
    const bool decal = (k.zbias || k.zslope != 0) && k.dst != 1;
    const bool reactive = cfg.reactive && !weather_pass_ && !k.zwrite && k.blend && (k.wmask & 7) && !k.sten && !a.pretransformed && !pk.quad &&
                          !multiply && !decal;
    if (!motion && !reactive) return;
    if (objmv_ds_ && objmv_ds_ != bound_ds_) return;  // one depth buffer per frame: the scene's
    const auto t0 = PerfClock::now();
    if (!ObjMvTargets(bound_rt_->w, bound_rt_->h)) return;
    objmv_ds_ = bound_ds_;
    const bool dump = objmv_dumping_ && objmv_dump_.res;
    ObjMvRec r;
    if (motion) {
        if (!sh.prog || sh.sprite) return;  // fixed function: camera motion stays
        uint32_t ord = 0;
        float dist = 0;
        const uint64_t id[8] = {uint64_t(s.streams[0].vb) | uint64_t(s.streams[0].stride) << 32, s.vs ? s.vs->hash : s.vs_handle,
                                uint64_t(s.index_data) | uint64_t(s.base_vertex) << 32, uint64_t(start) | uint64_t(count) << 32,
                                uint64_t(prim) | uint64_t(bound_rt_->data) << 32, a.regs, s.streams[1].vb, 0};
        const uint64_t key = Hash(id, sizeof(id));
        const ObjMvMatcher::Regs* prev = objmv_match_.Match(key, s.vsc, ord, dist);
        if (!prev) return;  // first sight: the camera's motion stays there (the deferred depth-equal pass leaves it alone)
        ID3DBlob* vs = ObjMvVs(s, a, sh);
        if (!vs) {
            objmv_stat_.nomv_vs++;
            return;
        }
        objmv_draw_id_++;
        Alloc c = Upload((sizeof(ObjMvConstants) + 255) & ~size_t(255), 256);
        auto* mc = reinterpret_cast<ObjMvConstants*>(c.cpu);
        std::memcpy(mc->cprev, prev->data(), sizeof(mc->cprev));
        mc->mvp[0] = float(bound_rt_->w) / float(std::max(1u, bound_rt_->gw));
        mc->mvp[1] = float(bound_rt_->h) / float(std::max(1u, bound_rt_->gh));
        mc->mvp[2] = cfg.max_px * float(bound_rt_->w);
        mc->mvp[3] = float(objmv_draw_id_);
        r.b2 = c.gpu;
        r.pso = ObjMvPso(k, vs, ObjMvPs(0, dump), 0, dump);
        r.kind = 0;
        objmv_stat_.motion++;
        if (dump) {  // id, matched, key, ordinal, distance, then c-96..c-91 (registers 0..5) now and on the last real frame
            char line[160];
            std::snprintf(line, sizeof line, "%u 1 %016llX %u %g %d |", objmv_draw_id_, (unsigned long long)key, ord, double(dist), int(sh.prog));
            objmv_lines_ += line;
            for (int pass = 0; pass < 2; pass++) {
                for (int i = 0; i < 6; i++)
                    for (int j = 0; j < 4; j++) {
                        std::snprintf(line, sizeof line, " %.9g", double(pass == 0 ? s.vsc[size_t(i)][size_t(j)] : (*prev)[size_t(i)][size_t(j)]));
                        objmv_lines_ += line;
                    }
                objmv_lines_ += pass == 0 ? " |" : "";
            }
            // whether anything beyond registers 0..5 changed since the last real frame (bones, world)
            bool rest = false;
            for (size_t i = 6; i < 192 && !rest; i++) rest = std::memcmp(s.vsc[i].data(), (*prev)[i].data(), 16) != 0;
            objmv_lines_ += rest ? " | 1\n" : " | 0\n";
        }
    } else {
        r.pso = ObjMvPso(k, sh.vs_code, ObjMvReactivePs(pk, sh.pkey, k), 2, false);
        r.kind = 2;
        objmv_stat_.reactive++;
        static const bool rlog = std::getenv("PON_OBJMV_LOG") != nullptr;  // which see-through draws, by texture
        if (rlog) {
            auto& e = objmv_rhist_[stage0_name_];
            e.first++;
            e.second += count;
            objmv_rinfo_[stage0_name_] = {k.src, k.dst, uint32_t(k.zbias), uint32_t(k.zslope * 1000), k.zfunc, prim, count, k.cull};
        }
    }
    if (!r.pso) return;
    // the draw as recorded, drawn again at the end of the scene (ObjMvReplay) against the finished depth buffer
    std::memcpy(r.vbv, objmv_vbv_, sizeof(r.vbv));
    r.nvb = objmv_nvb_;
    r.ibv = objmv_ibv_;
    r.index_count = a.index_count;
    r.base_vertex = a.base_vertex;
    r.draw_count = a.draw_count;
    r.topo = binds_.topology;
    r.b0 = binds_.vsc;
    r.b1 = binds_.dc;
    r.t2 = Gpu(srv_heap_.Get(), binds_.views, srv_inc_);
    r.t3 = Gpu(smp_heap_.Get(), binds_.samplers, smp_inc_);
    r.t4 = objmv_t4_;
    r.vp = binds_.viewport;
    r.sc = binds_.scissor;
    r.epoch = objmv_epoch_;
    objmv_recs_.push_back(r);
    objmv_stat_.cpu_ms += PerfMs(t0);
}

// the recorded passes, once the scene's depth is complete: motion (depth equal) first, then the reactive mask
void D3D12Backend::ObjMvReplay() {
    if (objmv_replayed_ || !objmv_real_) return;
    objmv_replayed_ = true;
    if (objmv_recs_.empty() || !objmv_ds_) return;
    const auto t0 = PerfClock::now();
    Transition(objmv_ds_->res.Get(), objmv_ds_->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    Transition(objmv_mv_.res.Get(), objmv_mv_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(objmv_react_.res.Get(), objmv_react_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const bool dump = objmv_dumping_ && objmv_dump_.res;
    if (dump) Transition(objmv_dump_.res.Get(), objmv_dump_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), objmv_ds_->view, dsv_inc_);
    const D3D12_CPU_DESCRIPTOR_HANDLE mrt[2] = {Cpu(rtv_heap_.Get(), objmv_mv_.rtv, rtv_inc_),
                                                dump ? Cpu(rtv_heap_.Get(), objmv_dump_.rtv, rtv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{}};
    const D3D12_CPU_DESCRIPTOR_HANDLE rrt = Cpu(rtv_heap_.Get(), objmv_react_.rtv, rtv_inc_);
    for (int kind : {0, 2}) {
        bool bound = false;
        ID3D12PipelineState* pso = nullptr;
        D3D_PRIMITIVE_TOPOLOGY topo = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        D3D12_GPU_VIRTUAL_ADDRESS b0 = 0, b1 = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE t2{}, t3{}, t4{};
        for (const ObjMvRec& r : objmv_recs_) {
            if (r.kind != kind) continue;
            if (r.epoch != objmv_epoch_) {  // the list was submitted and its buffers reused since: lost
                objmv_stat_.lost++;
                continue;
            }
            if (!bound) {
                bound = true;
                if (kind == 0) cl_->OMSetRenderTargets(dump ? 2 : 1, mrt, FALSE, &dh);
                else cl_->OMSetRenderTargets(1, &rrt, FALSE, &dh);
                ObjMvStamp(kind);
            }
            if (r.pso != pso) cl_->SetPipelineState(pso = r.pso);
            if (r.topo != topo) cl_->IASetPrimitiveTopology(topo = r.topo);
            if (r.b0 != b0) cl_->SetGraphicsRootConstantBufferView(0, b0 = r.b0);
            if (r.b1 != b1) cl_->SetGraphicsRootConstantBufferView(1, b1 = r.b1);
            if (r.b2) cl_->SetGraphicsRootConstantBufferView(5, r.b2);
            if (kind == 2) {
                if (r.t2.ptr != t2.ptr) cl_->SetGraphicsRootDescriptorTable(2, t2 = r.t2);
                if (r.t3.ptr != t3.ptr) cl_->SetGraphicsRootDescriptorTable(3, t3 = r.t3);
                if (r.t4.ptr && r.t4.ptr != t4.ptr) cl_->SetGraphicsRootDescriptorTable(4, t4 = r.t4);
            }
            cl_->RSSetViewports(1, &r.vp);
            cl_->RSSetScissorRects(1, &r.sc);
            cl_->IASetVertexBuffers(0, r.nvb, r.vbv);
            if (r.index_count) {
                cl_->IASetIndexBuffer(&r.ibv);
                cl_->DrawIndexedInstanced(r.index_count, 1, 0, r.base_vertex, 0);
            } else {
                cl_->DrawInstanced(r.draw_count, 1, 0, 0);
            }
        }
        if (bound) ObjMvStamp();
    }
    objmv_recs_.clear();
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
    if (objmv_t4_.ptr) cl_->SetGraphicsRootDescriptorTable(4, objmv_t4_);
    objmv_stat_.cpu_ms += PerfMs(t0);
}

// a copy source to the CPU, bpp bytes a pixel, rows packed; waits for the GPU
bool D3D12Backend::ReadBackRaw(ID3D12Resource* res, uint32_t w, uint32_t h, uint32_t bpp, std::vector<uint8_t>& out) {
    D3D12_RESOURCE_DESC rd = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size, bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    ComPtr<ID3D12Resource> rb;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))))
        return false;
    D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    Flush();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, reinterpret_cast<void**>(&p));
    out.resize(size_t(w) * h * bpp);
    for (uint32_t y = 0; y < h; y++) std::memcpy(&out[size_t(y) * w * bpp], p + size_t(y) * fp.Footprint.RowPitch, size_t(w) * bpp);
    rb->Unmap(0, nullptr);
    return true;
}

// PON_OBJMV_DUMP=<dir> with PON_OBJMV_DUMP_AT=<seconds>[,<seconds>...] and PON_OBJMV_DUMP_N=<real frames> (default 6):
// the scene before its effects, the motion, the pass's guest positions and the reactive mask of consecutive real frames
void D3D12Backend::ObjMvDump(Target& t) {
    std::error_code ec;
    std::filesystem::create_directories(objmv_dump_dir_, ec);
    char stem[32];
    std::snprintf(stem, sizeof stem, "%03d", objmv_dump_n_++);
    auto write = [&](const char* tag, const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t bpp) {
        std::filesystem::path f = objmv_dump_dir_ / (std::string(stem) + "_" + tag + ".raw");
        if (FILE* o = _wfopen(f.c_str(), L"wb")) {
            const uint32_t head[4] = {0x564D424Fu, w, h, bpp};  // "OBMV"
            fwrite(head, sizeof head, 1, o);
            fwrite(px.data(), 1, px.size(), o);
            fclose(o);
        }
    };
    std::vector<uint8_t> px;
    ComPtr<ID3D12Resource> down = Shrink(t.res.Get(), t.state, t.fmt, t.w, t.h, {.mul = t.range});
    if (down && ReadBack(down.Get(), t.w, t.h, px)) write("color", px, t.w, t.h, 4);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ObjMvTex* texs[3] = {&objmv_mv_, &objmv_dump_, &objmv_react_};
    const char* tags[3] = {"mv", "pos", "react"};
    const uint32_t bpps[3] = {4, 16, 1};
    for (int i = 0; i < 3; i++) {
        ObjMvTex& x = *texs[i];
        if (!x.res) continue;
        Transition(x.res.Get(), x.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (ReadBackRaw(x.res.Get(), objmv_w_, objmv_h_, bpps[i], px)) write(tags[i], px, objmv_w_, objmv_h_, bpps[i]);
        Transition(x.res.Get(), x.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    std::filesystem::path f = objmv_dump_dir_ / (std::string(stem) + "_draws.txt");
    if (FILE* o = _wfopen(f.c_str(), L"wb")) {
        std::fprintf(o, "tick %llu present %llu size %u %u guest %u %u matched %u unmatched %u multi %u reordered %u jitter %.4f %.4f\n",
                     (unsigned long long)objmv_tick_, (unsigned long long)presents_, t.w, t.h, t.gw, t.gh, objmv_match_.stats.matched,
                     objmv_match_.stats.unmatched, objmv_match_.stats.multi, objmv_match_.stats.reordered, jit_x_, jit_y_);
        fwrite(objmv_lines_.data(), 1, objmv_lines_.size(), o);
        fclose(o);
    }
    LOGI("objmv: dumped real frame %s (tick %llu) to %s", stem, (unsigned long long)objmv_tick_, objmv_dump_dir_.string().c_str());
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
}

// at the end of the scene (PostEffects, before the HUD): the proof dump and the debug view
void D3D12Backend::ObjMvSceneEnd(Target& t) {
    const ObjMvConfig& cfg = ObjMvConfig::Get();
    if (!cfg.on || !objmv_real_ || !objmv_cleared_ || objmv_scene_end_ || t.data != objmv_scene_rt_ || t.w != objmv_w_ || t.h != objmv_h_) return;
    objmv_scene_end_ = true;
    ObjMvReplay();
    if (objmv_dumping_ && objmv_dump_left_ > 0) {
        ObjMvDump(t);
        objmv_dump_left_--;
        objmv_dumped_now_ = true;
    }
    if (!cfg.debug) return;
    ID3D12Resource* fb = Feedback(t);
    if (!fb) return;
    Transition(objmv_mv_.res.Get(), objmv_mv_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(objmv_react_.res.Get(), objmv_react_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {fb, objmv_mv_.res.Get(), objmv_react_.res.Get()};
    const DXGI_FORMAT fmt[3] = {t.fmt, kObjMvFormat, kObjMvReactiveFormat};
    const float p[8] = {16.0f * float(t.w) / 1280.0f};  // full colour at 16 pixels of motion at 1280 wide
    Pass(kObjMvDebugHlsl, "dbg", t.fmt, View(t), t.w, t.h, src, fmt, p, -1);
    Transition(objmv_mv_.res.Get(), objmv_mv_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(objmv_react_.res.Get(), objmv_react_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

// LOCAL (PON): the object motion over agent/mv's camera motion (mv_, bound as a render target), where a matched draw
// wrote it; the sentinel elsewhere keeps the camera's. True when this real frame has object motion and a reactive mask.
bool D3D12Backend::ObjMvComposite(Target& t) {
    const ObjMvConfig& cfg = ObjMvConfig::Get();
    if (!cfg.on || !objmv_real_ || !objmv_cleared_ || t.data != objmv_scene_rt_ || t.w != objmv_w_ || t.h != objmv_h_ || !mv_ ||
        mv_w_ != objmv_w_ || mv_h_ != objmv_h_)
        return false;
    ObjMvSceneEnd(t);  // the dump and debug view, when PostEffects did not run this frame
    if (objmv_dumped_now_ && objmv_dump_n_ > 0) {  // the proof's camera-only baseline: agent/mv's motion before the composite
        objmv_dumped_now_ = false;
        std::vector<uint8_t> px;
        Transition(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
        char stem[32];
        std::snprintf(stem, sizeof stem, "%03d_cam.raw", objmv_dump_n_ - 1);
        if (ReadBackRaw(mv_.Get(), mv_w_, mv_h_, 4, px))
            if (FILE* o = _wfopen((objmv_dump_dir_ / stem).c_str(), L"wb")) {
                const uint32_t head[4] = {0x564D424Fu, mv_w_, mv_h_, 4};
                fwrite(head, sizeof head, 1, o);
                fwrite(px.data(), 1, px.size(), o);
                fclose(o);
            }
        bound_rt_ = bound_ds_ = nullptr;
        binds_ = {};
    }
    Transition(objmv_mv_.res.Get(), objmv_mv_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {objmv_mv_.res.Get(), nullptr, nullptr};
    const DXGI_FORMAT fmt[3] = {kObjMvFormat, kBgra, kBgra};
    const float p[8] = {};
    Pass(kObjMvCompositeHlsl, "comp", kObjMvFormat, Cpu(mv_heap_.Get(), 0, rtv_inc_), t.w, t.h, src, fmt, p, -1);
    Transition(objmv_mv_.res.Get(), objmv_mv_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    objmv_composited_ = true;
    return true;
}

// LOCAL (PON): PON_OBJMV_GPUTIME=1, a timestamp (pairs around each pass)
void D3D12Backend::ObjMvStamp(int kind) {
    static const bool on = std::getenv("PON_OBJMV_GPUTIME") != nullptr;
    if (!on) return;
    constexpr uint32_t kMax = 16384;
    if (!objmv_qheap_) {
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kMax, 0};
        if (FAILED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&objmv_qheap_)))) return;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = BufferDesc(kMax * 8);
        for (auto& rb : objmv_qrb_)
            dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));
    }
    if (objmv_qn_ + 1 >= kMax || (!(objmv_qn_ & 1) && objmv_qn_ + 2 >= kMax)) return;
    if (!(objmv_qn_ & 1)) objmv_qk_.push_back(uint8_t(kind));
    cl_->EndQuery(objmv_qheap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, objmv_qn_++);
}

// at Present: this frame's stamps resolved; a frame whose GPU work is done read back (pairs summed)
void D3D12Backend::ObjMvGpuTimes() {
    if (!objmv_qheap_) return;
    for (int i = 0; i < kFrames; i++) {
        if (!objmv_qcount_[i] || fence_->GetCompletedValue() < objmv_qfence_[i]) continue;
        uint64_t* p = nullptr;
        D3D12_RANGE r{0, size_t(objmv_qcount_[i]) * 8};
        if (SUCCEEDED(objmv_qrb_[i]->Map(0, &r, reinterpret_cast<void**>(&p)))) {
            uint64_t freq = 1;
            queue_->GetTimestampFrequency(&freq);
            uint64_t ticks = 0;
            for (uint32_t q = 0; q + 1 < objmv_qcount_[i]; q += 2) {
                ticks += p[q + 1] - p[q];
                if (q / 2 < objmv_qkind_[i].size()) objmv_gpu_kind_ms_[objmv_qkind_[i][q / 2] % 3] += double(p[q + 1] - p[q]) * 1000.0 / double(freq);
            }
            D3D12_RANGE w{0, 0};
            objmv_qrb_[i]->Unmap(0, &w);
            objmv_gpu_ms_ += double(ticks) * 1000.0 / double(freq);
            objmv_gpu_frames_++;
        }
        objmv_qcount_[i] = 0;
    }
    if (!objmv_qn_) return;
    const int slot = int(frame_ % kFrames);
    if (objmv_qcount_[slot]) {  // still in flight: this frame's are dropped
        objmv_qn_ = 0;
        objmv_qk_.clear();
        return;
    }
    cl_->ResolveQueryData(objmv_qheap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, objmv_qn_ & ~1u, objmv_qrb_[slot].Get(), 0);
    objmv_qcount_[slot] = objmv_qn_ & ~1u;
    objmv_qkind_[slot].swap(objmv_qk_);
    objmv_qk_.clear();
    objmv_qfence_[slot] = fence_value_ + 1;  // the Submit of this present signals it
    objmv_qn_ = 0;
}

void D3D12Backend::ObjMvPresent() {
    const ObjMvConfig& cfg = ObjMvConfig::Get();
    if (!cfg.on) return;
    objmv_stat_.frames++;
    if (objmv_real_) {
        objmv_last_real_tick_ = objmv_tick_;
        objmv_stat_.real++;
    }
    objmv_match_.EndFrame(objmv_real_);
    // the scene: the target with the most depth tested draws this frame (a level draws hundreds; a menu's model a few)
    uint32_t best = 0, best_n = 0;
    for (auto& [rt, n] : objmv_rt_draws_)
        if (n > best_n) best = rt, best_n = n;
    // LOCAL (PON) agent/objmvpick: the old rule changed its mind every few seconds in 15:0, where a 512x256 target of the game
    // draws as many depth tested draws as the scene (430-570 each): while it was picked the scene's objects got no motion, and
    // each change made the motion targets again and reset the matcher. Now the scene is the target the renderer jitters and
    // feeds to the upscaler (this present's SceneMotion). A present without a scene end keeps the last pick while a 3D scene
    // still draws (>= 50 depth tested draws), and takes the old rule's target only if there was none. PON_OBJMV_PICK=0: old.
    static const bool pick_scene = [] {
        const char* v = std::getenv("PON_OBJMV_PICK");
        const bool on = !(v && *v == '0');
        LOGR("objmv: scene pick %s (PON_OBJMV_PICK=%s)", on ? "the upscaler's scene target" : "most depth tested draws (old)", v ? v : "unset");
        return on;
    }();
    uint32_t scene = best_n >= 50 ? best : 0;
    if (pick_scene) {
        if (objmv_sm_rt_) scene = objmv_sm_rt_;
        else if (best_n >= 50 && objmv_scene_rt_) scene = objmv_scene_rt_;
    }
    if (scene != objmv_scene_rt_) {
        objmv_picks_++;
        gpu::g_scene_faults[3]++;  // LOCAL (PON) agent/flicker
        uint32_t scene_n = 0;
        if (auto it = objmv_rt_draws_.find(scene); it != objmv_rt_draws_.end()) scene_n = it->second;
        LOGI("objmv: scene target %08X (%u depth tested draws; most %08X %u; scene end %08X) pick %llu", scene, scene_n, best, best_n,
             objmv_sm_rt_, (unsigned long long)objmv_picks_);
    }
    static const bool diag = std::getenv("PON_OBJMV_DIAG") != nullptr;
    if (diag && objmv_rt_draws_.size() > 1) {  // the other depth tested targets: size, draws, scene draws reading them
        static std::unordered_map<uint32_t, uint32_t> logged;
        for (auto& [rt, n] : objmv_rt_draws_) {
            if (rt == scene || n < 20 || logged[rt]++ % 1800) continue;
            const auto it = targets_.find(TargetMapKey(rt, false));
            LOGI("objmv diag: other target %08X %ux%u (guest %ux%u) fmt %u: %u depth tested draws; scene draws reading it %u",
                 rt, it != targets_.end() ? it->second.w : 0, it != targets_.end() ? it->second.h : 0,
                 it != targets_.end() ? it->second.gw : 0, it != targets_.end() ? it->second.gh : 0,
                 it != targets_.end() ? unsigned(it->second.fmt) : 0, n, objmv_rt_read_[rt]);
        }
    }
    objmv_rt_read_.clear();
    objmv_sm_rt_ = 0;
    objmv_scene_rt_ = scene;
    objmv_rt_draws_.clear();
    if (objmv_stat_.frames >= 600) {
        const auto& m = objmv_match_.last_stats;
        LOGI("objmv: last 600 presents: real %llu | last real frame draws %u matched %u unmatched %u same-mesh %u reordered %u | "
             "passes motion %llu lost %llu reactive %llu (no motion shader %llu) | cpu %.3f ms per real frame | made: motion vs %zu reactive ps %zu pipelines %zu | gpu %.3f ms per real frame (motion %.3f, %.3f, reactive %.3f; %llu measured)",
             (unsigned long long)objmv_stat_.real, m.draws, m.matched, m.unmatched, m.multi,
             m.reordered, (unsigned long long)objmv_stat_.motion, (unsigned long long)objmv_stat_.lost,
             (unsigned long long)objmv_stat_.reactive, (unsigned long long)objmv_stat_.nomv_vs,
             objmv_stat_.real ? objmv_stat_.cpu_ms / double(objmv_stat_.real) : 0.0, objmv_vs_.size(), objmv_rps_.size(), objmv_psos_.size(),
             objmv_gpu_frames_ ? objmv_gpu_ms_ / double(objmv_gpu_frames_) : 0.0,
             objmv_gpu_frames_ ? objmv_gpu_kind_ms_[0] / double(objmv_gpu_frames_) : 0.0,
             objmv_gpu_frames_ ? objmv_gpu_kind_ms_[1] / double(objmv_gpu_frames_) : 0.0,
             objmv_gpu_frames_ ? objmv_gpu_kind_ms_[2] / double(objmv_gpu_frames_) : 0.0, (unsigned long long)objmv_gpu_frames_);
        if (!objmv_rhist_.empty()) {
            std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> v(objmv_rhist_.begin(), objmv_rhist_.end());
            std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second.first > y.second.first; });
            for (size_t i = 0; i < v.size() && i < 16; i++)
            {
                const auto& f = objmv_rinfo_[v[i].first];
                LOGI("objmv: reactive draws texture %016llX: %llu draws %llu vertices | blend %X %X zbias %d slope %d zfunc %X prim %u count %u cull %u",
                     (unsigned long long)v[i].first, (unsigned long long)v[i].second.first, (unsigned long long)v[i].second.second, f[0], f[1],
                     int(f[2]), int(f[3]), f[4], f[5], f[6], f[7]);
            }
            objmv_rhist_.clear();
        }
        objmv_stat_ = {};
        objmv_gpu_ms_ = 0, objmv_gpu_frames_ = 0;
        for (double& k : objmv_gpu_kind_ms_) k = 0;  // per 600 presents
    }
    objmv_checked_ = objmv_real_ = objmv_cleared_ = objmv_composited_ = objmv_scene_end_ = objmv_dumped_now_ = objmv_replayed_ = false;
    objmv_ds_ = nullptr;
    objmv_recs_.clear();
    objmv_draw_id_ = 0;
    objmv_any_motion_ = false;
    objmv_lines_.clear();
    // proof dumps: which frames to save
    static const char* dir = std::getenv("PON_OBJMV_DUMP");
    if (dir && *dir) {
        static std::vector<double> at = [] {
            std::vector<double> v;
            const char* e = std::getenv("PON_OBJMV_DUMP_AT");
            for (const char* p = e ? e : ""; *p;) {
                v.push_back(std::atof(p));
                while (*p && *p != ',') p++;
                if (*p == ',') p++;
            }
            return v;
        }();
        static const int per = [] { const char* v = std::getenv("PON_OBJMV_DUMP_N"); return v ? std::max(1, std::atoi(v)) : 6; }();
        const auto t0 = g_objmv_t0;  // about the process start, as agent/mv's PON_MVDUMP_AT
        static size_t next = 0;
        static const bool by_tick = std::getenv("PON_OBJMV_DUMP_TICK") != nullptr;  // LOCAL (PON) agent/objsmooth: _AT counts logic ticks
        const double secs = by_tick ? double(app::g_game_ticks.load(std::memory_order_relaxed)) : std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (objmv_dump_left_ <= 0 && next < at.size() && secs >= at[next]) {
            char sub[32];
            std::snprintf(sub, sizeof sub, "objmv_%02zu_%ds", next, int(at[next]));
            objmv_dump_dir_ = std::filesystem::path(dir) / sub;
            objmv_dump_left_ = per;
            objmv_dump_n_ = 0;
            next++;
        }
        objmv_dumping_ = objmv_dump_left_ > 0;
    }
}

// rs: the rects buffer, reused across targets
void D3D12Backend::ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<D3D12_RECT>& rs) {
    depth_writes_++;  // LOCAL (PON)
    rs.clear();
    if (c.count && c.rects) {
        for (uint32_t i = 0; i < c.count; i++) {
            int32_t r[4];
            std::memcpy(r, c.rects + size_t(i) * sizeof(r), sizeof(r));
            rs.push_back(ScaledRect(t, r[0], r[1], r[2], r[3]));
        }
    } else {
        const auto& v = s.viewport;
        rs.push_back(ScaledRect(t, int(v.x), int(v.RowTop()), int(v.x + v.w), int(v.RowEnd())));  // LOCAL (PON): IMAX
    }
    if (t.depth) {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        D3D12_CLEAR_FLAGS cf = D3D12_CLEAR_FLAGS(((c.flags & kClearZ) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                 ((c.flags & kClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0));
        float reversed = 1 - std::clamp(c.z, 0.0f, 1.0f);
        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_), cf, reversed, UINT8(c.stencil),
                                   UINT(rs.size()), rs.data());
    } else {
        // pixels the CPU wrote before this clear go in first, a later upload would paint over the clear
        if (LatchCpuWrite(t)) UploadTarget(t, s.rt);
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        float col[4];
        Color(c.color, col);
        for (int i = 0; t.range != 1 && i < 3; i++) col[i] /= t.range;
        // D3DCLEAR_TARGET_R/G/B/A are bits 4 to 7, D3D12's write mask has the same order
        uint8_t mask = uint8_t((c.flags & kClearTarget) >> 4);
        if (mask == D3D12_COLOR_WRITE_ENABLE_ALL) {
            cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), col, UINT(rs.size()), rs.data());
        } else {
            ClearChannels(t, col, mask, rs);
        }
    }
    t.drawn = true;
}

// ClearChannels' pipeline for the target format and channel mask, kept in blit_psos_; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsureClearPipeline(DXGI_FORMAT rtv, uint8_t mask) {
    uint64_t seed = uint64_t(rtv) << 8 | mask;
    auto& pso = blit_psos_[Hash(kClearHlsl, std::strlen(kClearHlsl), seed)];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(kClearHlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(kClearHlsl, "psmain", "ps_5_0", h);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = mask;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

// a clear of some colour channels: drawn over each rect writing only those
void D3D12Backend::ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<D3D12_RECT>& rs) {
    ID3D12PipelineState* pso = EnsureClearPipeline(t.fmt, mask);
    if (!pso) {
        LOG_FIRST(4, "d3d12: channel clear pipeline failed, mask %X", mask);
        return;
    }
    SetBlitTarget(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h);
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, col, 4 * sizeof(float));
    uint32_t slot = AllocSrvSlots(1);
    for (const D3D12_RECT& r : rs) {
        cl_->RSSetScissorRects(1, &r);
        binds_ = {};
        DrawFullScreen(pso, cb.gpu, slot);
    }
}

void D3D12Backend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                         uint32_t stencil) {
    PerfScope perf_clear{g_perf.clear};
    if (cap_.file) {
        CapStep(s.rt);
        fprintf(cap_.file, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f\n", cap_.i++, s.rt.data, s.zs.data,
                flags, color, z);
    }
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && mv_scene_done_ && rt->data == mv_scene_rt_) {  // LOCAL (PON) agent/hud: a colour clear over the HUD so far
        if (hud_dirty_) HudMerge("a clear of the scene");
        if (hud_ref_on_) hud_ref_ok_ = false;
    }
    if (rt && hud_copied_ && (rt->data == hud_copy_rt_ || rt->data == mv_scene_rt_)) hud_final_bad_ = "a clear after the copy";  // LOCAL (PON) agent/hud
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(rt ? s.rt : s.zs, gw, gh);
    std::vector<D3D12_RECT> rs;
    ClearArgs c{.count = count, .rects = rects, .flags = flags, .color = color, .z = z, .stencil = stencil};
    for (Target* t : {rt, ds}) {
        if (t) ClearTarget(*t, s, c, rs);
    }
}

// one Blit per rect: for formats that differ
void D3D12Backend::CopyByDraw(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state,
                              Target& dst_t, const CopyList& l) {
    Transition(src_res, src_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst_t.res.Get(), dst_t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), dst_t.view, rtv_inc_);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    float gw = src_t.gw * l.kx, gh = src_t.gh * l.ky;  // the source in the guest pixels the rects use
    float src_scale = float(src_t.w) / gw;
    float dst_scale = float(dst_t.w) / dst_t.gw;
    // LOCAL (PON) cutscene: rows by the height ratio, the bottom edge rounded (the width ratio, truncated, left the last row
    // of some target sizes uncopied: see ScaledRect)
    const float dst_scale_y = dst_t.gh ? float(dst_t.h) / dst_t.gh : dst_scale;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        float whole_w = std::min(gw, float(dst_t.gw));
        float whole_h = std::min(gh, float(dst_t.gh));
        DrawnRect r{.x0 = 0, .y0 = 0, .x1 = whole_w, .y1 = whole_h};
        if (listed) r = ReadDrawnRect(l.src_rects, l.dst_points, i);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        D3D12_VIEWPORT vp{r.dx * dst_scale, r.dy * dst_scale_y, (r.x1 - r.x0) * dst_scale, (r.y1 - r.y0) * dst_scale_y,
                          0, 1};
        LONG right = std::min(LONG(std::lround(vp.TopLeftX + vp.Width)), LONG(dst_t.w));
        LONG bottom = std::min(LONG(std::lround(vp.TopLeftY + vp.Height)), LONG(dst_t.h));
        D3D12_RECT scissor{LONG(std::lround(vp.TopLeftX)), LONG(std::lround(vp.TopLeftY)), right, bottom};
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) continue;
        cl_->RSSetViewports(1, &vp);
        cl_->RSSetScissorRects(1, &scissor);
        binds_ = {};
        float uv[4] = {r.x0 / gw, r.y0 / gh, (r.x1 - r.x0) / gw, (r.y1 - r.y0) / gh};
        uint32_t taps = uint32_t(std::ceil(std::max(src_scale / dst_scale, 1.0f) - kTapsSlack));
        float mul = 1 / dst_t.range;
        BlitOptions o{.alpha = true, .taps = taps, .mul = mul, .rtv = dst_t.fmt};
        Blit(src_res, src_t.fmt, uv, o);
    }
    dst_t.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

// one CopyTextureRegion per rect, clamped to both targets
void D3D12Backend::CopyByRegion(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state,
                                Target& dst_t, const CopyList& l) {
    Transition(src_res, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(dst_t.res.Get(), dst_t.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{dst_t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{src_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    float dst_scale = float(dst_t.w) / dst_t.gw;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        D3D12_BOX b{0, 0, 0, std::min(src_t.w, dst_t.w), std::min(src_t.h, dst_t.h), 1};
        uint32_t dx = 0;
        uint32_t dy = 0;
        if (listed) {
            GuestRect r = ReadGuestRect(l.src_rects, i);
            b.left = ScaleUnsigned(r.left, dst_scale);
            const float sy = dst_t.gh ? float(dst_t.h) / dst_t.gh : dst_scale;  // LOCAL (PON) cutscene: rows by the height ratio
            b.top = UINT(std::lround(uint32_t(r.top) * double(sy)));
            b.right = std::min(UINT(std::lround(uint32_t(r.right) * double(dst_scale))), src_t.w);
            b.bottom = std::min(UINT(std::lround(uint32_t(r.bottom) * double(sy))), src_t.h);
            dx = b.left;
            dy = b.top;
            if (l.dst_points) {
                GuestPoint p = ReadGuestPoint(l.dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale);
                dy = UINT(std::lround(uint32_t(p.y) * double(sy)));
            }
        }
        if (b.right <= b.left || b.bottom <= b.top || dx >= dst_t.w || dy >= dst_t.h) continue;
        b.right = std::min<UINT>(b.right, b.left + dst_t.w - dx);
        b.bottom = std::min<UINT>(b.bottom, b.top + dst_t.h - dy);
        cl_->CopyTextureRegion(&dl, dx, dy, 0, &sl, &b);
    }
    dst_t.drawn = true;
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects,
                        uint32_t dst_points, float src_kx, float src_ky) {
    PerfScope perf_copy{g_perf.copy};
    Target* src_t = FindTarget(src, false);
    if (cap_.file) {
        const char* from = "memory";
        if (src_t) from = src_t->drawn ? "target" : "idle target";
        fprintf(cap_.file, "%04u copy %08X %s to %08X\n", cap_.i++, src.data, from, dst.data);
    }
    // pixels the CPU made: the copy happens in memory, textures and targets pick it up from there
    if (!src_t || !src_t->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            LOG_FIRST(8, "d3d12: CopyRects %08X to %08X skipped", src.data, dst.data);
        } else if (Target* dst_t = FindTarget(dst, false)) {
            UploadTarget(*dst_t, dst);
        }
        return;
    }
    Resolve(*src_t);
    Target* dst_t = EnsureTarget(dst, false);
    if (!dst_t || src_t == dst_t) return;
    if (hud_on_ && mv_scene_done_ && (src_t->data == mv_scene_rt_ || dst_t->data == mv_scene_rt_)) {  // LOCAL (PON) agent/hud
        if (src_t->data == mv_scene_rt_) {
            HudReadOut(dst_t->data, dst_t->gw, dst_t->gh, !count || !src_rects);
        } else {
            if (hud_dirty_) HudMerge("a copy onto the scene");
            if (hud_copied_) hud_final_bad_ = "a copy onto the scene after the copy";
        }
        if (hud_ref_on_ && dst_t->data == mv_scene_rt_) hud_ref_ok_ = false;
    }
    CopyList l{.count = count, .src_rects = src_rects, .dst_points = dst_points, .kx = src_kx, .ky = src_ky};
    if (src_t->fmt != dst_t->fmt || src_kx != 1 || src_ky != 1) {
        // formats or scales differ: drawn across
        CopyByDraw(*src_t, src_t->res.Get(), src_t->state, *dst_t, l);
        return;
    }
    CopyByRegion(*src_t, src_t->res.Get(), src_t->state, *dst_t, l);
    if (cap_.file) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_copy_%08X", cap_.i, dst_t->data);
        CapSave(*dst_t, name);
    }
}

void D3D12Backend::ResizeSwap() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc;
    // LOCAL (PON): the window is gone (closing: WM_CLOSE destroys it while the last frames are still drawn). Resizing the
    // swap chain of a destroyed window to 1x1 under frame generation removed the device at every exit ("lost the GPU",
    // then the renderer fallback); keep the buffers as they are for the last frames
    if (!IsWindow(hwnd) || !GetClientRect(hwnd, &rc)) return;
    // LOCAL (PON): PON_BB_SIZE=1280x720 (launcher picture capture): a minimised window still gets a back buffer of that size, so the
    // game's own overlays (statistics) can be saved as shown.bmp without a visible window
    static const std::pair<LONG, LONG> forced = [] {
        int fw = 0, fh = 0;
        if (const char* v = std::getenv("PON_BB_SIZE")) std::sscanf(v, "%dx%d", &fw, &fh);
        return std::pair<LONG, LONG>(fw, fh);
    }();
    if (forced.first > 1 && forced.second > 1 && IsIconic(hwnd)) rc = {0, 0, forced.first, forced.second};
    else if (IsIconic(hwnd) && bb_w_ > 1) return;  // LOCAL (PON): a minimised test window keeps the picture size it had (its client is 0x0)
    uint32_t w = std::max<LONG>(rc.right - rc.left, 1);
    uint32_t h = std::max<LONG>(rc.bottom - rc.top, 1);
    if (w == bb_w_ && h == bb_h_) return;
    StopFrameGen();  // LOCAL (ETM)
    gpu::nvsl::SetFg(0, false);  // LOCAL (PON): DLSS-G off before any resize (DLSS-G guide 12)
    Flush();
    for (auto& f : frames_) {
        if (f.fence) WaitFence(f.fence);
    }
    for (auto& b : bb_) b.Reset();
    if (fsr_) fsr_->BeforeResize();  // LOCAL (PON)
    swap_->ResizeBuffers(kFrames, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    CreateBackBufferViews();
    bb_w_ = w;
    bb_h_ = h;
}

void D3D12Backend::FinishCapture(const Surface& front) {
    CapStep(Surface{});
    if (Target* f = FindTarget(front, false)) CapSave(*f, "final");
    for (auto& t : cap_tex_) {
        char name[32];
        snprintf(name, sizeof(name), "tex_%08X", t.data);
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        CapSave({.res = t.res.Get(), .state = &st, .fmt = t.fmt, .w = t.w, .h = t.h}, name);
    }
    fclose(cap_.file);
    cap_.file = nullptr;
    cap_tex_.clear();
    LOGI("d3d12: frame captured to %s", cap_.dir.string().c_str());
}

void D3D12Backend::UploadGammaRamp() {
    constexpr uint32_t kRampBytes = 256 * 4;  // one BGRA texel per ramp entry
    ramp_dirty_ = false;
    Alloc a = Upload(kRampBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        uint8_t* p = a.cpu + i * 4;
        p[0] = ramp_[kRampBlue + i];
        p[1] = ramp_[kRampGreen + i];
        p[2] = ramp_[kRampRed + i];
        p[3] = 255;
        identity &= ramp_[kRampRed + i] == i && ramp_[kRampGreen + i] == i && ramp_[kRampBlue + i] == i;
    }
    gamma_ = !identity;
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{lut_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint.Offset = a.off;
    sl.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, 256, 1, 1, kRampBytes};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
}

void D3D12Backend::BlitFrame(Target& t) {
    // 16:9 when the console reports a widescreen display, else 4:3
    bool wide = app::Widescreen();
    float aspect = wide ? ::etm_present_aspect() : 4.0f / 3.0f;
    float w = float(bb_w_);
    float h = float(bb_h_);
    float uv[4] = {0, 0, 1, 1};
    if (wide) ::etm_present_film(uv, aspect);  // LOCAL (ETM): films without their black bars
    float vw = std::min(w, h * aspect);
    float vh = vw / aspect;
    // LOCAL (PON) cutscene: whole pixels, so an odd window size does not leave a half-covered (dark) last row or column
    vw = std::min(w, std::round(vw));
    vh = std::min(h, std::round(vh));
    D3D12_VIEWPORT vp{std::floor((w - vw) / 2), std::floor((h - vh) / 2), vw, vh, 0, 1};
    D3D12_RECT scissor{0, 0, LONG(bb_w_), LONG(bb_h_)};
    binds_ = {};
    // LOCAL (PON): FSR's picture (upscaled, the HUD on it) in place of the target, same place and crop
    ID3D12Resource* src = fsr_blit_src_ ? fsr_blit_src_ : t.res.Get();
    const DXGI_FORMAT src_fmt = fsr_blit_src_ ? fsr_blit_fmt_ : t.fmt;
    if (fsr_blit_src_) Transition(src, *fsr_blit_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    else Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    // LOCAL (ETM): films on a wider window: a dimmed copy zoomed to cover the screen behind the true-shape picture
    if (wide && vw < w - 1.0f && ::etm_present_fill()) {
        float cover = aspect * h / w;  // visible fraction of the picture's height when its width fills the screen
        cover = std::min(cover, 1.0f);
        float fuv[4] = {uv[0], uv[1] + uv[3] * (1 - cover) / 2, uv[2], uv[3] * cover};
        D3D12_VIEWPORT fvp{0, 0, w, h, 0, 1};
        cl_->RSSetViewports(1, &fvp);
        cl_->RSSetScissorRects(1, &scissor);
        Blit(src, src_fmt, fuv, {.gamma = gamma_, .mul = 0.3f});
    }
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    Blit(src, src_fmt, uv, {.gamma = gamma_});
}

void D3D12Backend::RenderUi(ID3D12GraphicsCommandList* cl) {
    std::lock_guard lock(app::UiLock());
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    if (IsIconic(static_cast<HWND>(app::Window())) && bb_w_ > 1 && std::getenv("PON_BB_SIZE"))  // LOCAL (PON): see ResizeSwap
        ImGui::GetIO().DisplaySize = ImVec2(float(bb_w_), float(bb_h_));
    ImGui::NewFrame();
    if (app::kGame.ui) app::kGame.ui(fps_);
    // LOCAL (PON) agent/shaders: the first start's shader prep, a line at the bottom left (input is never held)
    if (g_prep_running && g_prep_total) {
        char line[128];
        const uint32_t done = std::min(g_prep_done.load(), g_prep_total.load());
        snprintf(line, sizeof(line), app::ConsoleLook() ? "Getting the graphics ready: %u%%  (%u / %u)" : "Preparing shaders for your PC: %u%%  (%u / %u)", done * 100 / g_prep_total, done,
                 g_prep_total.load());
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        const ImVec2 ds = ImGui::GetIO().DisplaySize;
        const ImVec2 ts = ImGui::CalcTextSize(line);
        const ImVec2 p(ds.x * 0.02f, ds.y * 0.95f - ts.y);
        dl->AddRectFilled(ImVec2(p.x - 8, p.y - 5), ImVec2(p.x + ts.x + 8, p.y + ts.y + 5), IM_COL32(0, 0, 0, 170), 4.0f);
        dl->AddText(p, IM_COL32(140, 255, 140, 255), line);
    }
    ImGui::Render();
    ID3D12DescriptorHeap* uh[] = {ui_heap_.Get()};
    cl->SetDescriptorHeaps(1, uh);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cl);
}

void D3D12Backend::DrawFrame(Target* t, uint32_t bi) {
    D3D12_RESOURCE_STATES bs = D3D12_RESOURCE_STATE_PRESENT;
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), kRtvCount + bi, rtv_inc_);
    float black[4] = {0, 0, 0, 1};
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    if (t) BlitFrame(*t);
    RenderUi(cl_.Get());
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
}

void D3D12Backend::ReleaseOldTextures() {
    constexpr uint64_t kSweepEvery = 60;    // presents between sweeps
    constexpr size_t kTexturesKept = 2048;  // no sweep below this many
    constexpr uint64_t kIdleFrames = 600;
    // textures unused for ten seconds go, levels stream theirs in and out
    if (presents_ % kSweepEvery != 0 || textures_.size() <= kTexturesKept) return;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.frame + kIdleFrames < presents_) {
            CurrentFrame().garbage.push_back(it->second.res);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

void D3D12Backend::ResetFrame() {
    Frame& f = CurrentFrame();
    if (f.fence && fence_->GetCompletedValue() < f.fence) {
        auto perf_wait = PerfClock::now();
        WaitFence(f.fence);
        g_perf.wait += PerfMs(perf_wait);
    }
    f.alloc->Reset();
    f.garbage.clear();
    f.used = 0;
    f.srv = 0;
    cl_->Reset(f.alloc.Get(), nullptr);
    Begin();
}

void D3D12Backend::CountFps() {
    fps_n_++;
    auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - fps_t_).count();
    if (el >= 0.5) {
        fps_ = fps_n_ / el;
        fps_n_ = 0;
        fps_t_ = now;
    }
}

// LOCAL (ETM): over the target in place, from a copy of it
void D3D12Backend::MotionBlur(const Surface& rt, float dx, float dy) {
    Target* t = FindTarget(rt, false);
    if (!t || !t->drawn) return;
    Resolve(*t);
    ID3D12Resource* src[3] = {Feedback(*t), nullptr, nullptr};
    if (!src[0]) return;
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const DXGI_FORMAT fmt[3] = {t->fmt, t->fmt, t->fmt};
    const float p[8] = {dx, dy};
    Pass(kMotionBlurHlsl, "psmain", t->fmt, View(*t), t->w, t->h, src, fmt, p, -1);
}

// LOCAL (PON): split screen (src/game/split.cpp, research\split_status.md). Frames alternate between the two players'
// views; each frame's picture (after the post effects, before the HUD) is kept as its view's latest, then both latest
// pictures are drawn into the target: left (top) half = the middle half of view 0, right (bottom) half = the middle half of
// view 1, a dark line between. Both are drawn at the window's shape, so each half keeps the true aspect (a narrower view,
// as in any split screen). Until both views have a picture the frame is left as it is.
void D3D12Backend::SplitMark(int view, int layout, const Surface& rt) {
    if (view < 0 || view > 1) return;
    Target* t = FindTarget(rt, false);
    if (!t || !t->drawn) return;
    // LOCAL (PON) agent/split60: the split was off for a while (cutscene, menu, new level): the kept pictures are from before it.
    // The other half showed one frame of the OLD level (run detlv: the lobby beside 15:0). Start with this frame's view alone.
    if (presents_ > split_last_ + 4) {
        split_have_[0] = split_have_[1] = false;
        LOG_FIRST(40, "split: join starts at present %llu (last split frame %llu), view %d", (unsigned long long)presents_, (unsigned long long)split_last_, view);
    }
    split_last_ = presents_;
    Resolve(*t);
    D3D12_RESOURCE_DESC want = t->res->GetDesc();
    want.Flags = D3D12_RESOURCE_FLAG_NONE;
    for (int i = 0; i < 2; i++) {
        if (!split_stash_[i]) continue;
        const D3D12_RESOURCE_DESC have = split_stash_[i]->GetDesc();
        if (have.Width != want.Width || have.Height != want.Height || have.Format != want.Format) {
            Release(split_stash_[i]);
            split_stash_[i].Reset();
            split_have_[i] = false;
        }
    }
    ComPtr<ID3D12Resource>& mine = split_stash_[view];
    if (!mine) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        split_stash_state_[view] = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &want, split_stash_state_[view], nullptr,
                                                 IID_PPV_ARGS(&mine))))
            return;
    }
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(mine.Get(), split_stash_state_[view], D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(mine.Get(), t->res.Get());
    split_have_[view] = true;
    // LOCAL (PON) agent/split60: the first frame after a load or a cutscene has this view alone: it stands in for the other half for
    // that one frame (left as it was, the frame was full width: a flash)
    if (!split_have_[0] || !split_have_[1]) LOG_FIRST(20, "split: present %llu, only view %d yet: shown in both halves", (unsigned long long)presents_, view);
    const int other = split_have_[1 - view] ? 1 - view : view;
    Transition(split_stash_[view].Get(), split_stash_state_[view], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (other != view) Transition(split_stash_[other].Get(), split_stash_state_[other], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {split_stash_[view ? other : view].Get(), split_stash_[view ? view : other].Get(), nullptr};
    const DXGI_FORMAT fmt[3] = {t->fmt, t->fmt, t->fmt};
    // p0.x layout, p0.y half the divider's width in uv
    const float p[8] = {float(layout), layout ? 1.5f / float(t->h) : 1.5f / float(t->w)};
    Pass(kSplitHlsl, "psmain", t->fmt, View(*t), t->w, t->h, src, fmt, p, -1);
}

// LOCAL (ETM): the bloom of t, a quarter of the console's size whatever the render scale; null on failure
ID3D12Resource* D3D12Backend::Bloom(Target& t) {
    const uint32_t w = std::max(1u, t.gw / 4), h = std::max(1u, t.gh / 4);
    if (!bloom_heap_) CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false, bloom_heap_);
    if (!bloom_heap_) return nullptr;
    if (w != bloom_w_ || h != bloom_h_ || !bloom_[0] || !bloom_[1]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        for (int i = 0; i < 2; i++) {
            if (bloom_[i]) Release(bloom_[i]);
            bloom_[i].Reset();
            bloom_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, bloom_state_[i], nullptr,
                                                     IID_PPV_ARGS(&bloom_[i])))) {
                return nullptr;
            }
            dev_->CreateRenderTargetView(bloom_[i].Get(), nullptr, Cpu(bloom_heap_.Get(), i, rtv_inc_));
        }
        bloom_w_ = w;
        bloom_h_ = h;
    }
    auto step = [&](const char* entry, int to, ID3D12Resource* from, DXGI_FORMAT from_fmt, float x, float y) {
        Transition(bloom_[to].Get(), bloom_state_[to], D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[3] = {from, nullptr, nullptr};
        const DXGI_FORMAT fmt[3] = {from_fmt, kBgra, kBgra};
        const float p[8] = {x, y};
        Pass(kPostHlsl, entry, kBgra, Cpu(bloom_heap_.Get(), to, rtv_inc_), w, h, src, fmt, p, -1);
        Transition(bloom_[to].Get(), bloom_state_[to], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    };
    ID3D12Resource* scene = Feedback(t);
    if (!scene) return nullptr;
    step("bright", 0, scene, t.fmt, 0, 0);
    step("blur", 1, bloom_[0].Get(), kBgra, 1.5f / w, 0);
    step("blur", 0, bloom_[1].Get(), kBgra, 0, 1.5f / h);
    return bloom_[0].Get();
}

// LOCAL (ETM): ambient occlusion at half size from the depth z, multiplied into t (research\graphics_fx.md)
void D3D12Backend::AmbientOcclusion(Target& t, Target& z, float strength) {
    const uint32_t w = std::max(1u, t.w / 2), h = std::max(1u, t.h / 2);
    if (!ao_heap_) CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false, ao_heap_);
    if (!ao_heap_) return;
    if (w != ao_w_ || h != ao_h_ || !ao_[0] || !ao_[1]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        for (int i = 0; i < 2; i++) {
            if (ao_[i]) Release(ao_[i]);
            ao_[i].Reset();
            ao_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, ao_state_[i], nullptr,
                                                     IID_PPV_ARGS(&ao_[i])))) {
                return;
            }
            dev_->CreateRenderTargetView(ao_[i].Get(), nullptr, Cpu(ao_heap_.Get(), i, rtv_inc_));
        }
        ao_w_ = w;
        ao_h_ = h;
    }
    // LOCAL (PON): the depth buffer's own w buffer constants (recorded at its scene draws) instead of ETM's far/near guess:
    // iz = d + zx = K / w with K = zx * zy, the w of the near plane (the w buffer's scale differs from level to level: in
    // the office w is 13.3 world units per unit of view distance, research\light_shafts.md). So the radius is given in near
    // plane distances (PON_AO_RADIUS; R = radius * K, about 10 world units at 0.5 in the office), seen through a focal
    // length of PON_AO_FOCAL picture heights (pass_hlsl.h kAoHlsl)
    static const float radius = [] {
        const char* v = std::getenv("PON_AO_RADIUS");
        return std::clamp(v && *v ? float(std::atof(v)) : 0.5f, 0.01f, 100.0f);
    }();
    static const float focal = [] {
        const char* v = std::getenv("PON_AO_FOCAL");
        return std::clamp(v && *v ? float(std::atof(v)) : 0.9f, 0.2f, 5.0f);
    }();
    const float zx = depth_wscale_.count(z.data) ? depth_wscale_[z.data] : 0.0f;
    const float zy = depth_wzy_.count(z.data) ? depth_wzy_[z.data] : 0.0f;
    if (!(zx > 0.0f) || !(zy > 0.0f)) {
        LOG_FIRST(4, "ao: no w buffer constants for depth %08X", z.data);
        return;
    }
    const float K = zx * zy;
    static const float debug = [] {
        const char* v = std::getenv("ETM_AO_DEBUG");
        return v && *v ? float(std::atoi(v)) : 0.0f;
    }();
    LOG_FIRST(4, "ao: running, scene %ux%u depth %ux%u strength %.2f debug %.0f zx %g zy %g radius %g", t.w, t.h, z.w, z.h, strength,
              debug, zx, zy, radius);
    const float fullpx[2] = {1.0f / t.w, 1.0f / t.h};
    Transition(z.res.Get(), z.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    // 0: the occlusion, 1 and 0 again: blurred along x then y, each step reading the depth too
    auto step = [&](const char* entry, int to, ID3D12Resource* from, float sx, float sy) {
        Transition(ao_[to].Get(), ao_state_[to], D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[3] = {from, nullptr, z.res.Get()};
        const DXGI_FORMAT fmt[3] = {kBgra, kBgra, kDepthRead};
        // the occlusion pass: p0.z the focal length, p0.w K / R = 1 / radius; the blurs only read p0.xy
        const float p[8] = {sx, sy, focal, 1.0f / radius, fullpx[0], fullpx[1], zx, debug};
        Pass(kAoHlsl, entry, kBgra, Cpu(ao_heap_.Get(), to, rtv_inc_), w, h, src, fmt, p, -1);
        Transition(ao_[to].Get(), ao_state_[to], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    };
    step("ssao", 0, nullptr, 1.0f / w, 1.0f / h);
    step("aoblur", 1, ao_[0].Get(), 1.0f / w, 0);
    step("aoblur", 0, ao_[1].Get(), 0, 1.0f / h);
    ID3D12Resource* scene = Feedback(t);
    if (!scene) return;
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {scene, ao_[0].Get(), z.res.Get()};  // the depth only for ETM_AO_DEBUG=2
    const DXGI_FORMAT fmt[3] = {t.fmt, kBgra, kDepthRead};
    const float p[8] = {1.0f / t.w, 1.0f / t.h, strength, K, fullpx[0], fullpx[1], zx, debug};
    Pass(kAoHlsl, "aoapply", t.fmt, View(t), t.w, t.h, src, fmt, p, -1);
}

// LOCAL (PON): light shafts (research\light_shafts.md). The light panels' texture names, as the texture pack knows them;
// PON_LIGHT_TEX="hex,hex" adds names for testing, PON_LIGHT_LOG=1 logs each stage 0 texture name once.
namespace {
const std::vector<uint64_t>& LightTextures() {
    static const std::vector<uint64_t> names = [] {
        std::vector<uint64_t> v = {
            0x87A1D95938312BF3ull,  // office ceiling light panel (louvred, 256x256; Metacortex, level 4)
            0x6522F0430132EC95ull,  // LOCAL (PON): office ceiling light panel, the far/rear rows (4:0 Rat Maze; ~180 units, face up)
        };
        if (const char* e = std::getenv("PON_LIGHT_TEX")) {
            for (const char* p = e; *p;) {
                char* end = nullptr;
                uint64_t n = std::strtoull(p, &end, 16);
                if (end == p) break;
                v.push_back(n);
                p = *end ? end + 1 : end;
            }
        }
        return v;
    }();
    return names;
}
// beams or shafts on: the light draws give the camera too
bool BeamsWanted() {
    static const int env = [] { const char* v = std::getenv("PON_FX_BEAMS"); return v && *v ? std::atoi(v) : -1; }();
    static const int envs = [] { const char* v = std::getenv("PON_FX_SHAFTS"); return v && *v ? std::atoi(v) : -1; }();
    return (env >= 0 ? env > 0 : app::Get().light_beams) || (envs >= 0 ? envs > 0 : app::Get().light_shafts);
}
void Sub3(const float* a, const float* b, float* o) { for (int i = 0; i < 3; i++) o[i] = a[i] - b[i]; }
float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void Cross3(const float* a, const float* b, float* o) {
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}
float Norm3(float* a) {
    float l = std::sqrt(Dot3(a, a));
    if (l > 0) for (int i = 0; i < 3; i++) a[i] /= l;
    return l;
}
}  // namespace

// a draw with a light texture: its quads become panels, in the draw's object space
void D3D12Backend::CollectLight(const State& s, const Assembled& a, const DrawConstants& c) {
    static const bool log = std::getenv("PON_LIGHT_LOG") != nullptr;
    if (log) {
        static std::unordered_set<uint64_t> seen;
        if (seen.size() < 20000 && seen.insert(stage0_name_).second) {
            TextureDesc d{};
            Describe(s.textures[0], d);
            LOGI("lights: texture %016llX at %08X %ux%u, draw of %u indices %u vertices, rt %08X", (unsigned long long)stage0_name_,
                 d.data, d.width, d.height, a.index_count, a.draw_count, s.rt.data);
        }
    }
    const auto& names = LightTextures();
    if (std::find(names.begin(), names.end(), stage0_name_) != names.end()) app::NoteLightPanel();  // LOCAL (PON): Make previews waits for the office's ceiling lights
    if (!BeamsWanted()) return;
    if (std::find(names.begin(), names.end(), stage0_name_) == names.end()) return;
    if (c.zparams[0] == 0) {
        LOG_FIRST(2, "lights: a light draw on a z buffer, not a w buffer: skipped");
        return;
    }
    static const int row0 = [] { const char* v = std::getenv("PON_LIGHT_ROW"); return v ? std::atoi(v) + 96 : 2; }();
    float m[4][4];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) m[r][k] = s.vsc[size_t(row0 + r)][size_t(k)];
    // the program divides by w, then takes the viewport from c-96 (scale, and w's scale in .w) and c-95 (offset): the
    // screen pixel is (sx Mx.X / Mw.X + ox), the w written s Mw.X. Folded into the rows: x' = s (sx Mx + ox Mw), y' alike.
    const auto& vs0 = s.vsc[0];
    const auto& vs1 = s.vsc[1];
    const float ws = vs0[3] != 0 ? vs0[3] : 1.0f;
    for (int k = 0; k < 4; k++) {
        const float mw = m[3][k];
        m[0][k] = ws * (vs0[0] * m[0][k] + vs1[0] * mw);
        m[1][k] = ws * (vs0[1] * m[1][k] + vs1[1] * mw);
        m[3][k] = ws * mw;
    }
    // Each panel has its own world matrix (its vertices are local). Rows x, y, w of M (A, t) take a point to (x w, y w, w)
    // of the screen: the first light draw's object space is the common one, X0 = A0^-1 (Aj X + tj - t0)
    if (!light_have_m_) {
        std::memcpy(light_m_, m, sizeof m);
        light_z_[0] = c.zparams[0];
        light_z_[1] = c.zparams[1];
        const float(&r)[4][4] = light_m_;
        const float A[3][3] = {{r[0][0], r[0][1], r[0][2]}, {r[1][0], r[1][1], r[1][2]}, {r[3][0], r[3][1], r[3][2]}};
        const float det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
                          A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
        if (!(std::fabs(det) > 1e-20f)) return;
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 3; k++) {
                const int r1 = (k + 1) % 3, r2 = (k + 2) % 3, c1 = (i + 1) % 3, c2 = (i + 2) % 3;
                light_inv_[i][k] = (A[r1][c1] * A[r2][c2] - A[r1][c2] * A[r2][c1]) / det;
            }
        light_have_m_ = true;
    }
    auto common = [&](float* x) {
        const float y[3] = {m[0][0] * x[0] + m[0][1] * x[1] + m[0][2] * x[2] + m[0][3] - light_m_[0][3],
                            m[1][0] * x[0] + m[1][1] * x[1] + m[1][2] * x[2] + m[1][3] - light_m_[1][3],
                            m[3][0] * x[0] + m[3][1] * x[1] + m[3][2] * x[2] + m[3][3] - light_m_[3][3]};
        for (int i = 0; i < 3; i++) x[i] = light_inv_[i][0] * y[0] + light_inv_[i][1] * y[1] + light_inv_[i][2] * y[2];
    };
    const VertexElement& e = a.elements[0];
    if (!(a.regs & 1) || e.buffer >= a.buffer_count) return;
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (e.format != DXGI_FORMAT_R32G32B32_FLOAT && e.format != DXGI_FORMAT_R32G32B32A32_FLOAT) {
        LOG_FIRST(4, "lights: position format %u not read", e.format);
        return;
    }
    auto pos = [&](uint32_t i, float* o) {
        if (size_t(i) * vb.stride + e.offset + 12 > vb.bytes) return false;
        std::memcpy(o, vb.src + size_t(i) * vb.stride + e.offset, 12);
        common(o);
        return true;
    };
    const uint32_t n = a.index_count ? a.index_count : a.draw_count;
    auto vert = [&](uint32_t k) -> uint32_t {
        if (!a.index_count) return k;
        uint32_t ix = a.index16 ? static_cast<const uint16_t*>(a.index_src)[k] : static_cast<const uint32_t*>(a.index_src)[k];
        return uint32_t(int32_t(ix) + a.base_vertex);
    };
    if (a.topology != Topology::Triangles || n < 3) return;
    // triangles, then those sharing a vertex position joined (union find): one group per panel
    struct Tri { float p[3][3]; };
    std::vector<Tri> tris;
    const uint32_t count = a.strip ? n - 2 : n / 3;
    for (uint32_t t = 0; t < count && tris.size() < 4096; t++) {
        Tri tr;
        bool ok = true;
        for (int k = 0; k < 3; k++) ok = ok && pos(vert(a.strip ? t + uint32_t(k) : t * 3 + uint32_t(k)), tr.p[k]);
        float e1[3], e2[3], cr[3];
        if (!ok) continue;
        Sub3(tr.p[1], tr.p[0], e1);
        Sub3(tr.p[2], tr.p[0], e2);
        Cross3(e1, e2, cr);
        if (Dot3(cr, cr) < 1e-8f) continue;
        tris.push_back(tr);
    }
    std::vector<int> up(tris.size());
    for (size_t i = 0; i < up.size(); i++) up[i] = int(i);
    std::function<int(int)> root = [&](int i) { return up[size_t(i)] == i ? i : up[size_t(i)] = root(up[size_t(i)]); };
    for (size_t i = 0; i < tris.size(); i++)
        for (size_t j = i + 1; j < tris.size(); j++) {
            int shared = 0;
            for (int x = 0; x < 3; x++)
                for (int y = 0; y < 3; y++) {
                    float d[3];
                    Sub3(tris[i].p[x], tris[j].p[y], d);
                    if (Dot3(d, d) < 1e-4f) shared++;
                }
            if (shared >= 2) up[size_t(root(int(i)))] = root(int(j));
        }
    for (size_t g = 0; g < tris.size(); g++) {
        if (root(int(g)) != int(g) || lights_.size() >= 256) continue;
        // the group's plane from its first triangle, its axes from the longest edge
        const Tri& t0 = tris[g];
        float ax[3] = {}, nrm[3], e1[3], e2[3], best = -1;
        for (int k = 0; k < 3; k++) {
            float d[3];
            Sub3(t0.p[(k + 1) % 3], t0.p[k], d);
            if (Dot3(d, d) > best) best = Dot3(d, d), std::memcpy(ax, d, sizeof d);
        }
        Sub3(t0.p[1], t0.p[0], e1);
        Sub3(t0.p[2], t0.p[0], e2);
        Cross3(e1, e2, nrm);
        Norm3(nrm);
        // the longest edge of a rectangle's triangle is its diagonal: the sides are halfway between it and its normal
        float bx[3];
        Norm3(ax);
        Cross3(nrm, ax, bx);
        float s1[3], s2[3];
        for (int k = 0; k < 3; k++) s1[k] = ax[k] + bx[k], s2[k] = ax[k] - bx[k];
        Norm3(s1);
        Norm3(s2);
        float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
        auto extend = [&](const float* p, const float* u, const float* v) {
            float x = Dot3(p, u), y = Dot3(p, v);
            lo[0] = std::min(lo[0], x), hi[0] = std::max(hi[0], x), lo[1] = std::min(lo[1], y), hi[1] = std::max(hi[1], y);
        };
        // pick the axis pair (edge aligned or diagonal aligned) with the smaller area: a rectangle's own sides
        float area[2];
        const float* axes[2][2] = {{s1, s2}, {ax, bx}};
        for (int pick = 0; pick < 2; pick++) {
            lo[0] = lo[1] = 1e30f;
            hi[0] = hi[1] = -1e30f;
            for (size_t i = 0; i < tris.size(); i++)
                if (root(int(i)) == int(g))
                    for (int k = 0; k < 3; k++) extend(tris[i].p[k], axes[pick][0], axes[pick][1]);
            area[pick] = (hi[0] - lo[0]) * (hi[1] - lo[1]);
        }
        const int pick = area[0] <= area[1] ? 0 : 1;
        lo[0] = lo[1] = 1e30f;
        hi[0] = hi[1] = -1e30f;
        float depth = 0;
        int nv = 0;
        for (size_t i = 0; i < tris.size(); i++)
            if (root(int(i)) == int(g))
                for (int k = 0; k < 3; k++) extend(tris[i].p[k], axes[pick][0], axes[pick][1]), depth += Dot3(tris[i].p[k], nrm), nv++;
        depth /= float(std::max(nv, 1));
        LightPanel lp{};
        const float cu = 0.5f * (lo[0] + hi[0]), cv = 0.5f * (lo[1] + hi[1]);
        const float hu = 0.5f * (hi[0] - lo[0]), hv = 0.5f * (hi[1] - lo[1]);
        for (int k = 0; k < 3; k++) {
            lp.c[k] = axes[pick][0][k] * cu + axes[pick][1][k] * cv + nrm[k] * depth;
            lp.a[k] = axes[pick][0][k] * hu;
            lp.b[k] = axes[pick][1][k] * hv;
            lp.n[k] = nrm[k];
        }
        lp.size = std::max(hu, hv) * 2;
        lp.tex = stage0_name_;  // LOCAL (PON)
        if (lp.size > 0) lights_.push_back(lp);
    }
}

// a full screen pass with up to 136 float4 constants
void D3D12Backend::BigPass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                           uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3],
                           const float* p, uint32_t n) {
    ID3D12PipelineState* pso = EnsurePassPipeline(hlsl, entry, rtv, -1);
    if (!pso) return;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = i < 3 && src[i] ? fmt[i] : kBgra;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(i < 3 ? src[i] : nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    Alloc cb = Upload(136 * 16, 256);
    std::memset(cb.cpu, 0, 136 * 16);
    std::memcpy(cb.cpu, p, std::min(n, 136u * 4) * sizeof(float));
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(w, h);
    DrawFullScreen(pso, cb.gpu, slot);
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::LightShafts(Target& t, Target& z, const Effects& fx) {
    // LOCAL (PON): one half size target, rgb the light, a the view w (float, for the depth aware upsample)
    constexpr DXGI_FORMAT kVolFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const uint32_t w2 = std::max(1u, t.w / 2), h2 = std::max(1u, t.h / 2);
    if (!shaft_heap_) CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, false, shaft_heap_);
    if (!shaft_heap_) return;
    if (t.w != shaft_w_ || t.h != shaft_h_ || !shaft_[0]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        for (int i = 0; i < 1; i++) {
            D3D12_RESOURCE_DESC td = Texture2DDesc(kVolFmt, w2, h2);
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (shaft_[i]) Release(shaft_[i]);
            shaft_[i].Reset();
            shaft_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, shaft_state_[i], nullptr,
                                                     IID_PPV_ARGS(&shaft_[i]))))
                return;
            dev_->CreateRenderTargetView(shaft_[i].Get(), nullptr, Cpu(shaft_heap_.Get(), uint32_t(i), rtv_inc_));
        }
        shaft_w_ = t.w;
        shaft_h_ = t.h;
    }
    // GPU time of the passes (PON_SHAFT_TIME=1): timestamps 2 per frame slot, read 8 frames later
    static const bool timed = std::getenv("PON_SHAFT_TIME") != nullptr;
    const uint32_t ts_slot = uint32_t(presents_ % 8);
    if (timed && !shaft_ts_) {
        D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 16, 0};
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 16 * 8;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&shaft_ts_))) ||
            FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&shaft_ts_rb_))))
            shaft_ts_.Reset();
    }
    if (timed && shaft_ts_) {
        uint64_t* r = nullptr;
        const uint32_t old = (ts_slot + 1) % 8;
        D3D12_RANGE rr{old * 16, old * 16 + 16};
        if (presents_ >= 8 && SUCCEEDED(shaft_ts_rb_->Map(0, &rr, reinterpret_cast<void**>(&r)))) {
            uint64_t freq = 0;
            queue_->GetTimestampFrequency(&freq);
            if (freq && r[old * 2 + 1] > r[old * 2]) {
                shaft_ms_sum_ += double(r[old * 2 + 1] - r[old * 2]) * 1000.0 / double(freq);
                shaft_ms_n_++;
            }
            D3D12_RANGE none{0, 0};
            shaft_ts_rb_->Unmap(0, &none);
        }
        if (shaft_ms_n_ >= 300) {
            LOGI("shafts: GPU %.3f ms a frame (%ux%u, shafts %u beams %u, %zu panels)", shaft_ms_sum_ / shaft_ms_n_, t.w, t.h,
                 fx.shafts, fx.beam_strength, lights_.size());
            shaft_ms_sum_ = 0;
            shaft_ms_n_ = 0;
        }
        cl_->EndQuery(shaft_ts_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, ts_slot * 2);
    }

    // the camera from the light draws' matrix M: guest pixel (x, y) at view w is M's rows x, y, w = (x w, y w, w)
    float q[136 * 4] = {};
    q[0] = 1.0f / t.w, q[1] = 1.0f / t.h, q[2] = float(t.gw), q[3] = float(t.gh);
    q[4] = light_z_[0], q[5] = light_z_[1];
    q[7] = float(double(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000000000LL) * 1e-9);
    bool cam = false;
    float C[3] = {};
    if (light_have_m_) {
        const float(&m)[4][4] = light_m_;
        const float A[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[3][0], m[3][1], m[3][2]}};
        const float det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
                          A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
        if (std::fabs(det) > 1e-20f) {
            float inv[3][3];
            for (int r = 0; r < 3; r++)
                for (int k = 0; k < 3; k++) {
                    const int r1 = (k + 1) % 3, r2 = (k + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
                    inv[r][k] = (A[r1][c1] * A[r2][c2] - A[r1][c2] * A[r2][c1]) / det;
                }
            const float tv[3] = {m[0][3], m[1][3], m[3][3]};
            for (int r = 0; r < 3; r++) {
                q[8 + r * 4] = inv[r][0], q[9 + r * 4] = inv[r][1], q[10 + r * 4] = inv[r][2];
                C[r] = -(inv[r][0] * tv[0] + inv[r][1] * tv[1] + inv[r][2] * tv[2]);
                q[20 + r] = C[r];
            }
            // the forward rows for the shader's panel colour lookup: q6 x', q8 y', q9 w'
            for (int k = 0; k < 4; k++) q[24 + k] = m[0][k], q[32 + k] = m[1][k], q[36 + k] = m[3][k];
            cam = true;
        }
    }
    // the volumes: every panel that faces down (a ceiling light) hangs one straight down the world's vertical, nearest
    // first. The panels are in the first light draw's object space, which is the world turned about its vertical only
    // (the engine is y up): down is -y there. PON_BEAM_DOWN="x,y,z" overrides, PON_BEAM_SLANT tilts along the panel.
    static const float slant = [] { const char* v = std::getenv("PON_BEAM_SLANT"); return v ? float(std::atof(v)) : 0.0f; }();
    static const float reach = [] { const char* v = std::getenv("PON_BEAM_LENGTH"); return v ? float(std::atof(v)) : 3.0f; }();
    static const float spread = [] { const char* v = std::getenv("PON_BEAM_SPREAD"); return v ? float(std::atof(v)) : 0.5f; }();
    static const std::array<float, 3> down0 = [] {
        std::array<float, 3> d = {0, -1, 0};
        if (const char* v = std::getenv("PON_BEAM_DOWN")) std::sscanf(v, "%f,%f,%f", &d[0], &d[1], &d[2]);
        Norm3(d.data());
        return d;
    }();
    constexpr uint32_t kVB = 12, kMaxBeams = (136 - kVB) / 4;
    uint32_t nb = 0;
    if (cam && !lights_.empty()) {
        std::vector<std::pair<float, size_t>> order;
        for (size_t i = 0; i < lights_.size(); i++) {
            if (std::fabs(Dot3(lights_[i].n, down0.data())) < 0.7f) continue;  // a wall light: not a ceiling panel
            // LOCAL (PON): a panel behind the camera or far off screen only wastes one of the few volume slots (the nearest ones
            // used to be taken by panels behind the view); beams hang DOWN, so a panel above the top edge still counts
            {
                const float* P = lights_[i].c;
                const float x = q[24] * P[0] + q[25] * P[1] + q[26] * P[2] + q[27], y = q[32] * P[0] + q[33] * P[1] + q[34] * P[2] + q[35];
                const float w = q[36] * P[0] + q[37] * P[1] + q[38] * P[2] + q[39];
                if (w <= 1e-3f) continue;
                const float px = x / w, py = y / w;
                if (px < -0.6f * float(t.gw) || px > 1.6f * float(t.gw) || py < -1.2f * float(t.gh) || py > 1.3f * float(t.gh)) continue;
            }
            float d[3];
            Sub3(lights_[i].c, C, d);
            order.push_back({Dot3(d, d), i});
        }
        std::sort(order.begin(), order.end());
        for (const auto& [dist, i] : order) {
            if (nb >= kMaxBeams) break;
            const LightPanel& lp = lights_[i];
            float n[3] = {lp.n[0], lp.n[1], lp.n[2]};
            if (Dot3(n, down0.data()) < 0) for (float& x : n) x = -x;
            float a[3] = {lp.a[0], lp.a[1], lp.a[2]};
            Norm3(a);
            float D[3];
            for (int k = 0; k < 3; k++) D[k] = down0[size_t(k)] + a[k] * slant;
            Norm3(D);
            float* b = &q[(kVB + nb * 4) * 4];
            const float len = lp.size * reach;
            b[0] = lp.c[0], b[1] = lp.c[1], b[2] = lp.c[2], b[3] = len;
            b[4] = lp.a[0], b[5] = lp.a[1], b[6] = lp.a[2], b[7] = spread;
            b[8] = lp.b[0], b[9] = lp.b[1], b[10] = lp.b[2], b[11] = 1.0f;
            // cross(a, b) must point along +n for the shader's N: flip b otherwise
            float cr[3];
            Cross3(lp.a, lp.b, cr);
            if (Dot3(cr, n) < 0) b[8] = -b[8], b[9] = -b[9], b[10] = -b[10];
            b[12] = D[0], b[13] = D[1], b[14] = D[2], b[15] = 1.0f / std::max(Dot3(D, n), 0.2f);
            nb++;
        }
    }
    q[23] = float(nb);
    // LOCAL (PON): PON_SHAFT_PANELS=1 logs every panel's screen position (guest pixels), distance and facing, ~once a second
    if (static const bool pl = std::getenv("PON_SHAFT_PANELS") != nullptr; pl && cam && presents_ % 30 == 0) {
        for (size_t i = 0; i < lights_.size(); i++) {
            const float* P = lights_[i].c;
            float x = q[24] * P[0] + q[25] * P[1] + q[26] * P[2] + q[27], y = q[32] * P[0] + q[33] * P[1] + q[34] * P[2] + q[35];
            float w = q[36] * P[0] + q[37] * P[1] + q[38] * P[2] + q[39];
            LOGI("panels: %zu tex %016llX px (%.0f %.0f) w %.0f size %.0f n (%.2f %.2f %.2f) a %.0f b %.0f", i, (unsigned long long)lights_[i].tex, double(x / w), double(y / w), double(w),
                 double(lights_[i].size), double(lights_[i].n[0]), double(lights_[i].n[1]), double(lights_[i].n[2]),
                 double(std::sqrt(Dot3(lights_[i].a, lights_[i].a))), double(std::sqrt(Dot3(lights_[i].b, lights_[i].b))));
        }
        LOGI("panels: nb %u of %zu", nb, lights_.size());
    }
    // strengths: the haze in the air (light_shafts) and the pools where it lands (light_beams), muted by default
    // (60 % is a faint haze); PON_BEAM_GAIN scales both for tuning
    static const float gain = [] { const char* v = std::getenv("PON_BEAM_GAIN"); return v ? float(std::atof(v)) : 1.0f; }();
    // LOCAL (PON): square root curve so 25 is still faintly visible (half of 100), not invisible
    const float strength_s = std::sqrt(std::min(fx.shafts, 100u) / 100.0f), strength_b = std::sqrt(std::min(fx.beam_strength, 100u) / 100.0f);
    q[6] = strength_s * 0.55f * gain;  // LOCAL (PON): muted but visible at the default 60 %
    q[40] = strength_b * 0.28f * gain, q[41] = float(w2), q[42] = float(h2);
    q[28] = 0.92f, q[29] = 0.97f, q[30] = 1.0f, q[31] = 0.5f;  // office fluorescent: a cool white; dust
    static const bool debug = std::getenv("PON_SHAFT_DEBUG") != nullptr;
    if (debug) q[43] = -1;
    if (timed && presents_ % 600 == 0)
        LOGI("shafts: target %08X %ux%u (guest %ux%u) fmt %d range %g", t.data, t.w, t.h, t.gw, t.gh, int(t.fmt), double(t.range));
    if (nb) {
        Transition(z.res.Get(), z.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* scene = Feedback(t);
        if (scene) {
            const DXGI_FORMAT fmt[3] = {t.fmt, kVolFmt, kDepthRead};
            // the volumes at half size, the scene as the panels' colour
            Transition(shaft_[0].Get(), shaft_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
            ID3D12Resource* src[3] = {scene, nullptr, z.res.Get()};
            BigPass(kShaftsHlsl, "vol", kVolFmt, Cpu(shaft_heap_.Get(), 0, rtv_inc_), w2, h2, src, fmt, q, (kVB + nb * 4) * 4);
            Transition(shaft_[0].Get(), shaft_state_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            // then up to full size with the depth, over the scene
            Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ID3D12Resource* src2[3] = {scene, shaft_[0].Get(), z.res.Get()};
            BigPass(kShaftsHlsl, "volmix", t.fmt, View(t), t.w, t.h, src2, fmt, q, kVB * 4);
        }
    }
    if (timed && presents_ % 600 == 0) {
        LOGI("shafts: frame %llu, %u volumes from %zu panels, camera %d (%.1f %.1f %.1f)", (unsigned long long)presents_, nb,
             lights_.size(), int(cam), C[0], C[1], C[2]);
        for (size_t i = 0; i < std::min<size_t>(lights_.size(), 4); i++)
            LOGI("shafts: panel %zu centre (%.1f %.1f %.1f) normal (%.2f %.2f %.2f) size %.1f", i, lights_[i].c[0], lights_[i].c[1],
                 lights_[i].c[2], lights_[i].n[0], lights_[i].n[1], lights_[i].n[2], lights_[i].size);
    }
    LOG_FIRST(4, "shafts: running %ux%u, haze %u pools %u, %u volumes from %zu panels, camera %d (%.1f %.1f %.1f) zparams %g %g",
              t.w, t.h, fx.shafts, fx.beam_strength, nb, lights_.size(), int(cam), C[0], C[1], C[2], light_z_[0], light_z_[1]);
    if (timed && shaft_ts_) {
        cl_->EndQuery(shaft_ts_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, ts_slot * 2 + 1);
        cl_->ResolveQueryData(shaft_ts_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, ts_slot * 2, 2, shaft_ts_rb_.Get(), ts_slot * 16);
    }
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

// LOCAL (PON): soft particles (research\fx_change_plan.md M1/M2): quad list, depth test on, no depth write, blended
bool D3D12Backend::SoftCandidate(const State& s, uint32_t prim) const {
    return g_soft_particles && (g_fx_frame.load(std::memory_order_relaxed) & kFxSoft) && prim == 8 && s.rs[kRsZEnable];
}
// the scene phase: counts the frame's depth tested draws; the glow composite (additive, from a smaller target) ends it, what
// follows is the HUD, which must not fade (the prototype leaked into the health bar)
void D3D12Backend::SoftScene(const State& s, const PsoKey& k) {
    if (soft_scene_frame_ != frame_) {
        soft_scene_frame_ = frame_;
        soft_scene_draws_ = 0;
        soft_scene_over_ = false;
    }
    if (k.zen) {
        soft_scene_draws_++;
        return;
    }
}
void D3D12Backend::SoftBind() {
    Target& z = *bound_ds_;
    if (!soft_snap_ || soft_w_ != z.w || soft_h_ != z.h) {
        if (soft_snap_) CurrentFrame().garbage.push_back(soft_snap_);
        soft_snap_.Reset();
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = z.res->GetDesc();
        td.Flags = D3D12_RESOURCE_FLAG_NONE;
        soft_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, soft_state_, nullptr, IID_PPV_ARGS(&soft_snap_)))) return;
        soft_w_ = z.w;
        soft_h_ = z.h;
        soft_at_ = ~0ull;
    }
    if (soft_at_ != depth_writes_ || soft_ds_ != &z || soft_frame_ != frame_) {
        Transition(z.res.Get(), z.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(soft_snap_.Get(), soft_state_, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyResource(soft_snap_.Get(), z.res.Get());
        Transition(soft_snap_.Get(), soft_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(z.res.Get(), z.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        soft_at_ = depth_writes_;
        soft_ds_ = &z;
        soft_frame_ = frame_;
        soft_slot_frame_ = ~0ull;
        soft_copies_++;
        static int n = 0;
        if (n++ < 5) LOGI("soft: depth snapshot %ux%u at frame %llu", z.w, z.h, (unsigned long long)frame_);
    }
    if (soft_slot_frame_ != frame_) {
        soft_slot_ = AllocSrvSlots(1);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = kDepthRead;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(soft_snap_.Get(), &sv, Cpu(srv_heap_.Get(), soft_slot_, srv_inc_));
        soft_slot_frame_ = frame_;
    }
    cl_->SetGraphicsRootDescriptorTable(4, Gpu(srv_heap_.Get(), soft_slot_, srv_inc_));
    objmv_t4_ = Gpu(srv_heap_.Get(), soft_slot_, srv_inc_);  // LOCAL (PON)
    static uint64_t cnt = 0, last = 0;
    cnt++;
    if (frame_ >= last + 120) {
        LOGI("soft: %llu soft draws, %llu depth copies, frame %llu", (unsigned long long)cnt, (unsigned long long)soft_copies_, (unsigned long long)frame_);
        last = frame_;
        cnt = 0;
        soft_copies_ = 0;
    }
}

// LOCAL (PON): the storm (storm_hlsl.h, research\log_rain.md). The final levels (17: street, canyon, sky, crater; not the
// building's inside), and any other level while the game draws its own rain. PON_STORM=0 keeps the old look (tests).
int D3D12Backend::StormWanted() const {
    static const int env = [] { const char* v = std::getenv("PON_STORM"); return v && *v ? std::atoi(v) : 1; }();
    if (!env || !WeatherOn()) return 0;
    const int at = g_pon_level.load(std::memory_order_relaxed);
    if (at >= 0 && at >> 8 == 17) return (at & 255) != 3 ? 1 : 0;
    if (wet_frame_ && presents_ <= wet_frame_ + 90) return 1;
    // snow stays as the game has it: the snow levels are rooms with the snow outside (the Japanese winter's dojo), and flakes
    // and settled snow would come indoors. PON_STORM_SNOW=1 tries it (tests).
    static const bool snow = std::getenv("PON_STORM_SNOW") != nullptr;
    return snow && snow_frame_ && presents_ <= snow_frame_ + 600 ? 2 : 0;
}

bool D3D12Backend::StormPipelines(DXGI_FORMAT fmt) {
    if (!storm_root_) {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 2;
        D3D12_ROOT_PARAMETER p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable = {1, &range};
        D3D12_STATIC_SAMPLER_DESC s{};
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rsd{2, p, 1, &s, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rs, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &err))) return false;
        if (FAILED(dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&storm_root_)))) return false;
    }
    if (storm_fmt_ == fmt) return storm_surface_pso_ && storm_drop_pso_ && storm_splash_pso_;
    storm_fmt_ = fmt;
    auto make = [&](const char* vs_e, const char* ps_e, DXGI_FORMAT rtv, int mode, ComPtr<ID3D12PipelineState>& out) {
        out.Reset();
        uint64_t h;
        ID3DBlob* vs = Compile(kStormHlsl, vs_e, "vs_5_0", h);
        ID3DBlob* ps = Compile(kStormHlsl, ps_e, "ps_5_0", h);
        if (!vs || !ps) return;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
        d.pRootSignature = storm_root_.Get();
        auto& b = d.BlendState.RenderTarget[0];
        if (mode) {
            b.BlendEnable = TRUE;
            b.SrcBlend = D3D12_BLEND_ONE;
            b.DestBlend = mode == 1 ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ONE;
            b.SrcBlendAlpha = D3D12_BLEND_ZERO;
            b.DestBlendAlpha = D3D12_BLEND_ONE;
            b.BlendOp = mode == 1 ? D3D12_BLEND_OP_ADD : D3D12_BLEND_OP_MAX;
            b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
    };
    make("vs", "storm_surface", fmt, 0, storm_surface_pso_);
    make("drop_vs", "drop_ps", fmt, 1, storm_drop_pso_);
    make("splash_vs", "splash_ps", fmt, 1, storm_splash_pso_);
    make("drop_vs", "drop_mask", kObjMvReactiveFormat, 2, storm_drop_mask_);
    make("splash_vs", "splash_mask", kObjMvReactiveFormat, 2, storm_splash_mask_);
    const bool ok = storm_surface_pso_ && storm_drop_pso_ && storm_splash_pso_;
    if (!ok) LOGE("storm: a pipeline failed, the storm stays off");
    return ok;
}

void D3D12Backend::StormDraw(ID3D12PipelineState* pso, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, uint32_t verts,
                             uint32_t instances) {
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    SetFullViewport(w, h);
    cl_->SetGraphicsRootSignature(storm_root_.Get());
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(0, storm_mask_.cb);
    cl_->SetGraphicsRootDescriptorTable(1, Gpu(srv_heap_.Get(), storm_mask_.srv, srv_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(verts, instances, 0, 0);
    cl_->SetGraphicsRootSignature(root_.Get());
    binds_ = {};
    bound_rt_ = bound_ds_ = nullptr;
}

namespace {
constexpr uint32_t kStormDrops = 16000, kStormSplashes = 3200;
constexpr D3D12_RESOURCE_STATES kStormRead =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
float StormEnv(const char* name, float d) {
    const char* v = std::getenv(name);
    return v && *v ? float(std::atof(v)) : d;
}
}  // namespace

void D3D12Backend::StormPass(Target& t, Target& z, const Effects& fx) {
    if (!StormPipelines(t.fmt)) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() + 100.0;
    const float dt = float(std::clamp(now - storm_time_last_, 0.0, 0.1));
    storm_time_last_ = now;
    const auto& m = fx.cam.m;
    const float a[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[3][0], m[3][1], m[3][2]}};
    const float tr[3] = {m[0][3], m[1][3], m[3][3]};
    float inv[3][3];
    inv[0][0] = a[1][1] * a[2][2] - a[1][2] * a[2][1];
    inv[0][1] = a[0][2] * a[2][1] - a[0][1] * a[2][2];
    inv[0][2] = a[0][1] * a[1][2] - a[0][2] * a[1][1];
    inv[1][0] = a[1][2] * a[2][0] - a[1][0] * a[2][2];
    inv[1][1] = a[0][0] * a[2][2] - a[0][2] * a[2][0];
    inv[1][2] = a[0][2] * a[1][0] - a[0][0] * a[1][2];
    inv[2][0] = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    inv[2][1] = a[0][1] * a[2][0] - a[0][0] * a[2][1];
    inv[2][2] = a[0][0] * a[1][1] - a[0][1] * a[1][0];
    const float det = a[0][0] * inv[0][0] + a[0][1] * inv[1][0] + a[0][2] * inv[2][0];
    const float wl = std::sqrt(a[2][0] * a[2][0] + a[2][1] * a[2][1] + a[2][2] * a[2][2]);
    if (!(std::fabs(det) > 1e-20f) || !(wl > 1e-6f)) return;
    for (auto& r : inv)
        for (float& v : r) v /= det;
    float pos[3], look[3], up[3];
    for (int i = 0; i < 3; i++) pos[i] = -(inv[i][0] * tr[0] + inv[i][1] * tr[1] + inv[i][2] * tr[2]);
    for (int i = 0; i < 3; i++) look[i] = a[2][i] / wl;
    // the world's up: the axis the picture's up has mostly pointed along while the camera looked roughly level
    const float ys = fx.cam.vp[0][1] < 0 ? 1.0f : -1.0f;
    const float along = a[1][0] * look[0] + a[1][1] * look[1] + a[1][2] * look[2];
    for (int i = 0; i < 3; i++) up[i] = ys * (a[1][i] - along * look[i]);
    float ul = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(ul > 1e-6f)) return;
    int axis = 0;
    for (int i = 1; i < 3; i++)
        if (std::fabs(storm_up_[i]) > std::fabs(storm_up_[axis])) axis = i;
    const bool have = storm_up_[0] != 0 || storm_up_[1] != 0 || storm_up_[2] != 0;
    if (!have || std::fabs(look[axis]) < 0.5f) {
        for (int i = 0; i < 3; i++) storm_up_[i] = storm_up_[i] * 0.98f + up[i] / ul * 0.02f;
    }
    axis = 0;
    for (int i = 1; i < 3; i++)
        if (std::fabs(storm_up_[i]) > std::fabs(storm_up_[axis])) axis = i;
    float wup[3] = {}, hx[3] = {}, hz[3] = {};
    wup[axis] = storm_up_[axis] < 0 ? -1.0f : 1.0f;
    hx[axis == 0 ? 1 : 0] = 1;
    hz[axis == 2 ? 1 : 2] = 1;
    static const float unit = StormEnv("PON_STORM_UNIT", 100.0f);  // the levels are in centimetres (eye 20 to 260 above the street)
    // the camera's own speed, for the streaks: from one new camera to the next (a 60 Hz present may repeat one)
    const float dx = pos[0] - storm_pos_[0], dy = pos[1] - storm_pos_[1], dz = pos[2] - storm_pos_[2];
    const float step = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (step > 1e-4f * unit || now - storm_pos_time_ > 0.1) {
        const float since = float(std::max(now - storm_pos_time_, 1.0 / 120));
        const bool cut = step / since > 60.0f * unit || since > 0.25f;
        const float v[3] = {cut ? 0 : dx / since, cut ? 0 : dy / since, cut ? 0 : dz / since};
        for (int i = 0; i < 3; i++) storm_vel_[i] = cut ? 0 : storm_vel_[i] * 0.5f + v[i] * 0.5f;
        std::memcpy(storm_pos_, pos, sizeof pos);
        storm_pos_time_ = now;
    }
    storm_ += (1.0f - storm_) * (storm_active_ ? 0.06f : 1.0f);  // on at once when it starts
    storm_active_ = true;
    // lightning: a strike every few seconds, two or three flashes; the game's own lightning cards flash too
    static const float period = StormEnv("PON_STORM_PERIOD", 9.0f);
    const int k = int(now / period);
    auto rnd = [](int n) { uint32_t x = uint32_t(n) * 2654435761u + 77u; x ^= x >> 15; x *= 0x2c1b3c6du; x ^= x >> 12; return float(x >> 8) / float(1u << 24); };
    const float since = float(now - (k * period + 1.0 + rnd(k * 3) * (period - 2.5)));
    float flash = 0, bolt = 0;
    if (since >= 0 && since < 1.2f) {
        auto pulse = [&](float at, float amp, float fall) { return since >= at ? amp * std::exp(-(since - at) * fall) : 0.0f; };
        flash = std::min(1.0f, pulse(0.0f, 0.75f, 14.0f) + pulse(0.13f, 1.0f, 9.0f) + (rnd(k * 3 + 1) > 0.5f ? pulse(0.42f, 0.6f, 8.0f) : 0.0f));
        bolt = std::min(1.0f, pulse(0.0f, 0.5f, 16.0f) + pulse(0.13f, 1.0f, 8.0f));
        if (storm_strike_ != k) {  // the bolt's place: somewhere ahead, then it stays there
            storm_strike_ = k;
            const float h[2] = {look[0] * hx[0] + look[1] * hx[1] + look[2] * hx[2], look[0] * hz[0] + look[1] * hz[1] + look[2] * hz[2]};
            const float ang = std::atan2(h[1], h[0]) + (rnd(k * 3 + 2) - 0.5f) * 1.3f;
            storm_bolt_dir_[0] = std::cos(ang), storm_bolt_dir_[1] = std::sin(ang);
        }
    }
    if (flash_frame_ && presents_ <= flash_frame_ + 6) flash = std::max(flash, 0.7f * (1.0f - float(presents_ - flash_frame_) / 7.0f));
    static const float flash_force = StormEnv("PON_STORM_FLASH", -1.0f);
    if (flash_force >= 0) flash = bolt = flash_force;
    const bool snowing = StormWanted() == 2;
    if (snowing) flash = bolt = 0;

    float zx = depth_wscale_[z.data], zy = depth_wzy_[z.data];
    if (zx <= 0 || zy <= 0) zx = 1.5259e-5f, zy = 1.67772e7f;
    const float c96w = fx.cam.vp[0][3] != 0 ? fx.cam.vp[0][3] : 1.0f;
    static const float dbg = StormEnv("PON_STORM_DEBUG", 0.0f);
    static const float wet = StormEnv("PON_STORM_WET", 1.0f), mist = StormEnv("PON_STORM_MIST", 1.0f), rain = StormEnv("PON_STORM_RAIN", 1.0f);
    const float gw = float(std::max(t.gw, 1u)), gh = float(std::max(t.gh, 1u));
    const float yl = std::sqrt(a[1][0] * a[1][0] + a[1][1] * a[1][1] + a[1][2] * a[1][2]);
    const float focal = std::fabs(fx.cam.vp[0][1]) * yl / wl * float(t.h) / gh;
    const float cb[17][4] = {
        {m[0][0], m[0][1], m[0][2], m[0][3]}, {m[1][0], m[1][1], m[1][2], m[1][3]}, {m[3][0], m[3][1], m[3][2], m[3][3]},
        {inv[0][0], inv[0][1], inv[0][2], 0}, {inv[1][0], inv[1][1], inv[1][2], 0}, {inv[2][0], inv[2][1], inv[2][2], 0},
        {fx.cam.vp[0][0], fx.cam.vp[0][1], fx.cam.vp[1][0], fx.cam.vp[1][1]},
        {zx, zy, c96w, dbg}, {gw, gh, float(t.w), float(t.h)},
        {pos[0], pos[1], pos[2], float(std::fmod(now, 3600.0))},
        {wup[0], wup[1], wup[2], unit}, {hx[0], hx[1], hx[2], focal}, {hz[0], hz[1], hz[2], 0},
        {storm_vel_[0], storm_vel_[1], storm_vel_[2], 1.0f / 42.0f},
        {rain * storm_, wet * storm_, mist * storm_, flash * 0.65f},  // a flash, not a white-out
        {storm_bolt_dir_[0], storm_bolt_dir_[1], float(k % 97) * 7.13f, bolt},
        {snowing ? 1.0f : 0.0f, g_pon_level.load(std::memory_order_relaxed) == 17 * 256 ? 1.0f : 0.0f, 0, 0}};
    static_assert(sizeof cb == 17 * 16);

    ID3D12Resource* scene = Feedback(t);
    if (!scene) return;
    Transition(scene, t.fb_state, kStormRead);
    Transition(z.res.Get(), z.state, kStormRead);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Alloc c = Upload(512, 256);
    std::memcpy(c.cpu, cb, sizeof cb);
    const uint32_t slot = AllocSrvSlots(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    sv.Format = t.fmt;
    dev_->CreateShaderResourceView(scene, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    sv.Format = kDepthRead;
    dev_->CreateShaderResourceView(z.res.Get(), &sv, Cpu(srv_heap_.Get(), slot + 1, srv_inc_));
    storm_mask_ = {true, presents_, c.gpu, slot, &t, &z};
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = View(t);
    StormDraw(storm_surface_pso_.Get(), rtv, t.w, t.h, 3, 1);
    if (!snowing) StormDraw(storm_splash_pso_.Get(), rtv, t.w, t.h, 6, kStormSplashes);
    StormDraw(storm_drop_pso_.Get(), rtv, t.w, t.h, 6, kStormDrops);
    LOG_FIRST(4, "storm: running %ux%u level %d eye %.1f %.1f %.1f up %.0f %.0f %.0f focal %.0f vp %.1f %.1f zp %g %g %g", t.w, t.h,
              g_pon_level.load(), pos[0], pos[1], pos[2], wup[0], wup[1], wup[2], focal, fx.cam.vp[0][0], fx.cam.vp[0][1], zx, zy, c96w);
}

// the streaks and splashes into the upscaler's reactive mask (objmv), so DLSS / FSR do not smear them with the scene's motion
void D3D12Backend::StormReactive() {
    if (!storm_mask_.valid || storm_mask_.present != presents_ || !storm_drop_mask_ || !storm_splash_mask_) return;
    Target &t = *storm_mask_.t, &z = *storm_mask_.z;
    if (t.w != objmv_w_ || t.h != objmv_h_ || !t.fb) return;
    Transition(t.fb.Get(), t.fb_state, kStormRead);
    Transition(z.res.Get(), z.state, kStormRead);
    Transition(objmv_react_.res.Get(), objmv_react_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = Cpu(rtv_heap_.Get(), objmv_react_.rtv, rtv_inc_);
    StormDraw(storm_splash_mask_.Get(), rtv, t.w, t.h, 6, kStormSplashes);
    StormDraw(storm_drop_mask_.Get(), rtv, t.w, t.h, 6, kStormDrops);
}

// LOCAL (PON): depth haze: a 2x1 pass for the scene's own far colour and backdrop distance, then one full size pass
// over the scene reading the w buffer (research\fx_audit.md; retuned on agent/tune, see kHazeHlsl). Env for tuning: PON_HAZE_START (units, 40),
// PON_HAZE_DENSITY (per unit past the start, 0.025), PON_HAZE_MAX (amount at strength 100, 0.40), PON_HAZE_SKY (units
// past which a drawn pixel counts as sky, 3000), PON_HAZE_DEBUG.

void D3D12Backend::WeatherLayers(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                                 bool rain_lines) {
    if (rain_lines) {  // the game's rain in the street levels: thousands of thin additive lines
        if (storm_active_ || !WeatherOn() || !wet_frame_ || presents_ > wet_frame_ + 90) return;
        for (uint32_t layer : {4u, 5u}) {
            weather_pass_ = layer;
            Draw(s, prim, start, count, indices);
        }
        weather_pass_ = 0;
        binds_.rasterizer = false;  // the next draw sets the viewport again
        return;
    }
    const WeatherKind kind = WeatherKindOf(stage0_name_);
    if (kind == WeatherKind::None) return;
    static const bool log = std::getenv("PON_WEATHER_LOG") != nullptr;
    if (log) LOGI("weather: frame %llu kind %d prim %u count %u on %d", (unsigned long long)presents_, int(kind), prim, count, int(WeatherOn()));
    if (!WeatherOn()) return;
    if (kind == WeatherKind::Lightning) { flash_frame_ = presents_; return; }
    (kind == WeatherKind::Snow ? snow_frame_ : wet_frame_) = presents_;
    if (kind == WeatherKind::RainOther || (kind == WeatherKind::RainStreak && storm_active_)) return;
    const uint32_t layers[2] = {kind == WeatherKind::Snow ? 2u : 1u, kind == WeatherKind::Snow ? 0u : 3u};
    for (uint32_t layer : layers) {
        if (!layer) continue;
        weather_pass_ = layer;
        Draw(s, prim, start, count, indices);
    }
    weather_pass_ = 0;
}

// a rain line layer: the same lines, the picture shifted a few pixels (longer streaks, more of them)
void D3D12Backend::WeatherShiftViewport() {
    float dx, dy, a;
    WeatherLineLayer(weather_pass_, dx, dy, a);
    const float W = float(bound_rt_ ? bound_rt_->w : bound_ds_->w), H = float(bound_rt_ ? bound_rt_->h : bound_ds_->h);
    D3D12_VIEWPORT vp{dx * H / 1000.0f, dy * H / 1000.0f, W, H, 0, 1};
    cl_->RSSetViewports(1, &vp);
    binds_.rasterizer = false;
}

// the wet look and the lightning kick, one pass over the finished scene (before the HUD); depth tells the ground
void D3D12Backend::WeatherPost(Target& t, Target& z) {
    static const float wet_max = [] { const char* v = std::getenv("PON_WET"); return v && *v ? float(std::atof(v)) : 1.0f; }();
    static const float kick_max = [] { const char* v = std::getenv("PON_FLASH"); return v && *v ? float(std::atof(v)) : 1.0f; }();
    // a rain level: a rain card within the last second; smoothed so it never pops. The flash: up at once, away in a few frames
    const bool raining = wet_frame_ && presents_ <= wet_frame_ + 30, flashing = flash_frame_ == presents_;
    if (weather_post_frame_ != presents_) {
        weather_post_frame_ = presents_;
        wet_ += ((raining ? 1.0f : 0.0f) - wet_) * (raining ? 0.08f : 0.05f);
        flash_ = flashing ? 1.0f : flash_ * 0.55f;
        static const bool force = std::getenv("PON_FLASH_FORCE") != nullptr;  // tests: the kick's look at its peak
        if (force) flash_ = 1.0f;
        if (flashing) LOG_FIRST(30, "weather: lightning card drawn, bloom kick at present %llu", (unsigned long long)presents_);
    }
    if (wet_ < 0.01f && flash_ < 0.01f) return;
    float zx = depth_wscale_[z.data], zy = depth_wzy_[z.data];
    if (zx <= 0 || zy <= 0) zx = 1.5259e-5f, zy = 1.67772e7f;
    Transition(z.res.Get(), z.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* scene = Feedback(t);
    if (!scene) return;
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {scene, nullptr, z.res.Get()};
    const DXGI_FORMAT fmt[3] = {t.fmt, kBgra, kDepthRead};
    const float p[8] = {wet_ * wet_max, flash_ * kick_max, zx, zy, float(t.w) / float(t.h), 1.0f / t.w, 1.0f / t.h, 0};
    Pass(kWeatherHlsl, "weather", t.fmt, View(t), t.w, t.h, src, fmt, p, -1);
}

void D3D12Backend::DepthHaze(Target& t, Target& z, uint32_t strength) {
    auto envf = [](const char* n, float d) { const char* v = std::getenv(n); return v && *v ? float(std::atof(v)) : d; };
    static const float start = envf("PON_HAZE_START", 40.0f), dens = envf("PON_HAZE_DENSITY", 0.025f);
    static const float ceiling = envf("PON_HAZE_MAX", 0.40f), sky = envf("PON_HAZE_SKY", 3000.0f);
    static const float dbg = envf("PON_HAZE_DEBUG", 0.0f);
    float zx = depth_wscale_[z.data], zy = depth_wzy_[z.data];
    if (zx <= 0 || zy <= 0) zx = 1.5259e-5f, zy = 1.67772e7f;  // the value every level logged (fxlog: zparams)
    const float unit = 0.12f / 256.0f;                         // guest w -> the office calibration's units
    LOG_FIRST(4, "haze: running %ux%u strength %u zparams %g %g start %g density %g max %g", t.w, t.h, strength, zx, zy,
              start, dens, ceiling);
    // the 2x1 statistics (half floats so the smoothing over frames does not stick on 8 bit steps)
    if (!haze_heap_) CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false, haze_heap_);
    if (!haze_heap_) return;
    if (!haze_avg_) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R16G16B16A16_FLOAT, 2, 1);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        haze_avg_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, haze_avg_state_, nullptr, IID_PPV_ARGS(&haze_avg_))))
            return;
        dev_->CreateRenderTargetView(haze_avg_.Get(), nullptr, Cpu(haze_heap_.Get(), 0, rtv_inc_));
        haze_avg_fresh_ = true;
    }
    Transition(z.res.Get(), z.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* scene = Feedback(t);
    if (!scene) return;
    const float p[8] = {std::min(strength, 100u) / 100.0f * ceiling, unit, zx, zy, start, dens, sky, dbg};
    {
        Transition(haze_avg_.Get(), haze_avg_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[3] = {scene, nullptr, z.res.Get()};
        const DXGI_FORMAT fmt[3] = {t.fmt, kBgra, kDepthRead};
        // smoothed over about a third of a second at 30 fps; the first frame (and after a long gap) is taken as it is
        const bool fresh = haze_avg_fresh_ || frame_ > haze_avg_frame_ + 30;
        Pass(kHazeHlsl, "hazeavg", DXGI_FORMAT_R16G16B16A16_FLOAT, Cpu(haze_heap_.Get(), 0, rtv_inc_), 2, 1, src, fmt, p,
             fresh ? -1.0f : 0.12f);
        haze_avg_fresh_ = false;
        haze_avg_frame_ = frame_;
        Transition(haze_avg_.Get(), haze_avg_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {scene, haze_avg_.Get(), z.res.Get()};
    const DXGI_FORMAT fmt[3] = {t.fmt, DXGI_FORMAT_R16G16B16A16_FLOAT, kDepthRead};
    Pass(kHazeHlsl, "haze", t.fmt, View(t), t.w, t.h, src, fmt, p, -1);
}

// LOCAL (ETM): over the target in place, each pass from a copy of it: anti-aliasing, then sharpen, bloom and grade
void D3D12Backend::PostEffects(const Surface& rt, const Effects& fx) {
    Target* t = FindTarget(rt, false);
    if (!t || !t->drawn) return;
    ObjMvSceneEnd(*t);  // LOCAL (PON): motion debug view and proof dumps, the scene before its effects
    Resolve(*t);
    auto pass = [&](const char* entry, ID3D12Resource* bloom, const float (&p)[8]) {
        ID3D12Resource* src[3] = {Feedback(*t), bloom, nullptr};
        if (!src[0]) return;
        Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const DXGI_FORMAT fmt[3] = {t->fmt, kBgra, kBgra};
        Pass(kPostHlsl, entry, t->fmt, View(*t), t->w, t->h, src, fmt, p, -1);
    };
    const float px = 1.0f / t->w, py = 1.0f / t->h;
    if (fx.ao) {
        Target* z = FindTarget(fx.zs, true);
        if (z && z->depth && z->w == t->w && z->h == t->h) {
            AmbientOcclusion(*t, *z, std::min(fx.ao, 100u) / 100.0f);
        } else {
            LOG_FIRST(4, "ao: no usable depth buffer (%s)", z ? "size differs" : "not found");
        }
    }
    if (fx.haze) {  // LOCAL (PON)
        Target* z = FindTarget(fx.zs, true);
        if (z && z->depth && z->w == t->w && z->h == t->h) DepthHaze(*t, *z, fx.haze);
        else LOG_FIRST(4, "haze: no usable depth buffer");
    }
    storm_mask_.valid = false;
    if (!fx.weather) storm_active_ = false;
    if (fx.weather) {  // LOCAL (PON)
        Target* z = FindTarget(fx.zs, true);
        if (z && z->depth && z->w == t->w && z->h == t->h && fx.storm && StormWanted()) StormPass(*t, *z, fx);
        else if (storm_active_ = false, z && z->depth && z->w == t->w && z->h == t->h) WeatherPost(*t, *z);
        else LOG_FIRST(4, "weather: no usable depth buffer");
    }
    if (fx.shafts || fx.beams) {  // LOCAL (PON)
        Target* z = FindTarget(fx.zs, true);
        if (z && z->depth && z->w == t->w && z->h == t->h) {
            LightShafts(*t, *z, fx);
        } else {
            LOG_FIRST(4, "shafts: no usable depth buffer (%s)", z ? "size differs" : "not found");
        }
    }
    // LOCAL (PON): FSR does the anti-aliasing and sharpening (RCAS) itself; agent/int: DLSS / DLAA too (no double AA)
    const bool fsr_up = (fsr_ && fsr_->Upscaling()) || (hook_set_ && app::DlssMode());
    if (fx.fxaa && !fsr_up) {
        const float p[8] = {px, py};
        pass("fxaa", nullptr, p);
    }
    const uint32_t sharpen = fsr_up ? 0u : fx.sharpen;  // LOCAL (PON)
    if (!fx.grade && !sharpen && !fx.bloom) {
        FrameGenScene(*t);
        if (!UpscaleInputsWanted()) DlssScene(*t, fx.zs);  // LOCAL (PON): else at the end of SceneMotion, with the vectors
        FsrScene(*t, fx);  // LOCAL (PON)
        Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);  // after ao alone
        return;
    }
    ID3D12Resource* bloom = fx.bloom ? Bloom(*t) : nullptr;
    const float p[8] = {px, py, sharpen / 100.0f, bloom ? fx.bloom / 100.0f : 0.0f, float(fx.grade)};
    pass("finish", bloom, p);
    FrameGenScene(*t);
    if (!UpscaleInputsWanted()) DlssScene(*t, fx.zs);  // LOCAL (PON): else at the end of SceneMotion, with the vectors
    FsrScene(*t, fx);  // LOCAL (PON)
    // Feedback and the passes leave the target ready to draw on
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

// LOCAL (PON) cutscene: film pacing. A film (CRI Sofdec, 24 fps) reaches the host through the game's 60 Hz blanks: its
// pictures arrive 3:2 (held 50 ms, 33 ms, 50 ms ...), which is judder. While a film plays, a present with a new picture is
// held to an even schedule (period = the film's own mean picture interval, measured from its first picture, so it locks to
// the real rate with no drift), kept between the picture's arrival and 33 ms after it (starting 16 ms after); a present without a new picture is
// not made (the screen keeps the last one). On a 120/240/360 Hz or VRR display each picture is then shown for the same time
// (360 Hz: 15 refreshes); on a fixed 60 Hz display vsync still makes it 3:2. Video is late by at most 33 ms, about 16: no
// audio drift. PON_FILM_PACE=0: off. PON_FILMLOG=1: "film pace:" per picture (hold, wait) and a hold histogram per film.
bool D3D12Backend::FilmPace() {
    using clk = std::chrono::steady_clock;
    static const bool on = [] { const char* v = std::getenv("PON_FILM_PACE"); return !v || *v != '0'; }();
    static const bool log = std::getenv("PON_FILMLOG") != nullptr;
    struct State {
        bool active = false;
        uint64_t n = 0, skipped = 0, late = 0;
        clk::time_point first{}, sched{}, last_shown{};
        std::map<int, uint32_t> holds;  // hold time to the nearest ms: count
    };
    static State st;
    const bool fresh = film_new_;
    film_new_ = false;
    const bool film = app::FilmFreshMs() < 250;
    auto finish = [&] {
        if (st.active && log && st.n > 1) {
            std::string h;
            for (auto& [ms, c] : st.holds) h += " " + std::to_string(ms) + "ms:" + std::to_string(c);
            LOGR("film pace: film ended, %llu pictures, %llu repeat presents left out, %llu late, holds%s", (unsigned long long)st.n,
                 (unsigned long long)st.skipped, (unsigned long long)st.late, h.c_str());
        }
        st = State{};
    };
    if (!film) {
        finish();
        return true;
    }
    if (!fresh) {
        if (!st.active || !on) return true;  // no picture of the film shown yet: as before (off: every present, holds still logged)
        st.skipped++;
        return false;
    }
    const auto a = clk::now();
    if (!st.active) {
        st.active = true;
        st.first = a;
        st.sched = on ? a + std::chrono::milliseconds(11) : a;  // the middle of the window: room for arrivals early and late
        st.n = 1;
    } else if (!on) {
        st.n++;
        st.sched = a;
    } else {
        st.n++;
        // LOCAL (PON) agent/cutcomposite: the film's own rate, and as many steps as passed since the last picture (a lost one counts),
        // the phase led slowly to the middle of the arrivals. The period was (time so far) / (pictures seen): too long after every
        // hitch and every lost picture, so the plan ran later and later against its 33 ms limit (mv5: 24 to 59 % of the pictures of
        // some films), and that long a wait held the game's own thread to one step per picture: more pictures lost.
        // PON_FILM_PLAN=0: the old plan
        static const bool plan = [] { const char* v = std::getenv("PON_FILM_PLAN"); return !v || *v != '0'; }();
        if (plan) {
            const auto period = std::chrono::nanoseconds(app::g_film_period_ns.load(std::memory_order_relaxed));
            // the middle of the window arrivals fall in: half a step of the game's thread (60 or 30 a second) and some room
            // PON_FILM_LEAD=ms: another room than 3 (tests)
            static const int64_t room = [] { const char* v = std::getenv("PON_FILM_LEAD"); return int64_t((v && *v ? std::atof(v) : 3.0) * 1000.0); }();
            const auto lead = std::chrono::microseconds(int64_t(500000.0 / std::clamp(app::GameFps(), 24.0, 240.0)) + room);
            const double t = double(clk::duration(period).count());
            st.sched += std::max<int64_t>(1, std::llround(double((a + lead - st.sched).count()) / t)) * period;
            st.sched -= (st.sched - a - lead) / 32;
            const auto most = a + lead * 2 + std::chrono::milliseconds(6);
            if (st.sched > most) st.sched = most;
        } else {
            const auto nominal = std::chrono::microseconds(41667);
            const auto period = st.n >= 8 ? (a - st.first) / int64_t(st.n - 1) : clk::duration(nominal);
            st.sched += std::chrono::duration_cast<clk::duration>(period);
            if (st.sched > a + std::chrono::milliseconds(33)) st.sched = a + std::chrono::milliseconds(33);
        }
        if (st.sched < a) st.sched = a, st.late++;
    }
    // test: PON_FILM_HITCH=n: every n pictures one is 70 ms late, to see that film and game loop come back
    static const uint64_t hitch = [] { const char* v = std::getenv("PON_FILM_HITCH"); return v ? uint64_t(std::max(0, std::atoi(v))) : 0; }();
    if (hitch && st.n % hitch == 0) Sleep(70);
    while (clk::now() + std::chrono::milliseconds(2) < st.sched) Sleep(1);
    while (clk::now() < st.sched) std::this_thread::yield();
    const auto shown = clk::now();
    if (st.last_shown != clk::time_point{}) {
        const double hold = std::chrono::duration<double, std::milli>(shown - st.last_shown).count();
        st.holds[int(std::lround(hold))]++;
        if (log) LOGI("film pace: picture %llu hold %.2f ms wait %.2f ms", (unsigned long long)st.n, hold,
                      std::chrono::duration<double, std::milli>(shown - a).count());
    }
    st.last_shown = shown;
    return true;
}

// LOCAL (ETM): frame generation (framegen.h) owns the swap chain from its first picture until StopFrameGen
bool D3D12Backend::FrameGenFrame(Target* t) {
    if (fsr_ && fsr_->FrameGenSwapChain()) {  // LOCAL (PON): FSR's frame generation has the swap chain: ours steps aside
        StopFrameGen();
        return false;
    }
    // LOCAL (PON): films and in-engine cutscenes: frame generation fully off (the normal present path, 60 fps, GameFps),
    // back on by itself when the cutscene ends (CutsceneActive has 1.5 s hysteresis: one switch each way)
    if (!app::Get().frame_generation || app::CutsceneActive() || DlssFgWanted() || g_split_view.load(std::memory_order_relaxed) >= 0 || app::SplitSession()) {  // LOCAL (PON): DLSS-G instead of ours
        StopFrameGen();
        return false;
    }
    // LOCAL (PON): a present without a picture of its own (no target for the front buffer) used to turn frame generation
    // off and the next one on again: a Drain (GPU idle, pairs dropped) and a Flush every game frame, the render thread and
    // the frame generation thread presenting to the same swap chain by turns, a black picture between the real ones
    // (playtest 20261222_151507: 340 switches, every 33 ms in a cutscene, then "lost the GPU"). Frame generation keeps the
    // swap chain and goes on showing its last picture instead; nothing is torn down.
    if (!t) {
        if (framegen_on_) {
            static uint64_t n = 0;
            if (n++ % 300 == 0) LOGR("framegen: present without a picture kept out (%llu so far)", (unsigned long long)n);
            return true;
        }
        return false;
    }
    if (!framegen_) {
        framegen_ = FrameGen::Create({dev_.Get(), queue_.Get(), swap_.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, tearing_,
                                      [this](ID3D12GraphicsCommandList* cl) { RenderUi(cl); }});
    }
    if (!framegen_->Ready()) return false;  // still making its shaders, or not possible here
    if (!framegen_on_) {
        Flush();  // the overlay's buffers of the frames before are free again
        framegen_on_ = true;
        LOGR("Frame generation on");
        if (!fg_fallback_logged_) {  // LOCAL (PON) agent/int: our optical-flow frame generation is only the fallback now
            fg_fallback_logged_ = true;
            LOGR("frame generation: neither DLSS-G nor FSR frame generation could start (DLSS-G %s, FSR %s): our own frame generation as a fallback",
                 sl_on_ && gpu::nvsl::Supported().dlssg ? "available" : "not on this card", fsr_ ? "loaded" : fsr_failed_ ? "failed to load" : "not loaded");
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    if (!framegen_->Begin(cl_.Get(), bb_w_, bb_h_, rh)) {
        // LOCAL (PON): out of memory for the pictures is the only reason to give up. A minimised window (back buffer under
        // 64 pixels: this switched off and on every frame, playtest 20261222_151507 at 685-690 s) or a busy moment (no free
        // picture in 250 ms) skips this one picture and keeps frame generation, without the Drain / Flush of a switch
        if (!framegen_->Ready()) {
            StopFrameGen();
            return false;
        }
        static uint64_t n = 0;
        if (n++ % 300 == 0) LOGR("framegen: no picture this frame (window minimised, or no free picture in 250 ms): skipped, %llu so far", (unsigned long long)n);
        return true;
    }
    float black[4] = {0, 0, 0, 1};
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    BlitFrame(*t);
    framegen_->End(cl_.Get());
    Submit(false);
    framegen_->Push();
    return true;
}

// the scene, the HUD not yet on it, for frame generation
void D3D12Backend::FrameGenScene(Target& t) {
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    if (!framegen_on_ || !framegen_->BeginScene(cl_.Get(), bb_w_, bb_h_, rh)) return;
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    float black[4] = {0, 0, 0, 1};
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    BlitFrame(t);
    framegen_->EndScene(cl_.Get());
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
}

// LOCAL (PON): AMD FSR (gpu/fsr_backend.cpp). The HUD is drawn into the scene's own target, so FSR gets a copy of the
// scene taken here (glow composite done, HUD not yet) with its depth; at the present FSR upscales that copy and the HUD
// is put back from the finished target where it differs from the copy (fsr::kHudHlsl). research/fsr_status.md.
void D3D12Backend::FsrScene(Target& t, const Effects& fx) {
    if (!fsr_ || !fsr::Wanted()) return;  // LOCAL (PON) agent/int: chosen live
    Target* z = FindTarget(fx.zs, true);
    if (z && !(z->depth && z->w == t.w && z->h == t.h)) z = nullptr;
    const D3D12_RESOURCE_STATES zs = z ? z->state : D3D12_RESOURCE_STATE_COMMON;
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (z) Transition(z->res.Get(), z->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    fsr_->SceneDone(cl_.Get(), t.res.Get(), z ? z->res.Get() : nullptr, t.w, t.h, guest_h_);
    if (z) Transition(z->res.Get(), z->state, zs);
    fsr_scene_ = true;
    LOG_FIRST(3, "fsr: scene kept %ux%u (format %d), depth %s", t.w, t.h, int(t.fmt), z ? "kept" : "none of that size");
}

// the picture BlitFrame puts on the screen: FSR's upscale of the scene with the HUD back on it
void D3D12Backend::FsrBeforeDraw(Target* t) {
    fsr_blit_src_ = nullptr;
    fsr_presents_++;
    const uint64_t tick = app::g_visual_ticks.load(std::memory_order_relaxed);  // LOCAL (PON) agent/pace60
    if (tick == fsr_last_tick_) fsr_untagged_++;  // a redraw of the same game frame (no logic tick since the last present)
    fsr_last_tick_ = tick;
    if (fsr_presents_ % 1800 == 0)
        LOGR("fsr: %llu presents, %llu upscaled, %llu without a new game tick, scene %s", (unsigned long long)fsr_presents_,
             (unsigned long long)fsr_upscaled_, (unsigned long long)fsr_untagged_, fsr_scene_ ? "kept" : "none");
    if (!fsr_ || !t || !fsr_scene_ || !fsr_->Upscaling()) return;
    if (HaveSceneUpscaler()) return;  // LOCAL (PON) agent/int: FSR upscaling runs in agent/hud's hook (RunUpscaler): exact HUD, no diff restore
    fsr::Backend::Image scene;
    if (!fsr_->Scene(scene)) return;
    uint32_t sw = 0, sh = 0;
    fsr_->SceneSize(sw, sh);
    if (sw != t->w || sh != t->h) {
        LOG_FIRST(4, "fsr: the shown target %ux%u is not the scene %ux%u: not upscaled", t->w, t->h, sw, sh);
        return;
    }
    // the size the target is shown at (BlitFrame's rectangle, its film crop undone)
    const bool wide = app::Widescreen();
    float aspect = wide ? ::etm_present_aspect() : 4.0f / 3.0f;
    float uv[4] = {0, 0, 1, 1};
    if (wide) ::etm_present_film(uv, aspect);
    const float vw = std::min(float(bb_w_), float(bb_h_) * aspect), vh = vw / aspect;
    const uint32_t ow = std::min<uint32_t>(uint32_t(std::lround(vw / std::max(uv[2], 0.05f))), 8192);
    const uint32_t oh = std::min<uint32_t>(uint32_t(std::lround(vh / std::max(uv[3], 0.05f))), 8192);
    fsr::Backend::Image up, comp;
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    const bool upscaled = fsr_->Upscale(cl_.Get(), ow, oh, up);
    Begin();  // FidelityFX binds its own descriptor heaps and pipeline on the list: ours again (crashed in the driver without)
    if (!upscaled || !fsr_->Composite(ow, oh, comp, rh)) return;
    Transition(comp.res, *comp.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(scene.res, *scene.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(up.res, *up.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* const src[3] = {up.res, t->res.Get(), scene.res};
    const DXGI_FORMAT fmt[3] = {up.fmt, t->fmt, scene.fmt};
    static const bool show_mask = std::getenv("PON_FSR_HUDMASK") != nullptr;
    const float p[8] = {2.0f / 255.0f, 64.0f, show_mask ? 1.0f : 0.0f};
    Pass(fsr::kHudHlsl, "psmain", comp.fmt, rh, ow, oh, src, fmt, p, -1);
    binds_ = {};
    Transition(comp.res, *comp.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    fsr_blit_src_ = comp.res;
    fsr_blit_fmt_ = comp.fmt;
    fsr_blit_state_ = comp.state;
    fsr_hudless_src_ = up;
    fsr_upscaled_++;
}

// FSR frame generation: configured every present, on only in level play with a new 3D scene (off in cutscenes, films,
// menus, loading and pause); prepared with the scene's depth and motion on this present's list
void D3D12Backend::FsrFrameGen(Target* t, uint32_t bi) {
    (void)bi;
    if (!fsr_ || !fsr_->FrameGenSwapChain()) return;
    const bool wide = app::Widescreen();
    const float aspect = wide ? ::etm_present_aspect() : 4.0f / 3.0f;
    const float vw = std::min(float(bb_w_), float(bb_h_) * aspect), vh = vw / aspect;
    const fsr::Backend::Rect rect{int32_t(std::lround((bb_w_ - vw) / 2)), int32_t(std::lround((bb_h_ - vh) / 2)), int32_t(std::lround(vw)),
                                  int32_t(std::lround(vh))};
    // level play: real game frames are coming (agent/mv publishes inputs only for those; menus, pause and loading have none)
    // or the HUD is up. Some levels have no HUD at all, so the HUD alone is not enough
    if (CurrentUpscaleInputs()) fsr_inputs_present_ = fsr_presents_;
    const bool live = fsr_presents_ - fsr_inputs_present_ <= 4 || app::HudFreshMs() < 500;
    bool on = app::Get().frame_generation && t && fsr_scene_ && !app::CutsceneActive() && live && !app::LauncherOverGame() && !app::SplitSession();  // LOCAL (PON) agent/split60: off under split  // LOCAL (PON) agent/int: F1
    {  // why it is off, counted (log every 600 presents)
        static uint64_t n = 0, no_fg = 0, no_scene = 0, cut = 0, no_hud = 0, yes = 0;
        n++;
        if (!app::Get().frame_generation) no_fg++;
        else if (!t || !fsr_scene_) no_scene++;
        else if (app::CutsceneActive()) cut++;
        else if (!live) no_hud++;
        else yes++;
        if (n % 600 == 0)
            LOGR("fsr: frame generation wanted on %llu of %llu presents; off: switched off %llu, no 3D scene %llu, cutscene/film %llu, no game frames or HUD (menu, pause, load) %llu",
                 (unsigned long long)yes, (unsigned long long)n, (unsigned long long)no_fg, (unsigned long long)no_scene, (unsigned long long)cut,
                 (unsigned long long)no_hud);
    }
    ID3D12Resource* hudless = nullptr;
    if (on) {  // the picture as shown without the HUD: FSR's upscale, else the scene copy, through BlitFrame
        fsr::Backend::Image hl, src = fsr_hudless_src_;
        // LOCAL (PON) agent/int: another upscaler (DLSS) ran: agent/hud's hudless picture (its output, output size)
        if (!src.res && HaveSceneUpscaler() && hud_less_ && mv_real_ && (mv_in_.valid & UpscaleInputs::kHudless))
            src = {hud_less_.Get(), hud_less_fmt_, &hud_less_state_};
        D3D12_CPU_DESCRIPTOR_HANDLE rh;
        if ((src.res || fsr_->Scene(src)) && fsr_->Hudless(bb_w_, bb_h_, hl, rh)) {
            Begin();  // after DrawFrame the overlay (ImGui) has its own heap and root signature bound: ours again
            Transition(hl.res, *hl.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            float black[4] = {0, 0, 0, 1};
            cl_->ClearRenderTargetView(rh, black, 0, nullptr);
            cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
            bound_rt_ = bound_ds_ = nullptr;
            ID3D12Resource* keep = fsr_blit_src_;
            const DXGI_FORMAT keep_fmt = fsr_blit_fmt_;
            D3D12_RESOURCE_STATES* keep_state = fsr_blit_state_;
            fsr_blit_src_ = src.res, fsr_blit_fmt_ = src.fmt, fsr_blit_state_ = src.state;
            BlitFrame(*t);
            fsr_blit_src_ = keep, fsr_blit_fmt_ = keep_fmt, fsr_blit_state_ = keep_state;
            binds_ = {};
            hudless = hl.res;
        } else {
            on = false;
        }
    }
    fsr_->FrameGen(cl_.Get(), swap_.Get(), on, hudless, bb_w_, bb_h_, rect);
    Begin();  // as after the upscale: FidelityFX's heaps are bound now
    fsr_hudless_src_ = {};
}

// LOCAL (PON): the motion target (RG16F), the depth copy (R32F) and the colour copy, at the scene's render size
bool D3D12Backend::MvEnsure(Target& t) {
    const D3D12_RESOURCE_DESC sd = t.res->GetDesc();
    if (sd.SampleDesc.Count != 1) {
        LOG_FIRST(2, "mv: scene target is multisampled, no upscale inputs");
        return false;
    }
    if (mv_ && mv_w_ == t.w && mv_h_ == t.h && mv_color_fmt_ == sd.Format) return true;
    if (!mv_heap_) CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false, mv_heap_);
    if (!mv_heap_) return false;
    for (ComPtr<ID3D12Resource>* r : {std::addressof(mv_), std::addressof(mv_depth_), std::addressof(mv_color_)})
        if (*r) Release(*r), r->Reset();
    mv_ready_ = false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R16G16_FLOAT, t.w, t.h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    mv_state_ = mv_depth_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, mv_state_, nullptr, IID_PPV_ARGS(&mv_)))) return false;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, mv_depth_state_, nullptr, IID_PPV_ARGS(&mv_depth_)))) return false;
    D3D12_RESOURCE_DESC cd = sd;
    cd.Flags = D3D12_RESOURCE_FLAG_NONE;
    mv_color_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, mv_color_state_, nullptr, IID_PPV_ARGS(&mv_color_)))) return false;
    dev_->CreateRenderTargetView(mv_.Get(), nullptr, Cpu(mv_heap_.Get(), 0, rtv_inc_));
    dev_->CreateRenderTargetView(mv_depth_.Get(), nullptr, Cpu(mv_heap_.Get(), 1, rtv_inc_));
    mv_w_ = t.w;
    mv_h_ = t.h;
    mv_color_fmt_ = sd.Format;
    LOGI("mv: inputs at %ux%u (guest %ux%u), colour format %d", t.w, t.h, t.gw, t.gh, int(sd.Format));
    return true;
}

// LOCAL (PON): render_thread.cpp MvDecide's frame: on a real frame the motion vectors, the depth and colour copies and the
// published UpscaleInputs; on a redraw only the debug view (from the last real frame's motion)
void D3D12Backend::SceneMotion(const Surface& rt, const Surface& zs, const SceneMotionArgs& a) {
    Target* t = FindTarget(rt, false);
    if (!t || !t->drawn || t->depth) return;
    if (hud_dirty_) HudMerge("a second scene end");  // LOCAL (PON) agent/hud
    mv_scene_done_ = true;
    mv_scene_rt_ = t->data;
    if (!objmv_sm_rt_) objmv_sm_rt_ = t->data;  // LOCAL (PON) agent/objmvpick: the first scene end of the present
    // LOCAL (PON) agent/hud, PON_HUDPROOF=1: the reference copy starts as the finished scene; every draw onto the scene from
    // here on is also drawn onto it as before the split, so Present can compare it with the split picture
    hud_ref_on_ = false;
    if (hud_proof_ && hud_on_ && !hud_ref_bad_) {
        uint32_t lw, lh;
        HudSize(*t, lw, lh);
        const float zero[4] = {};
        if (lw == t->w && lh == t->h && HudMake(hud_ref_, t->w, t->h, *t, t->fmt, zero)) {
            Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(hud_ref_.res.Get(), hud_ref_.state, D3D12_RESOURCE_STATE_COPY_DEST);
            cl_->CopyResource(hud_ref_.res.Get(), t->res.Get());
            Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Transition(hud_ref_.res.Get(), hud_ref_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            hud_ref_on_ = hud_ref_ok_ = true;
            bound_rt_ = bound_ds_ = nullptr;
        } else if (lw != t->w || lh != t->h) {
            hud_ref_bad_ = "the layer is not the scene's size (render scale under 100 %)";
        }
    }
    if (Target* zt = zs.header ? FindTarget(zs, true) : nullptr) mv_scene_zs_ = zt->data;
    if (!(a.flags & SceneMotionArgs::kReal)) {
        if (g_mv_debug.load(std::memory_order_relaxed) && mv_ready_ && mv_w_ == t->w && mv_h_ == t->h) MvDebug(*t);
        return;
    }
    const bool resized = !mv_ || mv_w_ != t->w || mv_h_ != t->h;
    if (!MvEnsure(*t)) return;
    Target* z = zs.header ? FindTarget(zs, true) : nullptr;
    const bool zok = z && z->depth && z->w == t->w && z->h == t->h;
    if (!zok) LOG_FIRST(4, "mv: no usable depth buffer (%s)", z ? "size differs" : "not found");
    Resolve(*t);
    float zx = zok && depth_wscale_.count(z->data) ? depth_wscale_[z->data] : 0.0f;
    float zy = zok && depth_wzy_.count(z->data) ? depth_wzy_[z->data] : 0.0f;
    if (zx <= 0 || zy <= 0) zx = 1.5259e-5f, zy = 1.67772e7f;  // the value every level logged (as DepthHaze)
    // M's rows x, y, w (xyz) inverted
    const auto& m = a.m;
    const double A[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[3][0], m[3][1], m[3][2]}};
    const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
                       A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    const float wscale = a.vp[0][3] != 0 ? a.vp[0][3] : 1.0f;
    const bool motion = zok && (a.flags & SceneMotionArgs::kHavePrev) && std::fabs(det) > 1e-30 && a.vp[0][0] != 0 && a.vp[0][1] != 0 &&
                        a.pvp[0][0] != 0 && a.pvp[0][1] != 0;
    if (motion) {
        float q[48] = {};
        q[0] = a.vp[0][0], q[1] = a.vp[0][1], q[2] = a.vp[1][0], q[3] = a.vp[1][1];
        q[4] = a.pvp[0][0], q[5] = a.pvp[0][1], q[6] = a.pvp[1][0], q[7] = a.pvp[1][1];
        q[8] = float(t->gw) / float(t->w), q[9] = float(t->gh) / float(t->h), q[10] = zx, q[11] = zy;
        q[12] = wscale;
        const double inv[3][3] = {
            {(A[1][1] * A[2][2] - A[1][2] * A[2][1]) / det, (A[0][2] * A[2][1] - A[0][1] * A[2][2]) / det, (A[0][1] * A[1][2] - A[0][2] * A[1][1]) / det},
            {(A[1][2] * A[2][0] - A[1][0] * A[2][2]) / det, (A[0][0] * A[2][2] - A[0][2] * A[2][0]) / det, (A[0][2] * A[1][0] - A[0][0] * A[1][2]) / det},
            {(A[1][0] * A[2][1] - A[1][1] * A[2][0]) / det, (A[0][1] * A[2][0] - A[0][0] * A[2][1]) / det, (A[0][0] * A[1][1] - A[0][1] * A[1][0]) / det}};
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) q[16 + r * 4 + c] = float(inv[r][c]);
        q[28] = m[0][3], q[29] = m[1][3], q[30] = m[3][3];
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) q[32 + r * 4 + c] = a.pm[r][c];
        Transition(z->res.Get(), z->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[3] = {z->res.Get(), nullptr, nullptr};
        const DXGI_FORMAT fmt[3] = {kDepthRead, DXGI_FORMAT_R16G16_FLOAT, kBgra};
        BigPass(kMotionHlsl, "mv", DXGI_FORMAT_R16G16_FLOAT, Cpu(mv_heap_.Get(), 0, rtv_inc_), t->w, t->h, src, fmt, q, 48);
    } else {
        Transition(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float zero[4] = {};
        cl_->ClearRenderTargetView(Cpu(mv_heap_.Get(), 0, rtv_inc_), zero, 0, nullptr);
    }
    const bool objmv = ObjMvComposite(*t);  // LOCAL (PON): moving things' own motion over the camera's (objmv.h)
    if (zok) {
        Transition(z->res.Get(), z->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(mv_depth_.Get(), mv_depth_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[3] = {z->res.Get(), nullptr, nullptr};
        const DXGI_FORMAT fmt[3] = {kDepthRead, DXGI_FORMAT_R16G16_FLOAT, kBgra};
        const float q[4] = {};
        BigPass(kMotionHlsl, "zcopy", DXGI_FORMAT_R32_FLOAT, Cpu(mv_heap_.Get(), 1, rtv_inc_), t->w, t->h, src, fmt, q, 4);
    }
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(mv_color_.Get(), mv_color_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(mv_color_.Get(), t->res.Get());
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    mv_range_ = t->range;
    constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    Transition(mv_.Get(), mv_state_, kRead);
    Transition(mv_depth_.Get(), mv_depth_state_, kRead);
    Transition(mv_color_.Get(), mv_color_state_, kRead);
    mv_ready_ = true;

    UpscaleInputs& in = mv_in_;
    in = {};
    in.valid = UpscaleInputs::kColor | (zok ? UpscaleInputs::kDepth : 0u) | (motion ? UpscaleInputs::kMotion : 0u) |
               (a.flags & SceneMotionArgs::kHavePrev ? UpscaleInputs::kMatrices : 0u);
    in.color = mv_color_.Get();
    in.depth = zok ? mv_depth_.Get() : nullptr;
    in.motion = mv_.Get();
    in.color_state = in.depth_state = in.motion_state = uint32_t(kRead);
    if (objmv) {  // LOCAL (PON): agent/objmv
        StormReactive();
        Transition(objmv_react_.res.Get(), objmv_react_.state, kRead);
        in.valid |= UpscaleInputs::kObjectMotion | UpscaleInputs::kReactive;
        in.reactive = objmv_react_.res.Get();
        in.reactive_state = uint32_t(kRead);
    }
    in.render_w = t->w, in.render_h = t->h;
    in.output_w = bb_w_, in.output_h = bb_h_;
    std::memcpy(in.view_proj, a.m, sizeof in.view_proj);
    std::memcpy(in.prev_view_proj, a.pm, sizeof in.prev_view_proj);
    in.jitter_x = jit_x_, in.jitter_y = jit_y_;  // what this frame's scene was drawn with
    // PON_MVJITTER_TEST=N (tests): every other real frame drawn N render pixels to the right
    static const float jit_test = [] { const char* v = std::getenv("PON_MVJITTER_TEST"); return v ? float(std::atof(v)) : 0.0f; }();
    if (jit_test != 0) SetUpscaleJitter(a.frame_index & 1 ? jit_test : 0.0f, 0.0f);
    in.depth_inverted = true;  // reversed w buffer: d = zx * (zy / w - 1), 0 where nothing was drawn
    in.reset = (a.flags & SceneMotionArgs::kReset) || !motion || resized;
    in.cutscene = (a.flags & SceneMotionArgs::kCutscene) != 0;
    in.menu_or_load = false;  // menus and loads have no real frames (no logic ticks) or no scene: no inputs at all then
    in.frame_time_ms = a.frame_ms;
    in.frame_index = a.frame_index;
    PublishUpscaleInputs(&in);
    // LOCAL (PON): DLSS-G / DLAA get this frame's motion vectors (agent/mv). With an upscaler this runs before the post
    // effects (render_thread.cpp mv_first): DLAA only, the frame generation tags follow in PostEffects
    DlssScene(*t, zs, 3);  // LOCAL (PON) agent/int: constants (+ frame generation tags); the upscale itself is in the hook
    mv_real_ = true;  // LOCAL (PON) agent/hud: HudPresent adds hud / hudless

    if (g_mv_debug.load(std::memory_order_relaxed)) MvDebug(*t);
    if (std::getenv("PON_MVDUMP")) MvDump(*t, a);
}

// LOCAL (PON): the motion in colour over the scene (Ctrl+F8, PON_MVDEBUG=1): hue the direction, strength the length
void D3D12Backend::MvDebug(Target& t) {
    ID3D12Resource* scene = Feedback(t);
    if (!scene) return;
    Transition(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {nullptr, mv_.Get(), scene};
    const DXGI_FORMAT fmt[3] = {kDepthRead, DXGI_FORMAT_R16G16_FLOAT, t.fmt};
    static const float dbg_px = [] { const char* v = std::getenv("PON_MVDEBUG_PX"); return v && *v ? float(std::atof(v)) : 12.0f; }();
    float q[16] = {};
    q[13] = dbg_px * float(t.w) / float(std::max(t.gw, 1u));
    BigPass(kMotionHlsl, "mvdebug", t.fmt, View(t), t.w, t.h, src, fmt, q, 16);
}

// LOCAL (PON): PON_MVDUMP=1 (proof, research/mv_status.md): PON_MVDUMP_N real frames in a row from each PON_MVDUMP_AT time
// (seconds since start, comma separated) are saved under XBE_CAPTURE_DIR\mvdump: f<frame>_col.raw (BGRA8), _mv.raw (RG16F),
// _z.raw (R32F), each a 16 byte header "MVD1", width, height, bytes per pixel; meta.txt one line per frame.
static const auto g_mv_t0 = std::chrono::steady_clock::now();  // LOCAL (PON): about the process start (PON_MVDUMP_AT)
void D3D12Backend::MvDump(Target& t, const SceneMotionArgs& a) {
    const auto t0 = g_mv_t0;
    static const std::vector<double> at = [] {
        std::vector<double> v;
        const char* e = std::getenv("PON_MVDUMP_AT");
        for (const char* p = e; p && *p;) {
            v.push_back(std::atof(p));
            p = std::strchr(p, ',');
            if (p) p++;
        }
        return v;
    }();
    static const int n = [] { const char* v = std::getenv("PON_MVDUMP_N"); return v ? std::max(1, std::atoi(v)) : 6; }();
    static size_t next = 0;
    static int left = 0;
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!left && next < at.size() && secs >= at[next]) left = n, next++;
    if (!left) return;
    left--;
    const char* base = std::getenv("XBE_CAPTURE_DIR");
    std::filesystem::path dir = std::filesystem::path(base ? base : ".") / "mvdump";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char stem[64];
    std::snprintf(stem, sizeof stem, "f%05llu", (unsigned long long)a.frame_index);
    auto save = [&](const char* kind, ID3D12Resource* res, D3D12_RESOURCE_STATES& st) {
        Transition(res, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
        std::vector<uint8_t> px;
        if (ReadBack(res, mv_w_, mv_h_, px)) {
            FILE* f = _wfopen((dir / (std::string(stem) + "_" + kind + ".raw")).wstring().c_str(), L"wb");
            if (f) {
                const uint32_t head[4] = {0x3144564Du, mv_w_, mv_h_, 4};
                fwrite(head, 4, 4, f);
                fwrite(px.data(), 1, px.size(), f);
                fclose(f);
            }
        }
    };
    ComPtr<ID3D12Resource> down = Shrink(mv_color_.Get(), mv_color_state_, mv_color_fmt_, mv_w_, mv_h_, {.mul = mv_range_});
    if (down) {
        D3D12_RESOURCE_STATES ds = D3D12_RESOURCE_STATE_COPY_SOURCE;
        save("col", down.Get(), ds);
    }
    save("mv", mv_.Get(), mv_state_);
    save("z", mv_depth_.Get(), mv_depth_state_);
    Transition(mv_color_.Get(), mv_color_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(mv_.Get(), mv_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(mv_depth_.Get(), mv_depth_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    FILE* f = _wfopen((dir / "meta.txt").wstring().c_str(), L"ab");
    if (f) {
        std::fprintf(f, "%s t %.3f jitter %.3f %.3f flags %u ms %.2f valid %u reset %d guest %ux%u host %ux%u m", stem, secs, mv_in_.jitter_x, mv_in_.jitter_y, a.flags, a.frame_ms, mv_in_.valid,
                     int(mv_in_.reset), t.gw, t.gh, t.w, t.h);
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) std::fprintf(f, " %.6g", a.m[r][c]);
        std::fprintf(f, " pm");
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) std::fprintf(f, " %.6g", a.pm[r][c]);
        std::fprintf(f, " vp");
        for (int r = 0; r < 2; r++)
            for (int c = 0; c < 4; c++) std::fprintf(f, " %.6g", a.vp[r][c]);
        std::fprintf(f, "\n");
        fclose(f);
    }
    LOGI("mv: dumped %s", stem);
}

// LOCAL (PON) agent/hud: the HUD split (research/hud_status.md, upscale_inputs.h SetHudSplit / SetSceneUpscaler)
Target* D3D12Backend::HudScene() {
    if (!mv_scene_done_) return nullptr;
    auto it = targets_.find(TargetMapKey(mv_scene_rt_, false));
    return it == targets_.end() ? nullptr : &it->second;
}

// the layer's size: the scene target's at a render scale of 100 % (the output), never smaller than the scene's own
void D3D12Backend::HudSize(const Target& scene, uint32_t& w, uint32_t& h) const {
    const float pct = float(app::Get().render_percent);
    float os = pct > 0 ? scale_ * 100.0f / pct : scale_;
    if (HaveSceneUpscaler()) os = scale_ / up_factor_;  // LOCAL (PON) agent/int: the upscaler's output (its own ratio; DLAA / native AA: the scene's size)
    // PON_HUDSPLIT_SCALE=x (tests): the layer at x times the scene's size, as an upscaler at 1/x would have it
    static const float test = [] { const char* v = std::getenv("PON_HUDSPLIT_SCALE"); return v && *v ? float(std::atof(v)) : 0.0f; }();
    if (test > 0) os = scale_ * test;
    if (os <= scale_ * 1.0001f) {
        w = scene.w, h = scene.h;
        return;
    }
    w = std::max(1u, uint32_t(std::lround(scene.gw * os)));
    h = std::max(1u, uint32_t(std::lround(scene.gh * os)));
}

bool D3D12Backend::HudMake(Target& t, uint32_t w, uint32_t h, const Target& like, DXGI_FORMAT fmt, const float clear[4]) {
    if (!hud_views_) {
        if (free_rtv_.size() < 4) {
            LOG_FIRST(2, "hud split: no free target views");
            return false;
        }
        for (Target* x : {&hud_c_, &hud_t_, &hud_ref_, &hud_final_}) {
            x->view = free_rtv_.back();
            free_rtv_.pop_back();
        }
        hud_views_ = true;
    }
    t.gw = like.gw, t.gh = like.gh;
    t.data = 0;
    t.depth = false;
    if (t.res && t.w == w && t.h == h && t.fmt == fmt) return true;
    if (t.res) Release(t.res), t.res.Reset();
    if (t.fb) Release(t.fb), t.fb.Reset();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(fmt, w, h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    std::memcpy(cv.Color, clear, sizeof(cv.Color));
    t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.state, &cv, IID_PPV_ARGS(&t.res)))) {
        LOG_FIRST(4, "hud split: could not make a %ux%u target", w, h);
        t.w = t.h = 0;
        return false;
    }
    t.w = w, t.h = h, t.fmt = fmt;
    dev_->CreateRenderTargetView(t.res.Get(), nullptr, View(t));
    return true;
}

bool D3D12Backend::HudEnsure(Target& scene) {
    uint32_t w, h;
    HudSize(scene, w, h);
    constexpr DXGI_FORMAT kF = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const float c0[4] = {0, 0, 0, 0}, t1[4] = {1, 1, 1, 1};
    if (!HudMake(hud_c_, w, h, scene, kF, c0) || !HudMake(hud_t_, w, h, scene, kF, t1)) return false;
    if (!hud_cleared_) {
        Transition(hud_c_.res.Get(), hud_c_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Transition(hud_t_.res.Get(), hud_t_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl_->ClearRenderTargetView(View(hud_c_), c0, 0, nullptr);
        cl_->ClearRenderTargetView(View(hud_t_), t1, 0, nullptr);
        hud_cleared_ = true;
        hud_dirty_ = false;
        if (w != hud_c_.w || h != hud_c_.h) {}
        static uint32_t logged_w = 0, logged_h = 0;
        if (logged_w != w || logged_h != h) {
            logged_w = w, logged_h = h;
            LOGR("hud split: layer %ux%u over the scene %ux%u (guest %ux%u)", w, h, scene.w, scene.h, scene.gw, scene.gh);
        }
    }
    return true;
}

// which blends can go into the layer exactly: those linear in the target colour (no destination alpha: the layer has none)
bool D3D12Backend::HudBlendOk(const State& s, const char*& why) const {
    if (!SimpleState(s, kMBlendEnable)) return true;
    const uint32_t src = SimpleState(s, kMSrcBlend), dst = SimpleState(s, kMDestBlend), op = SimpleState(s, kMBlendOp);
    auto source_only = [](uint32_t f) { return f == 0 || f == 1 || (f >= 0x300 && f <= 0x303) || (f >= 0x8001 && f <= 0x8004); };
    const D3D12_BLEND_OP o = BlendOp(op);
    if (o == D3D12_BLEND_OP_MIN || o == D3D12_BLEND_OP_MAX) return why = "blend op min/max", false;
    if (!source_only(dst)) return why = "blend: destination factor reads the target", false;
    if (!source_only(src) && src != kBlendDestColor && src != 0x307) return why = "blend: destination alpha", false;
    if (src == 0x307 && o == D3D12_BLEND_OP_SUBTRACT) return why = "blend: inverse destination colour, subtract", false;
    return true;
}

// Path of Neo draws all its 2D (HUD, text, bars, its own full screen passes) with the same vertex program as the world,
// positions in 0..1 screen units and one z for the whole draw (10 for the HUD and text, which are depth tested, 0.1 for
// bars and full screen passes). full: one quad or the big triangle over the whole screen
static bool HudScreenUnits(const Assembled& a, bool& full) {
    full = false;
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > 4096 || !(a.regs & 1)) return false;
    const VertexElement& e = a.elements[0];
    if (e.format != DXGI_FORMAT_R32G32B32_FLOAT && e.format != DXGI_FORMAT_R32G32B32A32_FLOAT) return false;
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (!vb.src || !vb.stride || uint64_t(a.vertex_count - 1) * vb.stride + e.offset + 12 > vb.bytes) return false;
    float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f}, z0 = 0;
    for (uint32_t v = 0; v < a.vertex_count; v++) {
        float p[3];
        std::memcpy(p, vb.src + size_t(v) * vb.stride + e.offset, sizeof(p));
        if (!(p[0] >= -8.0f && p[0] <= 8.0f && p[1] >= -8.0f && p[1] <= 8.0f)) return false;  // (partly off screen is fine)
        if (v == 0) z0 = p[2];
        if (!(p[2] >= 0.0f && p[2] <= 20.0f && std::fabs(p[2] - z0) < 1e-4f)) return false;
        for (int i = 0; i < 2; i++) lo[i] = std::min(lo[i], p[i]), hi[i] = std::max(hi[i], p[i]);
    }
    full = a.vertex_count <= 4 && lo[0] <= 0.001f && lo[1] <= 0.001f && hi[0] >= 0.999f && hi[1] >= 0.999f;
    return true;
}

// the scene as it is now (no HUD), kept for Present: the game is about to copy the scene to the buffer it shows
void D3D12Backend::HudSnap(Target& sc) {
    const D3D12_RESOURCE_DESC sd = sc.res->GetDesc();
    if (!hud_snap_ || hud_snap_->GetDesc().Width != sd.Width || hud_snap_->GetDesc().Height != sd.Height || hud_snap_->GetDesc().Format != sd.Format) {
        if (hud_snap_) Release(hud_snap_), hud_snap_.Reset();
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cd = sd;
        cd.Flags = D3D12_RESOURCE_FLAG_NONE;
        hud_snap_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, hud_snap_state_, nullptr, IID_PPV_ARGS(&hud_snap_)))) {
            hud_snap_.Reset();
            return;
        }
    }
    Transition(sc.res.Get(), sc.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(hud_snap_.Get(), hud_snap_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(hud_snap_.Get(), sc.res.Get());
    Transition(hud_snap_.Get(), hud_snap_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    hud_snapped_ = true;
}

// something other than a draw onto the scene reads the scene (a draw onto another target, or a copy). A full size read is
// the game copying its finished frame to the buffer it shows (Path of Neo: the 720x480 scene to a 640x480 front buffer):
// the frame's end. The scene without HUD is kept for Present, the HUD goes onto the scene (and stays in the layer for the
// composite over the upscaled scene). A smaller read (a downsample) only puts the HUD so far onto the scene.
void D3D12Backend::HudReadOut(uint32_t dst_data, uint32_t dst_gw, uint32_t dst_gh, bool full) {
    Target* sc = HudScene();
    if (!sc) return;
    const bool front = full && dst_gw * 4 >= sc->gw * 3 && dst_gh * 4 >= sc->gh * 3;
    if (front && !hud_copied_) {
        LOG_FIRST(6, "hud split: the scene read whole into %08X (%ux%u guest) at present %llu: the frame's end", dst_data, dst_gw, dst_gh, (unsigned long long)presents_);
        HudSnap(*sc);
        hud_copied_ = true;
        hud_copy_rt_ = dst_data;
        if (hud_dirty_) HudMerge(nullptr, true);
        return;
    }
    if (hud_copied_ && dst_data == hud_copy_rt_) hud_final_bad_ = "the front buffer read the scene again";
    if (hud_dirty_) HudMerge("a read of the scene elsewhere");
}

// a draw onto the scene target after the scene ended: into the layer, or (anything the layer can't hold) onto the scene as
// before, after the layer so far went onto it, so the order of everything stays as the game drew it
bool D3D12Backend::HudClassify(const State& s, const Assembled& a) {
    if (!hud_on_ || !mv_scene_done_ || !s.rt.header) return false;
    const uint32_t rt = mem::VirtualFromPhysical(s.rt.data);
    bool reads = false;
    for (int i = 0; i < 4 && !reads; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d) && (d.data == mv_scene_rt_ || mem::VirtualFromPhysical(d.data) == mv_scene_rt_))
            reads = true;
    }
    bool full = false;
    const bool units = HudScreenUnits(a, full) || a.pretransformed;
    if (rt != mv_scene_rt_) {
        if (reads) {
            uint32_t gw = 0, gh = 0;
            SurfaceSize(s.rt, gw, gh);
            HudReadOut(rt, gw, gh, full);
        } else if (hud_copied_ && rt == hud_copy_rt_) {
            // LOCAL (PON) agent/cutcomposite: only seen when the wrong target was taken for the scene (15:0: the additive layer 03C9C000,
            // the scene picked before cb3b374): these are then the game's own post effects on the real scene, and its copy.
            if (!hud_final_bad_) hud_bad_draw_ = HudDrawText(s, a);
            hud_final_bad_ = "a draw onto the front buffer after the copy";
        }
        return false;
    }
    if (hud_copied_) {  // after the frame's copy to the front buffer: as before, and no composite of our own this frame
        if (!hud_final_bad_) hud_bad_draw_ = HudDrawText(s, a);  // LOCAL (PON) agent/cutcomposite
        hud_final_bad_ = "a draw onto the scene after the copy";
        return false;
    }
    const uint32_t cw = SimpleState(s, kMColorWriteEnable);
    if (!((cw >> 16) & 1) && !((cw >> 8) & 1) && !(cw & 1)) return false;  // alpha only: nothing shown changes
    const char* why = nullptr;
    if (!units && s.rs[kRsZEnable]) {
        why = "a 3D draw after the HUD";
    } else if (full && !hud_dirty_) {
        return false;  // a full screen pass before any HUD: one of the game's own post effects, part of the scene
    } else if (!HudBlendOk(s, why)) {
    } else if (reads) {
        why = "a draw that reads the scene";
    }
    // PON_HUDLOG=1: the draws after the scene ends, what they are and where they went
    // (PON_HUDLOG=N: from present N, 3 presents; also every 600th present)
    static const long long hlog = [] { const char* v = std::getenv("PON_HUDLOG"); return v ? std::atoll(v) : -1ll; }();
    if (hlog >= 0 && ((long long)presents_ >= hlog && (long long)presents_ < hlog + 3 || presents_ % 600 == 0)) {
        TextureDesc d0{};
        const bool t0 = s.textures[0] && Describe(s.textures[0], d0);
        LOGI("hudlog: present %llu %s%s pre %d zen %d blend %u %X/%X op %X cw %08X tex0 %08X %ux%u dirty %d",
                  (unsigned long long)presents_, why ? "SCENE: " : "layer", why ? why : "", int(a.pretransformed), int(s.rs[kRsZEnable] != 0),
                  SimpleState(s, kMBlendEnable), SimpleState(s, kMSrcBlend), SimpleState(s, kMDestBlend), SimpleState(s, kMBlendOp), cw,
                  t0 ? d0.data : 0u, t0 ? d0.width : 0u, t0 ? d0.height : 0u, int(hud_dirty_));
    }
    if (why) {
        if (hud_dirty_) HudMerge(why);
        return false;
    }
    hud_frame_draws_++;
    hud_draws_total_++;
    return true;
}

// the T pass of a layer draw (FillPipelineDesc 0x100), made first and without depth or stencil writes, so that the C pass
// (the draw itself, which writes them) covers the same pixels
void D3D12Backend::HudTDraw(const PsoKey& k, const DrawShaders& sh, const Assembled& a, ID3D12PipelineState* pso) {
    PsoKey kt = k;
    kt.wmask = (k.wmask & ~0x200u) | 0x100u;
    kt.zwrite = 0;
    kt.swmask = 0;
    ID3D12PipelineState* tp = EnsurePipeline(kt, sh.vs_code, sh.ps_code);
    if (!tp) {
        LOG_FIRST(4, "hud split: no T pipeline");
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dh = bound_ds_ ? Cpu(dsv_heap_.Get(), bound_ds_->view, dsv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    D3D12_CPU_DESCRIPTOR_HANDLE th = View(hud_t_), ch = View(hud_c_);
    Transition(hud_t_.res.Get(), hud_t_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->OMSetRenderTargets(1, &th, FALSE, bound_ds_ ? &dh : nullptr);
    cl_->SetPipelineState(tp);
    DrawGeometry(a);
    cl_->OMSetRenderTargets(1, &ch, FALSE, bound_ds_ ? &dh : nullptr);
    cl_->SetPipelineState(pso);
    binds_.pso = pso;
}

// LOCAL (PON) agent/cutcomposite: what a draw is, for the log: vertices, where in 0..1 screen units, blend, first texture, depth
std::string D3D12Backend::HudDrawText(const State& s, const Assembled& a) const {
    float lo[2] = {0, 0}, hi[2] = {0, 0};
    if (a.vertices.empty() && a.vertex_count && a.vertex_count <= 4096 && (a.regs & 1)) {
        const VertexElement& e = a.elements[0];
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (vb.src && vb.stride && uint64_t(a.vertex_count - 1) * vb.stride + e.offset + 8 <= vb.bytes)
            for (uint32_t v = 0; v < a.vertex_count; v++) {
                float p[2];
                std::memcpy(p, vb.src + size_t(v) * vb.stride + e.offset, sizeof(p));
                for (int i = 0; i < 2; i++) lo[i] = v ? std::min(lo[i], p[i]) : p[i], hi[i] = v ? std::max(hi[i], p[i]) : p[i];
            }
    }
    TextureDesc d{};
    const bool tex = s.textures[0] && Describe(s.textures[0], d);
    char b[240];
    std::snprintf(b, sizeof b, "%u verts at %.3f,%.3f..%.3f,%.3f%s, c1 %.0f %.0f %.0f %.0f, blend %u %X/%X op %X, writes %08X, z %d zs %08X, tex0 %08X %ux%u",
                  a.vertex_count, lo[0], lo[1], hi[0], hi[1], a.pretransformed ? " (pretransformed)" : "", s.vsc[97][0], s.vsc[97][1], s.vsc[97][2], s.vsc[97][3],
                  SimpleState(s, kMBlendEnable), SimpleState(s, kMSrcBlend), SimpleState(s, kMDestBlend), SimpleState(s, kMBlendOp),
                  SimpleState(s, kMColorWriteEnable), int(s.rs[kRsZEnable]), s.zs.data, tex ? d.data : 0u, tex ? d.width : 0u, tex ? d.height : 0u);
    return b;
}

// LOCAL (PON) agent/cutcomposite: start and end of every stretch of presents that show the raw picture instead of our composite
void D3D12Backend::HudFinalLog(bool dropped) {
    const std::string why = dropped ? hud_final_bad_ : "";
    if (hud_drop_n_ && (!dropped || why != hud_drop_why_)) {
        LOGR("hud split: composite back at present %llu, after %llu presents without it (from %llu: %s)", (unsigned long long)presents_,
             (unsigned long long)hud_drop_n_, (unsigned long long)hud_drop_from_, hud_drop_why_.c_str());
        hud_drop_n_ = 0;
    }
    if (!dropped) return;
    if (!hud_drop_n_++) {
        hud_drop_from_ = presents_, hud_drop_why_ = why;
        LOGR("hud split: composite DROPPED from present %llu: %s%s%s", (unsigned long long)presents_, why.c_str(), hud_bad_draw_.empty() ? "" : " | ",
             hud_bad_draw_.c_str());
    }
}

// PON_HUDPROOF: the draw onto the reference copy as it was drawn before the split (the game's own blend and format)
void D3D12Backend::HudRefDraw(const PsoKey& k, const DrawShaders& sh, const Assembled& a, ID3D12PipelineState* pso) {
    if (!hud_ref_ok_ || !hud_ref_.res) return;
    PsoKey kr = k;
    kr.wmask &= 0xFF;
    kr.rtfmt = hud_ref_.fmt;
    kr.zwrite = 0;
    kr.swmask = 0;
    ID3D12PipelineState* rp = EnsurePipeline(kr, sh.vs_code, sh.ps_code);
    if (!rp) {
        hud_ref_ok_ = false;
        return;
    }
    const Target* cur = bound_rt_;
    D3D12_CPU_DESCRIPTOR_HANDLE dh = bound_ds_ ? Cpu(dsv_heap_.Get(), bound_ds_->view, dsv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    D3D12_CPU_DESCRIPTOR_HANDLE rh = View(hud_ref_), back = View(*cur);
    Transition(hud_ref_.res.Get(), hud_ref_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->OMSetRenderTargets(1, &rh, FALSE, bound_ds_ ? &dh : nullptr);
    cl_->SetPipelineState(rp);
    DrawGeometry(a);
    cl_->OMSetRenderTargets(1, &back, FALSE, bound_ds_ ? &dh : nullptr);
    cl_->SetPipelineState(pso);
    binds_.pso = pso;
}

// one kHudHlsl pass into dst (whole target): base in t0, the layer in t1 / t2
void D3D12Backend::HudPass(const char* entry, Target& dst, ID3D12Resource* base, DXGI_FORMAT base_fmt) {
    Transition(hud_c_.res.Get(), hud_c_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(hud_t_.res.Get(), hud_t_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {base, hud_c_.res.Get(), hud_t_.res.Get()};
    const DXGI_FORMAT fmt[3] = {base_fmt, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
    const float p[8] = {hud_c_.w == dst.w && hud_c_.h == dst.h ? 1.0f : 0.0f};
    Pass(kHudHlsl, entry, dst.fmt, View(dst), dst.w, dst.h, src, fmt, p, -1);
}

void D3D12Backend::HudMerge(const char* why, bool keep) {
    if (!hud_dirty_) return;
    Target* sc = HudScene();
    hud_dirty_ = false;
    if (!sc || !hud_c_.res) return;
    ID3D12Resource* fb = Feedback(*sc);
    if (!fb) return;
    HudPass("merge", *sc, fb, sc->fmt);
    Transition(hud_c_.res.Get(), hud_c_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(hud_t_.res.Get(), hud_t_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float c0[4] = {0, 0, 0, 0}, t1[4] = {1, 1, 1, 1};
    if (!keep) {  // keep: the layer still holds this frame's HUD for Present's composite (nothing more goes into it)
        cl_->ClearRenderTargetView(View(hud_c_), c0, 0, nullptr);
        cl_->ClearRenderTargetView(View(hud_t_), t1, 0, nullptr);
    }
    Transition(sc->res.Get(), sc->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
    if (why) {  // a conflict, not Present: this frame's scene now holds some HUD
        hud_merged_ = true;
        hud_frame_merges_++;
        hud_merges_total_++;
        static std::unordered_map<std::string, uint64_t> seen;
        uint64_t& n = seen[why];
        if (n++ % 600 == 0) LOGR("hud split: HUD put onto the scene early (%s), %llu times so far", why, (unsigned long long)n);
    }
}

// the renderer's own descriptor heaps and root signature again after the upscaler recorded its work
void D3D12Backend::HudRestoreState() {
    ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get(), smp_heap_.Get()};
    cl_->SetDescriptorHeaps(2, heaps);
    cl_->SetGraphicsRootSignature(root_.Get());
    uint32_t slot = AllocSrvSlots(1);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(nullptr, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    cl_->SetGraphicsRootDescriptorTable(4, Gpu(srv_heap_.Get(), slot, srv_inc_));
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
}

Target* D3D12Backend::HudPresent(const Surface& front) {
    if (!hud_on_ || !mv_scene_done_) {
        hud_dirty_ = false;
        return nullptr;
    }
    Target* sc = HudScene();
    if (!sc) return nullptr;
    hud_frames_++;
    if (hud_merged_) hud_frames_merged_++;
    if (hud_frames_ % 1800 == 1)
        LOGR("hud split: %llu frames, %llu with HUD put onto the scene early (%llu times), %llu layer draws, %u this frame",
             (unsigned long long)hud_frames_, (unsigned long long)hud_frames_merged_, (unsigned long long)hud_merges_total_,
             (unsigned long long)hud_draws_total_, hud_frame_draws_);
    Target* ft = FindTarget(front, false);
    // the front buffer is the scene, or the buffer the game copied the finished scene to (HudReadOut): then the scene without
    // HUD is the copy kept at that moment, and the HUD already went onto the scene there
    const bool snap = hud_copied_ && hud_snapped_;
    const bool via_copy = snap && ft && ft->data == hud_copy_rt_;
    if (ft != sc && !via_copy) {
        HudMerge("the front buffer is not the scene");
        return nullptr;
    }
    ID3D12Resource* clean = snap ? hud_snap_.Get() : sc->res.Get();
    D3D12_RESOURCE_STATES& clean_st = snap ? hud_snap_state_ : sc->state;
    uint32_t ow, oh;
    HudSize(*sc, ow, oh);
    static const bool dump_on = std::getenv("PON_HUDDUMP") != nullptr;
    const bool io = mv_real_ || dump_on;  // hud / hudless for this frame's upscale inputs
    // PON_HUDSPLIT_TESTUP=1 (tests): a stand-in upscaler, a plain linear stretch of the scene, to run the output path and
    // the composite without an SDK
    static const bool test_up = [] { const char* v = std::getenv("PON_HUDSPLIT_TESTUP"); return v && *v && *v != '0'; }();
    const bool up_set = HaveSceneUpscaler() || test_up;
    if (!up_set && !io && !hud_dirty_) return nullptr;
    if (!HudEnsure(*sc)) {
        HudMerge(nullptr);
        return nullptr;
    }
    if (!hud_heap_) CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, false, hud_heap_);
    if (!hud_heap_) {
        HudMerge(nullptr);
        return nullptr;
    }
    // 1. the upscaler, on the scene with everything 3D the game drew and no HUD
    bool up = false;
    if (up_set) {
        if (!hud_out_ || hud_out_w_ != ow || hud_out_h_ != oh) {
            if (hud_out_) Release(hud_out_), hud_out_.Reset();
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R8G8B8A8_UNORM, ow, oh);
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            hud_out_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, hud_out_state_, nullptr, IID_PPV_ARGS(&hud_out_)))) {
                hud_out_.Reset();
                LOG_FIRST(4, "hud split: no upscaler output %ux%u", ow, oh);
            } else {
                hud_out_w_ = ow, hud_out_h_ = oh;
                dev_->CreateRenderTargetView(hud_out_.Get(), nullptr, Cpu(hud_heap_.Get(), 2, rtv_inc_));
            }
        }
        if (hud_out_ && test_up && !HaveSceneUpscaler()) {
            Transition(clean, clean_st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(hud_out_.Get(), hud_out_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ID3D12Resource* src[3] = {clean, nullptr, nullptr};
            const DXGI_FORMAT fmt[3] = {sc->fmt, kBgra, kBgra};
            const float p[8] = {};
            Pass(kHudHlsl, "scale", DXGI_FORMAT_R8G8B8A8_UNORM, Cpu(hud_heap_.Get(), 2, rtv_inc_), ow, oh, src, fmt, p, -1);
            Transition(hud_out_.Get(), hud_out_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            up = true;
        } else if (hud_out_) {
            constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
            Transition(clean, clean_st, kRead);
            Transition(hud_out_.Get(), hud_out_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            SceneUpscaleArgs ua;
            ua.cl = cl_.Get();
            ua.scene = clean;
            ua.scene_state = uint32_t(kRead);
            ua.scene_format = uint32_t(sc->fmt);
            ua.render_w = sc->w, ua.render_h = sc->h;
            ua.output = hud_out_.Get();
            ua.output_state = uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            ua.output_format = uint32_t(DXGI_FORMAT_R8G8B8A8_UNORM);
            ua.output_w = ow, ua.output_h = oh;
            ua.inputs = mv_real_ ? &mv_in_ : nullptr;
            ua.hud_in_scene = hud_merged_;
            ua.present = presents_;
            up = CallSceneUpscaler(ua);
            HudRestoreState();
        }
    }
    // 2. the upscale inputs' hud (premultiplied) and hudless
    if (io) {
        const DXGI_FORMAT less_fmt = up ? DXGI_FORMAT_R8G8B8A8_UNORM : sc->fmt;
        if ((!hud_pm_ || hud_pm_w_ != ow || hud_pm_h_ != oh || hud_less_fmt_ != less_fmt)) {
            for (ComPtr<ID3D12Resource>* r : {std::addressof(hud_pm_), std::addressof(hud_less_)})
                if (*r) Release(*r), r->Reset();
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R16G16B16A16_FLOAT, ow, oh);
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            hud_pm_state_ = hud_less_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
            bool ok = SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, hud_pm_state_, nullptr, IID_PPV_ARGS(&hud_pm_)));
            td.Format = less_fmt;
            ok = ok && SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, hud_less_state_, nullptr, IID_PPV_ARGS(&hud_less_)));
            if (ok) {
                dev_->CreateRenderTargetView(hud_pm_.Get(), nullptr, Cpu(hud_heap_.Get(), 0, rtv_inc_));
                dev_->CreateRenderTargetView(hud_less_.Get(), nullptr, Cpu(hud_heap_.Get(), 1, rtv_inc_));
                hud_pm_w_ = ow, hud_pm_h_ = oh, hud_less_fmt_ = less_fmt;
            } else {
                hud_pm_.Reset(), hud_less_.Reset();
                hud_pm_w_ = hud_pm_h_ = 0;
            }
        }
        if (hud_pm_ && hud_less_) {
            constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
            // hudless: the upscaled scene, the scene itself (copied) or the scene stretched
            ID3D12Resource* base = up ? hud_out_.Get() : clean;
            D3D12_RESOURCE_STATES& bst = up ? hud_out_state_ : clean_st;
            const DXGI_FORMAT bfmt = up ? DXGI_FORMAT_R8G8B8A8_UNORM : sc->fmt;
            if (up || (sc->w == ow && sc->h == oh)) {
                Transition(base, bst, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Transition(hud_less_.Get(), hud_less_state_, D3D12_RESOURCE_STATE_COPY_DEST);
                cl_->CopyResource(hud_less_.Get(), base);
            } else {
                Transition(base, bst, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Transition(hud_less_.Get(), hud_less_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
                ID3D12Resource* src[3] = {base, nullptr, nullptr};
                const DXGI_FORMAT fmt[3] = {bfmt, kBgra, kBgra};
                const float p[8] = {};
                Pass(kHudHlsl, "scale", less_fmt, Cpu(hud_heap_.Get(), 1, rtv_inc_), ow, oh, src, fmt, p, -1);
            }
            Transition(hud_c_.res.Get(), hud_c_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(hud_t_.res.Get(), hud_t_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(hud_pm_.Get(), hud_pm_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ID3D12Resource* src[3] = {nullptr, hud_c_.res.Get(), hud_t_.res.Get()};
            const DXGI_FORMAT fmt[3] = {kBgra, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
            const float p[8] = {1.0f};
            Pass(kHudHlsl, "premul", DXGI_FORMAT_R16G16B16A16_FLOAT, Cpu(hud_heap_.Get(), 0, rtv_inc_), ow, oh, src, fmt, p, -1);
            Transition(hud_pm_.Get(), hud_pm_state_, kRead);
            Transition(hud_less_.Get(), hud_less_state_, kRead);
            if (mv_real_) {
                UpscaleInputs& in = mv_in_;
                in.hud = hud_pm_.Get();
                in.hudless = hud_less_.Get();
                in.hud_state = in.hudless_state = uint32_t(kRead);
                in.output_w = ow, in.output_h = oh;
                if (!hud_merged_ && !hud_final_bad_) in.valid |= UpscaleInputs::kHud | UpscaleInputs::kHudless;
            }
        }
    }
    // 3. the picture: HUD over the upscaled scene (shown instead of the front target), and always onto the scene target too,
    // which the game may read or show again as it was before the split
    Target* shown = nullptr;
    const float zero[4] = {};
    if (up && hud_final_bad_) gpu::g_scene_faults[2]++;  // LOCAL (PON) agent/flicker
    HudFinalLog(up && hud_final_bad_);  // LOCAL (PON) agent/cutcomposite: every stretch, was the first 20 presents only
    if (up && !hud_final_bad_ && HudMake(hud_final_, ow, oh, *sc, sc->fmt, zero)) {
        Transition(hud_out_.Get(), hud_out_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        HudPass("merge", hud_final_, hud_out_.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        Transition(hud_out_.Get(), hud_out_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        hud_final_.drawn = true;
        shown = &hud_final_;
    } else if (up_set && hud_out_) {
        Transition(hud_out_.Get(), hud_out_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    HudMerge(nullptr);  // only when HUD was drawn into the layer since the last merge
    Transition(sc->res.Get(), sc->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (hud_proof_) HudDump(*sc, shown);
    return shown;
}

// PON_HUDPROOF=1 + PON_HUDPROOF_AT="s1,s2" (seconds since start) + PON_HUDPROOF_N (frames from each, default 3): the split
// picture (scene after the merge), the reference drawn as before, the premultiplied layer and the hudless scene, as
// XBE_CAPTURE_DIR\huddump\fNNNNNN_{final,ref,pm,less}.raw ("HUD1", w, h, bytes per pixel) + meta.txt. Stalls (tests only)
void D3D12Backend::HudDump(Target& sc, Target* shown) {
    static const std::vector<double> at = [] {
        std::vector<double> v;
        const char* e = std::getenv("PON_HUDPROOF_AT");
        for (const char* p = e; p && *p;) {
            v.push_back(std::atof(p));
            p = std::strchr(p, ',');
            if (p) p++;
        }
        return v;
    }();
    static const int n = [] { const char* v = std::getenv("PON_HUDPROOF_N"); return v ? std::max(1, std::atoi(v)) : 3; }();
    static size_t next = 0;
    static int left = 0;
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_mv_t0).count();
    if (!left && next < at.size() && secs >= at[next]) left = n, next++;
    if (!left) return;
    left--;
    const char* base = std::getenv("XBE_CAPTURE_DIR");
    std::filesystem::path dir = std::filesystem::path(base ? base : ".") / "huddump";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char stem[64];
    std::snprintf(stem, sizeof stem, "f%06llu", (unsigned long long)presents_);
    auto save = [&](const char* kind, ID3D12Resource* res, D3D12_RESOURCE_STATES& st, uint32_t w, uint32_t h, uint32_t bpp) {
        if (!res) return;
        const D3D12_RESOURCE_STATES was = st;
        Transition(res, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
        std::vector<uint8_t> px;
        if (ReadBack(res, w * bpp / 4, h, px)) {
            FILE* f = _wfopen((dir / (std::string(stem) + "_" + kind + ".raw")).wstring().c_str(), L"wb");
            if (f) {
                const uint32_t head[4] = {0x31445548u, w, h, bpp};
                fwrite(head, 4, 4, f);
                fwrite(px.data(), 1, px.size(), f);
                fclose(f);
            }
        }
        Transition(res, st, was);
    };
    save("final", sc.res.Get(), sc.state, sc.w, sc.h, 4);
    if (hud_ref_on_ && hud_ref_ok_) save("ref", hud_ref_.res.Get(), hud_ref_.state, hud_ref_.w, hud_ref_.h, 4);
    save("pm", hud_pm_.Get(), hud_pm_state_, hud_pm_w_, hud_pm_h_, 8);
    save("less", hud_less_.Get(), hud_less_state_, hud_pm_w_, hud_pm_h_, 4);
    if (shown) save("shown", shown->res.Get(), shown->state, shown->w, shown->h, 4);  // our own composite (an upscaler ran)
    FILE* f = _wfopen((dir / "meta.txt").wstring().c_str(), L"ab");
    if (f) {
        std::fprintf(f, "%s t %.3f scene %ux%u layer %ux%u fmt %d less_fmt %d layer_draws %u early_merges %u ref %s%s real %d copied %d to %08X bad %s\n", stem, secs,
                     sc.w, sc.h, hud_c_.w, hud_c_.h, int(sc.fmt), int(hud_less_fmt_), hud_frame_draws_, hud_frame_merges_,
                     hud_ref_on_ && hud_ref_ok_ ? "ok" : "none", hud_ref_bad_ ? " (render scale)" : "", int(mv_real_), int(hud_copied_),
                     hud_copy_rt_, hud_final_bad_ ? hud_final_bad_ : "-");
        fclose(f);
    }
    LOGI("hud split: dumped %s", stem);
}

void D3D12Backend::StopFrameGen() {
    if (!framegen_on_) return;
    framegen_->Drain();
    framegen_on_ = false;
    LOGR("Frame generation off");
}

// LOCAL (PON): NVIDIA DLSS Frame Generation through Streamline (gpu/streamline.h, research/dlss_status.md). The game holds
// 30 frames a second while frame generation is on (app::GameFps), so every present is a real game frame; DLSS-G draws
// the frames between them from the hud-less scene, its depth and motion, and paces them itself (its own present queue).
// Off for films and in-engine cutscenes (the user's rule: 60 fps, no generated frames), menus and loading (no 3D scene
// this frame: the tags are cleared). Our own frame generation (framegen.cpp) is never on at the same time.
bool D3D12Backend::DlssFgWanted() const {
    const app::Settings& s = app::Get();
    return sl_on_ && s.frame_generation && app::DlssFgKind() && gpu::nvsl::Supported().dlssg && !app::SplitSession();  // LOCAL (PON) agent/split60: off under split
}

// LOCAL (PON) agent/int: also off while the launcher is over the game (F1: the game is paused and its window minimised)
bool D3D12Backend::DlssFgFrame() const { return sl_fg_swap_ && DlssFgWanted() && !app::CutsceneActive() && !app::LauncherOverGame(); }

bool D3D12Backend::DlssFgLoadWanted() const {
    return sl_on_ && app::DlssFgKind() && gpu::nvsl::Supported().dlssg;
}

// LOCAL (PON) agent/int: who has the swap chain for frame generation: 1 DLSS-G (RTX 40/50), 2 FSR (any card, also when DLSS
// is chosen on a card without DLSS-G), 0 nobody (off, or our own optical-flow frame generation as the last fallback)
uint32_t D3D12Backend::FgOwnerWanted() {
    // DLSS-G: loaded whenever a DLSS kind is chosen (F3 / the H menu switch it on and off with slDLSSGSetOptions, no new
    // swap chain); FSR: its proxy is made the first time FSR frame generation is switched on and kept while FSR is chosen
    if (DlssFgLoadWanted()) return 1;
    const app::Settings& s = app::Get();
    const bool dlssg = sl_on_ && gpu::nvsl::Supported().dlssg;
    const bool fsr_kind = app::FsrFgKind() || (app::DlssFgKind() && !dlssg);
    if (!fsr_kind || !(s.frame_generation || (fsr_ && fsr_->FrameGenSwapChain()))) return 0;
    if (fsr_wrap_failed_) return 0;  // LOCAL (PON) agent/int: its proxy could not be made once: not tried at every present
    if (!fsr_ && !fsr_failed_ && dev_ && queue_) {
        fsr_ = fsr::Backend::Create(dev_.Get(), native_queue_.Get());
        if (!fsr_) {
            fsr_failed_ = true;
            LOGR("fsr: could not start (FidelityFX DLLs missing?): no FSR frame generation");
        }
    }
    return fsr_ ? 2 : 0;
}

// the swap chain made again when frame generation changes hands (DLSS-G guide 18: DLSS-G attaches to a swap chain made while
// it is loaded; FSR wraps the swap chain in its proxy). At a frame boundary with the GPU idle; logged. A DLSS-G multiplier
// change needs none of this (slDLSSGSetOptions in DlssPresent).
void D3D12Backend::DlssSwapCheck() {
    const uint32_t want = FgOwnerWanted();
    const uint32_t have = sl_fg_swap_ ? 1u : (fsr_ && fsr_->FrameGenSwapChain()) ? 2u : 0u;
    if (want == have) return;
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!IsWindow(hwnd)) return;
    static const char* const names[] = {"none", "DLSS Frame Generation", "FSR frame generation"};
    LOGR("d3d12: frame generation swap chain: %s -> %s (made again at present %llu)", names[have], names[want], (unsigned long long)presents_);
    StopFrameGen();
    framegen_.reset();  // ours holds the swap chain too
    if (sl_on_) gpu::nvsl::SetFg(0, false);
    Flush();
    for (auto& f : frames_) {
        if (f.fence) WaitFence(f.fence);
    }
    if (have == 1 && want != 1) gpu::nvsl::FreeFg();  // LOCAL (PON) agent/int: DLSS-G is about to be unloaded
    if (fsr_) fsr_->UnwrapSwapChain();  // its contexts go while the proxy is still alive (as in ~D3D12Backend)
    for (auto& b : bb_) b.Reset();
    swap_.Reset();
    if (!CreateSwapChain(hwnd)) {
        LOGE("d3d12: the swap chain could not be made again (%s)", names[want]);
        swap_lost_ = true;
        return;
    }
    CreateBackBufferViews();
}

// LOCAL (PON) agent/int: the upscaler (settings key upscaler; H menu / launcher switch it live)
bool D3D12Backend::UpscalerUsable() const {
    if (app::DlssMode()) return sl_on_ && gpu::nvsl::Supported().dlss;
    if (app::FsrMode() >= 0) return fsr_ != nullptr;
    return false;
}

float D3D12Backend::UpscaleFactor() const {
    if (!UpscalerUsable()) return 1.0f;
    // LOCAL (PON) cutscene: exact ratios (2/3, 1/3), not 0.667 / 0.333: 0.667 made 3240x2160 render at 2161x1441, one more column
    // and row than the SDK's optimal 2160x1440 (and 1441x960 at 720x480 guests), an odd extra row at the bottom of the scene
    static const float dlss[] = {1.0f, 1.0f, 2.0f / 3.0f, 0.58f, 0.5f, 1.0f / 3.0f};  // DLAA, Quality, Balanced, Performance, Ultra Performance
    if (const uint32_t m = app::DlssMode()) return dlss[m];
    return fsr::RenderScaleFactor();
}

void D3D12Backend::UpscalerSettings() {
    if (!fsr_ && !fsr_failed_ && app::FsrMode() >= 0) {
        fsr_ = fsr::Backend::Create(dev_.Get(), native_queue_.Get());
        if (!fsr_) {
            fsr_failed_ = true;
            LOGR("fsr: could not start (FidelityFX DLLs missing?): no FSR upscaling");
        }
    }
    const bool want = UpscalerUsable();
    if (want != hook_set_) {
        SceneUpscaler fn = [](const SceneUpscaleArgs& a, void* user) { return static_cast<D3D12Backend*>(user)->RunUpscaler(a); };
        SetSceneUpscaler(want ? fn : nullptr, this);
        hook_set_ = want;
        up_valid_ = false;
        if (!want && dlss_jitter_on_) {
            gpu::SetUpscaleJitter(0, 0);
            dlss_jitter_on_ = false;
        }
    }
    const uint32_t u = app::Get().upscaler;
    if (u != up_logged_) {
        static const char* const names[] = {"off", "DLAA", "DLSS Quality", "DLSS Balanced", "DLSS Performance", "DLSS Ultra Performance",
                                            "FSR Native AA", "FSR Quality", "FSR Balanced", "FSR Performance"};
        LOGR("upscaler: %s%s, render scale x%.3f, HUD hook %s", names[std::min(u, 9u)], u && !want ? " (not available here: off)" : "",
             UpscaleFactor(), want ? "on" : "off");
        up_logged_ = u;
        up_valid_ = false;
    }
}

// agent/hud's hook (upscale_inputs.h SceneUpscaleArgs): the clean scene (render size, post effects done, no HUD) -> output
bool D3D12Backend::RunUpscaler(const SceneUpscaleArgs& a) {
    const uint32_t dm = app::DlssMode();
    const UpscaleInputs* in = a.inputs;
    const uint32_t kind = app::Get().upscaler;
    if (up_kind_ != kind || up_w_ != a.output_w || up_h_ != a.output_h) up_valid_ = false;
    if (dm && sl_on_ && gpu::nvsl::Supported().dlss) {
        if (!in) {  // a redraw of the same game frame: the last upscale is still right
            dlss_ran_ = up_valid_;
            dlss_redraw_ = up_valid_;  // LOCAL (PON) agent/flicker: not evaluated, the last output shown again: DlssPresent keeps the history
            return up_valid_;
        }
        // LOCAL (PON) agent/flicker: a frame without motion vectors (the first picture after a camera cut shares no draw with the last
        // one) was left raw: one picture without anti-aliasing at cuts, 0.6 s of them in 5:4. The vectors are cleared to zero then and
        // the history is reset (in->reset), so the upscaler takes the picture as a first one. PON_DLSS_CUT_RAW=1: as before
        static const bool cut_raw = [] { const char* e = std::getenv("PON_DLSS_CUT_RAW"); return e && *e == '1'; }();
        if ((cut_raw && !(in->valid & UpscaleInputs::kMotion)) || !in->motion || !(in->valid & UpscaleInputs::kDepth) || !in->depth ||
            in->render_w != a.render_w || in->render_h != a.render_h) {
            gpu::g_scene_faults[1]++;  // LOCAL (PON) agent/flicker
            // LOCAL (PON) agent/flicker: every one of them in a scene check, with its time and which input was missing
            static const bool raw_log = std::getenv("PON_RIM_LOG") != nullptr;
            if (raw_log)
                LOGR("rim raw: present %llu motion %d depth %d size %ux%u", (unsigned long long)presents_,
                     int((in->valid & UpscaleInputs::kMotion) && in->motion), int((in->valid & UpscaleInputs::kDepth) && in->depth), in->render_w, in->render_h);
            LOG_FIRST(4, "dlss: no motion / depth of the scene's size this frame (%ux%u vs %ux%u): not upscaled", in->render_w, in->render_h,
                      a.render_w, a.render_h);
            up_valid_ = false;
            return false;
        }
        gpu::nvsl::DlssInputs di;
        di.color = a.scene, di.color_state = a.scene_state;
        di.output = a.output, di.output_state = a.output_state;
        di.depth = in->depth, di.depth_state = in->depth_state;
        if (dlss_z_ && dlss_z_->res && dlss_z_->w == a.render_w && dlss_z_->h == a.render_h)  // the scene's own depth buffer
            di.depth = dlss_z_->res.Get(), di.depth_state = uint32_t(dlss_z_->state);
        di.motion = in->motion, di.motion_state = in->motion_state;
        static const bool bias_on = [] { const char* e = std::getenv("PON_DLSS_BIAS"); return !(e && *e == '0'); }();
        if (bias_on && (in->valid & UpscaleInputs::kReactive) && in->reactive) di.bias = in->reactive, di.bias_state = in->reactive_state;
        di.render_w = a.render_w, di.render_h = a.render_h, di.out_w = a.output_w, di.out_h = a.output_h;
        if (!gpu::nvsl::DlssEvaluate(a.cl, dm, di)) {
            up_valid_ = false;
            return false;
        }
        // the next frame's sub-pixel offset: Halton(2,3) over 8 x (output / render)^2 phases (DLSS programming guide)
        static const int jmode = [] { const char* e = std::getenv("PON_DLSS_JITTER"); return e && *e ? std::atoi(e) : 1; }();
        if (jmode) {
            const float r = float(a.output_w) / float(std::max(1u, a.render_w));
            const uint32_t phases = std::max(8u, uint32_t(std::ceil(8.0f * r * r)));
            float jx = 0, jy = 0;
            gpu::nvsl::Halton(1 + (dlss_sr_jitter_n_++ % phases), jx, jy);
            gpu::SetUpscaleJitter(jx * float(jmode), jy * float(jmode));
            dlss_jitter_on_ = true;
        }
        dlss_ran_ = true;
        if (up_kind_ != kind || up_w_ != a.output_w || up_h_ != a.output_h) {
            uint32_t ow = 0, oh = 0;
            const bool opt = gpu::nvsl::DlssRenderSize(dm, a.output_w, a.output_h, ow, oh);
            LOGR("dlss: %s %ux%u -> %ux%u through the HUD hook (SDK optimal render size %ux%u%s), bias mask %s", dm == 1 ? "DLAA" : "Super Resolution",
                 a.render_w, a.render_h, a.output_w, a.output_h, ow, oh, opt ? "" : " unknown", di.bias ? "on" : "off");
        }
        up_valid_ = true, up_kind_ = kind, up_w_ = a.output_w, up_h_ = a.output_h;
        return true;
    }
    if (app::FsrMode() >= 0 && fsr_ && fsr_->Upscaling()) {
        if (!fsr_scene_) return false;
        fsr::Backend::Image up;
        const bool ok = fsr_->Upscale(a.cl, a.output_w, a.output_h, up);
        if (!ok || !up.res) return false;
        D3D12_RESOURCE_STATES os = D3D12_RESOURCE_STATES(a.output_state);
        Transition(up.res, *up.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(a.output, os, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyResource(a.output, up.res);
        Transition(a.output, os, D3D12_RESOURCE_STATES(a.output_state));
        Transition(up.res, *up.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        fsr_hudless_src_ = up;  // FSR frame generation's hud-less picture
        fsr_upscaled_++;
        if (up_kind_ != kind || up_w_ != a.output_w || up_h_ != a.output_h)
            LOGR("fsr: upscaling %ux%u -> %ux%u through the HUD hook (HUD composited by the split at output size)", a.render_w, a.render_h,
                 a.output_w, a.output_h);
        up_valid_ = true, up_kind_ = kind, up_w_ = a.output_w, up_h_ = a.output_h;
        return true;
    }
    return false;
}

bool D3D12Backend::EnsureDlssTextures(uint32_t rw, uint32_t rh) {
    if (!dlss_rtv_) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 2;
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dlss_rtv_)))) return false;
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (!dlss_hudless_ || dlss_hl_w_ != bb_w_ || dlss_hl_h_ != bb_h_) {
        if (dlss_hudless_) CurrentFrame().garbage.push_back(dlss_hudless_);
        dlss_hudless_.Reset();
        D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, bb_w_, bb_h_);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{kBgra, {0, 0, 0, 1}};
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                 IID_PPV_ARGS(&dlss_hudless_))))
            return false;
        dlss_hudless_->SetName(L"dlss hudless");
        dlss_hudless_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
        dev_->CreateRenderTargetView(dlss_hudless_.Get(), nullptr, Cpu(dlss_rtv_.Get(), 0, rtv_inc_));
        dlss_hl_w_ = bb_w_;
        dlss_hl_h_ = bb_h_;
    }
    if (!dlss_zero_mv_ || dlss_mv_w_ != rw || dlss_mv_h_ != rh) {
        if (dlss_zero_mv_) CurrentFrame().garbage.push_back(dlss_zero_mv_);
        dlss_zero_mv_.Reset();
        D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_R16G16_FLOAT, rw, rh);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{DXGI_FORMAT_R16G16_FLOAT, {0, 0, 0, 0}};
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                 IID_PPV_ARGS(&dlss_zero_mv_))))
            return false;
        dlss_zero_mv_->SetName(L"dlss zero motion");
        D3D12_CPU_DESCRIPTOR_HANDLE h = Cpu(dlss_rtv_.Get(), 1, rtv_inc_);
        dev_->CreateRenderTargetView(dlss_zero_mv_.Get(), nullptr, h);
        const float zero[4] = {0, 0, 0, 0};
        cl_->ClearRenderTargetView(h, zero, 0, nullptr);
        dlss_zero_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
        Transition(dlss_zero_mv_.Get(), dlss_zero_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        dlss_mv_w_ = rw;
        dlss_mv_h_ = rh;
    }
    return true;
}

void D3D12Backend::DlssScene(Target& t, const Surface& zs, uint32_t parts) {
    if (!sl_on_) return;
    const uint32_t up = (parts & 1) ? app::DlssMode() : 0;
    const bool fg = (parts & 2) && DlssFgFrame();
    if (!fg && !up) return;
    Target* z = FindTarget(zs, true);
    if (!z || !z->depth || z->w != t.w || z->h != t.h) {
        LOG_FIRST(4, "dlss: no usable depth buffer for the scene (%s)", z ? "size differs" : "not found");
        return;
    }
    if (!EnsureDlssTextures(t.w, t.h)) {
        LOG_FIRST(2, "dlss: out of memory for its textures");
        return;
    }
    dlss_z_ = z;  // LOCAL (PON) agent/int: the hook's DLSS uses the real depth buffer, as DLAA did
    // the motion: agent/mv's vectors (upscale_inputs.h: RG16F render pixels, current -> previous, published by SceneMotion
    // just before this call); zero (camera still) when there are none this frame
    const gpu::UpscaleInputs* mvin = gpu::CurrentUpscaleInputs();  // also asks the renderer to make them from now on
    const bool have_mv = mvin && (mvin->valid & gpu::UpscaleInputs::kMotion) && mvin->motion && mvin->render_w == t.w &&
                         mvin->render_h == t.h;
    ID3D12Resource* motion = have_mv ? mvin->motion : dlss_zero_mv_.Get();
    uint32_t motion_state = have_mv ? mvin->motion_state : dlss_zero_state_;
    dlss_have_mv_ = have_mv;
    if (have_mv) LOG_FIRST(1, "dlss: motion vectors from agent/mv in use (%ux%u)", t.w, t.h);
    gpu::nvsl::Camera cam;
    cam.render_w = t.w;
    cam.render_h = t.h;
    // vectors in render pixels; the matrices stay identity (mv: guest clip space, not standard NDC, research/mv_status.md)
    cam.mvec_scale_x = (have_mv ? mvin->motion_scale_x : 1.0f) / float(t.w);
    cam.mvec_scale_y = (have_mv ? mvin->motion_scale_y : 1.0f) / float(t.h);
    if (have_mv) cam.jitter_x = mvin->jitter_x, cam.jitter_y = mvin->jitter_y;
    cam.depth_inverted = true;  // g_reversed_depth: 1 near, 0 far
    cam.reset = dlss_scene_frames_ == 0 || (mvin && mvin->reset);
    if (!gpu::nvsl::ConstantsSet()) gpu::nvsl::SetConstants(cam);  // once a frame (parts 1 and 2 may come separately)
    // LOCAL (PON) agent/int: DLAA and DLSS Super Resolution now run in agent/hud's hook at Present (RunUpscaler), on the
    // finished scene without the HUD; DlssUpscale (DLAA in place before the post effects) is no longer called
    if (fg) {
        // the hud-less picture: the scene placed in the back buffer exactly as BlitFrame will place the whole frame
        Transition(dlss_hudless_.Get(), dlss_hudless_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(dlss_rtv_.Get(), 0, rtv_inc_);
        Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        float black[4] = {0, 0, 0, 1};
        cl_->ClearRenderTargetView(rh, black, 0, nullptr);
        cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
        BlitFrame(t);
        Transition(dlss_hudless_.Get(), dlss_hudless_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        bound_rt_ = bound_ds_ = nullptr;
        binds_ = {};
        const bool wide = app::Widescreen();
        const float aspect = wide ? ::etm_present_aspect() : 4.0f / 3.0f;
        const float vw = std::min(float(bb_w_), float(bb_h_) * aspect), vh = vw / aspect;
        gpu::nvsl::FgTags tags;
        tags.depth = z->res.Get();
        tags.depth_state = z->state;
        tags.motion = motion;
        tags.motion_state = motion_state;
        tags.hudless = dlss_hudless_.Get();
        tags.hudless_state = dlss_hudless_state_;
        tags.render[2] = t.w;
        tags.render[3] = t.h;
        tags.output[0] = uint32_t(std::lround((float(bb_w_) - vw) / 2));
        tags.output[1] = uint32_t(std::lround((float(bb_h_) - vh) / 2));
        tags.output[2] = std::min(bb_w_ - tags.output[0], uint32_t(std::lround(vw)));
        tags.output[3] = std::min(bb_h_ - tags.output[1], uint32_t(std::lround(vh)));
        tags.subrect = tags.output[2] != bb_w_ || tags.output[3] != bb_h_;
        gpu::nvsl::TagFg(cl_.Get(), tags);
        if (dlss_scene_frames_ == 0)
            LOGR("dlss: first frame generation inputs: scene %ux%u, depth %ux%u, back buffer %ux%u, picture at %u,%u %ux%u%s",
                 t.w, t.h, z->w, z->h, bb_w_, bb_h_, tags.output[0], tags.output[1], tags.output[2], tags.output[3],
                 tags.subrect ? " (subrect)" : "");
        dlss_scene_ = true;
    }
    dlss_scene_frames_++;
    Begin();  // Streamline recorded its own copies on the list (state tracking is the host's: ProgrammingGuide 2.2.2)
}

void D3D12Backend::DlssUpscale(Target& t, Target* z) {
    // DLAA (same size in and out). Without real motion vectors it would smear on every camera turn: it waits for
    // agent/mv's vectors (PON_DLSS_FORCE=1 runs it anyway, for tests)
    static const bool force = [] { const char* e = std::getenv("PON_DLSS_FORCE"); return e && *e == '1'; }();
    if (!force && !dlss_have_mv_) {
        LOG_FIRST(1, "dlss: DLAA chosen but no motion vectors this frame (agent/mv): not run");
        return;
    }
    LOG_FIRST(1, "dlss: DLAA running at %ux%u", t.w, t.h);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (!dlss_out_ || dlss_out_w_ != t.w || dlss_out_h_ != t.h) {
        if (dlss_out_) CurrentFrame().garbage.push_back(dlss_out_);
        dlss_out_.Reset();
        D3D12_RESOURCE_DESC td = Texture2DDesc(t.fmt, t.w, t.h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                 nullptr, IID_PPV_ARGS(&dlss_out_)))) {
            LOG_FIRST(2, "dlss: no output texture (%u)", unsigned(t.fmt));
            return;
        }
        dlss_out_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        dlss_out_w_ = t.w;
        dlss_out_h_ = t.h;
    }
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dlss_out_.Get(), dlss_out_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    gpu::nvsl::DlssInputs in;
    in.color = t.res.Get();
    in.color_state = t.state;
    in.output = dlss_out_.Get();
    in.output_state = dlss_out_state_;
    in.depth = z->res.Get();
    in.depth_state = z->state;
    const gpu::UpscaleInputs* mvin = dlss_have_mv_ ? gpu::CurrentUpscaleInputs() : nullptr;
    in.motion = mvin ? mvin->motion : dlss_zero_mv_.Get();
    in.motion_state = mvin ? mvin->motion_state : dlss_zero_state_;
    in.render_w = in.out_w = t.w;
    in.render_h = in.out_h = t.h;
    if (!gpu::nvsl::DlssEvaluate(cl_.Get(), 1, in)) return;
    // the next frame's sub-pixel offset (Halton 2,3; 8 phases for DLAA: DLSS guide, 8 x scale^2). upscale_inputs.h: render
    // pixels, +x right, +y down (the picture moves by it), the same convention DLSS's jitterOffset takes; PON_DLSS_JITTER=0
    // turns it off, PON_DLSS_JITTER=-1 flips the sign (checks)
    static const int jmode = [] { const char* e = std::getenv("PON_DLSS_JITTER"); return e && *e ? std::atoi(e) : 1; }();
    if (jmode) {
        float jx = 0, jy = 0;
        gpu::nvsl::Halton(1 + (dlss_jitter_n_++ % 8), jx, jy);
        gpu::SetUpscaleJitter(jx * float(jmode), jy * float(jmode));
        dlss_jitter_on_ = true;
    }
    dlss_ran_ = true;
    Transition(dlss_out_.Get(), dlss_out_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(t.res.Get(), dlss_out_.Get());
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

void D3D12Backend::DlssPresent() {
    if (!sl_on_) return;
    if (DlssFgFrame() || app::DlssMode()) gpu::CurrentUpscaleInputs();  // asks the renderer for motion vectors (upscale_inputs.cpp)
    if (!dlss_ran_ && dlss_jitter_on_) {  // no DLAA this present (film, menu, no vectors): the next scene is not jittered
        gpu::SetUpscaleJitter(0, 0);
        dlss_jitter_on_ = false;
    }
    dlss_ran_ = false;
    if (sl_fg_swap_) {
        const bool on = DlssFgFrame() && dlss_scene_ && !gpu::nvsl::Quitting();  // LOCAL (PON): off before the window goes
        if (!dlss_scene_) gpu::nvsl::ClearFgTags();
        // the reason DLSS-G stays off out of a film: no tagged 3D scene (no glow composite: menus, loads, some close-ups)
        const bool held = DlssFgFrame() && !dlss_scene_;
        if (held && ++dlss_noscene_ == 15) LOGR("dlss: frame generation held off: no 3D scene to tag (menu, load or close-up)");
        if (!held && dlss_noscene_ >= 15) LOGR("dlss: frame generation has a scene again after %u presents", dlss_noscene_);
        if (!held) dlss_noscene_ = 0;
        const uint32_t kind = app::Get().fg_kind;
        gpu::nvsl::SetFg(on ? (kind == 7 ? 4 : kind) : 0, kind == 7);
    }
    if (!gpu::nvsl::ConstantsSet()) {  // a frame without a 3D scene still gets its constants (no motion, reset)
        gpu::nvsl::Camera cam;
        cam.render_w = bb_w_;
        cam.render_h = bb_h_;
        // LOCAL (PON) agent/flicker: a redraw of the same tick (no evaluate, the last upscale shown again) is no cut: no reset,
        // the history goes on. It reset on every other present at 60 fps over 30 Hz ticks, so every evaluate was a reset and
        // DLSS never accumulated (research/log_flicker.md finding 14). Cuts, loads and new sizes still reset (mvin->reset,
        // up_valid_). PON_DLSS_REDRAW_RESET=1: the old reset.
        static const bool redraw_reset = [] {
            const char* e = std::getenv("PON_DLSS_REDRAW_RESET");
            const bool r = e && *e == '1';
            LOGR("dlss: redraw presents %s (PON_DLSS_REDRAW_RESET=%s)", r ? "RESET the history (old)" : "keep the history", e ? e : "unset");
            return r;
        }();
        const bool keep = dlss_redraw_ && !redraw_reset;
        cam.reset = !keep;
        gpu::nvsl::SetConstants(cam);
        if (!keep) dlss_scene_frames_ = 0;
    }
    dlss_scene_ = false;
    dlss_redraw_ = false;  // LOCAL (PON) agent/flicker
}

void D3D12Backend::Present(const Surface& front) {
    gpu::g_scene_faults[0]++;  // LOCAL (PON) agent/flicker
    PerfScope perf_present{g_perf.present};
    const auto pace_t = app::pace::Clock::now();  // LOCAL (ETM): pace line
    // LOCAL (PON) agent/hud: the HUD layer goes back onto the scene (or over the upscaled scene, which is then shown)
    Target* hud_shown = HudPresent(front);
    // LOCAL (PON) agent/flicker: every frame of a scene check: which buffer is shown and how much was drawn for it
    static const bool frame_log = std::getenv("PON_RIM_LOG") != nullptr;
    if (frame_log) LOGR("rim frame: present %llu front %08X draws %u", (unsigned long long)presents_, front.data, rim_draws_);
    rim_draws_ = 0;
    // LOCAL (PON) diagnosis: PON_BURST=N makes each PON_CAPTURE_AT time save N presents in a row instead of one frame
    static const int burst_len = [] { const char* v = std::getenv("PON_BURST"); return v ? std::atoi(v) : 0; }();
    static std::filesystem::path burst_dir;
    static int burst_i = 0;
    // LOCAL (PON) agent/flicker: PON_BURST_SHOWN=2: only the shown picture, at half size, numbered through the whole run (scene checks)
    static const bool burst_half = [] { const char* v = std::getenv("PON_BURST_SHOWN"); return v && *v == '2'; }();
    if (burst_len && g_capture.exchange(false) && CaptureOn()) {
        const auto cap_t = std::chrono::steady_clock::now();
        StartCapture(cap_);
        fclose(cap_.file);
        LOGI("burst: folder made in %.1f ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cap_t).count());
        cap_.file = nullptr;
        burst_dir = cap_.dir;
        if (!burst_half) burst_i = 0;
        g_burst = burst_len;
    }
    char burst_shown[16] = {};  // LOCAL (PON) agent/flicker: PON_BURST_SHOWN=1 also saves the back buffer as shown (upscaled) as sNNN.bmp
    static const bool burst_bb = std::getenv("PON_BURST_SHOWN") != nullptr;
    if (g_burst > 0) {
        if (Target* bt = EnsureTarget(front, false)) {
            Resolve(*bt);
            char name[16];
            snprintf(name, sizeof(name), "%03d", burst_i++);
            if (burst_bb) snprintf(burst_shown, sizeof(burst_shown), "s%s", name);
            cap_.dir = burst_dir;
            if (!burst_half) CapSave(*bt, name);
            LOGI("burst %s: present %llu front %08X %ux%u", name, (unsigned long long)presents_, bt->data, bt->gw, bt->gh);
        }
        g_burst--;
    }
    bool cap_shown = false;  // LOCAL (PON): the capture also saves the picture as shown, overlays (ImGui) on it
    if (cap_.file) {
        FinishCapture(front);
        cap_shown = true;
    } else if (g_capture.exchange(false) && CaptureOn()) {
        StartCapture(cap_);
    }
    ResizeSwap();
    DlssSwapCheck();  // LOCAL (PON)
    if (swap_lost_) return;  // LOCAL (PON): the threaded renderer sees Lost() and gives way
    Target* t = EnsureTarget(front, false);
    // LOCAL (PON) agent/pso: the surfaces shown lately are the title's frame buffers (MainFrameDraw)
    if (t && !t->depth && t->data != frame_data_[0]) {
        bool known = false;
        for (uint32_t d : frame_data_) known |= d == t->data;
        if (!known) {
            std::memmove(frame_data_ + 1, frame_data_, sizeof(frame_data_) - sizeof(frame_data_[0]));
            frame_data_[0] = t->data;
        }
    }
    if (async_skipped_ != async_logged_ && presents_ % 300 == 0) {
        async_logged_ = async_skipped_;
        LOGI("pso async: %llu draws skipped so far, %llu pipelines and shaders from the workers, longest wait %.1f ms",
             (unsigned long long)async_skipped_, (unsigned long long)async_made_, async_wait_max_ms_);
    }
    if (t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    if (t) Resolve(*t);
    if (t && !t->depth) {
        if (const char* art = app::ArtTick(uint32_t(std::lround(t->h * ::etm_present_aspect())), t->h)) {  // LOCAL (PON): launcher art, the frame as the game drew it
            ComPtr<ID3D12Resource> down = Shrink(t->res.Get(), t->state, t->fmt, t->w, t->h, {.mul = t->range});
            std::vector<uint8_t> px;
            if (down && ReadBack(down.Get(), t->w, t->h, px)) WriteArtJpeg(art, std::move(px), t->w, t->h, uint32_t(std::lround(t->h * ::etm_present_aspect())));
        }
    }
    if (ramp_dirty_) UploadGammaRamp();
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    ObjMvReplay();  // LOCAL (PON): when neither PostEffects nor SceneMotion ran this frame
    ObjMvGpuTimes();  // LOCAL (PON): PON_OBJMV_GPUTIME
    Target* shown = hud_shown && t ? hud_shown : t;  // LOCAL (PON) agent/hud
    // LOCAL (PON) agent/int: DLSS-G's hud-less picture from agent/hud (the upscaled scene without the HUD, output size) in
    // place of the render-size scene DlssScene placed there, same place in the back buffer
    if (hud_shown && dlss_scene_ && sl_fg_swap_ && dlss_hudless_ && hud_less_ && mv_real_ && (mv_in_.valid & UpscaleInputs::kHudless)) {
        Transition(dlss_hudless_.Get(), dlss_hudless_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(dlss_rtv_.Get(), 0, rtv_inc_);
        float black[4] = {0, 0, 0, 1};
        cl_->ClearRenderTargetView(rh, black, 0, nullptr);
        cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
        fsr_blit_src_ = hud_less_.Get(), fsr_blit_fmt_ = hud_less_fmt_, fsr_blit_state_ = &hud_less_state_;
        BlitFrame(*shown);
        fsr_blit_src_ = nullptr;
        Transition(dlss_hudless_.Get(), dlss_hudless_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(hud_less_.Get(), hud_less_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        bound_rt_ = bound_ds_ = nullptr;
        binds_ = {};
        LOG_FIRST(1, "dlss: frame generation hud-less picture from the HUD split (upscaled, %ux%u)", hud_pm_w_, hud_pm_h_);
    }
    // LOCAL (PON) agent/cutcomposite: a cutscene's first picture after a load is the level before the scene has set itself up (15:0: the
    // corridor without anybody in it, for one picture). It is drawn but not shown: the black before it stays one picture longer.
    // PON_CUT_FIRST=0: shown as before
    static const bool cut_first = [] { const char* v = std::getenv("PON_CUT_FIRST"); return !(v && *v == '0'); }();
    const bool hold_first = cut_first && mv_scene_done_ && scene_gap_ >= 15 && app::CutsceneActive();
    if (hold_first)
        LOGR("cutscene: first picture held back at present %llu (after %u presents without a scene)", (unsigned long long)presents_, scene_gap_);
    scene_gap_ = mv_scene_done_ ? 0 : scene_gap_ + 1;
    const bool generated = FrameGenFrame(shown);  // LOCAL (ETM): frame generation shows the picture, from its own thread
    if (!generated) {
        uint32_t bi = swap_->GetCurrentBackBufferIndex();
        FsrBeforeDraw(shown);  // LOCAL (PON): FSR upscaling, the HUD put back on it
        DrawFrame(shown, bi);
        FsrFrameGen(shown, bi);  // LOCAL (PON)
        if (burst_shown[0] && !hold_first) {  // LOCAL (PON) agent/flicker
            D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_PRESENT;
            Transition(bb_[bi].Get(), st, D3D12_RESOURCE_STATE_COPY_SOURCE);
            std::vector<uint8_t> px;
            if (ReadBack(bb_[bi].Get(), bb_w_, bb_h_, px)) {
                if (burst_half && px.size() >= size_t(bb_w_) * bb_h_ * 4) {
                    const uint32_t hw = bb_w_ / 2, hh = bb_h_ / 2;
                    std::vector<uint8_t> half(size_t(hw) * hh * 4);
                    for (uint32_t y = 0; y < hh; y++) {
                        const uint8_t* s = &px[size_t(y) * 2 * bb_w_ * 4];
                        const uint8_t* s2 = s + size_t(bb_w_) * 4;
                        uint8_t* o = &half[size_t(y) * hw * 4];
                        for (uint32_t x = 0; x < hw * 4; x++) { const uint32_t i = (x / 4) * 8 + x % 4; o[x] = uint8_t((s[i] + s[i + 4] + s2[i] + s2[i + 4] + 2) / 4); }
                    }
                    WriteBmp(cap_, burst_shown, half, hw, hh);
                } else WriteBmp(cap_, burst_shown, px, bb_w_, bb_h_);
            }
            Transition(bb_[bi].Get(), st, D3D12_RESOURCE_STATE_PRESENT);
        }
        if (cap_shown) {  // LOCAL (PON): shown.bmp, the back buffer with the overlays
            D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_PRESENT;
            Transition(bb_[bi].Get(), st, D3D12_RESOURCE_STATE_COPY_SOURCE);
            std::vector<uint8_t> px;
            if (ReadBack(bb_[bi].Get(), bb_w_, bb_h_, px)) WriteBmp(cap_, "shown", px, bb_w_, bb_h_);
            Transition(bb_[bi].Get(), st, D3D12_RESOURCE_STATE_PRESENT);
        }
        DlssPresent();  // LOCAL (PON): DLSS-G options and constants for this frame, before its present
        Submit(false);
    }
    present_fence_[presents_ % (kFrames + 1)].store(fence_value_);
    DeliverReports();
    bool vsync = app::Get().vsync && !app::g_skip_turbo.load();  // LOCAL (PON) agent/skip
    auto perf_swap = PerfClock::now();
    if (!generated) {
        // LOCAL (PON): under DLSS-G its pacer presents; vsync only where its build supports it (DLSS-G guide 22)
        if (gpu::nvsl::FgMultiplier() && !gpu::nvsl::FgVsyncOk()) vsync = false;
        gpu::nvsl::RenderSubmitEnd();
        // LOCAL (PON) agent/int: window closing and DLSS-G already presented off: no more presents through Streamline until the
        // window is gone (its pacer crashed in _nvngx.dll after Exit when presents went on, run 20261223_081244_int_fgcycle4)
        if (gpu::nvsl::QuitHold()) {
            gpu::nvsl::QuitHeld();
        } else if (hold_first) {  // LOCAL (PON) agent/cutcomposite: not shown
        } else if (FilmPace()) {  // LOCAL (PON) cutscene: films: each picture shown for an equal time (FilmPace)
            gpu::nvsl::PresentStart();
            const auto pl_t = PerfClock::now();  // LOCAL (PON) agent/pace60
            swap_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
            gpu::nvsl::PresentEnd();
            if (app::PaceLogOn()) {  // LOCAL (PON) agent/pace60: PON_PACELOG, time in Present and DXGI's counts (0 when it has none)
                DXGI_FRAME_STATISTICS fs{};
                const bool ok = SUCCEEDED(swap_->GetFrameStatistics(&fs));
                app::PaceLogPresent((long long)std::chrono::duration_cast<std::chrono::microseconds>(PerfClock::now() - pl_t).count(),
                                    ok ? fs.PresentCount : 0, ok ? fs.PresentRefreshCount : 0, (vsync ? 1u : 0u) | (ok ? 2u : 0u));
            }
        }
        app::g_frames_shown.fetch_add(1, std::memory_order_relaxed);  // LOCAL (ETM)
    }
    g_perf.swap += PerfMs(perf_swap);
    if (diag::Perf()) {  // LOCAL (ETM)
        app::pace::Max(app::pace::swap_max, app::pace::Us(perf_swap));
        app::pace::Max(app::pace::present_max, app::pace::Us(pace_t));
    }

    if (fsr_) {  // LOCAL (PON): the next frame's jitter (agent/mv applies it as a viewport offset to the 3D scene)
        fsr_->EndFrame();
        fsr_scene_ = false;
        fsr_blit_src_ = nullptr;
    }
    film_new_ = false;  // LOCAL (PON) cutscene: FilmPace (frame generation presents skip it)
    presents_++;
    presents_seen_.store(presents_);
    if (!generated) gpu::nvsl::QuitPresented();  // LOCAL (PON)
    gpu::nvsl::Poll();  // LOCAL (PON): DLSS-G and Reflex figures every 5 s
    PublishUpscaleInputs(nullptr);  // LOCAL (PON): the inputs were this present's only
    UpscaleJitter(jit_x_, jit_y_);  // LOCAL (PON): for the next frame's scene
    jit_layer_n_ = 0;  // LOCAL (PON) agent/flicker
    mv_scene_done_ = false;
    dlss_z_ = nullptr;  // LOCAL (PON) agent/int
    // LOCAL (PON) agent/hud: the next frame's split, decided between frames
    mv_real_ = false;
    hud_cleared_ = hud_merged_ = hud_ref_on_ = hud_snapped_ = hud_copied_ = false;
    hud_copy_rt_ = 0;
    hud_final_bad_ = nullptr;
    hud_bad_draw_.clear();
    hud_frame_draws_ = hud_frame_merges_ = 0;
    flk_draw_ = 0;  // LOCAL (PON) agent/flicker
    {
        const bool on = HudSplit();
        if (on != hud_on_) LOGR("hud split: %s at present %llu", on ? "ON" : "off", (unsigned long long)presents_);
        hud_on_ = on;
        static const bool proof = [] { const char* v = std::getenv("PON_HUDPROOF"); return v && *v && *v != '0'; }();
        hud_proof_ = proof;
    }
    lights_.clear();  // LOCAL (PON)
    light_have_m_ = false;
    ObjMvPresent();  // LOCAL (PON)
    frame_++;
    ReleaseOldTextures();
    gt_.Presented(fence_.Get(), [](const char*, double med, double p90, double mx, double mean, size_t n, uint64_t dropped) {  // LOCAL (PON, agent perf)
        LOGI("gputime: %zu frames, median %.3f ms, p90 %.3f, max %.3f, mean %.3f (our queue only), %llu dropped", n, med, p90, mx, mean,
             (unsigned long long)dropped);
    });
    ResetFrame();
    CountFps();
    if (diag::Perf()) LogPerf();
    LogDebugMessages();  // LOCAL (ETM): the debug queue drops new messages once full
    ApplySettings();
}

// the slot is not reused before the caller's wait: the title runs at most one present ahead
void D3D12Backend::WaitGpuFrame(uint64_t n) {
    uint64_t fence = present_fence_[n % (kFrames + 1)].load();
    if (fence > fence_->GetCompletedValue()) fence_->SetEventOnCompletion(fence, nullptr);
}

void D3D12Backend::ApplySettings() {
    if (texturedumper::Update()) ReleasePackTextures();
    UpscalerSettings();  // LOCAL (PON) agent/int
    float want = app::RenderScale(guest_h_);
    const float factor = UpscaleFactor();
    want *= factor;  // LOCAL (PON) agent/int: DLSS / FSR draw the scene smaller
    up_factor_ = factor;  // takes effect with the rescale below (same present)
    bool remake = ext_ && ext_->Settings();
    if (std::fabs(want - scale_) > 1e-4f || remake) {
        Flush();
        LOGI("d3d12: render scale %.3f -> %.3f, window %ux%u, %zu targets %s", scale_, want, bb_w_, bb_h_, targets_.size(),
             remake || std::getenv("PON_RESCALE") ? "dropped or rescaled (PON_RESCALE)" : "rescaled");  // LOCAL (PON)
        scale_ = want;
        // PON_RESCALE=0 (testing only): the old way, every target dropped
        static const bool rescale = [] { const char* e = std::getenv("PON_RESCALE"); return !e || e[0] != '0'; }();
        if (remake || !rescale) {
            for (auto& [key, tg] : targets_) {
                (tg.depth ? free_dsv_ : free_rtv_).push_back(tg.view);
                if (tg.drawn && !tg.depth) lost_targets_[tg.data] = presents_;
            }
            targets_.clear();
        } else {
            RescaleTargets();  // LOCAL (PON): dropped targets came back empty (black), see RescaleTargets
        }
        if (ext_) ext_->Reset(*this);
        bound_rt_ = bound_ds_ = nullptr;
    }
}

// LOCAL (PON): a render scale change (Alt+Enter, F11, a resized or maximised window) used to drop every target. The new ones
// started empty and their guest memory matched (no upload), so whatever the title had drawn into a target once and kept
// reading (the front buffer between film pictures, a scene the title only draws again on an event) turned black and stayed
// so; with a glow drawn each frame over it the screen showed only the glow, flickering between the buffers. Now each target
// is made again at the new scale with its picture: colour scaled across by a linear blit, depth by the depth copy pass
// (stencil starts at 0). The view slot, guest data and dirty tracking stay as they were.
void D3D12Backend::RescaleTargets() {
    ID3D12PipelineState* depth_pso = nullptr;
    size_t kept = 0, failed = 0;
    for (auto it = targets_.begin(); it != targets_.end();) {
        Target& t = it->second;
        Target n;
        n.depth = t.depth;
        n.gw = t.gw;
        n.gh = t.gh;
        n.fmt = t.fmt;
        Surface s{};
        s.data = t.data;
        s.format = t.surface_format;
        if (!CreateTargetResource(n, s)) {
            failed++;
            (t.depth ? free_dsv_ : free_rtv_).push_back(t.view);
            CurrentFrame().garbage.push_back(t.res);
            if (t.fb) CurrentFrame().garbage.push_back(t.fb);
            it = targets_.erase(it);
            continue;
        }
        bool copied = false;
        if (t.depth) {
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = kDepthFormat;
            dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), t.view, dsv_inc_);
            dev_->CreateDepthStencilView(n.res.Get(), &dv, dh);
            cl_->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, kDepthFar, 0, 0, nullptr);
            if (!depth_pso) depth_pso = EnsureDepthCopyPipeline();
            if (depth_pso) {
                n.view = t.view;
                DrawDepthCopy(t, n, depth_pso);
                copied = true;
            }
        } else {
            D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), t.view, rtv_inc_);
            dev_->CreateRenderTargetView(n.res.Get(), nullptr, rh);
            Resolve(t);
            Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(n.res.Get(), n.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            SetBlitTarget(rh, n.w, n.h);
            float uv[4] = {0, 0, 1, 1};
            Blit(t.res.Get(), t.fmt, uv, {.alpha = true, .rtv = t.fmt});
            copied = true;
        }
        CurrentFrame().garbage.push_back(t.res);
        if (t.fb) CurrentFrame().garbage.push_back(t.fb);
        t.res = n.res;
        t.state = n.state;
        t.w = n.w;
        t.h = n.h;
        t.fmt = n.fmt;
        t.fb.Reset();
        t.fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
        kept += copied;
        ++it;
    }
    bound_rt_ = bound_ds_ = nullptr;
    LOGI("d3d12: %zu targets rescaled with their pictures, %zu dropped", kept, failed);
}

// the target resolved, then shrunk with o when it is not guest sized BGRA; res null on failure
D3D12Backend::CopySource D3D12Backend::PrepareCopySource(Target& t, const ShrinkOptions& o) {
    Resolve(t);
    CopySource out{t.res.Get(), nullptr};
    if (t.w != t.gw || t.h != t.gh || t.fmt != kBgra) {
        out.down = Shrink(t.res.Get(), t.state, t.fmt, t.gw, t.gh, o);
        out.res = out.down.Get();
    } else {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    return out;
}

// long unused: the title freed it and other data is at this address now
bool D3D12Backend::TargetStale(uint32_t data) const {
    auto it = target_used_.find(data);
    uint64_t used = it == target_used_.end() ? 0 : it->second;
    return frame_ - used > kStaleFrames;
}

// the CPU reads a surface the GPU drew: bring the pixels back
void D3D12Backend::Sync(uint32_t data, uint32_t) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || !it->second.drawn || TargetStale(data)) return;
    if (hud_dirty_ && it->second.data == mv_scene_rt_) HudMerge("a read-back of the scene");  // LOCAL (PON) agent/hud
    PerfScope perf_sync{g_perf.sync};
    g_perf.syncs++;
    if (diag::Perf()) {
        LOG_FIRST(16, "perf: read-back of %08X (%ux%u guest, %ux%u host)", data, it->second.gw, it->second.gh,
                  it->second.w, it->second.h);
    }
    Target& t = it->second;
    // src.down, when there is one, stays alive until ReadBack is done
    CopySource src = PrepareCopySource(t, {});
    if (!src.res) return;
    std::vector<uint8_t> px;
    if (!ReadBack(src.res, t.gw, t.gh, px)) return;
    // color targets are 32 bit linear in guest memory, the pitch rounds to 64 bytes
    uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    t.read = std::move(px);
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

// A NOOVERWRITE lock: the console reads whatever the GPU has finished, so a surface locked every frame gets the newest
// finished copy (a frame or two old) and the CPU never waits on the GPU; one locked now and then still waits in Sync
void D3D12Backend::SyncLate(uint32_t data) {
    if (!DeliverLate(data)) Sync(data, 0);
    RecordLate(data);
}

bool D3D12Backend::DeliverLate(uint32_t data) {
    std::lock_guard lock(late_lock_);
    auto it = late_.find(data);
    if (it == late_.end()) return false;
    Late& l = it->second;
    uint64_t done = fence_->GetCompletedValue();
    uint64_t now = presents_seen_.load();
    int best = -1;
    for (int i = 0; i < kFrames; i++) {
        bool finished = l.fence[i] && l.fence[i] <= done;
        bool recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        bool newest = best < 0 || l.fence[i] > l.fence[best];
        if (finished && recent && newest) best = i;
    }
    if (best < 0) {
        if (diag::Perf()) {
            LOG_FIRST(16, "perf: late %08X nothing finished: done %llu now %llu, slots %llu/%llu %llu/%llu %llu/%llu",
                      data, (unsigned long long)done, (unsigned long long)now, (unsigned long long)l.fence[0],
                      (unsigned long long)l.frame[0], (unsigned long long)l.fence[1], (unsigned long long)l.frame[1],
                      (unsigned long long)l.fence[2], (unsigned long long)l.frame[2]);
        }
        return false;
    }
    if (l.fence[best] > l.delivered) {
        uint8_t* p = nullptr;
        // the last row is not padded to the pitch: a range to the end of the pitch fails to map
        D3D12_RANGE rr{0, size_t(l.row_pitch) * (l.gh - 1) + l.gw * 4};
        if (FAILED(l.rb[best]->Map(0, &rr, reinterpret_cast<void**>(&p)))) return false;
        uint32_t pitch = GuestPitch(l.gw);
        uint8_t* dst = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(dst + size_t(y) * pitch, p + size_t(y) * l.row_pitch, l.gw * 4);
        D3D12_RANGE none{0, 0};
        l.rb[best]->Unmap(0, &none);
        l.delivered = l.fence[best];
    }
    return true;
}

// a slot set for another size: its buffers go with the frame
void D3D12Backend::ResetLate(Late& l, const Target& t) {
    auto& garbage = CurrentFrame().garbage;
    for (auto& r : l.rb) {
        if (r) garbage.push_back(r);
    }
    if (l.down) garbage.push_back(l.down);
    l = Late{};
    l.gw = t.gw;
    l.gh = t.gh;
}

// the target as a guest sized BGRA copy source, shrunk into l.down when it is not one already
ID3D12Resource* D3D12Backend::PrepareLateSource(Target& t, Late& l) {
    ShrinkOptions reuse{.into = l.down.Get(), .into_state = l.down_state};
    CopySource src = PrepareCopySource(t, reuse);
    if (src.down) {
        l.down = src.down;
        l.down_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    return src.res;
}

// src into the readback buffer of the slot, made on first use
void D3D12Backend::RecordLateCopy(Late& l, uint32_t slot, ID3D12Resource* src) {
    D3D12_RESOURCE_DESC rd = src->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    if (!l.rb[slot]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&l.rb[slot])))) {
            return;
        }
    }
    D3D12_TEXTURE_COPY_LOCATION dl{l.rb[slot].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    l.row_pitch = fp.Footprint.RowPitch;
    l.fence[slot] = fence_value_ + 1;  // the next Submit carries it
    l.frame[slot] = presents_;
    l.next = (slot + 1) % kFrames;
}

void D3D12Backend::RecordLate(uint32_t data) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || TargetStale(data)) return;
    if (hud_dirty_ && it->second.data == mv_scene_rt_) HudMerge("a late read-back of the scene");  // LOCAL (PON) agent/hud
    Target& t = it->second;
    PerfScope perf_sync{g_perf.sync};
    g_perf.lates++;
    // what DeliverLate or Sync left in guest memory is no CPU write to upload back
    t.sig = MemSig(t.data, t.bytes);
    t.read.clear();
    std::lock_guard lock(late_lock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh) {
        if (diag::Perf()) LOG_FIRST(16, "perf: late %08X ring reset, %ux%u -> %ux%u", data, l.gw, l.gh, t.gw, t.gh);
        ResetLate(l, t);
    }
    // a copy for a later lock, unless the GPU is a whole ring behind
    uint32_t slot = l.next;
    if (l.fence[slot] > fence_->GetCompletedValue()) return;
    ID3D12Resource* src = PrepareLateSource(t, l);
    if (!src) return;
    RecordLateCopy(l, slot, src);
}

// filters src into a new w x h target, left as a copy source
ComPtr<ID3D12Resource> D3D12Backend::Shrink(ID3D12Resource* src, D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt,
                                            uint32_t w, uint32_t h, const ShrinkOptions& o) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, w, h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = td.Format;
    ComPtr<ID3D12Resource> down = o.into;
    D3D12_RESOURCE_STATES down_state = o.into ? o.into_state : D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_perf.shrinks++;
    if (free_rtv_.empty()) return nullptr;
    if (down) {
        Transition(down.Get(), down_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&down)))) {
        return nullptr;
    }
    // borrows the next free view without taking it, only for this recording
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), free_rtv_.back(), rtv_inc_);
    dev_->CreateRenderTargetView(down.Get(), nullptr, rh);
    Transition(src, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    SetBlitTarget(rh, w, h);
    float uv[4] = {0, 0, 1, 1};
    Blit(src, fmt, uv, {.alpha = true, .taps = o.taps, .mul = o.mul});
    Transition(down.Get(), down_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return down;
}

// a BGRA copy source to the CPU, rows packed; waits for the GPU
bool D3D12Backend::ReadBack(ID3D12Resource* res, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    D3D12_RESOURCE_DESC rd = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    ComPtr<ID3D12Resource> rb;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&rb)))) {
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    Flush();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, reinterpret_cast<void**>(&p));
    out.resize(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; y++) std::memcpy(&out[size_t(y) * w * 4], p + size_t(y) * fp.Footprint.RowPitch, w * 4);
    rb->Unmap(0, nullptr);
    return true;
}

void D3D12Backend::CapSave(const CapImage& img, const char* name) {
    ComPtr<ID3D12Resource> down = Shrink(img.res, *img.state, img.fmt, img.w, img.h, {.mul = img.mul});
    std::vector<uint8_t> px;
    if (down && ReadBack(down.Get(), img.w, img.h, px)) WriteBmp(cap_, name, px, img.w, img.h);
}

void D3D12Backend::CapSave(Target& t, const char* name) {
    DXGI_FORMAT fmt = t.depth ? kDepthRead : t.fmt;
    float mul = t.depth ? 1 : t.range;
    // LOCAL (PON) diagnosis: PON_CAPTURE_FULL=1 saves targets at their host (upscaled) size
    static const bool full = std::getenv("PON_CAPTURE_FULL") != nullptr;
    CapSave({.res = t.res.Get(), .state = &t.state, .fmt = fmt, .w = full ? t.w : t.gw, .h = full ? t.h : t.gh, .mul = mul}, name);
}

// the frame moves to another target: save the one it leaves
void D3D12Backend::CapStep(const Surface& rt) {
    uint32_t d = rt.header ? mem::VirtualFromPhysical(rt.data) : 0;
    // LOCAL (PON) diagnosis: PON_CAPTURE_DRAWS="77,90" also saves the target as it is before those draws
    static const std::string extra = [] { const char* v = std::getenv("PON_CAPTURE_DRAWS"); return v ? "," + std::string(v) + "," : std::string(); }();
    if (d == cap_.rt && cap_.rt && !extra.empty() && extra.find("," + std::to_string(cap_.i) + ",") != std::string::npos) {
        auto it = targets_.find(TargetMapKey(cap_.rt, false));
        if (it != targets_.end()) {
            char name[40];
            snprintf(name, sizeof(name), "%04u_before_%08X", cap_.i, cap_.rt);
            CapSave(it->second, name);
        }
    }
    if (d == cap_.rt) return;
    auto it = targets_.find(TargetMapKey(cap_.rt, false));
    if (cap_.rt && it != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X", cap_.i, cap_.rt);
        CapSave(it->second, name);
    }
    auto z = targets_.find(TargetMapKey(cap_.rt, true));
    if (cap_.rt && z != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X_z", cap_.i, cap_.rt);
        CapSave(z->second, name);
    }
    cap_.rt = d;
}

void D3D12Backend::Capture(Target& t, const char* tag, float mul) {
    if (!cap_.file) return;
    char name[32];
    snprintf(name, sizeof(name), "%04u_%s_%08X", cap_.i, tag, t.data);
    CapSave({.res = t.res.Get(), .state = &t.state, .fmt = t.fmt, .w = t.gw, .h = t.gh, .mul = mul}, name);
}

void D3D12Backend::SetGamma(const uint8_t* ramp) {
    std::memcpy(ramp_, ramp, sizeof(ramp_));
    ramp_dirty_ = true;
}

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<D3D12Backend>(); }

}  // namespace gpu
