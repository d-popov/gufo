// Teacher-forcing dump of the Muse Glimmer HIP engine in the formats
// glimmer_llama_dump writes, for glimmer_compare_dumps.py.
//
//   muse_glimmer_oracle --model GGUF --ids IDS.bin --out LOGITS.bin
//       [--ref REF.bin] [--n N] [--single] [--ubatch U] [--ctx C]
//       [--tensors-out TENSORS.bin] [--tensors embd_norm,l_out,result_norm]
//       [--layers 0,3,25,51]
//
// IDS.bin holds little-endian int32 token ids (glimmer_llama_dump --ids-out);
// --n keeps the first N. Without --single the ids go through Engine::Forward
// in passes of --ubatch tokens (the prefill path); with --single, one
// Engine::Decode per token (the decode path). LOGITS.bin is "GLOR" version 1
// (header magic, version, n_pos, top 64, flags; per position lse, top-64 ids,
// logits, logits at REF.bin's top-64 ids when --ref is given). TENSORS.bin is
// "GLTN" version 1 with the engine's tensors under llama.cpp's graph names
// (Engine::TensorTap); --tensors and --layers select them as in
// glimmer_llama_dump.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <gufo/ext/gguf_reader.hpp>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "src/models/muse_glimmer/glimmer_engine.hpp"

namespace {

constexpr std::uint32_t kTop = 64;
constexpr std::size_t kHeader = 20;
constexpr std::size_t kRecord = 4 + kTop * 12;

bool ReadFile(const std::string& path, std::string* out) {
  std::ifstream f(path, std::ios::binary);
  if (!f)
    return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  *out = ss.str();
  return true;
}

std::vector<std::string> Split(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ','))
    if (!item.empty())
      out.push_back(item);
  return out;
}

void PutU32(std::ofstream& out, std::uint32_t v) {
  out.write(reinterpret_cast<const char*>(&v), 4);
}

}  // namespace

