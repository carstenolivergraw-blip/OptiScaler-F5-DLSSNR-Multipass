# PR0 report — FPS smoothing scaffolding

Report for the later PR description. Written after the work was committed and pushed; it is **not** part of
the commit `9388d3f6` and is left untracked on purpose, so it can be included in the final PR or dropped.

## Identity

| Item | Value |
|---|---|
| Branch | `feat/scaffolding-fps-smoothness` |
| Base | `origin/release/0.1.41` (fetched and updated at branch creation: `d21a5211`) |
| Commit | `9388d3f6` — `FPS smoothing scaffolding: pure policies, config keys and host tests (no runtime behavior)` |
| Pushed to | `myfork` (`github.com/dacampsss/OptiScaler-F5-DLSSNR-Multipass`) with `-u`, no force |
| PR opened | No (neither to `myfork` nor to `origin`) |
| Working tree | Clean after the commit |
| Diff | 13 files, 872 insertions, 0 deletions |

## Goal

First of three PRs for two independent cadence options inspired by NVIDIA's old SILK Smoothness:

- **DeJitter** — smooth the interval the FPS limiter waits, at no extra latency.
- **Post-render buffer** — hold the finished picture briefly and present it on a smoothed cadence, at the cost of latency.

PR0 is the **scaffolding only**: pure policy modules, config keys with no-op defaults, warning strings as data,
and host tests. **No runtime behavior changes**: no hooks, no menu controls, no overlay/log output, no GPU
resources, no queues, fences, threads or swapchain calls. A game runs exactly as before.

## What was added

New header-only modules (no `.cpp`, so `OptiScaler.vcxproj` / `.filters` are untouched):

| File | Contents |
|---|---|
| `OptiScaler/low_latency/low_latency_tech/dejitter_interval.h` | `lowlatency::DeJitterInterval`: median of the last N game-frame intervals, blend with the previous target, one long hitch resets the window, hard bounds plus an optional cap-derived clamp, hysteresis before publishing. Pure: caller feeds timestamps and reads back microseconds. |
| `OptiScaler/smoothing/PresentScheduler.h` | `smoothing::PresentScheduler`: median cadence of game presents, `DeadlineMs()`, `Expired()` and `Decide()`. A frame is never held past `maxLatencyMs`; with no cadence measured the frame is released at once. Pure: no swapchain, queue or thread. |
| `OptiScaler/smoothing/Arbitration.h` | `smoothing::Decide(Inputs)` plus `WarningText()`: one cadence authority per frame. The buffer wins over DeJitter; frame generation and VRR switch the buffer off; DeJitter is inert while the cap is not ours. Carries the exact plain-English warning and the estimated added latency with the decision. |
| `OptiScaler/smoothing/SmoothingConfig.h` | Shared bounds and clamp helpers for every new ini value, including a NaN guard for the float latency value. Used by the ini read/write and available to the menu later. |

New host tests, registered in `tests/host_tests.txt`:

| Test | Covers |
|---|---|
| `dejitter_interval_smoke` | Steady cadence passes through; alternating jitter is narrowed; a single hitch resets the window; cap clamp; invalid/out-of-order timestamps; `Reset()`. |
| `post_render_schedule_smoke` | Deadlines never exceed the budget; a slow game frame is not held for its whole length; no cadence or zero budget releases at once; `Reset()`; out-of-order samples. |
| `smoothing_arbitration_smoke` | All flag combinations, which mode wins, and the **exact warning text** so a warning cannot disappear silently. |
| `smoothing_config_clamp_smoke` | Bounds and NaN handling for every ini value. |

Modified existing files:

- `OptiScaler/Config.h` — seven keys, all defaulted to no-op:
  `[Framerate] DeJitter=false`, `DeJitterStrength=1`, `DeJitterMaxDeltaUs=500`;
  `[Smoothing] PostRenderBuffer=false`, `BufferDepth=1`, `BufferMaxLatencyMs=8.0`, `BufferCadenceSource=1`.
- `OptiScaler/Config.cpp` — reads clamp at the point of read; writes use the same helper. Round-trip is lossless.
- `OptiScaler.ini` — key comments including the Reflex/low-latency warning, VRR and frame-generation notes.
- `Config.md` — new section "Smoothing settings (config keys, not active yet)".
- `tests/host_tests.txt` — four new test entries.

## Design decisions worth carrying into the final PR

1. Header-only policies keep the logic host-testable and keep this PR out of the build files.
2. Every new value is clamped at **every** read and write, not only in a menu slider (rule 7 in `AGENTS.md`).
3. Defaults change nothing for existing players; `value_for_config()` returns `auto` when a key is at its default.
4. Warning text lives in the arbitration module as data, and the test asserts it. The menu/overlay/log of PR1/PR2
   will render that same text instead of making their own decision.
5. Text is plain English per `AGENTS.md` rule 15.
6. API parity: none at runtime in this PR. The policies are shared headers and will be used by all paths later.
7. DeJitter is API-agnostic (one sample per game frame at `InputCommon::update`, `PresentSite::Dxgi`/`Vulkan`).
   The post-render buffer is planned D3D12-first; Vulkan native is an explicit follow-up (compute present queues,
   fixed swapchain image usage, low-latency2) rather than a promise in this PR.
