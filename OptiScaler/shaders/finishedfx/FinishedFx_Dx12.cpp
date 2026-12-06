#include "pch.h"

#include "FinishedFx_Dx12.h"

#include <Config.h>

#include <algorithm>
#include <functional>
#include <cmath>
#include <string>
#include <wrl/client.h>

namespace
{
const char* kCommon = R"(
Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
cbuffer Params : register(b0)
{
    uint W; uint H; uint Flags; uint Pad0;        // Flags: 1 HDR, 2 depth inverted, 4 reset, 8 mask present
    uint RegX; uint RegY; uint RegW; uint RegH;   // depth or motion region in its texture
    float A0; float A1; float A2; float A3;       // per shader
    float B0; float B1; float B2; float B3;
    float C0; float C1; float C2; float C3;
};
float3 Disp(float3 c) { return (Flags & 1u) != 0 ? max(c, 0.0) / (1.0 + max(c, 0.0)) : saturate(c); }
float3 FromDisp(float3 d) { return (Flags & 1u) != 0 ? d / max(1.0 - d, 1e-4) : d; }
float Luma(float3 d) { return dot(d, float3(0.2126, 0.7152, 0.0722)); }
uint2 Reg(float2 uv) { return uint2(RegX, RegY) + min(uint2(uv * float2(RegW, RegH)), uint2(RegW - 1, RegH - 1)); }
)";

// Mask in u0 (R32_FLOAT): 1 = HUD. T0 now, T1 one frame ago, T2 motion vectors (A0, A1 their scale to pixels).
const char* kHudLearn = R"(
RWTexture2D<float> Mask : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    if ((Flags & 4u) != 0) { Mask[id.xy] = 0.0; return; }
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    const float2 mv = T2.Load(int3(Reg(uv), 0)).xy * float2(A0, A1);
    const bool moved = length(mv) > 0.75;
    float m = Mask[id.xy];
    if (moved)
    {
        const float3 d = abs(Disp(T0.Load(int3(id.xy, 0)).rgb) - Disp(T1.Load(int3(id.xy, 0)).rgb));
        const bool same = max(d.r, max(d.g, d.b)) < 0.015;
        m = lerp(m, same ? 1.0 : 0.0, same ? 0.06 : 0.25);
    }
    Mask[id.xy] = m;
}
)";

// The mask of a small neighbourhood (thin HUD lines and text edges), softened
const char* kHudWeight = R"(
float HudWeight(uint2 p, Texture2D<float4> mask)
{
    float m = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x)
            m = max(m, mask.Load(int3(clamp(int2(p) + int2(x, y), int2(0, 0), int2(W - 1, H - 1)), 0)).x);
    return smoothstep(0.35, 0.7, m);
}
)";

// T0 the effect, T1 before it, T2 the mask
const char* kHudRestore = R"(
RWTexture2D<float4> Dst : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float h = HudWeight(id.xy, T2);
    Dst[id.xy] = lerp(T0.Load(int3(id.xy, 0)), T1.Load(int3(id.xy, 0)), h);
}
)";

// In place: Dst holds the effect and gets the HUD back from T1 (before it) where the mask T2 says so. Every pixel is
// read and written by its own thread only, so no copy is needed.
const char* kHudRestoreInPlace = R"(
RWTexture2D<float4> Dst : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float h = HudWeight(id.xy, T2);
    if (h <= 0.0) return;
    Dst[id.xy] = lerp(Dst[id.xy], T1.Load(int3(id.xy, 0)), h);
}
)";

