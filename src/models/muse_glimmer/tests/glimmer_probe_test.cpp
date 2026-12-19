// Configuration, binding and refusal tests on synthetic GGUF headers. No GPU
// and no model file: glimmer_gguf_test covers the real artifact.

#include "src/models/muse_glimmer/glimmer_probe.hpp"

#include <cstdio>
#include <gufo/ext/gguf_reader.hpp>
#include <string>
#include <vector>

#include "src/models/muse_glimmer/glimmer_config.hpp"
#include "src/models/muse_glimmer/glimmer_weights.hpp"
#include "src/models/muse_glimmer/tests/glimmer_gguf_builder.hpp"

namespace {

using namespace gufo::models::muse_glimmer;
using namespace muse_glimmer_test;
using gufo::core::GgmlType;

int g_failures = 0;

#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                  \
      ++g_failures;                                                         \
    }                                                                       \
  } while (false)

const std::string kP = "muse-glimmer";
constexpr std::uint32_t kLayers = 52;
constexpr std::uint64_t kEmbd = 6656;
constexpr std::uint64_t kVocab = 202048;

std::vector<bool> SlidingPattern() {
  std::vector<bool> swa(kLayers);
  for (std::uint32_t il = 0; il < kLayers; ++il) {
    swa[il] = il % 4 != 3;
  }
  return swa;
}

std::vector<Kv> ValidMeta() {
  return {
      {"general.architecture", kP},
      {kP + ".block_count", kLayers},
      {kP + ".context_length", 1048576U},
      {kP + ".embedding_length", 6656U},
      {kP + ".feed_forward_length", 19968U},
      {kP + ".attention.head_count", 32U},
      {kP + ".attention.head_count_kv", 2U},
      {kP + ".rope.freq_base", 500000.0F},
      {kP + ".attention.layer_norm_rms_epsilon", 1e-5F},
      {kP + ".attention.key_length", 128U},
      {kP + ".attention.value_length", 128U},
      {kP + ".final_logit_softcapping", 20.0F},
      {kP + ".logit_scale", 0.19611613F},
      {kP + ".attention.sliding_window", 2048U},
      {kP + ".attention.sliding_window_pattern", BoolArray{SlidingPattern()}},
      {"tokenizer.ggml.model", std::string("gpt2")},
      {"tokenizer.ggml.pre", std::string("inkling2")},
      {"tokenizer.ggml.tokens", StringArray{std::vector<std::string>(kVocab)}},
  };
}

std::vector<Kv> With(std::vector<Kv> kv, const std::string& key, Value value) {
  for (auto& entry : kv) {
    if (entry.key == key) {
      entry.value = std::move(value);
      return kv;
    }
  }
  kv.push_back({key, std::move(value)});
  return kv;
}

std::vector<Kv> Without(std::vector<Kv> kv, const std::string& key) {
  std::erase_if(kv, [&](const Kv& e) { return e.key == key; });
  return kv;
}

/// Every tensor of the 30B layout: Q4_K matrices, F32 norms (731 tensors).
std::vector<TensorSpec> ValidTensors() {
  const auto q4k = GgmlType::kQ4_K;
  const auto f32 = GgmlType::kF32;
  std::vector<TensorSpec> t = {
      {"token_embd.weight", {kEmbd, kVocab}, q4k},
      {"output_norm.weight", {kEmbd}, f32},
      {"output.weight", {kEmbd, kVocab}, q4k},
  };
  for (std::uint32_t il = 0; il < kLayers; ++il) {
    const auto b = "blk." + std::to_string(il) + ".";
    const std::vector<TensorSpec> layer = {
        {b + "attn_norm.weight", {kEmbd}, f32},
        {b + "attn_q.weight", {kEmbd, 4096}, q4k},
        {b + "attn_k.weight", {kEmbd, 256}, q4k},
        {b + "attn_v.weight", {kEmbd, 256}, q4k},
        {b + "attn_q_norm.weight", {128}, f32},
        {b + "attn_k_norm.weight", {128}, f32},
        {b + "attn_gate.weight", {kEmbd, 4096}, q4k},
        {b + "attn_output.weight", {4096, kEmbd}, q4k},
        {b + "post_attention_norm.weight", {kEmbd}, f32},
        {b + "ffn_norm.weight", {kEmbd}, f32},
        {b + "ffn_gate.weight", {kEmbd, 19968}, q4k},
        {b + "ffn_up.weight", {kEmbd, 19968}, q4k},
        {b + "ffn_down.weight", {19968, kEmbd}, q4k},
        {b + "post_ffw_norm.weight", {kEmbd}, f32},
    };
    t.insert(t.end(), layer.begin(), layer.end());
  }
  return t;
}

