#ifndef GUFO_CORE_GGUF_TEMPLATE_SCAN_HPP_
#define GUFO_CORE_GGUF_TEMPLATE_SCAN_HPP_

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace gufo::core {

/// How a finding is handled: kWarn is logged, kBlock refuses the model.
enum class TemplateSeverity { kWarn, kBlock };

struct TemplateFinding {
  TemplateSeverity severity{TemplateSeverity::kWarn};
  /// Stable kebab-case rule name, e.g. `jinja-dunder-access`.
  std::string rule;
  std::string message;
  /// Byte offset of the match in the scanned template.
  std::size_t offset{0};
  /// The matched text with control and invisible characters escaped, at most
  /// 80 bytes.
  std::string excerpt;
};

struct TemplateScan {
  std::vector<TemplateFinding> findings;
  /// More findings existed than the 64 kept.
  bool truncated{false};

  [[nodiscard]] bool Blocked() const noexcept;
};

/// Scans a GGUF `tokenizer.chat_template` (Jinja) for content that no honest
/// chat template needs: sandbox-escape constructs, file or shell access,
/// hidden characters, unbounded loops, exfiltration targets and instructions
/// aimed at the model or hiding things from the user.
///
/// Gufo never executes the template (each family renders its prompt natively
/// and pins or hashes the template), but other engines that load the same
/// file do, and the text itself can carry instructions. The scan is a
/// heuristic: a clean result does not prove a template safe.
[[nodiscard]] TemplateScan ScanChatTemplate(std::string_view text);

/// One line per finding, `rule at byte N: message [excerpt]`.
[[nodiscard]] std::string DescribeTemplateFinding(
    const TemplateFinding& finding);

}  // namespace gufo::core

#endif  // GUFO_CORE_GGUF_TEMPLATE_SCAN_HPP_