// T0 colour, T1 depth, T2 mask. A: haze on, strength, density, -; B: night on, strength, level, -;
// C: halation on, strength, threshold, vignette strength (0 = off)
const char* kRealism = R"(
RWTexture2D<float4> Dst : register(u0);
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d; // ~ near / distance
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    float3 d = Disp(c4.rgb);
    const float keep = (Flags & 8u) != 0 ? HudWeight(id.xy, T2) : 0.0; // 1 = HUD: untouched
    const float3 original = d;

    // Aerial perspective: toward the sky's colour with distance (the sky itself, at infinity, is left as it is)
    if (A0 > 0.5)
    {
        const float w = DepthNear(uv);
        if (w > 1e-7)
        {
            const float k = exp2(lerp(-19.0, -11.0, saturate(A2)));
            const float haze = (1.0 - exp(-k / w)) * saturate(A1);
            float3 sky = 0.0;
            [unroll] for (int i = 0; i < 8; ++i)
                sky += Disp(T0.Load(int3(int((i + 0.5) / 8.0 * W), int(H * 0.12), 0)).rgb);
            sky /= 8.0;
            // Haze is brighter and paler than the distant scene: a light, desaturated version of the sky
            const float3 hazeColour = lerp(float3(Luma(sky), Luma(sky), Luma(sky)), sky, 0.6) * 0.9 + 0.05;
            d = lerp(d, hazeColour, saturate(haze));
        }
    }

    // Night vision: in the dark the eye loses colour and sees a little blue (the Purkinje shift)
    if (B0 > 0.5)
    {
        const float l = Luma(d);
        const float dark = (1.0 - smoothstep(0.0, max(B2, 0.01), l)) * saturate(B1);
        const float3 scotopic = l * float3(0.86, 0.95, 1.18);
        d = lerp(d, scotopic, dark);
    }

    // Halation: a warm glow around bright lights (light scattering in lens and eye)
    if (C0 > 0.5)
    {
        float3 glow = 0.0;
        const float r = H * 0.012;
        const float golden = 2.39996323;
        [loop] for (int i = 0; i < 16; ++i)
        {
            const float rr = sqrt((i + 0.5) / 16.0) * r;
            const float a = i * golden;
            const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * rr), int2(0, 0), int2(W - 1, H - 1));
            const float3 s = Disp(T0.Load(int3(p, 0)).rgb);
            glow += s * saturate((Luma(s) - C2) / max(1.0 - C2, 0.05));
        }
        glow /= 16.0;
        d += glow * float3(1.0, 0.82, 0.62) * saturate(C1);
    }

    // Vignette: a gentle fall of light toward the corners
    if (C3 > 0.0)
    {
        const float2 q = (uv - 0.5) * float2(float(W) / float(H), 1.0);
        const float r2 = dot(q, q) / (0.25 * (float(W) * float(W) / (float(H) * float(H)) + 1.0));
        d *= 1.0 - saturate(C3) * smoothstep(0.15, 1.0, r2);
    }

    d = lerp(saturate(d), original, keep);
    Dst[id.xy] = float4(FromDisp(d), c4.a);
}
)";

// T0 colour, T1 depth, U0 sun (1x1): x, y (uv), strength, valid. Reg = depth region.
const char* kSunFind = R"(
RWTexture2D<float4> Sun : register(u0);
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d;
}
[numthreads(1, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    float2 acc = 0.0;
    float2 acc2 = 0.0;
    float wsum = 0.0;
    float skyLuma = 0.0;
    float skyCount = 0.0;
    float3 colour = 0.0;
    [loop] for (int y = 0; y < 18; ++y)
    {
        [loop] for (int x = 0; x < 32; ++x)
        {
            const float2 uv = (float2(x, y) + 0.5) / float2(32.0, 18.0);
            const float3 c = Disp(T0.Load(int3(int(uv.x * W), int(uv.y * H), 0)).rgb);
            const bool sky = DepthNear(uv) < 1e-6;
            const float l = Luma(c);
            const float w = sky ? pow(saturate((l - 0.8) / 0.2), 3.0) : 0.0;
            if (sky) { skyLuma += l; skyCount += 1.0; }
            acc += uv * w;
            acc2 += uv * uv * w;
            colour += c * w;
            wsum += w;
        }
    }
    // A sun is a small bright spot that stands out of the sky around it; a bright overcast sky is wide and even
    float4 now = float4(0.5, 0.5, 0.0, 0.0);
    if (wsum > 0.05)
    {
        const float2 mean = acc / wsum;
        const float2 var = max(acc2 / wsum - mean * mean, 0.0);
        const float spread = sqrt(var.x + var.y);              // in screen fractions
        const float compact = saturate(1.0 - spread / 0.12);
        const float standOut = skyCount > 0.0 ? saturate((1.0 - skyLuma / skyCount) * 3.0) : 0.0;
        now = float4(mean, saturate(wsum / 6.0) * compact * standOut, 1.0);
    }
    // Follow softly: the position and strength ease toward this frame's, so turning does not make it jump
    const float4 prev = Sun[uint2(0, 0)];
    const bool prevValid = prev.w > 0.5 && all(isfinite(prev));
    float4 o = now;
    if (prevValid && (Flags & 4u) == 0)
    {
        const float k = now.w > 0.5 ? 0.12 : 0.08;
        o.xy = now.w > 0.5 ? lerp(prev.xy, now.xy, k) : prev.xy;
        o.z = lerp(prev.z, now.z, k);
        o.w = o.z > 0.002 ? 1.0 : 0.0;
    }
    Sun[uint2(0, 0)] = o;
}
)";

