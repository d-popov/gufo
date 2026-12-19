// Muse Glimmer 1.5 tokenization through the inkling family tokenizer, checked
// against llama.cpp. The vocabulary comes from the published GGUF (first
// argument or GUFO_MUSE_GLIMMER_MODEL; without it the test is skipped, exit
// 77); the expected ids in goldens/glimmer_tokenizer.tsv were produced by
// llama.cpp's llama-tokenize via tools/gen_tokenizer_goldens.py.
//
//   muse_glimmer_tokenizer_test [GGUF]
//   muse_glimmer_tokenizer_test GGUF --encode-file IN OUT [--ordinary]
//       writes the ids of file IN to OUT, space separated (parity helper)

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gufo/ext/families/inkling/text/inkling_tokenizer.hpp>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using inkling::text::TokenId;
using inkling::text::Tokenizer;

int g_failures = 0;

#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                  \
      ++g_failures;                                                         \
    }                                                                       \
  } while (false)

std::string ReadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::string FromHex(std::string_view hex) {
  std::string out;
  for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back(static_cast<char>(
        std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
  return out;
}

std::string Join(const std::vector<TokenId>& ids) {
  std::string out;
  for (std::size_t i = 0; i < ids.size(); ++i)
    out += (i ? " " : "") + std::to_string(ids[i]);
  return out;
}

void CheckVocabulary(const Tokenizer& tok) {
  CHECK(tok.VocabSize() == 202048);
  CHECK(tok.bos_id() == 200000 && tok.add_bos());
  CHECK(tok.eos_id() == 200001);
  CHECK(tok.pad_id() == 200018);
  // llama.cpp ends generation at eos and eot; <|eom|> ends a message inside
  // an assistant turn and is not declared as eom_token_id.
  const auto stops = tok.StopIds();
  CHECK(std::vector<TokenId>(stops.begin(), stops.end()) ==
        (std::vector<TokenId>{200001, 200008}));
  CHECK(tok.IsStop(200001) && tok.IsStop(200008) && !tok.IsStop(200007));
  CHECK(tok.FindSpecial("<|start|>") == 200022u);
  CHECK(tok.FindSpecial("<|message|>") == 200023u);
  CHECK(tok.FindSpecial("<|eom|>") == 200007u);
  CHECK(tok.FindSpecial("<|eot|>") == 200008u);
  CHECK(tok.FindSpecial("<|patch|>") == 200092u);
  CHECK(tok.Specials().size() == 2048);
  // Without special-token parsing every control spelling stays text (llama.cpp
  // differs for <|start|> and <|message|>; see gen_tokenizer_goldens.py).
  for (const auto id : tok.Encode("<|start|>x<|message|>y<|eot|>", false))
    CHECK(!tok.IsSpecial(id));
  // An upper-case run with a non-ASCII capital is one piece under the official
  // split regex ([\p{Lu}...]+), as Hugging Face tokenizers splits it; llama.cpp
  // approximates \p{Lu} with [^a-z] and gives C, Á, C instead.
  CHECK(tok.Encode("C\xC3\x81"
                   "C") == (std::vector<TokenId>{47, 118973}));
  CHECK(tok.IsSpecial(200000) && tok.IsSpecial(202047) &&
        !tok.IsSpecial(199999));
}

void CheckGoldens(const Tokenizer& tok, const std::string& path) {
  std::istringstream lines(ReadFile(path));
  std::string line;
  int cases = 0;
  while (std::getline(lines, line)) {
    const auto a = line.find('\t');
    const auto b = line.find('\t', a + 1);
    CHECK(a != std::string::npos && b != std::string::npos);
    if (a == std::string::npos || b == std::string::npos)
      continue;
    const bool special = line.substr(0, a) == "P";
    const std::string text =
        FromHex(std::string_view(line).substr(a + 1, b - a - 1));
    const std::string expected = line.substr(b + 1);
    const auto ids = tok.Encode(text, special);
    ++cases;
    if (Join(ids) != expected) {
      ++g_failures;
      std::fprintf(stderr,
                   "mismatch (%s) %s\n  llama.cpp: %s\n  gufo:      %s\n",
                   special ? "special" : "ordinary",
                   line.substr(a + 1, b - a - 1).c_str(), expected.c_str(),
                   Join(ids).c_str());
    }
    CHECK(tok.Decode(ids) == text);
  }
  CHECK(cases >= 70);
  std::printf("%d llama.cpp golden cases\n", cases);
}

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
  const auto tok = Tokenizer::CreateFromGguf(std::string(model), &error);
  if (!tok) {
    std::fprintf(stderr, "cannot load the tokenizer of %s: %s\n", model,
                 error.c_str());
    return 1;
  }
  if (argc >= 5 && std::string(argv[2]) == "--encode-file") {
    const bool special = !(argc >= 6 && std::string(argv[5]) == "--ordinary");
    std::ofstream(argv[4]) << Join(tok->Encode(ReadFile(argv[3]), special))
                           << "\n";
    return 0;
  }
  CheckVocabulary(*tok);
  CheckGoldens(*tok, GLIMMER_TOKENIZER_GOLDENS);
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failures\n", g_failures);
    return 1;
  }
  std::printf("PASS\n");
  return 0;
}
