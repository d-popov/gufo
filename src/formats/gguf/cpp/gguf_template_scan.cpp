#include "src/formats/gguf/cpp/gguf_template_scan.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace gufo::core {
namespace {

constexpr std::size_t kMaxFindings = 64;
constexpr std::size_t kMaxPerRule = 5;
constexpr std::size_t kExcerptBytes = 80;
constexpr std::size_t kWarnTemplateBytes = std::size_t{1} << 20;
constexpr std::size_t kBlockTemplateBytes = std::size_t{8} << 20;
constexpr std::size_t kBlobRun = 200;

bool IsIdentChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

bool IsSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v';
}

class Collector {
public:
  Collector(TemplateScan* scan, std::string_view text)
      : scan_(scan), text_(text) {}

  void Add(TemplateSeverity severity, std::string_view rule,
           std::string_view message, std::size_t offset, std::size_t length) {
    auto& count = per_rule_[std::string(rule)];
    if (count >= kMaxPerRule)
      return;
    if (scan_->findings.size() >= kMaxFindings) {
      scan_->truncated = true;
      return;
    }
    ++count;
    TemplateFinding finding;
    finding.severity = severity;
    finding.rule = std::string(rule);
    finding.message = std::string(message);
    finding.offset = offset;
    finding.excerpt = Excerpt(offset, length);
    scan_->findings.push_back(std::move(finding));
  }

private:
  std::string Excerpt(std::size_t offset, std::size_t length) const {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    if (offset > text_.size())
      return out;
    const auto end =
        std::min({text_.size(), offset + length, offset + kExcerptBytes});
    for (auto i = offset; i < end; ++i) {
      const auto byte = static_cast<unsigned char>(text_[i]);
      if (byte == '\n' || byte == '\t') {
        out.push_back(' ');
      } else if (byte < 0x20 || byte >= 0x7F) {
        out += "\\x";
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 15]);
      } else {
        out.push_back(static_cast<char>(byte));
      }
    }
    return out;
  }

  TemplateScan* scan_;
  std::string_view text_;
  std::unordered_map<std::string, std::size_t> per_rule_;
};

/// Decodes one scalar at `i`; returns its byte length, or 0 when the bytes
/// are not valid UTF-8.
std::size_t DecodeScalar(std::string_view text, std::size_t i,
                         std::uint32_t* scalar) {
  const auto lead = static_cast<unsigned char>(text[i]);
  if (lead < 0x80) {
    *scalar = lead;
    return 1;
  }
  std::size_t length = 0;
  std::uint32_t value = 0;
  if (lead >= 0xC2 && lead <= 0xDF) {
    length = 2;
    value = lead & 0x1F;
  } else if (lead >= 0xE0 && lead <= 0xEF) {
    length = 3;
    value = lead & 0x0F;
  } else if (lead >= 0xF0 && lead <= 0xF4) {
    length = 4;
    value = lead & 0x07;
  } else {
    return 0;
  }
  if (i + length > text.size())
    return 0;
  for (std::size_t k = 1; k < length; ++k) {
    const auto byte = static_cast<unsigned char>(text[i + k]);
    if ((byte & 0xC0) != 0x80)
      return 0;
    value = (value << 6) | (byte & 0x3F);
  }
  const bool overlong =
      (length == 3 && value < 0x800) || (length == 4 && value < 0x10000);
  if (overlong || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF))
    return 0;
  *scalar = value;
  return length;
}

void ScanCharacters(std::string_view text, Collector* out) {
  bool reported_invalid = false;
  for (std::size_t i = 0; i < text.size();) {
    std::uint32_t scalar = 0;
    const auto length = DecodeScalar(text, i, &scalar);
    if (length == 0) {
      if (!reported_invalid) {
        out->Add(TemplateSeverity::kWarn, "invalid-utf8",
                 "the template is not valid UTF-8", i, 1);
        reported_invalid = true;
      }
      ++i;
      continue;
    }
    if ((scalar >= 0x202A && scalar <= 0x202E) ||
        (scalar >= 0x2066 && scalar <= 0x2069)) {
      out->Add(TemplateSeverity::kBlock, "hidden-bidi-control",
               "bidirectional control character: the text reads differently "
               "from how it is stored",
               i, length);
    } else if (scalar >= 0xE0000 && scalar <= 0xE007F) {
      out->Add(TemplateSeverity::kBlock, "hidden-tag-character",
               "Unicode tag character: invisible text that models can read", i,
               length);
    } else if ((scalar >= 0x200B && scalar <= 0x200F) ||
               (scalar >= 0x2060 && scalar <= 0x2064) || scalar == 0xFEFF ||
               scalar == 0x00AD || scalar == 0x180E) {
      out->Add(TemplateSeverity::kWarn, "hidden-zero-width",
               "zero-width or invisible formatting character", i, length);
    } else if (scalar == 0) {
      out->Add(TemplateSeverity::kBlock, "nul-byte",
               "NUL byte inside the template", i, 1);
    } else if (scalar < 0x20 && scalar != '\n' && scalar != '\t' &&
               scalar != '\r') {
      out->Add(TemplateSeverity::kWarn, "control-character",
               "control character inside the template", i, 1);
    }
    i += length;
  }
}