// Ambient occlusion and god rays as amounts: occlusion 0..1, rays as the light to add. Shared by the full-resolution
// light pass and the half-resolution one. T0 colour, T1 depth, T3 sun.
const char* kLightParts = R"(
float DepthNear(float2 uv)
{
    const float d = T1.Load(int3(Reg(uv), 0)).x;
    return (Flags & 2u) != 0 ? d : 1.0 - d;
}
float Occlusion(float2 uv, float noise)
{
    const float wc = DepthNear(uv);
    if (wc <= 1e-7) return 0.0;
    const float rpx = lerp(0.008, 0.045, saturate(A2)) * H;
    float occ = 0.0;
    [unroll] for (int i = 0; i < 6; ++i)
    {
        const float a = (i + noise) * 0.5235988; // spread over half a turn
        const float r = (0.35 + 0.65 * frac(noise + i * 0.618)) * rpx;
        const float2 o = float2(cos(a), sin(a)) * r / float2(W, H);
        const float w1 = DepthNear(saturate(uv + o));
        const float w2 = DepthNear(saturate(uv - o));
        // relative nearness: (z_c - z_s) / z_c = 1 - w_c / w_s
        const float n1 = w1 > 1e-7 ? 1.0 - wc / w1 : -1.0;
        const float n2 = w2 > 1e-7 ? 1.0 - wc / w2 : -1.0;
        const float n = min(n1, n2);
        occ += saturate(n * 12.0) * (1.0 - smoothstep(0.2, 0.45, max(n1, n2)));
    }
    return occ / 6.0;
}
float Rays(float2 uv, float noise)
{
    const float4 sun = T3.Load(int3(0, 0, 0));
    if (!(sun.w > 0.5 && sun.z > 0.0)) return 0.0;
    const float2 toSun = sun.xy - uv;
    const int steps = 24;
    const float2 stepUv = toSun * lerp(0.3, 1.0, saturate(C2)) / steps;
    float2 p = uv + stepUv * noise;
    float rays = 0.0;
    float decay = 1.0;
    float skySteps = 0.0;
    [loop] for (int i = 0; i < steps; ++i)
    {
        const float3 s = Disp(T0.Load(int3(int(saturate(p.x) * (W - 1)), int(saturate(p.y) * (H - 1)), 0)).rgb);
        const bool sky = DepthNear(saturate(p)) < 1e-6;
        rays += sky ? saturate((Luma(s) - 0.6) / 0.4) * decay : 0.0;
        skySteps += sky ? 1.0 : 0.0;
        decay *= 0.95;
        p += stepUv;
    }
    rays /= steps;
    // Shafts only where light comes through gaps: open sky all the way (or no sky at all) gives none
    const float f = skySteps / steps;
    rays *= saturate(4.0 * f * (1.0 - f));
    // and not on the sky itself, only in the air in front of things
    rays *= DepthNear(uv) < 1e-6 ? 0.15 : 1.0;
    const float dist = length(toSun * float2(float(W) / float(H), 1.0));
    const float fall = saturate(1.0 - dist * 0.8);
    return rays * fall * sun.z * saturate(C1) * 1.5;
}
)";

// Half resolution: one value per 2x2 block. Half (u0): occlusion, rays, depth (DepthNear), -
const char* kLightHalf = R"(
RWTexture2D<float4> Half : register(u0);
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    const uint hw = (W + 1) / 2, hh = (H + 1) / 2;
    if (id.x >= hw || id.y >= hh) return;
    const float2 uv = saturate((float2(id.xy) * 2.0 + 1.0) / float2(W, H));
    const float noise = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));
    const float occ = A0 > 0.5 ? Occlusion(uv, noise) : 0.0;
    const float rays = C0 > 0.5 ? Rays(uv, noise) : 0.0;
    Half[id.xy] = float4(occ, rays, DepthNear(uv), 0.0);
}
)";