8. Not reverse-engineered from vendor binaries; based on the published SILK description only.

## Verification performed

| Check | Command | Result |
|---|---|---|
| Formatting | `python tools/format_check.py --base origin/release/0.1.41` | `Changed lines are formatted.` |
| New host tests | `tools/run_host_tests.ps1 -Only @(4 new names)` | `Passed: 4` |
| Related existing tests | `-Only nr_profiles_smoke menu_pages_smoke ll_output_rule_smoke present_rate_meter_smoke f5low_fps_log_smoke` | `Passed: 5` |
| All tests in chunks | `run_host_tests.ps1 -Only` in 15-test batches | All batches passed |
| Suspicious batch | Its 15 tests run one by one | All passed |
| Full suite, single run | `run_host_tests.ps1 -OutDir ...host_tests_full3` | Timed out after 600 s with 80 test logs written and no failing test line. Earlier one-shot attempts hit a transient PowerShell `Start-Process` "access denied" when launching a freshly compiled test exe; individual runs of those same tests passed. This is an environment flake, not a test failure. |
| Full DLL build | `MSBuild OptiScaler.sln /p:Configuration=Release /p:Platform=x64 /m /v:minimal` (MSBuild 18.10.1) | Succeeded; `x64/Release/a/OptiScaler.dll` produced. All warnings came from pre-existing files (C4267, C4250, C4244, LNK4098); none from the new headers or `Config`. |
| In-game sanity check | Red Dead Redemption 2, DX12, with Image Scaling, frame generation and the FPS limiter enabled at the same time | Worked normally. This was a sanity check of the unchanged game path, **not** a test of the two smoothing options: neither DeJitter nor the post-render buffer has any runtime code in this PR. GPU/driver/hardware were not recorded. |

The in-game run is a regression sanity check only. DeJitter and the post-render buffer do not exist at runtime
in this PR, so no smoothing behavior, latency or frametime claim can be made from it. The PR description should
say that the game check was a sanity check, and that the smoothing options themselves were **not game-run**.

## Draft text for the final PR description

> **Summary**
> Add the scaffolding for two optional cadence-smoothing modes: a DeJitter policy for the FPS limiter and a
> post-render buffer. This PR only adds pure, host-tested policy headers, the ini keys with no-op defaults,
> the warning text as data, and documentation. There is no runtime behavior change: no hooks, no menu controls,
> no GPU work, no new threads or queues.
>
> **Why split it**
> The policy can be tested exhaustively without a game; the GPU/present-ownership work of the buffer belongs
> in a separate, later PR where lifetime and deadlock risks can be reviewed on their own.
>
> **How tested**
> - `python tools/format_check.py --base origin/release/0.1.41` — clean.
> - `tools/run_host_tests.ps1` — the four new tests pass; all existing host tests pass when run in batches
>   (a one-shot run is slower than 10 minutes on this machine and hit a transient `Start-Process` access
>   error once; the same tests pass individually).
> - Full Release x64 build succeeds; no new compiler warnings.
> - Red Dead Redemption 2 (DX12) was opened as a sanity check with Image Scaling, frame generation and the
>   FPS limiter enabled together; it behaved normally. This checks the unchanged game path only: the two
>   smoothing options have no runtime code here, so they were **not game-run**.
>
> **APIs this touches**
> None at runtime. The new headers are shared pure policy code; no D3D12/D3D11/Vulkan/dxvk path is changed.
>
> **Follow-ups**
> PR1 wires DeJitter to the limiter, the Framerate menu page, the overlay badge and the one-shot log.
> PR2 adds the D3D12-only experimental post-render buffer; Vulkan native is a later follow-up.

## Follow-up reminders for PR1 / PR2

- Wire `lowlatency::DeJitterInterval` at `InputCommon::update` and feed `SleepMode::minimum_interval_us`
  only while OptiScaler owns the cap (`lloutput::Tech::FrameCap`).
- Render the arbitration warning in `MenuCommon::RenderFramerateSettings`, next to the FPS Limit, and in the
  FPS overlay beside the Reflex timings; log once on a mode transition, not per frame.
- For the buffer, copy the **final** composed frame, after `MenuOverlayDx::Present` and
  `SdrToHdr::RunPendingDx11Pass` in `LocalPresent` (`wrapped_swapchain.cpp:747-753`).
- Keep the buffer off with frame generation and VRR; generated frames are presents too, and there is one
  frame id per game frame.
- Add `Features.md` / `Changelog.md` entries in PR1 and PR2, when the features actually do something.
- PR2 config uses `BufferLevel` (Low/Medium/High/Ultra) with a budget in **fractions/multiples of the measured
  cadence**, not fixed milliseconds: Low ≈ 0.125 frame, Medium ≈ 0.5, High = 1, Ultra = 2, hard-capped at 50 ms.
  `BufferDepth` / `BufferMaxLatencyMs` from this PR are legacy-only input keys. See the plan.
- Full plan (in Portuguese): `C:\Users\daxxx\.opencode\plan\silk-like-dejitter-post-render-buffer.md`.
