#include "gpu/backend_common.h"

#include <thread>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>  // LOCAL (ETM): getenv
#include <cstring>
#include <cwchar>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

float etm_present_aspect();  // LOCAL (PON): src/common/local_stubs.cpp

namespace gpu {

namespace {

constexpr float kSdrWhiteUnit = 0.08f;  // Windows' SDR white level: 1000 is 80 nits

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// MemSig hashes a surface up to kSigWholeMax bytes whole, a bigger one as evenly spaced samples
constexpr uint32_t kSigWholeMax = 65536;
constexpr uint32_t kSigSamples = 64;
constexpr uint32_t kSigSampleBytes = 64;

constexpr uint32_t kCullCw = 0x900;          // D3DCULL_CW

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadHlsl variant, apart from the plain shader
constexpr uint64_t kSpriteSalt = 0x3C3C0000;      // the SpriteSizeHlsl variant

// a point sprite's program hands its point size to SpriteHlsl in tc3, whose coordinates the sprite makes
std::string SpriteSizeHlsl(std::string s) {
    const char* tc3 = "    o.tc3 = oT3;\n";
    size_t at = s.find(tc3);
    if (at == std::string::npos) {
        LOGE("d3d12: a vertex shader no longer fits SpriteSizeHlsl");
        return s;
    }
    s.replace(at, std::strlen(tc3), "    o.tc3 = oPts;\n");
    return s;
}

constexpr uint32_t kZUseW = 2;  // D3DZB_USEW

bool OffsetsPolygons(const State& s, Topology topology) {
    return topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable);
}

// polygon offset slopes are per console pixel, an upscaled target's pixels are smaller
float HostSlopeScale(const State& s, const TargetBase* ds) {
    return Bits(SimpleState(s, kMSlopeScale)) * (ds ? float(ds->w) / ds->gw : 1.0f);
}

// alpha test off: compare always, in CmpFunc() minus 1 terms like the enabled test
constexpr float kAlphaTestAlways = 7.0f;

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

constexpr float kGlowBoxTexels = 3.0f;  // console texels across the box each wide tap averages

void FillTexelConstants(int i, const TextureDesc& d, const StageInfo& stages, DrawConstants& c) {
    c.texsize[i][0] = float(d.width);
    c.texsize[i][1] = float(d.height);
    if (!stages.rt[i]) return;
    float k = stages.k[i];
    // a 3 console texel box per tap keeps the console chain's glow width and brightness
    if (stages.wide[i] > 0) {
        float box = kGlowBoxTexels;
        // LOCAL (ETM): ETM_SHADOW_BOX=2 (off by default, 3 = the glow box): the character shadow silhouette (R5G6B5 256x256,
        // research\shadows.md) is halved to 128 on the console by one bilinear tap = a 2x2 texel box. The 3 texel glow box
        // spreads a thin silhouette (a far player is a few texels wide) over 9 texels instead of 4, so the shadow comes out
        // at about 4/9 of the console's darkness. Only when the render scale or ETM_SHADOW_RES makes the read "wide".
        static const float shadow_box = [] {
            const char* e = std::getenv("ETM_SHADOW_BOX");
            return e ? std::clamp(float(std::atof(e)), 1.0f, 4.0f) : 0.0f;
        }();
        if (shadow_box > 0 && d.format == 5 && d.width == 256 && d.height == 256) box = shadow_box;
        float n = std::ceil(box * stages.wide[i] * 0.5f);
        c.spread[i][0] = box / (n * float(d.width) * k);
        c.spread[i][1] = box / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

// a w buffer's clip range in the units of a draw's clip w
struct WRange {
    float near_w;
    float far_w;
};

// the projection's near and far clip w as D3DDevice_SetTransform finds them
WRange ProjectionWRange(const float* m) {
    float m33 = m[10];
    float m34 = m[11];
    float m43 = m[14];
    float m44 = m[15];
    if (m33 == m34 || m33 == 0) return {0, 1};
    return {m44 - m43 / m33 * m34, (m44 - m43) / (m33 - m34) * m34 + m44};
}

// NV097_SET_CLIP_MIN and MAX in buffer units, sent by D3DDevice_SetDepthClipPlanes
constexpr uint32_t kMClipMin = 0x394;
constexpr uint32_t kMClipMax = 0x398;
constexpr float kFallbackNear = 1.0f / 65536;  // of the far w, when no range is known

// Fixed function clip w is the host's view depth over the projection's range; a program's is in buffer units up to
// zscale, its near end the clip minimum the title sent
WRange DrawWRange(const State& s, bool program) {
    WRange r{0, s.zscale};
    if (!program) {
        r = ProjectionWRange(s.transforms[kTsProjection].data());
    }
    // LOCAL (PON): the clip minimum is not the w buffer's near here: this title sets a different one per pass into the
    // same depth buffer (SetDepthClipPlanes), which would give those passes depths that do not compare. It clips only
    // (clipr in FillDepthConstants)
    if (r.near_w <= 0 || r.near_w >= r.far_w) r.near_w = r.far_w * kFallbackNear;
    return r;
}

constexpr uint32_t kPointList = 1;   // D3DPT_POINTLIST
constexpr uint32_t kTopDisable = 1;  // the XDK's D3DTOP_DISABLE
constexpr int kSpriteStage = 3;

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;

}  // namespace

double PerfMs(PerfClock::time_point t) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - t).count();
}

