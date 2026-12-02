# Agent Report — FPS Smoothing Feature (PR0 → PR2)

**Repo:** `OptiScaler-F5-DLSSNR-Multipass` · **Branch:** `feat/scaffolding-fps-smoothness` · **Date:** December 1, 2026

This is a process report: which models worked on the feature, in what order, and what each of them delivered. The sequence below was provided by the user; the commits and timestamps come from the real Git history.

## 1. Model sequence

| # | Model | Duration / reason | Outcome |
|---|---|---|---|
| 1 | **Hy4 Flash** (first pass) | **Stayed for a long time** — handled most of the early work | PR0 + PR1 and the PR1 corrections |
| 2 | **Step 5 Preview** | Swapped in **briefly**, then dropped because the user found it slow | Short stint, no commit attributed to it |
| 3 | **ERNIE 5.5 Flash Preview** | Took over at the **"Interval"** issue | Fixed `Interval: 0 us`; started PR2 and hit the context limit |
| 4 | **qwen3.8 27b** | Activated after ERNIE hit its limit | Continued PR2, also failed to finish it |
| 5 | **Hy4 Flash** (second pass) | Activated after qwen hit its limit | **Finished and validated PR2** |

## 2. Timeline with real commits

| Commit | Date / time (BRT) | Phase | Model |
|---|---|---|---|
| `9388d3f6` | 2026-12-01 03:23 | PR0 — scaffolding (pure headers, ini keys, tests) | Hy4 Flash (first pass) |
| `c805be0c` | 2026-12-01 04:09 | PR1 — DeJitter (runtime, menu, overlay, docs) | Hy4 Flash (first pass) |
| `230a9184` | 2026-12-01 04:14 | PR1 — VRR as a warning + slider | Hy4 Flash (first pass) |
| — | 2026-12-01, ~04:14–05:09 | Brief swap, dropped for slowness | Step 5 Preview |
| `94382a06` | 2026-12-01 05:09 | Interval fix (ns→µs) + test | ERNIE 5.5 Flash Preview |
| — | 2026-12-01 (no commit) | PR2 started (files created, context limit) | ERNIE 5.5 Flash Preview |
| — | 2026-12-01 (no commit) | PR2 continued (context limit) | qwen3.8 27b |
| `620c35e0` | 2026-12-01 15:02 | PR2 finished + validated | Hy4 Flash (second pass) |
| `ddc83b07` | 2026-12-01 15:33 | Docs: agent report and plan added to Git | Hy4 Flash (second pass) |
| `dc9c9c66` | 2026-12-01 15:36 | Docs: report translated to English, plan renamed to PR0 | Hy4 Flash (second pass) |
| `b236edca` | 2026-12-01 15:42 | Docs: report refreshed with the tracked plan and pushed commits | Hy4 Flash (second pass) |
| `c78b49f6` | 2026-12-01 18:44 | Menu: one help marker, checkbox relabeled "Enabled" | Hy4 Flash (second pass) |
| `c443c139` | 2026-12-01 18:44 | Docs: menu fix recorded in the agent report | Hy4 Flash (second pass) |
| `9e075f84` | 2026-12-02 02:22 | Buffer: FG filter uses the live enabled state, not the startup output | Hy4 Flash (second pass) |
| `dc9273b0` | 2026-12-02 02:44 | Buffer: hold stays inside the frame budget, unusable levels disabled | Hy4 Flash (second pass) |
| `cca1ec6f` | 2026-12-02 03:02 | Buffer: High/Ultra allowed again, with a persistent FPS warning | Hy4 Flash (second pass) |
| `4abc652d` | 2026-12-02 03:11 | Buffer: fix the cadence feedback (cumulative hold, not the last one) | Hy4 Flash (second pass) |
| `8a29af45` | 2026-12-02 03:41 | Style: clang-format 20 from the target release branch | Hy4 Flash (second pass) |
| `b1507ddd` | 2026-12-02 03:52 | Merge `origin/release/0.1.41` (fixes PR #416 merge conflict) | Hy4 Flash (second pass) |

## 3. What each model delivered

### Hy4 Flash (first pass) — long stint, foundation of the feature

- Analyzed SILK: only cadence prediction can be reproduced, not animation prediction (the game does not expose its animation state). The original NVIDIA feature was removed around driver 445.87.
- Wrote the master plan on disk (`C:\Users\daxxx\.opencode\plan\silk-like-dejitter-post-render-buffer.md`) with arbitration, per-API compatibility, and the PR0/PR1/PR2 split.
- PR0: 4 pure headers (`dejitter_interval.h`, `SmoothingConfig.h`, `PresentScheduler.h`, `Arbitration.h`), 7 no-op ini keys, host tests, and docs. Kept PR0 header-only so `vcxproj`/`filters` did not need changes.
- PR1: the DeJitter runtime, the feed in `InputCommon::update`, the application in `shaped_sleep_mode`, the "Smoothing" menu section, the overlay badge, and docs.
- Follow-up correction: VRR changed from a block to a warning, and the broken `ImGui::Combo` replaced with a `SliderInt`.
- Stayed from the start until just before the Interval issue.

### Step 5 Preview — brief swap

- Replaced Hy4 Flash, but was dropped quickly because the user found it slow.
- No commit is attributed to this stint; the early commits remain the work of Hy4 Flash.

### ERNIE 5.5 Flash Preview — the "Interval"

- Investigated `Interval: 0 us` in the menu: the log proved DeJitter was active (VRR warning + 80 fps cap), but the published number stayed at zero.
- Root cause: `Util::GetTimestamp()` is a **nanosecond** wall clock, but the policy works in **microseconds**. The raw frame delta arrived as ~12,500,000, always above the stall limit, so the window was cleared every frame and `_publishedUs` never left 0.
- Fixed it with `/ 1000`, added the "ns clock / 1000" test that mirrors the caller, ran the build, and committed `94382a06`. The user confirmed: *"great, it's working"*, and authorized the push.
- Started PR2 (buffer levels, runtime, present hook) and hit the context limit.

### qwen3.8 27b — PR2 continued

- Resumed the PR2 files: `BufferLevel.h`, `PostRenderBufferRuntime.h`, `Config.h/.cpp`, `wrapped_swapchain.cpp`, `menu_common.cpp`, `Arbitration.h`, `buffer_level_smoke.cpp`.
- Chose to hold the frame by delaying the Present flip, with no pool, thread, or swapchain ownership — avoiding the deadlock/GPU-lifetime class of bugs this fork has already hit.
- Also hit the context limit before validating, which led to the user's repeated requests to finish the work.

### Hy4 Flash (second pass) — finishing PR2

- Rebuilt the state from the checkpoint and `AGENTS.md`, without losing any fork rule.
- Found the **same unit bug** in the present hook: `Util::GetTimestamp()` (ns) was passed to `HoldBeforePresentUs` (µs), silently reducing the hold to zero.
- Fixed compile errors that the host tests did not catch: a `BufferLevel` enum passed where `CustomOptional<int>` expects `std::optional<int>`/`int`, and `smoothing::PostRenderBuffer()` called with the wrong namespace (the function is global).
- Aligned the clamps from 33.3 ms (inherited from PR0) to **50 ms** in `Arbitration.h` and `PresentScheduler.h`, updating the test that asserted the old value.
- Changed the hold calculation to `BudgetMs(level, measured cadence)`: previously `DeadlineMs` capped the wait at one cadence, so High and Ultra had the same hold.
- Completed the overlay badge, the one-shot warning log (`PendingWarningLog()`), the `buffer_level_smoke` entry in `host_tests.txt`, and updates to `Config.md`, `Features.md`, and `Changelog.md`.
- Validation: 4 host tests ✓, format check ✓, incremental build with `/m:10` ✓ (`BUILD_EXIT=0`; only pre-existing C4250/LNK4098 warnings). Commit `620c35e0`.
- User feedback: the Framerate page showed two help markers (`(?)`) for the post-render buffer. Merged both tooltip texts into a single `SeparatorWithHelpMarker`, removed the second `ShowHelpMarker`, and relabeled the checkbox from "Post-render buffer" to "Enabled". Incremental build with `/m:10` passed again (`BUILD_EXIT=0`). Commit `c78b49f6`.
- User feedback: with an FG Output selected but the FG "Active" checkbox off, the buffer still announced "disabled with frame generation" and was actually disabled. Root cause: both call sites used `state.activeFgOutput != FGOutput::NoFG`, but that field is the output applied at startup from `Config::FGOutput`, independent of `FGEnabled`. Changed both to `Config::IsFGEnabled() && state.activeFgOutput != FGOutput::NoFG`, so the live checkbox (and follow-game logic) decides. 3 host tests ✓, incremental build `/m:10` ✓ (`BUILD_EXIT=0`). Commit `9e075f84`.
- User game test: Low and Medium worked well, but High and Ultra saturated at the 50 ms cap and dropped a 60 fps capped RDR2 session to 18 fps. Root cause: the next present happened after our own hold, so feeding the raw timestamp measured our delay as game cadence; with `k >= 1` the equation `T = base + k·T` has no stable point and the hold ran away to the cap. Fixed by subtracting the previously applied hold from the timestamp fed to the scheduler (commit `dc9273b0`), which stops the runaway.
- Follow-up to `dc9273b0`: the level guard added there was too pessimistic — it disabled High/Ultra at every cap, even when the player unlocked FPS or raised the limit, and the user confirmed Medium actually keeps 60 fps (the limiter absorbs the hold while it fits in the slack). Reverted `LevelFits`/`MaxUsableLevel`, the runtime clamp and the disabled combo items. High and Ultra are selectable again and show a persistent orange line below the Level control: *"High buffer levels hold one or two frames and can lower your FPS. Use Low or Medium if the FPS drops."* Commit `cca1ec6f`.
- User retest: High/Ultra still dropped to 18 fps. The earlier feedback fix was mathematically wrong: subtracting only the last hold from the present timestamp cancels out in the interval measured by `PresentScheduler` (both endpoints shift), so the hold stayed in the cadence and still ran away to the 50 ms cap. Fixed with a pure `HoldFreeClock` that subtracts the **cumulative** hold applied so far; added a host regression test that feeds timestamps with a one-frame hold and checks that the compensated cadence stays at the game's 16.667 ms while the raw one inflates to 33 ms. 4 host tests ✓, format check ✓, incremental build `/m:10` ✓ (`BUILD_EXIT=0`). Commit `4abc652d`.

## 4. Process takeaways

1. The most consistent contributor was **Hy4 Flash**, at both ends: it built the foundation and came back to finish.
2. **Step 5 Preview** was a short attempt, dropped for speed — it left no commit.
3. The **Interval** was the turning point: ERNIE fixed it, then started PR2 and stalled.
4. **PR2 cost two context limits** (ERNIE and qwen) before it was finished — it is the broadest phase (D3D12 + Present + arbitration + menu/overlay/log + tests + docs).
5. The Interval unit bug **reappeared in PR2** and was only caught because the same model came back. That reinforces testing the conversion at the caller, not just in the pure policy.
6. Every resumption relied on an on-disk plan, small commits, and reapplying `AGENTS.md` — that is what made it possible to finish without losing design decisions.
7. PR #416 was opened before the final `AGENTS.md` checks were complete. The user reviewed the body manually and the agent then: ran the full Release x64 rebuild (`/t:Rebuild`, exit 0), ran the full host suite (115 passed; one empty-exit-code flake confirmed passing in isolation), applied clang-format 20 with the target branch as base, and merged `origin/release/0.1.41` into the feature branch to clear the only conflict (`tests/host_tests.txt`, resolved as the union of both new test lists). The PR became mergeable and its body was updated with the real validation results.

## 5. Current state

- Branch `feat/scaffolding-fps-smoothness` is in sync with `myfork` — nothing pending.
- Commit chain on the branch: `9388d3f6` → `c805be0c` → `230a9184` → `94382a06` → `620c35e0` → `ddc83b07` → `dc9c9c66` → `b236edca` → `c78b49f6` → `c443c139` → `9e075f84` → `dc9273b0` → `cca1ec6f` → `4abc652d` → `8a29af45` → `b1507ddd` (plus this report update). Nothing is pushed to `origin` as a remote.
- Pull request: [#416](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass/pull/416) against `release/0.1.41`, manually reviewed by the user before the final body was published; mergeable after the upstream merge.
- Before the FG filter fix the working tree was on `feat/auto-fps-limit` (a different feature, one local commit, untouched). Switched back to `feat/scaffolding-fps-smoothness` before applying the fix.
- Both documents are tracked, committed and pushed: `docs/AGENT-PLAN-FPS-SMOOTHING-PR0.md` (the former PR0 scaffolding report, renamed from `AGENT-PLAN-FPS-SMOOTHING-FEATURE.md`) and this report, `docs/AGENTS-REPORT-FPS-SMOOTHNESS.md` (written in English, like the rest of the project docs).
- Working tree is clean.
- PR1 was game-tested by the user (RDR2 / DX12 / RTX 5050); PR2 is still **not game-run**.
- This report is updated at every step of the work.
