#include "src/models/muse_glimmer/glimmer_weights.hpp"

#include <algorithm>
#include <span>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gufo::models::muse_glimmer {
namespace {

using Dims = std::vector<std::uint64_t>;

enum class Kind {
  kNorm,    // F32
  kMatrix,  // IsMatrixType
};

struct Field {
  std::string_view suffix;  // after `blk.N.`
  Tensor LayerWeights::* member;
  Kind kind;
  Dims (*shape)(const Config&);
};

#define SHAPE(...) [](const Config& c) -> Dims { return Dims{__VA_ARGS__}; }

// ggml order: ne[0] is the contiguous input dimension.
const Field kFields[] = {
    {"attn_norm.weight", &LayerWeights::attn_norm, Kind::kNorm,
     SHAPE(c.n_embd)},
    {"attn_q.weight", &LayerWeights::attn_q, Kind::kMatrix,
     SHAPE(c.n_embd, c.QueryWidth())},
    {"attn_k.weight", &LayerWeights::attn_k, Kind::kMatrix,
     SHAPE(c.n_embd, c.KvWidth())},
    {"attn_v.weight", &LayerWeights::attn_v, Kind::kMatrix,
     SHAPE(c.n_embd, c.KvWidth())},
    {"attn_q_norm.weight", &LayerWeights::attn_q_norm, Kind::kNorm,
     SHAPE(c.head_dim)},
    {"attn_k_norm.weight", &LayerWeights::attn_k_norm, Kind::kNorm,
     SHAPE(c.head_dim)},
    {"attn_gate.weight", &LayerWeights::attn_gate, Kind::kMatrix,
     SHAPE(c.n_embd, c.QueryWidth())},
    {"attn_output.weight", &LayerWeights::attn_output, Kind::kMatrix,
     SHAPE(c.QueryWidth(), c.n_embd)},
    {"post_attention_norm.weight", &LayerWeights::post_attention_norm,
     Kind::kNorm, SHAPE(c.n_embd)},
    {"ffn_norm.weight", &LayerWeights::ffn_norm, Kind::kNorm, SHAPE(c.n_embd)},
    {"ffn_gate.weight", &LayerWeights::ffn_gate, Kind::kMatrix,
     SHAPE(c.n_embd, c.n_ff)},
    {"ffn_up.weight", &LayerWeights::ffn_up, Kind::kMatrix,
     SHAPE(c.n_embd, c.n_ff)},
    {"ffn_down.weight", &LayerWeights::ffn_down, Kind::kMatrix,
     SHAPE(c.n_ff, c.n_embd)},
    {"post_ffw_norm.weight", &LayerWeights::post_ffw_norm, Kind::kNorm,
     SHAPE(c.n_embd)},
};
#undef SHAPE

struct Global {
  std::string_view name;
  Tensor Weights::* member;
  Kind kind;
};

const Global kGlobals[] = {
    {"token_embd.weight", &Weights::token_embd, Kind::kMatrix},
    {"output.weight", &Weights::output, Kind::kMatrix},
    {"output_norm.weight", &Weights::output_norm, Kind::kNorm},
};

Dims GlobalShape(const Config& c, Kind kind) {
  return kind == Kind::kNorm ? Dims{c.n_embd} : Dims{c.n_embd, c.n_vocab};
}

std::string TypeLabel(core::GgmlType type) {
  const auto name = core::ToString(type);
  return name == "UNKNOWN"
             ? "type " + std::to_string(static_cast<unsigned>(type))
             : std::string(name);
}

std::string ShapeText(std::span<const std::uint64_t> ne) {
  std::string text = "[";
  for (const auto d : ne) {
    text += (text.size() > 1 ? ", " : "") + std::to_string(d);
  }
  return text + "]";
}

std::string Blk(std::uint32_t il, std::string_view suffix) {
  return "blk." + std::to_string(il) + "." + std::string(suffix);
}

class Binder {
public:
  explicit Binder(const core::GgufReader& reader) : reader_(reader) {}

  [[nodiscard]] const std::string& why() const { return why_; }

  /// Finds `name`, checks type and shape, fills `out`.
  bool Take(Tensor& out, const std::string& name, Kind kind, const Dims& ne) {
    const auto* info = reader_.FindTensor(name);
    if (info == nullptr) {
      return Fail("missing tensor " + name);
    }
    const auto type = info->type;
    if (kind == Kind::kNorm ? type != core::GgmlType::kF32
                            : !IsMatrixType(type)) {
      return Fail(name + " is " + TypeLabel(type) + ", " +
                  (kind == Kind::kNorm ? "expected F32"
                                       : "not an allowed weight type"));
    }
    if (info->dimensions != ne) {
      return Fail(name + " has shape " + ShapeText(info->dimensions) +
                  ", expected " + ShapeText(ne));
    }
    if (!info->sized) {
      return Fail(name + " (" + TypeLabel(type) + ") cannot be sized");
    }
    out.type = type;
    out.data = info->data;
    out.size_bytes = info->size_bytes;
    out.n_dims = static_cast<std::uint32_t>(ne.size());
    std::ranges::copy(ne, out.ne.begin());
    claimed_.insert(info->name);
    return true;
  }

  /// Reports the first tensor of the file that nothing claimed.
  bool CheckAllClaimed() {
    for (const auto& tensor : reader_.GetTensors()) {
      if (!claimed_.contains(tensor.name)) {
        return Fail("unexpected tensor " + std::string(tensor.name));
      }
    }
    return true;
  }

  bool Fail(std::string message) {
    if (why_.empty()) {
      why_ = std::move(message);
    }
    return false;
  }

private:
  const core::GgufReader& reader_;
  std::unordered_set<std::string_view> claimed_;
  std::string why_;
};

}  // namespace

std::optional<Weights> Weights::Bind(const core::GgufReader& reader,
                                     std::string* why) {
  Weights w;
  Binder b(reader);
  const auto report = [&]() -> std::optional<Weights> {
    if (why != nullptr) {
      *why = b.why();
    }
    return std::nullopt;
  };
  std::string config_why;
  if (!ParseConfig(reader, &w.config, &config_why)) {
    b.Fail(std::move(config_why));
    return report();
  }
  const auto& c = w.config;
  for (const auto& g : kGlobals) {
    if (!b.Take(w.*g.member, std::string(g.name), g.kind,
                GlobalShape(c, g.kind))) {
      return report();
    }
  }
  for (std::uint32_t il = 0; il < c.n_layer; ++il) {
    for (const auto& f : kFields) {
      if (!b.Take(w.layers[il].*f.member, Blk(il, f.suffix), f.kind,
                  f.shape(c))) {
        return report();
      }
    }
  }
  if (!b.CheckAllClaimed()) {
    return report();
  }
  return w;
}

void ForEachTensor(
    const Weights& w,
    const std::function<void(const std::string&, const Tensor&)>& fn) {
  for (const auto& g : kGlobals) {
    fn(std::string(g.name), w.*g.member);
  }
  for (std::uint32_t il = 0; il < w.layers.size(); ++il) {
    for (const auto& f : kFields) {
      fn(Blk(il, f.suffix), w.layers[il].*f.member);
    }
  }
}

}  // namespace gufo::models::muse_glimmer
