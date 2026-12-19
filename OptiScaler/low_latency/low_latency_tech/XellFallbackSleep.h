#pragma once

// Where XeLL sleeps for a game that sends frame markers but never calls Sleep (Red Dead Redemption 2 with Reflex off
// in its menu and Force Reflex = Force Enable). A sleep in the SIMULATION_START marker is too late for a game that
// marks its input first: the wait then makes the input older, and without a cap XeLL hardly waits at all (measured:
// 44-46 ms to Present against 29 ms with the game's own sleep, same cap). For such a game the sleep runs in the
// frame's INPUT_SAMPLE marker, the place the game's own Sleep has with Reflex on. Every other game keeps
// SIMULATION_START.

#include <cstdint>

namespace native::lowlatency
{
class XellFallbackSleep
{
  public:
    // Frames without a Sleep of the input before the markers do the sleeping
    static constexpr uint64_t kFramesWithoutSleep = 10;
    // Frames in a row with the input marked before the simulation start, on its thread, before the sleep moves there
    static constexpr uint32_t kOrderedFrames = 3;

    // The input slept for this frame id
    void OnSleep(uint64_t id) { _sleepId = id; }

    // The frame's INPUT_SAMPLE, before it goes to XeLL: true = sleep for this id now
    bool OnInputSample(uint64_t id, uint32_t thread)
    {
        _inputId = id;
        _inputThread = thread;

        // Inside or after its frame's simulation, on another thread, or an order not seen often enough: not here
        if (!Needed(id) || id <= _simId || thread != _simThread || _ordered < kOrderedFrames || _sleptId == id)
            return false;

        _sleptId = id;
        return true;
    }

    // The frame's SIMULATION_START, before it goes to XeLL: true = sleep for this id now
    bool OnSimulationStart(uint64_t id, uint32_t thread)
    {
        const bool ordered = _inputId == id && _inputThread == thread;
        _ordered = !ordered ? 0 : _ordered < kOrderedFrames ? _ordered + 1 : _ordered;
        _simId = id;
        _simThread = thread;

        if (!Needed(id) || _sleptId == id)
            return false;

        _sleptId = id;
        return true;
    }

    uint64_t SimulationId() const { return _simId; }

  private:
    bool Needed(uint64_t id) const { return _sleepId + kFramesWithoutSleep < id; }

    uint64_t _sleepId = 0; // the last id the input slept for
    uint64_t _simId = 0;
    uint64_t _inputId = 0;
    uint64_t _sleptId = 0; // the last id a marker slept for
    uint32_t _simThread = 0;
    uint32_t _inputThread = 0;
    uint32_t _ordered = 0;
};
} // namespace native::lowlatency
