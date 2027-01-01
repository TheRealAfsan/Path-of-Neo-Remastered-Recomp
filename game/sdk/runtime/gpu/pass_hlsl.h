#pragma once

// HLSL of the renderers' own full screen passes: blits, depth copies, clears, SDR into an HDR10 swap chain
namespace gpu {

inline constexpr const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    int n = max((int)opts.z, 1);
    float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

inline constexpr const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";

// LOCAL (PON): a depth buffer read as a 32 bit colour texture, as the console's memory holds it: D24S8 read as A8R8G8B8
// (A the depth's top byte, R the middle, G the low, B the stencil, left 0). p0.x: the w buffer's scale (0 for a z buffer),
// which turns the host's reversed depth back into the console's linear w.
inline constexpr const char* kDepthColourHlsl = R"(
cbuffer P : register(b1) { float4 p0; };
Texture2D<float> img : register(t0);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 psmain(O i) : SV_Target {
    float d = img.Load(int3(i.p.xy, 0));
    float v = p0.x > 0 ? p0.x / (d + p0.x) : 1 - d;
    uint z = uint(saturate(v) * 16777215.0 + 0.5);
    return float4((z >> 8) & 255, z & 255, 0, z >> 16) / 255.0;
}
)";

inline constexpr const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";

// the frame with the panel over it into an HDR10 swap chain as Windows shows SDR: sRGB decoded, at its SDR white
inline constexpr const char* kSdrHdr10Hlsl = R"(
cbuffer P : register(b1) { float4 p0; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
float3 to_linear(float3 c) { return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c)); }
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
// p0.x: SDR white nits
float4 psmain(float4 pos : SV_Position) : SV_Target {
    int3 px = int3(pos.xy, 0);
    float3 f = to_linear(frame.Load(px).rgb);
    float4 u = ui.Load(px);
    float3 panel = to_linear(u.a > 0 ? u.rgb / u.a : 0);
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a)) * p0.x), 1);
}
)";

// LOCAL (ETM): camera motion blur. p0.xy: the blur's length in uv. The player, in the middle low part of the picture
// (the camera turns about him), is neither blurred nor smeared into what is around him.
inline constexpr const char* kMotionBlurHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float around(float2 uv) { return smoothstep(1.0, 1.8, length((uv - float2(0.5, 0.72)) / float2(0.085, 0.34))); }
float4 psmain(O i) : SV_Target {
    float4 c = img.SampleLevel(ls, i.uv, 0);
    float2 d = p0.xy * around(i.uv);
    float3 sum = c.rgb;
    float total = 1;
    for (int k = 0; k < 8; k++) {
        float2 uv = i.uv + d * ((k + 0.5) / 8 - 0.5);
        float w = around(uv);
        sum += img.SampleLevel(ls, uv, 0).rgb * w;
        total += w;
    }
    return float4(sum / total, c.a);
}
)";

// LOCAL (PON): split screen join (d3d12.cpp SplitMark). t0 the first camera's picture, t1 the second's. p0.x: 0 left /
// right, 1 top / bottom; p0.y: half the divider's width in uv. Each half shows the middle half of its picture, unscaled.
inline constexpr const char* kSplitHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D a : register(t0);
Texture2D b : register(t1);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 psmain(O i) : SV_Target {
    float s = p0.x > 0.5 ? i.uv.y : i.uv.x;
    float2 shift = p0.x > 0.5 ? float2(0, 0.25) : float2(0.25, 0);
    float4 c = s < 0.5 ? a.SampleLevel(ls, i.uv + shift, 0) : b.SampleLevel(ls, i.uv - shift, 0);
    if (abs(s - 0.5) < p0.y) c.rgb = float3(0.02, 0.02, 0.02);
    return c;
}
)";

// LOCAL (ETM): the built-in post effects, all written for this port. p0: one source pixel in uv, sharpen 0..1, bloom
// 0..1. p1.x: colour grade (0 none, 1 green, 2 contrast). t0 the scene, t1 the bloom (or the image a bloom step reads).
inline constexpr const char* kPostHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
Texture2D glow : register(t1);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 at(float2 uv) { return img.SampleLevel(ls, uv, 0).rgb; }

// anti-aliasing in the manner of FXAA: the edge's direction from the diagonal neighbours' luma, then a blur along it,
// the wider one dropped where it reaches past the edge
float4 fxaa(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    float2 t = p0.xy;
    float nw = luma(at(i.uv - t * 0.5)), ne = luma(at(i.uv + float2(0.5, -0.5) * t));
    float sw = luma(at(i.uv + float2(-0.5, 0.5) * t)), se = luma(at(i.uv + t * 0.5));
    float mid = luma(m.rgb);
    float lo = min(mid, min(min(nw, ne), min(sw, se))), hi = max(mid, max(max(nw, ne), max(sw, se)));
    if (hi - lo < max(0.03, hi * 0.125)) return m;
    float2 d = float2((sw + se) - (nw + ne), (nw + sw) - (ne + se));
    float damp = max((nw + ne + sw + se) * 0.03125, 1.0 / 128);
    d = clamp(d / (min(abs(d.x), abs(d.y)) + damp), -8, 8) * t;
    float3 a = 0.5 * (at(i.uv - d / 6) + at(i.uv + d / 6));
    float3 b = 0.5 * a + 0.25 * (at(i.uv - d * 0.5) + at(i.uv + d * 0.5));
    float l = luma(b);
    return float4(l < lo || l > hi ? a : b, m.a);
}

