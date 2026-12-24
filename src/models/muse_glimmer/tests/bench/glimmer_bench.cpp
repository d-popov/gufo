// Speed bench for the Muse Glimmer HIP engine: prefill and one-token decode
// with only the last position's logits computed and read back.
//
//   muse_glimmer_bench --model GGUF (--ids IDS.bin | --text FILE)
//       [--ctxs 0,4096,16384] [--decode 32] [--reps 1] [--ubatch 512]
//
// IDS.bin holds little-endian int32 token ids (glimmer_llama_dump
// --ids-out); --text tokenizes a file with the model's tokenizer instead.
// A warm-up prefill of 512 tokens and two decode steps run first. Then for
// every context length C, --reps times: a fresh session prefills the first C
// ids in one Engine::Forward call (passes of --ubatch tokens), and decodes
// --decode greedy tokens one Engine::Decode at a time at depth C. C = 0
// skips the prefill and decodes from the first id. Prints prefill tok/s and
// decode tok/s with the median step time. The GPU idles about 200 ms between
// phases, so `tools/prof/prof.py show --passes 100` separates them.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <gufo/ext/families/inkling/text/inkling_tokenizer.hpp>
#include <gufo/ext/gguf_reader.hpp>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "src/models/muse_glimmer/glimmer_engine.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using gufo::models::muse_glimmer::Engine;

std::string ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::int32_t Argmax(const std::vector<float>& logits) {
  return static_cast<std::int32_t>(
      std::max_element(logits.begin(), logits.end()) - logits.begin());
}

double Seconds(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double>(b - a).count();
}

void Idle() {
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

}  // namespace

int main(int argc, char** argv) {
  std::string model, ids_path, text_path, ctxs = "0,4096";
  int decode = 32, reps = 1;
  unsigned ubatch = Engine::kDefaultUbatch;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    const auto next = [&]() -> std::string {
      return i + 1 < argc ? argv[++i] : "";
    };
    if (k == "--model")
      model = next();
    else if (k == "--ids")
      ids_path = next();
    else if (k == "--text")
      text_path = next();
    else if (k == "--ctxs")
      ctxs = next();
    else if (k == "--decode")
      decode = std::atoi(next().c_str());
    else if (k == "--reps")
      reps = std::atoi(next().c_str());
    else if (k == "--ubatch")
      ubatch = static_cast<unsigned>(std::strtoul(next().c_str(), nullptr, 10));
    else {
      std::fprintf(stderr, "unknown option %s\n", k.c_str());
      return 2;
    }
  }
  if (model.empty() || ids_path.empty() == text_path.empty() || decode < 1 ||
      reps < 1 || ubatch == 0) {
    std::fprintf(stderr,
                 "usage: muse_glimmer_bench --model GGUF (--ids IDS.bin | "
                 "--text FILE) [--ctxs 0,4096] [--decode 32] [--reps 1] "
                 "[--ubatch 512]\n");
    return 2;
  }
  std::vector<std::size_t> lens;
  {
    std::stringstream ss(ctxs);
    std::string item;
    while (std::getline(ss, item, ','))
      if (!item.empty())
        lens.push_back(std::strtoul(item.c_str(), nullptr, 10));
  }
  if (lens.empty()) {
    std::fprintf(stderr, "--ctxs is empty\n");
    return 2;
  }

  std::string err;
  std::vector<std::int32_t> ids;
  if (!ids_path.empty()) {
    const std::string raw = ReadFile(ids_path);
    ids.resize(raw.size() / 4);
    std::memcpy(ids.data(), raw.data(), ids.size() * 4);
  } else {
    auto tok = ::inkling::text::Tokenizer::CreateFromGguf(model, &err);
    if (!tok) {
      std::fprintf(stderr, "tokenizer: %s\n", err.c_str());
      return 1;
    }
    const auto e = tok->Encode(ReadFile(text_path), false);
    ids.assign(e.begin(), e.end());
  }
  const std::size_t longest = *std::max_element(lens.begin(), lens.end());
  const std::size_t need = std::max<std::size_t>(longest, 512) + 1;
  if (ids.size() < need) {
    std::fprintf(stderr, "only %zu tokens; %zu needed\n", ids.size(), need);
    return 1;
  }

  std::shared_ptr<const gufo::core::GgufReader> reader =
      gufo::core::GgufReader::OpenFile(model, &err);
  if (!reader) {
    std::fprintf(stderr, "open: %s\n", err.c_str());
    return 1;
  }
  const auto context =
      static_cast<std::uint32_t>(std::max<std::size_t>(longest, 512) +
                                 static_cast<std::size_t>(decode) + 16);
  auto engine = Engine::Create(reader, context, &err, ubatch);
  if (!engine) {
    std::fprintf(stderr, "engine: %s\n", err.c_str());
    return 1;
  }
  auto session = engine->NewSession();
  std::fprintf(stderr, "context %u, ubatch %u, %zu ids\n", context,
               engine->ubatch(), ids.size());

  // Warm-up: the first pass over freshly uploaded weights is slow.
  engine->Forward(*session, std::span<const std::int32_t>(ids.data(), 512));
  engine->Decode(*session, Argmax(session->logits()));
  engine->Decode(*session, Argmax(session->logits()));
  Idle();

  for (const std::size_t c : lens) {
    for (int rep = 0; rep < reps; ++rep) {
      engine->Reset(*session);
      std::int32_t next = ids[0];
      double prefill_s = 0;
      if (c > 0) {
        const auto t0 = Clock::now();
        engine->Forward(*session, std::span<const std::int32_t>(ids.data(), c));
        prefill_s = Seconds(t0, Clock::now());
        next = Argmax(session->logits());
        Idle();
      }
      std::vector<double> steps;
      steps.reserve(static_cast<std::size_t>(decode));
      const auto d0 = Clock::now();
      for (int i = 0; i < decode; ++i) {
        const auto s0 = Clock::now();
        engine->Decode(*session, next);
        next = Argmax(session->logits());
        steps.push_back(Seconds(s0, Clock::now()));
      }
      const double decode_s = Seconds(d0, Clock::now());
      std::sort(steps.begin(), steps.end());
      if (c > 0)
        std::printf("ctx %zu rep %d: prefill %zu tok in %.3f s = %.1f tok/s\n",
                    c, rep, c, prefill_s, static_cast<double>(c) / prefill_s);
      std::printf(
          "ctx %zu rep %d: decode %d tok = %.2f tok/s, median %.2f ms, "
          "min %.2f ms, max %.2f ms, last token %d\n",
          c, rep, decode, decode / decode_s, 1e3 * steps[steps.size() / 2],
          1e3 * steps.front(), 1e3 * steps.back(), next);
      std::fflush(stdout);
      Idle();
    }
  }
  return 0;
}
