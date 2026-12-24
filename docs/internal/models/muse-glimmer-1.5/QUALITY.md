# Muse Glimmer 1.5 quality

Strix Halo (gfx1151), Unsloth `Muse-Glimmer-1.5-30B-UD-Q4_K_XL.gguf` revision
`1491ead8`, llama.cpp `b13171` (Unsloth source commit `7e35f98`), December 19,
2026. Gufo has a single-session HIP forward pass for Glimmer but no provider
yet. This page records the llama.cpp reference and the Gufo engine's parity
with it.

## Reference dumps

`src/models/muse_glimmer/tests/oracle/glimmer_llama_dump.cpp` teacher-forces a
token-id file through libllama. For every position it writes the log-sum-exp
and the top 64 logits, which gives KL over the top 64 plus a tail bucket. It can
also capture llama.cpp graph tensors (`embd_norm`, `l_out-<layer>`,
`result_norm`). The file header documents both formats. The tool is not part of
the CMake build; compile it against a llama.cpp checkout:

```sh
L=/path/to/llama.cpp      # built with -DGGML_HIP=OFF for the CPU reference
g++ -O2 -std=c++17 -Wno-deprecated-declarations \
  src/models/muse_glimmer/tests/oracle/glimmer_llama_dump.cpp \
  -I$L/include -I$L/ggml/include -L$L/build/bin -lllama -lggml -lggml-base \
  -Wl,-rpath,$L/build/bin -o glimmer_llama_dump
```

A llama.cpp build with dynamically loaded backends (such as the Unsloth ROCm
release) finds them only in the executable's or the current directory, so run
that build from its `build/bin`.

```sh
glimmer_llama_dump --model GGUF --tokenize wiki.test.raw --n 4608 --ids-out ids.bin
glimmer_llama_dump --model GGUF --ids ids.bin --out ref.bin \
  --tensors-out ref-tensors.bin --layers 0,3,12,25,38,51   # CPU reference
glimmer_llama_dump --model GGUF --ids ids.bin --out ours.bin --ref ref.bin --ngl 99 \
  --tensors-out ours-tensors.bin --layers 0,3,12,25,38,51  # candidate at ref's ids
python3 src/models/muse_glimmer/tests/oracle/glimmer_compare_dumps.py logits ref.bin ours.bin
python3 src/models/muse_glimmer/tests/oracle/glimmer_compare_dumps.py tensors ref-tensors.bin ours-tensors.bin
```

`--tokenize` uses llama.cpp's tokenizer and adds BOS. A candidate dump must
hold its logits at the reference's top-64 ids (`--ref`); the comparator
refuses a dump without them unless both have the same ids at every position.
Position ranges default to 0–511, 512–2,047, 2,048–4,095 and 4,096 onward,
which cross the 2,048-token sliding window.

## Gufo engine dumps

`muse_glimmer_oracle` (`src/models/muse_glimmer/tests/oracle/glimmer_oracle.cpp`)
teacher-forces the same `ids.bin` through the HIP engine and writes the same
two formats, so `glimmer_compare_dumps.py` reads both. Without `--single` it
runs `Engine::Forward` in 512-token passes (the prefill path); with
`--single` it runs one `Engine::Decode` per token (the decode path). Its
tensor names are llama.cpp's graph names: `embd_norm`, `result_norm` and, per
layer, `attn_norm`, `attn_out`, `attn_gate_proj`, `attn_gated`, `attn_o_proj`,
`attn_post_norm`, `ffn_inp`, `ffn_norm`, `ffn_out`, `ffn_post_norm` and
`l_out`. llama.cpp's dumper captures only 2-D tensors; all of these are.

It needs about 15.0 GiB of free GPU memory: 14.60 GiB of weights, 0.21 GiB of
pass activations at `--ubatch 512` and about 0.16 GiB of K/V for 4,624
positions. Run one model-loading process at a time.

