#include "src/models/muse_glimmer/glimmer_config.hpp"

#include <cmath>
#include <optional>
#include <string_view>
#include <variant>
#include <vector>

namespace gufo::models::muse_glimmer {
namespace {

constexpr std::string_view kArch = "muse-glimmer";

/// Collects the first mismatch while a file is checked field by field.
class Checker {
public:
  explicit Checker(const core::GgufReader& reader) : reader_(reader) {}

  [[nodiscard]] bool ok() const { return why_.empty(); }
  [[nodiscard]] const std::string& why() const { return why_; }

  void Fail(std::string message) {
    if (why_.empty()) {
      why_ = std::move(message);
    }
  }

  static std::string Key(std::string_view key) {
    return std::string(kArch) + "." + std::string(key);
  }

  /// `<arch>.<key>` must be the unsigned integer `expected`.
  void Expect(std::string_view key, std::uint32_t expected) {
    const auto name = Key(key);
    const auto value = reader_.GetMetadataUint32(name);
    if (!value) {
      Fail(name + " is missing");
    } else if (*value != expected) {
      Fail(name + " is " + std::to_string(*value) + ", expected " +
           std::to_string(expected));
    }
  }

  /// `<arch>.<key>` must be the float `expected` (float32 storage
  /// tolerance). Returns the stored value, or `expected` after a failure.
  float ExpectFloat(std::string_view key, float expected) {
    const auto name = Key(key);
    return Matches(name, reader_.GetMetadataFloat32(name), expected);
  }

  /// Like `ExpectFloat`, but an absent `key` takes the value of `fallback`.
  float ExpectFloatOr(std::string_view key, float fallback, float expected) {
    const auto name = Key(key);
    const auto value = reader_.GetMetadataFloat32(name);
    return value ? Matches(name, value, expected) : fallback;
  }

  /// A per-layer count: one unsigned integer, or one entry per layer that
  /// all hold `expected`.
  void ExpectPerLayer(std::string_view key, std::size_t layers,
                      std::uint32_t expected) {
    const auto name = Key(key);
    const auto* meta = reader_.FindMetadata(name);
    if (meta == nullptr) {
      Fail(name + " is missing");
      return;
    }
    if (const auto value = reader_.GetMetadataUint32(name)) {
      if (*value != expected) {
        Fail(name + " is " + std::to_string(*value) + ", expected " +
             std::to_string(expected));
      }
      return;
    }
    const auto values = Array(key);
    if (!ok()) {
      return;
    }
    if (values.size() != layers) {
      Fail(name + " has " + std::to_string(values.size()) +
           " entries, expected " + std::to_string(layers));
      return;
    }
    for (std::size_t il = 0; il < values.size(); ++il) {
      if (values[il] != expected) {
        Fail(name + " holds " + std::to_string(values[il]) + " at layer " +
             std::to_string(il) + ", expected " + std::to_string(expected) +
             " everywhere");
        return;
      }
    }
  }

  /// An integer or boolean array as unsigned numbers.
  std::vector<std::uint64_t> Array(std::string_view key) {
    const auto name = Key(key);
    const auto* meta = reader_.FindMetadata(name);
    if (meta == nullptr) {
      Fail(name + " is missing");
      return {};
    }
    if (const auto* values =
            std::get_if<std::vector<std::uint64_t>>(&meta->value)) {
      return *values;
    }
    if (const auto* values =
            std::get_if<std::vector<std::int64_t>>(&meta->value)) {
      // Negative entries wrap to huge values and never match.
      return {values->begin(), values->end()};
    }
    Fail(name + " is not an integer or boolean array");
    return {};
  }

  /// Global string `key` must be `expected`.
  void ExpectString(const std::string& key, std::string_view expected) {
    const auto value = reader_.GetMetadataString(key);
    if (!value) {
      Fail(key + " is missing");
    } else if (*value != expected) {
      Fail(key + " is '" + std::string(*value) + "', expected '" +
           std::string(expected) + "'");
    }
  }

private:
  float Matches(const std::string& name, std::optional<float> value,
                float expected) {
    if (!value) {
      Fail(name + " is missing");
      return expected;
    }
    if (!(std::fabs(*value - expected) <= 1e-5F * std::fabs(expected))) {
      Fail(name + " is " + std::to_string(*value) + ", expected " +
           std::to_string(expected));
      return expected;
    }
    return *value;
  }

