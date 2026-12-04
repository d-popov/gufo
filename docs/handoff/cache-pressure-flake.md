# Handoff: unexplained `cache-pressure` failure after merging origin/main into `local`

Status: **unqualified**. One strict cache-work failure, not reproduced in 6 further merged runs. Do not
treat the passing reruns as a resolution.

## What was done

- `local` = upstream `main` + our PRs (session classes, monitor, API keys, key management).
- Merged `origin/main` (through `118b7c63`, 0.30.0) into `local` (`9495adc3`). Upstream removed
  the legacy `ContinuationCache` (#1014), so `TextRunnerPool` and `ComponentTextCache` now keep
  session classes on the component-only cache. Conflicts were in `CMakeLists.txt`,
  `src/cli/serve/text_model_runner.cpp`, `src/models/qwen38_flash_next/runner.cpp` and two
  `tests/cli` files. The legacy-cache tests in `text_model_runner_test.cpp` were dropped, as
  upstream did.
- Release build in the `gufo-build` container, then the production service was restarted.

## The failure

Flash-Next Q4_K_XL + MTP, `tests/functional/run.py --suite cache-pressure` on the merged build:

```
FAIL cache-pressure: pressure_parent_resume: reused=11248, boundary=[11284, None], prefilled=76
```

How to read it (`cache_workloads.py:224-225`, message built at `cache_workloads.py:69`):
`boundary=[floor, ceiling]` are the **assertion bounds**, not a cache checkpoint. The floor is
`work(parent_result)[0] - 16`, so the parent's prompt was 11300 tokens and the test allows 16
uncached. The resumed request reused 11248 tokens (36 below the floor, 52 below the parent's
prompt) and prefilled 76. The workload (`check_cache_pressure`, from line 170): fill budget,
compaction, idle resumes, volatile and UI side requests, then three concurrent child requests
and the parent resume.

The failing invocation ran right after another invocation of the suites
`cache cache-growth cache-depth cache-concurrency cache-shared-prefix cache-edits long-context`
(all passed). Its per-request metrics first diverged from the pre-merge run at request index 46
(`requests.json` `metrics`): merged restored 443 MB from a checkpoint (prefill 17), pre-merge
continued a live session (prefill 23, restore 0). Indices 0-45 matched. Those reports are lost.

## Runs of `cache-pressure` with the same flags (reconstructed from this session)

| Build | Runs | Failed |
| --- | --- | --- |
| merged (`577cb043` code, then `9495adc3`) | 7 | 1 (the first) |
| `origin/main` (upstream, `6905be28` + 9 commits) | 3 | 0 |
| pre-merge `local` (`7660b529`) | 1 | 0 |

Merged detail: 1 failed; then 3 passes on builds with debug prints in `Acquire`; then 3 passes
on clean builds (2 reruns and the exact-history replay). One further merged run without
`--cache-ram-bytes` failed as "unqualified: published ... for ...-byte budget"; that is a
setup error, not this failure. Counts come from my transcript, not from retained reports;
treat them as approximate.

## How it was run

Source on the ext4 drive (a worktree of `local`), inside the build container
(`/run/media/popov/d/DEV/ai/benchmarks/gufo-build/run.sh`, which mounts only `$GUFO_SRC`, ROCm
and the model hub). Production `gufo-flash-next` stopped (the test server needs the GPU).

```sh
H=/run/media/popov/DATA/llm/hub/models--unsloth--Qwen3.8-Flash-Next-GGUF/snapshots/38bb39ee97821de2c9009abb7e93950eec396e66
cd <worktree on /run/media/popov/DATA/build/...>
GUFO_SRC=$PWD /run/media/popov/d/DEV/ai/benchmarks/gufo-build/run.sh \
  env PYTHONPATH=$PWD/build/pydeps python3 tests/functional/run.py \
  --sampling-preset qwen38 --record-baseline --output build/functional/<new-dir> \
  --suite cache-pressure -- \
  ./build/release/gufo serve llm \
  --model $H/UD-Q4_K_XL/Qwen3.8-Flash-Next-UD-Q4_K_XL-00001-of-00004.gguf \
  --speculative mtp --mtp-model $H/MTP/mtp-Qwen3.8-Flash-Next-shared-Q8_0.gguf \
  --context 32768 --cache-ram-bytes 2147483648
```

I passed no `--sessions`, `--prefill-chunk`, `--decode-rounds`, mmproj or draft options; the
runner and server defaults applied. The server log of the runs showed `sessions=4`,
`draft_limit=7`, `speculative=mtp`, `context_tokens=32768`, `disk_cache=enabled`. The release
build was `cmake --preset release -DCMAKE_PREFIX_PATH=$HOME/rocm/install
-DCMAKE_HIP_COMPILER=$HOME/rocm/install/llvm/bin/clang++ -DHIPCUB_INCLUDE_DIR=$HOME/rocm/install/include
-DCMAKE_EXE_LINKER_FLAGS=-no-pie`, then `cmake --build --preset release --parallel 14`.
Each run took about 174 s.

## Hypotheses (none confirmed)

1. Our client-affinity ranking in `ComponentTextCache::Acquire` (`taken`/`mine` are the first
   two elements of `Rank`, ahead of upstream's `uncovered` and `PreservationComplete`) changes
   which idle session a request takes. It is the only logic in this file that differs from
   upstream's selection. Try ranking affinity below upstream's criteria, or disabling it, and
   loop the pressure tail.
2. A race in the three concurrent child requests, with the parent checkpoint evicted or not
   retained under the 2 GiB budget. Needs `retention` events (`event=retention action= reason=`
   in the server log) for the parent's boundary through the fan-out.
3. Interaction between upstream #963 (prompt checkpoints captured inside prefill passes,
   `text_model_runner.cpp`) and our session-class `Acquire`/`PendingPublication` signatures.
   The auto-merged hunks looked consistent but were not exercised by a CPU test.

## Evidence kept

In `build/functional/retained/`:
- `replay-pressure-pass/`: server log and `cache-pressure` files of the passing exact replay.
- `acq.txt`: per-`Acquire` debug output (candidates, entries, owner) of a passing run.
- `dbg5.txt`: persistence debug of an unrelated disk-cache investigation.

**Lost:** the failing run's own report and server log, and the replay's reports. They sat in
verification worktrees that were force-removed. Keep worktrees and copy reports out before any
cleanup.

## Environment pitfalls found on the way

- `/run/media/popov/d` (the repo) is `fuseblk`/NTFS: `renameat2(RENAME_NOREPLACE)` fails with
  EINVAL, so every `*-disk` functional suite fails there ("publish cache file: Invalid
  argument", surfaced as `persistence_incomplete`). Run functional suites from a worktree on
  `/run/media/popov/DATA` (ext4).
- The runner needs `openai` etc.: `pip install --target build/pydeps -r tests/functional/requirements.txt`
  and `PYTHONPATH=build/pydeps`, inside the `gufo-build` container (it mounts only the source tree,
  ROCm and the model hub).
- Stop `gufo-flash-next.service` first: the test server needs the GPU. Restart it with
  `systemd-run --user --unit=gufo-flash-next ~/.local/bin/gufo-flash-next` (the unit is transient).
- `cache-pressure` needs `--cache-ram-bytes 2147483648`; without it the run fails as "unqualified".
- Local `clang-format` is v23, not the pinned one, so `tools/ci/check-format.py` also flags five
  files that are not ours.
