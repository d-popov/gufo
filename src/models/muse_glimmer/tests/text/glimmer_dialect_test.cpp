#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/models/muse_glimmer/text/glimmer_request.hpp"
#include "src/models/muse_glimmer/text/glimmer_stream_dialect.hpp"

namespace {
using namespace gufo::models::muse_glimmer;
int failures = 0;
#define CHECK(x)                                      \
  do {                                                \
    if (!(x)) {                                       \
      std::fprintf(stderr, "%d: %s\n", __LINE__, #x); \
      ++failures;                                     \
    }                                                 \
  } while (false)

const std::string call1 =
    "<atem:function_calls>\n<atem:invoke name=\"weather\">\n"
    "<atem:parameter name=\"city\"> Paris \n</atem:parameter>\n"
    "<atem:parameter name=\"days\">3</atem:parameter>\n"
    "</atem:invoke>\n</atem:function_calls>";
const std::string call2 =
    "<atem:function_calls>\n<atem:invoke name=\"search\">\n"
    "<atem:parameter name=\"q\">news</atem:parameter>\n"
    "</atem:invoke>\n</atem:function_calls>";

struct Found {
  std::vector<gufo::ext::ScannedToolCall> calls;
  std::vector<std::pair<std::size_t, std::size_t>> spans;
};
Found Scan(std::string_view text, bool partial) {
  Found f;
  const auto d = MakeGlimmerStreamToolDialect();
  d.scan_tool_calls(text, d.markers, &f.calls, &f.spans, partial);
  return f;
}

std::string Route(std::string_view raw, std::size_t chunk) {
  GlimmerStream stream;
  std::string out, error;
  for (std::size_t i = 0; i < raw.size(); i += chunk)
    CHECK(stream.Push(raw.substr(i, chunk), &out, &error));
  CHECK(stream.Finish(&out, &error));
  return out;
}

void Streaming() {
  const std::string raw =
      " to=self<|message|>Plan.<|eom|><|start|>assistant "
      "to=user<|message|>Answer.<|eot|>";
  const auto markup = GlimmerStreamReasoningMarkers();
  const std::string want = markup.open + "Plan." + markup.close + "Answer.";
  for (std::size_t chunk : {1U, 2U, 7U, 32U, 1000U}) {
    CHECK(Route(raw, chunk) == want);
    // Each call is addressed independently, not put in the answer channel.
    const std::string tools =
        " to=self<|message|>Two calls.<|eom|><|start|>assistant "
        "to=weather<|message|>" +
        call1 + "<|eom|><|start|>assistant to=search<|message|>" + call2 +
        "<|eot|>";
    const std::string routed = Route(tools, chunk);
    CHECK(routed == markup.open + "Two calls." + markup.close + call1 + call2);
    CHECK(routed.find("to=user") == std::string::npos);
    CHECK(routed.find("to=weather") == std::string::npos);
    auto f = Scan(routed, false);
    CHECK(f.calls.size() == 2);
  }
  CHECK(Route(" to=weather<|message|>" + call1 + "<|eot|>", 1) == call1);
  CHECK(Route(" to=commentary<|message|>Checking.<|eom|><|start|>assistant "
              "to=weather<|message|>" +
                  call1,
              1) == "Checking." + call1);
  // Pieces matching only part of a terminator must not leak into output.
  GlimmerStream stream;
  std::string out, error;
  CHECK(stream.Push(" to=user<|message|>Answer<|eo", &out, &error));
  CHECK(out == "Answer");
  CHECK(stream.Push("t|>", &out, &error));
  CHECK(out == "Answer");
  CHECK(stream.Finish(&out, &error));
  GlimmerStream bad;
  CHECK(!bad.Push(" to=<|message|>", &out, &error));
  GlimmerStream incomplete;
  CHECK(incomplete.Push(" to=weat", &out, &error));
  CHECK(!incomplete.Finish(&out, &error));
}

void Calls() {
  const auto d = MakeGlimmerStreamToolDialect();
  CHECK(d.syntax && d.syntax->open == d.markers.front());
  CHECK(d.markers.front().find('<') != std::string::npos);
  CHECK(d.syntax->tagged->raw_value_open == d.syntax->tagged->typed_value_open);
  const auto native = GlimmerNativeToolSyntax();
  CHECK(native.open == " to=");
  CHECK(native.repeat_prefix == "<atem:function_calls>\n<atem:invoke name=\"");
  CHECK(native.call_separator == kGlimmerCallSeparator);
  CHECK(GlimmerNativeReasoningMarkers().close == kGlimmerReasoningClose);

  auto f = Scan("before" + call1 + "between" + call2 + "after", false);
  CHECK(f.calls.size() == 2 && f.spans.size() == 2);
  if (f.calls.size() == 2) {
    CHECK(f.calls[0].name == "weather" && f.calls[1].name == "search");
    CHECK(f.calls[0].valid && f.calls[0].complete);
    CHECK(f.calls[0].arguments.size() == 2);
    CHECK(f.calls[0].arguments[0].value == " Paris \n");
    CHECK(f.calls[0].arguments[1].value == "3");
    CHECK(f.spans[0] == std::make_pair(std::size_t(6), 6 + call1.size()));
  }
  // Incremental scanner results: closed arguments and unfinished raw strings
  // never shrink as the parameter closer arrives byte by byte.
  std::string previous;
  for (std::size_t n = 0; n <= call1.size(); ++n) {
    auto partial = Scan(std::string_view(call1).substr(0, n), true);
    CHECK(partial.calls.size() <= 1);
    if (partial.calls.empty())
      continue;
    const auto& c = partial.calls.front();
    CHECK(c.name == "weather" && c.valid);
    std::string city;
    if (!c.arguments.empty())
      city = c.arguments.front().value;
    else if (c.unfinished)
      city = c.unfinished->value;
    CHECK(city.starts_with(previous));
    previous = city;
    CHECK(c.complete == (n == call1.size()));
    CHECK(partial.spans.empty() == !c.complete);
  }
  CHECK(previous == " Paris \n");
  const auto prefix = call1.substr(0, call1.find("</atem:parameter>"));
  CHECK(Scan(prefix, false).calls.empty());
  const auto p = Scan(prefix, true);
  CHECK(p.calls.size() == 1 && p.calls[0].unfinished && !p.calls[0].complete);
  CHECK(Scan(" to=user<|message|>Answer", false).calls.empty());
  CHECK(Scan(" to=weather<|message|>", true).calls.empty());

  const std::string malformed =
      "<atem:function_calls>\n<atem:invoke "
      "name=\"weather\">\n<bad>\n</atem:invoke>\n</atem:function_calls>";
  CHECK(Scan(malformed, true).calls.empty());
  CHECK(Scan(malformed, false).spans.empty());
  CHECK(Scan(malformed + call2, false).calls.size() == 1);
  CHECK(Scan("<atem:function_calls>\n<atem:invoke "
             "name=\"\">\n</atem:invoke>\n</atem:function_calls>",
             true)
            .calls.empty());
  const std::string dup =
      "<atem:function_calls><atem:invoke name=\"f\"><atem:parameter "
      "name=\"a\">1</atem:parameter><atem:parameter "
      "name=\"a\">2</atem:parameter></atem:invoke></atem:function_calls>";
  CHECK(Scan(dup, true).calls.empty());
  auto escaped = Scan(
      "<atem:function_calls><atem:invoke "
      "name=\"a&amp;quot;&quot;\"><atem:parameter name=\"&lt;x&gt;\">[1, "
      "true]</atem:parameter></atem:invoke></atem:function_calls>",
      false);
  CHECK(escaped.calls.size() == 1);
  if (!escaped.calls.empty()) {
    CHECK(escaped.calls[0].name == "a&quot;\"");
    CHECK(escaped.calls[0].arguments[0].name == "<x>");
    CHECK(escaped.calls[0].arguments[0].value == "[1, true]");
  }
}

void Request() {
  gufo::ext::ChatRequest request(
      {{gufo::ext::ChatRole::kDeveloper, "Be brief."},
       {gufo::ext::ChatRole::kUser, "Hi"}});
  request.reasoning.effort = gufo::ReasoningEffort::kLow;
  text::Rendered rendered;
  std::string error;
  CHECK(text::RenderRequest(request, "2026-12-19", &rendered, &error));
  CHECK(rendered.Text().find("Reasoning strength: 8.") != std::string::npos);
  CHECK(rendered.Text().find("Current date: 2026-12-19.") != std::string::npos);
  CHECK(rendered.Text().find("Be brief.") != std::string::npos);
  CHECK(rendered.Text().ends_with("<|start|>assistant"));
  gufo::ext::ChatMessage call(gufo::ext::ChatRole::kAssistant, "", "", "Plan.");
  gufo::ext::ChatMessage::ToolCall tc;
  tc.id = "c1";
  tc.name = "weather";
  tc.arguments = {{"city", "Paris", true},
                  {"days", "3", false},
                  {"more", "[true, null]", false}};
  call.tool_calls.push_back(tc);
  gufo::ext::ChatMessage result(gufo::ext::ChatRole::kTool, "sunny");
  result.tool_call_id = "c1";
  request.messages.push_back(call);
  request.messages.push_back(result);
  CHECK(text::RenderRequest(request, {}, &rendered, &error));
  CHECK(rendered.Text().find("assistant to=self<|message|>Plan.<|eom|>") !=
        std::string::npos);
  CHECK(rendered.Text().find(
            "<atem:parameter name=\"more\">[true, null]</atem:parameter>") !=
        std::string::npos);
  CHECK(rendered.Text().find("tool weather<|message|><tool_output "
                             "name=\"weather\">\nsunny\n</tool_output>") !=
        std::string::npos);
  request.messages.emplace_back(gufo::ext::ChatRole::kUser, "Thanks");
  request.reasoning.preserve_thinking = false;
  CHECK(text::RenderRequest(request, {}, &rendered, &error));
  CHECK(rendered.Text().find("Plan.") == std::string::npos);
  request.response_format_responses = true;
  request.response_format_json =
      R"({"type":"json_schema","name":"r","schema":{"type":"object","properties":{"a":{"type":"string"}}}})";
  CHECK(text::RenderRequest(request, {}, &rendered, &error));
  CHECK(
      rendered.Text().find(
          R"(must adhere to the following json schema: {"type": "object", "properties": {"a": {"type": "string"}}})") !=
      std::string::npos);
  request.reasoning.enabled = false;
  CHECK(!text::RenderRequest(request, {}, &rendered, &error));
  request.reasoning.enabled.reset();
  request.reasoning.effort = gufo::ReasoningEffort::kMax;
  CHECK(!text::RenderRequest(request, {}, &rendered, &error));
}
}  // namespace

int main() {
  Streaming();
  Calls();
  Request();
  std::printf("glimmer dialect: %d failures\n", failures);
  return failures ? 1 : 0;
}