  const core::GgufReader& reader_;
  std::string why_;
};

}  // namespace

bool ParseConfig(const core::GgufReader& reader, Config* out,
                 std::string* why) {
  const auto fail = [&](std::string message) {
    if (why != nullptr) {
      *why = std::move(message);
    }
    return false;
  };
  const auto arch = reader.GetMetadataString("general.architecture");
  if (!arch) {
    return fail("general.architecture is missing");
  }
  if (*arch != kArch) {
    return fail("architecture '" + std::string(*arch) + "' is not " +
                std::string(kArch));
  }
  Config config;
  Checker c(reader);

  c.Expect("block_count", config.n_layer);
  c.Expect("context_length", config.n_ctx_train);
  c.Expect("embedding_length", config.n_embd);
  c.Expect("feed_forward_length", config.n_ff);
  c.ExpectPerLayer("attention.head_count", config.n_layer, config.n_head);
  c.ExpectPerLayer("attention.head_count_kv", config.n_layer, config.n_head_kv);
  c.Expect("attention.key_length", config.head_dim);
  c.Expect("attention.value_length", config.head_dim);
  c.Expect("attention.sliding_window", config.n_swa);
  const auto base = c.ExpectFloat("rope.freq_base", config.rope_freq_base_swa);
  config.rope_freq_base_swa =
      c.ExpectFloatOr("rope.freq_base_swa", base, config.rope_freq_base_swa);
  config.rms_eps =
      c.ExpectFloat("attention.layer_norm_rms_epsilon", config.rms_eps);
  config.logit_softcap =
      c.ExpectFloat("final_logit_softcapping", config.logit_softcap);
  config.logit_scale = c.ExpectFloat("logit_scale", config.logit_scale);
  c.ExpectString("tokenizer.ggml.model", "gpt2");
  c.ExpectString("tokenizer.ggml.pre", "inkling2");

  const auto pattern = c.Array("attention.sliding_window_pattern");
  if (c.ok() && pattern.size() != config.n_layer) {
    c.Fail(Checker::Key("attention.sliding_window_pattern") + " has " +
           std::to_string(pattern.size()) + " entries, expected " +
           std::to_string(config.n_layer));
  }
  if (!c.ok()) {
    return fail(c.why());
  }
  // The pattern is true for sliding-window layers, so a global layer is
  // `false`.
  for (std::uint32_t il = 0; il < config.n_layer; ++il) {
    const bool global = pattern[il] == 0;
    const bool expected =
        il % Config::kGlobalPeriod == Config::kGlobalPeriod - 1;
    if (global != expected) {
      return fail(Checker::Key("attention.sliding_window_pattern") +
                  " marks layer " + std::to_string(il) +
                  (global ? " as global" : " as sliding-window") +
                  "; expected global layers exactly at il % 4 == 3");
    }
    config.global_layer[il] = global;
  }

  // The vocabulary is the row count of the embedding, and the tokenizer
  // must cover exactly those rows.
  const auto* embd = reader.FindTensor("token_embd.weight");
  if (embd == nullptr) {
    return fail("missing tensor token_embd.weight");
  }
  if (embd->dimensions.size() != 2 || embd->dimensions[0] != config.n_embd ||
      embd->dimensions[1] != config.n_vocab) {
    std::string shape;
    for (const auto d : embd->dimensions) {
      shape += (shape.empty() ? "" : ", ") + std::to_string(d);
    }
    return fail("token_embd.weight has shape [" + shape + "], expected [" +
                std::to_string(config.n_embd) + ", " +
                std::to_string(config.n_vocab) + "]");
  }
  const auto* tokens = reader.FindMetadata("tokenizer.ggml.tokens");
  const auto* list =
      tokens == nullptr
          ? nullptr
          : std::get_if<std::vector<std::string_view>>(&tokens->value);
  if (list == nullptr) {
    return fail("tokenizer.ggml.tokens is missing or not a string array");
  }
  if (list->size() != config.n_vocab) {
    return fail("tokenizer.ggml.tokens has " + std::to_string(list->size()) +
                " entries, expected " + std::to_string(config.n_vocab) +
                " (rows of token_embd.weight)");
  }
  if (out != nullptr) {
    *out = config;
  }
  return true;
}

}  // namespace gufo::models::muse_glimmer