std::vector<TensorSpec> Replace(std::vector<TensorSpec> tensors,
                                const TensorSpec& tensor) {
  for (auto& t : tensors) {
    if (t.name == tensor.name) {
      t = tensor;
    }
  }
  return tensors;
}

std::vector<TensorSpec> Drop(std::vector<TensorSpec> tensors,
                             const std::string& name) {
  std::erase_if(tensors, [&](const TensorSpec& t) { return t.name == name; });
  return tensors;
}

/// Probes a synthetic file; returns the refusal reason ("" when accepted).
std::string Probe(const std::vector<Kv>& kv,
                  const std::vector<TensorSpec>& tensors = {}) {
  const TempGguf file(kv, tensors);
  if (file.reader() == nullptr) {
    return "reader: " + file.error();
  }
  std::string reason;
  return ProbeGlimmerGguf(*file.reader(), &reason) ? "" : reason;
}

bool Has(const std::string& text, const std::string& part) {
  const bool found = text.find(part) != std::string::npos;
  if (!found) {
    std::fprintf(stderr, "  reason '%s' lacks '%s'\n", text.c_str(),
                 part.c_str());
  }
  return found;
}

/// Metadata alone passes the configuration up to the first tensor lookup.
constexpr const char* kMetadataAccepted = "missing tensor token_embd.weight";

void TestValidLayout() {
  const TempGguf file(ValidMeta(), ValidTensors());
  CHECK(file.reader() != nullptr);
  if (file.reader() == nullptr) {
    std::fprintf(stderr, "  reader: %s\n", file.error().c_str());
    return;
  }
  std::string why;
  const auto weights = Weights::Bind(*file.reader(), &why);
  CHECK(weights.has_value());
  if (!weights) {
    std::fprintf(stderr, "  bind: %s\n", why.c_str());
    return;
  }
  const auto& c = weights->config;
  CHECK(c.n_layer == 52 && c.n_embd == 6656 && c.n_ff == 19968);
  CHECK(c.n_head == 32 && c.n_head_kv == 2 && c.head_dim == 128);
  CHECK(c.n_vocab == 202048 && c.n_swa == 2048 && c.n_ctx_train == 1048576);
  CHECK(c.rope_freq_base_swa == 500000.0F);  // falls back to rope.freq_base
  CHECK(c.rms_eps == 1e-5F && c.logit_softcap == 20.0F);
  CHECK(c.logit_scale == 0.19611613F);
  std::uint32_t globals = 0;
  for (std::uint32_t il = 0; il < kLayers; ++il) {
    CHECK(c.global_layer[il] == (il % 4 == 3));
    globals += c.global_layer[il] ? 1 : 0;
  }
  CHECK(globals == 13);
  std::size_t count = 0;
  ForEachTensor(*weights, [&](const std::string& name, const Tensor& t) {
    ++count;
    CHECK(static_cast<bool>(t));
    CHECK(file.reader()->FindTensor(name)->data == t.data);
  });
  CHECK(count == 731);
  CHECK(weights->layers[51].ffn_down.ne[0] == 19968 &&
        weights->layers[51].ffn_down.ne[1] == kEmbd);
  CHECK(weights->layers[0].attn_q_norm.type == GgmlType::kF32);
  CHECK(weights->layers[0].attn_q_norm.size_bytes == 128 * 4);
  // An explicit sliding-window base equal to the global one is accepted.
  CHECK(Probe(With(ValidMeta(), kP + ".rope.freq_base_swa", 500000.0F),
              ValidTensors())
            .empty());
  // Head counts may also be stored per layer.
  CHECK(Has(Probe(With(ValidMeta(), kP + ".attention.head_count_kv",
                       U32Array{std::vector<std::uint32_t>(kLayers, 2)})),
            kMetadataAccepted));
}