// bloom step 1, into a small target: what is bright in the block of source pixels under each of its pixels
float4 bright(O i) : SV_Target {
    float2 cell = float2(ddx(i.uv.x), ddy(i.uv.y));
    float3 sum = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            float3 c = at(i.uv + cell * ((float2(x, y) + 0.5) / 4 - 0.5));
            sum += c * smoothstep(0.55, 0.9, max(c.r, max(c.g, c.b)));
        }
    return float4(sum / 16, 1);
}

// bloom steps 2 and 3: a gaussian along p0.xy, the step between its taps
float4 blur(O i) : SV_Target {
    static const float w[5] = {0.227, 0.195, 0.122, 0.054, 0.016};
    float3 sum = at(i.uv) * w[0];
    for (int k = 1; k < 5; k++) sum += (at(i.uv + p0.xy * k) + at(i.uv - p0.xy * k)) * w[k];
    return float4(sum, 1);
}

// sharpen, bloom and grade in one
float4 finish(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    float3 c = m.rgb;
    if (p0.z > 0) {
        float3 n = at(i.uv - float2(0, p0.y)), s = at(i.uv + float2(0, p0.y));
        float3 w = at(i.uv - float2(p0.x, 0)), e = at(i.uv + float2(p0.x, 0));
        float3 lo = min(c, min(min(n, s), min(w, e))), hi = max(c, max(max(n, s), max(w, e)));
        // held to the neighbourhood's range, so no halos
        c = clamp(c + (c * 4 - n - s - w - e) * (p0.z * 0.4), lo, hi);
    }
    if (p0.w > 0) c += (1 - saturate(c)) * saturate(glow.SampleLevel(ls, i.uv, 0).rgb * (p0.w * 1.2));
    if (p1.x == 1) {
        // LOCAL (PON): the Matrix grade, retuned on agent/tune (2026-12-22). The old one (per channel powers) tinted every
        // pixel green, deliberately black-and-white scenes too (5:2 Japanese Winter came out green-grey and flat). Now:
        // - the tint goes only where the original is already green-ish: weighted by the pixel's own chroma and its lean to
        //   green, so grey, white, skin, red and blue are left alone and a black-and-white level gets no tint at all;
        // - the tint is multiplicative and keeps the pixel's luma: black stays exactly black, brightness does not move;
        // - contrast: a gentle power curve on luma (exponent 1.05) pivoting at 0.30 of the stored (gamma) value: 0 stays 0,
        //   mid tones stay, highlights a touch brighter (200 -> 210), shadows a touch deeper; applied as a luma ratio so
        //   hues do not shift.
        float l = luma(c);
        float chroma = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
        float lean = c.g - 0.5 * (c.r + c.b);
        float w = smoothstep(0.035, 0.10, chroma) * smoothstep(0.005, 0.045, lean);
        float3 t = c * float3(0.96, 1.035, 0.975);
        t *= l / max(luma(t), 1e-5);
        c = lerp(c, t, w);
        float l2 = 0.30 * pow(max(l, 0.0) / 0.30, 1.05);
        c *= l > 1e-5 ? min(l2 / l, 1.25) : 1.0;
    } else if (p1.x == 2) {
        c = lerp(c, c * c * (3 - 2 * c), 0.22);
        c = lerp(luma(c).xxx, c, 1.06);
    } else if (p1.x >= 3) {
        // UWP PORT: the Lighting setting: 3 PS2 mood, 4 In between, 5 Soft. Our own curves, set by eye and by measuring the PS2 picture of the last street fight: its
        // dark and middle parts are brighter, black stays black; skin is calmer. 3: a green mist where the scene is green
        // already (a black and white level stays so). 4 and 5: no extra green, less colour.
        float l = luma(c);
        c *= l > 1e-5 ? min(pow(l, 0.86) / l, 1.8) : 1.0;
        float red = smoothstep(0.02, 0.12, c.r - max(c.g, c.b));
        if (p1.x == 3) {
            float lean = c.g - 0.5 * (c.r + c.b);
            float w = smoothstep(0.0, 0.03, lean) * (1 - smoothstep(0.35, 0.75, luma(c)));
            c = lerp(c, c * float3(0.92, 1.05, 0.97), w);
            c = lerp(luma(c).xxx, c, 0.95 * (1 - 0.25 * red));
        } else if (p1.x == 4) {
            c = lerp(luma(c).xxx, c, 0.85 * (1 - 0.20 * red));
        } else {
            c = lerp(luma(c).xxx, c, 0.70 * (1 - 0.10 * red));
        }
    }
    return float4(saturate(c), m.a);
}
)";

