# Handoff: model serving configuration and benchmarks

Implementation backlog for the work requested on December 4, 2026. Keep this
file as the task checklist; use the [web UI handoff](webui-session.md) for
existing monitor architecture and the [engine handoff](engine-session.md) for
serving history. Session-tool checklists are not the persistent plan.

## Operating constraints

- Do not automatically start servers, restart production, or launch GPU
  benchmarks. Coordinate explicit run windows with the other tests on this host.
- Available RAM changes. Measure it before each run; do not assume a fixed
  50 GB allowance or qualify results under unrelated concurrent GPU load.
- No screenshots, image inspection, or image-bearing inference without fresh
  permission. Image benchmarks are lower priority than text and coding.
- Do not change kernel, sysctl or boot settings as part of model configuration.

## Current evidence and unfinished verification

- Template checks: committed as `755fda35bc`. The GGUF scanner and serving load
  gate build through CMake. `gguf_template_scan_test` and `gguf_reader_test`
  pass. Actual malicious-GGUF load refusal is not yet tested end to end.
- The scanner is heuristic, not a proof of safety. Gufo uses native renderers;
  editing GGUF Jinja does not currently change those renderers.
- Whole-tree formatting with host clang-format reports unrelated violations;
  Nix is absent. Changed C++ files pass host formatting. Documentation checks
  report unrelated cached-dependency links and existing documentation errors.
- Qwen4 is already supported in current source. The download was started as
  `qwen4-dl`: Unsloth UD-Q4_K_XL plus BF16 projector, revision
  `85a51187d937d87d799be9a10fa30732ee31432c`. Completion is not confirmed.
- Qwen4's built-in MTP is the documented default. Q8_0 tensor types are accepted
  by its loader, but complete dispatch support, quality and speed need checking;
  a catalog entry naming Q4 does not prove a Q4-only restriction.
- Inkling's prior launcher used DFlash2 Q4_K_M. Retained logs show 30–43 tok/s
  near 120K context, with 36–56% draft acceptance; short prompts were faster.
  These are observations, not a new benchmark or proof of the bottleneck.
- The monitor currently accepts one `--gufo` base URL. Two backend processes
  do not automatically appear together in the monitor.

## 1. Recover the previous benchmark

- [ ] Identify the exact earlier subset, harness version, task IDs and settings.
  The user now suspects Terminal-Bench, not SWE-bench. A September 23 archive
  prompt asked for a small terminal benchmark, but its session has no answer
  or retained run. Do not call a newly chosen subset the historical benchmark.
- [ ] Check the existing `/run/media/popov/d/DEV/ai/benchmarks` results before
  adding another harness. Its README lists BFCL, HumanEval+, tool-eval-bench,
  speed, fan-out and long-context tests, not a confirmed Terminal-Bench run.
- [ ] Preserve the recovered task manifest and compare Inkling and Qwen4 with
  the same agent, limits, grading and sampling. Grade actual task outcomes;
  generating a patch alone is not a successful coding benchmark.

## 2. Prepare models without starting servers

- [ ] Confirm Qwen4 download completion, pinned revision and file integrity.
- [ ] Inspect Qwen4 loader, upload and kernel dispatch before selecting Q8 or
  BF16. Keep catalog size, resident size and measured performance distinct.
- [ ] Download a compatible Inkling DFlash2 Q8_0 drafter; validate its metadata
  before comparing it with the current Q4_K_M drafter. Third-party NVIDIA
  results are hypotheses for this Strix Halo machine, not recommendations
  already verified here.
- [ ] Record model paths, revisions, template hashes, build commit and toolchain
  once per run so results remain reproducible.

## 3. Text speed and agent capacity

- [ ] Agree a run window and use the smallest retained harness first.
- [ ] Measure single-session context depths: 4K, 32K, 64K, 96K, 128K, 192K;
  qualify larger depths separately. Report prefill, TTFT, decode, cache reuse,
  acceptance and memory per request, including failures and truncation.
- [ ] Compare AR, DFlash2 Q4_K_M and Q8_0 on matched Inkling prompts. Preserve
  output correctness; do not quietly change thinking effort to claim speedup.
- [ ] Measure concurrent waves at 1, 2, 4, 8, 12 and 15 sessions, bounded by
  actual admission and RAM. Test 96K/128K/192K capacity only where it fits.
  Report per-request latency and aggregate throughput separately.
- [ ] Account for at least 3/4/6 GiB of full-attention KV per Inkling session
  at 96K/128K/192K, plus scratch, weights, drafts and checkpoints. Fifteen
  full contexts need at least 45/60/90 GiB of KV alone. Lazy mapping is not
  evidence that all those active conversations fit.
- [ ] Run the recovered coding subset on the measured configuration candidates.
  Retain sessions, tool results, raw timing and grading artifacts.

## 4. One configuration system, not more launcher variants

- [x] Versioned store: `profiles.json` beside the management configuration holds
  named profiles (build, model files, speculative mode, session classes, scheduler
  limits, port, speech servers); the shared launch environment is the `runtime`
  section. Keys stay in the key directory; the browser never receives them.
  See [monitor README](../../tools/monitor/README.md#models-and-serving).
- [ ] Separate backend process ownership from profile/session names. Decide
  between explicit per-model endpoints and one routing front door before
  implementing shared discovery. Do not equate session classes with loading
  different model weights in one engine. Profiles that share a port are
  alternatives and stop each other; different ports can run together.
- [x] Authenticated, local admin-only profile create, edit, copy and delete with
  explicit start/stop from real systemd state. No implicit startup on page load.
  Memory admission is not checked by the page.
- [ ] Extend the monitor to discover and display all configured backends with
  model-qualified metrics, requests and logs, including unavailable models. It
  still takes one `--gufo` URL and follows one log file (`gufo-llm.log`).
- [x] Migrated the desktop launchers (Flash-Next, light, Swift 27B, Inkling,
  Qwen4, speech) to profiles. One `Gufo` icon opens the Models page; the old
  launchers and units are in `~/.local/share/gufo-old-launchers`. Not carried
  over: close-to-stop (systemd stops a profile from the page) and the
  Flash-Next plus Inkling two-process container.

## 5. Template review and editor with configuration work

- [ ] Expose raw template, origin, hash, scanner findings and byte offsets to
  authenticated admins, with escaped display and bounded input sizes.
- [ ] Specify override semantics before promising an editor: Gufo currently
  renders natively and pins some templates. A saved override must either have
  a defined supported rendering path or be clearly review/export-only.
- [ ] Add editor, diff, scan-before-save, revision history and restore-original.
  Do not rewrite model weights in place or bypass pinned-template checks.
- [ ] Verify ordinary templates and malicious fixtures through the real load
  path; add focused tests for scanner limits and unsupported overrides.

## Verification and delivery

- C++: affected CMake targets and focused CTest files; shared format check with
  the pinned toolchain when available. Run documentation checks after edits.
- Monitor: reuse its Python and Node tests listed in `webui-session.md`; select
  affected tests after files and interfaces are chosen.
- Web UI: scratch server, DOM-based checks for saved profiles, real lifecycle,
  failed admission, endpoint selection and template edit/restore. Ask separately
  before any screenshot or image-bearing verification.
- Commit implementation slices separately. Keep measurements and decisions in
  this handoff or linked evidence, not only in chat. Update checkboxes only on
  observed completion; pending design and benchmark work remains unchecked.