void TestMetadataRefusals() {
  const auto meta = ValidMeta();
  CHECK(Has(Probe(meta), kMetadataAccepted));
  CHECK(Has(Probe(With(meta, "general.architecture", std::string("llama"))),
            "architecture 'llama' is not muse-glimmer"));
  CHECK(Has(Probe(Without(meta, "general.architecture")),
            "general.architecture is missing"));
  CHECK(Has(Probe(With(meta, kP + ".block_count", 48U)),
            "muse-glimmer.block_count is 48, expected 52"));
  CHECK(Has(Probe(With(meta, kP + ".embedding_length", 4096U)),
            "muse-glimmer.embedding_length is 4096, expected 6656"));
  CHECK(Has(Probe(With(meta, kP + ".feed_forward_length", 16384U)),
            "muse-glimmer.feed_forward_length is 16384"));
  CHECK(Has(Probe(Without(meta, kP + ".context_length")),
            "muse-glimmer.context_length is missing"));
  CHECK(Has(Probe(With(meta, kP + ".attention.key_length", 256U)),
            "muse-glimmer.attention.key_length is 256, expected 128"));
  CHECK(Has(Probe(With(meta, kP + ".attention.sliding_window", 4096U)),
            "muse-glimmer.attention.sliding_window is 4096"));
  CHECK(Has(Probe(With(meta, kP + ".rope.freq_base", 10000.0F)),
            "muse-glimmer.rope.freq_base is 10000"));
  CHECK(Has(Probe(With(meta, kP + ".rope.freq_base_swa", 10000.0F)),
            "muse-glimmer.rope.freq_base_swa is 10000"));
  CHECK(Has(Probe(With(meta, kP + ".attention.layer_norm_rms_epsilon", 1e-6F)),
            "muse-glimmer.attention.layer_norm_rms_epsilon is 0.000001"));
  CHECK(Has(Probe(With(meta, kP + ".final_logit_softcapping", 30.0F)),
            "muse-glimmer.final_logit_softcapping is 30"));
  CHECK(Has(Probe(Without(meta, kP + ".logit_scale")),
            "muse-glimmer.logit_scale is missing"));
  CHECK(Has(Probe(With(meta, "tokenizer.ggml.pre", std::string("qwen2"))),
            "tokenizer.ggml.pre is 'qwen2', expected 'inkling2'"));
  CHECK(Has(Probe(With(meta, "tokenizer.ggml.model", std::string("llama"))),
            "tokenizer.ggml.model is 'llama', expected 'gpt2'"));
}

void TestHeadCountRefusals() {
  const auto meta = ValidMeta();
  CHECK(Has(Probe(With(meta, kP + ".attention.head_count", 16U)),
            "muse-glimmer.attention.head_count is 16, expected 32"));
  CHECK(Has(Probe(With(meta, kP + ".attention.head_count_kv", 4U)),
            "muse-glimmer.attention.head_count_kv is 4, expected 2"));
  CHECK(Has(Probe(Without(meta, kP + ".attention.head_count_kv")),
            "muse-glimmer.attention.head_count_kv is missing"));
  auto kv_heads = std::vector<std::uint32_t>(kLayers, 2);
  kv_heads[7] = 8;
  CHECK(Has(
      Probe(With(meta, kP + ".attention.head_count_kv", U32Array{kv_heads})),
      "head_count_kv holds 8 at layer 7, expected 2"));
  CHECK(Has(Probe(With(meta, kP + ".attention.head_count",
                       U32Array{std::vector<std::uint32_t>(51, 32)})),
            "head_count has 51 entries, expected 52"));
}