// LOCAL (ETM): ambient occlusion from the reversed depth buffer (research\ssao_plan.md, research\graphics_fx.md). Written
// for this port. Works on inverse depth iz = d + p1.z (d is 1 at the near plane, 0 at the far one; for a perspective
// projection iz is linear across a flat surface), so no near plane or field of view is needed, only the far/near ratio
// in p1.z (guess). p0.xy: one texel of the target being drawn in uv (blur: its step), p0.z strength 0..1, p0.w frame
// height in pixels; p1.xy: one full size pixel in uv. t0 the scene (apply) or the occlusion (blur), t1 the occlusion
// (apply), t2 the depth.
inline constexpr const char* kAoHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
Texture2D occ : register(t1);
Texture2D<float> zb : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float iz(float2 uv) { float d = zb.SampleLevel(ps, uv, 0); return d <= 1e-6 ? 0 : d + p1.z; }

// The centre of one full size pixel under this half size one. i.uv itself lies exactly on the corner of four, where
// rounding picks a different one from row to row: the slope then read as 0 on some rows, and the floor shaded itself
// in dark level lines across the screen (seen at 3440x1440, render 150%).
float2 centre(O i) { return (floor(i.p.xy) * 2 + 0.5) * p1.xy; }

// LOCAL (PON): Path of Neo's w buffer: d = zx * (zy / w - 1), so iz = d + zx (p1.z: the scene depth buffer's own zx, not
// ETM's far/near guess) is K / w with K = zx * zy, so the view distance is w = K / iz. The first version took its radius
// in screen space (6% of the picture's height at any distance below ~90 near planes) and counted anything up to 18% of
// the distance in front as an occluder: a cubicle wall shaded the floor and the wall a metre behind it in large dark
// blotches and halos. Now the radius R is a world distance seen through an assumed focal length, and only occluders
// within about R of the surface count: contact shade only. This pass: p0.z the focal length over the picture's height,
// p0.w K / R (iz units), so R / w = iz / p0.w.
float4 ssao(O i) : SV_Target {
    float2 at = centre(i);
    float ic = iz(at);
    if (ic <= 0) return 1;                       // sky
    float2 px = p1.xy;
    float A = p0.w;
    float ex = iz(at + float2(px.x, 0)), wx = iz(at - float2(px.x, 0));
    float ey = iz(at + float2(0, px.y)), wy = iz(at - float2(0, px.y));
    // the surface's slope in inverse depth per pixel, from the smaller step; steep or broken: flat
    float gx = abs(ex - ic) < abs(ic - wx) ? ex - ic : ic - wx;
    float gy = abs(ey - ic) < abs(ic - wy) ? ey - ic : ic - wy;
    float lim = ic * 0.2;  // LOCAL (PON): 5% clamped the slope of a floor seen at a low angle, which then read as occluded
    gx = clamp(gx, -lim, lim);
    gy = clamp(gy, -lim, lim);
    float hpx = 1.0 / px.y;
    float rpx = p0.z * hpx * ic / A;             // the world radius in full size pixels at this distance
    float fade = smoothstep(2.0, 5.0, rpx);      // far away: the radius under a few pixels, nothing to find
    if (fade <= 0) return 1;
    rpx = min(rpx, hpx * 0.05);
    float n = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    float sum = 0;
    [unroll] for (int k = 0; k < 16; k++) {
        float t = (k + 0.5) / 16;
        float a = n * 6.2831853 + k * 2.39996323;
        float2 o = round(float2(cos(a), sin(a)) * (rpx * (0.1 + 0.9 * t)));  // whole pixels, as the depth is read
        float2 tap = at + o * px;
        if (any(tap != saturate(tap))) continue;  // off the picture: the edge's depth repeated, not a surface
        float s = iz(tap);
        float expect = ic + gx * o.x + gy * o.y;
        if (s <= 0 || expect <= 0 || s <= expect) continue;  // sky, or behind the plane through this pixel
        float gap = A * (1 / expect - 1 / s);    // how far in front of the plane the sample is, in radii
        // a horizon bias (a sample must rise above the plane by a quarter of its distance along it) and a minimum gap:
        // the curves of a body and folds of a coat read as shade in blotches without them
        float along = length(o) / max(rpx, 1.0);
        sum += smoothstep(0.08, 0.25, gap - 0.25 * along) * (1 - smoothstep(0.8, 1.6, gap));
    }
    float a = 1 - saturate(sum / 16 * 3.0) * 0.7 * fade;
    return float4(a, a, a, 1);
}

// 9 taps along p0.xy, the weight dropped across a depth jump
float4 aoblur(O i) : SV_Target {
    static const float w[5] = {0.2, 0.17, 0.12, 0.07, 0.03};
    float2 at = centre(i);
    float ic = iz(at);
    float sum = img.SampleLevel(ls, i.uv, 0).r * w[0], tot = w[0];
    [unroll] for (int k = 1; k < 5; k++) {
        float2 d = p0.xy * k;
        float2 u0 = i.uv + d, u1 = i.uv - d;
        float w0 = w[k] * (1 - saturate(abs(iz(at + d) - ic) / (ic * 0.04 + 1e-6)));
        float w1 = w[k] * (1 - saturate(abs(iz(at - d) - ic) / (ic * 0.04 + 1e-6)));
        sum += img.SampleLevel(ls, u0, 0).r * w0 + img.SampleLevel(ls, u1, 0).r * w1;
        tot += w0 + w1;
    }
    float a = sum / tot;
    return float4(a, a, a, 1);
}

