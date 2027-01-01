# Offline verification

From the repository root, use the usual Visual Studio environment and Python 3.10 or newer. Configure the desired SDKs in the worktree's build folder before the first run. The tool uses the existing Release build and Ninja's dependency checks. A separate ignored build directory is supported. Keep all work in the same checkout until verification and packaging finish.

```powershell
.\tools\verify.ps1 -Stage iterate -Base origin/development -Plan
.\tools\verify.ps1 -Stage iterate -Base HEAD -Plan
.\tools\verify.ps1 -Stage iterate -Jobs 8 -TestJobs 8
.\tools\verify.ps1 -Stage area
.\tools\verify.ps1 -Case verification_clock_test
.\tools\verify.ps1 -Stage integration
python -B tools/verify.py --build build --status
python -B tools/verify.py --build build --history
python -B tools/test_verify.py
```

A plan reads a configured build's current inventory without replacing the last test log. Run again without `-Plan` to build and use the refreshed inventory. The base must resolve to a local commit. The planner includes committed, staged, unstaged and untracked changes relative to that commit. Use `-Base HEAD` for the pending edits on an already large topic branch. A source with several test targets selects all its registered variants. The default stages are conservative when there is no mapping.

| Stage | Scope |
|---|---|
| iterate | Direct test sources and focused families. Pacing math uses a virtual clock. Game modules include schema and mod API coverage. |
| area | Related tests including real-time frame generation for pacing changes, plus broader settings and game coverage. |
| integration, merge, release | Every registered CTest entry on a fresh attempt. These commands only perform offline verification. Release packaging and headset validation remain separate. |

Shared headers, unknown paths, an empty diff or any unmapped component widen selection to the full inventory. The map is an early-feedback heuristic. Only the last row qualifies for managed packaging. A targeted `-Case` is diagnostic only. The existing `build.ps1 -Test` and `-Filter` remain available.

## Timing and retries

A machine-wide lock coordinates managed builds and test runs with participating GPU tests. Keep other builds and headset work out of the measurement window. Parallel tests honor the configured slot count. Known contention risks run individually, then tests marked RUN_SERIAL run alone. No priority boost, hardware substitution or automatic retry is used.

Each managed run writes a new directory under `build/verification/<id>/`. The report records revision, source content, SDK configuration, executable and mod metadata hashes, test inventory, selected cases, concurrency, scan and build times, elapsed times by batch and results by case. XML and logs stay beside the report. The last CTest log alone describes only the final batch. The shared scratch setup counts once. Individual case times overlap, so use wall time for performance comparisons.

During a long run, use `--status` from a second shell. It reads the current batch log, lists active entries and counts finished entries including failures. The snapshot can lag. Only the checked results qualify a run. If a process was interrupted and its marker still says running, check the process before starting another run.

```powershell
.\tools\verify.ps1 -RetryFailed <original-id>
```

A retry runs only failed entries and their fixture, one at a time, on unchanged inputs. A successful diagnostic leaves the first failure in history. A skip, disabled entry, incomplete run, changed source, generated test definitions, binaries or failed scan blocks managed packaging. Resolve failures and run a new integration verification before packaging.

If a selected test needs D3D12 replay data, set these in the verification shell before planning or running.

- `SQVFR_PACED_DUMP_DIR` names an absolute directory of trusted offline captures. The root and its immediate children must include consecutive `framegen-paced-dump-<frame>` directories with `inputs.txt`.
- `SQVFR_PACED_DUMP_BOX` contains four space-separated integers `x0 y0 x1 y1` for a nonempty rectangle over the dark feature in those captures. Use the recorded region for the selected eye. `SQVFR_PACED_DUMP_EYE` defaults to 0. Set it to 1 for the other eye.

The plan reports missing prerequisites. The driver stops before starting tests if this preflight fails. The replay test itself checks frame timestamps, images and the dark-region control. Keep the directory unchanged for the whole run and any diagnostic retry. External captures are outside the source and binary hashes.

On branches with split D3D12 scenarios, use `-Case` with one exact CTest name and `-Scene` with one scene name. The scene must belong to that case. Never set global scene filters. The driver rejects inherited selectors.

## Comparing test optimizations

For a one-process comparison, set the environment variable in the verification shell only, then clear it afterwards.

- `SQVFR_VERIFY_NO_CACHE=1` recompiles immutable WARP shader blobs for every D3D12 self-test initialization in `framegen_test`. New PSOs, devices and queues are always created.
- `SQVFR_VERIFY_NO_TIMER=1` keeps default timer resolution for `ac_w0_warp_test`.
- `SQVFR_VERIFY_NO_BATCH=1` keeps individual enables for the focused SCS WARP probe. The accelerated initial pass is restricted to focused iteration. Full verification uses the original individual path.

Real-time presenter, pixel, timeout and negative-control cases remain separate from virtual-clock tests. A virtual pass alone does not verify scheduling, resource lifetime or headset behavior.
