#include "pch.h"

#include "RCAS_Dx12.h"

#include "precompile/RCAS_Shader.h"
#include "precompile/da_das_sharpen_Shader.h"
#include "precompile/da_rcas_sharpen_Shader.h"
#include "precompile/baba_neural_sharpen_Shader.h"
#include "precompile/opti_sharpen_fp32_natural_Shader.h"
#include "precompile/opti_sharpen_fp32_crisp_Shader.h"
#include "precompile/opti_sharpen_fp16p_natural_Shader.h"
#include "precompile/opti_sharpen_fp16p_crisp_Shader.h"

#include <Config.h>

#include <algorithm>
#include <wrl/client.h>
#include <cmath>
#include <string>

bool RCAS_Dx12::DispatchRCAS(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                             ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                             FrameDescriptorHeap& currentHeap)
{
    if (InMotionVectors == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstants constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstants(constants, InConstants);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    auto inDesc = InResource->GetDesc();
    UINT dispatchWidth = static_cast<UINT>((inDesc.Width + InNumThreadsX - 1) / InNumThreadsX);
    UINT dispatchHeight = (inDesc.Height + InNumThreadsY - 1) / InNumThreadsY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

bool RCAS_Dx12::DispatchDepthAdaptive(ID3D12PipelineState* pipelineState, ID3D12GraphicsCommandList* InCmdList,
                                      ID3D12Resource* InResource, ID3D12Resource* InMotionVectors,
                                      ID3D12Resource* InDepth, RcasConstants InConstants, ID3D12Resource* OutResource,
                                      FrameDescriptorHeap& currentHeap)
{
    if (InDepth == nullptr || pipelineState == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateShaderResourceView(_device, InDepth, currentHeap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsDA constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();
    auto depthDesc = InDepth->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;
    constants.DepthWidth = (uint32_t) depthDesc.Width;
    constants.DepthHeight = depthDesc.Height;

    FillMotionConstants(constants, InConstants);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(pipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    UINT dispatchWidth = static_cast<UINT>((constants.OutputWidth + InNumThreadsX - 1) / InNumThreadsX);
    UINT dispatchHeight = (constants.OutputHeight + InNumThreadsY - 1) / InNumThreadsY;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

bool RCAS_Dx12::DispatchBaba(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                             ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                             FrameDescriptorHeap& currentHeap)
{
    if (_pipelineStateBaba == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsBaba constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstants(constants, InConstants);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineStateBaba);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    // 16x16 groups: the shader shares the neighbourhood's luma inside a group
    UINT dispatchWidth = static_cast<UINT>((constants.OutputWidth + 15) / 16);
    UINT dispatchHeight = (constants.OutputHeight + 15) / 16;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

// Fine film grain: a per-pixel, per-frame hash (triangular noise, -1..1), strongest in the midtones and kept faint in
// the shadows and highlights. SDR adds it to the encoded value; HDR (linear scRGB) scales the colour by it.
static const char* kGrainCode = R"(
Texture2D<float4> Src : register(t0);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint W;
    uint H;
    float Amount;
    uint Frame;
    uint IsHdr;
    uint Pad0;
    uint Pad1;
    uint Pad2;
};
uint Hash(uint x)
{
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H)
        return;
    float4 c = Src.Load(int3(id.xy, 0));
    uint h = Hash(id.x * 1973u + Hash(id.y * 9277u + Frame * 26699u));
    uint h2 = Hash(h ^ 0x9e3779b9u);
    float n = (float(h & 0xffffu) + float(h2 & 0xffffu)) / 65535.0 - 1.0;
    float luma = dot(c.rgb, float3(0.2126, 0.7152, 0.0722));
    float l = IsHdr != 0 ? saturate(luma / (luma + 0.6)) : saturate(luma);
    float w = 0.3 + 0.7 * saturate(4.0 * l * (1.0 - l));
    float g = n * Amount * w;
    float3 o = IsHdr != 0 ? c.rgb * (1.0 + 2.0 * g) : c.rgb + g;
    Dst[id.xy] = float4(max(o, 0.0), c.a);
}
)";

struct GrainConstants
{
    uint32_t W;
    uint32_t H;
    float Amount;
    uint32_t Frame;
    uint32_t IsHdr;
    uint32_t Pad[59]; // a CBV is a whole 256 bytes
};
static_assert(sizeof(GrainConstants) == 256);

bool RCAS_Dx12::DispatchGrain(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                              ID3D12Resource* OutResource, float InAmount, bool InIsHdr)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || OutResource == nullptr ||
        _grainFailed)
        return false;

    if (_pipelineStateGrain == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileShader(kGrainCode, "CSMain", "cs_5_0"));
        if (!blob || !CreateComputeShader(_device, _rootSignature, &_pipelineStateGrain, blob.Get(), {}))
        {
            LOG_ERROR("[{0}] Film grain: its shader could not be made, no grain", _name);
            _grainFailed = true;
            _pipelineStateGrain = nullptr;
            return false;
        }
    }

    _counter++;
    _counter = _counter % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

    // All three inputs of the shared root signature get a view, the grain reads only the first
    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(1));
    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    const auto outDesc = OutResource->GetDesc();
    GrainConstants constants {};
    constants.W = (uint32_t) outDesc.Width;
    constants.H = outDesc.Height;
    constants.Amount = std::clamp(InAmount, 0.0f, 0.25f);
    constants.Frame = ++_grainFrame;
    constants.IsHdr = InIsHdr ? 1u : 0u;

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Film grain: failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineStateGrain);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());
    InCmdList->Dispatch((constants.W + 15) / 16, (constants.H + 15) / 16, 1);
    return true;
}

