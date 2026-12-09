#pragma once
#include "RCAS_Common.h"

#include <d3d12.h>
#include <d3dx/d3dx12.h>
#include <shaders/Shader_Dx12Utils.h>
#include <shaders/Shader_Dx12.h>

#define RCAS_NUM_OF_HEAPS 48

class RCAS_Dx12 : public Shader_Dx12, public RCAS_Common
{
  private:
    FrameDescriptorHeap _frameHeaps[RCAS_NUM_OF_HEAPS];

    ID3D12Resource* _buffer = nullptr;
    D3D12_RESOURCE_STATES _bufferState = D3D12_RESOURCE_STATE_COMMON;

    ID3D12PipelineState* _pipelineStateDA = nullptr;
    ID3D12PipelineState* _pipelineStateDASDA = nullptr;
    ID3D12PipelineState* _pipelineStateBaba = nullptr;
    bool _babaFallbackLogged = false;
    // Film grain on NR's finished picture: compiled on first use, from source
    ID3D12PipelineState* _pipelineStateGrain = nullptr;
    bool _grainFailed = false;
    uint32_t _grainFrame = 0;
    // Cloud gaming mode on NR's finished picture: compiled on first use, from source
    ID3D12PipelineState* _pipelineStateCloud = nullptr;
    bool _cloudFailed = false;
    // Depth of field on NR's finished picture: the focus step and the blur, compiled on first use, from source
    // Colour ranges and the skin-weighted mix of sharpening: compiled on first use, from source
    ID3D12PipelineState* _pipelineStateColour = nullptr;
    ID3D12PipelineState* _pipelineStateSkinMix = nullptr;
    bool _colourFailed = false, _skinMixFailed = false;
    ID3D12PipelineState* _pipelineStateSkinMixInPlace = nullptr;
    bool _skinMixInPlaceFailed = false;
    ID3D12PipelineState* _pipelineStateDofFocus = nullptr;
    ID3D12PipelineState* _pipelineStateDof = nullptr;
    bool _dofFailed = false;
    ID3D12PipelineState* _pipelineStateOpti[4] = {};
    bool _optiPipelineAttempted[4] = {};
    bool _optiFallbackLogged = false;

    uint32_t InNumThreadsX = 16;
    uint32_t InNumThreadsY = 16;

    bool DispatchRCAS(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InMotionVectors,
                      RcasConstants InConstants, ID3D12Resource* OutResource, FrameDescriptorHeap& currentHeap);
    bool DispatchDepthAdaptive(ID3D12PipelineState* pipelineState, ID3D12GraphicsCommandList* InCmdList,
                               ID3D12Resource* InResource, ID3D12Resource* InMotionVectors, ID3D12Resource* InDepth,
                               RcasConstants InConstants, ID3D12Resource* OutResource,
                               FrameDescriptorHeap& currentHeap);
    ID3D12PipelineState* EnsureOptiPipeline(int InVariant);
    bool DispatchBaba(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InMotionVectors,
                      RcasConstants InConstants, ID3D12Resource* OutResource, FrameDescriptorHeap& currentHeap);
    bool DispatchOpti(ID3D12PipelineState* InPipelineState, ID3D12GraphicsCommandList* InCmdList,
                      ID3D12Resource* InResource, ID3D12Resource* InMotionVectors, RcasConstants InConstants,
                      ID3D12Resource* OutResource, FrameDescriptorHeap& currentHeap);

  public:
    bool CreateBufferResource(ID3D12Device* InDevice, ID3D12Resource* InSource, D3D12_RESOURCE_STATES InState);
    void SetBufferState(ID3D12GraphicsCommandList* InCommandList, D3D12_RESOURCE_STATES InState);
    bool Dispatch(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InMotionVectors,
                  RcasConstants InConstants, ID3D12Resource* OutResource, ID3D12Resource* InDepth = nullptr);

    // Film grain (amount 0..0.25) from InResource into OutResource, both the picture's size. False: not run.
    bool DispatchGrain(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* OutResource,
                       float InAmount, bool InIsHdr);

    // Cloud gaming mode from InResource into OutResource; InHistory (the last frame's result, or null for none) calms
    // tiny frame-to-frame changes. denoise, stabilize 0..1; threshold 0..0.2.
    bool DispatchCloud(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InHistory,
                       ID3D12Resource* OutResource, float InDenoise, float InStabilize, float InThreshold, bool InIsHdr);

    struct DofSettings
    {
        float cinemaStrength = 1.0f;   // with letterbox bars (cutscenes, dialogues)
        float gameplayStrength = 0.3f; // without
        float start = 1.0f;            // stops of distance behind the focus where blur begins
        float range = 2.0f;            // stops over which it reaches full blur
        float edgeProtect = 0.12f;     // share of the screen at each edge kept sharp in play (HUD)
        float focusSpeed = 0.15f;      // how fast the focus follows, per frame
        bool nearBlur = false;
        bool depthInverted = true;
        bool isHdr = false;
        unsigned depthX = 0, depthY = 0, depthW = 0, depthH = 0; // the depth's valid region (0 size: whole)
        bool reset = false;            // the focus starts over
    };
    // Depth of field: the focus step writes FocusNext (1x1 R32G32B32A32_FLOAT, UNORDERED_ACCESS) from FocusPrev
    // (NON_PIXEL_SHADER_RESOURCE) and the depth; FocusNext ends as NON_PIXEL_SHADER_RESOURCE; then the blur.
    bool DispatchDof(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* InDepth,
                     ID3D12Resource* FocusPrev, ID3D12Resource* FocusNext, ID3D12Resource* OutResource,
                     const DofSettings& InSettings);

    // Colour ranges: saturation and brightness (1 = unchanged) for green, sand/rock, sky and skin/red.
    struct ColourSettings
    {
        float greenSat = 1, greenBright = 1, sandSat = 1, sandBright = 1, skySat = 1, skyBright = 1, skinSat = 1,
              skinBright = 1;
        bool isHdr = false;
        bool perceptual = false; // the change in OkLab: the hue stays
    };
    bool DispatchColour(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* InResource, ID3D12Resource* OutResource,
                        const ColourSettings& InSettings);
    // Sharpening by skin: Out = Original + (Sharpened - Original) * (skin ? skinAmount : otherAmount)
    bool DispatchSkinMix(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* Sharpened, ID3D12Resource* Original,
                         ID3D12Resource* OutResource, float skinAmount, float otherAmount, bool isHdr,
                         ID3D12Resource* skinMask = nullptr);
    // The same, written into Sharpened itself (UNORDERED_ACCESS; needs typed loads of its format from unordered access)
    bool DispatchSkinMixInPlace(ID3D12GraphicsCommandList* InCmdList, ID3D12Resource* Sharpened,
                                ID3D12Resource* Original, float skinAmount, float otherAmount, bool isHdr,
                                ID3D12Resource* skinMask = nullptr);

    ID3D12Resource* Buffer() { return _buffer; }
    bool CanRender() const { return _init && _buffer != nullptr; }

    RCAS_Dx12(std::string InName, ID3D12Device* InDevice);

    ~RCAS_Dx12();
};
