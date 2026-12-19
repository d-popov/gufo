#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <gufo/ext/gguf_reader.hpp>
#include <optional>
#include <string>

#include "src/models/muse_glimmer/glimmer_config.hpp"

namespace gufo::models::muse_glimmer {

/// A tensor inside the mapped GGUF. Valid while the reader that produced it
/// is alive. `ne` is ggml order: `ne[0]` is the contiguous (input) dimension.
struct Tensor {
  const void* data = nullptr;
  std::size_t size_bytes = 0;
  core::GgmlType type = core::GgmlType::kF32;
  std::array<std::uint64_t, 2> ne{1, 1};
  std::uint32_t n_dims = 0;

  explicit operator bool() const { return data != nullptr; }
};

/// Storage types accepted for the projection matrices, the embedding and the
/// output head: K-quants, Q8_0, BF16 and F16. Norms are always F32.
[[nodiscard]] constexpr bool IsMatrixType(core::GgmlType type) {
  switch (type) {
    case core::GgmlType::kQ2_K:
    case core::GgmlType::kQ3_K:
    case core::GgmlType::kQ4_K:
    case core::GgmlType::kQ5_K:
    case core::GgmlType::kQ6_K:
    case core::GgmlType::kQ8_0:
    case core::GgmlType::kBF16:
    case core::GgmlType::kF16:
      return true;
    default:
      return false;
  }
}

/// Every tensor of one layer; shapes in ggml order.
struct LayerWeights {
  Tensor attn_norm;            // (n_embd) F32
  Tensor attn_q;               // (n_embd, n_head * head_dim)
  Tensor attn_k;               // (n_embd, n_head_kv * head_dim)
  Tensor attn_v;               // (n_embd, n_head_kv * head_dim)
  Tensor attn_q_norm;          // (head_dim) F32
  Tensor attn_k_norm;          // (head_dim) F32
  Tensor attn_gate;            // (n_embd, n_head * head_dim) sigmoid gate
  Tensor attn_output;          // (n_head * head_dim, n_embd)
  Tensor post_attention_norm;  // (n_embd) F32
  Tensor ffn_norm;             // (n_embd) F32
  Tensor ffn_gate;             // (n_embd, n_ff)
  Tensor ffn_up;               // (n_embd, n_ff)
  Tensor ffn_down;             // (n_ff, n_embd)
  Tensor post_ffw_norm;        // (n_embd) F32
};

/// All weights of a model, bound to a mapped GGUF. Valid while `reader`
/// lives.
struct Weights {
  Config config;
  Tensor token_embd;   // (n_embd, n_vocab)
  Tensor output;       // (n_embd, n_vocab)
  Tensor output_norm;  // (n_embd) F32
  std::array<LayerWeights, Config::kLayers> layers;

  /// Parses the metadata, then finds and checks every tensor by name, shape
  /// and type. A missing tensor, a different shape or type, or any tensor the
  /// layout does not name is an error. On failure returns nullopt and sets
  /// `*why` (when given), naming the tensor or metadata key.
  [[nodiscard]] static std::optional<Weights> Bind(
      const core::GgufReader& reader, std::string* why);
};

/// Calls `fn(gguf_name, tensor)` for every bound tensor, globals first.
void ForEachTensor(
    const Weights& weights,
    const std::function<void(const std::string&, const Tensor&)>& fn);

}  // namespace gufo::models::muse_glimmer
