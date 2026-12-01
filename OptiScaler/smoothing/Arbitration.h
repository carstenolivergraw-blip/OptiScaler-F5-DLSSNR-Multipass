#pragma once

#include <algorithm>
#include <cstdint>
#include <format>
#include <string>

// One cadence authority per frame. Both options have their own ini key, but the post-render buffer wins
// over DeJitter so they cannot add latency twice; frame generation and VRR switch the buffer off.
// The warning travels with the decision so the menu, the overlay and the log cannot disagree.
namespace smoothing
{
enum class Mode : uint8_t { None, DeJitter, PostRenderBuffer };

enum class Warning : uint8_t
{
    None,
    BufferDisabledWithFrameGen,
    BufferDisabledWithVrr,
    BufferCancelsLowLatency,
    BufferAddsLatency,
    DeJitterInactiveReflexCap,
    DeJitterChangesPacing,
    SmoothingDisabledWithVrr
};

struct Inputs
{
    bool deJitter = false;
    bool postRenderBuffer = false;
    bool vrr = false;
    bool frameGeneration = false;
    bool capIsOurs = false;
    bool lowLatencyActive = false; // Reflex, XeLL, Anti-Lag 2 or LatencyFlex
    double bufferLatencyMs = 8.0;
};

struct Decision
{
    Mode mode = Mode::None;
    Warning warning = Warning::None;
    double addedLatencyMs = 0.0;
};

constexpr Decision Decide(const Inputs& in)
{
    const double budget = in.bufferLatencyMs != in.bufferLatencyMs
                              ? 8.0
                              : std::clamp(in.bufferLatencyMs, 0.0, 33.3);

    if (in.postRenderBuffer)
    {
        if (in.frameGeneration)
            return { Mode::None, Warning::BufferDisabledWithFrameGen, 0.0 };

        if (in.vrr)
            return { Mode::None, Warning::BufferDisabledWithVrr, 0.0 };

        return { Mode::PostRenderBuffer,
                 in.lowLatencyActive ? Warning::BufferCancelsLowLatency : Warning::BufferAddsLatency,
                 budget };
    }

    if (in.deJitter)
    {
        if (in.vrr)
            return { Mode::None, Warning::SmoothingDisabledWithVrr, 0.0 };

        if (!in.capIsOurs)
            return { Mode::None, Warning::DeJitterInactiveReflexCap, 0.0 };

        return { Mode::DeJitter, in.lowLatencyActive ? Warning::DeJitterChangesPacing : Warning::None, 0.0 };
    }

    return { Mode::None, Warning::None, 0.0 };
}

// Plain English for the menu, the overlay and the one-shot log line.
inline std::string WarningText(const Decision& decision)
{
    switch (decision.warning)
    {
    case Warning::BufferDisabledWithFrameGen:
        return "Post-render buffer is disabled with frame generation.";
    case Warning::BufferDisabledWithVrr:
    case Warning::SmoothingDisabledWithVrr:
        return "Turn off VRR / Adaptive Sync: smoothing fights variable refresh and adds lag.";
    case Warning::BufferCancelsLowLatency:
        return std::format("Post-render buffer adds up to {:.1f} ms and cancels Reflex/XeLL/Anti-Lag latency "
                           "reduction. Turn it off for competitive play.",
                           decision.addedLatencyMs);
    case Warning::BufferAddsLatency:
        return std::format("Buffer active: +{:.1f} ms of added latency.", decision.addedLatencyMs);
    case Warning::DeJitterInactiveReflexCap:
        return "DeJitter is inactive while Reflex controls the FPS cap.";
    case Warning::DeJitterChangesPacing:
        return "DeJitter changes the pacing Reflex expects. Turn it off for competitive play if input feel changes.";
    case Warning::None:
    default:
        return {};
    }
}
} // namespace smoothing