```sh
cmake --build --preset gpu-test --target muse_glimmer_oracle
O=build/gpu-test/extensions/build/muse_glimmer/build/muse_glimmer_oracle
$O --model GGUF --ids ids.bin --out gufo-prefill.bin --ref ref.bin \
  --tensors-out gufo-prefill-tensors.bin --layers 0,3,12,25,38,51
$O --model GGUF --ids ids.bin --out gufo-decode.bin --ref ref.bin --single \
  --tensors-out gufo-decode-tensors.bin --layers 0,3,12,25,38,51
for path in prefill decode; do
  python3 src/models/muse_glimmer/tests/oracle/glimmer_compare_dumps.py \
    logits ref.bin gufo-$path.bin
  python3 src/models/muse_glimmer/tests/oracle/glimmer_compare_dumps.py \
    tensors ref-tensors.bin gufo-$path-tensors.bin
done
```

`ref.bin` and `ref-tensors.bin` are the CPU reference dumps above (4,608
positions). The new operators (adjacent-pair RoPE, the K/V ring store,
windowed and full attention, the sigmoid gate and the soft cap) match their
CPU references on synthetic data in `muse_glimmer.kernels`, including passes
that wrap the 2,112-row ring past 2,048 positions.

`glimmer_compare_dumps.py` refuses dumps of different lengths and a dump whose
logits were gathered for another reference, so the prefill and decode dumps
above, both made with `--ref ref.bin`, cannot be compared with each other. For
that, dump one with the other as its `--ref`.

## Gufo engine against the CPU reference

December 24, 2026, engine `a8415f211`, the same 4,608 tokens. KL is over the
CPU reference's top 64 plus a tail bucket; lower is better. llama.cpp's ROCm
build has a mean KL of 1.396e-3 on the same positions (next section).

| Positions | prefill mean KL | prefill max KL | prefill top-1 | decode mean KL | decode max KL | decode top-1 |
| --- | --- | --- | --- | --- | --- | --- |
| all | 1.240e-3 | 6.521e-2 | 98.22% | 1.241e-3 | 6.437e-2 | 98.22% |
| 0–511 | 1.630e-3 | 3.714e-2 | 98.05% | 1.632e-3 | 3.655e-2 | 98.05% |
| 512–2,047 | 1.011e-3 | 3.045e-2 | 98.76% | 1.011e-3 | 2.977e-2 | 98.76% |
| 2,048–4,095 | 1.409e-3 | 6.521e-2 | 97.85% | 1.410e-3 | 6.437e-2 | 97.85% |
| 4,096–4,607 | 8.621e-4 | 6.162e-3 | 98.24% | 8.664e-4 | 6.252e-3 | 98.24% |

A second prefill run wrote an identical dump. The decode dump has no tensor
capture, and decode has not been compared with prefill directly. The oracle,
which computes and writes the logits of every position, ran at 154 tok/s
(prefill) and 9.1 tok/s (decode); it is not a benchmark.

## CPU reference against llama.cpp ROCm

The first 4,608 tokens of the WikiText-2 test set (`wiki.test.raw`, SHA-256
`173c87a5…`), 512-token batches, 16 threads, flash attention on auto. The CPU
dump took 3 min 7 s, including model load and capture of eight tensors; the
ROCm dump took 1 min 3 s. The CPU reference compared with itself gives zero
KL, 100% top-1 and zero tensor difference. Its top-1 matches the next token at
56.15% of positions.

KL is over the CPU reference's top 64 plus a tail bucket; lower is better.

| Positions | mean KL | max KL | top-1 |
| --- | --- | --- | --- |
| all | 1.396e-3 | 5.546e-2 | 98.18% |
| 0–511 | 1.803e-3 | 4.572e-2 | 98.24% |
| 512–2,047 | 1.111e-3 | 3.533e-2 | 98.70% |
| 2,048–4,095 | 1.606e-3 | 5.546e-2 | 97.85% |
| 4,096–4,607 | 1.007e-3 | 1.099e-2 | 97.85% |

Relative RMS error of the ROCm tensors against the CPU tensors, all positions:

| Tensor | relative RMS | minimum cosine |
| --- | --- | --- |
| `embd_norm` | 6.14e-8 | 1.000000 |
| `l_out-0` | 1.07e-2 | 0.999642 |
| `l_out-3` | 1.96e-2 | 0.999220 |
| `l_out-12` | 2.39e-2 | 0.998353 |
| `l_out-25` | 4.12e-2 | 0.765547 |
| `l_out-38` | 5.49e-2 | 0.444861 |
| `l_out-51` | 5.00e-2 | 0.824146 |
| `result_norm` | 6.64e-2 | 0.687855 |
