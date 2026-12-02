#pragma once

#include <algorithm>
#include <cstdint>

// The post-render buffer's strength, as the player picks it: a level, not a raw millisecond count.
// The budget is a multiple of the measured frame cadence, so "one frame" means the same hold at 60 and
// at 240 Hz. A hard ceiling keeps a very low refresh from turning into an unbounded wait.
namespace smoothing
{
enum class BufferLevel : uint8_t
{
    Low = 0,
    Medium = 1,
    High = 2,
    Ultra = 3
};

struct BufferLevelInfo
{
    int depth;         // frames the queue may hold (kept for the copy model; the delay model holds one)
    double budgetFrames; // hold budget in frames of the measured cadence
};

constexpr BufferLevelInfo LevelInfo(BufferLevel level)
{
    switch (level)
    {
    case BufferLevel::Low:
        return { 1, 0.125 };
    case BufferLevel::Medium:
        return { 1, 0.5 };
    case BufferLevel::High:
        return { 2, 1.0 };
    case BufferLevel::Ultra:
    default:
        return { 3, 2.0 };
    }
}

inline constexpr int kLevelMin = 0;
inline constexpr int kLevelMax = 3;
inline constexpr double kHardCapMs = 50.0;

constexpr BufferLevel ClampLevel(int value)
{
    return static_cast<BufferLevel>(std::clamp(value, kLevelMin, kLevelMax));
}

// The hold budget in milliseconds for a level at a cadence (ms per frame), never above the hard cap.
inline double BudgetMs(BufferLevel level, double cadenceMs)
{
    const double frames = LevelInfo(level).budgetFrames;
    const double raw = frames * cadenceMs;
    return std::clamp(raw, 0.0, kHardCapMs);
}

// With the delay-based model the hold is paid inside the frame budget, so a hold that takes most of the
// period leaves no room for the game and feeds back into the measured cadence (k >= 1 has no stable point).
// A level is only usable when its hold fits inside the frame period with room for the game to render.
// Returns 0.75 (three quarters of the period) when nothing is known yet: that is the same margin used by
// the runtime guard and keeps the menu and the runtime from disagreeing.
inline constexpr double kHoldBudgetFraction = 0.75;

constexpr bool LevelFits(BufferLevel level, double frameMs)
{
    if (!(frameMs > 0.0))
        return false;

    // The hold must be below both the frame-budget margin and the hard cap; at the cap the level is useless.
    return LevelInfo(level).budgetFrames <= kHoldBudgetFraction && BudgetMs(level, frameMs) < kHardCapMs;
}

constexpr BufferLevel MaxUsableLevel(double frameMs)
{
    for (int i = kLevelMax; i >= kLevelMin; --i)
    {
        const auto level = static_cast<BufferLevel>(i);
        if (LevelFits(level, frameMs))
            return level;
    }
    return BufferLevel::Low;
}

// Legacy fallback: the PR0 keys (depth + a millisecond ceiling) map to the nearest level.
inline BufferLevel LevelFromLegacy(int depth, float maxLatencyMs)
{
    if (depth >= 3 || maxLatencyMs >= 33.0f)
        return BufferLevel::Ultra;
    if (depth >= 2 || maxLatencyMs >= 16.0f)
        return BufferLevel::High;
    if (maxLatencyMs >= 6.0f)
        return BufferLevel::Medium;
    return BufferLevel::Low;
}
} // namespace smoothing