// multiplied into the scene, less on bright pixels (lights, glow, sky)
float4 aoapply(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    // depth-aware upsample: the four half size texels around this pixel, weighted by how near their depth is to its own
    // depth, so the occlusion of the floor does not spill onto the player's legs
    float a;
    {
        float ic = iz(i.uv), sum = 0, tot = 1e-4;
        [unroll] for (int k = 0; k < 4; k++) {
            float2 o = float2(k & 1 ? 1 : -1, k & 2 ? 1 : -1) * p0.xy;
            float w = 0.25 * (1 - saturate(abs(iz(i.uv + o) - ic) / (ic * 0.03 + 1e-6)));
            sum += occ.SampleLevel(ps, i.uv + o, 0).r * w;
            tot += w;
        }
        a = tot > 1e-3 ? sum / tot : occ.SampleLevel(ls, i.uv, 0).r;
    }
    if (p1.w > 2.5) return float4(saturate(log2(max(p0.w / max(iz(i.uv), 1e-9), 1)) / 16).xxx, 1);  // LOCAL (PON) ETM_AO_DEBUG=3: w, log2(w) / 16
    if (p1.w > 1.5) return float4(saturate(log2(max(iz(i.uv), 1e-7) * 1e6) / 20).xxx, 1);  // ETM_AO_DEBUG=2: inverse depth, log scale (black: 0)
    if (p1.w > 0.5) return float4(a.xxx, 1);                        // ETM_AO_DEBUG=1: the occlusion alone
    float l = dot(m.rgb, float3(0.299, 0.587, 0.114));
    a = pow(a, 1.7);  // darker where there is occlusion, the slider's top end is the full effect
    float k = saturate(p0.z * 1.3) * (1 - smoothstep(0.7, 1.0, l));
    // the player stands in the middle low part of the picture (as for the motion blur): his legs and the floor at his
    // feet get little occlusion, which otherwise shows as a dark halo; p1.w is the debug mode, p0.w unused here
    k *= lerp(0.2, 1, smoothstep(1.0, 1.8, length((i.uv - float2(0.5, 0.72)) / float2(0.075, 0.30))));
    return float4(m.rgb * lerp(1, a, k), m.a);
}
)";

// LOCAL (PON): depth haze (research\fx_audit.md), retuned on agent/tune (2026-12-22): distance haze from the scene depth,
// after the scene and before the HUD. The first version started 4 units out with a fixed dark grey-green and washed whole
// views into flat mud (4:1 Scaffolding: the player himself and 22% of the picture changed). Now:
// - distance is the exact w from the depth buffer's own zparams (w = zy * zx / (d + zx)), in units of the old calibration
//   (u = w * p0.y, 0.12 / 256 per guest w: the office's "metres"), so it is the same in every level;
// - it starts far away (p1.x, default 40 units; the game draws to about 100, rooms and the player are under 20) and
//   grows slowly (p1.y) to a low ceiling (p0.x): far geometry loses a little contrast, nothing near changes, small rooms
//   not at all;
// - its colour is the scene's own: a 2x1 pass (hazeavg) averages the sky and the far geometry over a grid of the picture,
//   smoothed over frames, so far buildings fade toward the scene's own horizon colour instead of a flat grey-green; with
//   nothing far in view there is no haze at all;
// - the sky stays as authored: pixels nothing drew (d = 0) and very far ones (sky domes drawn with depth, past p1.z) are
//   left alone, and so is the backdrop (a far plateau of depth, see hazeavg); the haze fades out before them so far
//   geometry meets the sky in its own colour.
// p0 max amount (strength x ceiling), unit scale, zparams; p1 start, density, sky distance, debug (1 = distance bands,
// 3 = left half without the haze). t0 scene, t1 the 2x1 statistics (hazeavg), t2 depth.
inline constexpr const char* kHazeHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
Texture2D avg : register(t1);
Texture2D<float> zb : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float units(float d) { return p0.z * p0.w / (d + p0.z) * p0.y; }