Perf g_perf;

// F3 captures only with diag::CaptureDir set
bool CaptureOn() {
    if (diag::CaptureDir().empty()) LOG_FIRST(1, "capture: set XBE_CAPTURE_DIR");
    return !diag::CaptureDir().empty();
}

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

DXGI_FORMAT HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Host::R32F: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

// TexInfo::shadow of a depth texture
uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    g_perf.sigs++;
    g_perf.sig_bytes += total <= kSigWholeMax ? total : kSigSamples * kSigSampleBytes;
    if (total <= kSigWholeMax) return Hash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
bool Changed(const TargetBase& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
bool LatchCpuWrite(TargetBase& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

// targets_ key of a surface's colour or depth target
uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
std::vector<uint8_t> LatchCpuChanges(TargetBase& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// A point sprite is a square of the program's point size in console pixels (oPts, which SpriteSizeHlsl passes in
// tc3.x) with the sprite's coordinates across it, 0 to 1 from the top left, as the console makes them for stage 3.
std::string SpriteHlsl() {
    std::string s = PointHlsl();
    s.erase(s.find("[maxvertexcount"));
    return s + R"([maxvertexcount(4)]
void main(point VOut v[1], inout TriangleStream<VOut> strip) {
    float2 half_size = v[0].tc3.x * v[0].pos.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    for (int i = 0; i < 4; i++) {
        VOut o = v[0];
        float2 corner = float2(i & 1, i >> 1);
        o.pos.x += (corner.x * 2 - 1) * half_size.x;
        o.pos.y -= (corner.y * 2 - 1) * half_size.y;
        o.tc0 = float4(corner, 0, 1);  // stage 3 drawn as stage 0 (SpriteStageZero)
        o.tc3 = o.tc0;
        strip.Append(o);
    }
}
)";
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

// a P8 texture is decoded with the stage's palette: 256 colours, fewer by the size code in the top two bits
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;          // D3DFMT_P8
    constexpr uint32_t kPaletteCommon = 0;     // D3DPalette: Common, its top two bits the size code
    constexpr uint32_t kPaletteData = 4;       // D3DPalette: Data, physical address of the colours
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    size_t bytes = (std::size(palette.colours) >> size_code) * sizeof(uint32_t);
    std::memcpy(palette.colours, kernel::HostPtr(palette.va), bytes);
    palette.hash = Hash(palette.colours, sizeof(palette.colours));
}

uint32_t SimpleState(const State& s, uint32_t method) {
    return s.simple[method >> 2];
}

DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh;
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // up to a quad with no depth test: it may be a pass over the whole target, see QuadHlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    sh.sprite = points && sh.prog && s.rs[kRsPointSpriteEnable];
    if (!sh.prog) sh.fk = MakeFixedKey(s);
    return sh;
}

// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s) {
    if (!s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
}

uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (sh.sprite) vkey ^= kSpriteSalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    return vkey;
}

std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    if (sh.prog) {
        std::string src = VertexProgramHlsl(s.vs->program, a.regs, a.decode);
        return sh.sprite ? SpriteSizeHlsl(std::move(src)) : src;
    }
    return FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk);
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to Direct3D RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

