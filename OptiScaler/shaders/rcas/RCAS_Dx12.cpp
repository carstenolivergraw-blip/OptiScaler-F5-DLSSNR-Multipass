#include "pch.h"

#include "RCAS_Dx12.h"

#include "precompile/RCAS_Shader.h"
#include "precompile/da_das_sharpen_Shader.h"
#include "precompile/da_rcas_sharpen_Shader.h"
#include "precompile/baba_neural_sharpen_Shader.h"

#include <Config.h>

#include <algorithm>
#include <wrl/client.h>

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

    SetTimedShader(sharpnessShader);

    if (sharpnessShader == SharpenShader::BabaNeural)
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

    for (int i = 0; i < RCAS_NUM_OF_HEAPS; i++)
    {
        _frameHeaps[i].ReleaseHeaps();
    }

    DeferredRelease::Release(_buffer);
}