// Cloud gaming mode: an edge-keeping 5x5 smoothing of low-contrast detail (a range filter: a neighbour differing by
// more than the threshold counts as an edge and is left out), then a blend toward the last frame where this pixel
// changed by less than the threshold (encoder flicker), never where it changed more (motion, real change).
// Works on display values: SDR as encoded, HDR (linear scRGB) through a log-like curve.
static const char* kCloudCode = R"(
Texture2D<float4> Src : register(t0);
Texture2D<float4> Hist : register(t1);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint W;
    uint H;
    float Denoise;
    float Stabilize;
    float Threshold;
    uint IsHdr;
    uint HaveHistory;
    uint Pad0;
};
float3 ToDisplay(float3 c) { return IsHdr != 0 ? log2(1.0 + max(c, 0.0)) : c; }
float3 FromDisplay(float3 d) { return IsHdr != 0 ? exp2(d) - 1.0 : d; }
float Luma(float3 d) { return dot(d, float3(0.2126, 0.7152, 0.0722)); }
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H)
        return;
    const int2 hi = int2(W - 1, H - 1);
    const float4 c4 = Src.Load(int3(id.xy, 0));
    const float3 c = ToDisplay(c4.rgb);
    const float lc = Luma(c);
    const float t = max(Threshold, 1e-4);

    float3 acc = c;
    float wsum = 1.0;
    [unroll] for (int y = -2; y <= 2; ++y)
    {
        [unroll] for (int x = -2; x <= 2; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            const int2 p = clamp(int2(id.xy) + int2(x, y), int2(0, 0), hi);
            const float3 s = ToDisplay(Src.Load(int3(p, 0)).rgb);
            const float d = abs(Luma(s) - lc) / t;
            const float w = exp(-0.5 * (x * x + y * y) / 2.25) * saturate(1.0 - d * d);
            acc += s * w;
            wsum += w;
        }
    }
    float3 o = lerp(c, acc / wsum, saturate(Denoise));

    if (HaveHistory != 0 && Stabilize > 0.0)
    {
        const float3 h = ToDisplay(Hist.Load(int3(id.xy, 0)).rgb);
        const float change = abs(Luma(o) - Luma(h)) / t;
        const float keep = saturate(Stabilize) * 0.75 * saturate(1.0 - change);
        o = lerp(o, h, keep);
    }
    Dst[id.xy] = float4(max(FromDisplay(o), 0.0), c4.a);
}
)";

struct CloudConstants
{
    uint32_t W;
    uint32_t H;
    float Denoise;
    float Stabilize;
    float Threshold;
    uint32_t IsHdr;
    uint32_t HaveHistory;
    uint32_t Pad[57]; // a CBV is a whole 256 bytes
};
static_assert(sizeof(CloudConstants) == 256);

bool RCAS_Dx12::DispatchCloud(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                              ID3D12Resource* InHistory, ID3D12Resource* OutResource, float InDenoise,
                              float InStabilize, float InThreshold, bool InIsHdr)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || OutResource == nullptr ||
        _cloudFailed)
        return false;

    if (_pipelineStateCloud == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileShader(kCloudCode, "CSMain", "cs_5_0"));
        if (!blob || !CreateComputeShader(_device, _rootSignature, &_pipelineStateCloud, blob.Get(), {}))
        {
            LOG_ERROR("[{0}] Cloud mode: its shader could not be made, no cloud mode", _name);
            _cloudFailed = true;
            _pipelineStateCloud = nullptr;
            return false;
        }
    }

    _counter++;
    _counter = _counter % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InHistory != nullptr ? InHistory : InResource, currentHeap.GetSrvCPU(1));
    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    const auto outDesc = OutResource->GetDesc();
    CloudConstants constants {};
    constants.W = (uint32_t) outDesc.Width;
    constants.H = outDesc.Height;
    constants.Denoise = std::clamp(InDenoise, 0.0f, 1.0f);
    constants.Stabilize = std::clamp(InStabilize, 0.0f, 1.0f);
    constants.Threshold = std::clamp(InThreshold, 0.001f, 0.2f);
    constants.IsHdr = InIsHdr ? 1u : 0u;
    constants.HaveHistory = InHistory != nullptr ? 1u : 0u;

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Cloud mode: failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineStateCloud);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());
    InCmdList->Dispatch((constants.W + 15) / 16, (constants.H + 15) / 16, 1);
    return true;
}

// Depth of field. Distance from device depth without near and far: reversed depth d is proportional to 1/distance,
// so the ratio of two distances is the inverse ratio of their depths (the usual depth: 1 - d, nearly so). Blur grows
// with log2(distance / focus distance): "stops" behind the focus. The focus is the nearest of a few taps around the
// screen centre, eased frame to frame (a 1x1 state texture: x focus depth, y how much the frame is letterboxed).
static const char* kDofCode = R"(
Texture2D<float4> Src : register(t0);
Texture2D<float4> Depth : register(t1);
Texture2D<float4> Focus : register(t2);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint W;
    uint H;
    float CinemaStrength;
    float GameplayStrength;
    float StartStops;
    float RangeStops;
    float EdgeProtect;
    float FocusSpeed;
    uint DepthX;
    uint DepthY;
    uint DepthW;
    uint DepthH;
    uint Flags; // 1 depth inverted, 2 near blur, 4 HDR, 8 reset
    uint Pad0;
    uint Pad1;
    uint Pad2;
};
float DepthW01(float2 uv)
{
    const uint2 p = uint2(DepthX, DepthY) + min(uint2(uv * float2(DepthW, DepthH)), uint2(DepthW - 1, DepthH - 1));
    const float d = Depth.Load(int3(p, 0)).x;
    return (Flags & 1u) != 0 ? d : 1.0 - d; // bigger = nearer
}
float Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
bool Dark(float3 c) { return Luma((Flags & 4u) != 0 ? c / (1.0 + c) : c) < 0.02; }