// The 2x1 statistics of the view. Texel 0: the scene's own far colour, from the sky (nothing drawn) and the backdrop and
// geometry past the start, weighted by distance; a = how much of the view is far (0 = nothing far: no haze). Texel 1: r =
// the distance the backdrop starts at, when there is one (0 when not). The game draws its sky and painted mountain
// backdrops as real geometry at one far distance (5:1 Bamboo Forest: a third of the picture at 94-99 units, the 3D hills in
// front at 55-62): a plateau of samples near the farthest one is that backdrop, and it is left as authored.
float4 hazeavg(O i) : SV_Target {
    float far = 0;
    for (int y = 0; y < 9; y++)
        for (int x = 0; x < 16; x++) {
            float2 uv = float2((x + 0.5) / 16, 0.12 + 0.76 * (y + 0.5) / 9);  // clear of letterbox bars
            float d = zb.SampleLevel(ps, uv, 0);
            if (d > 1e-7) far = max(far, units(d));
        }
    float3 sum = 0;
    float wsum = 0, plateau = 0;
    for (int y2 = 0; y2 < 9; y2++)
        for (int x2 = 0; x2 < 16; x2++) {
            float2 uv = float2((x2 + 0.5) / 16, 0.12 + 0.76 * (y2 + 0.5) / 9);
            float d = zb.SampleLevel(ps, uv, 0);
            float3 c = img.SampleLevel(ps, uv, 0).rgb;
            float u = d > 1e-7 ? units(d) : 0;
            bool back = d <= 1e-7 || (far > p1.x && u > far * 0.93);
            plateau += d > 1e-7 && far > p1.x && u > far * 0.93 ? 1 : 0;
            float wt = back ? 1.0 : smoothstep(p1.x, p1.x * 3.0, u);
            sum += c * wt;
            wsum += wt;
        }
    if (i.p.x > 1) return float4(plateau >= 10 ? far * 0.93 : 0, 0, 0, 1);
    return float4(wsum > 0.25 ? sum / wsum : 0.0.xxx, saturate(wsum / 144.0));
}

float4 haze(O i) : SV_Target {
    float4 c = img.SampleLevel(ls, i.uv, 0);
    float d = zb.SampleLevel(ps, i.uv, 0);
    if (d <= 1e-7) return c;                              // nothing drawn: sky stays as authored
    float u = units(d);
    if (p1.w > 0.5 && p1.w < 1.5) return float4(saturate(u / 100.0), saturate(u / 1000.0), saturate(u / 10000.0), 1);
    if (p1.w > 2.5 && i.uv.x < 0.5) return c;             // PON_HAZE_DEBUG=3: left half without the haze (same frame comparison)
    float4 h = avg.Load(int3(0, 0, 0));
    float back = avg.Load(int3(1, 0, 0)).r;
    float f = 1.0 - exp(-p1.y * max(u - p1.x, 0.0));
    f *= p0.x;
    if (back > 0) f *= 1.0 - smoothstep(back * 0.85, back, u);  // the backdrop (sky, painted mountains): as authored
    f *= 1.0 - smoothstep(p1.z * 0.5, p1.z, u);           // very far (sky domes past the sky distance): as authored
    f *= smoothstep(0.004, 0.03, h.a);                    // too little far in view to know its colour: none
    return float4(lerp(c.rgb, h.rgb, f), c.a);
}
)";

