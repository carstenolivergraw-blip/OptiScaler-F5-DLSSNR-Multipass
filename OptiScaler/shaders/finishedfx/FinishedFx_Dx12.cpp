#include "pch.h"

#include "FinishedFx_Dx12.h"

#include <Config.h>

#include <algorithm>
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
    DeferredRelease::Release(_realism);
    for (int i = 0; i < FINISHEDFX_NUM_OF_HEAPS; i++)
        _frameHeaps[i].ReleaseHeaps();
}

bool FinishedFx_Dx12::Ensure()
{
    if (!_init || _device == nullptr || _failed)
        return false;
    if (_hudLearn && _hudRestore && _realism)
        return true;
    const auto make = [&](ID3D12PipelineState** pso, const std::string& body)
    {
        const std::string source = std::string(kCommon) + kHudWeight + body;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileShader(source.c_str(), "CSMain", "cs_5_0"));
        return blob && CreateComputeShader(_device, _rootSignature, pso, blob.Get(), {});
    };
    if (!make(&_hudLearn, kHudLearn) || !make(&_hudRestore, kHudRestore) || !make(&_realism, kRealism))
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