// T0 colour, T1 depth, T2 mask, T3 sun (or, Flags 16, the half-resolution occlusion and rays). A: ao on, strength,
// radius, -; B: clarity on, strength, figures only, -; C: rays on, strength, length, -
const char* kLight = R"(
RWTexture2D<float4> Dst : register(u0);
// The half-resolution values at this pixel: the four nearest, each by its distance and by how alike its depth is,
// so a value never bleeds across an edge (a figure against the sky keeps a clean outline)
float2 FromHalf(uint2 px, float wc)
{
    const int hw = int((W + 1) / 2), hh = int((H + 1) / 2);
    const float2 hp = (float2(px) + 0.5) * 0.5 - 0.5;
    const int2 b = int2(floor(hp));
    const float2 f = hp - float2(b);
    float2 sum = 0.0;
    float wsum = 0.0;
    float2 nearest = 0.0;
    float best = -1.0;
    [unroll] for (int y = 0; y <= 1; ++y)
        [unroll] for (int x = 0; x <= 1; ++x)
        {
            const int2 q = clamp(b + int2(x, y), int2(0, 0), int2(hw - 1, hh - 1));
            const float4 s = T3.Load(int3(q, 0));
            const float bw = (x == 1 ? f.x : 1.0 - f.x) * (y == 1 ? f.y : 1.0 - f.y);
            const float rel = abs(s.z - wc) / max(max(s.z, wc), 1e-7);
            const float w = bw * exp(-rel * 24.0) + 1e-6 * bw;
            sum += s.xy * w;
            wsum += w;
            const float like = 1.0 - rel;
            if (like > best) { best = like; nearest = s.xy; }
        }
    return wsum > 1e-5 ? sum / wsum : nearest;
}
float SkinWeight(float3 d)
{
    const float y = dot(d, float3(0.299, 0.587, 0.114));
    const float cb = (d.b - y) * 0.564;
    const float cr = (d.r - y) * 0.713;
    const float inCr = smoothstep(0.02, 0.05, cr) * (1.0 - smoothstep(0.16, 0.2, cr));
    const float inCb = smoothstep(-0.16, -0.12, cb) * (1.0 - smoothstep(-0.01, 0.02, cb));
    const float lit = smoothstep(0.12, 0.2, y) * (1.0 - smoothstep(0.92, 0.98, y));
    return inCr * inCb * lit;
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    float3 d = Disp(c4.rgb);
    const float3 original = d;
    const float keep = (Flags & 8u) != 0 ? HudWeight(id.xy, T2) : 0.0;
    const float noise = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715))));

    // Ambient occlusion (pairs of opposite samples: a crease darkens only where both sides come nearer than the
    // centre, so a plain slope does not grey itself) and god rays; at half resolution when Flags 16 says so
    float2 parts = 0.0;
    if (A0 > 0.5 || C0 > 0.5)
    {
        if ((Flags & 16u) != 0)
            parts = FromHalf(id.xy, DepthNear(uv));
        else
            parts = float2(A0 > 0.5 ? Occlusion(uv, noise) : 0.0, C0 > 0.5 ? Rays(uv, noise) : 0.0);
    }
    if (A0 > 0.5)
        d *= 1.0 - saturate(A1) * parts.x * 0.85;

    // Clarity: local contrast of mid-sized detail, strongest in the midtones
    if (B0 > 0.5)
    {
        float3 blur = 0.0;
        [unroll] for (int i = 0; i < 12; ++i)
        {
            const float a = (i + noise) * 2.39996323;
            const float r = (i < 6 ? 5.0 : 11.0) * H / 1080.0;
            const int2 p = clamp(int2(float2(id.xy) + float2(cos(a), sin(a)) * r), int2(0, 0), int2(W - 1, H - 1));
            blur += Disp(T0.Load(int3(p, 0)).rgb);
        }
        blur /= 12.0;
        const float l = Luma(d);
        const float mid = 1.0 - abs(l * 2.0 - 1.0);
        const float where = B2 > 0.5 ? SkinWeight(d) : 1.0;
        d += (Disp(c4.rgb) - blur) * saturate(B1) * mid * where;
    }

    // God rays: marched toward the brightest sky, gathering the bright sky on the way (Rays)
    if (C0 > 0.5)
        d += parts.y * float3(1.0, 0.93, 0.8);

    d = lerp(saturate(d), original, keep);
    Dst[id.xy] = float4(FromDisp(d), c4.a);
}
)";