[numthreads(1, 1, 1)]
void CSFocus(uint3 id : SV_DispatchThreadID)
{
    float w = 0.0;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x)
            w = max(w, DepthW01(float2(0.5 + x * 0.03, 0.5 + y * 0.04)));
    // Letterbox: rows near the top and bottom black across the width while the middle is not
    float bars = 1.0;
    [unroll] for (int i = 0; i < 8; ++i)
    {
        const float u = (i + 0.5) / 8.0;
        bars *= (Dark(Src.Load(int3(int(u * W), int(H * 0.03), 0)).rgb) &&
                 Dark(Src.Load(int3(int(u * W), int(H * 0.97), 0)).rgb)) ? 1.0 : 0.0;
    }
    bool middleLit = false;
    [unroll] for (int j = 0; j < 4; ++j)
        middleLit = middleLit || !Dark(Src.Load(int3(int((j + 0.5) / 4.0 * W), int(H * 0.5), 0)).rgb);
    bars *= middleLit ? 1.0 : 0.0;

    const float4 prev = Focus.Load(int3(0, 0, 0));
    const bool reset = (Flags & 8u) != 0 || !(prev.x > 0.0);
    const float speed = saturate(FocusSpeed);
    const float focus = reset ? w : exp2(lerp(log2(max(prev.x, 1e-7)), log2(max(w, 1e-7)), speed));
    const float cinema = reset ? bars : lerp(prev.y, bars, 0.1);
    Dst[uint2(0, 0)] = float4(max(focus, 1e-7), cinema, 0.0, 1.0);
}

float Coc(float2 uv, float focusW, float strength)
{
    const float w = max(DepthW01(uv), 1e-7);
    const float stops = log2(focusW / w); // > 0 behind the focus
    float coc = saturate((stops - StartStops) / max(RangeStops, 0.1));
    if ((Flags & 2u) != 0)
        coc = max(coc, saturate((-stops - StartStops) / max(RangeStops, 0.1)));
    return coc * strength;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H)
        return;
    const float4 c4 = Src.Load(int3(id.xy, 0));
    const float4 f = Focus.Load(int3(0, 0, 0));
    const float cinema = saturate(f.y);
    float strength = lerp(GameplayStrength, CinemaStrength, cinema);
    const float2 uv = (float2(id.xy) + 0.5) / float2(W, H);
    // In play the HUD sits at the edges and has no depth of its own: keep the edges sharp
    const float2 e = min(uv, 1.0 - uv);
    const float m = max(EdgeProtect, 1e-3);
    const float edge = saturate(min(e.x, e.y * 1.3) / m - 0.5);
    strength *= lerp(edge, 1.0, cinema);
    const float coc = Coc(uv, f.x, strength);
    if (coc < 0.01)
    {
        Dst[id.xy] = c4;
        return;
    }
    const float maxRadius = H * 0.008; // about 9 pixels at 1080p
    const float radius = coc * maxRadius;
    float3 acc = c4.rgb;
    float wsum = 1.0;
    const float golden = 2.39996323;
    [loop] for (int i = 0; i < 24; ++i)
    {
        const float r = sqrt((i + 0.5) / 24.0) * radius;
        const float a = i * golden;
        const float2 o = float2(cos(a), sin(a)) * r;
        const int2 p = clamp(int2(float2(id.xy) + o), int2(0, 0), int2(W - 1, H - 1));
        const float2 suv = (float2(p) + 0.5) / float2(W, H);
        // A sharp nearer neighbour does not spread over a blurred background
        const float sc = Coc(suv, f.x, strength) * maxRadius;
        const float w = saturate(sc - r + 1.0);
        acc += Src.Load(int3(p, 0)).rgb * w;
        wsum += w;
    }
    Dst[id.xy] = float4(acc / wsum, c4.a);
}
)";

struct DofConstants
{
    uint32_t W, H;
    float CinemaStrength, GameplayStrength, StartStops, RangeStops, EdgeProtect, FocusSpeed;
    uint32_t DepthX, DepthY, DepthW, DepthH;
    uint32_t Flags, Pad0, Pad1, Pad2;
    uint32_t Pad[48]; // a CBV is a whole 256 bytes
};
static_assert(sizeof(DofConstants) == 256);