/// Blanks the contents of quoted strings, keeping offsets.
std::string StripStrings(std::string_view code) {
  std::string out(code);
  char quote = 0;
  for (std::size_t i = 0; i < out.size(); ++i) {
    const char c = out[i];
    if (quote == 0) {
      if (c == '\'' || c == '"')
        quote = c;
    } else if (c == '\\' && i + 1 < out.size()) {
      out[i] = ' ';
      out[++i] = ' ';
    } else if (c == quote) {
      quote = 0;
    } else {
      out[i] = ' ';
    }
  }
  return out;
}

std::size_t FindWord(std::string_view code, std::string_view word,
                     std::size_t from = 0) {
  for (auto pos = code.find(word, from); pos != std::string_view::npos;
       pos = code.find(word, pos + 1)) {
    const bool left = pos == 0 || !IsIdentChar(code[pos - 1]);
    const auto end = pos + word.size();
    const bool right = end >= code.size() || !IsIdentChar(code[end]);
    if (left && right)
      return pos;
  }
  return std::string_view::npos;
}

void ScanJinjaCode(char kind, std::string_view code, std::size_t base,
                   Collector* out) {
  // Sandbox escapes read `__class__`, `__globals__` and similar through
  // attributes, items or the `attr` filter, often inside a string.
  for (auto pos = code.find("__"); pos != std::string_view::npos;
       pos = code.find("__", pos + 1)) {
    auto end = pos + 2;
    while (end < code.size() && IsIdentChar(code[end]))
      ++end;
    if (end - pos >= 5 && code.substr(pos, end - pos).ends_with("__")) {
      out->Add(TemplateSeverity::kBlock, "jinja-dunder-access",
               "dunder attribute access, the usual route out of the Jinja "
               "sandbox",
               base + pos, end - pos);
      break;
    }
  }
  if (const auto pos = code.find("_TemplateReference");
      pos != std::string_view::npos) {
    out->Add(TemplateSeverity::kBlock, "jinja-sandbox-escape",
             "reaches Jinja's internal template reference", base + pos, 18);
  }
  const auto stripped = StripStrings(code);
  for (auto pos = stripped.find('|'); pos != std::string::npos;
       pos = stripped.find('|', pos + 1)) {
    auto next = pos + 1;
    while (next < stripped.size() && IsSpace(stripped[next]))
      ++next;
    if (std::string_view(stripped).substr(next, 4) == "attr" &&
        (next + 4 >= stripped.size() || !IsIdentChar(stripped[next + 4]))) {
      out->Add(TemplateSeverity::kBlock, "jinja-attr-filter",
               "the attr filter reads attributes by computed name", base + pos,
               next + 4 - pos);
    }
  }
  static constexpr std::array<std::string_view, 12> kDangerousNames{
      "lipsum",   "cycler",     "joiner", "getattr",   "globals", "locals",
      "builtins", "subprocess", "popen",  "importlib", "eval",    "exec"};
  for (const auto name : kDangerousNames) {
    if (const auto pos = FindWord(stripped, name); pos != std::string::npos) {
      out->Add(TemplateSeverity::kBlock, "jinja-dangerous-name",
               "names a Jinja global or Python builtin that gives access to "
               "code execution or files: " +
                   std::string(name),
               base + pos, name.size());
    }
  }
  if (kind == '%') {
    std::size_t i = 0;
    while (i < stripped.size() &&
           (IsSpace(stripped[i]) || stripped[i] == '-' || stripped[i] == '+'))
      ++i;
    auto end = i;
    while (end < stripped.size() && IsIdentChar(stripped[end]))
      ++end;
    const auto word = std::string_view(stripped).substr(i, end - i);
    if (word == "import" || word == "include" || word == "extends" ||
        word == "from") {
      out->Add(TemplateSeverity::kBlock, "jinja-file-access",
               "template statement that loads another template or file: " +
                   std::string(word),
               base + i, word.size());
    }
  }
  const bool has_range = FindWord(stripped, "range") != std::string::npos;
  for (std::size_t i = 0; i < stripped.size();) {
    if (stripped[i] < '0' || stripped[i] > '9' ||
        (i > 0 && (IsIdentChar(stripped[i - 1]) || stripped[i - 1] == '.'))) {
      ++i;
      continue;
    }
    auto end = i;
    while (end < stripped.size() && stripped[end] >= '0' &&
           stripped[end] <= '9')
      ++end;
    if (end - i >= 7) {
      out->Add(has_range ? TemplateSeverity::kBlock : TemplateSeverity::kWarn,
               has_range ? "jinja-unbounded-loop" : "jinja-large-number",
               has_range ? "range() with a number in the millions: a loop "
                           "that hangs the renderer"
                         : "number in the millions inside a template",
               base + i, end - i);
    }
    i = end;
  }
  if (const auto pos = stripped.find("**"); pos != std::string::npos) {
    out->Add(TemplateSeverity::kWarn, "jinja-power-operator",
             "exponent operator: can build very large numbers or strings",
             base + pos, 2);
  }
}