void TestPatternRefusals() {
  const auto key = kP + ".attention.sliding_window_pattern";
  auto swa = SlidingPattern();
  swa[4] = false;
  CHECK(Has(Probe(With(ValidMeta(), key, BoolArray{swa})),
            "sliding_window_pattern marks layer 4 as global"));
  swa = SlidingPattern();
  swa[51] = true;
  CHECK(Has(Probe(With(ValidMeta(), key, BoolArray{swa})),
            "marks layer 51 as sliding-window"));
  swa = SlidingPattern();
  swa.pop_back();
  CHECK(Has(Probe(With(ValidMeta(), key, BoolArray{swa})),
            "sliding_window_pattern has 51 entries, expected 52"));
  CHECK(Has(Probe(Without(ValidMeta(), key)),
            "sliding_window_pattern is missing"));
  // Every layer sliding (no global layers) is refused at layer 3.
  CHECK(Has(Probe(With(ValidMeta(), key,
                       BoolArray{std::vector<bool>(kLayers, true)})),
            "marks layer 3 as sliding-window"));
}

void TestTensorRefusals() {
  const auto meta = ValidMeta();
  const auto tensors = ValidTensors();
  CHECK(Has(Probe(meta, Drop(tensors, "blk.17.attn_gate.weight")),
            "missing tensor blk.17.attn_gate.weight"));
  CHECK(Has(Probe(meta, Drop(tensors, "output.weight")),
            "missing tensor output.weight"));
  CHECK(Has(Probe(meta, Drop(tensors, "blk.51.post_ffw_norm.weight")),
            "missing tensor blk.51.post_ffw_norm.weight"));
  CHECK(Has(Probe(meta, Replace(tensors, {"blk.5.attn_k.weight",
                                          {kEmbd, 512},
                                          GgmlType::kQ4_K})),
            "blk.5.attn_k.weight has shape [6656, 512], expected [6656, 256]"));
  CHECK(Has(
      Probe(meta, Replace(tensors,
                          {"blk.9.attn_q_norm.weight", {256}, GgmlType::kF32})),
      "blk.9.attn_q_norm.weight has shape [256], expected [128]"));
  CHECK(Has(Probe(meta, Replace(tensors, {"blk.2.ffn_down.weight",
                                          {kEmbd, 19968},
                                          GgmlType::kQ4_K})),
            "blk.2.ffn_down.weight has shape [6656, 19968], expected "
            "[19968, 6656]"));
  CHECK(Has(Probe(meta, {{"token_embd.weight", {kEmbd, 8}, GgmlType::kQ4_K}}),
            "token_embd.weight has shape [6656, 8], expected [6656, 202048]"));
  CHECK(Has(
      Probe(meta, Replace(tensors,
                          {"blk.0.attn_norm.weight", {kEmbd}, GgmlType::kF16})),
      "blk.0.attn_norm.weight is F16, expected F32"));
  CHECK(Has(Probe(meta, Replace(tensors, {"blk.3.attn_v.weight",
                                          {kEmbd, 256},
                                          GgmlType::kQ4_0})),
            "blk.3.attn_v.weight is Q4_0, not an allowed weight type"));
  auto extra = tensors;
  extra.push_back({"blk.52.attn_norm.weight", {kEmbd}, GgmlType::kF32});
  CHECK(Has(Probe(meta, extra), "unexpected tensor blk.52.attn_norm.weight"));
  // The tokenizer must cover exactly the embedding rows.
  CHECK(Has(Probe(With(meta, "tokenizer.ggml.tokens",
                       StringArray{std::vector<std::string>(10)}),
                  tensors),
            "tokenizer.ggml.tokens has 10 entries, expected 202048"));
}

}  // namespace

int main() {
  TestValidLayout();
  TestMetadataRefusals();
  TestHeadCountRefusals();
  TestPatternRefusals();
  TestTensorRefusals();
  if (g_failures == 0) {
    std::puts("muse_glimmer probe test: OK");
  }
  return g_failures == 0 ? 0 : 1;
}
