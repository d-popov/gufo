// Renderer reproducing Muse Glimmer 1.5's chat template (the GGUF's
// tokenizer.chat_template, checked in as
// tests/text/goldens/glimmer_chat_template.jinja) byte for byte, without a
// Jinja engine. Verified against jinja2 goldens in the environment of
// transformers' apply_chat_template (tests/text/goldens/
// glimmer_render_cases.json, from tests/text/tools/gen_glimmer_goldens.py).
//
// The prompt is one system message (identity, cutoff and current date, the
// caller's first system or developer message, tool declarations, reasoning
// strength, the valid recipients), then one message per turn. Assistant
// messages are addressed: `to=self` (reasoning), `to=user` (the answer),
// `to=commentary` (text before calls) and `to=NAME` (one call per message, as
// an <atem:function_calls> block).
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gufo::models::muse_glimmer::text {

/// Control-token spellings the template writes.
inline constexpr std::string_view kBeginOfText = "<|begin_of_text|>";
inline constexpr std::string_view kStart = "<|start|>";
inline constexpr std::string_view kMessage = "<|message|>";
inline constexpr std::string_view kEndOfMessage = "<|eom|>";
inline constexpr std::string_view kEndOfTurn = "<|eot|>";
inline constexpr std::string_view kPatch = "<|patch|>";
inline constexpr std::string_view kVideo = "<|video|>";

struct ToolCall {
  std::string id;
  std::string name;
  /// A JSON object; empty means {}. Number tokens are kept as written.
  std::string arguments_json;
};

struct ContentPart {
  enum class Kind { kText, kImage, kVideo };
  Kind kind{Kind::kText};
  std::string text;
};

struct Message {
  /// system | developer | user | assistant | tool; other roles are skipped,
  /// as the template skips them.
  std::string role;
  enum class Content { kNone, kString, kParts };
  Content content_kind{Content::kString};
  std::string content;             // when kString
  std::vector<ContentPart> parts;  // when kParts
  /// A tool result's function name; when empty, the name of the call whose id
  /// is tool_call_id.
  std::string name;
  std::string reasoning_content;
  std::string tool_call_id;
  std::vector<ToolCall> tool_calls;

  static Message Text(std::string role, std::string text) {
    Message m;
    m.role = std::move(role);
    m.content = std::move(text);
    return m;
  }
};

/// One OpenAI-style tool object ({"type":"function","function":{...}}), a
/// bare function object, or a namespace ({"type":"namespace","name",
/// "description","defer_loading","tools":[...]}), as JSON text.
struct Tool {
  std::string definition_json;
};

struct RenderOptions {
  /// low, medium, high or xhigh (the template's names). Unset or empty: xhigh,
  /// the template default. Any other name is the template's error.
  std::optional<std::string> reasoning_effort;
  /// "Current date: ...", as strftime_now('%Y-%m-%d') writes it. Empty: no
  /// date line (the template without strftime_now).
  std::string current_date;
  std::string cutoff_date{"2026-02-28"};
  /// tool_name_and_description or tool_name_only: how deferred tools are
  /// declared.
  std::string deferred_render_mode{"tool_name_and_description"};
  /// OpenAI's response_format object, as JSON text. A json_schema format
  /// with an object schema asks the final answer to follow the schema; other
  /// formats add nothing.
  std::optional<std::string> response_format_json;
  /// Unset or true: reasoning is rendered for every assistant message, as the
  /// template does. False: dropped for assistant messages before the last
  /// user message (a Gufo-level option; the template has no such rule).
  std::optional<bool> preserve_thinking;
  /// Appends "<|start|>assistant": the model continues with a recipient.
  bool add_generation_prompt{false};
};

/// The prompt as a sequence of control-token literals and plain-text spans.
/// The template breaks every "<|" in caller text, so text spans never hold a
/// control-token spelling; tokenize them without special tokens.
struct Rendered {
  struct Item {
    bool control{false};  // true: a control-token spelling
    std::string text;
  };
  std::vector<Item> items;
  /// Item indices of image (<|patch|>) and video (<|video|>) placeholders, in
  /// order.
  std::vector<std::size_t> media_items;
  /// Concatenation, equal to the template output.
  [[nodiscard]] std::string Text() const;
};

/// Renders `messages` and `tools`. On failure returns false with the
/// template's error text (raise_exception) or a JSON error in `error`.
[[nodiscard]] bool RenderChat(const std::vector<Message>& messages,
                              const std::vector<Tool>& tools,
                              const RenderOptions& options, Rendered* out,
                              std::string* error);

}  // namespace gufo::models::muse_glimmer::text