void KeyDepthStencil(const State& s, const Assembled& a, const TargetBase* ds, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: the slope here, toward the camera is up on reversed depth; the units are in ReversedDepthHlsl
    if (OffsetsPolygons(s, a.topology)) k.zslope = -HostSlopeScale(s, ds);
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    c.fog[0] = Bits(s.rs[kRsFogStart]);
    c.fog[1] = Bits(s.rs[kRsFogEnd]);
    c.fog[2] = Bits(s.rs[kRsFogDensity]);
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

// LOCAL (ETM): the title leaves a stage's mip bias as a NaN, which clamp passes on: D3D12 removes the device for it
float LodBias(uint32_t bits) {
    float f = Bits(bits);
    if (std::isfinite(f)) return f;
    LOG_FIRST(4, "d3d: mip LOD bias %08X is not a number, using 0", bits);
    return 0;
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    Color(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(CmpFunc(SimpleState(s, kMAlphaFunc)) - 1) : kAlphaTestAlways;
    c.misc[2] = float(CmpFunc(s.rs[kRsShadowFunc]) - 1);
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(s.rs[kRsTextureFactor], c.tfactor);
}

void FillTextureConstants(const State& s, const StageInfo& stages, float rt_shift, DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) FillTexelConstants(i, d, stages, c);
        if (stages.rt[i]) c.rtshift[i] = rt_shift;
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c) {
    uint32_t gw = size.w;
    uint32_t gh = size.h;
    // world, view, projection, then the viewport inside the target
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    const auto& v = s.viewport;
    float sx = float(v.w) / gw;
    float sy = float(v.h) / gh;
    float ox = (2.0f * v.x + v.w) / gw - 1;
    float oy = 1 - (2.0f * v.y + v.h) / gh;
    float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
    float full[16];
    MatMul(wvp, vpm, full);
    Transpose(full, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

// ReversedDepthHlsl's zparams: x the w buffer's scale (0 for a z buffer), y its far w, z the polygon offset in units of
// the clip w for a w buffer, of depth for a z buffer
void FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c) {
    // LOCAL (PON): the title's clip range (D3DDevice_SetDepthClipPlanes) in screen z over the depth scale
    c.clipr[0] = 0;
    c.clipr[1] = 1;
    if (sh.prog && SimpleState(s, kMClipMax) && s.zscale > 0) {
        c.clipr[0] = Bits(SimpleState(s, kMClipMin)) / s.zscale;
        c.clipr[1] = Bits(SimpleState(s, kMClipMax)) / s.zscale;
    }
    bool offset = OffsetsPolygons(s, Topology(k.topo));
    float units = offset ? Bits(SimpleState(s, kMDepthOffset)) : 0;
    if (s.rs[kRsZEnable] != kZUseW) {
        c.zparams[2] = units / s.zscale;
        return;
    }
    WRange r = DrawWRange(s, sh.prog);
    c.zparams[0] = r.near_w / (r.far_w - r.near_w);
    c.zparams[1] = r.far_w;
    c.zparams[2] = sh.prog ? units : units * r.far_w / s.zscale;
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway.
// LOCAL (PON): the float2 input registers that lie in 0..1, 0 when any float2 input does not
uint32_t UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return 0;
    uint32_t in = 0;
    constexpr int kPositionRegister = 0;  // D3DVSDE_POSITION; 2D sprites send x, y in pixels as FLOAT2
    for (int r = kPositionRegister + 1; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return 0;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return 0;
        }
        in |= 1u << r;
    }
    return in;
}

// LOCAL (PON): for each oTn of a vertex program, the input register it is a plain copy of (mov oTn.xy, vK with no
// negate or swizzle on x and y, and nothing else writing oTn), or -1. A program that scales, offsets or computes its
// coordinates can take 0..1 inputs far outside 0..1 (tiling, scrolling, detail maps): those must keep wrapping.
std::array<int, 4> CopiedTexcoords(const std::vector<uint32_t>& prog) {
    std::array<int, 4> src{-1, -1, -1, -1};
    std::array<bool, 4> other{};
    constexpr uint32_t kMacMov = 1, kMacArl = 13, kMuxInput = 2, kOutT0 = 9, kLaneXY = 0xC;
    for (size_t n = 0; n + 4 <= prog.size(); n += 4) {
        const uint32_t* t = &prog[n];
        uint32_t mac = (t[1] >> 21) & 15, ilu = (t[1] >> 25) & 7;
        uint32_t omask = (t[3] >> 12) & 15, o = (t[3] >> 3) & 15;
        bool to_output = omask && ((t[3] >> 11) & 1);
        bool use_ilu = (t[3] >> 2) & 1;
        if (to_output && o >= kOutT0 && o < kOutT0 + 4 && ((use_ilu && ilu) || (!use_ilu && mac && mac != kMacArl))) {
            uint32_t stage = o - kOutT0;
            uint32_t sx = (t[1] >> 6) & 3, sy = (t[1] >> 4) & 3, neg = (t[1] >> 8) & 1, mux = (t[2] >> 26) & 3;
            bool copy = !use_ilu && mac == kMacMov && mux == kMuxInput && !neg && sx == 0 && sy == 1 &&
                        (omask & kLaneXY) == kLaneXY;
            int v = int((t[1] >> 9) & 15);
            if (copy && (src[stage] < 0 || src[stage] == v)) src[stage] = v;
            else if (omask & kLaneXY) other[stage] = true;
        }
        if (t[3] & 1) break;  // last instruction
    }
    for (int i = 0; i < 4; i++) if (other[size_t(i)]) src[size_t(i)] = -1;
    return src;
}

// LOCAL (PON): the stages whose wrap UnitTexcoords may read as clamp: under a vertex program only those whose
// coordinates are copies of in-range inputs; under the fixed function every stage (StageSampler drops the ones with
// generated or transformed coordinates)
uint32_t WrapAsClampStages(const State& s, const Assembled& a) {
    if (!AnyStageWraps(s)) return 0;
    uint32_t in = UnitTexcoords(a);
    if (!in) return 0;
    bool prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    static const bool all = [] {  // diagnosis: PON_WRAP_CLAMP_ALL=1 brings back clamping every stage of a program
        const char* e = std::getenv("PON_WRAP_CLAMP_ALL");
        return e && *e == '1';
    }();
    if (!prog || all) return 0xF;
    std::array<int, 4> src = CopiedTexcoords(s.vs->program);
    uint32_t stages = 0;
    for (int i = 0; i < 4; i++)
        if (src[size_t(i)] >= 0 && (in >> src[size_t(i)] & 1)) stages |= 1u << i;
    return stages;
}

// UnitTexcoords only changes stages that wrap
bool AnyStageWraps(const State& s) {
    for (const auto& t : s.tss) {
        if (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap) return true;
    }
    return false;
}

D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    }
    return a.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