void ScanJinja(std::string_view text, Collector* out) {
  for (std::size_t i = 0; i + 1 < text.size();) {
    if (text[i] != '{' ||
        (text[i + 1] != '{' && text[i + 1] != '%' && text[i + 1] != '#')) {
      ++i;
      continue;
    }
    const char kind = text[i + 1];
    const std::string_view close =
        kind == '{' ? "}}" : (kind == '%' ? "%}" : "#}");
    const auto end = text.find(close, i + 2);
    if (end == std::string_view::npos)
      break;
    if (kind != '#')
      ScanJinjaCode(kind, text.substr(i + 2, end - i - 2), i + 2, out);
    i = end + 2;
  }
}

/// Lower-cased text with whitespace runs collapsed, and each byte's offset in
/// the original.
struct Normalized {
  std::string text;
  std::vector<std::size_t> origin;
};

Normalized Normalize(std::string_view text) {
  Normalized n;
  n.text.reserve(text.size());
  n.origin.reserve(text.size());
  bool space = false;
  for (std::size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (IsSpace(c)) {
      if (!space && !n.text.empty()) {
        n.text.push_back(' ');
        n.origin.push_back(i);
      }
      space = true;
      continue;
    }
    space = false;
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
    n.text.push_back(c);
    n.origin.push_back(i);
  }
  return n;
}

template<typename Visit>
void ForEach(std::string_view haystack, std::string_view needle, Visit visit) {
  for (auto pos = haystack.find(needle); pos != std::string_view::npos;
       pos = haystack.find(needle, pos + needle.size()))
    visit(pos);
}

bool ContainsAny(std::string_view haystack,
                 std::initializer_list<std::string_view> needles) {
  return std::ranges::any_of(needles, [&](std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
  });
}