// T0 colour. A: threshold, radius (pixels), frame
const char* kDeband = R"(
RWTexture2D<float4> Dst : register(u0);
float Hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = T0.Load(int3(id.xy, 0));
    const float3 c = Disp(c4.rgb);
    const float h = Hash(float2(id.xy) + A2 * 0.618);
    const float r = A1 * (0.5 + 0.5 * h);
    const float a = h * 6.2831853;
    float3 acc = 0.0;
    bool isFlat = true;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        const float aa = a + i * 1.5707963;
        const int2 p = clamp(int2(float2(id.xy) + float2(cos(aa), sin(aa)) * r), int2(0, 0), int2(W - 1, H - 1));
        const float3 s = Disp(T0.Load(int3(p, 0)).rgb);
        const float3 dd = abs(s - c);
        isFlat = isFlat && max(dd.r, max(dd.g, dd.b)) < A0;
        acc += s;
    }
    float3 o = isFlat ? acc * 0.25 : c;
    // A fine dither, about one step of 8-bit, keeps the smoothed gradient from banding again
    o += (Hash(float2(id.yx) + A2 * 1.37) - 0.5) / 255.0;
    Dst[id.xy] = float4(FromDisp(saturate(o)), c4.a);
}
)";

struct FxConstants
{
    uint32_t W, H, Flags, Pad0;
    uint32_t RegX, RegY, RegW, RegH;
    float A[4];
    float B[4];
    float C[4];
    uint32_t Pad[44];
};
static_assert(sizeof(FxConstants) == 256);
} // namespace

FinishedFx_Dx12::FinishedFx_Dx12(std::string InName, ID3D12Device* InDevice) : Shader_Dx12(InName, InDevice)
{
    if (InDevice == nullptr)
        return;
    if (!SetupRootSignature(InDevice, 4, 1, 1))
    {
        LOG_ERROR("[{0}] Failed to setup root signature", _name);
        return;
    }
    _init = InitHeaps(InDevice, _frameHeaps, FINISHEDFX_NUM_OF_HEAPS);
}

FinishedFx_Dx12::~FinishedFx_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;
    DeferredRelease::Release(_hudLearn);
    DeferredRelease::Release(_hudRestore);
    DeferredRelease::Release(_hudRestoreInPlace);
    DeferredRelease::Release(_lightHalf);
    DeferredRelease::Release(_realism);
    DeferredRelease::Release(_sunFind);
    DeferredRelease::Release(_light);
    DeferredRelease::Release(_deband);
    for (int i = 0; i < FINISHEDFX_NUM_OF_HEAPS; i++)
        _frameHeaps[i].ReleaseHeaps();
}

bool FinishedFx_Dx12::Ensure()
{
    if (!_init || _device == nullptr || _failed)
        return false;
    if (_hudLearn && _hudRestore && _hudRestoreInPlace && _realism && _sunFind && _light && _lightHalf && _deband)
        return true;
    const auto make = [&](ID3D12PipelineState** pso, const std::string& body, bool lightParts = false)
    {
        const std::string source = std::string(kCommon) + kHudWeight + (lightParts ? kLightParts : "") + body;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileShader(source.c_str(), "CSMain", "cs_5_0"));
        return blob && CreateComputeShader(_device, _rootSignature, pso, blob.Get(), {});
    };
    if (!make(&_hudLearn, kHudLearn) || !make(&_hudRestore, kHudRestore) ||
        !make(&_hudRestoreInPlace, kHudRestoreInPlace) || !make(&_realism, kRealism) || !make(&_sunFind, kSunFind) ||
        !make(&_light, kLight, true) || !make(&_lightHalf, kLightHalf, true) || !make(&_deband, kDeband))
    {
        LOG_ERROR("[{0}] Realism effects: the shaders could not be made", _name);
        _failed = true;
        return false;
    }
    return true;
}

FrameDescriptorHeap& FinishedFx_Dx12::NextHeap()
{
    _counter = (_counter + 1) % FINISHEDFX_NUM_OF_HEAPS;
    return _frameHeaps[_counter];
}

