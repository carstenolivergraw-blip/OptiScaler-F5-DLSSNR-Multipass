// Included inside namespace DlssNr. All entry points share g_nrMutex.
namespace Late
{
using Microsoft::WRL::ComPtr;
struct Slot
{
    ComPtr<ID3D12Resource> depth, motion, linear, encoded, residual;
    // Optical F5Low's guides the slot's list read in place of `motion` (MotionSource=optical): held until it records again
    ComPtr<ID3D12Resource> flowMotion, flowMask;
    // MotionSource=optical with a depth-stencil depth (NBA 2K27: D32_FLOAT_S8X24_UINT): `depth` keeps that format, which
    // NR reads but a compute shader cannot view (only a typeless resource is cast), so the flow gets its own copy in the
    // typeless family, read as `flowDepthView`. Null when the flow can read `depth` itself or nothing asks for it.
    ComPtr<ID3D12Resource> flowDepth;
    DXGI_FORMAT flowDepthView = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Fence> fence;
    // Signalled to `ready` on the producer queue right after `fence`; a present on another queue waits on it on the GPU.
    // Apart from `fence` because the watchdog may signal it from the CPU (DlssNr_CrossQueueGate.h).
    ComPtr<ID3D12Fence> gate;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12CommandQueue> producerQueue; // real queue that signals `ready`; held so its identity stays valid
    ID3D12CommandList* producer = nullptr; // identity only; never dereferenced
    DlssNrFrameInfo frame {};
    uint64_t ready = 0, done = 0, serial = 0;
    bool pending = false, submitted = false, expired = false, residualOnly = false, sceneLinear = true;
    bool gated = false; // the producer queue signalled `gate` for this capture
};
std::array<Slot, 4> slots;
ComPtr<ID3D12Device> device;
uint64_t serial = 0, successes = 0, stillRendering = 0, lastApplicationSuccesses = 0;
uint64_t lastAppliedEpoch = 0; // capture epoch of the last picture NR ran on; 0: none yet (FinishedHistoryGap)
bool loggedCrossQueue = false;
// The last present found captures waiting only for another output size (the game shrinks or grows its upscaled picture
// before presenting it). Keeps Acquire from replacing that reason with "Waiting for the previous picture".
bool sizeMismatch = false;
uint64_t sizeMismatchRun = 0; // presents in a row that found only other-size captures; reset when NR runs
std::string status = "Waiting for a finished picture.";
bool reset = true;
// Native input's own history reset (ApplyNativeInput, ApplyVirtualUpscalerInput), apart from `reset` above: the swap chain
// path cancels, and so sets `reset`, on every present while Finished Picture is off, which is how Optical F5Low's
// "NR + frame generation" mode runs. Shared, it reset NR's history on every frame there: NR's edits flickered.
bool nativeReset = true;
// Capture epoch of the last picture NR ran on with a Vulkan game's own guides (ApplyFinishedGameGuides); 0: none yet
// (FinishedHistoryGap), and again after a frame NR did not run on.
uint64_t gameGuidesApplied = 0;

// What the native producer offered for one present (DlssNr::PublishOpticalMotion), and the source the last finished
// picture was given (DlssNr_OpticalMotion.h). Held: the producer may replace its guides while a list still reads them.
struct OpticalOffer
{
    ComPtr<ID3D12Resource> motion, mask;
    OpticalMotion::Present present; // identities only
    // The flow's history broke (scene cut, queue change): kept until a picture takes the flow, so a fallback present
    // in between does not lose it
    bool reset = false;
    // Published by this present's producer run and not taken yet. With frame generation, F5Low's own present thread
    // moves State::frameCount between the producer and this pass inside one FGPresent (NBA 2K27, 2026-11-28), so the
    // present is matched by this token plus the queue, picture and size, not by the count; taken once.
    bool fresh = false;
};
OpticalOffer optical;
bool lastMotionWanted = false;
// The same for the game's guides on a native Vulkan game (ApplyFinishedGameGuides with a flow): the setting the last
// picture there was made under, so a switch starts NR's history over
bool lastGuidesMotionWanted = false;

// Native input's HDR10 scratch pair (no slot to keep it in): NR's linear scRGB picture and the PQ result in the picture's
// own format. Recreated when the picture's size or format changes. A replaced buffer is kept until the frame number has
// moved kRetireFrames past the frame it was replaced in: lists recorded before that may still be reading it on the GPU,
// however many resizes come in between (dragging a window edge resizes every frame). Released with the NR state (Shutdown).
struct NativeHdr
{
    struct Retired
    {
        ComPtr<ID3D12Resource> resource;
        unsigned long long epoch = 0; // the frame it was replaced in
    };

    // Well past the frames a swap chain keeps in flight (three at most here).
    static constexpr unsigned long long kRetireFrames = 8;

    ComPtr<ID3D12Resource> linear, encoded;
    std::vector<Retired> retired;
};
NativeHdr nativeHdr;

std::atomic<bool> tracking { false };
inline constexpr GUID colorSpaceKey = { 0x34a31e7b, 0x84c5, 0x44ef, { 0xa7, 0x4d, 0x6b, 0xd3, 0x60, 0x8c, 0xe5, 0x22 } };

void Say(const char* message)
{
    if (status != message)
    {
        status = message;
        LOG_INFO("DLSS-NR finished picture: {}", message);
    }
}

// Never destroyed: its thread may still be watching at unload, and joining it there would hold the loader lock.
CrossQueueGate::Watchdog& Gate()
{
    static auto* watchdog = new CrossQueueGate::Watchdog(std::chrono::milliseconds(1500));
    return *watchdog;
}

// [DlssNr] FinishedGpuWait: may this present queue a GPU wait on the game's render queue? Called on every present
// that reaches ApplyFinishedColor with Finished Picture on; `captured` = a capture of the game's frame is waiting.
// Skyrim (v0.1.40-pre1 tester): the device was reset on the first frames of a DLSS-G context made again after the
// upscaler was rebuilt, with the present waiting on the gate. Mode 2 keeps the wait off for a settle after frame
// generation turns on/off/pauses or the upscaler changes; mode 3 keeps it off while OptiScaler's frame generation is
// attached. Without the wait, frames still rendering at present are skipped, as before #362.
bool GpuWaitAllowed(bool captured)
{
    const auto mode = Config::Instance()->DlssNrFinishedGpuWait.value_or_default();
    if (mode == 0)
        return false;
    if (mode == 1)
        return true;
    auto& state = State::Instance();
    auto* fg = state.currentFG;
    if (mode == 3)
        return fg == nullptr;
    struct Seen
    {
        const void* fg = nullptr;
        uint32_t upscaler = 0; // the upscaler object's serial, not its address (a rebuild can reuse the address)
        bool generating = false;
    };
    static Seen seen {};
    static uint32_t presentsSince = 0;
    static uint32_t uncaptured = 0; // presents in a row with nothing captured (loading screen, upscaler gone)
    static bool settleLogged = false;
    static std::chrono::steady_clock::time_point changedAt {};
    const Seen now { fg, state.currentFeature != nullptr ? state.currentFeature->CreatedSerial() : 0u,
                     fg && fg->IsActive() && !fg->IsPaused() };
    // A long stretch without captures counts as a change for as long as it lasts, so the settle starts when captures
    // come back: frame generation and the upscaler can both be rebuilt inside it without this function seeing either
    constexpr uint32_t kGapPresents = 30;
    uncaptured = captured ? 0 : (uncaptured < UINT32_MAX ? uncaptured + 1 : uncaptured);
    if (now.fg != seen.fg || now.upscaler != seen.upscaler || now.generating != seen.generating ||
        uncaptured >= kGapPresents)
    {
        // Once per settle: a state that flips often keeps the wait off without a line each time
        if (!settleLogged && (presentsSince != 0 || seen.fg || seen.upscaler))
        {
            settleLogged = true;
            LOG_INFO("DLSS-NR finished picture: frame generation or the upscaler changed; the present stops waiting "
                     "on the GPU for a moment (frames still rendering are skipped meanwhile)");
        }
        seen = now;
        presentsSince = 0;
        changedAt = std::chrono::steady_clock::now();
    }
    if (presentsSince < UINT32_MAX)
        ++presentsSince;
    constexpr uint32_t kSettlePresents = 120;
    constexpr auto kSettleTime = std::chrono::seconds(2);
    const bool settled = presentsSince > kSettlePresents && std::chrono::steady_clock::now() - changedAt >= kSettleTime;
    if (settled)
        settleLogged = false;
    return settled;
}

// Slots whose gate the watchdog freed: their guide copy may still be pending and their fence now runs out of order, so
// they are never used again (pending without a submission: Acquire, Cancel, the reset hook and the resize wait skip
// them). Costs one of the four slots, once per session.
void QuarantineAbandoned()
{
    for (const auto serial : Gate().TakeAbandoned())
        for (auto& slot : slots)
            if (slot.serial == serial)
            {
                slot.pending = true;
                slot.submitted = false;
                slot.expired = true;
                slot.gated = false;
                slot.producer = nullptr;
                reset = true;
                LOG_WARN("DLSS-NR finished picture: the game's render queue did not finish a frame within 1.5 s of its "
                         "present; the present no longer waits for it this session (frames still rendering at present "
                         "are skipped)");
            }
}

bool Finished(const Slot& slot)
{
    return !slot.fence || (slot.fence->GetCompletedValue() != UINT64_MAX &&
                          slot.fence->GetCompletedValue() >= slot.done);
}

// The pair for a picture of this size and format, in frame `epoch` (native::PresentEpoch). False when it could not be made.
bool EnsureNativeHdr(const D3D12_RESOURCE_DESC& desc, unsigned long long epoch)
{
    // Buffers replaced long enough ago that no list still in flight can read them. A frame number that went backwards (a
    // new frame source) keeps them a while longer, which only costs memory.
    std::erase_if(nativeHdr.retired, [epoch](const NativeHdr::Retired& old)
                  { return epoch >= old.epoch && epoch - old.epoch > NativeHdr::kRetireFrames; });

    const auto ensure = [&](ComPtr<ID3D12Resource>& resource, DXGI_FORMAT format)
    {
        if (resource)
        {
            const auto have = resource->GetDesc();

            if (have.Width == desc.Width && have.Height == desc.Height && have.Format == format)
                return true;

            nativeHdr.retired.push_back({ std::move(resource), epoch });
        }

        resource.Attach(CreateScratch(device.Get(), format, (unsigned) desc.Width, desc.Height));
        return resource != nullptr;
    };

    return ensure(nativeHdr.linear, DXGI_FORMAT_R16G16B16A16_FLOAT) && ensure(nativeHdr.encoded, desc.Format);
}

ID3D12CommandQueue* RealQueue(ID3D12CommandQueue* queue)
{
    ID3D12CommandQueue* real = nullptr;
    return Util::CheckForRealObject(__FUNCTION__, queue, (IUnknown**) &real) ? real : queue;
}

void Cancel()
{
    // Submitted copies may still be in flight; their fences still protect reuse.
    for (auto& slot : slots)
    {
        slot.expired = true;
        if (slot.submitted)
            slot.pending = false;
    }
    reset = true;
    lastAppliedEpoch = 0;
    sizeMismatch = false;
    sizeMismatchRun = 0;
}

// Presents OptiScaler's own frame generation shows per game frame: 1 + the generated ones while it generates.
uint32_t PresentsPerGameFrame()
{
    const auto fg = State::Instance().currentFG;
    return native::lowlatency::ShownPerRendered(fg != nullptr && fg->IsGenerating(),
                                                fg != nullptr ? fg->GetInterpolatedFrameCount() : 0);
}

bool Clone(ComPtr<ID3D12Resource>& copy, ID3D12Resource* source, const D3D12_RESOURCE_DESC& want)
{
    // Mips and array slices are fine: the copy keeps only the top level (CopyFinishedGuide).
    if (want.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || want.SampleDesc.Count != 1)
        return false;
    if (copy)
    {
        const auto have = copy->GetDesc();
        if (have.Width != want.Width || have.Height != want.Height ||
            have.Format != TypedGuideFormat(want.Format))
            copy.Reset(); // caller checked the previous GPU fence
    }
    if (!copy)
        copy.Attach(CreateGuideClone(device.Get(), source, true));
    return copy != nullptr;
}

Slot* Acquire(ID3D12GraphicsCommandList* cmd)
{
    if (!cmd || State::Instance().swapchainInteropApi != SwapchainInteropApi::None)
    { Say("This option needs a native DirectX 12 game."); return nullptr; }
    if (StreamlinePicture::PauseEvaluation())
    {
        Cancel();
        Say("Paused: native frame generation has no application-picture handoff.");
        return nullptr;
    }
    ComPtr<ID3D12Device> currentDevice;
    if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&currentDevice))))
        return nullptr;
    if (device && device != currentDevice)
    {
        Say("The graphics device changed. Restart the game to use this option.");
        return nullptr;
    }
    device = currentDevice;
    tracking.store(true);
    QuarantineAbandoned(); // before a slot whose gate the watchdog freed can look finished
    // Only the lightweight submission hook is needed, including when FG is disabled.
    ResTrack_Dx12::HookLateNrQueue(device.Get());
    Slot* next = nullptr;
    for (auto& slot : slots)
        if (!slot.pending && Finished(slot)) { next = &slot; break; }
    if (!next)
    {
        // This frame gets no capture: an older frame's pending one must not be composed onto its picture.
        // Captures of this frame (a game may evaluate more than once) stay.
        const auto now = State::Instance().frameCount;
        for (auto& slot : slots)
        {
            if (slot.submitted && slot.pending && slot.frame.SubmissionEpoch < now)
            {
                reset |= slot.frame.Reset; // dropped unapplied: keep the game's reset flag
                slot.pending = false;
            }
        }
        if (!sizeMismatch)
            Say("Waiting for the previous picture to finish.");
        return nullptr;
    }
    auto& slot = *next;
    if (!slot.commands)
    {
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slot.fence))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&slot.gate))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                                            IID_PPV_ARGS(&slot.commands))) || FAILED(slot.commands->Close()))
        {
            slot.commands.Reset(); slot.allocator.Reset(); slot.fence.Reset(); slot.gate.Reset();
            Say("Could not prepare the finished-picture option.");
            return nullptr;
        }
        slot.commands->SetName(L"DLSS-NR finished picture"); // named for the D3D12 device-removed report
    }
    return next;
}

// The typeless family a depth-stencil format is copied into for a compute shader, and the view that reads its depth.
// False: not a depth-stencil format (the guide clone's typed format is read directly).
bool FlowDepthFormats(DXGI_FORMAT format, DXGI_FORMAT& typeless, DXGI_FORMAT& view)
{
    switch (format)
    {
    case DXGI_FORMAT_D32_FLOAT:
        typeless = DXGI_FORMAT_R32_TYPELESS;
        view = DXGI_FORMAT_R32_FLOAT;
        return true;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        typeless = DXGI_FORMAT_R32G8X24_TYPELESS;
        view = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        return true;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        typeless = DXGI_FORMAT_R24G8_TYPELESS;
        view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        return true;
    case DXGI_FORMAT_D16_UNORM:
        typeless = DXGI_FORMAT_R16_TYPELESS;
        view = DXGI_FORMAT_R16_UNORM;
        return true;
    default:
        return false;
    }
}

// The flow's copy of a depth-stencil depth (Slot::flowDepth): the game's size, top level only, resting in COPY_DEST.
// Reused while the size and format stay (the caller checked the slot's previous GPU fence, as for Clone).
bool EnsureFlowDepth(Slot& slot, const D3D12_RESOURCE_DESC& want, DXGI_FORMAT typeless, DXGI_FORMAT view)
{
    if (slot.flowDepth)
    {
        const auto have = slot.flowDepth->GetDesc();
        if (have.Width != want.Width || have.Height != want.Height || have.Format != typeless)
            slot.flowDepth.Reset(); // a list still reading the old one holds its own reference (NativeDriver)
    }
    if (!slot.flowDepth)
    {
        D3D12_RESOURCE_DESC desc = want;
        desc.Format = typeless;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        desc.MipLevels = 1;
        desc.DepthOrArraySize = 1;
        desc.Alignment = 0;
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&slot.flowDepth))))
            return false;
        slot.flowDepth->SetName(L"DLSS-NR finished picture: depth for the Optical F5Low flow");
    }
    slot.flowDepthView = view;
    return true;
}

void Arm(Slot& slot, ID3D12GraphicsCommandList* cmd)
{
    slot.producer = cmd;
    ID3D12GraphicsCommandList* real = nullptr;
    if (Util::CheckForRealObject(__FUNCTION__, cmd, (IUnknown**) &real)) slot.producer = real;
    DlssNrWatchedLists::Add(slot.producer); // the submit/reset hooks must hear about this list
    slot.serial = ++serial;
    slot.ready = slot.done + 1;
    slot.done = slot.ready;
    slot.submitted = false;
    slot.expired = false;
    slot.pending = true;
    slot.gated = false;
}

