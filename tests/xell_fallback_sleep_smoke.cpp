// Where XeLL sleeps for a game that sends markers but never calls Sleep (XellFallbackSleep.h).
#include <low_latency/low_latency_tech/XellFallbackSleep.h>

#include <cstdio>

using native::lowlatency::XellFallbackSleep;

static int g_failed = 0;

static void Check(bool ok, const char* what)
{
    if (!ok)
    {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

struct Count
{
    int atInput = 0;
    int atSim = 0;
};

// Runs frames [first, last]. `inputFirst`: input marked before the simulation start, else inside it.
static Count Run(XellFallbackSleep& rule, uint64_t first, uint64_t last, bool inputFirst, uint32_t inputThread = 1,
                 bool gameSleeps = false)
{
    Count count;

    for (uint64_t id = first; id <= last; ++id)
    {
        if (gameSleeps)
            rule.OnSleep(rule.SimulationId() + 1);

        int slept = 0;

        if (inputFirst && rule.OnInputSample(id, inputThread))
            ++slept, ++count.atInput;

        if (rule.OnSimulationStart(id, 1))
            ++slept, ++count.atSim;

        if (!inputFirst && rule.OnInputSample(id, inputThread))
            ++slept, ++count.atInput;

        Check(slept <= 1, "never two sleeps for one frame");
    }

    return count;
}

int main()
{
    {
        XellFallbackSleep rule;
        auto c = Run(rule, 1, 10, true);
        Check(c.atInput == 0 && c.atSim == 0, "no marker sleeps in the first ten frames");
        c = Run(rule, 11, 110, true);
        Check(c.atInput == 100 && c.atSim == 0, "input before the simulation: sleeps at the input, every frame");
    }
    {
        XellFallbackSleep rule;
        const auto c = Run(rule, 1000, 1099, true);
        Check(c.atSim == 3 && c.atInput == 97, "the order is learned for three frames, sleeping at the start");
    }
    {
        XellFallbackSleep rule;
        const auto c = Run(rule, 100, 199, false);
        Check(c.atInput == 0 && c.atSim == 100, "input inside the simulation: sleeps at the start, as before");
    }
    {
        XellFallbackSleep rule;
        const auto c = Run(rule, 100, 199, true, 2);
        Check(c.atInput == 0 && c.atSim == 100, "input on another thread: sleeps at the start");
    }
    {
        XellFallbackSleep rule;
        int slept = 0;
        for (uint64_t id = 100; id < 200; ++id)
            slept += rule.OnSimulationStart(id, 1);
        Check(slept == 100, "no input markers: sleeps at the start");
    }
    {
        // Sleep is first called once a simulation start gave its id, as in XeLL::sleep
        XellFallbackSleep rule;
        Run(rule, 100, 100, true);
        auto c = Run(rule, 101, 200, true, 1, true);
        Check(c.atInput == 0 && c.atSim == 0, "a game that sleeps itself: no marker sleeps");
        c = Run(rule, 201, 300, true);
        Check(c.atInput == 90 && c.atSim == 0, "Reflex turned off in the game: marker sleeps after ten frames");
        c = Run(rule, 301, 400, true, 1, true);
        Check(c.atInput == 0 && c.atSim == 0, "and back on: none");
    }
    {
        XellFallbackSleep rule;
        Run(rule, 100, 199, true);
        Check(rule.OnSimulationStart(200, 1), "a frame without its input marker sleeps at the start");
        Check(!rule.OnInputSample(201, 1) && rule.OnSimulationStart(201, 1), "and the order is learned again");
    }
    {
        XellFallbackSleep rule;
        Run(rule, 5000, 5099, true);
        const auto c = Run(rule, 100, 199, true);
        Check(c.atInput + c.atSim == 100, "frame ids that start over still get one sleep each");
    }

    if (g_failed == 0)
        std::printf("xell_fallback_sleep_smoke: OK\n");

    return g_failed == 0 ? 0 : 1;
}
