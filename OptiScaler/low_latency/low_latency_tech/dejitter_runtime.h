#pragma once

#include "dejitter_interval.h"
#include "smoothing/Arbitration.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

// Runtime owner of the DeJitter interval. The pure policy lives in dejitter_interval.h; this is the only
// place that reads config, arbitrates against low latency / VRR and hands the interval to the limiter.
// InputCommon::update calls OnGameFrame once per game frame on one thread; readers (the menu) may come
// from any thread, hence the mutex around the policy.
class DeJitterRuntime
{
  public:
    struct FrameInputs
    {
        bool enabled = false;
        int strength = 1;
        uint32_t maxDeltaUs = 500;
        float capFps = 0.0f;
        bool capIsOurs = false;
        bool lowLatencyActive = false;
        bool postRenderBuffer = false;
    };

    // One call per game frame, with the game's own frame time from FrameLimit (not a wall clock and not a
    // time already limited). Returns the interval the limiter should wait, in microseconds; 0 = nominal.
    uint32_t OnGameFrameTime(uint32_t frameUs, const FrameInputs& in)
    {
        if (frameUs != 0)
            _gameClockUs += frameUs;
        return OnGameFrame(_gameClockUs, in);
    }

  private:
    uint64_t _gameClockUs = 0;

  public:
    // Timestamp-based feed, kept for the host tests that exercise the pure cadence path.
    uint32_t OnGameFrame(uint64_t nowUs, const FrameInputs& in)
    {
        smoothing::Inputs arbIn;
        arbIn.deJitter = in.enabled;
        arbIn.postRenderBuffer = in.postRenderBuffer;
        arbIn.capIsOurs = in.capIsOurs && in.capFps > 0.0f;
        arbIn.lowLatencyActive = in.lowLatencyActive;
        const auto decision = smoothing::Decide(arbIn);

        lowlatency::DeJitterParams p;
        p.window = WindowForStrength(in.strength);
        p.maxDeltaUs = in.maxDeltaUs;
        p.nominalUs = in.capFps > 0.0f ? static_cast<uint32_t>(1000000.0f / in.capFps + 0.5f) : 0;

        std::lock_guard lock(_mutex);
        const bool keyChanged = decision.mode != _mode || p.window != _window || p.nominalUs != _nominalUs;
        if (keyChanged)
        {
            _policy = lowlatency::DeJitterInterval(p);
            _window = p.window;
            _nominalUs = p.nominalUs;
        }

        _mode = decision.mode;
        _warning = decision.warning;

        if (decision.mode != smoothing::Mode::DeJitter)
        {
            _interval.store(0, std::memory_order_relaxed);
            return 0;
        }

        _policy.Feed(nowUs);
        const uint32_t interval = _policy.IntervalUs();
        _interval.store(interval, std::memory_order_relaxed);
        return interval;
    }

    // A cap or API change invalidates the measured cadence. Any thread.
    void Reset()
    {
        std::lock_guard lock(_mutex);
        _policy.Reset();
        _interval.store(0, std::memory_order_relaxed);
    }

    uint32_t IntervalUs() const { return _interval.load(std::memory_order_relaxed); }

    bool Active() const
    {
        std::lock_guard lock(_mutex);
        return _mode == smoothing::Mode::DeJitter;
    }

    std::string Warning() const
    {
        std::lock_guard lock(_mutex);
        return smoothing::WarningText({ _mode, _warning, 0.0 });
    }

    static uint32_t WindowForStrength(int strength)
    {
        switch (strength)
        {
        case 3:
            return 32;
        case 2:
            return 16;
        default:
            return 8;
        }
    }

  private:
    mutable std::mutex _mutex;
    lowlatency::DeJitterInterval _policy;
    uint32_t _window = 0;
    uint32_t _nominalUs = 0;
    smoothing::Mode _mode = smoothing::Mode::None;
    smoothing::Warning _warning = smoothing::Warning::None;
    std::atomic<uint32_t> _interval { 0 };
};
