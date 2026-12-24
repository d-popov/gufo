#include "src/models/muse_glimmer/glimmer_engine.hpp"

#include <hip/hip_runtime.h>

#include <algorithm>
#include <cmath>
#include <gufo/ext/experimental/state_memory.hpp>
#include <gufo/ext/experimental/weight_upload.hpp>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#include "src/families/qwen/kernels/ops/gemm.hpp"
#include "src/families/qwen/kernels/ops/norm_residual.hpp"
#include "src/families/qwen/kernels/ops/prefill_fp16.hpp"
#include "src/families/qwen/kernels/ops/swiglu.hpp"
#include "src/families/qwen/kernels/ops/token.hpp"
#include "src/models/muse_glimmer/hip/glimmer_kernels.hpp"

namespace gufo::models::muse_glimmer {
namespace {

namespace kk = ::gufo::models::muse_glimmer::hip;

/// Rows of the output head per GEMM when every token's logits are wanted.
constexpr std::size_t kLogitRows = 64;

void Check(hipError_t e, const char* what) {
  if (e != hipSuccess)
    throw std::runtime_error(std::string("muse_glimmer: ") + what + ": " +
                             hipGetErrorString(e));
}

void* AllocDevice(std::size_t bytes, const std::string& what) {
  void* p = nullptr;
  const hipError_t e = hipMalloc(&p, std::max<std::size_t>(bytes, 1));
  if (e != hipSuccess || p == nullptr) {
    (void)hipGetLastError();
    throw std::runtime_error(
        "muse_glimmer: cannot allocate " + what + " (" + std::to_string(bytes) +
        " bytes of device memory): " + hipGetErrorString(e));
  }
  return p;
}

/// Matrix storage types both the decode GEMV and the prefill GEMM of the
/// Qwen family kernels decode in-kernel.
bool KernelMatrixType(core::GgmlType type) {
  switch (type) {
    case core::GgmlType::kQ3_K:
    case core::GgmlType::kQ4_K:
    case core::GgmlType::kQ5_K:
    case core::GgmlType::kQ6_K:
    case core::GgmlType::kQ8_0:
      return true;
    default:
      return false;
  }
}

/// A bound matrix on the device.
struct Mat {
  const void* w = nullptr;
  core::GgmlType type = core::GgmlType::kF32;
};

struct DeviceLayer {
  const float* attn_norm = nullptr;
  Mat q, k, v, gate, o;
  const float* q_norm = nullptr;
  const float* k_norm = nullptr;
  const float* post_attn_norm = nullptr;
  const float* ffn_norm = nullptr;
  Mat ffn_gate, ffn_up, ffn_down;
  const float* post_ffn_norm = nullptr;
};

}  // namespace

/// Device weights and the activations of one pass.
struct Engine::Device {
  ~Device() {
    for (void* p : allocations)
      (void)hipFree(p);
    if (stream != nullptr)
      (void)hipStreamDestroy(stream);
  }
  float* Floats(std::size_t n, const char* what) {
    allocations.push_back(AllocDevice(n * sizeof(float), what));
    return static_cast<float*>(allocations.back());
  }

