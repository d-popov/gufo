#include "src/models/muse_glimmer/text/glimmer_stream_dialect.hpp"

#include <algorithm>
#include <gufo/ext/json.hpp>
#include <span>
#include <utility>
#include <vector>

namespace gufo::models::muse_glimmer {
namespace {
constexpr std::string_view kOpen = "<atem:function_calls>";
constexpr std::string_view kInvoke = "<atem:invoke name=\"";
constexpr std::string_view kParameter = "<atem:parameter name=\"";
constexpr std::string_view kValueClose = "</atem:parameter>";
constexpr std::string_view kInvokeClose = "</atem:invoke>";
constexpr std::string_view kClose = "</atem:function_calls>";
constexpr std::string_view kPublishedReasoning = "to=self<|message|>";
constexpr std::string_view kMessageEnd = "<|eom|>";
constexpr std::string_view kTurnEnd = "<|eot|>";
constexpr std::string_view kAssistant = "<|start|>assistant";
constexpr std::string_view kMessage = "<|message|>";

bool Space(char c) {
  return c == ' ' || c == '\n' || c == '\r' || c == '\t';
}
void SkipSpace(std::string_view s, std::size_t* at) {
  while (*at < s.size() && Space(s[*at]))
    ++*at;
}

std::string Attr(std::string_view s) {
  // Decode only the entities the template emits. Single pass: &amp;quot;
  // means the literal &quot;, not a quote.
  static constexpr std::pair<std::string_view, char> entities[] = {
      {"&amp;", '&'},
      {"&quot;", '"'},
      {"&#39;", '\''},
      {"&lt;", '<'},
      {"&gt;", '>'}};
  std::string out;
  for (std::size_t i = 0; i < s.size();) {
    bool found = false;
    for (const auto& [entity, value] : entities) {
      if (s.substr(i).starts_with(entity)) {
        out += value;
        i += entity.size();
        found = true;
        break;
      }
    }
    if (!found)
      out += s[i++];
  }
  return out;
}

/// Bytes at the end which could be the start of `closer`; do not publish
/// them as argument deltas until they settle.
std::size_t HeldSuffix(std::string_view s, std::string_view closer) {
  auto n = std::min(s.size(), closer.size() - 1);
  while (n && !s.ends_with(closer.substr(0, n)))
    --n;
  return n;
}

enum class Result { kComplete, kPartial, kBad };

Result Parse(std::string_view text, std::size_t at, ext::ScannedToolCall* call,
             std::size_t* end) {
  at += kOpen.size();
  auto literal = [&](std::string_view s) {
    if (text.substr(at).starts_with(s)) {
      at += s.size();
      return Result::kComplete;
    }
    return s.starts_with(text.substr(at)) ? Result::kPartial : Result::kBad;
  };
  auto tag_name = [&](std::string* name) {
    const auto quote = text.find('"', at);
    if (quote == std::string_view::npos)
      return Result::kPartial;
    if (quote == at)
      return Result::kBad;
    *name = Attr(text.substr(at, quote - at));
    at = quote;
    return literal("\">");
  };
  SkipSpace(text, &at);
  auto r = literal(kInvoke);
  if (r != Result::kComplete)
    return r;
  r = tag_name(&call->name);
  if (r != Result::kComplete) {
    call->name.clear();
    return r;
  }
  while (true) {
    SkipSpace(text, &at);
    if (text.substr(at).starts_with(kInvokeClose)) {
      at += kInvokeClose.size();
      SkipSpace(text, &at);
      r = literal(kClose);
      if (r != Result::kComplete)
        return r;
      *end = at;
      call->valid = true;
      call->complete = true;
      return Result::kComplete;
    }
    if (kInvokeClose.starts_with(text.substr(at)))
      return Result::kPartial;
    r = literal(kParameter);
    if (r != Result::kComplete)
      return r;
    std::string name;
    r = tag_name(&name);
    if (r != Result::kComplete)
      return r;
    for (const auto& arg : call->arguments)
      if (arg.name == name)
        return Result::kBad;
    const auto close = text.find(kValueClose, at);
    if (close == std::string_view::npos) {
      const auto body = text.substr(at);
      call->unfinished = ext::ScannedToolArgument{
          std::move(name),
          std::string(
              body.substr(0, body.size() - HeldSuffix(body, kValueClose))),
          true};
      return Result::kPartial;
    }
    // Atem values have no type marker. Both syntax openers are equal, so
    // Gufo's host uses the declared schema to choose raw string or JSON.
    call->arguments.push_back(
        {std::move(name), std::string(text.substr(at, close - at)), true});
    at = close + kValueClose.size();
  }
}

void Scan(std::string_view text, std::span<const std::string_view>,
          std::vector<ext::ScannedToolCall>* calls,
          std::vector<std::pair<std::size_t, std::size_t>>* spans,
          bool partial) {
  auto at = text.find(kOpen);
  while (at != std::string_view::npos) {
    ext::ScannedToolCall call;
    std::size_t end = 0;
    const auto r = Parse(text, at, &call, &end);
    if (r == Result::kComplete) {
      calls->push_back(std::move(call));
      spans->emplace_back(at, end);
      at = text.find(kOpen, end);
    } else if (r == Result::kPartial) {
      if (partial && !call.name.empty()) {
        call.valid = true;
        calls->push_back(std::move(call));
      }
      return;
    } else {
      // A malformed block is content, never a partial tool call.
      at = text.find(kOpen, at + kOpen.size());
    }
  }
}
}  // namespace

ext::ToolDialect MakeGlimmerStreamToolDialect() {
  ext::ToolDialect dialect;
  dialect.id = kGlimmerDialectId;
  dialect.markers = {kOpen};
  dialect.closers = {kClose};
  dialect.reasoning_markers = {"<atem:function_calls>\n<atem:invoke name=\""};
  dialect.scan_tool_calls = &Scan;
  auto& s = dialect.syntax.emplace();
  s.open = kOpen;
  s.name_prefix = "\n<atem:invoke name=\"";
  s.name_suffix = "\">\n";
  s.close = "</atem:invoke>\n</atem:function_calls>";
  s.name_delimiters = "<\" ";
  auto& tagged = s.tagged.emplace();
  tagged.parameter_open = kParameter;
  tagged.raw_value_open = "\">";
  tagged.typed_value_open = "\">";
  tagged.value_close = "</atem:parameter>\n";
  s.reasoning_header = true;
  return dialect;
}

sampling::JsonConstraint::ToolSyntax GlimmerNativeToolSyntax() {
  auto s = *MakeGlimmerStreamToolDialect().syntax;
  s.open = " to=";
  s.name_prefix.clear();
  s.name_suffix = kMessage;
  s.repeat_prefix = "<atem:function_calls>\n<atem:invoke name=\"";
  s.repeat_suffix = "\">\n";
  s.call_separator = kGlimmerCallSeparator;
  s.reasoning_header = false;
  return s;
}

ext::ReasoningMarkup GlimmerStreamReasoningMarkers() {
  return {std::string(kPublishedReasoning), std::string(kMessageEnd), true};
}

ext::ReasoningMarkup GlimmerNativeReasoningMarkers() {
  return {std::string(kGlimmerReasoningOpen),
          std::string(kGlimmerReasoningClose), true};
}

bool GlimmerStream::Header(std::string* out, std::string* error) {
  auto h = std::string_view(pending_);
  if (h.starts_with(kAssistant))
    h.remove_prefix(kAssistant.size());
  if (!h.starts_with(" to=") || h.size() <= 4) {
    failed_ = true;
    if (error)
      *error = "Invalid Muse Glimmer assistant channel header";
    return false;
  }
  h.remove_prefix(4);
  reasoning_ = h == "self";
  if (reasoning_)
    out->append(kPublishedReasoning);
  header_ = false;
  pending_.clear();
  return true;
}

bool GlimmerStream::Push(std::string_view piece, std::string* out,
                         std::string* error) {
  if (failed_)
    return false;
  pending_.append(piece);
  while (!pending_.empty()) {
    if (header_) {
      const auto end = pending_.find(kMessage);
      if (end == std::string::npos)
        return true;
      std::string tail = pending_.substr(end + kMessage.size());
      pending_.resize(end);
      if (!Header(out, error))
        return false;
      pending_ = std::move(tail);
      continue;
    }
    const auto control = pending_.find("<|");
    if (control == std::string::npos) {
      const auto held = pending_.back() == '<' ? 1U : 0U;
      out->append(pending_, 0, pending_.size() - held);
      pending_.erase(0, pending_.size() - held);
      return true;
    }
    out->append(pending_, 0, control);
    pending_.erase(0, control);
    const auto close = pending_.find("|>");
    if (close == std::string::npos)
      return true;
    const auto token = std::string_view(pending_).substr(0, close + 2);
    if (token == kMessageEnd || token == kTurnEnd ||
        token == "<|end_of_text|>") {
      if (reasoning_)
        out->append(kMessageEnd);
      reasoning_ = false;
      header_ = true;
    } else {
      out->append(token);
    }
    pending_.erase(0, close + 2);
  }
  return true;
}

bool GlimmerStream::Finish(std::string* out, std::string* error) {
  if (failed_)
    return false;
  if (header_ && !pending_.empty()) {
    if (error)
      *error = "Incomplete Muse Glimmer assistant channel header";
    failed_ = true;
    return false;
  }
  out->append(pending_);
  pending_.clear();
  return true;
}

}  // namespace gufo::models::muse_glimmer