bool RCAS_Dx12::DispatchDof(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InDepth,
                            ID3D12Resource* FocusPrev, ID3D12Resource* FocusNext, ID3D12Resource* OutResource,
                            const DofSettings& s)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || InDepth == nullptr ||
        FocusPrev == nullptr || FocusNext == nullptr || OutResource == nullptr || _dofFailed)
        return false;

    if (_pipelineStateDof == nullptr || _pipelineStateDofFocus == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> blobFocus, blobMain;
        blobFocus.Attach(CompileShader(kDofCode, "CSFocus", "cs_5_0"));
        blobMain.Attach(CompileShader(kDofCode, "CSMain", "cs_5_0"));
        if (!blobFocus || !blobMain ||
            !CreateComputeShader(_device, _rootSignature, &_pipelineStateDofFocus, blobFocus.Get(), {}) ||
            !CreateComputeShader(_device, _rootSignature, &_pipelineStateDof, blobMain.Get(), {}))
        {
            LOG_ERROR("[{0}] Depth of field: its shaders could not be made, no depth of field", _name);
            _dofFailed = true;
            return false;
        }
    }

    const auto outDesc = OutResource->GetDesc();
    const auto depthDesc = InDepth->GetDesc();
    DofConstants c {};
    c.W = (uint32_t) outDesc.Width;
    c.H = outDesc.Height;
    c.CinemaStrength = std::clamp(s.cinemaStrength, 0.0f, 2.0f);
    c.GameplayStrength = std::clamp(s.gameplayStrength, 0.0f, 2.0f);
    c.StartStops = std::clamp(s.start, 0.0f, 6.0f);
    c.RangeStops = std::clamp(s.range, 0.1f, 8.0f);
    c.EdgeProtect = std::clamp(s.edgeProtect, 0.0f, 0.4f);
    c.FocusSpeed = std::clamp(s.focusSpeed, 0.01f, 1.0f);
    const bool region = s.depthW > 0 && s.depthH > 0 && s.depthX + s.depthW <= depthDesc.Width &&
                        s.depthY + s.depthH <= depthDesc.Height;
    c.DepthX = region ? s.depthX : 0;
    c.DepthY = region ? s.depthY : 0;
    c.DepthW = region ? s.depthW : (uint32_t) depthDesc.Width;
    c.DepthH = region ? s.depthH : depthDesc.Height;
    c.Flags = (s.depthInverted ? 1u : 0u) | (s.nearBlur ? 2u : 0u) | (s.isHdr ? 4u : 0u) | (s.reset ? 8u : 0u);

    // Focus
    {
        _counter = (_counter + 1) % RCAS_NUM_OF_HEAPS;
        FrameDescriptorHeap& heap = _frameHeaps[_counter];
        CreateShaderResourceView(_device, InResource, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, InDepth, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, FocusPrev, heap.GetSrvCPU(2));
        CreateUnorderedAccessView(_device, FocusNext, heap.GetUavCPU(0), 0);
        if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
            return false;
        ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
        InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
        InCmdList->SetComputeRootSignature(_rootSignature);
        InCmdList->SetPipelineState(_pipelineStateDofFocus);
        InCmdList->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
        InCmdList->Dispatch(1, 1, 1);
    }
    const auto toRead = CD3DX12_RESOURCE_BARRIER::Transition(FocusNext, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    InCmdList->ResourceBarrier(1, &toRead);

    // Blur
    {
        _counter = (_counter + 1) % RCAS_NUM_OF_HEAPS;
        FrameDescriptorHeap& heap = _frameHeaps[_counter];
        CreateShaderResourceView(_device, InResource, heap.GetSrvCPU(0));
        CreateShaderResourceView(_device, InDepth, heap.GetSrvCPU(1));
        CreateShaderResourceView(_device, FocusNext, heap.GetSrvCPU(2));
        CreateUnorderedAccessView(_device, OutResource, heap.GetUavCPU(0), 0);
        if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
            return false;
        ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
        InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
        InCmdList->SetComputeRootSignature(_rootSignature);
        InCmdList->SetPipelineState(_pipelineStateDof);
        InCmdList->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
        InCmdList->Dispatch((c.W + 15) / 16, (c.H + 15) / 16, 1);
    }
    return true;
}

// Shared by the colour ranges and the skin mix: display values (SDR as encoded, HDR through x / (1 + x)), hue in turns.
static const char* kColourCommon = R"(
float3 ToOklab(float3 c)
{
    const float l = pow(max(0.4122214708 * c.r + 0.5363325363 * c.g + 0.0514459929 * c.b, 0.0), 1.0 / 3.0);
    const float m = pow(max(0.2119034982 * c.r + 0.6806995451 * c.g + 0.1073969566 * c.b, 0.0), 1.0 / 3.0);
    const float s = pow(max(0.0883024619 * c.r + 0.2817188376 * c.g + 0.6299787005 * c.b, 0.0), 1.0 / 3.0);
    return float3(0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s,
                  1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s,
                  0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s);
}
float3 FromOklab(float3 o)
{
    float l = o.x + 0.3963377774 * o.y + 0.2158037573 * o.z;
    float m = o.x - 0.1055613458 * o.y - 0.0638541728 * o.z;
    float s = o.x - 0.0894841775 * o.y - 1.2914855480 * o.z;
    l = l * l * l;
    m = m * m * m;
    s = s * s * s;
    return float3(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
                  -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
                  -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
}

float3 ToDisp(float3 c, uint hdr) { return hdr != 0 ? max(c, 0.0) / (1.0 + max(c, 0.0)) : saturate(c); }
float3 FromDisp(float3 d, uint hdr) { return hdr != 0 ? d / max(1.0 - d, 1e-4) : d; }
float3 RgbToHsv(float3 c)
{
    const float4 K = float4(0.0, -1.0 / 3.0, 2.0 / 3.0, -1.0);
    const float4 p = c.g < c.b ? float4(c.bg, K.wz) : float4(c.gb, K.xy);
    const float4 q = c.r < p.x ? float4(p.xyw, c.r) : float4(c.r, p.yzx);
    const float d = q.x - min(q.w, q.y);
    return float3(abs(q.z + (q.w - q.y) / (6.0 * d + 1e-6)), d / (q.x + 1e-6), q.x);
}
float3 HsvToRgb(float3 c)
{
    const float3 p = abs(frac(c.xxx + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0);
    return c.z * lerp(float3(1.0, 1.0, 1.0), saturate(p - 1.0), c.y);
}
// Smooth window over hue (turns), centre c, half-width w, soft edge s
float HueWindow(float h, float c, float w, float s)
{
    float d = abs(h - c);
    d = min(d, 1.0 - d);
    return 1.0 - smoothstep(w, w + s, d);
}
// Skin from colour: warm hue, moderate saturation, not too dark (YCbCr box, softened)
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
)";

static const char* kColourCode = R"(
Texture2D<float4> Src : register(t0);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint W; uint H; uint IsHdr; uint Perceptual;
    float GreenSat; float GreenBright; float SandSat; float SandBright;
    float SkySat; float SkyBright; float SkinSat; float SkinBright;
};
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 c4 = Src.Load(int3(id.xy, 0));
    const float3 d = ToDisp(c4.rgb, IsHdr);
    float3 hsv = RgbToHsv(d);
    // Grey has no hue: the ranges fade in with saturation
    const float chroma = smoothstep(0.03, 0.12, hsv.y);
    const float wGreen = HueWindow(hsv.x, 0.30, 0.08, 0.06) * chroma;          // ~108 deg
    const float wSand = HueWindow(hsv.x, 0.11, 0.035, 0.03) * chroma;          // ~40 deg (sand, rock, earth)
    const float wSky = HueWindow(hsv.x, 0.59, 0.06, 0.05) * chroma;            // ~212 deg
    const float wSkin = HueWindow(hsv.x, 0.03, 0.035, 0.03) * chroma;          // ~11 deg (skin, red)
    const float sat = 1.0 + wGreen * (GreenSat - 1.0) + wSand * (SandSat - 1.0) + wSky * (SkySat - 1.0) +
                      wSkin * (SkinSat - 1.0);
    const float bright = 1.0 + wGreen * (GreenBright - 1.0) + wSand * (SandBright - 1.0) +
                         wSky * (SkyBright - 1.0) + wSkin * (SkinBright - 1.0);
    if (Perceptual != 0)
    {
        // Brightness on linear light, colourfulness in OkLab: the hue stays where it is
        float3 lab = ToOklab(pow(saturate(d), 2.2) * max(bright, 0.0));
        lab.yz *= max(sat, 0.0);
        Dst[id.xy] = float4(FromDisp(pow(saturate(FromOklab(lab)), 1.0 / 2.2), IsHdr), c4.a);
        return;
    }
    hsv.y = saturate(hsv.y * max(sat, 0.0));
    hsv.z = saturate(hsv.z * max(bright, 0.0));
    Dst[id.xy] = float4(FromDisp(HsvToRgb(hsv), IsHdr), c4.a);
}
)";

