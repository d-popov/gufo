# Handoff: GPU memory fault in `mul_mat_vec_moe_batch<true>` (production service)

Status: **diagnosis in progress, root cause not established.** Facts below are observed; items marked
`[INFERENCE]` are not.

## Event

- 2026-11-05 11:04:26 EET, production `gufo-flash-next` (podman container `21a3ed45ae18`, PID 1840086).
- Binary: `build/release/gufo`, built 2026-11-05 00:35 from `local` @ `9495adc3` (upstream 0.30.0 merge). The binary
  predates the crash, so the core matches this source.
- Command line: `serve --host 0.0.0.0 --port 1234 --api-key-file ... llm` with Flash-Next UD-Q4_K_XL, `--mmproj`
  BF16, `--speculative mtp` (Q8_0 MTP), `--prefill-chunk 1024 --decode-rounds 8 --max-pending 16
  --max-pending-per-client 8`, `--session-class qwen3.8-flash-next=0x262144` (0 sessions, class switched off, see
  `session_classes.cpp:47`) and `qwen3.8-flash-next-sub=6x132160`. So 6 sessions of one context size; context sizes
  were uniform within a batch.
- First fault in the kernel log for gufo on any retained boot (boots 0..-3 checked). Not a recurrence.

## Where the evidence lives

| Source | How to read |
| --- | --- |
| Service log | `journalctl --user -o cat -t gufo-flash-next --since "2026-11-05 11:04:20" --until "2026-11-05 11:04:30"` (journal is persistent only if it survives the reboot; save it first) |
| Kernel log | `journalctl -k -b -1 \| grep -A12 "page fault"` after reboot (current boot is `-1` then) |
| Core (1.9G, zst) | `/var/lib/systemd/coredump/core.gufo.1000.66f81d70a5ba4a49beb5541c1c433c7a.1840086.1793869467000000.zst`; `coredumpctl gdb 1840086`. Copy it out; systemd-coredump cleans old files. |

## Facts

1. HSA runtime log (`rocdevice.cpp:3678`): `Memory Fault Error ... faulting addr: 0xffd9fbddc000, kernel: void
   qfn_mmq::mul_mat_vec_moe_batch<true>(void const*, void const*, qfn_mmq::block_q8_1 const*, int const*, float*,
   int, int, int, int)`. "Page not present or supervisor privilege". Dispatch grid=[20480,32,1], workgroup=[64,1,1],
   `private_seg_size=0`, `group_seg_size=16`.
   - grid.x/64 = 320 blocks => `rows = 640` (`c.expert_ff`), 32 y-blocks. This is the gate/up projection in the
     `tokens > MMVQ_MAX_BATCH_SIZE (8)` path, so the batch had more than 8 rows (`MoeBatch`, `batch.cpp:767`).
2. The "SIGSEGV" is not a CPU fault. `rocr::core::Runtime::VMFaultHandler` (thread 132) raises it after the GPU fault.
   The core shows only that handler and the aborting thread, so the core carries no CPU-side cause.
3. Host thread 3 (LWP 157) was the scheduler thread, blocked in `hipStreamSynchronize` at
   `batch.cpp:1279` (`ForwardBatchImpl`) <- `ForwardBatch` <- `Session::DecodeBatchImpl` (`engine.cpp:1826`) <-
   `QwenFlashNextTextRunner::DecodeBatch` <- `TextGenerationScheduler::StepMultiTokenDecodeBatch`. So a
   multi-session decode batch (up to 8 sessions x up to 8 rows, MTP verify) was in flight. The sync only reports an
   async fault; it is not the culprit.
4. Kernel log: first fault is `[gfxhub] page fault ... ring:88 vmid:8`, address `0x0000016400000000`, client `SQC
   (inst)`, `GCVM_L2_PROTECTION_FAULT_STATUS 0x008012B1`, `PERMISSION_FAULTS: 0xb`, `MORE_FAULTS: 0x1`. Nine more
   fault records follow on `ring:24` at `0x27dae46fc000`, `0x27dba2d27000`, `0x80af8fcc000`, `0x83a39ab7000`,
   `0x8397b5c9000`, `0x80a3aa9a000`, `0xffdb05190000`, `0xffdbc3553000`, `0xffd93dbc1000`.
5. The service log before the crash is `429 client_queue_full` bursts from `key=owner` (per-client limit 8). The
   server was saturated with `/v1/chat/completions` requests of about 1.6-1.8 KB each. No scheduler/decode lines
   preceded the fault, so the request mix at the crash is not known.

## Code read so far (no defect confirmed)

- `RouterTopKKernel` (`kernels.hip.cpp:3579`) can only emit ids in `{-1} U [0, n_experts)`; all-NaN logits give -1
  (`index` stays `0xffffffff`), and `expert < 0` is handled in `group_moe_batch` and the kernel. So NaN activations
  alone do not produce an out-of-range expert.
- `group_moe_batch` (`mmvq.hip.cpp:553`) and `mul_mat_vec_moe_batch` (`moe_wave64.hip.cpp:9`) take `storage[0]` as the
  group count. `qfn_mmq_moe_gated_vec` zeroes `storage[0]` with `hipMemsetAsync` and allocates
  `4 + n_tokens*n_expert_used*sizeof(MoeBatchGroup)` bytes from `qfn_pool_for_stream`'s pool (`qfn_mmq.hip.cpp:415-470`).
- Neither kernel checks `expert < n_experts`, and `token_row(t)` is not checked against `n_tokens`.

## Hypotheses, ranked `[INFERENCE]`

1. The kernel read weights or activations through a garbage `expert`/`token` value. The listed faults cluster at
   `0xffd93...-0xffdbc...` (about 10 GB span), which looks like the weight allocation. Candidates: `base.ids` or the
   group list read before/while overwritten (scratch aliasing between batch rows, `RowScratch`/`UseScratch`), or a
   stale/uninitialized `ids` row.
2. First fault is an instruction fetch at `0x16400000000`: a wave left valid code (corrupted control flow or code
   pages overwritten), after which other waves read arbitrary addresses. Less likely than 1 but would explain the
   diverse addresses on `ring:24`.
3. Pool lifetime: `ggml_hip_pool_alloc` releases its buffer on return while the kernel is still queued (safe only if
   every user of that pool is on the same stream).

## Next steps (when the server is back)

1. Save `journalctl --user -o cat -t gufo-flash-next` for the boot and the kernel log before anything rotates.
2. DONE, inconclusive: `0xffd9fbddc000` is in no CPU mapping of the core (1799 mappings, highest
   `0x7fea71db8000`; saved in `build/functional/retained/core-1840086-maps.txt`). It is above the 47-bit user range,
   so it is a GPU-only VA (non-SVM `hipMalloc`) the core cannot attribute. Hypothesis 1's "looks like the weight
   allocation" is therefore unverified. To attribute it, log the weight/scratch base and size at load (`ids`,
   groups pool, expert tensors) and compare with the fault address on a reproduction.
3. Reproduce off production: `tests/functional/run.py` on a dev server with `--speculative mtp --sessions 6` and
   concurrent requests so decode batches exceed 8 rows; run with `HIP_LAUNCH_BLOCKING=1` (and `AMD_SERIALIZE_KERNEL=3`)
   to attribute the fault to a single dispatch. Add temporary device-side asserts on `expert`/`token_row` in the two
   kernels and on `count <= tokens*experts_used`.
4. Check `max_context`-dependent buffers (`IndexerCapacity`, `index_capacity_`) at `132160` with `max_batch`/MTP
   verify rows, since the `[20480,32,1]` batch kernel does not depend on context but the preceding attention does.