// LOCAL (PON): volumetric light from the light sources (research\light_shafts.md). Each light panel hangs a soft frustum of
// light straight down (world down) into the room; a half size pass ray marches every frustum along the view ray up to the
// scene depth, so anything nearer hides it and it stops at floors, walls and desks; a full size pass brings it up with the
// depth (no halo round people) and adds it to the scene. Never from screen brightness: only the light draws make volumes.
// q0 1/w, 1/h (full size), guest w, h; q1 w buffer zparams x, y, haze gain, time; q2..q4 camera rays (inverse rows);
// q5 camera, volume count; q6, q8, q9 the light draw's rows x', y', w' (point -> guest pixel * w, w); q7 default colour, dust;
// q10 pool gain, half size w, h, debug; q12 on: 4 per volume (centre, length; a axis, spread; b axis, gain; down, 1/(D.N))
inline constexpr const char* kShaftsHlsl = R"(
cbuffer P : register(b1) { float4 q[136]; };
Texture2D img : register(t0);
Texture2D lt : register(t1);
Texture2D<float> zb : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
#define VB 12
// the view w of the depth at uv: reversed w buffer depth d = zx * (zy / w - 1); nothing drawn is far away
float wat(float2 uv) {
    float d = zb.SampleLevel(ps, uv, 0);
    return d <= 1e-7 ? 1e7 : q[1].x * q[1].y / (d + q[1].x);
}
float3 ray(float2 uv) {
    float3 g = float3(uv * q[0].zw, 1);
    return float3(dot(q[2].xyz, g), dot(q[3].xyz, g), dot(q[4].xyz, g));
}
float hash3(float3 p) { p = frac(p * 0.1031); p += dot(p, p.zyx + 31.32); return frac((p.x + p.y) * p.z); }
float noise3(float3 x) {
    float3 i = floor(x), f = frac(x);
    f = f * f * (3 - 2 * f);
    return lerp(lerp(lerp(hash3(i), hash3(i + float3(1, 0, 0)), f.x), lerp(hash3(i + float3(0, 1, 0)), hash3(i + float3(1, 1, 0)), f.x), f.y),
                lerp(lerp(hash3(i + float3(0, 0, 1)), hash3(i + float3(1, 0, 1)), f.x), lerp(hash3(i + float3(0, 1, 1)), hash3(i + 1), f.x), f.y), f.z);
}
// volume b at X: soft across (u, v), fading in just under the panel and out toward its end
float beam(float3 X, int b) {
    float4 a0 = q[VB + b * 4], a1 = q[VB + 1 + b * 4], a2 = q[VB + 2 + b * 4], a3 = q[VB + 3 + b * 4];
    float3 N = normalize(cross(a1.xyz, a2.xyz));
    float3 Y = X - a0.xyz;
    float s = dot(Y, N) * a3.w;
    float t = s / a0.w;
    if (t < 0 || t > 1) return 0;
    float3 lat = Y - a3.xyz * s;
    float e = 1 + a1.w * t;
    float u = dot(lat, a1.xyz) / (dot(a1.xyz, a1.xyz) * e), v = dot(lat, a2.xyz) / (dot(a2.xyz, a2.xyz) * e);
    float side = (1 - smoothstep(0.15, 1.0, abs(u))) * (1 - smoothstep(0.15, 1.0, abs(v)));
    return side * smoothstep(0, 0.1, t) * pow(1 - t, 1.3) / e;
}
// the ray's w range inside volume b (s from 0 to the length, the sides at their widest)
float2 span(float3 C, float3 R, int b) {
    float4 a0 = q[VB + b * 4], a1 = q[VB + 1 + b * 4], a2 = q[VB + 2 + b * 4], a3 = q[VB + 3 + b * 4];
    float3 N = normalize(cross(a1.xyz, a2.xyz));
    float2 r = float2(0, 1e8);
    float e = 1 + a1.w;
    float3 Y0 = C - a0.xyz;
    float s0 = dot(Y0, N) * a3.w, s1 = dot(R, N) * a3.w;
    float3 l0 = Y0 - a3.xyz * s0, l1 = R - a3.xyz * s1;
    float3 lo = float3(0, -1, -1), hi = float3(a0.w, 1, 1);
    float3 v0 = float3(s0, dot(l0, a1.xyz) / (dot(a1.xyz, a1.xyz) * e), dot(l0, a2.xyz) / (dot(a2.xyz, a2.xyz) * e));
    float3 v1 = float3(s1, dot(l1, a1.xyz) / (dot(a1.xyz, a1.xyz) * e), dot(l1, a2.xyz) / (dot(a2.xyz, a2.xyz) * e));
    [unroll] for (int k = 0; k < 3; k++) {
        if (abs(v1[k]) < 1e-9) {
            if (v0[k] < lo[k] || v0[k] > hi[k]) return float2(1, 0);
            continue;
        }
        float t0 = (lo[k] - v0[k]) / v1[k], t1 = (hi[k] - v0[k]) / v1[k];
        r = float2(max(r.x, min(t0, t1)), min(r.y, max(t0, t1)));
    }
    return r;
}
// the panel's own colour where it is seen (not hidden), as a tint; the default light colour otherwise
float3 tint(int b) {
    float3 P = q[VB + b * 4].xyz;
    float w = dot(q[9].xyz, P) + q[9].w;
    float3 def = q[7].rgb;
    if (w <= 0) return def;
    float2 uv = float2(dot(q[6].xyz, P) + q[6].w, dot(q[8].xyz, P) + q[8].w) / w / q[0].zw;
    if (any(uv != saturate(uv)) || wat(uv) < w * 0.97) return def;
    float3 c = img.SampleLevel(ls, uv, 0).rgb;
    float m = max(max(c.r, c.g), max(c.b, 0.3));
    return lerp(def, saturate(c / m), 0.6);
}
// half size: the light in the air along the view ray (rgb) and the view w here (a), for the depth aware upsample
float4 vol(O i) : SV_Target {
    float2 uv = i.uv;
    float ws = wat(uv);
    float3 R = ray(uv), C = q[5].xyz;
    float rl = length(R);
    float j = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    float3 Xs = C + R * ws;
    float2 px = q[0].xy * 2;
    float3 Xx = C + ray(uv + float2(px.x, 0)) * wat(uv + float2(px.x, 0));
    float3 Xy = C + ray(uv + float2(0, px.y)) * wat(uv + float2(0, px.y));
    float3 n = normalize(cross(Xx - Xs, Xy - Xs) + 1e-12);
    float3 col = 0;
    int count = int(q[5].w);
    for (int b = 0; b < count; b++) {
        float4 a0 = q[VB + b * 4], a1 = q[VB + 1 + b * 4], a2 = q[VB + 2 + b * 4], a3 = q[VB + 3 + b * 4];
        float2 r = span(C, R, b);
        r.y = min(r.y, ws);
        r.x = max(r.x, 0);
        float size = length(a1.xyz) + length(a2.xyz);
        float scatter = 0, patch = 0;
        if (r.y > r.x && q[1].z > 0) {
            float dw = (r.y - r.x) / 8, acc = 0;
            [unroll] for (int k = 0; k < 8; k++) {
                float3 X = C + R * (r.x + dw * (k + j));
                float dust = noise3(X / (size * 0.4) + float3(0.03, -0.08, 0.02) * q[1].w) * 0.6 + 0.7;
                dust *= lerp(1, noise3(X / (size * 0.07) - float3(0.0, 0.15, 0.07) * q[1].w) * 1.2 + 0.4, q[7].w);
                acc += beam(X, b) * dust;
            }
            scatter = acc * dw * rl / size;
        }
        // where the light lands: a soft pool on surfaces that face up into it
        float3 N = normalize(cross(a1.xyz, a2.xyz));
        float s = dot(Xs - a0.xyz, N) * a3.w;
        float t = s / a0.w;
        if (q[10].x > 0 && t > 0.15 && t < 1.1) {
            float3 lat = Xs - a0.xyz - a3.xyz * s;
            float e = 1 + a1.w * min(t, 1);
            float u = dot(lat, a1.xyz) / (dot(a1.xyz, a1.xyz) * e), v = dot(lat, a2.xyz) / (dot(a2.xyz, a2.xyz) * e);
            float box = (1 - smoothstep(0.2, 1.1, abs(u))) * (1 - smoothstep(0.2, 1.1, abs(v)));
            patch = box * smoothstep(0.15, 0.4, t) * (1 - smoothstep(0.95, 1.1, t)) * abs(dot(n, a3.xyz)) / e;
        }
        if (scatter + patch > 0) col += tint(b) * (scatter * q[1].z + patch * q[10].x) * a2.w;
    }
    // a little noise against banding
    col += (j - 0.5) / 255.0 * saturate(col * 64);
    return float4(col, min(ws, 60000));
}
// full size: the half size light, weighted toward the samples at this pixel's depth, added over the scene
float4 volmix(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    float w0 = min(wat(i.uv), 60000);
    float2 p = i.uv * q[10].yz - 0.5;
    int2 b = int2(floor(p));
    float2 f = p - b;
    float3 sum = 0;
    float tot = 0;
    [unroll] for (int k = 0; k < 4; k++) {
        int2 o = int2(k & 1, k >> 1);
        float4 s = lt.Load(int3(clamp(b + o, int2(0, 0), int2(q[10].yz) - 1), 0));
        float bl = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
        float wt = bl * (exp(-abs(s.a - w0) / (0.04 * w0 + 1)) + 1e-3);
        sum += s.rgb * wt;
        tot += wt;
    }
    float3 l = sum / max(tot, 1e-6);
    float3 c = m.rgb + l * (1 - saturate(m.rgb) * 0.6);
    if (q[10].w < 0) c = i.uv.x < 0.5 ? saturate(l * 4) : c;  // PON_SHAFT_DEBUG: the light alone, 4x, on the left half
    return float4(saturate(c), m.a);
}
)";

