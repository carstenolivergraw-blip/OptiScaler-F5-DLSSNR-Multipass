#pragma once

#include <d3d12.h>
#include <functional>
#include <d3dx/d3dx12.h>
#include <shaders/Shader_Dx12Utils.h>
#include <shaders/Shader_Dx12.h>

#define FINISHEDFX_NUM_OF_HEAPS 64 // about 10 a frame: several frames in flight must never share one

// Realism effects on NR's finished picture (DlssNr_Late.inl): a HUD mask learned from the picture itself, aerial
// perspective (haze by distance), night vision (colour fades in the dark), halation (glow around bright lights) and a
// vignette, plus putting the HUD back over an effect (depth of field) that should not touch it. Four shader inputs,
// one output; every shader is compiled on first use, from source.
class FinishedFx_Dx12 : public Shader_Dx12
{
  private:
    FrameDescriptorHeap _frameHeaps[FINISHEDFX_NUM_OF_HEAPS];
    int _counter = 0;

    ID3D12PipelineState* _hudLearn = nullptr;
    ID3D12PipelineState* _hudRestore = nullptr;
    ID3D12PipelineState* _hudRestoreInPlace = nullptr;
    ID3D12PipelineState* _lightHalf = nullptr;
    ID3D12PipelineState* _stable = nullptr;
    ID3D12PipelineState* _eyeMeasure = nullptr;
    ID3D12PipelineState* _finish = nullptr;
    ID3D12PipelineState* _sharpAdapt = nullptr;
    ID3D12PipelineState* _realism = nullptr;
    ID3D12PipelineState* _sunFind = nullptr;
    ID3D12PipelineState* _light = nullptr;
    ID3D12PipelineState* _deband = nullptr;
    bool _failed = false;

    bool Ensure();
    FrameDescriptorHeap& NextHeap();