// a program's point sprites under the fixed function stages: the XDK builds their combiners from stage 3 alone,
// the stage with the sprite's coordinates; a pixel shader reads t3 itself. SpriteStageZero disables stage 3.
bool SpriteOnStage3(const State& s, uint32_t prim) {
    bool prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    bool stage3 = s.tss[kSpriteStage][kTssColorOp] != kTopDisable;
    return prim == kPointList && prog && !s.ps && s.rs[kRsPointSpriteEnable] && stage3;
}

// stage 3 drawn as stage 0, the only stage
State SpriteStageZero(const State& s) {
    State moved = s;
    moved.tss[0] = s.tss[kSpriteStage];
    moved.textures[0] = s.textures[kSpriteStage];
    moved.palettes[0] = s.palettes[kSpriteStage];
    for (int i = 1; i < 4; i++) {
        moved.tss[i][kTssColorOp] = kTopDisable;
        moved.tss[i][kTssAlphaOp] = kTopDisable;
        moved.textures[i] = 0;
    }
    return moved;
}

// LOCAL (PON) cutscene: PON_ROWS_OLD=1: the old width-ratio, truncated clear and scissor rects (before/after tests)
static bool RowsOld() {
    static const bool v = [] { const char* e = std::getenv("PON_ROWS_OLD"); return e && *e == '1'; }();
    return v;
}

// a guest rect scaled to the target and clamped to it
// LOCAL (PON) cutscene: rows by the target's own height ratio, and rounded. The width ratio for both axes (truncated) left the
// last row of a target never cleared whenever its width rounded down and its height up (3197x2132 for a 720x480 guest at a
// 1421 high window, render 150 %; 1879x1253 at 1440, DLSS Balanced, render 150 %): an edge row that kept stale pixels.
RECT ScaledRect(const TargetBase& t, int x0, int y0, int x1, int y1) {
    if (RowsOld()) {
        float sc = float(t.w) / t.gw;
        return {std::clamp<LONG>(LONG(x0 * sc), 0, t.w), std::clamp<LONG>(LONG(y0 * sc), 0, t.h),
                std::clamp<LONG>(LONG(x1 * sc), 0, t.w), std::clamp<LONG>(LONG(y1 * sc), 0, t.h)};
    }
    const double sx = double(t.w) / t.gw, sy = t.gh ? double(t.h) / t.gh : sx;
    return {std::clamp<LONG>(LONG(std::lround(x0 * sx)), 0, t.w), std::clamp<LONG>(LONG(std::lround(y0 * sy)), 0, t.h),
            std::clamp<LONG>(LONG(std::lround(x1 * sx)), 0, t.w), std::clamp<LONG>(LONG(std::lround(y1 * sy)), 0, t.h)};
}

GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}

// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

// a guest coordinate read as unsigned, times the host scale
UINT ScaleUnsigned(int32_t v, float sc) { return UINT(uint32_t(v) * sc); }