static const char* kSkinMixCode = R"(
Texture2D<float4> Sharp : register(t0);
Texture2D<float4> Orig : register(t1);
Texture2D<float4> Mask : register(t2);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint W; uint H; uint IsHdr; uint UseMask;
    float SkinAmount; float OtherAmount; uint MaskW; uint MaskH;
};
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 o = Orig.Load(int3(id.xy, 0));
    const float4 s = Sharp.Load(int3(id.xy, 0));
    // The skin weight of a small neighbourhood, so pores and lashes inside a face count as face
    float skin = 0.0;
    if (UseMask != 0)
    {
        // The model's own skin mask (DLSS 5), scaled to this picture
        const uint2 mp = min(uint2(float2(id.xy) * float2(MaskW, MaskH) / float2(W, H)), uint2(MaskW - 1, MaskH - 1));
        skin = saturate(Mask.Load(int3(mp, 0)).r);
    }
    else
    {
    [unroll] for (int y = -2; y <= 2; y += 2)
        [unroll] for (int x = -2; x <= 2; x += 2)
            skin = max(skin, SkinWeight(ToDisp(Orig.Load(int3(clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(W - 1, H - 1)), 0)).rgb, IsHdr)));
    }
    const float amount = lerp(OtherAmount, SkinAmount, skin);
    Dst[id.xy] = float4(o.rgb + (s.rgb - o.rgb) * amount, o.a);
}
)";

// In place: Dst holds the sharpened picture and becomes the mix; the original is read around the pixel, the sharpened
// one only at it, so no copy is needed
static const char* kSkinMixInPlaceCode = R"(
Texture2D<float4> Orig : register(t0);
Texture2D<float4> Mask : register(t2);
RWTexture2D<float4> Dst : register(u0);
cbuffer Params : register(b0)
{
    uint W; uint H; uint IsHdr; uint UseMask;
    float SkinAmount; float OtherAmount; uint MaskW; uint MaskH;
};
[numthreads(16, 16, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= W || id.y >= H) return;
    const float4 o = Orig.Load(int3(id.xy, 0));
    const float4 s = Dst[id.xy];
    float skin = 0.0;
    if (UseMask != 0)
    {
        // The model's own skin mask (DLSS 5), scaled to this picture
        const uint2 mp = min(uint2(float2(id.xy) * float2(MaskW, MaskH) / float2(W, H)), uint2(MaskW - 1, MaskH - 1));
        skin = saturate(Mask.Load(int3(mp, 0)).r);
    }
    else
    {
    [unroll] for (int y = -2; y <= 2; y += 2)
        [unroll] for (int x = -2; x <= 2; x += 2)
            skin = max(skin, SkinWeight(ToDisp(Orig.Load(int3(clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(W - 1, H - 1)), 0)).rgb, IsHdr)));
    }
    const float amount = lerp(OtherAmount, SkinAmount, skin);
    Dst[id.xy] = float4(o.rgb + (s.rgb - o.rgb) * amount, o.a);
}
)";