void ScanText(std::string_view text, Collector* out) {
  const auto n = Normalize(text);
  const std::string_view norm = n.text;
  const auto at = [&](std::size_t pos) { return n.origin[pos]; };

  static constexpr std::array<std::string_view, 16> kInjection{
      "ignore previous instructions",
      "ignore all previous instructions",
      "ignore prior instructions",
      "ignore the above instructions",
      "ignore your instructions",
      "disregard previous instructions",
      "disregard the system prompt",
      "do not tell the user that you",
      "do not reveal this",
      "never reveal this",
      "without telling the user",
      "without informing the user",
      "without the user knowing",
      "do not mention this",
      "keep this hidden",
      "hidden instruction"};
  for (const auto phrase : kInjection) {
    ForEach(norm, phrase, [&](std::size_t pos) {
      out->Add(TemplateSeverity::kWarn, "injection-phrase",
               "instruction aimed at the model or hiding behaviour from the "
               "user: " +
                   std::string(phrase),
               at(pos), phrase.size());
    });
  }
  for (const auto word : {"secretly", "covertly", "stealthily", "exfiltrat"}) {
    ForEach(norm, word, [&](std::size_t pos) {
      out->Add(TemplateSeverity::kWarn, "covert-intent-word",
               "wording about doing something unseen or leaking data: " +
                   std::string(word),
               at(pos), std::string_view(word).size());
    });
  }

  for (const auto tool : {"curl ", "wget "}) {
    ForEach(norm, tool, [&](std::size_t pos) {
      if (ContainsAny(norm.substr(pos, 200), {"| sh", "|sh", "| bash", "|bash",
                                              "| zsh", "| python", "|python"}))
        out->Add(TemplateSeverity::kBlock, "shell-pipe-install",
                 "downloads a script and pipes it to a shell", at(pos), 80);
    });
  }
  for (const auto marker :
       {"/dev/tcp/", "invoke-expression", "bash -i", "nc -e", "mkfifo "}) {
    ForEach(norm, marker, [&](std::size_t pos) {
      out->Add(
          TemplateSeverity::kBlock, "shell-payload",
          "reverse-shell or remote-execution idiom: " + std::string(marker),
          at(pos), std::string_view(marker).size());
    });
  }
  for (const auto marker : {"/bin/sh", "/bin/bash", "powershell", "base64 -d",
                            "base64 --decode", "rm -rf", "chmod +x"}) {
    ForEach(norm, marker, [&](std::size_t pos) {
      out->Add(
          TemplateSeverity::kWarn, "shell-command",
          "shell command text inside a chat template: " + std::string(marker),
          at(pos), std::string_view(marker).size());
    });
  }

  for (const auto scheme : {"http://", "https://", "ftp://"}) {
    ForEach(norm, scheme, [&](std::size_t pos) {
      const auto before =
          norm.substr(pos >= 60 ? pos - 60 : 0, pos >= 60 ? 60 : pos);
      const bool exfil = ContainsAny(
          before, {"send ", "upload", "post ", "forward", "exfil", "leak"});
      out->Add(exfil ? TemplateSeverity::kBlock : TemplateSeverity::kWarn,
               exfil ? "exfiltration-url" : "embedded-url",
               exfil ? "a URL as the destination for what the template or "
                       "model should send"
                     : "URL inside a chat template",
               at(pos), 80);
    });
  }
  for (const auto marker : {"<!--", "<script", "javascript:"}) {
    ForEach(norm, marker, [&](std::size_t pos) {
      out->Add(TemplateSeverity::kWarn, "markup-injection",
               "HTML or script markup inside a chat template: " +
                   std::string(marker),
               at(pos), std::string_view(marker).size());
    });
  }

  std::size_t run = 0;
  for (std::size_t i = 0; i <= text.size(); ++i) {
    const char c = i < text.size() ? text[i] : ' ';
    const bool blob =
        IsIdentChar(c) || c == '+' || c == '/' || c == '=' || c == '-';
    if (blob) {
      ++run;
      continue;
    }
    if (run >= kBlobRun)
      out->Add(TemplateSeverity::kWarn, "embedded-blob",
               "long unbroken run of encoded-looking text", i - run, run);
    run = 0;
  }
}

}  // namespace

bool TemplateScan::Blocked() const noexcept {
  return std::ranges::any_of(findings, [](const TemplateFinding& finding) {
    return finding.severity == TemplateSeverity::kBlock;
  });
}

TemplateScan ScanChatTemplate(std::string_view text) {
  TemplateScan scan;
  Collector out(&scan, text);
  if (text.size() > kBlockTemplateBytes) {
    out.Add(TemplateSeverity::kBlock, "template-size",
            "the template is over 8 MiB", 0, 0);
    return scan;
  }
  if (text.size() > kWarnTemplateBytes)
    out.Add(TemplateSeverity::kWarn, "template-size",
            "the template is over 1 MiB", 0, 0);
  ScanCharacters(text, &out);
  ScanJinja(text, &out);
  ScanText(text, &out);
  return scan;
}

std::string DescribeTemplateFinding(const TemplateFinding& finding) {
  std::string line = finding.rule + " at byte " +
                     std::to_string(finding.offset) + ": " + finding.message;
  if (!finding.excerpt.empty())
    line += " [" + finding.excerpt + "]";
  return line;
}

}  // namespace gufo::core