void Capture(ID3D12GraphicsCommandList* cmd, NVSDK_NGX_Parameter* params, bool rr)
{
    if (!params) return;
    auto* depth = GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    auto* motion = GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");
    auto* output = GetResource(params, NVSDK_NGX_Parameter_Output, "DLSSD.Output");
    // Depth is optional: NR runs without it.
    if (!motion || !output)
    { Cancel(); Say("Waiting for the game's movement data."); return; }
    auto* next = Acquire(cmd);
    if (!next) return;
    auto& slot = *next;
    const auto depthDesc = depth ? depth->GetDesc() : D3D12_RESOURCE_DESC {};
    const auto motionDesc = motion->GetDesc();
    // Logs a guide the copy could not take, once per shape, so the next unsupported case names itself.
    const auto refuse = [](const char* name, const D3D12_RESOURCE_DESC& d)
    {
        static std::set<std::tuple<std::string, UINT64, UINT, UINT16, UINT16, UINT, int, unsigned>> logged;
        if (!logged.emplace(name, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.SampleDesc.Count,
                            (int) d.Format, (unsigned) d.Flags).second)
            return;
        LOG_WARN("DLSS-NR finished picture: cannot copy the game's {} (dimension {}, {}x{}, array {}, mips {}, samples {}, "
                 "format {}, flags 0x{:X})",
                 name, (int) d.Dimension, d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, d.SampleDesc.Count,
                 (int) d.Format, (unsigned) d.Flags);
    };
    if (depth && !Clone(slot.depth, depth, depthDesc))
    {
        refuse("depth", depthDesc);
        depth = nullptr; // NR runs without depth rather than skipping the frame
    }
    if (!depth) slot.depth.Reset(); // no stale depth from an earlier frame
    if (!Clone(slot.motion, motion, motionDesc))
    {
        refuse("motion vectors", motionDesc);
        Say("The game's movement data is not supported.");
        return;
    }
    slot.residualOnly = false;
    slot.frame = {};
    auto& frame = slot.frame;
    unsigned flags = 0, gameReset = 0;
    params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags);
    params->Get(NVSDK_NGX_Parameter_Reset, &gameReset);
    frame.Reset = gameReset != 0;
    frame.DepthInverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    frame.MotionVectorsLowResolution = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    frame.RayReconstruction = rr;
    const auto outputDesc = output->GetDesc();
    frame.OutputWidth = (unsigned) outputDesc.Width;
    frame.OutputHeight = outputDesc.Height;
    params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &frame.RenderSubrectWidth);
    params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &frame.RenderSubrectHeight);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &frame.DepthSubrectBaseX);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &frame.DepthSubrectBaseY);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, &frame.MotionSubrectBaseX);
    params->Get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, &frame.MotionSubrectBaseY);
    params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &frame.MvScaleX);
    params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &frame.MvScaleY);
    frame.ColourIsLinearHdr = false;
    frame.IndependentCommands = true;
    frame.FinishedPicture = true;
    frame.OutputArrivalState = D3D12_RESOURCE_STATE_PRESENT;
    frame.SubmissionEpoch = State::Instance().frameCount;
    // Resolve exactly the regions Dispatch will read, independently for depth and motion.
    // Preserve the allocation, offsets, formats and units, including output-resolution MV.
    const auto regions = ResolveGuideRegions(
        { (unsigned) depthDesc.Width, depthDesc.Height }, { (unsigned) motionDesc.Width, motionDesc.Height },
        { frame.RenderSubrectWidth, frame.RenderSubrectHeight }, { frame.OutputWidth, frame.OutputHeight },
        frame.MotionVectorsLowResolution, frame.DepthSubrectBaseX, frame.DepthSubrectBaseY,
        frame.MotionSubrectBaseX, frame.MotionSubrectBaseY);
    const auto copy = [&](ID3D12Resource* source, ID3D12Resource* destination,
                          const D3D12_RESOURCE_DESC& desc, GuideRegion region)
    {
        if (!source) return;
        // Only the top level is read. With more subresources, only that one is moved: the game's lower mips (a depth
        // pyramid) may rest in another state, which a whole-resource barrier would get wrong.
        const bool whole = desc.MipLevels == 1 && desc.DepthOrArraySize == 1;
        const auto move = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
        {
            if (whole) { Barrier(cmd, source, from, to); return; }
            D3D12_RESOURCE_BARRIER b {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = source;
            b.Transition.Subresource = 0;
            b.Transition.StateBefore = from;
            b.Transition.StateAfter = to;
            cmd->ResourceBarrier(1, &b);
        };
        move(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        CopyFinishedGuide(cmd, destination, source, desc, region);
        move(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // The copy returns to COPY_DEST after the late dispatch.
    };
    copy(depth, slot.depth.Get(), depthDesc, regions.depth);
    // MotionSource=optical (either user): a depth-stencil depth also goes into the flow's own typeless copy
    DXGI_FORMAT flowTypeless = DXGI_FORMAT_UNKNOWN, flowView = DXGI_FORMAT_UNKNOWN;
    const bool flowWants = Config::Instance()->DlssNrMotionSourceOptical.value_or_default() ||
                           Config::Instance()->FGMotionSourceOptical.value_or_default();
    if (depth && flowWants && FlowDepthFormats(depthDesc.Format, flowTypeless, flowView) &&
        EnsureFlowDepth(slot, depthDesc, flowTypeless, flowView))
        copy(depth, slot.flowDepth.Get(), depthDesc, regions.depth);
    else
    {
        slot.flowDepth.Reset();
        slot.flowDepthView = DXGI_FORMAT_UNKNOWN;
    }
    copy(motion, slot.motion.Get(), motionDesc, regions.motion);
    Arm(slot, cmd);
}

bool CaptureResidual(ID3D12GraphicsCommandList* cmd, ID3D12Resource* clean, ID3D12Resource* residual,
                     float scale, bool sceneLinear)
{
    auto* next = Acquire(cmd);
    if (!next) return false;
    auto& slot = *next;
    if (!Clone(slot.residual, residual, residual->GetDesc()))
    { Say("The upscaled changes could not be saved."); return false; }
    Barrier(cmd, residual, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->CopyResource(slot.residual.Get(), residual);
    Barrier(cmd, residual, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    slot.frame = {};
    slot.frame.OutputWidth = (unsigned) clean->GetDesc().Width;
    slot.frame.OutputHeight = clean->GetDesc().Height;
    slot.frame.PreExposure = scale;
    slot.frame.SubmissionEpoch = State::Instance().frameCount;
    slot.residualOnly = true;
    slot.sceneLinear = sceneLinear;
    Arm(slot, cmd);
    return true;
}

// Publish copied guides only after the producer list executes. Expired recordings still need
// their fence signal, otherwise an unsubmitted capture could never safely be reused.
void Submitted(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    for (auto& slot : slots)
        if (slot.pending && !slot.submitted)
            for (UINT i = 0; i < count; ++i)
                if (lists[i] == slot.producer)
                {
                    // Signal after ExecuteCommandLists, never when merely recording the copy.
                    slot.submitted = true;
                    if (slot.expired) slot.pending = false; // still signal: protect an unsubmitted expired capture
                    slot.producerQueue = RealQueue(queue);
                    if (FAILED(queue->Signal(slot.fence.Get(), slot.ready)))
                    {
                        // The copy already executed. Keep its unsignalled fence protecting
                        // the slot instead of treating this as a discarded recording.
                        slot.pending = false;
                        Say("The graphics queue stopped. Restart the game to retry.");
                    }
                    else
                        slot.gated = slot.gate && SUCCEEDED(queue->Signal(slot.gate.Get(), slot.ready));
                    break;
                }
}

} // namespace Late

void FinishedPictureResetCommandList(ID3D12CommandList* cmd)
{
    // Nearly every reset is of a list NR never recorded on: no lock for those (DlssNr_WatchedLists.h)
    const void* list = cmd;
    if (!DlssNrWatchedLists::Any(1, &list)) return;

    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    DlssNrWatchedLists::Remove(1, &list);
    NrLifetime().ResetRecording(cmd);
    SuperiorRun::ResetRecording(cmd);
    if (g_gpuTime) g_gpuTime->ResetRecording(cmd);
    if (g_ngxTime) g_ngxTime->ResetRecording(cmd);
    if (g_scanTime) g_scanTime->ResetRecording(cmd);
    // Reuse's coverage readbacks: a recording thrown away frees its slot, since no fence will ever be signalled for it.
    DetailReuse::ResetRecording(cmd);
    SceneCut::ResetRecording(cmd); // the scene-cut flag's readbacks, the same way
    if (!Late::tracking.load()) return;
    for (auto& slot : Late::slots)
        if (slot.pending && !slot.submitted && slot.producer == cmd)
        {
            slot.pending = false;
            slot.done = slot.ready - 1; // discarded recording: no GPU signal was promised
            Late::reset = true;
        }
}

bool WaitForFinishedPicture()
{
    if (!Late::tracking.load()) return true;
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    Late::Cancel();
    for (auto& slot : Late::slots)
    {
        // A capture-only slot signals on the producer queue, which may itself wait on a present.
        if (!slot.submitted || !TouchedBackBuffer(slot.ready, slot.done) || Late::Finished(slot)) continue;
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return false;
        const auto hr = slot.fence->SetEventOnCompletion(slot.done, event);
        const bool finished = SUCCEEDED(hr) && WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
        CloseHandle(event);
        if (!finished) return false;
    }
    return true;
}

std::string FinishedPictureStatus()
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    return Late::status;
}

void FinishedPictureSubmitted(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    // Every submit in the process comes here, on any thread: only one with a list NR recorded on takes the lock NR
    // holds while it records (DlssNr_WatchedLists.h)
    const auto watched = reinterpret_cast<const void* const*>(lists);
    if (!DlssNrWatchedLists::Any(count, watched)) return;

    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    DlssNrWatchedLists::Remove(count, watched);
    NrLifetime().Submitted(queue, count, lists);
    // A list stays open until it is reset (or replayed): its reset must still reach NrLifetime.
    for (UINT i = 0; i < count; ++i)
        if (NrLifetime().Open(lists[i]))
            DlssNrWatchedLists::Add(lists[i]);
    SuperiorRun::Submitted(queue, count, lists);
    if (g_gpuTime) g_gpuTime->Submitted(queue, count, lists);
    if (g_ngxTime) g_ngxTime->Submitted(queue, count, lists);
    if (g_scanTime) g_scanTime->Submitted(queue, count, lists);
    // Reuse's coverage readbacks: a copy is safe to read once the list it was recorded on has been executed.
    DetailReuse::Submitted(queue, count, lists);
    SceneCut::Submitted(queue, count, lists); // the scene-cut flag's readbacks, the same way
    if (!Late::tracking.load()) return;
    Late::Submitted(queue, count, lists);
}

void FinishedPictureColorSpace(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE colorSpace)
{
    swapchain->SetPrivateData(Late::colorSpaceKey, sizeof(colorSpace), &colorSpace);
}

// An HDR10 (PQ) picture goes to NR as linear scRGB and comes back as PQ. Both finished-picture paths (the game's swap chain
// above and native input below) record the two conversions here, so they cannot drift. `pictureState` is the state the
// picture is in on entry and is left in; `linear` rests in UNORDERED_ACCESS before the decode's result is read.

// PQ picture -> `linear` (R16G16B16A16_FLOAT). False when the pass could not run.
static bool RecordPqDecode(ID3D12GraphicsCommandList* cmd, ID3D12Resource* color, D3D12_RESOURCE_STATES pictureState,
                           ID3D12Resource* linear, const DlssNrConstants& conversion)
{
    Barrier(cmd, color, pictureState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const bool decoded = g_compose->DispatchResidualPass(cmd, conversion, color, nullptr, nullptr, nullptr, linear);
    Barrier(cmd, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, pictureState);
    return decoded;
}

// `linear` (NR's result) -> PQ over `color`, through `encoded` (the picture's own format). The original picture is the
// second input of the pass (what the encode keeps of it). `linear` is left in UNORDERED_ACCESS.
static void RecordPqEncode(ID3D12GraphicsCommandList* cmd, ID3D12Resource* linear, ID3D12Resource* color,
                           D3D12_RESOURCE_STATES pictureState, ID3D12Resource* encoded, const DlssNrConstants& decoded,
                           bool privateGraphicsList = false)
{
    // The native/virtual-input callers share the game's list: leave all graphics state alone there.
    const auto pictureDesc = color->GetDesc();
    if (privateGraphicsList && pictureDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM &&
        (pictureDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
        (pictureDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 &&
        g_compose->RecordFinishedPqRaster(cmd, linear, color, pictureState)) return;
    DlssNrConstants conversion = decoded;
    conversion.Mode = 1;
    Barrier(cmd, linear, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if ((pictureDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
        g_compose->FinishedPqDirectReady(pictureDesc.Format))
    {
        // Same per-pixel PQ math and alpha preservation; retain the separate path
        // when typed UAV loads/stores or PSO creation are unavailable.
        conversion.Mode = 6;
        Barrier(cmd, color, pictureState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const bool direct = g_compose->DispatchResidualPass(cmd, conversion, linear, nullptr, nullptr, nullptr, color);
        Barrier(cmd, color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, pictureState);
        if (direct && pictureState == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            D3D12_RESOURCE_BARRIER order {};
            order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            order.UAV.pResource = color;
            cmd->ResourceBarrier(1, &order);
        }
        if (direct)
        {
            Barrier(cmd, linear, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            return;
        }
        conversion.Mode = 1;
    }
    Barrier(cmd, color, pictureState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (g_compose->DispatchResidualPass(cmd, conversion, linear, nullptr, color, nullptr, encoded))
    {
        Barrier(cmd, encoded, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(cmd, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cmd->CopyResource(color, encoded);
        Barrier(cmd, color, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(cmd, encoded, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    Barrier(cmd, color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, pictureState);
    Barrier(cmd, linear, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

// Shared production slot selection; application captures expire at the app Present boundary,
// ordinary lower presents retain their short presentation-epoch window.
static FinishedPick SelectFinishedInput(ID3D12CommandQueue* queue, const D3D12_RESOURCE_DESC& desc,
                                       bool residualOnly, bool gameFrameHandoff, uint64_t snapshot, size_t& index,
                                       std::array<FinishedInput, std::tuple_size_v<decltype(Late::slots)>>& inputs)
{
    const auto epoch = State::Instance().frameCount;
    auto* presentQueue = Late::RealQueue(queue);
    for (size_t i = 0; i < Late::slots.size(); ++i)
    {
        auto& slot = Late::slots[i];
        if (!slot.pending || slot.expired || !slot.submitted || (gameFrameHandoff && slot.serial > snapshot))
            continue;
        // Counted in presents, and frame generation adds some per game frame; a missed game frame is FinishedHistoryGap's job
        if (!gameFrameHandoff && FinishedStale(epoch, slot.frame.SubmissionEpoch, Late::PresentsPerGameFrame()))
        {
            Late::reset |= slot.frame.Reset; // dropped unapplied: keep the game's reset flag
            slot.expired = true;
            if (slot.submitted) slot.pending = false;
            continue;
        }
        inputs[i] = { slot.residualOnly == residualOnly && slot.frame.OutputWidth == desc.Width &&
                          slot.frame.OutputHeight == desc.Height,
                      slot.serial, slot.submitted && slot.producerQueue.Get() == presentQueue,
                      slot.submitted ? slot.fence->GetCompletedValue() : 0, slot.ready };
    }
    // No wait is queued here: a present on another queue waits on the slot's gate, under the watchdog (ApplyFinishedColor).
    return PickFinishedInput(inputs.data(), inputs.size(), index);
}

// The caller holds g_nrMutex. Handoff callers read all swapchain metadata before entering
// this lock: Streamline can hold its own lock while submitting commands that take g_nrMutex.
// Sharpening after NR on the finished picture: its own RCAS (the upscaler's belongs to a feature that is not here) and
// a scratch the result is written to. A frame that cannot sharpen is left as NR made it.
static std::unique_ptr<RCAS_Dx12> g_finishedRcas;
static Late::ComPtr<ID3D12Resource> g_finishedSharpOut;

static std::unique_ptr<FakeHdr_Dx12> g_finishedFakeHdr;
// Cloud gaming mode's last result (NON_PIXEL_SHADER_RESOURCE between frames), valid while the mode ran last frame
// Realism effects and the HUD mask (FinishedFx_Dx12): the mask (R32_FLOAT, UNORDERED_ACCESS between frames) and the
// picture of the last frame it learned from (NON_PIXEL_SHADER_RESOURCE)
static std::unique_ptr<FinishedFx_Dx12> g_finishedFx;
static Late::ComPtr<ID3D12Resource> g_hudMask;
static Late::ComPtr<ID3D12Resource> g_hudPrev;
static bool g_hudPrevValid = false;
// God rays' sun (1x1, UNORDERED_ACCESS between frames)
static Late::ComPtr<ID3D12Resource> g_sunSpot;
static unsigned g_debandFrame = 0;
// Sharpening by skin: where the weighted mix is written before it goes back into the chain (UNORDERED_ACCESS)
static Late::ComPtr<ID3D12Resource> g_skinMixOut;
// The finished picture's width, for the TV profile (DlssNr_Menu.cpp)
static std::atomic<unsigned> g_finishedWidth { 0 }, g_finishedHeight { 0 };
static Late::ComPtr<ID3D12Resource> g_cloudHistory;
static bool g_cloudHistoryValid = false;
// Depth of field's eased focus: two 1x1 textures used in turn (the last written in NON_PIXEL_SHADER_RESOURCE)
static Late::ComPtr<ID3D12Resource> g_dofFocus[2];
static unsigned g_dofFocusIndex = 0;
static bool g_dofValid = false;
static bool g_dofFresh = false; // the pair was just made: the next one to write is already writable

// What each step after NR costs on the GPU ([DlssNr] ShowCosts, shown in Extras): a timestamp after every step, resolved
// into a readback ring and read back several frames later, when the GPU is long past it. Smoothed, in milliseconds.
namespace FxTiming
{
constexpr int kStamps = 24;
constexpr int kRing = 8;
static Late::ComPtr<ID3D12QueryHeap> g_heap;
static Late::ComPtr<ID3D12Resource> g_readback;
static bool g_failed = false;
static bool g_active = false; // stamps are being written into this frame's list
static unsigned g_slot = 0;
static int g_count[kRing] = {};
static uint8_t g_stepOf[kRing][kStamps] = {};
static uint64_t g_frequency = 0;
static std::mutex g_mutex;
static float g_ms[kFinishedStepCount] = {};
static bool g_seen[kFinishedStepCount] = {};
static unsigned g_framesSeen = 0;

static void ReadSlot(unsigned slot)
{
    const int n = g_count[slot];
    g_count[slot] = 0;
    if (n < 2 || !g_readback || g_frequency == 0)
        return;
    const D3D12_RANGE range { (SIZE_T) slot * kStamps * 8, (SIZE_T) (slot * kStamps + n) * 8 };
    void* data = nullptr;
    if (FAILED(g_readback->Map(0, &range, &data)) || data == nullptr)
        return;
    const auto* ticks = reinterpret_cast<const uint64_t*>(data) + (size_t) slot * kStamps;
    float now[kFinishedStepCount] = {};
    bool seen[kFinishedStepCount] = {};
    bool sane = true;
    for (int i = 1; i < n; ++i)
    {
        if (ticks[i] < ticks[i - 1] || ticks[i] - ticks[i - 1] > g_frequency) // backwards, or over a second: not real
        {
            sane = false;
            break;
        }
        const int step = g_stepOf[slot][i];
        now[step] += (float) ((double) (ticks[i] - ticks[i - 1]) * 1000.0 / (double) g_frequency);
        seen[step] = true;
    }
    const D3D12_RANGE none { 0, 0 };
    g_readback->Unmap(0, &none);
    if (!sane)
        return;
    std::lock_guard lock(g_mutex);
    for (int s = 0; s < kFinishedStepCount; ++s)
    {
        if (!seen[s])
        {
            g_ms[s] *= 0.9f; // a step that stopped running fades out
            if (g_ms[s] < 0.005f)
                g_seen[s] = false;
            continue;
        }
        g_ms[s] = g_seen[s] ? g_ms[s] * 0.9f + now[s] * 0.1f : now[s];
        g_seen[s] = true;
    }
    ++g_framesSeen;
}

// At the start of the frame's work, before NR's own dispatch
static void Begin(ID3D12GraphicsCommandList* cmd, ID3D12CommandQueue* queue)
{
    g_active = false;
    if (!(Config::Instance()->DlssNrShowCosts.value_or_default() ||
          Config::Instance()->DlssNrCostsInFpsOverlay.value_or_default()) ||
        g_failed || cmd == nullptr || queue == nullptr ||
        cmd->GetType() == D3D12_COMMAND_LIST_TYPE_COPY)
        return;
    if (!g_heap)
    {
        D3D12_QUERY_HEAP_DESC hd {};
        hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        hd.Count = kStamps * kRing;
        const auto rb = CD3DX12_RESOURCE_DESC::Buffer((UINT64) kStamps * kRing * 8);
        const CD3DX12_HEAP_PROPERTIES props(D3D12_HEAP_TYPE_READBACK);
        if (FAILED(Late::device->CreateQueryHeap(&hd, IID_PPV_ARGS(g_heap.ReleaseAndGetAddressOf()))) ||
            FAILED(Late::device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rb,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(g_readback.ReleaseAndGetAddressOf()))))
        {
            g_heap.Reset();
            g_readback.Reset();
            g_failed = true;
            LOG_INFO("Costs after NR: timestamps are not available here");
            return;
        }
    }
    UINT64 f = 0;
    if (FAILED(queue->GetTimestampFrequency(&f)) || f == 0)
        return;
    g_frequency = f;
    g_slot = (g_slot + 1) % kRing;
    ReadSlot(g_slot); // written kRing frames ago
    g_active = true;
    g_count[g_slot] = 1;
    cmd->EndQuery(g_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, g_slot * kStamps);
}

// The time since the last stamp belongs to Step
static void Mark(ID3D12GraphicsCommandList* cmd, FinishedStep step)
{
    if (!g_active || g_count[g_slot] >= kStamps)
        return;
    const int i = g_count[g_slot]++;
    g_stepOf[g_slot][i] = (uint8_t) step;
    cmd->EndQuery(g_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, g_slot * kStamps + i);
}

static void End(ID3D12GraphicsCommandList* cmd)
{
    if (!g_active)
        return;
    g_active = false;
    cmd->ResolveQueryData(g_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, g_slot * kStamps, g_count[g_slot], g_readback.Get(),
                          (UINT64) g_slot * kStamps * 8);
}
} // namespace FxTiming

// Whether a picture of this format can be read from unordered access in a shader (steps that work in place need it)
static bool TypedLoadOk(DXGI_FORMAT format)
{
    static DXGI_FORMAT known = DXGI_FORMAT_UNKNOWN;
    static bool ok = false;
    if (format == known)
        return ok;
    known = format;
    ok = false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs { format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE };
    if (Late::device && SUCCEEDED(Late::device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))))
        ok = (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
    LOG_INFO("Steps after NR in place: {} for format {}", ok ? "possible" : "not possible", (int) format);
    return ok;
}

// Occlusion and god rays at half resolution ([DlssNr] LightHalfRes): (W+1)/2 x (H+1)/2, UNORDERED_ACCESS between frames
static Late::ComPtr<ID3D12Resource> g_lightHalf;
// Calmer detail ([DlssNr] Shimmer): its last result (NON_PIXEL_SHADER_RESOURCE between frames), valid while it ran
static Late::ComPtr<ID3D12Resource> g_stableHistory;
static bool g_stableValid = false;
// Auto-look ([DlssNr] AutoLook): the master switch of every automatic effect, and its level (0 subtle, 1 normal,
// 2 strong) as a factor on their strengths
static bool AutoOn() { return Config::Instance()->DlssNrAutoLook.value_or_default(); }
static float AutoMul()
{
    const uint32_t level = Config::Instance()->DlssNrAutoLookLevel.value_or_default();
    return level == 0 ? 0.6f : level >= 2 ? 1.4f : 1.0f;
}
static float AutoScaled(float v) { return std::clamp(v * AutoMul(), 0.0f, 1.0f); }

// The look key ([DlssNr] LookToggleKey): every step after NR left out while set
static std::atomic<bool> g_lookBypass { false };
void ToggleLookBypass() { g_lookBypass = !g_lookBypass; }
bool LookBypassed() { return g_lookBypass; }
// The scene measure (eye, tones, colour, sky / indoors): 4x1, UNORDERED_ACCESS between frames; valid while it ran
static Late::ComPtr<ID3D12Resource> g_eyeAdapt;
static bool g_eyeValid = false;

// The scene and fight automatics ([DlssNr] AutoScenes, AutoCombat): the measure's first row comes back to the CPU through
// a small ring of readbacks (a few frames late, which is plenty for changes that fade over seconds)
static constexpr unsigned kAutoTexels = 8;
static constexpr unsigned kAutoRing = 3;
static Late::ComPtr<ID3D12Resource> g_autoReadback[kAutoRing];
static unsigned g_autoFrame = 0;
static float g_autoRaw[kAutoTexels][4] {};
static bool g_autoRawValid = false;
// Eased weights 0..1, as the effects use them
static AutoReading g_auto {};
static std::chrono::steady_clock::time_point g_autoLast {};
static std::chrono::steady_clock::time_point g_fightSeen {};

static bool AutoScenesOn() { return Config::Instance()->DlssNrAutoScenes.value_or_default(); }
static bool AutoCombatOn() { return Config::Instance()->DlssNrAutoCombat.value_or_default(); }
static bool AutoCutsceneOn() { return Config::Instance()->DlssNrAutoCutscene.value_or_default(); }
static bool AutoRideOn() { return Config::Instance()->DlssNrAutoRide.value_or_default(); }
// Anything that needs the scene measure read back (the status line shows it too)
static bool AnyAutoOn()
{
    const auto* c = Config::Instance();
    return AutoScenesOn() || AutoCombatOn() || AutoCutsceneOn() || AutoRideOn() || c->DlssNrStatusLine.value_or_default();
}
static bool g_cutsceneWas = false;

AutoReading AutoSceneReading() { return g_auto; }

bool AutoCutsceneEnded()
{
    const bool ended = g_auto.cutsceneEnded;
    g_auto.cutsceneEnded = false; // reported once
    return ended;
}

// After the measure ran (UNORDERED_ACCESS before and after): copy its first row out, and read the one from a few frames ago
static void AutoCopyMeasure(ID3D12GraphicsCommandList* cmd)
{
    if (!g_eyeAdapt || !Late::device)
        return;
    const unsigned slot = g_autoFrame % kAutoRing;
    for (auto& rb : g_autoReadback)
    {
        if (rb)
            continue;
        D3D12_HEAP_PROPERTIES heap {};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer {};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.Format = DXGI_FORMAT_UNKNOWN;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(Late::device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))))
            return;
    }

    // The slot about to be written was written kAutoRing frames ago: read it first
    if (g_autoFrame >= kAutoRing)
    {
        void* data = nullptr;
        const D3D12_RANGE range { 0, sizeof(g_autoRaw) };
        if (SUCCEEDED(g_autoReadback[slot]->Map(0, &range, &data)) && data != nullptr)
        {
            std::memcpy(g_autoRaw, data, sizeof(g_autoRaw));
            const D3D12_RANGE none { 0, 0 };
            g_autoReadback[slot]->Unmap(0, &none);
            g_autoRawValid = true;
            for (const auto& t : g_autoRaw)
                for (float v : t)
                    g_autoRawValid = g_autoRawValid && std::isfinite(v);
        }
    }

    Barrier(cmd, g_eyeAdapt.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = g_autoReadback[slot].Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    dst.PlacedFootprint.Footprint.Width = kAutoTexels;
    dst.PlacedFootprint.Footprint.Height = 1;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = g_eyeAdapt.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    const D3D12_BOX box { 0, 0, 0, kAutoTexels, 1, 1 };
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    Barrier(cmd, g_eyeAdapt.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ++g_autoFrame;
}

// Once per frame: the eased scene weights and the fight, from the last reading
static void AutoTick()
{
    const auto now = std::chrono::steady_clock::now();
    float dt = g_autoLast.time_since_epoch().count() == 0
                   ? 0.0f
                   : std::chrono::duration<float>(now - g_autoLast).count();
    g_autoLast = now;
    dt = std::clamp(dt, 0.0f, 0.5f);
    const auto* cfg = Config::Instance();
    const bool on = AnyAutoOn() && AutoOn() && g_eyeValid && g_autoRawValid;
    g_auto.valid = on;

    auto ease = [&](float& v, float target, float seconds) {
        const float k = seconds > 0.01f ? 1.0f - std::exp(-dt / seconds) : 1.0f;
        v += (std::clamp(target, 0.0f, 1.0f) - v) * k;
    };
    auto smooth = [](float e0, float e1, float x) {
        const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };

    const float fade = std::clamp(cfg->DlssNrAutoSceneFade.value_or_default(), 0.2f, 20.0f);
    const bool scenes = on && AutoScenesOn();
    const float adapted = g_autoRaw[0][0];
    const float indoor = g_autoRaw[3][3] > 0.5f ? g_autoRaw[3][2] : 0.0f;
    const float night = (1.0f - smooth(-4.5f, -3.0f, adapted)) * (1.0f - indoor);
    ease(g_auto.indoor, scenes ? indoor : 0.0f, fade);
    ease(g_auto.forest, scenes ? g_autoRaw[4][0] * (1.0f - indoor) : 0.0f, fade);
    ease(g_auto.desert, scenes ? g_autoRaw[4][1] : 0.0f, fade);
    ease(g_auto.rain, scenes && g_autoRaw[5][3] > 0.5f ? g_autoRaw[5][0] : 0.0f, fade);
    ease(g_auto.night, scenes ? night : 0.0f, fade);

    // A cutscene: letterbox bars; when they go, the camera view may be set back (CameraViewTick reads it once)
    const bool bars = on && g_autoRaw[7][3] > 0.5f && g_autoRaw[7][0] > 0.6f;
    ease(g_auto.cutscene, AutoCutsceneOn() && bars ? 1.0f : 0.0f, 0.5f);
    if (g_cutsceneWas && !bars)
        g_auto.cutsceneEnded = true;
    g_cutsceneWas = bars;

    // Riding: steady, fast change across the picture without hit flashes, for a while
    {
        const float sens = std::clamp(cfg->DlssNrAutoRideSensitivity.value_or_default(), 0.0f, 1.0f);
        const float lo = 0.03f - 0.02f * sens;
        const float moving = smooth(lo, lo * 2.0f, g_autoRaw[6][1]) * (1.0f - smooth(0.0f, 0.01f, g_autoRaw[6][2]));
        const bool riding = on && AutoRideOn() && !bars && g_autoRaw[6][3] > 0.5f;
        ease(g_auto.ride, riding ? moving : 0.0f, riding && moving > g_auto.ride ? 2.0f : 3.0f);
    }

    // A fight: on at once, held for a while after the action stops, then faded out (not while riding without flashes)
    const bool rideNoFlash = g_auto.ride > 0.5f && g_autoRaw[6][2] < 0.01f;
    const bool combat = on && AutoCombatOn() && g_autoRaw[6][3] > 0.5f && !bars && !rideNoFlash;
    g_auto.fightRaw = combat ? g_autoRaw[6][0] : 0.0f;
    g_auto.change = g_autoRaw[6][1];
    g_auto.flashes = g_autoRaw[6][2];
    if (combat && g_auto.fightRaw > 0.5f)
        g_fightSeen = now;
    const float hold = std::clamp(cfg->DlssNrAutoCombatHold.value_or_default(), 0.0f, 30.0f);
    const bool fighting = combat && g_fightSeen.time_since_epoch().count() != 0 &&
                          std::chrono::duration<float>(now - g_fightSeen).count() < hold;
    ease(g_auto.fight, fighting ? 1.0f : 0.0f, fighting ? 0.4f : 1.5f);
}

// What one kind of scene does to an effect: 1 = nothing, the target at full weight and a scene slider of 1
static float SceneMul(float weight, float slider, float target)
{
    const float k = std::clamp(weight * std::clamp(slider, 0.0f, 2.0f), 0.0f, 2.0f);
    return std::max(0.0f, 1.0f + (target - 1.0f) * k);
}
// The product over the kinds of scene for one effect (targets in the order indoor, forest, desert, rain, night)
static float SceneFactor(float indoorT, float forestT, float desertT, float rainT, float nightT)
{
    if (!AutoScenesOn() || !g_auto.valid)
        return 1.0f;
    const auto* c = Config::Instance();
    return SceneMul(g_auto.indoor, c->DlssNrAutoSceneIndoor.value_or_default(), indoorT) *
           SceneMul(g_auto.forest, c->DlssNrAutoSceneForest.value_or_default(), forestT) *
           SceneMul(g_auto.desert, c->DlssNrAutoSceneDesert.value_or_default(), desertT) *
           SceneMul(g_auto.rain, c->DlssNrAutoSceneRain.value_or_default(), rainT) *
           SceneMul(g_auto.night, c->DlssNrAutoSceneNight.value_or_default(), nightT);
}
static float Fight() { return AutoCombatOn() && g_auto.valid ? g_auto.fight : 0.0f; }
static float Cutscene()
{
    return AutoCutsceneOn() && g_auto.valid
               ? g_auto.cutscene * std::clamp(Config::Instance()->DlssNrAutoCutsceneStrength.value_or_default(), 0.0f, 2.0f)
               : 0.0f;
}
static float Ride() { return AutoRideOn() && g_auto.valid ? g_auto.ride : 0.0f; }

// Sharpening, Fake HDR and film grain on NR's finished picture, in that order, each one that is wanted. The picture
// is read through a copy (the RCAS buffer) and the steps go back and forth between that buffer and a scratch; the
// last result is copied back into the picture. Both stay in UNORDERED_ACCESS / NON_PIXEL_SHADER_RESOURCE (buffer)
// between frames. A step that cannot run is left out; with none run the picture stays as NR made it.
// The model's skin mask (DLSS 5) for our sharpening by skin: only when the model's mask is the one in use and fresh,
// else nullptr and the colour test runs as before
static ID3D12Resource* FinishedSkinMaskAny();
static ID3D12Resource* FinishedSkinMask()
{
    return FinishedSkinMaskAny();
}
static ID3D12Resource* FinishedSkinMaskAny()
{
    const Config* c = Config::Instance();
    if (!ModelTap::Enabled() ||
        DlssNrSkinMask::ClampSource(c->DlssNrSkinMaskSource.value_or_default()) == DlssNrSkinMask::kColour)
        return nullptr;
    if (!DlssNrSkinMask::gStatusSeen.load() || (DlssNrSkinMask::Why) DlssNrSkinMask::gStatusWhy.load() != DlssNrSkinMask::Why::None)
        return nullptr;
    const int current = g_nr.skinMaskCurrent;
    if (current < 0 || current > 1 || g_nr.skinMask[current] == nullptr || g_nr.skinMaskState[current] != kSkinRest ||
        g_nr.skinMaskAge == 0 || g_nr.skinMaskAge > DlssNrSkinMask::kMaxHeldEvaluations)
        return nullptr;
    return g_nr.skinMask[current];
}
bool FinishedSkinMaskInUse() { return FinishedSkinMask() != nullptr; }

static void SharpenFinishedPicture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* picture, ID3D12Resource* motion,
                                   ID3D12Resource* depth, const DlssNrFrameInfo& frame, const D3D12_RESOURCE_DESC& desc,
                                   bool hdr, bool sharpen, bool fakeHdr, bool cloud, float grain, bool dof,
                                   bool colour, bool realism, bool light, bool deband, bool stable, bool finishFx,
                                   bool sharpAdapt)
{
    sharpen = sharpen && motion != nullptr;
    dof = dof && depth != nullptr;
    if (!cloud)
        g_cloudHistoryValid = false;
    if (!dof)
        g_dofValid = false;
    if (!stable)
        g_stableValid = false;
    const bool sceneMeasure = AutoOn() && (Config::Instance()->DlssNrEyeAdapt.value_or_default() ||
                                           Config::Instance()->DlssNrDayLight.value_or_default() ||
                                           (Config::Instance()->DlssNrWetness.value_or_default() &&
                                            !Config::Instance()->DlssNrWetnessAlways.value_or_default()) ||
                                           Config::Instance()->DlssNrAutoContrast.value_or_default() ||
                                           Config::Instance()->DlssNrPerception.value_or_default() ||
                                           Config::Instance()->DlssNrColourAdapt.value_or_default() ||
                                           Config::Instance()->DlssNrSkyGlare.value_or_default() ||
                                           Config::Instance()->DlssNrIndoorMode.value_or_default() ||
                                           Config::Instance()->DlssNrSceneAuto.value_or_default() ||
                                           AnyAutoOn());
    if (!finishFx || !sceneMeasure)
        g_eyeValid = false;
    if (cmd == nullptr || picture == nullptr ||
        (!sharpen && !fakeHdr && !cloud && !dof && !colour && !realism && !light && !deband && !(grain > 0.0f) &&
         !stable && !finishFx && !sharpAdapt))
        return;

    // The scene and fight automatics: their eased weights for this frame's effects
    AutoTick();

    if (!g_finishedRcas)
        g_finishedRcas = std::make_unique<RCAS_Dx12>("RCAS finished picture", Late::device.Get());
    if (!g_finishedRcas || !g_finishedRcas->IsInit())
        return;
    if (fakeHdr && !g_finishedFakeHdr)
        g_finishedFakeHdr = std::make_unique<FakeHdr_Dx12>("FakeHDR finished picture", Late::device.Get());
    if (fakeHdr && (!g_finishedFakeHdr || !g_finishedFakeHdr->IsInit()))
        fakeHdr = false;

    if (g_finishedSharpOut && (g_finishedSharpOut->GetDesc().Width != desc.Width ||
                               g_finishedSharpOut->GetDesc().Height != desc.Height ||
                               g_finishedSharpOut->GetDesc().Format != desc.Format))
        g_finishedSharpOut.Reset();
    if (!g_finishedSharpOut)
        g_finishedSharpOut.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
    if (!g_finishedSharpOut ||
        !g_finishedRcas->CreateBufferResource(Late::device.Get(), picture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
    {
        static bool said = false;
        if (!std::exchange(said, true))
            LOG_INFO("Sharpening/Fake HDR/film grain after NR on the finished picture: their buffers could not be made, "
                     "the picture is left as NR made it");
        return;
    }

    ID3D12Resource* const buffer = g_finishedRcas->Buffer();
    ID3D12Resource* const scratch = g_finishedSharpOut.Get();

    // NR's result into the buffer (the first step's input)
    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(cmd, picture, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd->CopyResource(buffer, picture);
    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    FxTiming::Mark(cmd, FinishedStep::Copies);
    const bool inPlace = Config::Instance()->DlssNrMergePasses.value_or_default() && TypedLoadOk(desc.Format);

    // Where the picture is now: the buffer (readable) or the scratch (just written, UNORDERED_ACCESS)
    bool inScratch = false;
    bool ranAny = false;

    // Before a step: the current picture readable, the other one writable. Returns {input, output}.
    auto prepare = [&]() -> std::pair<ID3D12Resource*, ID3D12Resource*>
    {
        if (inScratch)
        {
            Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            return { scratch, buffer };
        }
        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        return { buffer, scratch };
    };
    // After a step: `ran` moves the picture to the output; either way the scratch is back in UNORDERED_ACCESS
    auto finish = [&](bool ran)
    {
        if (inScratch)
            Barrier(cmd, scratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (ran)
        {
            if (inScratch)
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            inScratch = !inScratch;
            ranAny = true;
        }
        else if (inScratch)
        {
            g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    };

    if (colour)
    {
        const auto* cfg = Config::Instance();
        RCAS_Dx12::ColourSettings cs;
        cs.greenSat = cfg->DlssNrColourGreenSat.value_or_default();
        cs.greenBright = cfg->DlssNrColourGreenBright.value_or_default();
        cs.sandSat = cfg->DlssNrColourSandSat.value_or_default();
        cs.sandBright = cfg->DlssNrColourSandBright.value_or_default();
        cs.skySat = cfg->DlssNrColourSkySat.value_or_default();
        cs.skyBright = cfg->DlssNrColourSkyBright.value_or_default();
        cs.skinSat = cfg->DlssNrColourSkinSat.value_or_default();
        cs.skinBright = cfg->DlssNrColourSkinBright.value_or_default();
        cs.isHdr = hdr;
        cs.perceptual = cfg->DlssNrColourPerceptual.value_or_default();
        const auto [in, out] = prepare();
        const bool ran = g_finishedRcas->DispatchColour(cmd, in, out, cs);
        finish(ran);
        FxTiming::Mark(cmd, FinishedStep::Colour);
        static bool said = false;
        if (ran && !std::exchange(said, true))
            LOG_INFO("Colour ranges on the finished picture: running");
    }

    if (sharpen)
    {
        RcasConstants constants {};
        constants.Sharpness = Config::Instance()->Sharpness.value_or_default();
        constants.MvScaleX = frame.MvScaleX;
        constants.MvScaleY = frame.MvScaleY;
        constants.DepthIsLinear = false;
        constants.DepthIsReversed = frame.DepthInverted;
        constants.CameraNear = Config::Instance()->FsrCameraNear.value_or_default();
        constants.CameraFar = Config::Instance()->FsrCameraFar.value_or_default();
        constants.IsHdr = hdr;

        const auto [in, out] = prepare();
        const bool ran = g_finishedRcas->Dispatch(cmd, in, motion, constants, out, depth);
        finish(ran);
        // By skin: the sharpened picture (now current) and the one before it (the other target, untouched) are mixed
        // into g_skinMixOut, which then takes the place of the one before it
        if (ran && Config::Instance()->DlssNrSharpenSkinOnly.value_or_default() && inPlace)
        {
            // In place: the sharpened picture (current) becomes the mix, the one before it is only read
            ID3D12Resource* const sharpened = inScratch ? scratch : buffer;
            ID3D12Resource* const before = inScratch ? buffer : scratch;
            if (inScratch)
            {
                const auto uav = CD3DX12_RESOURCE_BARRIER::UAV(scratch);
                cmd->ResourceBarrier(1, &uav);
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            else
            {
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            const bool mixed = g_finishedRcas->DispatchSkinMixInPlace(
                cmd, sharpened, before, Config::Instance()->DlssNrSharpenSkinAmount.value_or_default(),
                Config::Instance()->DlssNrSharpenOtherAmount.value_or_default(), hdr, FinishedSkinMask());
            if (inScratch)
            {
                const auto uav = CD3DX12_RESOURCE_BARRIER::UAV(scratch);
                cmd->ResourceBarrier(1, &uav);
            }
            else
            {
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            static bool saidMix = false;
            if (mixed && !std::exchange(saidMix, true))
                LOG_INFO("Sharpening after NR by skin: running (in place)");
        }
        else if (ran && Config::Instance()->DlssNrSharpenSkinOnly.value_or_default())
        {
            if (g_skinMixOut && (g_skinMixOut->GetDesc().Width != desc.Width ||
                                 g_skinMixOut->GetDesc().Height != desc.Height ||
                                 g_skinMixOut->GetDesc().Format != desc.Format))
                g_skinMixOut.Reset();
            if (!g_skinMixOut)
                g_skinMixOut.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
            if (g_skinMixOut)
            {
                ID3D12Resource* const sharpened = inScratch ? scratch : buffer;
                ID3D12Resource* const before = inScratch ? buffer : scratch;
                // Both readable: the scratch leaves UNORDERED_ACCESS, the buffer is a shader input already
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                const bool mixed = g_finishedRcas->DispatchSkinMix(
                    cmd, sharpened, before, g_skinMixOut.Get(), Config::Instance()->DlssNrSharpenSkinAmount.value_or_default(),
                    Config::Instance()->DlssNrSharpenOtherAmount.value_or_default(), hdr, FinishedSkinMask());
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (mixed)
                {
                    Barrier(cmd, g_skinMixOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    if (before == scratch)
                        Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                    else
                        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_DEST);
                    cmd->CopyResource(before, g_skinMixOut.Get());
                    if (before == scratch)
                        Barrier(cmd, scratch, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    else
                        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Barrier(cmd, g_skinMixOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    inScratch = before == scratch;
                    static bool saidMix = false;
                    if (!std::exchange(saidMix, true))
                        LOG_INFO("Sharpening after NR by skin: running");
                }
            }
        }
        FxTiming::Mark(cmd, FinishedStep::Sharpen);
        static bool said = false;
        if (ran && !std::exchange(said, true))
            LOG_INFO("Sharpening after NR on the finished picture: running ({}x{})", desc.Width, desc.Height);
    }

    if (fakeHdr)
    {
        auto settings = ClampFakeHdrSettings(Config::Instance()->FakeHdrPower.value_or_default(),
                                             Config::Instance()->FakeHdrRadius1.value_or_default(),
                                             Config::Instance()->FakeHdrRadius2.value_or_default());
        settings.LinearInput = hdr;

        const auto [in, out] = prepare();
        const bool ran = g_finishedFakeHdr->Dispatch(cmd, in, out, settings);
        finish(ran);
        FxTiming::Mark(cmd, FinishedStep::FakeHdr);
        static bool said = false;
        if (ran && !std::exchange(said, true))
            LOG_INFO("Fake HDR after NR on the finished picture: running ({}x{})", desc.Width, desc.Height);
    }

    // The HUD mask: learned from this frame and the last one where the world moves (game motion vectors)
    bool hudMaskReadable = false;
    const bool hudWanted = Config::Instance()->DlssNrHudProtect.value_or_default() &&
                           (dof || realism || light || stable || finishFx || sharpAdapt) && motion != nullptr;
    if (!hudWanted)
        g_hudPrevValid = false;
    if (hudWanted)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        const auto sizeChanged = [&](ID3D12Resource* r, DXGI_FORMAT f)
        {
            return r && (r->GetDesc().Width != desc.Width || r->GetDesc().Height != desc.Height || r->GetDesc().Format != f);
        };
        if (sizeChanged(g_hudMask.Get(), DXGI_FORMAT_R32_FLOAT))
            g_hudMask.Reset();
        if (sizeChanged(g_hudPrev.Get(), desc.Format))
        {
            g_hudPrev.Reset();
            g_hudPrevValid = false;
        }
        bool reset = false;
        if (!g_hudMask)
        {
            g_hudMask.Attach(CreateScratch(Late::device.Get(), DXGI_FORMAT_R32_FLOAT, (unsigned) desc.Width, desc.Height));
            reset = true;
        }
        if (!g_hudPrev)
        {
            g_hudPrev.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
            if (g_hudPrev)
                Barrier(cmd, g_hudPrev.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g_hudPrevValid = false;
        }
        if (g_finishedFx && g_finishedFx->IsInit() && g_hudMask && g_hudPrev)
        {
            ID3D12Resource* const current = inScratch ? scratch : buffer;
            if (inScratch)
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            else
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            FinishedFx_Dx12::HudSettings hs;
            hs.mvScaleX = frame.MvScaleX;
            hs.mvScaleY = frame.MvScaleY;
            hs.motionX = frame.MotionSubrectBaseX;
            hs.motionY = frame.MotionSubrectBaseY;
            hs.motionW = frame.MotionVectorsLowResolution ? frame.RenderSubrectWidth : 0u;
            hs.motionH = frame.MotionVectorsLowResolution ? frame.RenderSubrectHeight : 0u;
            hs.isHdr = hdr;
            hs.reset = reset;
            const bool learned = g_hudPrevValid &&
                                 g_finishedFx->LearnHud(cmd, current, g_hudPrev.Get(), motion, g_hudMask.Get(), hs);
            if (reset && !learned)
                g_finishedFx->LearnHud(cmd, current, current, motion, g_hudMask.Get(), hs); // clears it
            // This frame becomes the last one
            if (inScratch)
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
            else
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(cmd, g_hudPrev.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            cmd->CopyResource(g_hudPrev.Get(), current);
            Barrier(cmd, g_hudPrev.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (inScratch)
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            else
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g_hudPrevValid = true;
            // The mask is read from here on
            Barrier(cmd, g_hudMask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            hudMaskReadable = true;
            FxTiming::Mark(cmd, FinishedStep::Hud);
            static bool said = false;
            if (!std::exchange(said, true))
                LOG_INFO("HUD protection on the finished picture: learning");
        }
    }

    if (light)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        if (!g_sunSpot)
            g_sunSpot.Attach(CreateScratch(Late::device.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1));
        if (g_finishedFx && g_finishedFx->IsInit())
        {
            const auto* cfg = Config::Instance();
            FinishedFx_Dx12::LightSettings ls;
            ls.ao = cfg->DlssNrAmbientOcclusion.value_or_default();
            ls.aoStrength = std::clamp(cfg->DlssNrAoStrength.value_or_default() * SceneFactor(1.2f, 1.15f, 1.0f, 1.0f, 1.0f), 0.0f, 1.0f);
            ls.aoRadius = cfg->DlssNrAoRadius.value_or_default();
            ls.aoFadeDistance = cfg->DlssNrAoFadeDistance.value_or_default();
            ls.aoDarkFade = cfg->DlssNrAoDarkFade.value_or_default();
            ls.clarity = cfg->DlssNrClarity.value_or_default();
            ls.clarityStrength = std::clamp(cfg->DlssNrClarityStrength.value_or_default() + std::clamp(cfg->DlssNrAutoCombatClarity.value_or_default(), 0.0f, 0.5f) * Fight(), 0.0f, 1.0f);
            ls.clarityFiguresOnly = cfg->DlssNrClarityFiguresOnly.value_or_default();
            ls.godRays = cfg->DlssNrGodRays.value_or_default() && g_sunSpot;
            ls.godRaysStrength = std::clamp(cfg->DlssNrGodRaysStrength.value_or_default() * SceneFactor(1.3f, 1.4f, 1.0f, 0.5f, 0.5f), 0.0f, 1.0f);
            ls.godRaysLength = cfg->DlssNrGodRaysLength.value_or_default();
            ls.indirect = cfg->DlssNrIndirectLight.value_or_default();
            ls.indirectStrength = std::clamp(cfg->DlssNrIndirectStrength.value_or_default() * SceneFactor(1.4f, 1.1f, 1.0f, 1.0f, 1.0f), 0.0f, 1.0f);
            ls.contact = cfg->DlssNrContactShadows.value_or_default();
            ls.contactStrength = cfg->DlssNrContactShadowsStrength.value_or_default();
            ls.contactLength = cfg->DlssNrContactShadowsLength.value_or_default();
            ls.contactFadeDistance = cfg->DlssNrContactFadeDistance.value_or_default();
            ls.contactDarkFade = cfg->DlssNrContactDarkFade.value_or_default();
            ls.depthInverted = frame.DepthInverted;
            ls.isHdr = hdr;
            ls.haveMask = hudMaskReadable;
            ls.depthX = frame.DepthSubrectBaseX;
            ls.depthY = frame.DepthSubrectBaseY;
            ls.depthW = frame.RenderSubrectWidth;
            ls.depthH = frame.RenderSubrectHeight;
            // Occlusion and god rays at half resolution, brought back up by depth
            ID3D12Resource* half = nullptr;
            if (cfg->DlssNrLightHalfRes.value_or_default() && (ls.ao || ls.godRays) && depth != nullptr)
            {
                const UINT64 hw = (desc.Width + 1) / 2;
                const UINT hh = (desc.Height + 1) / 2;
                if (g_lightHalf && (g_lightHalf->GetDesc().Width != hw || g_lightHalf->GetDesc().Height != hh))
                    g_lightHalf.Reset();
                if (!g_lightHalf)
                    g_lightHalf.Attach(CreateScratch(Late::device.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, (unsigned) hw, hh));
                half = g_lightHalf.Get();
            }
            const auto [in, out] = prepare();
            const bool ran = g_finishedFx->Light(cmd, in, depth, hudMaskReadable ? g_hudMask.Get() : nullptr,
                                                 g_sunSpot.Get(), out, ls, half,
                                                 [&]() { FxTiming::Mark(cmd, FinishedStep::LightHalf); });
            finish(ran);
            FxTiming::Mark(cmd, FinishedStep::Light);
            static bool said = false;
            if (ran && !std::exchange(said, true))
                LOG_INFO("Ambient occlusion / clarity / god rays on the finished picture: running");
        }
    }

    // Calmer fine detail and highlights, before the blur of the depth of field
    if (stable)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        const auto* cfg = Config::Instance();
        const bool shimmer = cfg->DlssNrShimmer.value_or_default() && motion != nullptr;
        if (shimmer)
        {
            if (g_stableHistory && (g_stableHistory->GetDesc().Width != desc.Width ||
                                    g_stableHistory->GetDesc().Height != desc.Height ||
                                    g_stableHistory->GetDesc().Format != desc.Format))
            {
                g_stableHistory.Reset();
                g_stableValid = false;
            }
            if (!g_stableHistory)
            {
                g_stableHistory.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
                if (g_stableHistory)
                    Barrier(cmd, g_stableHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                g_stableValid = false;
            }
        }
        if (g_finishedFx && g_finishedFx->IsInit())
        {
            FinishedFx_Dx12::StableSettings ss;
            ss.shimmer = shimmer;
            ss.shimmerStrength = cfg->DlssNrShimmerStrength.value_or_default();
            ss.specular = cfg->DlssNrSpecularCalm.value_or_default();
            ss.specularStrength = cfg->DlssNrSpecularStrength.value_or_default();
            ss.mvScaleX = frame.MvScaleX;
            ss.mvScaleY = frame.MvScaleY;
            ss.motionX = frame.MotionSubrectBaseX;
            ss.motionY = frame.MotionSubrectBaseY;
            ss.motionW = frame.MotionVectorsLowResolution ? frame.RenderSubrectWidth : 0u;
            ss.motionH = frame.MotionVectorsLowResolution ? frame.RenderSubrectHeight : 0u;
            ss.isHdr = hdr;
            ss.haveMask = hudMaskReadable;
            const auto [in, out] = prepare();
            const bool ran = g_finishedFx->Stabilize(cmd, in, (shimmer && g_stableValid) ? g_stableHistory.Get() : nullptr,
                                                     motion, hudMaskReadable ? g_hudMask.Get() : nullptr, out, ss);
            finish(ran);
            // This frame's result is the next one's history
            if (ran && shimmer && g_stableHistory)
            {
                ID3D12Resource* const current = inScratch ? scratch : buffer;
                if (inScratch)
                    Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                else
                    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cmd, g_stableHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COPY_DEST);
                cmd->CopyResource(g_stableHistory.Get(), current);
                Barrier(cmd, g_stableHistory.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (inScratch)
                    Barrier(cmd, scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                else
                    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                g_stableValid = true;
            }
            else
                g_stableValid = false;
            FxTiming::Mark(cmd, FinishedStep::Stable);
            static bool said = false;
            if (ran && !std::exchange(said, true))
                LOG_INFO("Shimmer / highlight calming on the finished picture: running");
        }
    }

    // Sharpening by distance and by motion
    if (sharpAdapt)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        if (g_finishedFx && g_finishedFx->IsInit())
        {
            const auto* cfg = Config::Instance();
            FinishedFx_Dx12::SharpSettings ss;
            ss.byDistance = cfg->DlssNrSharpByDistance.value_or_default();
            ss.byMotion = cfg->DlssNrSharpByMotion.value_or_default();
            ss.strength = cfg->DlssNrSharpAdaptStrength.value_or_default();
            // Fit to the picture: a big picture (a TV, scaled up) takes a little more sharpness, a small one less
            if (AutoOn() && cfg->DlssNrAutoDisplay.value_or_default())
                ss.strength *= 0.8f + 0.4f * std::clamp((float(desc.Height) - 900.0f) / 540.0f, 0.0f, 1.0f);
            ss.mvScaleX = frame.MvScaleX;
            ss.mvScaleY = frame.MvScaleY;
            ss.motionX = frame.MotionSubrectBaseX;
            ss.motionY = frame.MotionSubrectBaseY;
            ss.motionW = frame.MotionVectorsLowResolution ? frame.RenderSubrectWidth : 0u;
            ss.motionH = frame.MotionVectorsLowResolution ? frame.RenderSubrectHeight : 0u;
            ss.depthX = frame.DepthSubrectBaseX;
            ss.depthY = frame.DepthSubrectBaseY;
            ss.depthW = frame.RenderSubrectWidth;
            ss.depthH = frame.RenderSubrectHeight;
            ss.depthInverted = frame.DepthInverted;
            ss.isHdr = hdr;
            ss.haveMask = hudMaskReadable;
            if ((ss.byDistance && depth) || (ss.byMotion && motion))
            {
                const auto [in, out] = prepare();
                const bool ran = g_finishedFx->SharpAdapt(cmd, in, depth, motion,
                                                          hudMaskReadable ? g_hudMask.Get() : nullptr, out, ss);
                finish(ran);
                FxTiming::Mark(cmd, FinishedStep::SharpAdapt);
            }
        }
    }

    if (dof)
    {
        if (!g_dofFocus[0] || !g_dofFocus[1])
        {
            g_dofFocus[0].Attach(CreateScratch(Late::device.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1));
            g_dofFocus[1].Attach(CreateScratch(Late::device.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1));
            // Both start in UNORDERED_ACCESS: the one read first goes to NON_PIXEL_SHADER_RESOURCE
            if (g_dofFocus[0] && g_dofFocus[1])
                Barrier(cmd, g_dofFocus[0].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            else
                g_dofFocus[0].Reset(), g_dofFocus[1].Reset();
            g_dofFocusIndex = 0;
            g_dofValid = false;
            g_dofFresh = true;
        }
        if (g_dofFocus[0] && g_dofFocus[1])
        {
            const auto* cfg = Config::Instance();
            const unsigned prevIndex = g_dofFocusIndex, nextIndex = 1u - g_dofFocusIndex;
            // The one written last frame's partner was read then: back to writable (a fresh pair: already is)
            if (!g_dofFresh)
                Barrier(cmd, g_dofFocus[nextIndex].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            RCAS_Dx12::DofSettings s;
            s.cinemaStrength = cfg->DlssNrDofStrength.value_or_default();
            s.gameplayStrength = cfg->DlssNrDofMode.value_or_default() >= 2u ? cfg->DlssNrDofGameplayStrength.value_or_default() : 0.0f;
            // In a fight: no depth of field in play (cutscenes keep theirs)
            if (cfg->DlssNrAutoCombatNoDof.value_or_default())
                s.gameplayStrength *= 1.0f - Fight();
            if (cfg->DlssNrAutoRideNoDof.value_or_default())
                s.gameplayStrength *= 1.0f - Ride();
            s.start = cfg->DlssNrDofStart.value_or_default();
            s.range = cfg->DlssNrDofRange.value_or_default();
            s.edgeProtect = cfg->DlssNrDofEdgeProtect.value_or_default();
            s.focusSpeed = cfg->DlssNrDofFocusSpeed.value_or_default();
            s.nearBlur = cfg->DlssNrDofNear.value_or_default();
            s.depthInverted = frame.DepthInverted;
            s.isHdr = hdr;
            s.depthX = frame.DepthSubrectBaseX;
            s.depthY = frame.DepthSubrectBaseY;
            s.depthW = frame.RenderSubrectWidth;
            s.depthH = frame.RenderSubrectHeight;
            s.reset = !g_dofValid;
            const auto [in, out] = prepare();
            const bool ran = g_finishedRcas->DispatchDof(cmd, in, depth, g_dofFocus[prevIndex].Get(),
                                                         g_dofFocus[nextIndex].Get(), out, s);
            finish(ran);
            g_dofFresh = false;
            // The HUD back over the blur: (blurred, before it) -> a third texture -> into the place of "before"
            if (ran && hudMaskReadable && inPlace)
            {
                // In place: the blurred picture (current) gets the HUD back from the one before it
                ID3D12Resource* const blurred = inScratch ? scratch : buffer;
                ID3D12Resource* const before = inScratch ? buffer : scratch;
                if (inScratch)
                {
                    const auto uav = CD3DX12_RESOURCE_BARRIER::UAV(scratch);
                    cmd->ResourceBarrier(1, &uav);
                    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                else
                {
                    Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
                g_finishedFx->RestoreHudInPlace(cmd, blurred, before, g_hudMask.Get(), hdr);
                if (inScratch)
                {
                    const auto uav = CD3DX12_RESOURCE_BARRIER::UAV(scratch);
                    cmd->ResourceBarrier(1, &uav);
                }
                else
                {
                    g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Barrier(cmd, scratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            }
            if (ran && hudMaskReadable && !inPlace && g_skinMixOut == nullptr)
                g_skinMixOut.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
            if (ran && hudMaskReadable && !inPlace && g_skinMixOut &&
                (g_skinMixOut->GetDesc().Width != desc.Width || g_skinMixOut->GetDesc().Height != desc.Height ||
                 g_skinMixOut->GetDesc().Format != desc.Format))
            {
                g_skinMixOut.Reset();
                g_skinMixOut.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
            }
            if (ran && hudMaskReadable && !inPlace && g_skinMixOut)
            {
                ID3D12Resource* const blurred = inScratch ? scratch : buffer;
                ID3D12Resource* const before = inScratch ? buffer : scratch;
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                const bool restored = g_finishedFx->RestoreHud(cmd, blurred, before, g_hudMask.Get(), g_skinMixOut.Get(), hdr);
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (restored)
                {
                    Barrier(cmd, g_skinMixOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    if (before == scratch)
                        Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                    else
                        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_DEST);
                    cmd->CopyResource(before, g_skinMixOut.Get());
                    if (before == scratch)
                        Barrier(cmd, scratch, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    else
                        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Barrier(cmd, g_skinMixOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    inScratch = before == scratch;
                }
            }
            if (ran)
            {
                g_dofFocusIndex = nextIndex;
                g_dofValid = true;
            }
            else
            {
                // Not written: back to how it was read, so both stay NON_PIXEL_SHADER_RESOURCE between frames
                Barrier(cmd, g_dofFocus[nextIndex].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                g_dofValid = false;
            }
            FxTiming::Mark(cmd, FinishedStep::Dof);
            static bool said = false;
            if (ran && !std::exchange(said, true))
                LOG_INFO("Depth of field on the finished picture: running ({}x{})", desc.Width, desc.Height);
        }
    }

    if (realism)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        if (g_finishedFx && g_finishedFx->IsInit())
        {
            const auto* cfg = Config::Instance();
            FinishedFx_Dx12::RealismSettings rs;
            rs.haze = cfg->DlssNrHaze.value_or_default();
            rs.hazeStrength = std::clamp(cfg->DlssNrHazeStrength.value_or_default() * SceneFactor(0.3f, 0.85f, 0.6f, 1.4f, 1.0f), 0.0f, 1.0f);
            rs.hazeDistance = cfg->DlssNrHazeDistance.value_or_default();
            rs.night = cfg->DlssNrNightVision.value_or_default();
            rs.nightStrength = cfg->DlssNrNightStrength.value_or_default();
            rs.nightLevel = cfg->DlssNrNightLevel.value_or_default();
            rs.halation = cfg->DlssNrHalation.value_or_default();
            rs.halationStrength = std::clamp(cfg->DlssNrHalationStrength.value_or_default() * SceneFactor(1.0f, 1.0f, 1.2f, 1.2f, 1.4f) * (1.0f + 0.3f * Cutscene()), 0.0f, 1.0f);
            rs.halationThreshold = cfg->DlssNrHalationThreshold.value_or_default();
            rs.vignette = cfg->DlssNrVignette.value_or_default();
            rs.vignetteStrength = std::clamp(cfg->DlssNrVignetteStrength.value_or_default() * SceneFactor(1.0f, 1.0f, 1.0f, 1.0f, 1.3f) * (1.0f - Fight()) * (1.0f + 0.6f * Cutscene()), 0.0f, 1.0f);
            rs.wet = cfg->DlssNrWetness.value_or_default();
            rs.wetStrength = cfg->DlssNrWetnessStrength.value_or_default();
            rs.wetAlways = cfg->DlssNrWetnessAlways.value_or_default();
            rs.distanceColour = cfg->DlssNrDistanceColour.value_or_default();
            rs.distanceColourStrength = std::clamp(cfg->DlssNrDistanceColourStrength.value_or_default() * SceneFactor(0.5f, 1.0f, 1.3f, 1.2f, 1.0f), 0.0f, 1.0f);
            rs.depthInverted = frame.DepthInverted;
            rs.isHdr = hdr;
            rs.haveMask = hudMaskReadable;
            rs.depthX = frame.DepthSubrectBaseX;
            rs.depthY = frame.DepthSubrectBaseY;
            rs.depthW = frame.RenderSubrectWidth;
            rs.depthH = frame.RenderSubrectHeight;
            const bool measured = AutoOn() && g_eyeAdapt && g_eyeValid;
            const bool indoor = measured && cfg->DlssNrIndoorMode.value_or_default();
            const bool scene = measured && cfg->DlssNrSceneAuto.value_or_default();
            rs.indoorStrength = indoor ? AutoScaled(cfg->DlssNrIndoorStrength.value_or_default()) : 0.0f;
            rs.sceneStrength = scene ? AutoScaled(cfg->DlssNrSceneStrength.value_or_default()) : 0.0f;
            const auto [in, out] = prepare();
            const bool wetByWeather = measured && rs.wet && !rs.wetAlways;
            const bool ran = g_finishedFx->Realism(cmd, in, depth, hudMaskReadable ? g_hudMask.Get() : nullptr, out, rs,
                                                   (indoor || scene || wetByWeather) ? g_eyeAdapt.Get() : nullptr);
            finish(ran);
            FxTiming::Mark(cmd, FinishedStep::Realism);
            static bool said = false;
            if (ran && !std::exchange(said, true))
                LOG_INFO("Realism effects on the finished picture: running");
        }
    }
    // Motion blur and eye adaptation, last of the look
    if (finishFx)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        const auto* cfg = Config::Instance();
        const bool eye = cfg->DlssNrEyeAdapt.value_or_default() && AutoOn();
        // 32x19: the first row the measures, the rows below the brightness grid the fight automatic compares with
        if (g_eyeAdapt && (g_eyeAdapt->GetDesc().Width < 32 || g_eyeAdapt->GetDesc().Height < 19))
            g_eyeAdapt.Reset();
        if (sceneMeasure && !g_eyeAdapt)
        {
            g_eyeAdapt.Attach(CreateScratch(Late::device.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, 32, 19));
            g_eyeValid = false;
        }
        if (g_finishedFx && g_finishedFx->IsInit())
        {
            FinishedFx_Dx12::FinishSettings fs;
            fs.motionBlur = cfg->DlssNrMotionBlur.value_or_default() && motion != nullptr;
            // In a fight: only part of the motion blur stays
            fs.motionBlurStrength = cfg->DlssNrMotionBlurStrength.value_or_default() *
                                    (1.0f + (std::clamp(cfg->DlssNrAutoCombatBlur.value_or_default(), 0.0f, 1.0f) - 1.0f) * Fight());
            // Riding: motion blur scaled for the feel of speed
            fs.motionBlurStrength = std::clamp(
                fs.motionBlurStrength *
                    (1.0f + (std::clamp(cfg->DlssNrAutoRideBlur.value_or_default(), 0.0f, 2.0f) - 1.0f) * Ride()),
                0.0f, 1.0f);
            fs.eye = eye && g_eyeAdapt;
            const bool autoOn = AutoOn() && g_eyeAdapt;
            fs.autoContrast = cfg->DlssNrAutoContrast.value_or_default() && autoOn;
            fs.autoContrastStrength = AutoScaled(cfg->DlssNrAutoContrastStrength.value_or_default());
            fs.perception = cfg->DlssNrPerception.value_or_default() && autoOn;
            fs.perceptionStrength = AutoScaled(cfg->DlssNrPerceptionStrength.value_or_default());
            fs.colourAdapt = cfg->DlssNrColourAdapt.value_or_default() && autoOn;
            fs.colourAdaptStrength = AutoScaled(cfg->DlssNrColourAdaptStrength.value_or_default());
            fs.skyGlare = cfg->DlssNrSkyGlare.value_or_default() && autoOn;
            fs.skyGlareStrength = AutoScaled(cfg->DlssNrSkyGlareStrength.value_or_default());
            fs.scene = cfg->DlssNrSceneAuto.value_or_default() && autoOn;
            fs.sceneStrength = AutoScaled(cfg->DlssNrSceneStrength.value_or_default());
            // Fit to the picture: a small picture (a laptop) wants less edge softness, a big one (a TV) all of it
            const float fit = (AutoOn() && cfg->DlssNrAutoDisplay.value_or_default())
                                  ? std::clamp((float(desc.Height) - 900.0f) / 540.0f, 0.0f, 1.0f)
                                  : 1.0f;
            fs.softEdges = cfg->DlssNrSoftEdges.value_or_default();
            fs.softEdgesStrength = cfg->DlssNrSoftEdgesStrength.value_or_default() * (0.7f + 0.3f * fit);
            fs.skinLight = cfg->DlssNrSkinLight.value_or_default();
            fs.skinLightStrength = cfg->DlssNrSkinLightStrength.value_or_default();
            fs.indoor = cfg->DlssNrIndoorMode.value_or_default() && autoOn;
            fs.indoorStrength = AutoScaled(cfg->DlssNrIndoorStrength.value_or_default());
            fs.dayLight = cfg->DlssNrDayLight.value_or_default() && autoOn;
            fs.dayLightStrength = AutoScaled(cfg->DlssNrDayLightStrength.value_or_default());
            fs.eyeSparkle = cfg->DlssNrEyeSparkle.value_or_default();
            fs.eyeSparkleStrength = cfg->DlssNrEyeSparkleStrength.value_or_default();
            fs.leafLight = cfg->DlssNrLeafLight.value_or_default();
            fs.leafLightStrength = cfg->DlssNrLeafLightStrength.value_or_default();
            fs.localAdapt = cfg->DlssNrLocalAdapt.value_or_default();
            fs.localAdaptStrength = cfg->DlssNrLocalAdaptStrength.value_or_default();
            // The scene automatic on these strengths (indoor, forest, desert, rain, night)
            fs.skyGlareStrength = std::clamp(fs.skyGlareStrength * SceneFactor(1.0f, 1.0f, 1.3f, 0.6f, 1.0f), 0.0f, 1.0f);
            fs.autoContrastStrength = std::clamp(fs.autoContrastStrength * SceneFactor(1.0f, 1.0f, 1.0f, 0.8f, 1.0f), 0.0f, 1.0f);
            fs.leafLightStrength = std::clamp(fs.leafLightStrength * SceneFactor(1.0f, 1.5f, 0.5f, 0.8f, 0.6f), 0.0f, 1.0f);
            fs.localAdaptStrength = std::clamp(fs.localAdaptStrength * SceneFactor(1.5f, 1.1f, 1.0f, 1.0f, 1.2f), 0.0f, 1.0f);
            fs.autoMeasure = AnyAutoOn();
            fs.fightSensitivity = cfg->DlssNrAutoCombatSensitivity.value_or_default();
            ID3D12Resource* const skinMask = (fs.skinLight || fs.eyeSparkle) ? FinishedSkinMaskAny() : nullptr;
            fs.depthInverted = frame.DepthInverted;
            fs.depthX = frame.DepthSubrectBaseX;
            fs.depthY = frame.DepthSubrectBaseY;
            fs.depthW = frame.RenderSubrectWidth;
            fs.depthH = frame.RenderSubrectHeight;
            fs.eyeStrength = std::clamp(AutoScaled(cfg->DlssNrEyeAdaptStrength.value_or_default()) *
                                            SceneFactor(1.2f, 1.0f, 1.0f, 1.0f, 1.1f),
                                        0.0f, 1.0f);
            fs.eyeNatural = cfg->DlssNrAutoEyeSpeed.value_or_default();
            fs.eyeSpeed = cfg->DlssNrEyeAdaptSpeed.value_or_default();
            fs.eyeReset = !g_eyeValid;
            fs.mvScaleX = frame.MvScaleX;
            fs.mvScaleY = frame.MvScaleY;
            fs.motionX = frame.MotionSubrectBaseX;
            fs.motionY = frame.MotionSubrectBaseY;
            fs.motionW = frame.MotionVectorsLowResolution ? frame.RenderSubrectWidth : 0u;
            fs.motionH = frame.MotionVectorsLowResolution ? frame.RenderSubrectHeight : 0u;
            fs.isHdr = hdr;
            fs.haveMask = hudMaskReadable;
            if (fs.motionBlur || fs.eye || fs.autoContrast || fs.perception || fs.colourAdapt || fs.skyGlare ||
                fs.softEdges || fs.skinLight || fs.indoor || fs.scene || fs.dayLight || (fs.eyeSparkle && skinMask) ||
                fs.leafLight || fs.localAdapt || (fs.autoMeasure && g_eyeAdapt))
            {
                const auto [in, out] = prepare();
                const bool ran = g_finishedFx->Finish(cmd, in, motion, hudMaskReadable ? g_hudMask.Get() : nullptr,
                                                      g_eyeAdapt.Get(), out, fs, depth, skinMask);
                finish(ran);
                g_eyeValid = ran && (fs.eye || fs.autoContrast || fs.perception || fs.colourAdapt || fs.skyGlare ||
                                     fs.indoor || fs.scene || fs.dayLight || fs.autoMeasure);
                if (ran && fs.autoMeasure && g_eyeAdapt)
                    AutoCopyMeasure(cmd);
                FxTiming::Mark(cmd, FinishedStep::Finish);
                static bool said = false;
                if (ran && !std::exchange(said, true))
                    LOG_INFO("Motion blur / eye adaptation on the finished picture: running");
            }
        }
    }

    if (hudMaskReadable)
        Barrier(cmd, g_hudMask.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    if (cloud)
    {
        if (g_cloudHistory && (g_cloudHistory->GetDesc().Width != desc.Width ||
                               g_cloudHistory->GetDesc().Height != desc.Height ||
                               g_cloudHistory->GetDesc().Format != desc.Format))
        {
            g_cloudHistory.Reset();
            g_cloudHistoryValid = false;
        }
        if (!g_cloudHistory)
        {
            // CreateScratch leaves it in UNORDERED_ACCESS: kept as a shader input between frames
            g_cloudHistory.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
            if (g_cloudHistory)
                Barrier(cmd, g_cloudHistory.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g_cloudHistoryValid = false;
        }
        const auto* cfg = Config::Instance();
        const auto [in, out] = prepare();
        const bool ran = g_finishedRcas->DispatchCloud(
            cmd, in, g_cloudHistoryValid ? g_cloudHistory.Get() : nullptr, out,
            cfg->DlssNrCloudDenoise.value_or_default(), cfg->DlssNrCloudStabilize.value_or_default(),
            cfg->DlssNrCloudThreshold.value_or_default(), hdr);
        finish(ran);
        // Keep this frame's result for the next one
        if (ran && g_cloudHistory)
        {
            ID3D12Resource* const current = inScratch ? scratch : buffer;
            if (inScratch)
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            else
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Barrier(cmd, g_cloudHistory.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);
            cmd->CopyResource(g_cloudHistory.Get(), current);
            Barrier(cmd, g_cloudHistory.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (inScratch)
                Barrier(cmd, scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            else
                g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            g_cloudHistoryValid = true;
        }
        else
            g_cloudHistoryValid = false;
        FxTiming::Mark(cmd, FinishedStep::Cloud);
        static bool said = false;
        if (ran && !std::exchange(said, true))
            LOG_INFO("Cloud gaming mode on the finished picture: running ({}x{})", desc.Width, desc.Height);
    }

    if (deband)
    {
        if (!g_finishedFx)
            g_finishedFx = std::make_unique<FinishedFx_Dx12>("Finished picture realism", Late::device.Get());
        if (g_finishedFx && g_finishedFx->IsInit())
        {
            const auto [in, out] = prepare();
            const bool ran = g_finishedFx->Deband(cmd, in, out, Config::Instance()->DlssNrDebandStrength.value_or_default(),
                                                  Config::Instance()->DlssNrDebandRadius.value_or_default(), hdr,
                                                  ++g_debandFrame);
            finish(ran);
            FxTiming::Mark(cmd, FinishedStep::Deband);
            static bool said = false;
            if (ran && !std::exchange(said, true))
                LOG_INFO("Debanding on the finished picture: running");
        }
    }

    if (grain > 0.0f)
    {
        const auto [in, out] = prepare();
        const bool ran = g_finishedRcas->DispatchGrain(cmd, in, out, grain, hdr);
        finish(ran);
        FxTiming::Mark(cmd, FinishedStep::Grain);
        static bool said = false;
        if (ran && !std::exchange(said, true))
            LOG_INFO("Film grain on the finished picture: running ({:.3f})", grain);
    }

    if (!ranAny)
    {
        Barrier(cmd, picture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        return;
    }

    // The look's split view ([DlssNr] LookSplit): only one side of the picture gets the result, the other keeps NR's
    // picture as it came (the look on the left, or on the right when swapped)
    const auto copyBack = [&](ID3D12Resource* result)
    {
        const Config* c = Config::Instance();
        if (!c->DlssNrLookSplit.value_or_default())
        {
            cmd->CopyResource(picture, result);
            return;
        }
        const float pos = std::clamp(c->DlssNrLookSplitPos.value_or_default(), 0.0f, 1.0f);
        const UINT x = std::min<UINT>(UINT(pos * float(desc.Width) + 0.5f), UINT(desc.Width));
        const bool swap = c->DlssNrLookSplitSwap.value_or_default();
        const UINT left = swap ? x : 0;
        const UINT right = swap ? UINT(desc.Width) : x;
        if (right <= left)
            return;
        D3D12_TEXTURE_COPY_LOCATION dst {};
        dst.pResource = picture;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src {};
        src.pResource = result;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        const D3D12_BOX box { left, 0, 0, right, desc.Height, 1 };
        cmd->CopyTextureRegion(&dst, left, 0, 0, &src, &box);
    };

    Barrier(cmd, picture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (inScratch)
    {
        Barrier(cmd, scratch, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyBack(scratch);
        Barrier(cmd, scratch, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    else
    {
        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyBack(buffer);
        g_finishedRcas->SetBufferState(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    Barrier(cmd, picture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    FxTiming::Mark(cmd, FinishedStep::Copies);
}

// Comparison screenshot ([DlssNr] CompareShotKey): the key shows the comparison with labels for a few frames, the
// finished picture of the last of them is copied to a readback buffer, and once the GPU is past it the pixels are
// written as a PNG (OptiScaler\Screenshots) on a thread of its own. The comparison settings go back as they were.
namespace CompareShot
{
static std::atomic<bool> g_request { false };
static int g_framesLeft = -1;      // frames to wait with the comparison shown; -1 = none in progress
static int g_waited = 0;           // frames since the request (gives up after a while)
static std::optional<uint32_t> g_prevCompare;
static std::optional<bool> g_prevTags;
static std::optional<float> g_prevSplit;
static Late::ComPtr<ID3D12Resource> g_readback;
static Late::ComPtr<ID3D12Fence> g_fence;
static uint64_t g_fenceValue = 0;
static bool g_recorded = false;    // copied this frame, its fence not yet known
static bool g_waitingGpu = false;  // copied and submitted, waiting for the GPU
static D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_footprint {};
static DXGI_FORMAT g_format = DXGI_FORMAT_UNKNOWN;
static std::mutex g_messageMutex;
static std::string g_message;

static void Say(std::string message)
{
    std::lock_guard guard(g_messageMutex);
    g_message = std::move(message);
}

static void Restore()
{
    auto* cfg = Config::Instance();
    if (g_prevCompare) cfg->DlssNrCompare.set_volatile_value(*g_prevCompare); else cfg->DlssNrCompare.reset_volatile();
    if (g_prevTags) cfg->DlssNrCompareTags.set_volatile_value(*g_prevTags); else cfg->DlssNrCompareTags.reset_volatile();
    if (g_prevSplit) cfg->DlssNrCompareSplit.set_volatile_value(*g_prevSplit); else cfg->DlssNrCompareSplit.reset_volatile();
    g_framesLeft = -1;
}

static float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    float v;
    if (exp == 0) v = std::ldexp((float) man, -24);
    else if (exp == 31) v = man ? 0.0f : 65504.0f;
    else v = std::ldexp((float) (man | 0x400u), (int) exp - 25);
    return sign ? -v : v;
}

static uint8_t LinearToSrgb8(float v)
{
    v = std::clamp(v, 0.0f, 1.0f);
    const float s = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
    return (uint8_t) std::lround(std::clamp(s, 0.0f, 1.0f) * 255.0f);
}

// To 24-bit BGR rows. False: a format this does not know.
static bool ToBgr(const uint8_t* src, uint32_t rowPitch, uint32_t w, uint32_t h, DXGI_FORMAT format,
                  std::vector<uint8_t>& out)
{
    out.resize((size_t) w * h * 3);
    for (uint32_t y = 0; y < h; ++y)
    {
        const uint8_t* row = src + (size_t) y * rowPitch;
        uint8_t* o = out.data() + (size_t) y * w * 3;
        for (uint32_t x = 0; x < w; ++x, o += 3)
        {
            switch (format)
            {
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:
                o[0] = row[x * 4 + 2]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4 + 0];
                break;
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                o[0] = row[x * 4 + 0]; o[1] = row[x * 4 + 1]; o[2] = row[x * 4 + 2];
                break;
            case DXGI_FORMAT_R10G10B10A2_UNORM:
            case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            {
                uint32_t v;
                std::memcpy(&v, row + x * 4, 4);
                o[2] = (uint8_t) ((v & 0x3FFu) >> 2);
                o[1] = (uint8_t) (((v >> 10) & 0x3FFu) >> 2);
                o[0] = (uint8_t) (((v >> 20) & 0x3FFu) >> 2);
                break;
            }
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            {
                uint16_t c[4];
                std::memcpy(c, row + x * 8, 8);
                // scRGB: 1.0 = 80 nits; shown as SDR with 1.0 as white
                o[2] = LinearToSrgb8(HalfToFloat(c[0]));
                o[1] = LinearToSrgb8(HalfToFloat(c[1]));
                o[0] = LinearToSrgb8(HalfToFloat(c[2]));
                break;
            }
            default:
                return false;
            }
        }
    }
    return true;
}

static bool WritePng(const std::filesystem::path& file, const std::vector<uint8_t>& bgr, uint32_t w, uint32_t h)
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        Late::ComPtr<IWICImagingFactory> factory;
        Late::ComPtr<IWICStream> stream;
        Late::ComPtr<IWICBitmapEncoder> encoder;
        Late::ComPtr<IWICBitmapFrameEncode> frame;
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
             SUCCEEDED(factory->CreateStream(&stream)) &&
             SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) &&
             SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
             SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
             SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
             SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
             IsEqualGUID(format, GUID_WICPixelFormat24bppBGR) &&
             SUCCEEDED(frame->WritePixels(h, w * 3, (UINT) bgr.size(), const_cast<BYTE*>(bgr.data()))) &&
             SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    }
    if (SUCCEEDED(co))
        CoUninitialize();
    return ok;
}

// Start of every finished-picture present: a new request, and a copy the GPU has finished
static void Poll()
{
    if (g_request.exchange(false) && g_framesLeft < 0 && !g_waitingGpu && !g_recorded)
    {
        auto* cfg = Config::Instance();
        g_prevCompare = cfg->DlssNrCompare.has_value() ? std::optional<uint32_t>(cfg->DlssNrCompare.value()) : std::nullopt;
        g_prevTags = cfg->DlssNrCompareTags.has_value() ? std::optional<bool>(cfg->DlssNrCompareTags.value()) : std::nullopt;
        g_prevSplit = cfg->DlssNrCompareSplit.has_value() ? std::optional<float>(cfg->DlssNrCompareSplit.value()) : std::nullopt;
        const uint32_t layout = cfg->DlssNrCompareShotLayout.value_or_default() == 2u ? 2u : 1u;
        cfg->DlssNrCompare.set_volatile_value(layout);
        cfg->DlssNrCompareTags.set_volatile_value(true);
        if (layout == 2u)
            cfg->DlssNrCompareSplit.set_volatile_value(0.5f);
        g_framesLeft = 4;
        g_waited = 0;
    }
    if (g_framesLeft >= 0 && ++g_waited > 240)
    {
        Restore();
        Say("Comparison screenshot: NR did not run on the finished picture (Finished Picture on, not with PQ output)");
    }
    if (g_waitingGpu && g_fence && g_fence->GetCompletedValue() >= g_fenceValue)
    {
        g_waitingGpu = false;
        const auto fp = g_footprint;
        const auto format = g_format;
        std::vector<uint8_t> raw((size_t) fp.Footprint.RowPitch * fp.Footprint.Height);
        void* mapped = nullptr;
        const D3D12_RANGE range { 0, raw.size() };
        if (SUCCEEDED(g_readback->Map(0, &range, &mapped)) && mapped != nullptr)
        {
            std::memcpy(raw.data(), mapped, raw.size());
            const D3D12_RANGE none { 0, 0 };
            g_readback->Unmap(0, &none);
        }
        else
            raw.clear();
        g_readback.Reset();
        g_fence.Reset();
        if (raw.empty())
        {
            Say("Comparison screenshot: the picture could not be read back");
            return;
        }
        std::thread(
            [raw = std::move(raw), fp, format]()
            {
                std::vector<uint8_t> bgr;
                if (!ToBgr(raw.data(), fp.Footprint.RowPitch, fp.Footprint.Width, fp.Footprint.Height, format, bgr))
                {
                    Say("Comparison screenshot: this screen format is not supported");
                    return;
                }
                std::error_code ec;
                const auto folder = Util::DllPath().parent_path() / L"OptiScaler" / L"Screenshots";
                std::filesystem::create_directories(folder, ec);
                SYSTEMTIME st {};
                GetLocalTime(&st);
                wchar_t name[96];
                swprintf_s(name, L"NR-Vergleich %04u-%02u-%02u %02u-%02u-%02u.png", st.wYear, st.wMonth, st.wDay,
                           st.wHour, st.wMinute, st.wSecond);
                const auto file = folder / name;
                if (WritePng(file, bgr, fp.Footprint.Width, fp.Footprint.Height))
                {
                    LOG_INFO("Comparison screenshot saved: {}", file.string());
                    Say("Saved: OptiScaler\\Screenshots\\" + std::filesystem::path(name).string());
                }
                else
                    Say("Comparison screenshot: the PNG could not be written");
            })
            .detach();
    }
}

// Inside the finished picture's list, after NR and everything after it (the picture in PRESENT)
static void Capture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* picture, const D3D12_RESOURCE_DESC& desc)
{
    if (g_framesLeft < 0 || cmd == nullptr || picture == nullptr)
        return;
    if (g_framesLeft > 0)
    {
        --g_framesLeft;
        return;
    }
    UINT64 bytes = 0;
    Late::device->GetCopyableFootprints(&desc, 0, 1, 0, &g_footprint, nullptr, nullptr, &bytes);
    const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
    const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(bytes);
    g_readback.Reset();
    if (FAILED(Late::device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&g_readback))))
    {
        Restore();
        Say("Comparison screenshot: no memory for the copy");
        return;
    }
    g_format = desc.Format;
    Barrier(cmd, picture, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const CD3DX12_TEXTURE_COPY_LOCATION dst(g_readback.Get(), g_footprint);
    const CD3DX12_TEXTURE_COPY_LOCATION src(picture, 0);
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(cmd, picture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    g_recorded = true;
}

// After the list was submitted and its fence signalled
static void Submitted(ID3D12Fence* fence, uint64_t value)
{
    if (!g_recorded)
        return;
    g_recorded = false;
    g_fence = fence;
    g_fenceValue = value;
    g_waitingGpu = true;
    Restore();
}
} // namespace CompareShot

void RequestCompareShot() { CompareShot::g_request = true; }

bool FinishedStepCosts(float* ms, bool* running, int count)
{
    std::lock_guard lock(FxTiming::g_mutex);
    for (int i = 0; i < count && i < kFinishedStepCount; ++i)
    {
        ms[i] = FxTiming::g_ms[i];
        running[i] = FxTiming::g_seen[i];
    }
    return FxTiming::g_framesSeen > 0;
}

void FinishedPictureSize(unsigned& width, unsigned& height)
{
    width = g_finishedWidth;
    height = g_finishedHeight;
}

std::string TakeCompareShotMessage()
{
    std::lock_guard guard(CompareShot::g_messageMutex);
    return std::exchange(CompareShot::g_message, std::string());
}

static void ApplyFinishedColor(ID3D12Resource* picture, ID3D12CommandQueue* queue, DXGI_COLOR_SPACE_TYPE colorSpace,
                               bool gameFrameHandoff, const D3D12_RESOURCE_DESC& desc, uint64_t snapshot)
{
    if (!Config::Instance()->DlssNrFinishedPicture.value_or_default() ||
        !Config::Instance()->DlssNrEnabled.value_or_default())
    {
        Late::Cancel();
        return;
    }
    if (!picture || !queue || State::Instance().swapchainInteropApi != SwapchainInteropApi::None)
        return;
    CompareShot::Poll();
    Late::QuarantineAbandoned();
    // Nothing captured from the game's own upscaler is waiting: leave the history alone. With native input the
    // picture is owned by ApplyNativeInput, and rejecting a swapchain format here (B8G8R8A8 in World of Warcraft)
    // would Cancel() and reset the shared history on every present.
    const bool captured =
        std::any_of(Late::slots.begin(), Late::slots.end(), [](const auto& slot) { return slot.pending && slot.submitted; });
    // Before the early returns, so the settle sees every present, also those with nothing captured
    const bool gpuWaitAllowed = Late::GpuWaitAllowed(captured);
    if (!captured)
        return;
    Late::ComPtr<ID3D12Resource> color = picture;
    Late::ComPtr<ID3D12Device> currentDevice;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&currentDevice))) || currentDevice != Late::device)
        return;
    const bool screenPq = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const bool screenScrgb = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    const bool screenSdr = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    // [DlssNr] ColourEncoding: Auto keeps the colour-space rule; a forced choice picks the path, which is what lets
    // an FP16 buffer that holds gamma values through as SDR (DlssNr_ColourEncoding.h).
    using DlssNrColourEncoding::Screen;
    const auto screenChoice = DlssNrColourEncoding::ResolveFinished(
        Config::Instance()->DlssNrColourEncoding.value_or_default(), screenPq || screenScrgb || screenSdr,
        screenPq ? Screen::Pq : screenScrgb ? Screen::Scrgb : Screen::Sdr,
        desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT,
        // BGRA too (RDR2 on D3D12, most 8-bit swapchains): with RGBA8, RGB10A2 and RGBA16F these are every format a
        // flip-model swapchain can have. The pass reads the picture through views, which order the channels, and its
        // scratch copies take the picture's own format, as for native input below.
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
            desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
    DlssNr::ReportColourEncoding(screenChoice.choice, DiagFormatName(desc.Format), "finished picture", true);
    if (!screenChoice.supported)
    {
        Late::Cancel();
        Late::Say((std::string("This screen colour format is not supported (") + DiagFormatName(desc.Format) + ").").c_str());
        return;
    }
    const bool pq = screenChoice.screen == Screen::Pq;
    const bool scrgb = screenChoice.screen == Screen::Scrgb;
    const auto epoch = State::Instance().frameCount;
    const bool residualOnly = Config::Instance()->DlssNrRunBeforeSr.value_or_default() ||
                              Config::Instance()->DlssNrDeferredDlss.value_or_default();
    // MotionSource=optical: the motion Optical F5Low measured on this very picture, in this present, on this queue
    const bool opticalWanted = OpticalMotion::Wanted({ Config::Instance()->DlssNrMotionSourceOptical.value_or_default(),
                                                       true, true, residualOnly });
    std::array<FinishedInput, std::tuple_size_v<decltype(Late::slots)>> inputs {};
    size_t index = 0;
    const auto pick = SelectFinishedInput(queue, desc, residualOnly, gameFrameHandoff, snapshot, index, inputs);
    if (pick == FinishedPick::None)
    {
        // Captures for another size than the picture never match it: the game resized its upscaled picture before
        // presenting (NBA 2K27 at 2560x1600 on a 2560x1440 screen). Say so, as the Vulkan path does, and free them.
        const Late::Slot* other = nullptr;
        for (auto& slot : Late::slots)
            if (slot.pending && slot.submitted && !slot.expired && slot.residualOnly == residualOnly &&
                (slot.frame.OutputWidth != desc.Width || slot.frame.OutputHeight != desc.Height))
            {
                other = &slot;
                slot.expired = true;
                slot.pending = false;
            }
        // Said once the run is long enough: a game evaluating more than once per frame (NBA 2K27 does) can leave an
        // extra capture of another size behind on a frame whose matching one was already used.
        if (other && ++Late::sizeMismatchRun >= 60)
        {
            Late::sizeMismatch = true;
            Late::Say(("The upscaler output (" + std::to_string(other->frame.OutputWidth) + "x" +
                       std::to_string(other->frame.OutputHeight) + ") differs from the screen (" +
                       std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + ").")
                          .c_str());
        }
        else if (!other)
            Late::sizeMismatchRun = 0;
        return; // loading screen, another swapchain, or this real frame was already consumed
    }
    Late::sizeMismatch = false;
    Late::sizeMismatchRun = 0;
    // Rendered on another queue and not finished yet: the present queue waits for it on the GPU (DlssNr_CrossQueueGate.h)
    // The wait is watched before it is queued (a wait the watchdog could not watch is never queued), and queued before
    // anything is recorded: a later failure below leaves only a wait the gate's own signal ends.
    auto& waiting = Late::slots[index];
    if (pick == FinishedPick::NotReady && !inputs[index].sameQueue && inputs[index].completed != UINT64_MAX &&
        waiting.gated && gpuWaitAllowed && Late::Gate().Enabled() && Late::Gate().Watch(waiting.gate.Get(), waiting.ready, waiting.serial) &&
        SUCCEEDED(queue->Wait(waiting.gate.Get(), waiting.ready)))
    {
        if (!Late::loggedCrossQueue)
        {
            Late::loggedCrossQueue = true;
            LOG_INFO("DLSS-NR finished picture: the game renders on a different queue than it presents on; "
                     "the present waits on the GPU for the frame's render work");
        }
    }
    else if (pick == FinishedPick::NotReady)
    {
        // Ordinary presents may retry within their epoch window. App handoffs expire at EndStreamlinePicture.
        // Sustained skips are the history gap rule's; a removed device resets as before
        const auto& input = inputs[index];
        if (gameFrameHandoff || input.completed == UINT64_MAX)
            Late::reset = true;
        if (!input.sameQueue && input.completed != UINT64_MAX && !Late::loggedCrossQueue)
        {
            Late::loggedCrossQueue = true;
            LOG_INFO("DLSS-NR finished picture: the game renders on a different queue than it presents on; "
                     "frames still rendering at present are skipped instead of waited for");
        }
        // Say changes are logged: only after a sustained run, not on every alternation.
        if (++Late::stillRendering == 120)
            Late::Say("Skipping frames: the game's picture is still rendering when it is presented.");
        return;
    }
    Late::stillRendering = 0;
    auto& slot = Late::slots[index];
    // Drop other submitted evaluates from this picture, not their in-flight resources.
    for (auto& other : Late::slots)
        if (other.submitted && other.serial <= slot.serial)
        {
            if (&other != &slot && other.pending)
                Late::reset |= other.frame.Reset; // the game's reset flag outlives the capture it came with
            other.pending = false;
        }
    // Same queue: orders after the producer's signal. Another queue: already complete, or the GPU wait below.
    if (FAILED(slot.allocator->Reset()) ||
        FAILED(slot.commands->Reset(slot.allocator.Get(), nullptr)))
    {
        Late::reset = true;
        Late::Say("Could not prepare the finished picture.");
        return;
    }
    auto* cmd = slot.commands.Get();
    if (!g_compose)
        g_compose = std::make_unique<DlssNr_Dx12>("Neural Rendering", Late::device.Get());
    const auto before = g_nr.successfulDispatches;
    bool appliedResidual = false;
    if (slot.residualOnly)
    {
        if (slot.encoded && (slot.encoded->GetDesc().Width != desc.Width ||
            slot.encoded->GetDesc().Height != desc.Height || slot.encoded->GetDesc().Format != desc.Format))
            slot.encoded.Reset();
        if (!slot.encoded)
            slot.encoded.Attach(CreateScratch(Late::device.Get(), desc.Format, (unsigned) desc.Width, desc.Height));
        if (slot.encoded && Config::Instance()->DlssNrApplyModel.value_or_default())
        {
            Barrier(cmd, slot.residual.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Barrier(cmd, color.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            DlssNrConstants apply {};
            apply.Mode = pq ? 4 : scrgb ? 3 : 2;
            apply.Width = (unsigned) desc.Width; apply.Height = desc.Height;
            apply.WhitePoint = slot.frame.PreExposure;
            apply.TransferStrength = slot.sceneLinear ? 1.0f : 0.0f;
            apply.MaxRatio = std::clamp(Config::Instance()->DlssNrMaxRatio.value_or_default(), 1.0f, 8.0f);
            appliedResidual = g_compose->DispatchResidualPass(cmd, apply, color.Get(), nullptr,
                slot.residual.Get(), nullptr, slot.encoded.Get());
            if (appliedResidual)
            {
                Barrier(cmd, slot.encoded.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(cmd, color.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                cmd->CopyResource(color.Get(), slot.encoded.Get());
                Barrier(cmd, color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Barrier(cmd, slot.encoded.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            Barrier(cmd, color.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PRESENT);
            Barrier(cmd, slot.residual.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        }
    }
    else
    {
        auto frame = slot.frame;
        frame.ColourIsLinearHdr = pq || scrgb;
        frame.InputEncoding = screenChoice.shaderConversion; // gamma 2.2 re-encoded as sRGB by the shared pass
        frame.ColourEncoding = (uint32_t) screenChoice.choice.encoding;
        frame.ColourEncodingForced = !screenChoice.choice.automatic;
        // Absolute display encodings: white at the game's HDR paper white (203 nits by default), in 80-nit scRGB units
        // (the PQ conversion above writes scRGB too).
        frame.WhitePointOverride =
            (pq || scrgb) ? DlssNrExposureState::PinnedWhitePoint(
                                Config::Instance()->DlssNrDisplayPaperWhiteNits.value_or_default(),
                                DlssNrExposureState::kNitsPerScrgbUnit)
                          : 0.0f;
        // slot.frame.SubmissionEpoch is still the capture's; frame's is overwritten with this present's just below
        frame.Reset |= Late::reset || (!gameFrameHandoff && FinishedHistoryGap(Late::lastAppliedEpoch,
                                                                              slot.frame.SubmissionEpoch,
                                                                              Late::PresentsPerGameFrame()));
        frame.SubmissionEpoch = epoch;
        // The flow in place of the game's motion (DlssNr_OpticalMotion.h): picture-sized, in picture pixels, measured on
        // this picture; the depth stays the game's (its own subrect and flags). A switch of the setting starts NR over.
        const OpticalMotion::Present thisPresent { queue, picture, Late::optical.present.epoch, (uint32_t) desc.Width,
                                                   desc.Height };
        const bool flowMatches = Late::optical.motion && Late::optical.fresh &&
                                 OpticalMotion::SamePresent(Late::optical.present, thisPresent);
        Late::optical.fresh = false;
        if (opticalWanted && !flowMatches)
        {
            // Why this present took the game's motion (first few only): which part of the offer did not match
            static uint32_t refused = 0;
            if (refused++ < 16)
            {
                const auto& o = Late::optical.present;
                LOG_INFO("DLSS-NR finished picture: no Optical F5Low flow for this present ({}), the game's motion "
                         "for it (offer: present {} {}x{}, this: present {} {}x{}, queue {}, picture {})",
                         !Late::optical.motion ? "none offered" : !flowMatches && o.queue == queue && o.picture == picture ? "already taken" : "other target",
                         o.epoch, o.width, o.height, epoch, desc.Width, desc.Height,
                         o.queue == queue ? "same" : "other", o.picture == picture ? "same" : "other");
            }
        }
        const auto source = OpticalMotion::Choose(opticalWanted, flowMatches, Late::lastMotionWanted);
        ID3D12Resource* motion = slot.motion.Get();
        slot.flowMotion.Reset();
        slot.flowMask.Reset();
        if (source.optical)
        {
            slot.flowMotion = Late::optical.motion;
            slot.flowMask = Late::optical.mask;
            motion = slot.flowMotion.Get();
            frame.MvScaleX = frame.MvScaleY = 1.0f;
            frame.MotionVectorsLowResolution = false;
            frame.MotionSubrectBaseX = frame.MotionSubrectBaseY = 0;
            frame.MotionMatchesPicture = true;
            frame.HistoryDistrust = slot.flowMask.Get();
            frame.Reset |= Late::optical.reset;
            Late::optical.reset = false;
        }
        frame.Reset |= source.reset;
        if (slot.depth) Barrier(cmd, slot.depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(cmd, slot.motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        DlssNrNative::SetPrecision(Config::Instance()->DlssNrPrecision.value_or_default());
        ID3D12Resource* nrColor = color.Get();
        bool colorReady = true;
        DlssNrConstants conversion {};
        conversion.Width = (unsigned) desc.Width;
        conversion.Height = desc.Height;
        if (pq)
        {
            auto ensure = [&](Late::ComPtr<ID3D12Resource>& resource, DXGI_FORMAT format) {
                if (resource && (resource->GetDesc().Width != desc.Width || resource->GetDesc().Height != desc.Height ||
                                 resource->GetDesc().Format != format)) resource.Reset();
                if (!resource) resource.Attach(CreateScratch(Late::device.Get(), format, (unsigned) desc.Width, desc.Height));
                return resource != nullptr;
            };
            colorReady = ensure(slot.linear, DXGI_FORMAT_R16G16B16A16_FLOAT) && ensure(slot.encoded, desc.Format);
            if (colorReady)
            {
                colorReady = RecordPqDecode(cmd, color.Get(), D3D12_RESOURCE_STATE_PRESENT, slot.linear.Get(), conversion);
                // Dispatch reads the converted colour; its transition out of UAV orders the conversion.
                nrColor = slot.linear.Get();
                frame.OutputArrivalState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
        }
        FxTiming::Begin(cmd, Late::RealQueue(queue));
        if (colorReady)
            g_compose->Dispatch(cmd, nrColor, slot.depth.Get(), motion, nrColor, frame, queue);
        FxTiming::Mark(cmd, FinishedStep::Nr);
        if (pq && colorReady && g_nr.successfulDispatches > before && Config::Instance()->DlssNrApplyModel.value_or_default())
        {
            RecordPqEncode(cmd, slot.linear.Get(), color.Get(), D3D12_RESOURCE_STATE_PRESENT, slot.encoded.Get(),
                           conversion, true);
        }
        // Sharpening after Neural Rendering on the finished picture ([Sharpness] AfterNeuralRendering with [CAS]
        // Enabled): the shader picked on the Image page (RCAS, depth aware, Neural) runs on NR's result, which the
        // pass left in the picture (PRESENT). The picture is read through a copy and written back from a scratch, as
        // a swapchain image may not allow unordered access. Not on the PQ path (the picture is encoded again there).
        // Film grain ([DlssNr] FilmGrain) runs after it, on the same terms.
        if (!pq && colorReady && g_nr.successfulDispatches > before &&
            Config::Instance()->DlssNrApplyModel.value_or_default())
        {
            const bool sharpen = Config::Instance()->SharpenAfterNr.value_or_default() &&
                                 Config::Instance()->RcasEnabled.value_or_default();
            const bool fakeHdr = Config::Instance()->FakeHdrEnabled.value_or_default() &&
                                 Config::Instance()->FakeHdrAfterNr.value_or_default();
            // Cloud gaming mode ([DlssNr] CloudMode): after sharpening and Fake HDR, film grain off while it runs
            // when CloudNoGrain asks
            const bool cloud = Config::Instance()->DlssNrCloudMode.value_or_default();
            const float grain = cloud && Config::Instance()->DlssNrCloudNoGrain.value_or_default()
                                    ? 0.0f
                                    : Config::Instance()->DlssNrFilmGrain.value_or_default();
            const bool dof = Config::Instance()->DlssNrDofMode.value_or_default() != 0u;
            const auto* c = Config::Instance();
            const auto moved = [](float v) { return std::abs(v - 1.0f) > 0.001f; };
            const bool colour = moved(c->DlssNrColourGreenSat.value_or_default()) ||
                                moved(c->DlssNrColourGreenBright.value_or_default()) ||
                                moved(c->DlssNrColourSandSat.value_or_default()) ||
                                moved(c->DlssNrColourSandBright.value_or_default()) ||
                                moved(c->DlssNrColourSkySat.value_or_default()) ||
                                moved(c->DlssNrColourSkyBright.value_or_default()) ||
                                moved(c->DlssNrColourSkinSat.value_or_default()) ||
                                moved(c->DlssNrColourSkinBright.value_or_default());
            g_finishedWidth = (unsigned) desc.Width;
            g_finishedHeight = desc.Height;
            const bool realism = c->DlssNrHaze.value_or_default() || c->DlssNrNightVision.value_or_default() ||
                                 c->DlssNrHalation.value_or_default() || c->DlssNrVignette.value_or_default() ||
                                 c->DlssNrWetness.value_or_default() || c->DlssNrDistanceColour.value_or_default();
            const bool light = c->DlssNrAmbientOcclusion.value_or_default() || c->DlssNrClarity.value_or_default() ||
                               c->DlssNrGodRays.value_or_default() || c->DlssNrIndirectLight.value_or_default() ||
                               c->DlssNrContactShadows.value_or_default();
            const bool stable = c->DlssNrShimmer.value_or_default() || c->DlssNrSpecularCalm.value_or_default();
            const bool finishFx = c->DlssNrMotionBlur.value_or_default() || c->DlssNrEyeAdapt.value_or_default() ||
                                  c->DlssNrSceneAuto.value_or_default() ||
                                  c->DlssNrAutoContrast.value_or_default() || c->DlssNrPerception.value_or_default() ||
                                  c->DlssNrColourAdapt.value_or_default() || c->DlssNrSkyGlare.value_or_default() ||
                                  c->DlssNrSoftEdges.value_or_default() || c->DlssNrSkinLight.value_or_default() ||
                                  c->DlssNrIndoorMode.value_or_default() || c->DlssNrDayLight.value_or_default() ||
                                  c->DlssNrEyeSparkle.value_or_default() || c->DlssNrLeafLight.value_or_default() ||
                                  c->DlssNrLocalAdapt.value_or_default() || c->DlssNrAutoScenes.value_or_default() ||
                                  c->DlssNrAutoCombat.value_or_default() || c->DlssNrAutoCutscene.value_or_default() ||
                                  c->DlssNrAutoRide.value_or_default() || c->DlssNrStatusLine.value_or_default();
            const bool sharpAdapt = c->DlssNrSharpByDistance.value_or_default() || c->DlssNrSharpByMotion.value_or_default();
            const bool deband = c->DlssNrDeband.value_or_default();
            if (!g_lookBypass && (sharpen || fakeHdr || cloud || dof || colour || realism || light || deband ||
                                  grain > 0.0f || stable || finishFx || sharpAdapt))
                SharpenFinishedPicture(cmd, color.Get(), motion, slot.depth.Get(), frame, desc, scrgb, sharpen, fakeHdr,
                                       cloud, grain, dof, colour, realism, light, deband, stable, finishFx, sharpAdapt);
            else
                g_cloudHistoryValid = false;
            CompareShot::Capture(cmd, color.Get(), desc);
        }
        FxTiming::End(cmd);
        Barrier(cmd, slot.motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (slot.depth) Barrier(cmd, slot.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (FAILED(cmd->Close()))
    {
        Late::Say("Could not finish the picture. Restart the game to retry.");
        slot.pending = true; // quarantine the slot; do not reuse possibly recorded NR resources
        slot.submitted = false;
        return;
    }
    // Each finished-picture slot resets its list before recording again. It may remain in the pool unused
    // after a mode change, so NR and Superior retire this recording after the GPU fence without waiting for that reset
    // (NR's own tracker too: models parked later otherwise waited for the fallback timer).
    MarkNrListSingleSubmit(cmd);
    ID3D12CommandList* lists[] = { cmd };
    queue->ExecuteCommandLists(1, lists);
    slot.done = slot.ready + 1;
    if (FAILED(queue->Signal(slot.fence.Get(), slot.done)))
    {
        Late::Say("The graphics queue stopped. Restart the game to retry.");
        return;
    }
    CompareShot::Submitted(slot.fence.Get(), slot.done);
    const bool ran = slot.residualOnly ? appliedResidual : g_nr.successfulDispatches > before;
    Late::reset = !ran;
    if (ran)
        Late::lastAppliedEpoch = slot.frame.SubmissionEpoch;
    Late::Say(!Config::Instance()->DlssNrApplyModel.value_or_default() ? "NR changes are hidden."
              : ran ? (slot.residualOnly  ? "Applying the pre-SR changes to the finished picture."
                       : slot.flowMotion  ? "Applying Neural Rendering to the finished picture (motion: Optical F5Low)."
                       : gameFrameHandoff ? "Applying NR before Streamline interpolation."
                                          : "Applying NR to the finished picture.")
                    : "Preparing NR for the finished picture.");
    if (ran && (++Late::successes == 1 || Late::successes % 300 == 0))
        LOG_INFO("DLSS-NR finished picture: {} frames, {}x{}, FG {}", Late::successes,
                 desc.Width, desc.Height, State::Instance().currentFG &&
                 State::Instance().currentFG->IsActive() && !State::Instance().currentFG->IsPaused());
}

DXGI_COLOR_SPACE_TYPE NativeInputColourSpace(IDXGISwapChain* swapchain, DXGI_FORMAT format)
{
    auto colorSpace = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    UINT colorSpaceSize = sizeof(colorSpace);

    if (swapchain != nullptr)
        swapchain->GetPrivateData(Late::colorSpaceKey, &colorSpaceSize, &colorSpace);

    return colorSpace;
}

// Ordinary picture lookup, shared by the unregistered-chain path and Streamline's FG-off
// pass-through. Swapchain calls precede g_nrMutex: the runtime can hold its presentation lock
// while submitting commands that take the NR lock, so querying it under that lock can deadlock.
static void ApplyFinishedSwapchain(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue, bool passThrough,
                                  uint64_t snapshot = UINT64_MAX)
{
    if (State::Instance().isShuttingDown)
        return;
    const auto& cfg = *Config::Instance();
    Late::ComPtr<IDXGISwapChain3> sc;
    Late::ComPtr<ID3D12Resource> color;
    D3D12_RESOURCE_DESC desc {};
    auto space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (cfg.DlssNrFinishedPicture.value_or_default() && cfg.DlssNrEnabled.value_or_default())
    {
        if (!swapchain || !queue || State::Instance().swapchainInteropApi != SwapchainInteropApi::None)
            return;
        if (!passThrough && StreamlinePicture::Owns(swapchain))
            return; // registered app-facing Present owns this chain; exclude all lower/generated presents
        if (StreamlinePicture::NativeFgRunning())
        {
            FinishedPictureUnavailable("Paused: native frame generation has no application-picture handoff.");
            return;
        }
        if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&sc))) ||
            FAILED(SdrToHdr::GameBuffer(sc.Get(), sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&color))))
            return;
        desc = color->GetDesc();
        space = NativeInputColourSpace(swapchain, desc.Format);
    }
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    ApplyFinishedColor(color.Get(), queue, space, passThrough, desc, snapshot);
}

void FinishedPictureUnavailable(const char* message)
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    Late::Cancel();
    Late::Say(message);
}

void FinishedPictureNote(const char* message)
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    Late::Say(message);
}

uint64_t BeginStreamlinePicture()
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    // Only captures already submitted at this boundary belong to the presented picture.
    // A worker may have armed the next frame before Present; leave it for the next boundary.
    uint64_t snapshot = 0;
    for (const auto& slot : Late::slots)
        if (slot.pending && slot.submitted && !slot.expired)
            snapshot = std::max(snapshot, slot.serial);
    return snapshot;
}

void EndStreamlinePicture(uint64_t snapshot, const char* unavailable)
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    // Newer worker recordings/submissions are for a later app picture. Only expire the
    // interval selected at Begin, even if another capture arrived while DXGI was queried.
    for (auto& slot : Late::slots)
        if (slot.serial <= snapshot)
        {
            if (slot.pending && !slot.expired)
                Late::reset |= slot.frame.Reset; // dropped unapplied: keep the game's reset flag
            slot.expired = true;
            if (slot.submitted) slot.pending = false;
        }
    Late::reset |= Late::successes == Late::lastApplicationSuccesses;
    Late::lastApplicationSuccesses = Late::successes;
    if (unavailable)
    {
        Late::reset = true;
        Late::Say(unavailable);
    }
}

void ApplyToFinishedPicture(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue)
{
    ApplyFinishedSwapchain(swapchain, queue, false);
}

void ApplyToStreamlinePicture(IDXGISwapChain* swapchain, ID3D12Resource* picture, ID3D12CommandQueue* queue,
                              uint64_t snapshot)
{
    if (State::Instance().isShuttingDown || !swapchain || !picture || !queue)
        return;
    const auto desc = picture->GetDesc();
    const auto space = NativeInputColourSpace(swapchain, desc.Format);
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    ApplyFinishedColor(picture, queue, space, true, desc, snapshot);
}

void ApplyToStreamlinePassthrough(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue, uint64_t snapshot)
{
    // Only the real app-facing Present calls this with FG off. Keep registration intact so
    // asynchronous/generated presents remain excluded when FG restarts.
    ApplyFinishedSwapchain(swapchain, queue, true, snapshot);
}

// The body of ApplyNativeInput and ApplyVirtualUpscalerInput. `fromVirtualUpscaler` skips the Finished Picture setting,
// which is about NR Only mode, not the picture (NR + frame generation keeps it off, for the game's own upscaler
// calls). Neither refuses while frame generation has replaced a D3D11 or Vulkan game's swap chain: both then run from that
// swap chain's present on the paired D3D12 queue, whose picture is the one presented. (The first NR Only read the game's
// D3D12 swap chain at present, which under that interop is frame generation's, and so refused it.)
// `game`: the picture is a Vulkan game's finished picture and `depth` and `motion` are the guides its own upscaler call was
// given (ApplyFinishedGameGuides), at the game's allocation and resting in COMMON; the frame then carries the game's flags,
// sizes, subrects and MV scale as the D3D12 capture's slot does (Late::Capture), and everything else is this function's.
static bool ApplyFinishedPictureInput(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* cmd, ID3D12Resource* color,
                                      ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* historyDistrust,
                                      bool depthReversed, bool reset, DXGI_COLOR_SPACE_TYPE colorSpace,
                                      D3D12_RESOURCE_STATES pictureState, unsigned long long epoch,
                                      bool fromVirtualUpscaler, const FinishedGameFrame* game = nullptr,
                                      const FinishedGameFlow* flow = nullptr)
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    if ((!fromVirtualUpscaler && !Config::Instance()->DlssNrFinishedPicture.value_or_default()) ||
        !Config::Instance()->DlssNrEnabled.value_or_default())
    {
        Late::Say(fromVirtualUpscaler ? "Enable Neural Rendering to use it on the game's picture."
                                      : "Native input needs Finished picture and Enable Neural Rendering on.");
        return false;
    }
    // Depth is optional: NR runs without it.
    if (!queue || !cmd || !color || !motion || (flow && (!flow->motion || !flow->mask)))
        return false;
    if (StreamlinePicture::NativeFgRunning())
    {
        Late::Say("Paused: native frame generation requires an application-picture handoff.");
        return false;
    }
    Late::ComPtr<ID3D12Device> currentDevice;
    if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&currentDevice))))
        return false;
    if (Late::device && Late::device != currentDevice)
    {
        Late::Say("The graphics device changed. Restart the game to use this option.");
        return false;
    }
    Late::device = currentDevice;
    const auto desc = color->GetDesc();
    const bool screenPq = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const bool screenScrgb = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    const bool screenSdr = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    using DlssNrColourEncoding::Screen;
    const auto screenChoice = DlssNrColourEncoding::ResolveFinished(
        Config::Instance()->DlssNrColourEncoding.value_or_default(), screenPq || screenScrgb || screenSdr,
        screenPq ? Screen::Pq : screenScrgb ? Screen::Scrgb : Screen::Sdr,
        desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT,
        // BGRA too: a Vulkan swapchain is usually B8G8R8A8 (DOOM Eternal's), and Optical F5Low's shared picture keeps
        // it, since swapping the channels on the game's queue needs a blit and the game may present from a compute queue
        // (a blit there is a GPU fault). The pass reads it through views, which order the channels, and its scratch
        // copies take the picture's own format.
        desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
            desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
    DlssNr::ReportColourEncoding(screenChoice.choice, DiagFormatName(desc.Format), "native input", true);
    if (!screenChoice.supported)
    {
        Late::Say((std::string("This screen colour format is not supported (") + DiagFormatName(desc.Format) + ").").c_str());
        return false;
    }
    const bool pq = screenChoice.screen == Screen::Pq;
    const bool scrgb = screenChoice.screen == Screen::Scrgb;
    {
        // The encoding report above only logs a mismatch: say once per change what the picture is taken for.
        static int lastScreen = -1;
        if (lastScreen != (int) screenChoice.screen)
        {
            lastScreen = (int) screenChoice.screen;
            LOG_INFO("DLSS-NR native input colour space: {}", pq ? "HDR10 (PQ)" : scrgb ? "scRGB" : "SDR");
        }
    }
    // HDR10 goes to NR as linear scRGB and back, through the scratch pair (the same two passes as the game's swap chain
    // path, recorded by the same helpers).
    if (pq && !Late::EnsureNativeHdr(desc, epoch))
    {
        Late::Say("Could not make the HDR10 buffers. Restart the game to retry.");
        return false;
    }
    if (!g_compose)
        g_compose = std::make_unique<DlssNr_Dx12>("Neural Rendering", Late::device.Get());

    DlssNrFrameInfo frame {};
    frame.DepthInverted = depthReversed;
    frame.MvScaleX = 1.0f;
    frame.MvScaleY = 1.0f;
    frame.ColourIsLinearHdr = scrgb || pq;
    frame.InputEncoding = screenChoice.shaderConversion;
    frame.ColourEncoding = (uint32_t) screenChoice.choice.encoding;
    frame.ColourEncodingForced = !screenChoice.choice.automatic;
    // Absolute display encodings: white at the game's HDR paper white, in 80-nit scRGB units (the PQ decode writes scRGB too)
    frame.WhitePointOverride =
        (scrgb || pq) ? DlssNrExposureState::PinnedWhitePoint(Config::Instance()->DlssNrDisplayPaperWhiteNits.value_or_default(),
                                                      DlssNrExposureState::kNitsPerScrgbUnit)
              : 0.0f;
    frame.Reset = reset || Late::nativeReset;
    frame.OutputWidth = (unsigned) desc.Width;
    frame.OutputHeight = desc.Height;
    frame.FinishedPicture = true;
    // Optical F5Low measured the motion on this picture, so detail reuse may move detail with it.
    frame.MotionMatchesPicture = true;
    frame.HistoryDistrust = historyDistrust;
    if (game)
    {
        // The game's own guides, described as the D3D12 capture describes them. The motion is the game's, rendered for its
        // scene, not measured on this picture. A gap of more than two game frames between two applied pictures, or none
        // applied yet, starts NR's history over, as FinishedHistoryGap does for the D3D12 slots.
        if (game->outputWidth != desc.Width || game->outputHeight != desc.Height)
        {
            Late::Say("The game's upscaler output and the picture differ in size.");
            return false;
        }
        // Which weights this pass builds its model from: the selector (DlssNr::Weights, [DlssNr] WeightsSetA / WeightsSetB) reaches the model at
        // its creation on this device, as for any D3D12 game
        static std::string saidWeights = "\x01";
        const std::string weightsSet =
            DlssNr::WeightsRules::BuiltKey(Config::Instance()->DlssNrWeightsSetA.value_or_default(),
                                           Config::Instance()->DlssNrWeightsSetB.value_or_default());
        if (saidWeights != weightsSet)
        {
            saidWeights = weightsSet;
            LOG_INFO("DLSS-NR finished picture (game's guides, Vulkan or D3D11 game): model weights {}",
                     weightsSet == "|" ? std::string("stock") : "sets \"" + weightsSet + "\" (A|B)");
        }
        frame.DepthInverted = game->depthInverted;
        frame.MvScaleX = game->mvScaleX;
        frame.MvScaleY = game->mvScaleY;
        frame.MotionVectorsLowResolution = game->mvLowRes;
        frame.RayReconstruction = game->rayReconstruction;
        frame.RenderSubrectWidth = game->renderWidth;
        frame.RenderSubrectHeight = game->renderHeight;
        frame.DepthSubrectBaseX = game->depthBaseX;
        frame.DepthSubrectBaseY = game->depthBaseY;
        frame.MotionSubrectBaseX = game->motionBaseX;
        frame.MotionSubrectBaseY = game->motionBaseY;
        frame.MotionMatchesPicture = false;
        frame.HistoryDistrust = nullptr;
        frame.Reset = game->reset || Late::nativeReset || FinishedHistoryGap(Late::gameGuidesApplied, game->captureEpoch, 1);
    }
    // MotionSource=optical on a native Vulkan game (DlssNr_OpticalMotion.h): Optical F5Low's flow, measured on this very
    // picture, in place of the game's motion; the depth, its subrect and the render size stay the game's. A switch of
    // the setting starts NR over; a present without a flow takes the game's motion and keeps the history.
    bool optical = false;
    if (game)
    {
        const bool opticalWanted = OpticalMotion::Wanted(
            { Config::Instance()->DlssNrMotionSourceOptical.value_or_default(), true, true,
              Config::Instance()->DlssNrRunBeforeSr.value_or_default() ||
                  Config::Instance()->DlssNrDeferredDlss.value_or_default() });
        const auto source = OpticalMotion::Choose(opticalWanted, flow != nullptr, Late::lastGuidesMotionWanted);
        optical = source.optical;
        if (optical)
        {
            motion = flow->motion;
            frame.MvScaleX = frame.MvScaleY = 1.0f;
            frame.MotionVectorsLowResolution = false;
            frame.MotionSubrectBaseX = frame.MotionSubrectBaseY = 0;
            frame.MotionMatchesPicture = true;
            frame.HistoryDistrust = flow->mask;
            frame.Reset |= flow->reset;
        }
        frame.Reset |= source.reset;
    }
    frame.IndependentCommands = true;
    frame.OutputArrivalState = pictureState;
    // The first evaluate waits for the epoch to move past the frame the model was made on, and detail reuse numbers
    // frames by it (a step over 1 is a skipped frame). The caller's present count (native::PresentEpoch): each comes
    // after the frame source executed the previous frame's list.
    frame.SubmissionEpoch = epoch;

    DlssNrNative::SetPrecision(Config::Instance()->DlssNrPrecision.value_or_default());
    const auto before = g_nr.successfulDispatches;
    ID3D12Resource* nrColor = color;
    DlssNrConstants conversion {};
    conversion.Width = (unsigned) desc.Width;
    conversion.Height = desc.Height;

    if (pq)
    {
        if (!RecordPqDecode(cmd, color, pictureState, Late::nativeHdr.linear.Get(), conversion))
        {
            Late::Say("Could not convert the HDR10 picture.");
            return false;
        }

        // Dispatch reads the converted colour; its transition out of UAV orders the conversion.
        nrColor = Late::nativeHdr.linear.Get();
        frame.OutputArrivalState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    // A Vulkan game's guides come from images shared across APIs (resting in COMMON); the pass reads them as the D3D12
    // capture's copies, which rest in NON_PIXEL_SHADER_RESOURCE
    if (game)
    {
        if (depth)
            Barrier(cmd, depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // The flow already rests in NON_PIXEL_SHADER_RESOURCE (the producer's guide)
        if (!optical)
            Barrier(cmd, motion, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    g_compose->Dispatch(cmd, nrColor, depth, motion, nrColor, frame, queue);
    const bool ran = g_nr.successfulDispatches > before;

    if (pq && ran && Config::Instance()->DlssNrApplyModel.value_or_default())
        RecordPqEncode(cmd, nrColor, color, pictureState, Late::nativeHdr.encoded.Get(), conversion);

    if (game)
    {
        if (depth)
            Barrier(cmd, depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (!optical)
            Barrier(cmd, motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (ran)
            Late::gameGuidesApplied = game->captureEpoch;
    }

    Late::nativeReset = !ran;
    Late::Say(!Config::Instance()->DlssNrApplyModel.value_or_default() ? "NR changes are hidden." :
        game ? (ran ? (optical ? "Applying NR to the finished picture (Optical F5Low motion)."
                               : "Applying NR to the finished picture.")
                    : "Preparing NR for the finished picture.") :
        ran ? "Applying NR to the finished picture (native input)." : "Preparing NR for the finished picture (native input).");
    if (ran && (++Late::successes == 1 || Late::successes % 300 == 0))
        LOG_INFO("DLSS-NR {}: {} frames, {}x{}", fromVirtualUpscaler ? "on the virtual upscaler's picture" : "native input",
                 Late::successes, desc.Width, desc.Height);
    return ran;
}

void PublishOpticalMotion(ID3D12CommandQueue* queue, ID3D12Resource* picture, ID3D12Resource* motion,
                          ID3D12Resource* mask, uint32_t width, uint32_t height, unsigned long long epoch, bool reset)
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    Late::optical.motion = motion;
    Late::optical.mask = mask;
    Late::optical.present = { queue, picture, epoch, width, height };
    Late::optical.reset = Late::optical.reset || reset;
    Late::optical.fresh = true;
}

void ClearOpticalMotion()
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    Late::optical = Late::OpticalOffer {};
}

bool GameDepthForOpticalMotion(ID3D12CommandQueue* queue, uint32_t width, uint32_t height, OpticalGameDepth& out)
{
    out = OpticalGameDepth {};
    if (!Late::tracking.load() || queue == nullptr) return false;
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    auto* presentQueue = Late::RealQueue(queue);
    const auto epoch = State::Instance().frameCount;
    const Late::Slot* newest = nullptr;
    // Read only, and whether or not the Finished Picture pass has taken the capture yet: under frame generation it
    // usually has by the time the producer runs (NBA 2K27, 2026-11-29: every capture "taken"). The copy stays valid
    // until the game's next upscaler call writes the slot again, on the game's list on this queue, so after the
    // producer's list on the GPU; the caller holds a reference against a re-created copy. Only a capture submitted on
    // this queue (ordered before the producer's list without a wait across queues), and only the newest one: an older
    // capture when the newest is elsewhere would be another frame's depth.
    const uint32_t perGameFrame = Late::PresentsPerGameFrame();
    // The present count moves between a capture and this call by more than the Finished Picture pass's window (2 at one
    // present per game frame in NBA 2K27); a depth a few presents old is still this game frame's or the one before.
    const uint64_t window = 2 * FinishedPresentWindow(perGameFrame) + 2;
    const Late::Slot* newestAny = nullptr;
    for (const auto& slot : Late::slots)
        if (slot.submitted && !slot.expired && !slot.residualOnly &&
            (newestAny == nullptr || slot.serial > newestAny->serial))
            newestAny = &slot;
    const char* reason = newestAny == nullptr                                            ? "no capture"
                         : !newestAny->depth                                             ? "no depth in the call"
                         : newestAny->producerQueue.Get() != presentQueue                ? "captured on another queue"
                         : newestAny->frame.OutputWidth != width ||
                                 newestAny->frame.OutputHeight != height                 ? "another size"
                         : newestAny->frame.SubmissionEpoch > epoch + perGameFrame ||
                                 epoch > newestAny->frame.SubmissionEpoch + window      ? "too old"
                                                                                         : nullptr;
    if (reason == nullptr)
        newest = newestAny;
    static uint64_t misses = 0;
    if (newest == nullptr)
    {
        if (misses++ % 600 == 0)
            LOG_INFO("DLSS-NR finished picture: no game depth for the Optical F5Low flow (present {}, {}x{}, {} presents "
                     "per game frame): {} (capture {}, {}x{})",
                     epoch, width, height, perGameFrame, reason,
                     newestAny != nullptr ? newestAny->frame.SubmissionEpoch : 0,
                     newestAny != nullptr ? newestAny->frame.OutputWidth : 0,
                     newestAny != nullptr ? newestAny->frame.OutputHeight : 0);
        return false;
    }
    misses = 0;
    // The flow's own typeless copy of a depth-stencil depth, when the capture made one
    if (newest->flowDepth && newest->flowDepthView != DXGI_FORMAT_UNKNOWN)
    {
        const auto flowDesc = newest->flowDepth->GetDesc();
        out.depth = newest->flowDepth.Get();
        out.depth->AddRef();
        out.view = newest->flowDepthView;
        out.rect = { (uint32_t) flowDesc.Width, flowDesc.Height, newest->frame.DepthSubrectBaseX,
                     newest->frame.DepthSubrectBaseY, newest->frame.RenderSubrectWidth, newest->frame.RenderSubrectHeight };
        out.reversed = newest->frame.DepthInverted;
        return true;
    }
    // Else the guide clone, typed already (TypedGuideFormat); only the depth formats a compute shader reads as one channel
    const auto desc = newest->depth->GetDesc();
    switch (desc.Format)
    {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        out.view = desc.Format;
        break;
    default:
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            LOG_INFO("DLSS-NR finished picture: the game's depth copy (format {}) cannot be read by the Optical F5Low "
                     "flow; it runs without depth",
                     (int) desc.Format);
        }
        return false;
    }
    }
    out.depth = newest->depth.Get();
    out.depth->AddRef();
    out.rect = { (uint32_t) desc.Width, desc.Height, newest->frame.DepthSubrectBaseX, newest->frame.DepthSubrectBaseY,
                 newest->frame.RenderSubrectWidth, newest->frame.RenderSubrectHeight };
    out.reversed = newest->frame.DepthInverted;
    return true;
}

void NativeInputSkipped()
{
    std::lock_guard<std::recursive_mutex> lock(g_nrMutex);
    Late::nativeReset = true;
    Late::gameGuidesApplied = 0;
}

bool ApplyFinishedGameGuides(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* cmd, ID3D12Resource* color,
                             ID3D12Resource* depth, ID3D12Resource* motion, const FinishedGameFrame& game,
                             DXGI_COLOR_SPACE_TYPE colorSpace, D3D12_RESOURCE_STATES pictureState,
                             unsigned long long epoch, const FinishedGameFlow* flow)
{
    const bool ran = ApplyFinishedPictureInput(queue, cmd, color, depth, motion, nullptr, game.depthInverted, game.reset,
                                               colorSpace, pictureState, epoch, false, &game, flow);
    if (!ran)
        NativeInputSkipped();
    // Only ever our own lists (the producer, the guide runner), reset before they record again
    MarkNrListSingleSubmit(cmd);
    return ran;
}

bool ApplyNativeInput(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* cmd, ID3D12Resource* color,
                      ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* historyDistrust,
                      bool depthReversed, bool reset,
                      DXGI_COLOR_SPACE_TYPE colorSpace, D3D12_RESOURCE_STATES pictureState, unsigned long long epoch)
{
    // Any frame NR did not run on (switched off, refused, still preparing) is a gap its history must not reach across
    const bool ran = ApplyFinishedPictureInput(queue, cmd, color, depth, motion, historyDistrust, depthReversed, reset,
                                               colorSpace, pictureState, epoch, false);
    if (!ran)
        NativeInputSkipped();
    // Only ever our own lists (the producer, the guide runner), reset before they record again
    MarkNrListSingleSubmit(cmd);
    return ran;
}

bool ApplyVirtualUpscalerInput(ID3D12CommandQueue* queue, ID3D12GraphicsCommandList* cmd, ID3D12Resource* color,
                               ID3D12Resource* depth, ID3D12Resource* motion, ID3D12Resource* historyDistrust,
                               bool depthReversed, bool reset, DXGI_COLOR_SPACE_TYPE colorSpace,
                               D3D12_RESOURCE_STATES pictureState, unsigned long long epoch)
{
    const bool ran = ApplyFinishedPictureInput(queue, cmd, color, depth, motion, historyDistrust, depthReversed, reset,
                                               colorSpace, pictureState, epoch, true);
    if (!ran)
        NativeInputSkipped();
    // Only ever our own lists (the producer, the guide runner), reset before they record again
    MarkNrListSingleSubmit(cmd);
    return ran;
}