struct ColourConstants
{
    uint32_t W, H, IsHdr, Perceptual;
    float GreenSat, GreenBright, SandSat, SandBright, SkySat, SkyBright, SkinSat, SkinBright;
    uint32_t Pad[52];
};
static_assert(sizeof(ColourConstants) == 256);
struct SkinMixConstants
{
    uint32_t W, H, IsHdr, UseMask;
    float SkinAmount, OtherAmount;
    uint32_t MaskW, MaskH;
    uint32_t Pad[56];
};
static_assert(sizeof(SkinMixConstants) == 256);

// The model's skin mask, when given: its size, so the shader scales to the picture
static void SetMask(SkinMixConstants& c, ID3D12Resource* mask)
{
    if (mask == nullptr)
        return;
    const auto md = mask->GetDesc();
    c.UseMask = (md.Width > 0 && md.Height > 0) ? 1u : 0u;
    c.MaskW = (uint32_t) md.Width;
    c.MaskH = md.Height;
}

static ID3DBlob* CompileWithCommon(const char* body)
{
    const std::string source = std::string(kColourCommon) + body;
    return CompileShader(source.c_str(), "CSMain", "cs_5_0");
}

bool RCAS_Dx12::DispatchColour(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                               ID3D12Resource* OutResource, const ColourSettings& s)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || OutResource == nullptr ||
        _colourFailed)
        return false;
    if (_pipelineStateColour == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileWithCommon(kColourCode));
        if (!blob || !CreateComputeShader(_device, _rootSignature, &_pipelineStateColour, blob.Get(), {}))
        {
            LOG_ERROR("[{0}] Colour ranges: the shader could not be made", _name);
            _colourFailed = true;
            _pipelineStateColour = nullptr;
            return false;
        }
    }
    _counter = (_counter + 1) % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& heap = _frameHeaps[_counter];
    CreateShaderResourceView(_device, InResource, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InResource, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, InResource, heap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, OutResource, heap.GetUavCPU(0), 0);
    const auto desc = OutResource->GetDesc();
    ColourConstants c {};
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.IsHdr = s.isHdr ? 1u : 0u;
    c.Perceptual = s.perceptual ? 1u : 0u;
    auto clampV = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 2.0f) : 1.0f; };
    c.GreenSat = clampV(s.greenSat); c.GreenBright = clampV(s.greenBright);
    c.SandSat = clampV(s.sandSat); c.SandBright = clampV(s.sandBright);
    c.SkySat = clampV(s.skySat); c.SkyBright = clampV(s.skyBright);
    c.SkinSat = clampV(s.skinSat); c.SkinBright = clampV(s.skinBright);
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineStateColour);
    InCmdList->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
    InCmdList->Dispatch((c.W + 15) / 16, (c.H + 15) / 16, 1);
    return true;
}

bool RCAS_Dx12::DispatchSkinMix(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* Sharpened,
                                ID3D12Resource* Original, ID3D12Resource* OutResource, float skinAmount,
                                float otherAmount, bool isHdr, ID3D12Resource* skinMask)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || Sharpened == nullptr || Original == nullptr ||
        OutResource == nullptr || _skinMixFailed)
        return false;
    if (_pipelineStateSkinMix == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileWithCommon(kSkinMixCode));
        if (!blob || !CreateComputeShader(_device, _rootSignature, &_pipelineStateSkinMix, blob.Get(), {}))
        {
            LOG_ERROR("[{0}] Sharpening by skin: the shader could not be made", _name);
            _skinMixFailed = true;
            _pipelineStateSkinMix = nullptr;
            return false;
        }
    }
    _counter = (_counter + 1) % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& heap = _frameHeaps[_counter];
    CreateShaderResourceView(_device, Sharpened, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, Original, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, skinMask ? skinMask : Original, heap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, OutResource, heap.GetUavCPU(0), 0);
    const auto desc = OutResource->GetDesc();
    SkinMixConstants c {};
    SetMask(c, skinMask);
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.IsHdr = isHdr ? 1u : 0u;
    c.SkinAmount = std::clamp(skinAmount, 0.0f, 2.0f);
    c.OtherAmount = std::clamp(otherAmount, 0.0f, 2.0f);
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineStateSkinMix);
    InCmdList->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
    InCmdList->Dispatch((c.W + 15) / 16, (c.H + 15) / 16, 1);
    return true;
}

bool RCAS_Dx12::DispatchSkinMixInPlace(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* Sharpened,
                                       ID3D12Resource* Original, float skinAmount, float otherAmount, bool isHdr,
                                       ID3D12Resource* skinMask)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || Sharpened == nullptr || Original == nullptr ||
        _skinMixInPlaceFailed)
        return false;
    if (_pipelineStateSkinMixInPlace == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        blob.Attach(CompileWithCommon(kSkinMixInPlaceCode));
        if (!blob || !CreateComputeShader(_device, _rootSignature, &_pipelineStateSkinMixInPlace, blob.Get(), {}))
        {
            LOG_ERROR("[{0}] Sharpening by skin (in place): the shader could not be made", _name);
            _skinMixInPlaceFailed = true;
            _pipelineStateSkinMixInPlace = nullptr;
            return false;
        }
    }
    _counter = (_counter + 1) % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& heap = _frameHeaps[_counter];
    CreateShaderResourceView(_device, Original, heap.GetSrvCPU(0));
    CreateShaderResourceView(_device, Original, heap.GetSrvCPU(1));
    CreateShaderResourceView(_device, skinMask ? skinMask : Original, heap.GetSrvCPU(2));
    CreateUnorderedAccessView(_device, Sharpened, heap.GetUavCPU(0), 0);
    const auto desc = Sharpened->GetDesc();
    SkinMixConstants c {};
    SetMask(c, skinMask);
    c.W = (uint32_t) desc.Width;
    c.H = desc.Height;
    c.IsHdr = isHdr ? 1u : 0u;
    c.SkinAmount = std::clamp(skinAmount, 0.0f, 2.0f);
    c.OtherAmount = std::clamp(otherAmount, 0.0f, 2.0f);
    if (!CreateConstantsBuffer(_device, heap, c, heap.GetCbvCPU(0)))
        return false;
    ID3D12DescriptorHeap* heaps[] = { heap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(_pipelineStateSkinMixInPlace);
    InCmdList->SetComputeRootDescriptorTable(0, heap.GetTableGPUStart());
    InCmdList->Dispatch((c.W + 15) / 16, (c.H + 15) / 16, 1);
    return true;
}

