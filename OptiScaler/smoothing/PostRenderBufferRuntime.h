#pragma once

#include "Arbitration.h"
#include "BufferLevel.h"
#include "PresentScheduler.h"

#include <Config.h>
#include <State.h>
#include <native/NativeLowLatency.h>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>

// Runtime owner of the post-render buffer. The mechanism is a bounded delay of the game's own Present:
// the finished back buffer is not flipped until the smoothed deadline, so the previous frame stays on
// screen for the hold. No swap chain is owned, no texture is copied and no thread is spawned, which keeps
// the fork's deadlock and GPU-lifetime risks out of the picture. The copy/pool model is a later follow-up.
//
// The present hook calls HoldBeforePresentUs once per game present; the menu reads LastHoldMs/Active.
class PostRenderBufferRuntime
{
  public:
    // Microseconds to wait before the real Present, 0 = present at once.
    uint64_t HoldBeforePresentUs(uint64_t nowUs)
    {
        auto* config = Config::Instance();
        auto& state = State::Instance();

        smoothing::Inputs in;
        in.deJitter = config->DeJitterEnabled.value_or_default();
        in.postRenderBuffer = config->PostRenderBufferEnabled.value_or_default();
        in.vrr = state.SCAllowTearing;
        // activeFgOutput is the output applied at startup, not the live "Active" checkbox: an output can stay
        // selected while FG is off. Only treat FG as running when it is enabled as well.
        in.frameGeneration = config->IsFGEnabled() && state.activeFgOutput != FGOutput::NoFG;
        in.lowLatencyActive = native::lowlatency::Running();

        const auto wantedLevel = smoothing::ClampLevel(config->BufferLevel.value_or_default());
        const float capFps = config->FramerateLimit.value_or_default();
        const double capCadenceMs = capFps > 0.0f ? 1000.0 / capFps : 1000.0 / 60.0;

        std::lock_guard lock(_mutex);

        // The next present happens after our own hold, so feeding the raw timestamp would measure our
        // delay as part of the game's cadence and push the hold up until it hits the hard cap. Feed the
        // time the game actually spent instead, and use the same un-delayed cadence for the budget.
        const double nowMs = static_cast<double>(nowUs) / 1000.0;
        const double gameNowMs = nowMs - _appliedHoldMs;
        _sched.Feed(gameNowMs);
        const double measured = _sched.CadenceMs();
        // Until two presents have been seen there is no measured cadence: the frame is released at once.
        const double cadence = measured > 0.0 ? measured : capCadenceMs;

        // A level whose hold would take most of the frame has no stable point in the delay model. Clamp
        // to the biggest usable level so a hand-edited ini cannot push the game to a crawl (the menu
        // shows the same limit and explains why the other levels are disabled).
        const auto level = smoothing::MaxUsableLevel(cadence);
        if (level != _level || wantedLevel != _wantedLevel)
        {
            smoothing::PresentScheduleParams p;
            p.maxLatencyMs = smoothing::BudgetMs(level, cadence);
            p.window = 8;
            _sched = smoothing::PresentScheduler(p);
            // Re-seed from the same instant after a reset: no cadence is available yet.
            _sched.Feed(gameNowMs);
            _level = level;
            _wantedLevel = wantedLevel;
        }

        in.bufferLatencyMs = smoothing::BudgetMs(level, cadence);
        _usableLevel = level;

        const auto decision = smoothing::Decide(in);
        _mode = decision.mode;
        _warning = decision.warning;
        _holdMs = decision.mode == smoothing::Mode::PostRenderBuffer && measured > 0.0 ? in.bufferLatencyMs : 0.0;

        // Log the first warning and each change, never every frame (the menu keeps it visible meanwhile).
        const std::string text = smoothing::WarningText(decision);
        if (text != _lastLogged)
        {
            _lastLogged = text;
            _logPending = !text.empty();
        }

        if (decision.mode != smoothing::Mode::PostRenderBuffer)
        {
            _sched.Reset();
            _appliedHoldMs = 0.0;
            return 0;
        }

        // No cadence measured yet: an unproven feature must not add latency on guesswork. The hold is
        // applied after this call, so remember it to subtract from the next present's timestamp.
        _appliedHoldMs = _holdMs;
        return static_cast<uint64_t>(_holdMs * 1000.0);
    }

    bool Active() const
    {
        std::lock_guard lock(_mutex);
        return _mode == smoothing::Mode::PostRenderBuffer;
    }

    double LastHoldMs() const
    {
        std::lock_guard lock(_mutex);
        return _holdMs;
    }

    // Biggest level that fits the current cadence; the menu disables the levels above it.
    smoothing::BufferLevel UsableLevel() const
    {
        std::lock_guard lock(_mutex);
        return _usableLevel;
    }

    std::string Warning() const
    {
        std::lock_guard lock(_mutex);
        return smoothing::WarningText({ _mode, _warning, _holdMs });
    }

    // One-shot log hook for the present thread: returns the current warning once after each change.
    std::string PendingWarningLog()
    {
        std::lock_guard lock(_mutex);
        if (!_logPending)
            return {};
        _logPending = false;
        return _lastLogged;
    }

  private:
    mutable std::mutex _mutex;
    smoothing::PresentScheduler _sched;
    smoothing::BufferLevel _level = smoothing::BufferLevel::Low;
    smoothing::BufferLevel _wantedLevel = smoothing::BufferLevel::Low;
    smoothing::BufferLevel _usableLevel = smoothing::BufferLevel::Low;
    smoothing::Mode _mode = smoothing::Mode::None;
    smoothing::Warning _warning = smoothing::Warning::None;
    double _holdMs = 0.0;
    double _appliedHoldMs = 0.0;
    std::string _lastLogged;
    bool _logPending = false;
};

// One instance for the present hook and the menu.
inline PostRenderBufferRuntime& PostRenderBuffer()
{
    static PostRenderBufferRuntime runtime;
    return runtime;
}