  public:
    struct HudSettings
    {
        float mvScaleX = 1.0f, mvScaleY = 1.0f;
        unsigned motionX = 0, motionY = 0, motionW = 0, motionH = 0; // the motion's valid region (0 size: whole)
        bool isHdr = false;
        bool reset = false;
    };
    // Learns where the HUD is: a pixel that stays the same while the world under it moves. Mask (R32_FLOAT,
    // UNORDERED_ACCESS) is read and written; Current and Previous are the picture now and one frame ago.
    bool LearnHud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* current, ID3D12Resource* previous,
                  ID3D12Resource* motion, ID3D12Resource* mask, const HudSettings& s);

    // Effect = lerp(Effect, Before, hud mask) in place: Effect in UNORDERED_ACCESS, Before and Mask readable. Needs
    // typed loads of Effect's format from unordered access (TypedLoadOk).
    bool RestoreHudInPlace(ID3D12GraphicsCommandList* cmd, ID3D12Resource* effect, ID3D12Resource* before,
                           ID3D12Resource* mask, bool isHdr);

    // Out = lerp(Effect, Before, hud mask): an effect undone where the HUD is.
    bool RestoreHud(ID3D12GraphicsCommandList* cmd, ID3D12Resource* effect, ID3D12Resource* before,
                    ID3D12Resource* mask, ID3D12Resource* out, bool isHdr);

    struct RealismSettings
    {
        bool haze = false;
        float hazeStrength = 0.35f, hazeDistance = 0.5f;
        bool night = false;
        float nightStrength = 0.5f, nightLevel = 0.12f;
        bool halation = false;
        float halationStrength = 0.25f, halationThreshold = 0.8f;
        bool vignette = false;
        float vignetteStrength = 0.15f;
        float indoorStrength = 0.0f; // with the scene measure: less haze indoors
        float sceneStrength = 0.0f;  // with the scene measure: haze and glow by the kind of scene
        bool wet = false;            // wet ground: always, or by the weather read from the sky
        float wetStrength = 0.6f;
        bool wetAlways = false;
        bool distanceColour = false; // far things paler and bluer
        float distanceColourStrength = 0.5f;
        bool depthInverted = true;
        bool isHdr = false;
        bool haveMask = false;
        unsigned depthX = 0, depthY = 0, depthW = 0, depthH = 0;
    };
    // Depth may be null (no haze then); Mask may be null (no HUD protection then).
    // Measure (the scene measure, 4x1, UNORDERED_ACCESS; may be null) lets the haze thin out indoors.
    bool Realism(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth, ID3D12Resource* mask,
                 ID3D12Resource* out, const RealismSettings& s, ID3D12Resource* measure = nullptr);

    struct LightSettings
    {
        bool ao = false;
        float aoStrength = 0.5f, aoRadius = 0.5f;
        float aoFadeDistance = 1.0f, aoDarkFade = 0.0f;
        bool clarity = false;
        float clarityStrength = 0.3f;
        bool clarityFiguresOnly = false;
        bool godRays = false;
        float godRaysStrength = 0.3f, godRaysLength = 0.5f;
        bool indirect = false;
        float indirectStrength = 0.3f;
        bool contact = false; // contact shadows
        float contactStrength = 0.5f, contactLength = 0.5f;
        float contactFadeDistance = 1.0f, contactDarkFade = 0.0f;
        bool depthInverted = true;
        bool isHdr = false;
        bool haveMask = false;
        unsigned depthX = 0, depthY = 0, depthW = 0, depthH = 0;
    };
    // Ambient occlusion, clarity and god rays. Sun (1x1 R32G32B32A32_FLOAT, UNORDERED_ACCESS) is where the brightest
    // sky is, found first; it ends as UNORDERED_ACCESS again. Depth is needed for occlusion and rays.
    // Half (R16G16B16A16_FLOAT, (W+1)/2 x (H+1)/2, UNORDERED_ACCESS, may be null): occlusion and rays are worked out
    // per 2x2 block there and brought back up by depth, so edges stay clean. AfterHalf runs between the two passes.
    bool Light(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth, ID3D12Resource* mask,
               ID3D12Resource* sun, ID3D12Resource* out, const LightSettings& s, ID3D12Resource* half = nullptr,
               const std::function<void()>& afterHalf = {});

    // Debanding: smooth steps in gradients (sky, fog, dark ramps), with a fine dither
    bool Deband(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* out, float strength, float radius,
                bool isHdr, unsigned frame);

    struct StableSettings
    {
        bool shimmer = false;
        float shimmerStrength = 0.5f;
        bool specular = false;
        float specularStrength = 0.5f;
        float mvScaleX = 1.0f, mvScaleY = 1.0f;
        unsigned motionX = 0, motionY = 0, motionW = 0, motionH = 0;
        bool isHdr = false;
        bool haveMask = false;
    };
    // Calmer fine detail (shimmer) and highlights. History: this pass's last result (readable), null when there is none
    // yet; then only the highlights are calmed.
    bool Stabilize(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* history,
                   ID3D12Resource* motion, ID3D12Resource* mask, ID3D12Resource* out, const StableSettings& s);

    struct FinishSettings
    {
        bool motionBlur = false;
        float motionBlurStrength = 0.35f;
        bool eye = false;
        float eyeStrength = 0.4f, eyeSpeed = 0.3f;
        bool autoContrast = false;
        float autoContrastStrength = 0.5f;
        bool perception = false;
        float perceptionStrength = 0.5f;
        bool colourAdapt = false;
        float colourAdaptStrength = 0.5f;
        bool skyGlare = false;
        float skyGlareStrength = 0.4f;
        bool softEdges = false;
        float softEdgesStrength = 0.3f;
        bool skinLight = false;
        float skinLightStrength = 0.5f;
        bool indoor = false;
        float indoorStrength = 0.6f;
        bool scene = false;
        float sceneStrength = 0.6f;
        bool eyeNatural = false; // fast into brightness, slow into the dark
        bool dayLight = false;   // light of the time of day
        float dayLightStrength = 0.5f;
        bool eyeSparkle = false; // catch light in the eyes (DLSS 5's skin mask)
        float eyeSparkleStrength = 0.4f;
        bool leafLight = false;  // light through leaves
        float leafLightStrength = 0.5f;
        bool localAdapt = false; // local eye adaptation
        float localAdaptStrength = 0.4f;
        bool autoMeasure = false;      // measure the scene for the scene and fight automatics alone
        float fightSensitivity = 0.5f; // the fight automatic's sensitivity
        bool depthInverted = true;
        unsigned depthX = 0, depthY = 0, depthW = 0, depthH = 0;
        bool eyeReset = false; // the scene measure starts over
        float mvScaleX = 1.0f, mvScaleY = 1.0f;
        unsigned motionX = 0, motionY = 0, motionW = 0, motionH = 0;
        bool isHdr = false;
        bool haveMask = false;
    };
    // Motion blur, soft edges, light through skin, sky glare, auto contrast, perception, colour and eye adaptation.
    // Adapt: 4x1 R32G32B32A32_FLOAT in UNORDERED_ACCESS, kept between frames (the scene measure); it ends in
    // UNORDERED_ACCESS again. Depth (may be null) is for the sky and indoors. False when none can run.
    bool Finish(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* motion, ID3D12Resource* mask,
                ID3D12Resource* adapt, ID3D12Resource* out, const FinishSettings& s, ID3D12Resource* depth = nullptr,
                ID3D12Resource* skinMask = nullptr);

    struct SharpSettings
    {
        bool byDistance = false, byMotion = false;
        float strength = 0.5f;
        float mvScaleX = 1.0f, mvScaleY = 1.0f;
        unsigned motionX = 0, motionY = 0, motionW = 0, motionH = 0;
        unsigned depthX = 0, depthY = 0, depthW = 0, depthH = 0;
        bool depthInverted = true;
        bool isHdr = false;
        bool haveMask = false;
    };
    // Sharpening by distance (near sharper) and by motion (still sharper). False when neither can run.
    bool SharpAdapt(ID3D12GraphicsCommandList* cmd, ID3D12Resource* in, ID3D12Resource* depth, ID3D12Resource* motion,
                    ID3D12Resource* mask, ID3D12Resource* out, const SharpSettings& s);

    FinishedFx_Dx12(std::string InName, ID3D12Device* InDevice);
    ~FinishedFx_Dx12();
};
