// Muse Glimmer 1.5 forward pass on HIP, one session at a time.
//
// Per layer (llama.cpp src/models/muse-glimmer.cpp): RMS norm; Q, K, V and
// gate projections; per-head QK RMS norm; adjacent-pair RoPE on the sliding
// layers only; GQA attention over a 2,048-token window (sliding layers) or the
// whole context (every fourth layer); sigmoid gate; output projection; RMS
// post-norm (eps 1e-8) and residual; the same around a SwiGLU FFN. The
// embedding is RMS-normed without a weight; the logits are scaled and
// tanh-capped. F32 activations, f16 K/V, weights in their file formats.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <gufo/ext/gguf_reader.hpp>
#include <gufo/ext/state.hpp>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "src/models/muse_glimmer/glimmer_config.hpp"
#include "src/models/muse_glimmer/glimmer_weights.hpp"

namespace gufo::mem {
class Region;
class SessionState;
class StateAccount;
}  // namespace gufo::mem

namespace gufo::models::muse_glimmer {

class Engine;

/// The K/V of one sequence: a ring of window + ubatch rows for each sliding
/// layer (position p at row p % rows) and demand-mapped context rows for each
/// global layer, declared through mem::StateDeclaration and allocated by the
/// core.
class Session {
public:
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  [[nodiscard]] std::size_t position() const { return pos_; }
  /// Logits (n_vocab floats, scaled and soft-capped) of the last evaluated
  /// token; empty before any.
  [[nodiscard]] const std::vector<float>& logits() const { return logits_; }
  [[nodiscard]] std::size_t allocated_bytes() const { return bytes_; }
  /// Charges the global layers' K/V pages; null without demand-mapped state.
  [[nodiscard]] std::shared_ptr<mem::StateAccount> account() const;
  /// Before the model writes rows [first, end): backs rows [0, end) (plus
  /// kKvMarginRows) of every context region and makes the pages of the
  /// written rows private where a checkpoint shares them. Throws on failure.
  void BackRows(std::size_t first, std::size_t end);
  /// Rows backed past a frontier, for kernels that read a key tile past it.
  static constexpr std::size_t kKvMarginRows = 64;

private:
  friend class Engine;
  Session() = default;

  struct Layer {
    void* k = nullptr;  // f16 [rows][n_head_kv * head_dim]
    void* v = nullptr;
    std::size_t rows = 0;  // global: max_context; sliding: ring rows
    bool global = false;
  };
  std::size_t pos_ = 0;
  std::size_t bytes_ = 0;
  std::vector<float> logits_;
  std::array<Layer, Config::kLayers> layers_{};
  std::unique_ptr<mem::SessionState> state_;
  std::vector<std::shared_ptr<mem::Region>> regions_;
};

class Engine {
public:
  /// Most tokens of one prefill pass unless Create is given another width.
  static constexpr std::uint32_t kDefaultUbatch = 512;

  /// Binds `reader` (which must outlive the Engine) and uploads its weights.
  /// Null with `*error` set when the file is not Muse Glimmer 1.5 30B, a
  /// matrix uses a storage type the kernels do not take, or device memory
  /// runs out.
  [[nodiscard]] static std::unique_ptr<Engine> Create(
      std::shared_ptr<const core::GgufReader> reader, std::uint32_t max_context,
      std::string* error, std::uint32_t ubatch = kDefaultUbatch);
  ~Engine();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  [[nodiscard]] const Config& config() const { return weights_.config; }
  [[nodiscard]] std::size_t weight_bytes() const { return weight_bytes_; }
  /// Device bytes of the pass activations (one ubatch) and the logits rows.
  [[nodiscard]] std::size_t scratch_bytes() const;
  /// Bytes of one session's state: the demand-mapped pages at full context
  /// where state is demand-mapped, otherwise every buffer's size.
  [[nodiscard]] std::size_t session_bytes() const;
  /// The part of session_bytes() in demand-mapped regions (0 without them).
  [[nodiscard]] std::size_t demand_mapped_bytes() const;
  [[nodiscard]] std::uint32_t max_context() const { return max_context_; }
  [[nodiscard]] std::uint32_t ubatch() const { return ubatch_; }
  /// Rows of one sliding-layer ring: the window plus one ubatch, so a pass
  /// never overwrites a key one of its queries still reads.
  [[nodiscard]] std::uint32_t ring_rows() const {
    return weights_.config.n_swa + ubatch_;
  }

  [[nodiscard]] std::unique_ptr<Session> NewSession();
  void Reset(Session& s);

  /// Receives the logits of `count` consecutive tokens starting at `first`
  /// (index into the `tokens` span of the Forward call): `count x n_vocab`
  /// host floats, scaled and soft-capped.
  using LogitsSink = std::function<void(std::size_t first, std::size_t count,
                                        const float* data)>;

  /// Evaluates `tokens` at the session position in passes of up to ubatch()
  /// tokens (the prefill arithmetic). Afterwards `s.logits()` holds the last
  /// token's logits; with `sink`, every token's logits are also delivered.
  /// Throws std::runtime_error on failure or when the context is exhausted.
  void Forward(Session& s, std::span<const std::int32_t> tokens,
               const LogitsSink& sink = {});
  /// One token through the decode arithmetic (matrix-vector products);
  /// afterwards `s.logits()` holds its logits.
  void Decode(Session& s, std::int32_t token);

  /// Intermediate tensors for comparison with llama.cpp's graph. `wants`
  /// selects names; `write` receives [rows][width] host floats of the rows at
  /// positions [pos0, pos0 + rows). Names are llama.cpp's graph names:
  /// embd_norm and result_norm, and per layer `<kind>-<layer>` for the 2-D
  /// ones: attn_norm, attn_out, attn_gate_proj, attn_gated, attn_o_proj,
  /// attn_post_norm, ffn_inp, ffn_norm, ffn_out, ffn_post_norm and l_out.
  struct TensorTap {
    std::function<bool(const std::string& name)> wants;
    std::function<void(const std::string& name, std::size_t pos0,
                       std::size_t rows, std::size_t width, const float* data)>
        write;
  };
  void SetTap(TensorTap tap) { tap_ = std::move(tap); }

private:
  struct Device;
  struct StateLayout {
    mem::StateDeclaration state{Session::kKvMarginRows};
    std::array<mem::StateBufferId, Config::kLayers> k{}, v{};
  };
  Engine();
  [[nodiscard]] StateLayout DeclareState() const;
  /// One pass of `count` tokens at the session position. `decode` takes the
  /// matrix-vector kernels (count must be 1). With `sink`, every row's
  /// logits go to it (first = `first`); otherwise only the last row's,
  /// into the session.
  void Pass(Session& s, const std::int32_t* tokens, std::size_t count,
            bool decode, std::size_t first, const LogitsSink* sink);
  void Tap(const char* kind, int layer, const float* device, std::size_t pos0,
           std::size_t rows, std::size_t width);

  std::shared_ptr<const core::GgufReader> reader_;
  Weights weights_;
  std::unique_ptr<Device> dev_;
  std::size_t weight_bytes_ = 0;
  std::uint32_t max_context_ = 0;
  std::uint32_t ubatch_ = kDefaultUbatch;
  TensorTap tap_;
  std::vector<float> tap_host_;
};

}  // namespace gufo::models::muse_glimmer