  hipStream_t stream = nullptr;
  std::vector<void*> allocations;
  std::size_t scratch_bytes = 0;
  // Weights
  Mat token_embd, output;
  const float* output_norm = nullptr;
  std::array<DeviceLayer, Config::kLayers> layers{};
  // Activations, [ubatch][width] F32 unless noted.
  std::uint32_t* ids = nullptr;
  float *x = nullptr, *cur = nullptr, *o = nullptr;  // n_embd
  void* h16 = nullptr;                               // f16, max width
  float *q = nullptr, *qn = nullptr, *att = nullptr, *gate = nullptr;  // q
  float *k = nullptr, *kn = nullptr, *v = nullptr;                     // kv
  float *ffg = nullptr, *ffu = nullptr;                                // n_ff
  float* logits = nullptr;  // [kLogitRows][n_vocab]
  std::vector<float> host_logits;
};

Session::~Session() = default;

std::shared_ptr<mem::StateAccount> Session::account() const {
  return state_ ? state_->account() : nullptr;
}

void Session::BackRows(std::size_t first, std::size_t end) {
  std::string error;
  for (const auto& region : regions_)
    if (!region->Ensure(end + kKvMarginRows, &error))
      throw std::runtime_error("muse_glimmer: cannot back K/V rows: " + error);
  if (regions_.empty())
    return;
  // Appends keep the rows before `first`; pages a checkpoint shares are
  // copied only where the write lands in them. One barrier for every region.
  for (const auto& region : regions_)
    if (!region->PrepareWrite(first, end, first, &error))
      throw std::runtime_error("muse_glimmer: cannot prepare K/V rows: " +
                               error);
  if (!regions_.front()->SettleRemaps(&error))
    throw std::runtime_error("muse_glimmer: cannot settle K/V pages: " + error);
}

Engine::Engine() = default;
Engine::~Engine() = default;

std::unique_ptr<Engine> Engine::Create(
    std::shared_ptr<const core::GgufReader> reader, std::uint32_t max_context,
    std::string* error, std::uint32_t ubatch) {
  try {
    std::string why;
    auto bound = Weights::Bind(*reader, &why);
    if (!bound) {
      if (error)
        *error = "muse_glimmer: " + why;
      return nullptr;
    }
    std::string refused;
    ForEachTensor(*bound, [&](const std::string& name, const Tensor& t) {
      if (refused.empty() && t.type != core::GgmlType::kF32 &&
          !KernelMatrixType(t.type))
        refused = name + " is " + std::string(core::ToString(t.type)) +
                  "; the kernels take Q3_K, Q4_K, Q5_K, Q6_K and Q8_0";
    });
    if (!refused.empty()) {
      if (error)
        *error = "muse_glimmer: " + refused;
      return nullptr;
    }
    if (max_context == 0 || ubatch == 0) {
      if (error)
        *error = "muse_glimmer: context and ubatch must be positive";
      return nullptr;
    }
    auto e = std::unique_ptr<Engine>(new Engine());
    e->weights_ = std::move(*bound);
    e->reader_ = std::move(reader);
    e->max_context_ = max_context;
    e->ubatch_ = std::min(ubatch, max_context);
    e->dev_ = std::make_unique<Device>();
    Device& d = *e->dev_;
    // A blocking stream: it orders after the legacy-stream work the core's
    // state allocation and page remaps issue.
    Check(hipStreamCreate(&d.stream), "stream");

    // Weights: one allocation per bound tensor, streamed from the file.
    auto upload =
        ::gufo::hip::WeightUpload::Create(e->reader_->GetMappedRegions(), &why);
    if (!upload)
      throw std::runtime_error("muse_glimmer: weight upload: " + why);
    std::unordered_map<const void*, void*> device_of;
    bool ok = true;
    try {
      ForEachTensor(e->weights_, [&](const std::string& name, const Tensor& t) {
        if (!ok)
          return;
        void* p = AllocDevice(t.size_bytes, name);
        d.allocations.push_back(p);
        device_of[t.data] = p;
        e->weight_bytes_ += t.size_bytes;
        ok = upload->CopyMapped(t.data, t.size_bytes, p, &why);
      });
    } catch (...) {
      (void)upload->Finish(&why);  // queued copies still target allocations
      throw;
    }
    // Finish waits for every queued copy, also after a failed one.
    if (!upload->Finish(&why) || !ok)
      throw std::runtime_error("muse_glimmer: weight upload: " + why);
    const auto mat = [&](const Tensor& t) {
      return Mat{device_of.at(t.data), t.type};
    };
    const auto vec = [&](const Tensor& t) {
      return static_cast<const float*>(device_of.at(t.data));
    };
    d.token_embd = mat(e->weights_.token_embd);
    d.output = mat(e->weights_.output);
    d.output_norm = vec(e->weights_.output_norm);
    for (std::size_t il = 0; il < Config::kLayers; ++il) {
      const LayerWeights& w = e->weights_.layers[il];
      DeviceLayer& l = d.layers[il];
      l.attn_norm = vec(w.attn_norm);
      l.q = mat(w.attn_q);
      l.k = mat(w.attn_k);
      l.v = mat(w.attn_v);
      l.gate = mat(w.attn_gate);
      l.o = mat(w.attn_output);
      l.q_norm = vec(w.attn_q_norm);
      l.k_norm = vec(w.attn_k_norm);
      l.post_attn_norm = vec(w.post_attention_norm);
      l.ffn_norm = vec(w.ffn_norm);
      l.ffn_gate = mat(w.ffn_gate);
      l.ffn_up = mat(w.ffn_up);
      l.ffn_down = mat(w.ffn_down);
      l.post_ffn_norm = vec(w.post_ffw_norm);
    }

    // Activations of one pass.
    const Config& c = e->weights_.config;
    const std::size_t u = e->ubatch_;
    d.ids = static_cast<std::uint32_t*>(
        AllocDevice(u * sizeof(std::uint32_t), "token ids"));
    d.allocations.push_back(d.ids);
    d.x = d.Floats(u * c.n_embd, "residual");
    d.cur = d.Floats(u * c.n_embd, "activations");
    d.o = d.Floats(u * c.n_embd, "activations");
    const std::size_t widest = std::max({c.n_embd, c.n_ff, c.QueryWidth()});
    d.h16 = AllocDevice(u * widest * 2, "f16 activations");
    d.allocations.push_back(d.h16);
    d.q = d.Floats(u * c.QueryWidth(), "queries");
    d.qn = d.Floats(u * c.QueryWidth(), "queries");
    d.att = d.Floats(u * c.QueryWidth(), "attention");
    d.gate = d.Floats(u * c.QueryWidth(), "attention gate");
    d.k = d.Floats(u * c.KvWidth(), "keys");
    d.kn = d.Floats(u * c.KvWidth(), "keys");
    d.v = d.Floats(u * c.KvWidth(), "values");
    d.ffg = d.Floats(u * c.n_ff, "ffn gate");
    d.ffu = d.Floats(u * c.n_ff, "ffn up");
    d.logits = d.Floats(kLogitRows * c.n_vocab, "logits");
    d.scratch_bytes =
        u * (sizeof(std::uint32_t) + 3 * c.n_embd * 4 + widest * 2 +
             4 * c.QueryWidth() * 4 + 3 * c.KvWidth() * 4 + 2 * c.n_ff * 4) +
        kLogitRows * c.n_vocab * 4;
    return e;
  } catch (const std::exception& ex) {
    if (error)
      *error = ex.what();
    return nullptr;
  }
}

std::size_t Engine::scratch_bytes() const {
  return dev_->scratch_bytes;
}

Engine::StateLayout Engine::DeclareState() const {
  StateLayout layout;
  const Config& c = weights_.config;
  const std::size_t kv_row = static_cast<std::size_t>(c.KvWidth()) * 2;  // f16
  for (std::size_t il = 0; il < Config::kLayers; ++il) {
    if (c.global_layer[il]) {
      // Global layers keep every position: rows backed as they are written.
      layout.k[il] =
          layout.state.Context({.row_bytes = kv_row, .rows = max_context_});
      layout.v[il] =
          layout.state.Context({.row_bytes = kv_row, .rows = max_context_});
    } else {
      layout.k[il] = layout.state.Fixed(kv_row * ring_rows());
      layout.v[il] = layout.state.Fixed(kv_row * ring_rows());
    }
  }
  return layout;
}

std::size_t Engine::session_bytes() const {
  const auto count =
      mem::DemandMapped() ? mem::StateBytes::kPages : mem::StateBytes::kSize;
  return DeclareState().state.Bytes(count);
}

std::size_t Engine::demand_mapped_bytes() const {
  if (!mem::DemandMapped())
    return 0;
  return DeclareState().state.ContextBytes(mem::StateBytes::kPages);
}

std::unique_ptr<Session> Engine::NewSession() {
  std::unique_ptr<Session> s(new Session());
  const StateLayout layout = DeclareState();
  std::string error;
  s->state_ = mem::SessionState::Create(layout.state, &error);
  if (!s->state_)
    throw std::runtime_error("muse_glimmer: session state: " + error);
  const auto& state = *s->state_;
  s->bytes_ = state.allocated_bytes();
  for (std::size_t il = 0; il < Config::kLayers; ++il) {
    auto& l = s->layers_[il];
    l.global = weights_.config.global_layer[il];
    l.rows = l.global ? max_context_ : ring_rows();
    l.k = state.data(layout.k[il]);
    l.v = state.data(layout.v[il]);
    if (l.global) {
      s->regions_.push_back(state.region(layout.k[il]));
      s->regions_.push_back(state.region(layout.v[il]));
    }
  }
  Reset(*s);
  return s;
}

void Engine::Reset(Session& s) {
  // Attention reads only rows at positions the session has written, so the
  // K/V needs no clearing.
  s.pos_ = 0;
  s.logits_.clear();
}

void Engine::Tap(const char* kind, int layer, const float* device,
                 std::size_t pos0, std::size_t rows, std::size_t width) {
  if (!tap_.wants)
    return;
  const std::string name =
      layer < 0 ? std::string(kind)
                : std::string(kind) + "-" + std::to_string(layer);
  if (!tap_.wants(name))
    return;
  tap_host_.resize(rows * width);
  Check(hipMemcpyAsync(tap_host_.data(), device, rows * width * 4,
                       hipMemcpyDeviceToHost, dev_->stream),
        "tap copy");
  Check(hipStreamSynchronize(dev_->stream), "tap copy");
  tap_.write(name, pos0, rows, width, tap_host_.data());
}

void Engine::Forward(Session& s, std::span<const std::int32_t> tokens,
                     const LogitsSink& sink) {
  for (std::size_t done = 0; done < tokens.size();) {
    const std::size_t n = std::min<std::size_t>(ubatch_, tokens.size() - done);
    Pass(s, tokens.data() + done, n, false, done, sink ? &sink : nullptr);
    done += n;
  }
}

void Engine::Decode(Session& s, std::int32_t token) {
  Pass(s, &token, 1, true, 0, nullptr);
}

void Engine::Pass(Session& s, const std::int32_t* tokens, std::size_t count,
                  bool decode, std::size_t first, const LogitsSink* sink) {
  const Config& c = weights_.config;
  Device& d = *dev_;
  hipStream_t st = d.stream;
  const std::size_t pos0 = s.pos_;
  if (pos0 + count > max_context_)
    throw std::runtime_error("muse_glimmer: context of " +
                             std::to_string(max_context_) +
                             " tokens exhausted");
  for (std::size_t i = 0; i < count; ++i)
    if (tokens[i] < 0 || static_cast<std::uint32_t>(tokens[i]) >= c.n_vocab)
      throw std::runtime_error("muse_glimmer: token id " +
                               std::to_string(tokens[i]) + " out of range");
  s.BackRows(pos0, pos0 + count);

  const std::size_t t = count;
  const std::size_t embd = c.n_embd;
  const std::size_t qw = c.QueryWidth();
  const std::size_t kvw = c.KvWidth();
  const std::size_t ff = c.n_ff;
  // y[t][m] = W x[t]: the decode GEMV on F32 `in`, or the prefill GEMM on the
  // f16 rows `in16` (by default those `to_half` converted from `in`).
  const auto to_half = [&](const float* in, std::size_t k) {
    if (!decode)
      ::gufo::hip::LaunchFloatToFp16(in, d.h16, t * k, st);
  };
  const auto matmul = [&](const Mat& w, const float* in, float* out,
                          std::size_t m, std::size_t k,
                          const void* in16 = nullptr) {
    if (decode)
      ::gufo::hip::LaunchGEMV(w.w, w.type, in, out, m, k, st);
    else
      ::gufo::hip::LaunchBatchedQuantGEMMFp16(
          w.type, w.w, in16 != nullptr ? in16 : d.h16, out, t, m, k, st);
  };
  const auto rms_norm = [&](const float* in, const float* w, float* out,
                            std::size_t rows, float eps) {
    ::gufo::hip::LaunchBatchedRMSNorm(in, w, out, nullptr, rows, embd, eps, st);
  };

  std::vector<std::uint32_t> ids(tokens, tokens + count);
  Check(hipMemcpyAsync(d.ids, ids.data(), count * sizeof(std::uint32_t),
                       hipMemcpyHostToDevice, st),
        "token upload");
  ::gufo::hip::LaunchBatchedEmbeddingLookup(d.token_embd.w, d.token_embd.type,
                                            d.ids, d.cur, t, embd, st);
  rms_norm(d.cur, nullptr, d.x, t, c.rms_eps);
  Tap("embd_norm", -1, d.x, pos0, t, embd);

  const float kq_scale = 1.0F / std::sqrt(static_cast<float>(c.head_dim));
  for (std::size_t il = 0; il < Config::kLayers; ++il) {
    const DeviceLayer& w = d.layers[il];
    const Session::Layer& kv = s.layers_[il];
    const int layer = static_cast<int>(il);

    rms_norm(d.x, w.attn_norm, d.cur, t, c.rms_eps);
    Tap("attn_norm", layer, d.cur, pos0, t, embd);
    to_half(d.cur, embd);
    matmul(w.q, d.cur, d.q, qw, embd);
    matmul(w.k, d.cur, d.k, kvw, embd);
    matmul(w.v, d.cur, d.v, kvw, embd);
    matmul(w.gate, d.cur, d.gate, qw, embd);
    Tap("attn_gate_proj", layer, d.gate, pos0, t, qw);
    ::gufo::hip::LaunchBatchedPerHeadRMSNorm(d.q, w.q_norm, d.qn, t, c.n_head,
                                             c.head_dim, c.rms_eps, st);
    ::gufo::hip::LaunchBatchedPerHeadRMSNorm(
        d.k, w.k_norm, d.kn, t, c.n_head_kv, c.head_dim, c.rms_eps, st);
    if (!kv.global)
      kk::RopeNorm(st, d.qn, static_cast<int>(c.n_head), d.kn,
                   static_cast<int>(c.n_head_kv), static_cast<int>(t),
                   static_cast<int>(c.head_dim),
                   static_cast<std::int64_t>(pos0), c.rope_freq_base_swa);
    kk::StoreKv(st, d.kn, d.v, kv.k, kv.v, static_cast<int>(t),
                static_cast<int>(kvw), static_cast<std::int64_t>(pos0),
                static_cast<std::int64_t>(kv.rows));
    kk::Attention(st, d.qn, kv.k, kv.v, d.att, static_cast<int>(t),
                  static_cast<int>(c.n_head), static_cast<int>(c.n_head_kv),
                  static_cast<int>(c.head_dim), static_cast<std::int64_t>(pos0),
                  static_cast<std::int64_t>(kv.rows),
                  kv.global ? 0 : static_cast<int>(c.n_swa), kq_scale);
    Tap("attn_out", layer, d.att, pos0, t, qw);
    kk::SigmoidGate(st, d.att, d.gate, t * qw);
    Tap("attn_gated", layer, d.att, pos0, t, qw);
    to_half(d.att, qw);
    matmul(w.o, d.att, d.o, embd, qw);
    Tap("attn_o_proj", layer, d.o, pos0, t, embd);
    rms_norm(d.o, w.post_attn_norm, d.cur, t, Config::kPostNormEps);
    Tap("attn_post_norm", layer, d.cur, pos0, t, embd);
    ::gufo::hip::LaunchBatchedResidualAdd(d.cur, d.x, d.o, t, embd, st);
    std::swap(d.x, d.o);
    Tap("ffn_inp", layer, d.x, pos0, t, embd);

    rms_norm(d.x, w.ffn_norm, d.cur, t, c.rms_eps);
    Tap("ffn_norm", layer, d.cur, pos0, t, embd);
    // silu(gate) * up: the fused SwiGLU GEMV, or the up GEMM with a SwiGLU
    // epilogue writing f16 rows into the up buffer for the down GEMM.
    if (decode) {
      ::gufo::hip::LaunchFusedSwiGLUGEMV(w.ffn_gate.w, w.ffn_gate.type,
                                         w.ffn_up.w, w.ffn_up.type, d.cur,
                                         d.ffg, ff, embd, st);
    } else {
      to_half(d.cur, embd);
      matmul(w.ffn_gate, d.cur, d.ffg, ff, embd);
      ::gufo::hip::LaunchBatchedQuantGEMMSwiGLUFp16(
          w.ffn_up.type, w.ffn_up.w, d.h16, d.ffg, d.ffu, t, ff, embd, st);
    }
    matmul(w.ffn_down, d.ffg, d.o, embd, ff, d.ffu);
    Tap("ffn_out", layer, d.o, pos0, t, embd);
    rms_norm(d.o, w.post_ffn_norm, d.cur, t, Config::kPostNormEps);
    Tap("ffn_post_norm", layer, d.cur, pos0, t, embd);
    ::gufo::hip::LaunchBatchedResidualAdd(d.cur, d.x, d.o, t, embd, st);
    std::swap(d.x, d.o);
    Tap("l_out", layer, d.x, pos0, t, embd);
  }
  Check(hipGetLastError(), "layer launch");

  // Output head: every row for a sink, else only the last.
  rms_norm(d.x, d.output_norm, d.cur, t, c.rms_eps);
  Tap("result_norm", -1, d.cur, pos0, t, embd);
  const std::size_t vocab = c.n_vocab;
  const std::size_t head_first = sink != nullptr ? 0 : t - 1;
  d.host_logits.resize(kLogitRows * vocab);
  for (std::size_t r0 = head_first; r0 < t; r0 += kLogitRows) {
    const std::size_t rows = std::min(kLogitRows, t - r0);
    const float* in = d.cur + r0 * embd;
    if (decode) {
      ::gufo::hip::LaunchGEMV(d.output.w, d.output.type, in, d.logits, vocab,
                              embd, st);
    } else {
      ::gufo::hip::LaunchFloatToFp16(in, d.h16, rows * embd, st);
      ::gufo::hip::LaunchBatchedQuantGEMMFp16(d.output.type, d.output.w, d.h16,
                                              d.logits, rows, vocab, embd, st);
    }
    kk::ScaleSoftcap(st, d.logits, rows * vocab, c.logit_scale,
                     c.logit_softcap);
    Check(hipMemcpyAsync(d.host_logits.data(), d.logits, rows * vocab * 4,
                         hipMemcpyDeviceToHost, st),
          "logits copy");
    Check(hipStreamSynchronize(st), "forward");
    if (sink != nullptr)
      (*sink)(first + r0, rows, d.host_logits.data());
    if (r0 + rows == t)
      s.logits_.assign(d.host_logits.begin() + (rows - 1) * vocab,
                       d.host_logits.begin() + rows * vocab);
  }
  s.pos_ = pos0 + count;
}

}  // namespace gufo::models::muse_glimmer