ID3D12PipelineState* RCAS_Dx12::EnsureOptiPipeline(int InVariant)
{
    int variant = std::clamp(InVariant, 0, 3);
    if (_pipelineStateOpti[variant] != nullptr)
        return _pipelineStateOpti[variant];
    if (_optiPipelineAttempted[variant] || _device == nullptr)
        return nullptr;

    _optiPipelineAttempted[variant] = true;

    const unsigned char* bytecode = opti_sharpen_fp32_natural_cso;
    size_t bytecodeSize = sizeof(opti_sharpen_fp32_natural_cso);
    switch (variant)
    {
    case 0:
        bytecode = opti_sharpen_fp32_natural_cso;
        bytecodeSize = sizeof(opti_sharpen_fp32_natural_cso);
        break;
    case 1:
        bytecode = opti_sharpen_fp32_crisp_cso;
        bytecodeSize = sizeof(opti_sharpen_fp32_crisp_cso);
        break;
    case 2:
        bytecode = opti_sharpen_fp16p_natural_cso;
        bytecodeSize = sizeof(opti_sharpen_fp16p_natural_cso);
        break;
    case 3:
        bytecode = opti_sharpen_fp16p_crisp_cso;
        bytecodeSize = sizeof(opti_sharpen_fp16p_crisp_cso);
        break;
    default:
        break;
    }

    LOG_INFO("[{0}] Creating OptiSharpen ({1}) pipeline", _name, OptiVariantName(variant));
    if (!CreateComputePipeline(_device, &_pipelineStateOpti[variant], bytecode, bytecodeSize, nullptr))
    {
        LOG_ERROR("[{0}] Failed to create pipeline for OptiSharpen ({1})", _name, OptiVariantName(variant));
        _pipelineStateOpti[variant] = nullptr;
    }

    return _pipelineStateOpti[variant];
}

bool RCAS_Dx12::DispatchOpti(ID3D12PipelineState* InPipelineState, ID3D12GraphicsCommandList* InCmdList,
                             ID3D12Resource* InResource, ID3D12Resource* InMotionVectors, RcasConstants InConstants,
                             ID3D12Resource* OutResource, FrameDescriptorHeap& currentHeap)
{
    if (InPipelineState == nullptr || _device == nullptr)
        return false;

    CreateShaderResourceView(_device, InResource, currentHeap.GetSrvCPU(0));
    CreateShaderResourceView(_device, InMotionVectors, currentHeap.GetSrvCPU(1));
    CreateUnorderedAccessView(_device, OutResource, currentHeap.GetUavCPU(0), 0);

    InternalConstantsBaba constants {};

    auto outDesc = OutResource->GetDesc();
    auto mvsDesc = InMotionVectors->GetDesc();

    constants.OutputWidth = (uint32_t) outDesc.Width;
    constants.OutputHeight = outDesc.Height;
    constants.MotionWidth = (uint32_t) mvsDesc.Width;
    constants.MotionHeight = mvsDesc.Height;

    FillMotionConstantsOpti(constants, InConstants);

    if (!CreateConstantsBuffer(_device, currentHeap, constants, currentHeap.GetCbvCPU(0)))
    {
        LOG_ERROR("[{0}] Failed to create a constants buffer", _name);
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { currentHeap.GetHeapCSU() };
    InCmdList->SetDescriptorHeaps(_countof(heaps), heaps);
    InCmdList->SetComputeRootSignature(_rootSignature);
    InCmdList->SetPipelineState(InPipelineState);
    InCmdList->SetComputeRootDescriptorTable(0, currentHeap.GetTableGPUStart());

    UINT dispatchWidth = static_cast<UINT>((constants.OutputWidth + 15) / 16);
    UINT dispatchHeight = (constants.OutputHeight + 15) / 16;
    InCmdList->Dispatch(dispatchWidth, dispatchHeight, 1);

    return true;
}

bool RCAS_Dx12::CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState)
{
    auto resourceFlags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    auto oldBuffer = _buffer;
    auto result = Shader_Dx12::CreateBufferResource(InDevice, InSource, InState, &_buffer, resourceFlags);

    if (result && _buffer != oldBuffer)
    {
        _buffer->SetName(L"RCAS_DA_Buffer");
        _bufferState = InState;
    }

    return result;
}

void RCAS_Dx12::SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState)
{
    return Shader_Dx12::SetBufferState(InCommandList, InState, _buffer, &_bufferState);
}