void LogPerf() {
    static PerfClock::time_point perf_start = PerfClock::now();
    static uint64_t perf_frames = 0;
    perf_frames++;
    // LOCAL (PON) diagnosis: PON_DRAWLOG=1 logs each frame's draw count (ultrawide side-culling check: a still camera must
    // give the same count frame after frame)
    static const bool drawlog = std::getenv("PON_DRAWLOG") != nullptr;
    static uint64_t drawlog_last = 0, drawlog_frame = 0;
    if (drawlog) {
        LOGI("drawlog %llu %llu %.3f", (unsigned long long)++drawlog_frame, (unsigned long long)(g_perf.draws - drawlog_last),
             etm_present_aspect());
        drawlog_last = g_perf.draws;
    }
    double el = PerfMs(perf_start);
    if (el >= 1000.0) {
        Perf& p = g_perf;
        double n = double(perf_frames);
        double host = p.draw + p.clear + p.copy + p.present + p.sync;
        LOGI("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f: assemble %.2f bind %.2f [check %.2f, upload %.2f] "
             "compile %.2f; clear %.2f copy %.2f sync %.2f present %.2f [swap %.2f wait %.2f]) other %.2f",
             n * 1000.0 / el, el / n, host / n, p.draw / n, p.assemble / n, p.bind / n, p.sig / n, p.texup / n,
             p.compile / n, p.clear / n, p.copy / n, p.sync / n, p.present / n, p.swap / n, p.wait / n,
             (el - host) / n);
        LOGI("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
             "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | read-backs waited for: %.1f lock, "
             "%.1f NOOVERWRITE",
             g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
             g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
             g_perf_sync_late.exchange(0) / n);
        LOGI("perf: per frame %.0f draws (%.0f raw) %.0fk verts %.1f MB upload %.1f overflow | %.0f checks %.2f MB "
             "hashed | %.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f shrinks, "
             "%.1f read-backs %.1f late | %llu shaders %llu psos this second",
             p.draws / n, p.raw / n, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n, p.sigs / n,
             p.sig_bytes / n / 1048576.0, p.texups / n, p.texup_bytes / n / 1048576.0, p.newtex / n,
             p.targets / n, p.rtups / n, p.shrinks / n, p.syncs / n, p.lates / n,
             (unsigned long long)p.shaders, (unsigned long long)p.psos);
        LOGI("perf: shadow receiver draws per frame %.1f (etm)", p.shadow_draws / n);  // LOCAL (ETM)
        g_perf = Perf{};
        drawlog_last = 0;  // LOCAL (PON)
        perf_start = PerfClock::now();
        perf_frames = 0;
    }
}

// the XDK's screen space offset puts the console's positions half a pixel right and down of the host's, unless a
// program writes them without c-37; render target reads move back that far (TexUv)
float RenderTargetShift(const State& s, const DrawShaders& sh, float target_scale) {
    bool offset = !sh.prog || ReadsViewportOffset(s.vs->program);
    return offset ? -0.5f * target_scale : 0.0f;
}

// viewport covers the target, the guest viewport is in the shader; the scissor clips to it in w x h host pixels
// LOCAL (PON) cutscene: gh (the target's guest height) given: rows by h / gh and every edge rounded (see ScaledRect: the width
// ratio, truncated, cut the last row off the scissor at some sizes, so it was never drawn); gh 0: as before
RECT ViewportScissorRect(const State& s, uint32_t gw, float w, float h, uint32_t gh) {
    if (RowsOld()) gh = 0;
    const double sx = double(w) / gw, sy = gh ? double(h) / gh : sx;
    auto X = [&](double v) { return gh ? LONG(std::lround(v * sx)) : LONG(float(v) * float(w / gw)); };
    auto Y = [&](double v) { return gh ? LONG(std::lround(v * sy)) : LONG(float(v) * float(w / gw)); };
    LONG x0 = X(s.viewport.x);
    LONG y0 = Y(s.viewport.RowTop());  // LOCAL (PON): IMAX
    LONG x1 = X(double(s.viewport.x) + s.viewport.w);
    LONG y1 = Y(s.viewport.RowEnd());
    if (s.scissor_count) {
        x0 = std::max(x0, X(s.scissors[0]));
        y0 = std::max(y0, Y(s.scissors[1]));
        x1 = std::min(x1, X(s.scissors[2]));
        y1 = std::min(y1, Y(s.scissors[3]));
    }
    return {std::clamp<LONG>(x0, 0, LONG(w)), std::clamp<LONG>(y0, 0, LONG(h)), std::clamp<LONG>(x1, 0, LONG(w)),
            std::clamp<LONG>(y1, 0, LONG(h))};
}

uint32_t CmpFunc(uint32_t v) {
    uint32_t n = v >= 0x200 && v <= 0x207 ? v - 0x200 : 7;
    return n + 1;
}

