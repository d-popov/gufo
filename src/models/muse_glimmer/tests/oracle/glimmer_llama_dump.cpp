// llama.cpp reference for Muse Glimmer parity checks. Teacher-forces a token-id
// file through libllama and writes, for every position, the top-64 logits plus
// the log-sum-exp (the tail mass follows from both), and optionally named graph
// tensors. Not part of the CMake build; compile it against a llama.cpp checkout
// (see docs/internal/models/muse-glimmer-1.5/QUALITY.md). MIT; links libllama.
//
//   glimmer_llama_dump --model GGUF --tokenize TEXT --n N --ids-out IDS.bin
//   glimmer_llama_dump --model GGUF --ids IDS.bin --out LOGITS.bin
//       [--threads 16] [--ubatch 512] [--ngl 0] [--ref REF.bin]
//       [--tensors-out TENSORS.bin] [--tensors embd_norm,l_out,result_norm]
//       [--layers 0,3,25,51]
//
// IDS.bin holds little-endian int32 token ids. --tokenize uses llama.cpp's
// tokenizer with its default special tokens (BOS) and keeps the first N ids.
//
// LOGITS.bin ("GLOR", version 1), little-endian:
//   header: magic[4], u32 version, u32 n_pos, u32 top (64), u32 flags
//   per position: f32 lse, i32 ids[top], f32 logits[top], f32 at_ref[top]
// ids/logits are this run's top-64 (descending, ties by lower id). at_ref
// holds this run's logits at REF.bin's top-64 ids when --ref is given (flags
// bit 0), otherwise a copy of logits. --ngl offloads layers to the GPU
// backend; 0 (default) keeps the CPU backend, the reference.
//
// TENSORS.bin ("GLTN", version 1): header magic[4], u32 version, then one
// record per captured tensor and ubatch: u32 name_len, name bytes, u32 pos0,
// u32 n_tokens, u32 width, f32 data[n_tokens][width]. Names are llama.cpp's
// graph names: embd_norm, result_norm, l_out-<layer>.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "ggml-backend.h"
#include "ggml.h"
#include "llama.h"

namespace {

constexpr uint32_t kTop = 64;

std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::fprintf(stderr, "cannot read %s\n", path.c_str());
    std::exit(1);
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ','))
    if (!item.empty())
      out.push_back(item);
  return out;
}

void put_u32(std::ofstream& out, uint32_t v) {
  out.write(reinterpret_cast<const char*>(&v), 4);
}

struct Capture {
  std::set<std::string> names;
  std::ofstream* out = nullptr;
  uint32_t pos0 = 0;
  std::vector<float> scratch;
  bool failed = false;
};

bool capture_tensor(ggml_tensor* t, bool ask, void* user) {
  auto* cap = static_cast<Capture*>(user);
  if (cap->names.count(t->name) == 0)
    return ask ? false : true;
  if (ask)
    return true;
  if (t->type != GGML_TYPE_F32 || !ggml_is_contiguous(t) ||
      ggml_n_dims(t) > 2) {
    std::fprintf(stderr, "tensor %s: expected contiguous 2-D F32\n", t->name);
    cap->failed = true;
    return false;
  }
  const auto width = static_cast<uint32_t>(t->ne[0]);
  const auto rows = static_cast<uint32_t>(t->ne[1]);
  cap->scratch.resize(static_cast<size_t>(width) * rows);
  ggml_backend_tensor_get(t, cap->scratch.data(), 0, ggml_nbytes(t));
  const auto name_len = static_cast<uint32_t>(std::strlen(t->name));
  put_u32(*cap->out, name_len);
  cap->out->write(t->name, name_len);
  put_u32(*cap->out, cap->pos0);
  put_u32(*cap->out, rows);
  put_u32(*cap->out, width);
  cap->out->write(reinterpret_cast<const char*>(cap->scratch.data()),
                  static_cast<std::streamsize>(ggml_nbytes(t)));
  return true;
}