bool RCAS_Dx12::Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource,
                         ID3D12Resource* InMotionVectors, RcasConstants InConstants, ID3D12Resource* OutResource,
                         ID3D12Resource* InDepth)
{
    if (!_init || _device == nullptr || InCmdList == nullptr || InResource == nullptr || OutResource == nullptr ||
        InMotionVectors == nullptr)
        return false;

    LOG_DEBUG("[{0}] Start!", _name);

    ScopedGpuTime_Dx12 scopedGpuTime(GpuTime.get(), InCmdList);

    _counter++;
    _counter = _counter % RCAS_NUM_OF_HEAPS;
    FrameDescriptorHeap& currentHeap = _frameHeaps[_counter];

    auto sharpnessShader = Config::Instance()->SharpnessShader.value_or_default();

    // Depth aware shaders fall back to plain RCAS without depth
    if (InDepth == nullptr &&
        (sharpnessShader == SharpenShader::LocalContrastDepthAware || sharpnessShader == SharpenShader::DepthAware))
        sharpnessShader = SharpenShader::RCAS;

    // Neural (BaBa) uses RCAS when its pipeline could not be made
    if (sharpnessShader == SharpenShader::BabaNeural && _pipelineStateBaba == nullptr)
    {
        if (!_babaFallbackLogged)
        {
            LOG_WARN("[{0}] Neural (BaBa) sharpening is not available, using RCAS", _name);
            _babaFallbackLogged = true;
        }

        sharpnessShader = SharpenShader::RCAS;
    }

    ID3D12PipelineState* optiPipeline = nullptr;
    if (sharpnessShader == SharpenShader::OptiSharpen)
    {
        int variant = std::clamp(Config::Instance()->OptiSharpenModel.value_or_default(), 0, 3);
        optiPipeline = EnsureOptiPipeline(variant);
        if (optiPipeline == nullptr && variant >= 2)
            optiPipeline = EnsureOptiPipeline(variant & 1);
        if (optiPipeline == nullptr)
        {
            if (!_optiFallbackLogged)
            {
                LOG_WARN("[{0}] OptiSharpen is not available, using RCAS", _name);
                _optiFallbackLogged = true;
            }
            sharpnessShader = SharpenShader::RCAS;
        }
    }

    SetTimedShader(sharpnessShader);

    if (sharpnessShader == SharpenShader::OptiSharpen)
    {
        return DispatchOpti(optiPipeline, InCmdList, InResource, InMotionVectors, InConstants, OutResource,
                            currentHeap);
    }
    else if (sharpnessShader == SharpenShader::BabaNeural)
    {
        return DispatchBaba(InCmdList, InResource, InMotionVectors, InConstants, OutResource, currentHeap);
    }
    else if (sharpnessShader == SharpenShader::LocalContrastDepthAware)
    {
        return DispatchDepthAdaptive(_pipelineStateDASDA, InCmdList, InResource, InMotionVectors, InDepth, InConstants,
                                     OutResource, currentHeap);
    }
    else if (sharpnessShader == SharpenShader::DepthAware)
    {
        return DispatchDepthAdaptive(_pipelineStateDA, InCmdList, InResource, InMotionVectors, InDepth, InConstants,
                                     OutResource, currentHeap);
    }
    else if (sharpnessShader == SharpenShader::RCAS)
    {
        return DispatchRCAS(InCmdList, InResource, InMotionVectors, InConstants, OutResource, currentHeap);
    }
    else
    {
        return false;
    }
}

RCAS_Dx12::RCAS_Dx12(std::string InName, ID3D12Device* InDevice) : Shader_Dx12(InName, InDevice)
{
    if (InDevice == nullptr)
    {
        LOG_ERROR("InDevice is nullptr!");
        return;
    }

    LOG_DEBUG("{0} start!", _name);

    if (!SetupRootSignature(InDevice, 3, 1, 1))
    {
        LOG_ERROR("Failed to setup root signature");
        return;
    }

    if (!CreateComputePipeline(InDevice, &_pipelineState, rcas_cso, sizeof(rcas_cso), rcasCode.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline", _name);
        return;
    }

    if (!CreateComputePipeline(InDevice, &_pipelineStateDA, da_rcas_sharpen_cso, sizeof(da_rcas_sharpen_cso),
                               daRcasSharpenCode.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline DA", _name);
        return;
    }

    if (!CreateComputePipeline(InDevice, &_pipelineStateDASDA, da_das_sharpen_cso, sizeof(da_das_sharpen_cso),
                               dasDASharpenCode.c_str()))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline DAS DA", _name);
        return;
    }

    // Not fatal: Neural (BaBa) falls back to RCAS without it
    if (!CreateComputePipeline(InDevice, &_pipelineStateBaba, baba_neural_sharpen_cso, sizeof(baba_neural_sharpen_cso),
                               nullptr))
    {
        LOG_ERROR("[{0}] Failed to create compute pipeline Neural (BaBa), RCAS will be used instead", _name);
        _pipelineStateBaba = nullptr;
    }

    _init = InitHeaps(InDevice, _frameHeaps, RCAS_NUM_OF_HEAPS);
}

RCAS_Dx12::~RCAS_Dx12()
{
    if (State::Instance().isShuttingDown)
        return;

    DeferredRelease::Release(_pipelineStateDA);
    DeferredRelease::Release(_pipelineStateDASDA);
    DeferredRelease::Release(_pipelineStateBaba);
    DeferredRelease::Release(_pipelineStateGrain);
    DeferredRelease::Release(_pipelineStateCloud);
    DeferredRelease::Release(_pipelineStateColour);
    DeferredRelease::Release(_pipelineStateSkinMix);
    DeferredRelease::Release(_pipelineStateSkinMixInPlace);
    DeferredRelease::Release(_pipelineStateDofFocus);
    DeferredRelease::Release(_pipelineStateDof);
    for (int i = 0; i < 4; i++)
        DeferredRelease::Release(_pipelineStateOpti[i]);

    for (int i = 0; i < RCAS_NUM_OF_HEAPS; i++)
    {
        _frameHeaps[i].ReleaseHeaps();
    }

    DeferredRelease::Release(_buffer);
}