static void Bind(ID3D12GraphicsCommandList* cmd, ID3D12RootSignature* root, ID3D12PipelineState* pso,
                 FrameDescriptorHeap& heap, uint32_t w, uint32_t h)
{
    ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
    cmd->SetDescriptorHeaps(_countof(heaps), heaps);
    cmd->SetComputeRootSignature(root);
    cmd->SetPipelineState(pso);
    cmd->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
    cmd->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
}

bool FinishedFx_Dx12::LearnHud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* current, ID3D12Resource* previous,
                               ID3D12Resource* motion, ID3D12Resource* mask, const HudSettings& s)
{
    if (!cmd || !current || !previous || !motion || !mask || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, current, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, previous, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, motion, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, current, heap.GetSrvCPU(3));
    CreateUnorderedAccessView(_device, mask, heap.GetUavCPU(0), 0);
    const auto desc = mask->GetDesc();
    const auto md = motion->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.reset ? 4u : 0u);
    const bool region = s.motionW > 0 && s.motionH > 0 && s.motionX + s.motionW <= md.Width &&
                        s.motionY + s.motionH <= md.Height;
    c.RegX = region ? s.motionX : 0;
    c.RegY = region ? s.motionY : 0;
    c.RegW = region ? s.motionW : (uint32_t) md.Width;
    c.RegH = region ? s.motionH : md.Height;
    c.A[0] = s.mvScaleX;
    c.A[1] = s.mvScaleY;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _hudLearn, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::RestoreHud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* effect, ID3D12Resource* before,
                                 ID3D12Resource* mask, ID3D12Resource* out, bool isHdr)
{
    if (!cmd || !effect || !before || !mask || !out || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, effect, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, effect, heap.GetSrvCPU(3));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = isHdr ? 1u : 0u;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _hudRestore, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::RestoreHudInPlace(ID3D12GraphicsCommandList* cmd, ID3D12Resource* effect, ID3D12Resource* before,
                                        ID3D12Resource* mask, bool isHdr)
{
    if (!cmd || !effect || !before || !mask || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, before, heap.GetSrvCPU(3));
    CreateUnorderedAccessView(_device, effect, heap.GetUavCPU(0), 0);
    const auto desc = effect->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = isHdr ? 1u : 0u;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _hudRestoreInPlace, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::Realism(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth,
                              ID3D12Resource* mask, ID3D12Resource* out, const RealismSettings& s)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, depth ? depth : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(3));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    const bool haze = s.haze && depth != nullptr;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.depthInverted ? 2u : 0u) | ((s.haveMask && mask) ? 8u : 0u);
    if (depth)
    {
        const auto dd = depth->GetDesc();
        const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= dd.Width &&
                            s.depthY + s.depthH <= dd.Height;
        c.RegX = region ? s.depthX : 0;
        c.RegY = region ? s.depthY : 0;
        c.RegW = region ? s.depthW : (uint32_t) dd.Width;
        c.RegH = region ? s.depthH : dd.Height;
    }
    else
    {
        c.RegW = c.W;
        c.RegH = c.H;
    }
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    c.A[0] = haze ? 1.0f : 0.0f;
    c.A[1] = clamp01(s.hazeStrength);
    c.A[2] = clamp01(s.hazeDistance);
    c.B[0] = s.night ? 1.0f : 0.0f;
    c.B[1] = clamp01(s.nightStrength);
    c.B[2] = std::clamp(std::isfinite(s.nightLevel) ? s.nightLevel : 0.12f, 0.01f, 0.5f);
    c.C[0] = s.halation ? 1.0f : 0.0f;
    c.C[1] = clamp01(s.halationStrength);
    c.C[2] = std::clamp(std::isfinite(s.halationThreshold) ? s.halationThreshold : 0.8f, 0.3f, 0.98f);
    c.C[3] = s.vignette ? clamp01(s.vignetteStrength) : 0.0f;
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _realism, heap, c.W, c.H);
    return true;
}

