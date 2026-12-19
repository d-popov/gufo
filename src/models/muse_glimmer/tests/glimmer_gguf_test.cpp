// Binds the published Muse Glimmer 1.5 30B GGUF: metadata and tensor headers
// only, the weights are never read. The file comes from the first argument or
// GUFO_MUSE_GLIMMER_MODEL; without it the test is skipped (exit 77).

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <gufo/ext/gguf_reader.hpp>
#include <map>
#include <string>

#include "src/models/muse_glimmer/glimmer_config.hpp"
#include "src/models/muse_glimmer/glimmer_probe.hpp"
#include "src/models/muse_glimmer/glimmer_weights.hpp"

namespace {

using namespace gufo::models::muse_glimmer;

int g_failures = 0;

#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                  \
      ++g_failures;                                                         \
    }                                                                       \
  } while (false)

}  // namespace

int main(int argc, char** argv) {
  const char* model =
      argc > 1 ? argv[1] : std::getenv("GUFO_MUSE_GLIMMER_MODEL");
  if (model == nullptr || !std::filesystem::is_regular_file(model)) {
    std::printf(
        "SKIP: set GUFO_MUSE_GLIMMER_MODEL to "
        "Muse-Glimmer-1.5-30B-UD-Q4_K_XL.gguf (%s)\n",
        model == nullptr ? "unset" : "file not found");
    return 77;
  }
  std::string error;
  const auto reader = gufo::core::GgufReader::OpenFile(model, &error);
  if (!reader) {
    std::fprintf(stderr, "cannot open %s: %s\n", model, error.c_str());
    return 1;
  }

  Config c;
  std::string why;
  CHECK(ParseConfig(*reader, &c, &why));
  CHECK(c.n_layer == 52 && c.n_ctx_train == 1048576);
  CHECK(c.n_embd == 6656 && c.n_ff == 19968);
  CHECK(c.n_head == 32 && c.n_head_kv == 2 && c.head_dim == 128);
  CHECK(c.n_vocab == 202048 && c.n_swa == 2048);
  // The file has no rope.freq_base_swa: the global base applies.
  CHECK(!reader->FindMetadata("muse-glimmer.rope.freq_base_swa"));
  CHECK(c.rope_freq_base_swa == 500000.0F);
  CHECK(c.rms_eps == 1e-5F);
  CHECK(c.logit_softcap == 20.0F);
  CHECK(c.logit_scale == 0.19611613F);
  std::uint32_t globals = 0;
  for (std::uint32_t il = 0; il < c.n_layer; ++il) {
    CHECK(c.global_layer[il] == (il % 4 == 3));
    globals += c.global_layer[il] ? 1 : 0;
  }
  CHECK(globals == 13);

  const auto weights = Weights::Bind(*reader, &why);
  CHECK(weights.has_value());
  if (!weights) {
    std::fprintf(stderr, "bind: %s\n", why.c_str());
    return 1;
  }
  CHECK(ProbeGlimmerGguf(*reader));
  std::size_t count = 0;
  std::map<std::string, std::size_t> by_type;
  ForEachTensor(*weights, [&](const std::string& name, const Tensor& t) {
    ++count;
    ++by_type[std::string(gufo::core::ToString(t.type))];
    const auto* info = reader->FindTensor(name);
    CHECK(info != nullptr && info->data == t.data &&
          info->size_bytes == t.size_bytes);
  });
  CHECK(count == 731);
  CHECK(reader->GetTensorCount() == 731);
  std::printf("muse_glimmer gguf: %zu tensors bound:", count);
  for (const auto& [type, n] : by_type) {
    std::printf(" %s=%zu", type.c_str(), n);
  }
  std::printf("\n");
  if (g_failures == 0) {
    std::puts("muse_glimmer gguf test: OK");
  }
  return g_failures == 0 ? 0 : 1;
}