// LOCAL (PON): weather (research\fx_change_plan.md M5, M7). One pass over the finished scene, before the HUD.
// Wet look: where the depth says the surface faces up (ground), darker and a little more saturated with a glossy lift on
// the bright parts; the amount ramps in only in levels that draw rain cards. Lightning kick: an exposure lift and a small
// bloom of the brightest pixels for the few frames the game's lightning card is drawn. Nothing is drawn over the picture.
// p0: wet amount, flash amount, zparams x, y; p1: aspect, 1/w, 1/h, debug (1 = the ground mask in red).
inline constexpr const char* kWeatherHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
Texture2D<float> zb : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float wdepth(float2 uv) {
    float d = zb.SampleLevel(ps, uv, 0);
    return d > 1e-7 ? p0.w * p0.z / (d + p0.z) : 0;
}
float3 viewpos(float2 uv, float w) {
    return float3((uv.x * 2 - 1) * p1.x, (1 - uv.y * 2), 1) * w * 0.65;
}
float4 weather(O i) : SV_Target {
    float4 c = img.SampleLevel(ls, i.uv, 0);
    float wet = p0.x, kick = p0.y;
    float3 rgb = c.rgb;
    float mask = 0;
    if (wet > 0.001) {
        float w = wdepth(i.uv);
        float2 dx = float2(p1.y * 2, 0), dy = float2(0, p1.z * 2);
        float wl = wdepth(i.uv - dx), wr = wdepth(i.uv + dx), wu = wdepth(i.uv - dy), wd = wdepth(i.uv + dy);
        // one flat surface: both sides agree with the plane through the middle (a plane is linear in 1/w, near enough here)
        bool flat = w > 0 && wl > 0 && wr > 0 && wu > 0 && wd > 0 &&
                    abs(wl + wr - 2 * w) < 0.012 * w && abs(wu + wd - 2 * w) < 0.012 * w;
        if (flat) {
            float3 a = viewpos(i.uv + dx, wr) - viewpos(i.uv - dx, wl);
            float3 b = viewpos(i.uv - dy, wu) - viewpos(i.uv + dy, wd);  // up the picture
            float3 n = cross(b, a);
            if (n.z > 0) n = -n;
            n = normalize(n);
            mask = smoothstep(0.62, 0.86, n.y);
        }
        mask *= wet;
        float l = dot(rgb, float3(0.299, 0.587, 0.114));
        float3 wetc = lerp(l.xxx, rgb, 1.12) * 0.80;                                  // darker, richer
        wetc += smoothstep(0.30, 0.85, l) * 0.11 * float3(0.80, 0.92, 1.0);         // the bright parts shine
        rgb = lerp(rgb, wetc, mask);
    }
    if (kick > 0.001) {
        float3 hi = 0;
        [unroll] for (int k = 0; k < 16; k++) {
            float a = k * 0.3927, r = (k & 1) ? 0.045 : 0.018;
            float3 s = img.SampleLevel(ls, i.uv + float2(cos(a) / p1.x, sin(a)) * r, 0).rgb;
            hi += max(s - 0.45, 0);
        }
        hi /= 16;
        rgb = rgb * (1 + 0.28 * kick) + hi * 1.1 * kick + 0.035 * kick;
    }
    if (p1.w > 0.5) rgb = lerp(c.rgb, float3(1, 0, 0), mask);
    return float4(saturate(rgb), c.a);
}
)";