int main(int argc, char** argv) {
  std::string model, ids_path, out_path, ref_path, tensors_out;
  std::string kinds = "embd_norm,l_out,result_norm", layers;
  std::size_t n = 0;
  std::uint32_t ubatch = gufo::models::muse_glimmer::Engine::kDefaultUbatch;
  std::uint32_t ctx = 0;
  bool single = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--single") {
      single = true;
      continue;
    }
    if (i + 1 >= argc) {
      std::fprintf(stderr, "missing value for %s\n", a.c_str());
      return 2;
    }
    const std::string v = argv[++i];
    if (a == "--model")
      model = v;
    else if (a == "--ids")
      ids_path = v;
    else if (a == "--out")
      out_path = v;
    else if (a == "--ref")
      ref_path = v;
    else if (a == "--tensors-out")
      tensors_out = v;
    else if (a == "--tensors")
      kinds = v;
    else if (a == "--layers")
      layers = v;
    else if (a == "--n")
      n = std::strtoull(v.c_str(), nullptr, 10);
    else if (a == "--ubatch")
      ubatch = static_cast<std::uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
    else if (a == "--ctx")
      ctx = static_cast<std::uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (model.empty() || ids_path.empty() || out_path.empty()) {
    std::fprintf(stderr,
                 "usage: muse_glimmer_oracle --model GGUF --ids IDS --out OUT "
                 "[--ref REF] [--n N] [--single] [--ubatch U] [--ctx C]\n"
                 "         [--tensors-out FILE] [--tensors KINDS] "
                 "[--layers LIST]\n");
    return 2;
  }

  std::string raw;
  if (!ReadFile(ids_path, &raw)) {
    std::fprintf(stderr, "cannot read %s\n", ids_path.c_str());
    return 1;
  }
  std::vector<std::int32_t> ids(raw.size() / 4);
  std::memcpy(ids.data(), raw.data(), ids.size() * 4);
  if (n != 0 && n < ids.size())
    ids.resize(n);

  std::vector<std::int32_t> ref_ids;
  if (!ref_path.empty()) {
    std::string rr;
    if (!ReadFile(ref_path, &rr) || rr.size() < kHeader ||
        std::memcmp(rr.data(), "GLOR", 4) != 0 ||
        (rr.size() - kHeader) / kRecord < ids.size()) {
      std::fprintf(stderr, "%s is not a GLOR dump covering %zu positions\n",
                   ref_path.c_str(), ids.size());
      return 1;
    }
    ref_ids.resize(ids.size() * kTop);
    for (std::size_t p = 0; p < ids.size(); ++p)
      std::memcpy(&ref_ids[p * kTop], rr.data() + kHeader + p * kRecord + 4,
                  kTop * 4);
  }

  std::string err;
  std::shared_ptr<const gufo::core::GgufReader> reader =
      gufo::core::GgufReader::OpenFile(model, &err);
  if (!reader) {
    std::fprintf(stderr, "open: %s\n", err.c_str());
    return 1;
  }
  const auto t0 = std::chrono::steady_clock::now();
  const std::uint32_t context =
      ctx != 0 ? ctx : static_cast<std::uint32_t>(ids.size() + 16);
  auto engine =
      gufo::models::muse_glimmer::Engine::Create(reader, context, &err, ubatch);
  if (!engine) {
    std::fprintf(stderr, "engine: %s\n", err.c_str());
    return 1;
  }
  const auto t1 = std::chrono::steady_clock::now();
  auto session = engine->NewSession();
  std::fprintf(stderr,
               "loaded %.2f GiB of weights in %.1f s; %.2f GiB scratch, "
               "%.2f GiB session state\n",
               engine->weight_bytes() / 1073741824.0,
               std::chrono::duration<double>(t1 - t0).count(),
               engine->scratch_bytes() / 1073741824.0,
               session->allocated_bytes() / 1073741824.0);

  std::ofstream tensors;
  if (!tensors_out.empty()) {
    const int n_layer = static_cast<int>(engine->config().n_layer);
    std::vector<int> layer_list;
    for (const auto& l : Split(layers))
      layer_list.push_back(std::atoi(l.c_str()));
    if (layer_list.empty())
      for (int l = 0; l < n_layer; ++l)
        layer_list.push_back(l);
    auto names = std::make_shared<std::set<std::string>>();
    for (const auto& kind : Split(kinds)) {
      if (kind == "embd_norm" || kind == "result_norm") {
        names->insert(kind);
        continue;
      }
      for (int l : layer_list) {
        if (l < 0 || l >= n_layer) {
          std::fprintf(stderr, "layer %d outside 0..%d\n", l, n_layer - 1);
          return 2;
        }
        names->insert(kind + "-" + std::to_string(l));
      }
    }
    tensors.open(tensors_out, std::ios::binary);
    tensors.write("GLTN", 4);
    PutU32(tensors, 1);
    engine->SetTap(
        {.wants =
             [names](const std::string& name) {
               return names->count(name) != 0;
             },
         .write =
             [&tensors](const std::string& name, std::size_t pos0,
                        std::size_t rows, std::size_t width,
                        const float* data) {
               PutU32(tensors, static_cast<std::uint32_t>(name.size()));
               tensors.write(name.data(),
                             static_cast<std::streamsize>(name.size()));
               PutU32(tensors, static_cast<std::uint32_t>(pos0));
               PutU32(tensors, static_cast<std::uint32_t>(rows));
               PutU32(tensors, static_cast<std::uint32_t>(width));
               tensors.write(reinterpret_cast<const char*>(data),
                             static_cast<std::streamsize>(rows * width * 4));
             }});
  }

  std::ofstream out(out_path, std::ios::binary);
  out.write("GLOR", 4);
  PutU32(out, 1);
  PutU32(out, static_cast<std::uint32_t>(ids.size()));
  PutU32(out, kTop);
  PutU32(out, ref_ids.empty() ? 0U : 1U);

  const std::size_t vocab = engine->config().n_vocab;
  std::vector<int> order(vocab);
  const auto sink = [&](std::size_t first, std::size_t count,
                        const float* data) {
    for (std::size_t r = 0; r < count; ++r) {
      const float* l = data + r * vocab;
      double mx = -1e30;
      for (std::size_t i = 0; i < vocab; ++i)
        mx = std::max<double>(mx, l[i]);
      double sum = 0;
      for (std::size_t i = 0; i < vocab; ++i)
        sum += std::exp(static_cast<double>(l[i]) - mx);
      const float lse = static_cast<float>(mx + std::log(sum));
      std::iota(order.begin(), order.end(), 0);
      std::partial_sort(
          order.begin(), order.begin() + kTop, order.end(),
          [&](int x, int y) { return l[x] > l[y] || (l[x] == l[y] && x < y); });
      std::int32_t tid[kTop];
      float tl[kTop];
      float at_ref[kTop];
      for (std::uint32_t i = 0; i < kTop; ++i) {
        tid[i] = order[i];
        tl[i] = l[order[i]];
        at_ref[i] =
            ref_ids.empty() ? tl[i] : l[ref_ids[(first + r) * kTop + i]];
      }
      out.write(reinterpret_cast<const char*>(&lse), 4);
      out.write(reinterpret_cast<const char*>(tid), sizeof tid);
      out.write(reinterpret_cast<const char*>(tl), sizeof tl);
      out.write(reinterpret_cast<const char*>(at_ref), sizeof at_ref);
    }
  };

  const auto t2 = std::chrono::steady_clock::now();
  try {
    if (single) {
      for (std::size_t i = 0; i < ids.size(); ++i) {
        engine->Decode(*session, ids[i]);
        sink(i, 1, session->logits().data());
        if ((i + 1) % 512 == 0)
          std::fprintf(stderr, "done %zu / %zu\n", i + 1, ids.size());
      }
    } else {
      engine->Forward(*session, ids, sink);
    }
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "forward: %s\n", ex.what());
    return 1;
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t2)
          .count();
  std::fprintf(stderr, "%s %zu tokens in %.1f s = %.1f tok/s\n",
               single ? "decoded" : "prefilled", ids.size(), secs,
               static_cast<double>(ids.size()) / secs);
  return 0;
}