namespace {

// s.vsc holds the 192 vertex shader constants in hardware order: D3D register + 96
constexpr int kVsConstants = 192;
constexpr int kVsConstantBias = 96;

// BMP file and info header: byte offsets of the fields WriteBmp writes
constexpr int kBmpHeaderBytes = 54;
constexpr int kBmpFileSize = 2;
constexpr int kBmpPixelOffset = 10;
constexpr int kBmpInfoSize = 14;
constexpr int kBmpWidth = 18;
constexpr int kBmpHeight = 22;  // negative: rows top down
constexpr int kBmpPlanes = 26;
constexpr int kBmpBitCount = 28;
constexpr int kBmpImageSize = 34;
constexpr uint32_t kBmpInfoBytes = 40;

void CaptureInputs(CaptureLog& cap, const State& s, const Assembled& a, const DrawConstants& c) {
    fprintf(cap.file, "\n     verts");
    uint32_t n = 0;
    for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
    for (size_t v = 0; v < std::min<size_t>(4, n ? a.vertices.size() / (n * 4) : 0); v++) {
        fprintf(cap.file, " [");
        for (uint32_t k = 0; k < n * 4; k++) fprintf(cap.file, " %g", a.vertices[v * n * 4 + k]);
        fprintf(cap.file, " ]");
    }
    // LOCAL (PON): draws from the title's own buffers: the first vertices of each buffer as floats, and the layout
    if (a.vertices.empty()) {
        fprintf(cap.file, " regs %04X pre %d", a.regs, a.pretransformed ? 1 : 0);
        for (int r = 0; r < 16; r++)
            if (a.regs >> r & 1)
                fprintf(cap.file, " v%d:b%u+%u f%u", r, a.elements[r].buffer, a.elements[r].offset, a.elements[r].format);
        for (uint32_t b = 0; b < a.buffer_count && b < 2; b++) {
            const VertexBuffer& vb = a.buffers[b];
            if (!vb.src || !vb.stride) continue;
            uint32_t first = a.index_src ? 0 : 0;
            for (uint32_t v = first; v < first + 4 && (v + 1) * vb.stride <= vb.bytes; v++) {
                fprintf(cap.file, "\n       b%u[%u]", b, v);
                for (uint32_t k = 0; k + 4 <= vb.stride && k < 48; k += 4) {
                    float f;
                    std::memcpy(&f, vb.src + v * vb.stride + k, 4);
                    // LOCAL (PON): colours read as floats are often NaN: their bits then
                    if (std::isfinite(f) && std::fabs(f) < 1e30f) fprintf(cap.file, " %g", f);
                    else fprintf(cap.file, " #%08X", *reinterpret_cast<const uint32_t*>(vb.src + v * vb.stride + k));
                }
            }
        }
    }
    for (int r = 0; r < kVsConstants; r++) {
        const auto& v = s.vsc[r];
        if (v[0] || v[1] || v[2] || v[3]) {
            fprintf(cap.file, "\n     c%d %g %g %g %g", r - kVsConstantBias, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(cap.file, "\n     pc");
    for (size_t r = 0; r < std::size(c.pc); r++) {
        fprintf(cap.file, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
    }
}

// each shader once, as translated
void CaptureShader(CaptureLog& cap, const char* kind, uint64_t key, const std::string& src) {
    if (!cap.shaders.insert(key).second) return;
    char name[48];
    snprintf(name, sizeof(name), "%s_%016llX.hlsl", kind, (unsigned long long)key);
    if (FILE* f = _wfopen((cap.dir / name).c_str(), L"w")) {
        fwrite(src.data(), 1, src.size(), f);
        fclose(f);
    }
    fprintf(cap.file, "     %s\n", name);
}

}  // namespace

void StartCapture(CaptureLog& cap) {
    SYSTEMTIME tm;
    GetLocalTime(&tm);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02u%02u%02u", tm.wHour, tm.wMinute, tm.wSecond);
    std::error_code ec;
    cap.dir = std::filesystem::weakly_canonical(app::ExeDir() / diag::CaptureDir() / stamp, ec);
    if (ec || cap.dir.empty()) cap.dir = app::ExeDir() / diag::CaptureDir() / stamp;  // UWP PORT: an app may not walk the folders above its own
    std::filesystem::create_directories(cap.dir, ec);
    cap.file = _wfopen((cap.dir / "frame.txt").c_str(), L"w");
    cap.i = cap.rt = 0;
    cap.seen.clear();
    cap.shaders.clear();
}

void WriteDrawLine(CaptureLog& cap, const State& s, const DrawCall& d, const PsoKey& k, const DrawConstants& c) {
    fprintf(cap.file,
            "%04u draw rt %08X ds %08X prim %u count %u vs %08X ps %08X blend %u %X %X zen %u %X zwrite %u "
            "zbias %d %.2f cull %u cw %X c0 %.3f %.3f %.3f %.3f",
            cap.i++, s.rt.data, d.ds, d.prim, d.count, s.vs_handle, s.ps ? s.ps->handle : 0, k.blend, k.src, k.dst,
            k.zen, k.zfunc, k.zwrite, k.zbias, k.zslope, k.cull, k.wmask, c.pc[0][0], c.pc[0][1], c.pc[0][2],
            c.pc[0][3]);
    // LOCAL (PON): what clips the draw
    fprintf(cap.file, " vp %u %u %u %u z %.3f %.3f sc %u [%u %u %u %u] surf %g %g %g %g zp %g %g %g", s.viewport.x,
            s.viewport.y, s.viewport.w, s.viewport.h, s.viewport.min_z, s.viewport.max_z, s.scissor_count,
            s.scissors[0], s.scissors[1], s.scissors[2], s.scissors[3], c.surf[0], c.surf[1], c.surf[2], c.surf[3],
            c.zparams[0], c.zparams[1], c.zparams[2]);
}

// LOCAL (PON): PON_CAPTURE_FULL=1 adds every draw's raw state (combiner program, stage states, texture headers, the
// render states the translation reads) for scripts/check_capture.py; =2 also every draw's inputs and constants
int CaptureFull() {
    static const int v = [] {
        const char* e = std::getenv("PON_CAPTURE_FULL");
        return e ? std::atoi(e) : 0;
    }();
    return v;
}

void CaptureState(CaptureLog& cap, const State& s) {
    FILE* f = cap.file;
    fprintf(f, "\n     st vsh %08X prog %u", s.vs_handle, s.vs && !s.vs->program.empty() ? uint32_t(s.vs->program.size() / 4) : 0);
    if (s.ps) {
        const uint32_t* d = s.ps->def;
        fprintf(f, " ps count %08X modes %08X dotmap %08X intex %08X cmp %08X final %08X %08X fc %08X %08X", d[53],
                s.rs[kRsPsTextureModes], d[55], d[56], d[42], d[8], d[9], d[43], d[44]);
        fprintf(f, " rgbin");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", d[34 + i]);
        fprintf(f, " rgbout");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", d[45 + i]);
        fprintf(f, " ain");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", d[i]);
        fprintf(f, " aout");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", d[26 + i]);
        fprintf(f, " k0");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", s.simple[(kMPsConstant0 >> 2) + i]);
        fprintf(f, " k1");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", s.simple[(kMPsConstant1 >> 2) + i]);
        fprintf(f, " kf %08X %08X", s.simple[kMPsFinalConstant0 >> 2], s.simple[kMPsFinalConstant1 >> 2]);
        // the combiner registers as the render states hold them (SetRenderState can change them after SetPixelShader)
        fprintf(f, " sim count %08X final %08X %08X rgbin", s.simple[kMPsCombinerCount >> 2], s.simple[kMPsFinalAbcd >> 2],
                s.simple[kMPsFinalEfgh >> 2]);
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", s.simple[(kMPsRgbInputs >> 2) + i]);
        fprintf(f, " rgbout");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", s.simple[(kMPsRgbOutputs >> 2) + i]);
        fprintf(f, " ain");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", s.simple[(kMPsAlphaInputs >> 2) + i]);
        fprintf(f, " aout");
        for (int i = 0; i < 8; i++) fprintf(f, " %08X", s.simple[(kMPsAlphaOutputs >> 2) + i]);
    }
    for (int i = 0; i < 4; i++) {
        uint32_t t = s.textures[size_t(i)];
        if (!t) continue;
        fprintf(f, "\n     st tex%d hdr %08X common %08X data %08X fmt %08X size %08X pal %08X", i, t, kernel::R32(t),
                kernel::R32(t + 4), kernel::R32(t + 12), kernel::R32(t + 16), s.palettes[size_t(i)]);
        uint32_t va = mem::VirtualFromPhysical(kernel::R32(t + 4));
        fprintf(f, " bytes");
        for (uint32_t b = 0; b < 32; b += 4) fprintf(f, " %08X", kernel::R32(va + b));
        // the first level's raw bytes and their hash as the renderer reads them, each new content once per capture,
        // for an offline decode (swizzled textures only: size 0)
        uint32_t fmtw = kernel::R32(t + 12);
        if (!kernel::R32(t + 16)) {
            const FormatInfo& fi = Format(fmtw >> 8 & 0xFF);
            uint32_t w = 1u << (fmtw >> 20 & 0xF), h = 1u << (fmtw >> 24 & 0xF);
            uint32_t bytes = std::min<uint32_t>(w * h * fi.bits / 8, 1u << 20);
            uint64_t hash = Hash(kernel::HostPtr(va), bytes);
            fprintf(f, " hash %016llX", (unsigned long long)hash);
            if (!cap.seen.insert(uint32_t(hash) | 1).second) continue;
            char name[64];
            snprintf(name, sizeof(name), "raw_%08X_%08X_%08X.bin", kernel::R32(t + 4), fmtw, uint32_t(hash));
            if (FILE* r = _wfopen((cap.dir / name).c_str(), L"wb")) {
                fwrite(kernel::HostPtr(va), 1, bytes, r);
                fclose(r);
            }
        }
    }
    for (int i = 0; i < 4; i++) {
        const auto& t = s.tss[size_t(i)];
        fprintf(f, "\n     st tss%d", i);
        for (uint32_t k = 0; k < kTssCount; k++) fprintf(f, " %X", t[k]);
    }
    fprintf(f, "\n     st rs");
    for (uint32_t k = kRsDeferredFirst; k < kRsMax; k++) fprintf(f, " %X", s.rs[k]);
    fprintf(f, "\n     st simple");
    for (uint32_t m = 0x300; m < 0x3C0; m += 4) fprintf(f, " %X", s.simple[m >> 2]);
    fprintf(f, "\n     st lights %X material", s.light_enable);
    for (float v : s.material) fprintf(f, " %g", v);
}

// small draws: their inputs and constants; then ends the draw's line
void EndDrawLine(CaptureLog& cap, const State& s, const Assembled& a, uint32_t count, const DrawConstants& c) {
    if (CaptureFull()) CaptureState(cap, s);
    if (count <= kQuadVertices || CaptureFull() >= 2) CaptureInputs(cap, s, a, c);
    fputc('\n', cap.file);
}

void CaptureShaders(CaptureLog& cap, const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    CaptureShader(cap, "vs", sh.vkey, sh.quad ? QuadHlsl(std::move(src)) : src);
    CaptureShader(cap, "ps", sh.pkey, PixelHlsl(pk));
}

// BITMAPFILEHEADER and BITMAPINFOHEADER, top down 32 bit
static void WriteBmpFile(const std::filesystem::path& path, const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, w);
    put(kBmpHeight, uint32_t(-int32_t(h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

// LOCAL (PON) agent/cutcomposite: with PON_BURST the files are written by a thread of their own: a write that the disk held up for
// 1.2 and 1.8 s (another test game saving pictures) stopped the film that was being timed. Three seconds of pictures at most wait.
void WriteBmp(const CaptureLog& cap, const char* name, const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    struct Job { std::filesystem::path path; std::vector<uint8_t> px; uint32_t w, h; };
    static const bool later = std::getenv("PON_BURST") != nullptr;
    const std::filesystem::path path = cap.dir / (std::string(name) + ".bmp");
    if (!later) return WriteBmpFile(path, px, w, h);
    static std::mutex m;
    static std::condition_variable cv;
    static std::deque<Job>* jobs = [] {
        auto* q = new std::deque<Job>;
        std::thread([q] {
            for (;;) {
                Job j;
                {
                    std::unique_lock<std::mutex> l(m);
                    cv.wait(l, [q] { return !q->empty(); });
                    j = std::move(q->front());
                    q->pop_front();
                }
                cv.notify_all();
                WriteBmpFile(j.path, j.px, j.w, j.h);
            }
        }).detach();
        return q;
    }();
    std::unique_lock<std::mutex> l(m);
    cv.wait(l, [] { return jobs->size() < 180; });
    jobs->push_back({path, px, w, h});
    l.unlock();
    cv.notify_all();
}

app::Renderer Renderer(app::Renderer setting) { return g_extension ? app::Renderer::D3D12 : setting; }

std::unique_ptr<Backend> CreateRenderer(app::Renderer setting) {
    switch (Renderer(setting)) {
        case app::Renderer::D3D11: return CreateD3D11Backend();
        case app::Renderer::Vulkan: return CreateVulkanBackend();
        default: return CreateBackend();
    }
}

bool D3D12Supported() {
    Microsoft::WRL::ComPtr<IDXGIFactory6> f6;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&f6)))) return false;
    // the adapter the renderer asks for first: the dedicated GPU on hybrid laptops
    HRESULT found = f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (FAILED(found)) return false;
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) return false;
    // no device out: the runtime only checks
    return SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr));
}

// the output showing monitor mon, false when no adapter has it
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
            if (desc.Monitor == mon) return true;
        }
    }
    return false;
}

// Windows' SDR content brightness on monitor mon, in nits
float SdrWhiteNits(HMONITOR mon) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (!GetMonitorInfoW(mon, &info)) return kDefaultPaperNits;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return kDefaultPaperNits;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    LONG queried = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
                                      nullptr);
    if (queried != ERROR_SUCCESS) return kDefaultPaperNits;
    for (UINT32 i = 0; i < path_count; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) break;
        return float(white.SDRWhiteLevel) * kSdrWhiteUnit;
    }
    return kDefaultPaperNits;
}

}  // namespace gpu