bool FinishedFx_Dx12::Light(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth,
                            ID3D12Resource* mask, ID3D12Resource* sun, ID3D12Resource* out, const LightSettings& s,
                            ID3D12Resource* half, const std::function<void()>& afterHalf)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = (s.isHdr ? 1u : 0u) | (s.depthInverted ? 2u : 0u) | ((s.haveMask && mask) ? 8u : 0u);
    if (depth)
    {
        const auto dd = depth->GetDesc();
        const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= dd.Width &&
                            s.depthY + s.depthH <= dd.Height;
        c.RegX = region ? s.depthX : 0;
        c.RegY = region ? s.depthY : 0;
        c.RegW = region ? s.depthW : (uint32_t) dd.Width;
        c.RegH = region ? s.depthH : dd.Height;
    }
    else
    {
        c.RegW = c.W;
        c.RegH = c.H;
    }
    auto clamp01 = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    const bool rays = s.godRays && depth && sun;
    c.A[0] = (s.ao && depth) ? 1.0f : 0.0f;
    c.A[1] = clamp01(s.aoStrength);
    c.A[2] = clamp01(s.aoRadius);
    c.B[0] = s.clarity ? 1.0f : 0.0f;
    c.B[1] = clamp01(s.clarityStrength);
    c.B[2] = s.clarityFiguresOnly ? 1.0f : 0.0f;
    c.C[0] = rays ? 1.0f : 0.0f;
    c.C[1] = clamp01(s.godRaysStrength);
    c.C[2] = clamp01(s.godRaysLength);

    // Half resolution for occlusion and rays: the half texture must be (W+1)/2 x (H+1)/2, in UNORDERED_ACCESS
    bool useHalf = half != nullptr && depth != nullptr && (c.A[0] > 0.5f || c.C[0] > 0.5f);
    if (useHalf)
    {
        const auto hd = half->GetDesc();
        useHalf = hd.Width == (c.W + 1) / 2 && hd.Height == (c.H + 1) / 2;
    }

    if (rays)
    {
        FrameDescriptorHeap& heap = NextHeap();
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, depth, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(3));
        CreateUnorderedAccessView(_device, sun, heap.GetUavCPU(0), 0);
        if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
            return false;
        ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
        cmd->SetDescriptorHeaps(_countof(heaps), heaps);
        cmd->SetComputeRootSignature(_rootSignature);
        cmd->SetPipelineState(_sunFind);
        cmd->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
        cmd->Dispatch(1, 1, 1);
        const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(sun, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toRead);
    }

    if (useHalf)
    {
        FrameDescriptorHeap& heap = NextHeap();
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, depth, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
        CreateShaderResourceView(_device, rays ? sun : in, heap.GetSrvCPU(3));
        CreateUnorderedAccessView(_device, half, heap.GetUavCPU(0), 0);
        if (CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        {
            Bind(cmd, _rootSignature, _lightHalf, heap, (c.W + 1) / 2, (c.H + 1) / 2);
            const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            cmd->ResourceBarrier(1, &toRead);
            c.Flags |= 16u;
        }
        else
            useHalf = false;
    }
    if (afterHalf)
        afterHalf();

    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, depth ? depth : in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, mask ? mask : in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, useHalf ? half : (rays ? sun : in), heap.GetSrvCPU(3));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const bool ok = CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0));
    if (ok)
        Bind(cmd, _rootSignature, _light, heap, c.W, c.H);
    if (useHalf)
    {
        const auto back = CD3DX12_RESOURCE_BARRIER::Transition(half, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &back);
    }
    if (rays)
    {
        const auto back = CD3DX12_RESOURCE_BARRIER::Transition(sun, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &back);
    }
    return ok;
}

bool FinishedFx_Dx12::Deband(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* out, float strength,
                             float radius, bool isHdr, unsigned frame)
{
    if (!cmd || !in || !out || !Ensure())
        return false;
    FrameDescriptorHeap& heap = NextHeap();
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(2));
    CreateShaderResourceView(_device, in, heap.GetSrvCPU(3));
    CreateUnorderedAccessView(_device, out, heap.GetUavCPU(0), 0);
    const auto desc = out->GetDesc();
    FxConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.Flags = isHdr ? 1u : 0u;
    const float st = std::isfinite(strength) ? std::clamp(strength, 0.0f, 1.0f) : 0.5f;
    const float rd = std::isfinite(radius) ? std::clamp(radius, 0.0f, 1.0f) : 0.5f;
    c.A[0] = 0.003f + st * 0.027f;                         // threshold
    c.A[1] = (4.0f + rd * 20.0f) * (float) c.H / 1080.0f;  // radius in pixels
    c.A[2] = (float) (frame % 64u);
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    Bind(cmd, _rootSignature, _deband, heap, c.W, c.H);
    return true;
}
