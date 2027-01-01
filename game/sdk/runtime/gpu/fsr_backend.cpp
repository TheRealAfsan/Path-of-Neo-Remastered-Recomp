// LOCAL (PON): AMD FidelityFX (FSR) upscaling + frame generation, see fsr_backend.h and research/fsr_status.md
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "core/log.h"
#include "gpu/fsr_backend.h"
#include "gpu/streamline.h"  // LOCAL (PON) agent/int: DLSS-G support for the fallback
#include "gpu/upscale_inputs.h"

#if PON_HAVE_FFX
#include "api/include/dx12/ffx_api_dx12.h"
#include "api/include/ffx_api.h"
#include "framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "upscalers/include/ffx_upscale.h"
#endif

using Microsoft::WRL::ComPtr;

// The jitter (FSR's sequence, gpu::SetUpscaleJitter) is applied by agent/mv's code as a sub-pixel viewport offset on the
// 3D scene's draws only; its motion vectors are made from unjittered matrices, as FSR wants.

namespace gpu::fsr {


// LOCAL (PON) agent/int: one settings scheme for DLSS and FSR (app/settings.cpp): upscaler 6..9 = FSR native AA / quality /
// balanced / performance, frame_generation_mode "fsr" (fg_kind 8), fsr_sharpness. The PON_FSR_* test switches are read
// there too. A DLSS frame generation choice on a card without DLSS-G uses FSR frame generation instead (our own
// optical-flow frame generation is only the last fallback). Read live from the settings (the H menu switches them while
// playing): d3d12.cpp DlssSwapCheck wraps / unwraps FSR's swap chain proxy when frame generation is switched.
const Config& Settings() {
    static Config c;
    static std::atomic<uint32_t> logged{~0u};
    const int m = app::FsrMode();
    c.upscale = m < 0 ? Upscale::Off : Upscale(m);
    const bool dlss_fallback = app::DlssFgKind() && !gpu::nvsl::Supported().dlssg;
    c.framegen = app::Get().frame_generation && (app::FsrFgKind() || dlss_fallback);
    c.sharpness = std::min(app::Get().fsr_sharpness, 100u) / 100.0f;
    static const bool debug_lines = std::getenv("PON_FSR_DEBUG") != nullptr;  // LOCAL (PON) agent/perflow: getenv per call showed in the profile (called many times a frame)
    c.debug_lines = debug_lines;
    const uint32_t key = uint32_t(m + 1) | (c.framegen ? 16u : 0u) | (app::Get().fsr_sharpness << 8);
    if (logged.exchange(key) != key)
        LOGR("fsr: upscaler mode %d, FSR frame generation %s%s, sharpness %.2f", int(c.upscale), c.framegen ? "chosen" : "no",
             dlss_fallback && c.framegen ? " (DLSS-G not on this card: FSR instead)" : "", c.sharpness);
    return c;
}

bool Wanted() { return Settings().upscale != Upscale::Off || Settings().framegen; }

float RenderScaleFactor() {
    switch (Settings().upscale) {
    case Upscale::Quality: return 1.0f / 1.5f;
    case Upscale::Balanced: return 1.0f / 1.7f;
    case Upscale::Performance: return 0.5f;
    default: return 1.0f;
    }
}

void SaveSettings(void*) {}  // LOCAL (PON) agent/int: app/settings.cpp writes the keys itself now

#if PON_HAVE_FFX
namespace {

void Message(uint32_t type, const wchar_t* text) {
    static std::atomic<int> n{0};
    if (n++ < 60) LOGR("fsr: SDK %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text);
}

struct Api {
    HMODULE mod = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    bool Load() {
#ifdef PON_UWP
        // UWP PORT: AMD's upscaler DLL has the same entry points as its loader DLL, which would look for it with LoadLibraryA. Taken
        // straight from the app package.
        // The newest one first (FSR 4.1.2 / 3.1.6), then the one known to work on the console (3.1.5).
        std::filesystem::path path;
        for (const wchar_t* name : {L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_upscaler_315.dll"}) {
            path = name;
            mod = LoadPackagedLibrary(name, 0);
            if (mod) {
                LOGR("fsr: %ls taken from the app package", name);
                break;
            }
            LOGR("fsr: %ls does not load here, error %lu", name, GetLastError());
        }
#else
        const auto path = app::ExeDir() / L"amd_fidelityfx_loader_dx12.dll";
        mod = LoadLibraryW(path.c_str());
#endif
        if (!mod) {
            LOGR("fsr: %s not found beside the exe: FSR off", path.string().c_str());
            return false;
        }
        create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(mod, "ffxCreateContext"));
        destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(mod, "ffxDestroyContext"));
        configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(mod, "ffxConfigure"));
        query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(mod, "ffxQuery"));
        dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(mod, "ffxDispatch"));
        if (!create || !destroy || !configure || !query || !dispatch) {
            LOGR("fsr: the loader DLL lacks the FidelityFX API entry points: FSR off");
            return false;
        }
        return true;
    }
};

