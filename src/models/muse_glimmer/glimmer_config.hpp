#pragma once

#include <array>
#include <cstdint>
#include <gufo/ext/gguf_reader.hpp>
#include <string>

namespace gufo::models::muse_glimmer {

/// The one hyper-parameter set the extension serves. Defaults are the exact
/// values of Muse Glimmer 1.5 30B; `ParseConfig` refuses a file that differs.
struct Config {
  static constexpr std::uint32_t kLayers = 52;
  /// Every fourth layer (il % 4 == 3) attends globally without RoPE.
  static constexpr std::uint32_t kGlobalPeriod = 4;
  /// RMS epsilon of the post-attention and post-FFN norms; fixed by the
  /// architecture, not stored in the file.
  static constexpr float kPostNormEps = 1e-8F;

  std::uint32_t n_layer = kLayers;
  std::uint32_t n_ctx_train = 1048576;
  std::uint32_t n_embd = 6656;
  std::uint32_t n_ff = 19968;
  std::uint32_t n_head = 32;
  std::uint32_t n_head_kv = 2;
  std::uint32_t head_dim = 128;
  /// Rows of `token_embd.weight` and `output.weight`; equals the tokenizer
  /// size.
  std::uint32_t n_vocab = 202048;
  std::uint32_t n_swa = 2048;
  /// RoPE base of the sliding-window layers: `rope.freq_base_swa`, or
  /// `rope.freq_base` when the file has no separate value.
  float rope_freq_base_swa = 500000.0F;
  float rms_eps = 1e-5F;
  float logit_scale = 0.19611613F;
  float logit_softcap = 20.0F;

  /// True for the global layers (3, 7, ..., 51); all others use the window.
  std::array<bool, kLayers> global_layer{};

  [[nodiscard]] std::uint32_t QueryWidth() const { return n_head * head_dim; }
  [[nodiscard]] std::uint32_t KvWidth() const { return n_head_kv * head_dim; }
};

/// Reads and validates the metadata of `reader` and the vocabulary size of
/// `token_embd.weight`. Returns false and sets `*why` (when given) to the
/// first difference from Muse Glimmer 1.5 30B, naming the key or tensor.
[[nodiscard]] bool ParseConfig(const core::GgufReader& reader, Config* out,
                               std::string* why);

}  // namespace gufo::models::muse_glimmer