int tokenize(llama_model* model, const std::string& text_path, size_t n,
             const std::string& ids_out) {
  const llama_vocab* vocab = llama_model_get_vocab(model);
  const std::string text = read_file(text_path);
  std::vector<llama_token> ids(text.size() + 16);
  int32_t got =
      llama_tokenize(vocab, text.data(), static_cast<int32_t>(text.size()),
                     ids.data(), static_cast<int32_t>(ids.size()), true, false);
  if (got < 0) {
    std::fprintf(stderr, "tokenize failed (%d)\n", got);
    return 1;
  }
  ids.resize(static_cast<size_t>(got));
  if (ids.size() < n) {
    std::fprintf(stderr, "text has only %zu tokens, need %zu\n", ids.size(), n);
    return 1;
  }
  ids.resize(n);
  std::ofstream out(ids_out, std::ios::binary);
  out.write(reinterpret_cast<const char*>(ids.data()),
            static_cast<std::streamsize>(ids.size() * 4));
  std::fprintf(stderr, "wrote %zu of %d ids to %s\n", n, got, ids_out.c_str());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string model_path, ids_path, out_path, ref_path, tensors_out;
  std::string text_path, ids_out, tensor_kinds = "embd_norm,l_out,result_norm";
  std::string layers;
  size_t n_tokens = 0;
  int threads = 16, ub = 512, ngl = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (i + 1 >= argc) {
      std::fprintf(stderr, "missing value for %s\n", a.c_str());
      return 2;
    }
    const std::string v = argv[++i];
    if (a == "--model")
      model_path = v;
    else if (a == "--ids")
      ids_path = v;
    else if (a == "--out")
      out_path = v;
    else if (a == "--ref")
      ref_path = v;
    else if (a == "--tensors-out")
      tensors_out = v;
    else if (a == "--tensors")
      tensor_kinds = v;
    else if (a == "--layers")
      layers = v;
    else if (a == "--tokenize")
      text_path = v;
    else if (a == "--ids-out")
      ids_out = v;
    else if (a == "--n")
      n_tokens = std::strtoull(v.c_str(), nullptr, 10);
    else if (a == "--threads")
      threads = std::atoi(v.c_str());
    else if (a == "--ubatch")
      ub = std::atoi(v.c_str());
    else if (a == "--ngl")
      ngl = std::atoi(v.c_str());
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  const bool tokenize_mode = !text_path.empty();
  if (model_path.empty() ||
      (tokenize_mode ? ids_out.empty() || n_tokens == 0
                     : ids_path.empty() || out_path.empty())) {
    std::fprintf(stderr,
                 "usage: glimmer_llama_dump --model GGUF --tokenize TEXT --n N "
                 "--ids-out IDS\n"
                 "       glimmer_llama_dump --model GGUF --ids IDS --out OUT "
                 "[--threads T] [--ubatch U] [--ngl L] [--ref REF]\n"
                 "         [--tensors-out FILE] [--tensors KINDS] "
                 "[--layers LIST]\n");
    return 2;
  }

  ggml_backend_load_all();
  llama_backend_init();
  llama_model_params mp = llama_model_default_params();
  mp.vocab_only = tokenize_mode;
  mp.n_gpu_layers = ngl;
  llama_model* model = llama_model_load_from_file(model_path.c_str(), mp);
  if (!model) {
    std::fprintf(stderr, "load failed\n");
    return 1;
  }
  if (tokenize_mode)
    return tokenize(model, text_path, n_tokens, ids_out);

  const std::string raw = read_file(ids_path);
  std::vector<llama_token> ids(raw.size() / 4);
  std::memcpy(ids.data(), raw.data(), ids.size() * 4);

  std::vector<int32_t> ref_ids;
  if (!ref_path.empty()) {
    const std::string rr = read_file(ref_path);
    const size_t rec = 4 + kTop * 12;
    if (rr.size() < 20 || std::memcmp(rr.data(), "GLOR", 4) != 0 ||
        (rr.size() - 20) / rec < ids.size()) {
      std::fprintf(stderr, "%s is not a GLOR dump covering %zu positions\n",
                   ref_path.c_str(), ids.size());
      return 1;
    }
    ref_ids.resize(ids.size() * kTop);
    for (size_t p = 0; p < ids.size(); ++p)
      std::memcpy(&ref_ids[p * kTop], rr.data() + 20 + p * rec + 4, kTop * 4);
  }

  Capture cap;
  std::ofstream tensors;
  if (!tensors_out.empty()) {
    const int n_layer = llama_model_n_layer(model);
    std::vector<int> layer_list;
    for (const auto& l : split(layers))
      layer_list.push_back(std::atoi(l.c_str()));
    if (layer_list.empty())
      for (int l = 0; l < n_layer; ++l)
        layer_list.push_back(l);
    for (const auto& kind : split(tensor_kinds)) {
      if (kind == "embd_norm" || kind == "result_norm") {
        cap.names.insert(kind);
        continue;
      }
      for (int l : layer_list) {
        if (l < 0 || l >= n_layer) {
          std::fprintf(stderr, "layer %d outside 0..%d\n", l, n_layer - 1);
          return 2;
        }
        cap.names.insert(kind + "-" + std::to_string(l));
      }
    }
    tensors.open(tensors_out, std::ios::binary);
    tensors.write("GLTN", 4);
    put_u32(tensors, 1);
    cap.out = &tensors;
  }

  const llama_vocab* vocab = llama_model_get_vocab(model);
  const int V = llama_vocab_n_tokens(vocab);
  llama_context_params cp = llama_context_default_params();
  cp.n_ctx = static_cast<uint32_t>(ids.size() + 16);
  cp.n_batch = static_cast<uint32_t>(ub);
  cp.n_ubatch = static_cast<uint32_t>(ub);
  cp.n_threads = threads;
  cp.n_threads_batch = threads;
  if (cap.out) {
    cp.cb_eval = capture_tensor;
    cp.cb_eval_user_data = &cap;
  }
  llama_context* ctx = llama_init_from_model(model, cp);
  if (!ctx) {
    std::fprintf(stderr, "context failed\n");
    return 1;
  }
  std::fprintf(stderr, "vocab %d, %zu tokens, %zu captured tensors\n", V,
               ids.size(), cap.names.size());

  std::ofstream out(out_path, std::ios::binary);
  out.write("GLOR", 4);
  put_u32(out, 1);
  put_u32(out, static_cast<uint32_t>(ids.size()));
  put_u32(out, kTop);
  put_u32(out, ref_ids.empty() ? 0U : 1U);

  llama_batch batch = llama_batch_init(ub, 0, 1);
  std::vector<int> order(V);
  for (size_t start = 0; start < ids.size(); start += ub) {
    const int n = static_cast<int>(std::min<size_t>(ub, ids.size() - start));
    batch.n_tokens = n;
    for (int i = 0; i < n; ++i) {
      batch.token[i] = ids[start + i];
      batch.pos[i] = static_cast<llama_pos>(start + i);
      batch.n_seq_id[i] = 1;
      batch.seq_id[i][0] = 0;
      batch.logits[i] = 1;
    }
    cap.pos0 = static_cast<uint32_t>(start);
    if (llama_decode(ctx, batch) != 0 || cap.failed) {
      std::fprintf(stderr, "decode failed at %zu\n", start);
      return 1;
    }
    for (int i = 0; i < n; ++i) {
      const float* l = llama_get_logits_ith(ctx, i);
      double mx = -1e30;
      for (int k = 0; k < V; ++k)
        mx = std::max<double>(mx, l[k]);
      double sum = 0;
      for (int k = 0; k < V; ++k)
        sum += std::exp(static_cast<double>(l[k]) - mx);
      const float lse = static_cast<float>(mx + std::log(sum));
      std::iota(order.begin(), order.end(), 0);
      std::partial_sort(
          order.begin(), order.begin() + kTop, order.end(),
          [&](int x, int y) { return l[x] > l[y] || (l[x] == l[y] && x < y); });
      int32_t tid[kTop];
      float tl[kTop];
      float at_ref[kTop];
      for (uint32_t k = 0; k < kTop; ++k) {
        tid[k] = order[k];
        tl[k] = l[order[k]];
        at_ref[k] =
            ref_ids.empty() ? tl[k] : l[ref_ids[(start + i) * kTop + k]];
      }
      out.write(reinterpret_cast<const char*>(&lse), 4);
      out.write(reinterpret_cast<const char*>(tid), sizeof tid);
      out.write(reinterpret_cast<const char*>(tl), sizeof tl);
      out.write(reinterpret_cast<const char*>(at_ref), sizeof at_ref);
    }
    std::fprintf(stderr, "done %zu / %zu\n", start + n, ids.size());
  }
  llama_batch_free(batch);
  llama_free(ctx);
  llama_model_free(model);
  llama_backend_free();
  return 0;
}
