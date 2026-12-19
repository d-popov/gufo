#pragma once

#include <gufo/ext/text.hpp>
#include <string>
#include <string_view>

namespace gufo::models::muse_glimmer {

inline constexpr std::string_view kGlimmerDialectId = "muse-glimmer-atem";
inline constexpr std::string_view kGlimmerReasoningOpen = " to=self<|message|>";
inline constexpr std::string_view kGlimmerReasoningClose = "<|start|>assistant";
inline constexpr std::string_view kGlimmerAnswerChannel = " to=user<|message|>";
inline constexpr std::string_view kGlimmerCallSeparator =
    "<|eom|><|start|>assistant";

/// The streamed dialect. A runner uses GlimmerStream first: headers naming
/// recipients are not content (a call's header otherwise looks like the answer
/// channel). Its scanner sees bare atem blocks, never ` to=...`.
/// No registration is performed here.
[[nodiscard]] ext::ToolDialect MakeGlimmerStreamToolDialect();
/// Model-token spelling for TextModelRunner::ToolGrammarSyntax: retains the
/// addressed header and repeated function name, as Loom's atem mapping does.
[[nodiscard]] sampling::JsonConstraint::ToolSyntax GlimmerNativeToolSyntax();
/// TextModelRunner::ReasoningDelimiters for GlimmerStream's published text.
[[nodiscard]] ext::ReasoningMarkup GlimmerStreamReasoningMarkers();
/// Model-token spelling for TextModelRunner::ReasoningGrammarMarkers.
[[nodiscard]] ext::ReasoningMarkup GlimmerNativeReasoningMarkers();

/// Incremental runner-side framing, starting just after the generation prompt
/// `<|start|>assistant`. Push accepts arbitrary token-piece boundaries. It
/// removes message headers/terminators, routes self blocks through published
/// reasoning delimiters and leaves call bodies intact. Commentary and user
/// bodies are content; tool recipients never become content headers.
/// State is per generation (and must be copied with speculative state).
class GlimmerStream {
public:
  /// Appends only settled text. False: invalid assistant channel header;
  /// no synthetic framing or content is produced for it.
  [[nodiscard]] bool Push(std::string_view piece, std::string* out,
                          std::string* error);
  /// Finishes an unterminated body. An incomplete header is an error. A
  /// truncated call remains partial for the dialect scanner to handle.
  [[nodiscard]] bool Finish(std::string* out, std::string* error);

private:
  bool Header(std::string* out, std::string* error);
  bool header_{true};
  bool reasoning_{false};
  bool failed_{false};
  std::string pending_;
};

}  // namespace gufo::models::muse_glimmer
