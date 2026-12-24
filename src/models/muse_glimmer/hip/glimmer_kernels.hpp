// Muse Glimmer operators with no shared equivalent: adjacent-pair RoPE, the
// K/V store into ring or context rows, head-128 GQA attention with an optional
// sliding window, the sigmoid output gate and the scaled, soft-capped logits.
// Plain and exact, written for correctness first; each has a CPU reference in
// glimmer_reference.hpp, and a faster kernel can replace one behind the same
// launcher.
#pragma once

#include <hip/hip_runtime.h>

#include <cstddef>
#include <cstdint>

namespace gufo::models::muse_glimmer::hip {

/// Rotates adjacent pairs (x[2i], x[2i+1]) of every head of `rows` query rows
/// [rows][q_heads][head_dim] and key rows [rows][k_heads][head_dim] in place
/// (llama.cpp's LLAMA_ROPE_TYPE_NORM). Row r has position pos0 + r; pair i
/// turns by pos * base^(-2i/head_dim), the angle built by repeated
/// multiplication as ggml's CPU rope cache builds it. `k` may be null.
void RopeNorm(hipStream_t stream, float* q, int q_heads, float* k, int k_heads,
              int rows, int head_dim, std::int64_t pos0, float base);

/// Converts K and V rows [rows][width] to f16 and stores row r at cache row
/// (pos0 + r) % cap of `k_cache`/`v_cache` ([cap][width] f16 each).
void StoreKv(hipStream_t stream, const float* k, const float* v, void* k_cache,
             void* v_cache, int rows, int width, std::int64_t pos0,
             std::int64_t cap);

/// Attention of `rows` query rows q [rows][n_head][head_dim] at positions
/// pos0 + r over the f16 cache rows written so far ([cap][n_kv][head_dim],
/// position p at row p % cap). Query head h reads K/V head h / (n_head /
/// n_kv). A query at position p sees keys [max(0, p - window + 1), p] with a
/// window, and [0, p] when `window` is 0. Softmax in F32 of the scaled dot
/// products; out [rows][n_head][head_dim]. head_dim must be 128.
void Attention(hipStream_t stream, const float* q, const void* k_cache,
               const void* v_cache, float* out, int rows, int n_head, int n_kv,
               int head_dim, std::int64_t pos0, std::int64_t cap, int window,
               float scale);

/// x[i] *= 1 / (1 + exp(-gate[i])) for `n` elements.
void SigmoidGate(hipStream_t stream, float* x, const float* gate,
                 std::size_t n);

/// x[i] = cap * tanh(x[i] * scale / cap) for `n` elements (llama.cpp's
/// logit scale followed by the final soft cap, in its order).
void ScaleSoftcap(hipStream_t stream, float* x, std::size_t n, float scale,
                  float cap);

}  // namespace gufo::models::muse_glimmer::hip