// LOCAL (PON): camera motion vectors (research/dlss_plan.md stage A, upscale_inputs.h). Written for this port. Each scene pixel's
// point is rebuilt from the reversed w buffer depth (w = zx * zy / (d + zx), research/light_shafts.md) with this frame's
// anchor world-view-projection M (rows x, y, w: guest pixel = c-96.xy * (x / w) + c-95.xy, w buffer = c-96.w * w), then
// projected with the same draw's M last real frame. Pixels nothing drew (d = 0, the sky) are directions: rotation only.
// q0 / q1: c-96.xy, c-95.xy this / last frame; q2: guest pixels per host pixel xy, zx, zy; q3: c-96.w, debug scale;
// q4..q6: inverse of M's rows x, y, w (xyz part); q7: their translation; q8..q11: last frame's M rows x, y, z, w.
// mv: RG16F, host (render) pixels, from this frame's position to last frame's. zcopy: the raw depth as R32F.
// mvdebug: t0 the scene, t1 the motion; direction as hue, length as strength (q3.y pixels = full).
inline constexpr const char* kMotionHlsl = R"(
cbuffer P : register(b1) { float4 q[136]; };
Texture2D<float> zb : register(t0);
Texture2D<float2> mvt : register(t1);
Texture2D img : register(t2);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 inv3(float3 v) { return float3(dot(q[4].xyz, v), dot(q[5].xyz, v), dot(q[6].xyz, v)); }
float4 mv(O i) : SV_Target {
    float2 px = i.p.xy;
    float2 X = (px * q[2].xy - q[0].zw) / q[0].xy;
    float d = zb.Load(int3(px, 0));
    float4 hp;
    if (d <= 1e-7) {
        // nothing drawn outside the shader's own viewport: the letterbox bars of a cutscene, not sky (IMAX draws the scene there)
        if (any(abs(X) > 1.0)) return 0;
        float3 dir = inv3(float3(X, 1));
        hp = float4(dot(q[8].xyz, dir), dot(q[9].xyz, dir), 0, dot(q[11].xyz, dir));
    } else {
        float W = q[2].z * q[2].w / (d + q[2].z) / q[3].x;
        float4 P = float4(inv3(float3(X * W, W) - q[7].xyz), 1);
        hp = float4(dot(q[8], P), dot(q[9], P), 0, dot(q[11], P));
    }
    if (hp.w <= 1e-6) return 0;
    float2 g = hp.xy / hp.w * q[1].xy + q[1].zw;
    return float4(g / q[2].xy - px, 0, 0);
}
float zcopy(O i) : SV_Target { return zb.Load(int3(i.p.xy, 0)); }
float3 hue(float h) { return saturate(abs(frac(h + float3(0, 2, 1) / 3) * 6 - 3) - 1); }
float4 mvdebug(O i) : SV_Target {
    float2 m = mvt.Load(int3(i.p.xy, 0));
    float3 c = img.Load(int3(i.p.xy, 0)).rgb;
    float a = saturate(length(m) / q[3].y);
    float3 col = hue(atan2(m.y, m.x) / 6.2831853 + 0.5);
    return float4(lerp(c * 0.35, col, a * 0.85), 1);
}
)";

// LOCAL (PON) agent/hud (research/hud_status.md): the HUD layer is two RGBA16F targets, C (what the HUD adds) and T (how much
// of the scene shows through, per channel), so that picture = C + T * scene for every blend the HUD uses that is linear in
// the target. merge: over the base in t0 (same size as the target); premul: the layer as premultiplied RGBA for the
// upscalers; scale: t0 stretched over the target (linear). q[0].x = 1 when the layer is the target's size (exact loads)
inline constexpr const char* kHudHlsl = R"(
cbuffer P : register(b1) { float4 q[2]; };
Texture2D base : register(t0);
Texture2D<float4> hc : register(t1);
Texture2D<float4> ht : register(t2);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
void layer(O i, out float3 c, out float3 t) {
    if (q[0].x > 0.5) {
        c = hc.Load(int3(i.p.xy, 0)).rgb;
        t = ht.Load(int3(i.p.xy, 0)).rgb;
    } else {
        c = hc.SampleLevel(ls, i.uv, 0).rgb;
        t = ht.SampleLevel(ls, i.uv, 0).rgb;
    }
}
float4 merge(O i) : SV_Target {
    float4 b = base.Load(int3(i.p.xy, 0));
    float3 c, t;
    layer(i, c, t);
    return float4(c + t * b.rgb, b.a);
}
float4 premul(O i) : SV_Target {
    float3 c, t;
    layer(i, c, t);
    return float4(c, saturate(1 - (t.r + t.g + t.b) / 3));
}
float4 scale(O i) : SV_Target { return float4(base.SampleLevel(ls, i.uv, 0).rgb, 1); }
)";

}  // namespace gpu