D3D12_RESOURCE_DESC Tex2D(DXGI_FORMAT f, uint32_t w, uint32_t h, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    return d;
}

void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES& st, D3D12_RESOURCE_STATES to) {
    if (!r || st == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = st;
    b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
    st = to;
}

constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

struct Tex {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};

// camera from the guest's view-projection (rows x, y, z, w as d3d8.cpp keeps them; x, y in guest pixels, y down)
struct Camera {
    float pos[3] = {0, 0, 0}, up[3] = {0, 1, 0}, right[3] = {1, 0, 0}, fwd[3] = {0, 0, 1};
    float fov = 1.0f;
};
bool CameraFromViewProj(const float (&m)[4][4], uint32_t guest_h, Camera& c) {
    auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    auto norm = [&](float* a) {
        float l = std::sqrt(dot(a, a));
        if (l < 1e-12f) return false;
        for (int i = 0; i < 3; i++) a[i] /= l;
        return true;
    };
    float f[3] = {m[3][0], m[3][1], m[3][2]};
    if (!norm(f)) return false;
    float rx[3] = {m[0][0], m[0][1], m[0][2]}, ry[3] = {m[1][0], m[1][1], m[1][2]};
    float px = dot(rx, f), py = dot(ry, f);
    for (int i = 0; i < 3; i++) rx[i] -= px * f[i], ry[i] -= py * f[i];
    const float fy = std::sqrt(dot(ry, ry));
    if (!norm(rx) || !norm(ry)) return false;
    // position: rows x, y, w of the matrix are zero there
    const float A[3][3] = {{m[0][0], m[0][1], m[0][2]}, {m[1][0], m[1][1], m[1][2]}, {m[3][0], m[3][1], m[3][2]}};
    const float det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
                      A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    if (std::fabs(det) < 1e-20f) return false;
    const float tv[3] = {m[0][3], m[1][3], m[3][3]};
    for (int r = 0; r < 3; r++) {
        float inv[3];
        for (int k = 0; k < 3; k++) {
            const int r1 = (k + 1) % 3, r2 = (k + 2) % 3, c1 = (r + 1) % 3, c2 = (r + 2) % 3;
            inv[k] = (A[r1][c1] * A[r2][c2] - A[r1][c2] * A[r2][c1]) / det;
        }
        c.pos[r] = -(inv[0] * tv[0] + inv[1] * tv[1] + inv[2] * tv[2]);
    }
    for (int i = 0; i < 3; i++) c.fwd[i] = f[i], c.right[i] = rx[i], c.up[i] = -ry[i];  // guest y points down the screen
    if (guest_h && fy > 0) c.fov = 2.0f * std::atan(0.5f * float(guest_h) / fy);
    return true;
}

class FsrBackend final : public Backend {
public:
    FsrBackend(ID3D12Device* dev, ID3D12CommandQueue* q, const Api& api) : dev_(dev), queue_(q), api_(api) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_));
        rtv_inc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    ~FsrBackend() override {
        DestroyFrameGen();
        if (sc_ctx_) api_.destroy(&sc_ctx_, nullptr);
        if (up_ctx_) api_.destroy(&up_ctx_, nullptr);
        LOGR("fsr: shut down (upscales %llu, frame generation dispatches %llu, prepares %llu)", (unsigned long long)upscales_,
             (unsigned long long)fg_dispatches_.load(), (unsigned long long)prepares_);
    }

    bool Upscaling() const override { return Settings().upscale != Upscale::Off; }
    bool FrameGenSwapChain() const override { return sc_ctx_ != nullptr; }

    bool WrapSwapChain(ComPtr<IDXGISwapChain3>& swap) override {
        // FSR's proxy replaces the swap chain: it must hold the only reference to the real one, which it releases
        IDXGISwapChain4* sc4 = nullptr;
        if (!swap || FAILED(swap->QueryInterface(IID_PPV_ARGS(&sc4)))) return false;
        swap.Reset();
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 ver{};
        ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        ver.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
        ffxCreateContextDescFrameGenerationSwapChainWrapDX12 wrap{};
        wrap.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12;
        wrap.header.pNext = &ver.header;
        wrap.swapchain = &sc4;
        wrap.gameQueue = queue_;
        const ffxReturnCode_t rc = api_.create(&sc_ctx_, &wrap.header, nullptr);
        if (rc != FFX_API_RETURN_OK || !sc4) {
            LOGR("fsr: frame generation swap chain could not be made (code %u): FSR frame generation off", rc);
            sc_ctx_ = nullptr;
            if (sc4) {  // the real swap chain stays the renderer's
                sc4->QueryInterface(IID_PPV_ARGS(&swap));
                sc4->Release();
            }
            return false;
        }
        sc4->QueryInterface(IID_PPV_ARGS(&swap));
        sc4->Release();
        ffxQueryGetProviderVersion pv{};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        api_.query(&sc_ctx_, &pv.header);
        LOGR("fsr: frame generation swap chain made: %s", pv.versionName ? pv.versionName : "?");
        return true;
    }

    void UnwrapSwapChain() override {  // LOCAL (PON) agent/int
        DestroyFrameGen();
        if (sc_ctx_) {
            api_.destroy(&sc_ctx_, nullptr);
            sc_ctx_ = nullptr;
            LOGR("fsr: frame generation swap chain let go (live switch)");
        }
        swap_ = nullptr;
    }

    void BeforeResize() override {
        DestroyFrameGen();
        if (up_ctx_) {
            api_.destroy(&up_ctx_, nullptr);
            up_ctx_ = nullptr;
        }
    }

    void SceneDone(ID3D12GraphicsCommandList* cl, ID3D12Resource* colour, ID3D12Resource* depth, uint32_t w, uint32_t h,
                   uint32_t guest_h) override {
        jitter_used_x_ = cur_jx_, jitter_used_y_ = cur_jy_;
        if (!Copy(cl, colour, colour_) || (depth && !Copy(cl, depth, depth_))) {
            have_scene_ = false;
            return;
        }
        if (!depth) depth_valid_ = false;
        else depth_valid_ = true;
        if (w != scene_w_ || h != scene_h_) reset_ = true;
        scene_w_ = w, scene_h_ = h, guest_h_ = guest_h;
        have_scene_ = true;
        scene_frames_++;
        if (!mv_zero_.res || mv_zero_.w < w || mv_zero_.h < h) {
            // committed resources start zeroed: no motion everywhere
            mv_zero_ = {};
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Tex2D(DXGI_FORMAT_R16G16_FLOAT, std::max(w, 16u), std::max(h, 16u), D3D12_RESOURCE_FLAG_NONE);
            if (SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, kRead, nullptr, IID_PPV_ARGS(&mv_zero_.res)))) {
                mv_zero_.state = kRead;
                mv_zero_.w = UINT(td.Width), mv_zero_.h = td.Height, mv_zero_.fmt = td.Format;
            }
        }
    }

    // agent/mv's inputs are published after the scene (and cleared after the present): read at the present
    void ReadInputs() {
        if (inputs_read_) return;
        inputs_read_ = true;
        inputs_ = CurrentUpscaleInputs();
        if (inputs_ && inputs_->reset) reset_ = true;
        if (inputs_ && (inputs_->valid & UpscaleInputs::kMotion)) mv_seen_present_ = presents_;
    }

    void SceneSize(uint32_t& w, uint32_t& h) const override { w = scene_w_, h = scene_h_; }

    bool Scene(Image& out) override {
        if (!have_scene_) return false;
        out = {colour_.res.Get(), colour_.fmt, &colour_.state};
        return true;
    }

    bool Upscale(ID3D12GraphicsCommandList* cl, uint32_t ow, uint32_t oh, Image& out) override {
        if (!have_scene_ || !Upscaling() || !ow || !oh) return false;
        if (scene_w_ > ow || scene_h_ > oh) {
            LOG_FIRST(4, "fsr: scene %ux%u is larger than the output %ux%u (render percent above 100?): not upscaled", scene_w_, scene_h_, ow, oh);
            return false;
        }
        if (up_ctx_ && (up_w_ != ow || up_h_ != oh)) {
            api_.destroy(&up_ctx_, nullptr);
            up_ctx_ = nullptr;
        }
        if (!up_ctx_ && !CreateUpscale(ow, oh)) return false;
        ReadInputs();
        if (!out_.res || out_.w != ow || out_.h != oh) {
            out_ = {};
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Tex2D(DXGI_FORMAT_R8G8B8A8_UNORM, ow, oh, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                     IID_PPV_ARGS(&out_.res))))
                return false;
            out_.state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            out_.w = ow, out_.h = oh, out_.fmt = td.Format;
            reset_ = true;
        }
        Barrier(cl, colour_.res.Get(), colour_.state, kRead);
        Barrier(cl, depth_.res.Get(), depth_.state, kRead);
        Barrier(cl, out_.res.Get(), out_.state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ffxDispatchDescUpscale d{};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        d.commandList = cl;
        d.color = ffxApiGetResourceDX12(colour_.res.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        d.depth = ffxApiGetResourceDX12(depth_valid_ ? depth_.res.Get() : nullptr, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        Motion(cl, d.motionVectors, d.motionVectorScale);
        // without real motion vectors the history would be put back in the wrong place (smears behind everything that
        // moves): FSR then starts afresh every frame (a clean spatial upscale, no jitter). PON_FSR_ZERO_MV_HISTORY=1 keeps it.
        // a redraw of the same game frame (no inputs this present) has truly zero motion while the vectors are running
        static const bool zero_mv_history = std::getenv("PON_FSR_ZERO_MV_HISTORY") != nullptr;
        const bool redraw_of_moving = !inputs_ && presents_ - mv_seen_present_ <= 4;
        temporal_ = motion_real_ || redraw_of_moving || zero_mv_history;
        d.output = ffxApiGetResourceDX12(out_.res.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        // LOCAL (PON) agent/int: agent/objmv's reactive mask (R8, render size: particles, glass, see-through effects) so FSR
        // trusts the current frame there instead of the history (less ghosting behind smoke and sparks). PON_FSR_REACTIVE=0 off
        static const bool reactive_on = [] { const char* e = std::getenv("PON_FSR_REACTIVE"); return !(e && *e == '0'); }();
        D3D12_RESOURCE_STATES reactive_st = kRead;
        const bool reactive = reactive_on && inputs_ && (inputs_->valid & UpscaleInputs::kReactive) && inputs_->reactive &&
                              inputs_->render_w == scene_w_ && inputs_->render_h == scene_h_;
        if (reactive) {
            reactive_st = D3D12_RESOURCE_STATES(inputs_->reactive_state);
            D3D12_RESOURCE_STATES st = reactive_st;
            Barrier(cl, inputs_->reactive, st, kRead);
            d.reactive = ffxApiGetResourceDX12(inputs_->reactive, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            LOG_FIRST(1, "fsr: reactive mask from agent/objmv in use (%ux%u)", scene_w_, scene_h_);
        }
        if (inputs_) jitter_used_x_ = inputs_->jitter_x, jitter_used_y_ = inputs_->jitter_y;  // what the scene was drawn with
        d.jitterOffset = {jitter_used_x_, jitter_used_y_};
        d.renderSize = {scene_w_, scene_h_};
        d.upscaleSize = {ow, oh};
        d.enableSharpening = Settings().sharpness > 0;
        d.sharpness = Settings().sharpness;
        d.frameTimeDelta = FrameMs(last_upscale_);
        d.preExposure = 1.0f;
        d.reset = reset_ || scene_frames_ - last_upscale_frame_ > 1 || !temporal_;
        d.cameraNear = kNear, d.cameraFar = kFar;
        d.cameraFovAngleVertical = CameraNow().fov;
        d.viewSpaceToMetersFactor = 1.0f;
        d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
        const ffxReturnCode_t rc = api_.dispatch(&up_ctx_, &d.header);
        MotionDone(cl);
        if (reactive) {  // LOCAL (PON) agent/int: back to the state it was handed over in
            D3D12_RESOURCE_STATES st = kRead;
            Barrier(cl, inputs_->reactive, st, reactive_st);
        }
        if (rc != FFX_API_RETURN_OK) {
            LOG_FIRST(8, "fsr: upscale dispatch failed (code %u)", rc);
            return false;
        }
        if (upscales_++ % 1800 == 0)
            LOGR("fsr: upscaled %ux%u -> %ux%u (jitter %.3f %.3f, phase %d of %d, motion %s, %s), %llu so far", scene_w_, scene_h_, ow,
                 oh, jitter_used_x_, jitter_used_y_, jitter_index_, phases_, motion_real_ ? "from the renderer" : "zero (no vectors yet)",
                 temporal_ ? "temporal" : "spatial only, history reset each frame", (unsigned long long)upscales_);
        reset_ = false;
        last_upscale_frame_ = scene_frames_;
        Barrier(cl, out_.res.Get(), out_.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        out = {out_.res.Get(), out_.fmt, &out_.state};
        return true;
    }

    bool Composite(uint32_t w, uint32_t h, Image& out, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) override {
        return Target(comp_, 0, w, h, out, rtv);
    }
    bool Hudless(uint32_t w, uint32_t h, Image& out, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) override {
        return Target(hudless_, 1, w, h, out, rtv);
    }

    void FrameGen(ID3D12GraphicsCommandList* cl, IDXGISwapChain* swap, bool on, ID3D12Resource* hudless, uint32_t bb_w,
                  uint32_t bb_h, Rect rect) override {
        if (!sc_ctx_) return;
        swap_ = swap;
        if (fg_ctx_ && (fg_w_ != bb_w || fg_h_ != bb_h)) DestroyFrameGen();
        if (!fg_ctx_ && !CreateFrameGen(bb_w, bb_h)) return;
        ReadInputs();
        if (on && !(have_scene_ && depth_valid_ && hudless))
            LOG_FIRST(8, "fsr: frame generation held off: scene %d, depth %d, hud-less picture %d", int(have_scene_), int(depth_valid_), hudless != nullptr);
        on = on && have_scene_ && depth_valid_ && hudless;
        if (on && hudless_.res) Barrier(cl, hudless_.res.Get(), hudless_.state, kRead);
        ffxConfigureDescFrameGeneration cfg{};
        cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        cfg.swapChain = swap;
        cfg.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* p, void* user) -> ffxReturnCode_t {
            auto* self = static_cast<FsrBackend*>(user);
            self->fg_dispatches_++;
            return self->api_.dispatch(&self->fg_ctx_, &p->header);
        };
        cfg.frameGenerationCallbackUserContext = this;
        cfg.frameGenerationEnabled = on;
        cfg.allowAsyncWorkloads = false;
        cfg.HUDLessColor = on ? ffxApiGetResourceDX12(hudless, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ) : FfxApiResource{};
        cfg.flags = Settings().debug_lines ? (FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES | FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS) : 0;
        cfg.onlyPresentGenerated = false;
        cfg.generationRect = {rect.x, rect.y, rect.w, rect.h};
        cfg.frameID = ++frame_id_;
        const ffxReturnCode_t rc = api_.configure(&fg_ctx_, &cfg.header);
        if (rc != FFX_API_RETURN_OK) LOG_FIRST(8, "fsr: frame generation configure failed (code %u)", rc);
        if (on != fg_on_) {
            LOGR("fsr: frame generation %s at frame %llu (%s); so far %llu frames prepared, %llu interpolations dispatched", on ? "ON" : "off", (unsigned long long)frame_id_,
                 on ? "level play" : app::CutsceneActive() ? "cutscene or film" : !have_scene_ ? "no 3D scene this frame (menu, loading)" : "paused, menu or switched off",
                 (unsigned long long)prepares_, (unsigned long long)fg_dispatches_.load());
            fg_on_ = on;
            fg_reset_ = true;
        }
        if (!on) return;
        ffxDispatchDescFrameGenerationPrepareV2 p{};
        p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        p.frameID = frame_id_;
        p.flags = cfg.flags;
        p.commandList = cl;
        p.renderSize = {scene_w_, scene_h_};
        p.jitterOffset = {jitter_used_x_, jitter_used_y_};
        Barrier(cl, depth_.res.Get(), depth_.state, kRead);
        Motion(cl, p.motionVectors, p.motionVectorScale);
        p.frameTimeDelta = FrameMs(last_prepare_);
        p.reset = fg_reset_ || reset_;
        p.cameraNear = kNear, p.cameraFar = kFar;
        const Camera cam = CameraNow();
        p.cameraFovAngleVertical = cam.fov;
        p.viewSpaceToMetersFactor = 1.0f;
        p.depth = ffxApiGetResourceDX12(depth_.res.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        std::memcpy(p.cameraPosition, cam.pos, sizeof(cam.pos));
        std::memcpy(p.cameraUp, cam.up, sizeof(cam.up));
        std::memcpy(p.cameraRight, cam.right, sizeof(cam.right));
        std::memcpy(p.cameraForward, cam.fwd, sizeof(cam.fwd));
        const ffxReturnCode_t pr = api_.dispatch(&fg_ctx_, &p.header);
        MotionDone(cl);
        if (pr != FFX_API_RETURN_OK) LOG_FIRST(8, "fsr: frame generation prepare failed (code %u)", pr);
        else if (prepares_++ % 150 == 0)
            LOGR("fsr: frame generation prepared %llu frames, %llu interpolations dispatched by the swap chain (render %ux%u, rect %d,%d %dx%d, motion %s, camera %s)",
                 (unsigned long long)prepares_, (unsigned long long)fg_dispatches_.load(), scene_w_, scene_h_, rect.x, rect.y, rect.w, rect.h,
                 motion_real_ ? "from the renderer" : "zero", have_camera_ ? "from the matrices" : "defaults");
        fg_reset_ = false;
    }

    void EndFrame() override {
        have_scene_ = false;
        inputs_ = nullptr;
        inputs_read_ = false;
        presents_++;
        // next frame's jitter: only while upscaling a scene
        float jx = 0, jy = 0;
        if (Upscaling() && up_ctx_ && scene_w_ && up_w_ && temporal_) {
            ffxQueryDescUpscaleGetJitterPhaseCount pc{};
            pc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
            pc.renderWidth = scene_w_;
            pc.displayWidth = up_w_;
            int32_t count = 0;
            pc.pOutPhaseCount = &count;
            if (api_.query(&up_ctx_, &pc.header) == FFX_API_RETURN_OK && count > 0) {
                phases_ = count;
                jitter_index_ = (jitter_index_ + 1) % count;
                ffxQueryDescUpscaleGetJitterOffset jo{};
                jo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
                jo.index = jitter_index_;
                jo.phaseCount = count;
                jo.pOutX = &jx;
                jo.pOutY = &jy;
                if (api_.query(&up_ctx_, &jo.header) != FFX_API_RETURN_OK) jx = jy = 0;
            }
        }
        // LOCAL (PON) agent/int: only while FSR upscales (and once when it stops): DLSS sets its own jitter otherwise
        if (Upscaling() || cur_jx_ != 0 || cur_jy_ != 0) SetUpscaleJitter(jx, jy);  // agent/mv reports it in UpscaleInputs::jitter_x/y
        cur_jx_ = jx, cur_jy_ = jy;
    }

private:
    static constexpr float kNear = 1.0f, kFar = 100000.0f;  // guest units; only used to linearise depth (approximate)

    bool CreateUpscale(uint32_t ow, uint32_t oh) {
        ffxCreateBackendDX12Desc be{};
        be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        be.device = dev_;
        ffxCreateContextDescUpscaleVersion ver{};
        ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        ver.version = FFX_UPSCALER_VERSION;
        ver.header.pNext = &be.header;
        ffxCreateContextDescUpscale cd{};
        cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        cd.header.pNext = &ver.header;
        cd.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
        if (std::getenv("PON_FSR_CHECK")) cd.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
        cd.maxRenderSize = {ow, oh};
        cd.maxUpscaleSize = {ow, oh};
        cd.fpMessage = Message;
        // UWP PORT: which versions this GPU may use, and PON_FSR_VERSION=<start of a name> to ask for one of them
        static ffxOverrideVersion pick{};
        static const bool picked = [&] {
            D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL(0x68)};
            while (FAILED(dev_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) && int(sm.HighestShaderModel) > 0x60)
                sm.HighestShaderModel = D3D_SHADER_MODEL(int(sm.HighestShaderModel) - 1);
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
            dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof o1);
            LOGR("fsr: shader model %X, wave ops %d (%u..%u lanes)", unsigned(sm.HighestShaderModel), int(o1.WaveOps), o1.WaveLaneCountMin, o1.WaveLaneCountMax);
            uint64_t ids[16] = {}, n = 0;
            const char* names[16] = {};
            ffxQueryDescGetVersions q{};
            q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
            q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
            q.device = dev_;
            q.outputCount = &n;
            api_.query(nullptr, &q.header);
            n = std::min<uint64_t>(n, 16);
            q.versionIds = ids, q.versionNames = names;
            if (n) api_.query(nullptr, &q.header);
            const char* want = std::getenv("PON_FSR_VERSION");
            bool found = false;
            for (uint64_t i = 0; i < n; i++) {
                LOGR("fsr: this GPU may use version %s", names[i] ? names[i] : "?");
                if (want && *want && names[i] && !found && !std::strncmp(names[i], want, std::strlen(want))) {
                    pick.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                    pick.versionId = ids[i];
                    found = true;
                }
            }
            return found;
        }();
        if (picked) {
            pick.header.pNext = nullptr;
            be.header.pNext = &pick.header;
        }
        const ffxReturnCode_t rc = api_.create(&up_ctx_, &cd.header, nullptr);
        if (rc != FFX_API_RETURN_OK) {
            LOG_FIRST(4, "fsr: upscaling context could not be made for %ux%u (code %u)", ow, oh, rc);
            up_ctx_ = nullptr;
            return false;
        }
        up_w_ = ow, up_h_ = oh;
        reset_ = true;
        ffxQueryGetProviderVersion pv{};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        api_.query(&up_ctx_, &pv.header);
        LOGR("fsr: upscaling context made: %s, output %ux%u, mode %d", pv.versionName ? pv.versionName : "?", ow, oh, int(Settings().upscale));
        return true;
    }

    bool CreateFrameGen(uint32_t w, uint32_t h) {
        ffxCreateBackendDX12Desc be{};
        be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        be.device = dev_;
        ffxCreateContextDescFrameGenerationVersion ver{};
        ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        ver.version = FFX_FRAMEGENERATION_VERSION;
        ver.header.pNext = &be.header;
        ffxCreateContextDescFrameGeneration cd{};
        cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        cd.header.pNext = &ver.header;
        cd.flags = FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
        if (std::getenv("PON_FSR_CHECK")) cd.flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;
        cd.displaySize = {w, h};
        cd.maxRenderSize = {w, h};
        cd.backBufferFormat = FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM;
        const ffxReturnCode_t rc = api_.create(&fg_ctx_, &cd.header, nullptr);
        if (rc != FFX_API_RETURN_OK) {
            LOG_FIRST(4, "fsr: frame generation context could not be made for %ux%u (code %u)", w, h, rc);
            fg_ctx_ = nullptr;
            return false;
        }
        fg_w_ = w, fg_h_ = h;
        fg_on_ = false;
        ffxQueryGetProviderVersion pv{};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        api_.query(&fg_ctx_, &pv.header);
        LOGR("fsr: frame generation context made: %s, display %ux%u", pv.versionName ? pv.versionName : "?", w, h);
        return true;
    }

    void DestroyFrameGen() {
        if (!fg_ctx_) return;
        if (swap_) {  // switched off first: waits for the swap chain's work that uses the context
            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.swapChain = swap_;
            cfg.frameGenerationEnabled = false;
            cfg.frameID = ++frame_id_;
            api_.configure(&fg_ctx_, &cfg.header);
        }
        api_.destroy(&fg_ctx_, nullptr);
        fg_ctx_ = nullptr;
        fg_on_ = false;
    }

    bool Copy(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, Tex& dst) {
        const D3D12_RESOURCE_DESC sd = src->GetDesc();
        if (!dst.res || dst.w != sd.Width || dst.h != sd.Height || dst.fmt != sd.Format) {
            dst = {};
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Tex2D(sd.Format, UINT(sd.Width), sd.Height, D3D12_RESOURCE_FLAG_NONE);
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&dst.res))))
                return false;
            dst.state = D3D12_RESOURCE_STATE_COPY_DEST;
            dst.w = UINT(sd.Width), dst.h = sd.Height, dst.fmt = sd.Format;
        }
        Barrier(cl, dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(dst.res.Get(), src);
        Barrier(cl, dst.res.Get(), dst.state, kRead);
        return true;
    }

    bool Target(Tex& t, uint32_t slot, uint32_t w, uint32_t h, Image& out, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) {
        if (!rtv_heap_ || !w || !h) return false;
        D3D12_CPU_DESCRIPTOR_HANDLE rh = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        rh.ptr += SIZE_T(slot) * rtv_inc_;
        if (!t.res || t.w != w || t.h != h) {
            t = {};
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC td = Tex2D(DXGI_FORMAT_B8G8R8A8_UNORM, w, h, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                     IID_PPV_ARGS(&t.res))))
                return false;
            t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            t.w = w, t.h = h, t.fmt = td.Format;
            dev_->CreateRenderTargetView(t.res.Get(), nullptr, rh);
        }
        out = {t.res.Get(), t.fmt, &t.state};
        rtv = rh;
        return true;
    }

    // the motion vectors of this frame: the renderer's when they fit the scene, else zero (a redraw has none anyway)
    void Motion(ID3D12GraphicsCommandList* cl, FfxApiResource& mv, FfxApiFloatCoords2D& scale) {
        motion_real_ = inputs_ && (inputs_->valid & UpscaleInputs::kMotion) && inputs_->motion && inputs_->render_w == scene_w_ &&
                       inputs_->render_h == scene_h_;
        if (motion_real_) {
            motion_state_ = D3D12_RESOURCE_STATES(inputs_->motion_state);
            D3D12_RESOURCE_STATES st = motion_state_;
            Barrier(cl, inputs_->motion, st, kRead);
            mv = ffxApiGetResourceDX12(inputs_->motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            scale = {inputs_->motion_scale_x, inputs_->motion_scale_y};
        } else {
            Barrier(cl, mv_zero_.res.Get(), mv_zero_.state, kRead);
            mv = ffxApiGetResourceDX12(mv_zero_.res.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
            scale = {1, 1};
        }
    }
    void MotionDone(ID3D12GraphicsCommandList* cl) {
        if (!motion_real_) return;
        D3D12_RESOURCE_STATES st = kRead;
        Barrier(cl, inputs_->motion, st, motion_state_);
    }

    Camera CameraNow() {
        Camera c;
        have_camera_ = inputs_ && (inputs_->valid & UpscaleInputs::kMatrices) && CameraFromViewProj(inputs_->view_proj, guest_h_, c);
        if (have_camera_) last_cam_ = c;
        else c = last_cam_;
        return c;
    }

    static float FrameMs(std::chrono::steady_clock::time_point& last) {
        const auto now = std::chrono::steady_clock::now();
        float ms = std::chrono::duration<float, std::milli>(now - last).count();
        last = now;
        return std::clamp(ms, 1.0f, 100.0f);
    }

    ID3D12Device* dev_;
    ID3D12CommandQueue* queue_;
    Api api_;
    IDXGISwapChain* swap_ = nullptr;
    ffxContext up_ctx_ = nullptr, fg_ctx_ = nullptr, sc_ctx_ = nullptr;
    uint32_t up_w_ = 0, up_h_ = 0, fg_w_ = 0, fg_h_ = 0;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    uint32_t rtv_inc_ = 0;
    Tex colour_, depth_, mv_zero_, out_, comp_, hudless_;
    bool have_scene_ = false, depth_valid_ = false, reset_ = true, fg_on_ = false, fg_reset_ = true;
    bool motion_real_ = false, have_camera_ = false, temporal_ = false, inputs_read_ = false;
    uint64_t presents_ = 0, mv_seen_present_ = ~0ull >> 1;
    D3D12_RESOURCE_STATES motion_state_ = kRead;
    const UpscaleInputs* inputs_ = nullptr;
    Camera last_cam_;
    uint32_t scene_w_ = 0, scene_h_ = 0, guest_h_ = 0;
    uint64_t scene_frames_ = 0, last_upscale_frame_ = 0, upscales_ = 0, prepares_ = 0, frame_id_ = 0;
    std::atomic<uint64_t> fg_dispatches_{0};
    int32_t jitter_index_ = 0, phases_ = 0;
    float cur_jx_ = 0, cur_jy_ = 0, jitter_used_x_ = 0, jitter_used_y_ = 0;
    std::chrono::steady_clock::time_point last_upscale_ = std::chrono::steady_clock::now(), last_prepare_ = last_upscale_;
};

}  // namespace

std::unique_ptr<Backend> Backend::Create(ID3D12Device* dev, ID3D12CommandQueue* queue) {
    if (!Wanted()) return nullptr;
    Api api;
    if (!api.Load()) return nullptr;
    LOGR("fsr: AMD FidelityFX SDK loaded (amd_fidelityfx_loader_dx12.dll)");
    return std::make_unique<FsrBackend>(dev, queue, api);
}

#else  // built without the SDK (PON_FFX_SDK not found at configure time)

std::unique_ptr<Backend> Backend::Create(ID3D12Device*, ID3D12CommandQueue*) {
    if (Wanted()) LOGR("fsr: this build has no FidelityFX SDK: FSR off");
    return nullptr;
}

#endif

}  // namespace gpu::fsr
