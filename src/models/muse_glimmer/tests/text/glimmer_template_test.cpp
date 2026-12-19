// Chat-template renderer against the jinja2 goldens
// (goldens/glimmer_render_cases.json, from tools/gen_glimmer_goldens.py).
// CPU only, no model file.

#include <cstdio>
#include <fstream>
#include <gufo/ext/json.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "src/models/muse_glimmer/text/glimmer_chat_template.hpp"
#include "src/models/muse_glimmer/text/glimmer_python_json.hpp"

namespace {

using namespace gufo::models::muse_glimmer::text;
using gufo::json::Value;

int g_failures = 0;

#define CHECK(cond, ...)                                   \
  do {                                                     \
    if (!(cond)) {                                         \
      std::fprintf(stderr, "%s:%d: ", __FILE__, __LINE__); \
      std::fprintf(stderr, __VA_ARGS__);                   \
      std::fprintf(stderr, "\n");                          \
      ++g_failures;                                        \
    }                                                      \
  } while (false)

const std::string kGoldens = MUSE_GLIMMER_TEXT_GOLDENS_DIR;

Value LoadJson(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return gufo::json::parse(s.str());
}

std::string Str(const Value* v) {
  return v != nullptr && v->is_string() ? v->str() : std::string();
}

/// A golden message as the renderer's input; false when a part type is not
/// one the renderer models (the template drops those parts).
void ToContent(const Value* content, Message* r) {
  if (content == nullptr || content->is_null()) {
    r->content_kind = Message::Content::kNone;
    return;
  }
  if (content->is_string()) {
    r->content = content->str();
    return;
  }
  r->content_kind = Message::Content::kParts;
  for (const auto& p : content->items()) {
    const std::string type = p.member_str("type");
    ContentPart part;
    if (type == "image" || type == "input_image" || type == "image_url") {
      part.kind = ContentPart::Kind::kImage;
    } else if (type == "video" || type == "input_video" ||
               type == "video_url") {
      part.kind = ContentPart::Kind::kVideo;
    } else if (type == "text" || type == "input_text" ||
               type == "output_text") {
      part.text = p.member_str("text");
    } else {
      continue;
    }
    r->parts.push_back(std::move(part));
  }
}

std::vector<Message> ToMessages(const Value& messages) {
  std::vector<Message> out;
  for (const auto& m : messages.items()) {
    Message r;
    r.role = m.member_str("role");
    ToContent(m.find("content"), &r);
    r.name = m.member_str("name");
    r.reasoning_content = m.member_str("reasoning_content");
    if (r.reasoning_content.empty())
      r.reasoning_content = m.member_str("reasoning");
    r.tool_call_id = m.member_str("tool_call_id");
    if (const Value* calls = m.find("tool_calls")) {
      for (const auto& c : calls->items()) {
        const Value& f = *c.find("function");
        ToolCall call{c.member_str("id"), f.member_str("name"), {}};
        if (const Value* args = f.find("arguments")) {
          // A JSON string stays a string: the template's error case.
          call.arguments_json = args->dump(Value::Numbers::kAsParsed);
        }
        r.tool_calls.push_back(std::move(call));
      }
    }
    out.push_back(std::move(r));
  }
  return out;
}

RenderOptions ToOptions(const Value& c) {
  RenderOptions o;
  const Value& opts = *c.find("options");
  if (const Value* e = opts.find("reasoning_effort"); e && e->is_string())
    o.reasoning_effort = e->str();
  o.current_date = Str(opts.find("current_date"));
  if (const Value* d = opts.find("cutoff_date"))
    o.cutoff_date = d->str();
  if (const Value* d = opts.find("deferred_render_mode"))
    o.deferred_render_mode = d->str();
  if (const Value* f = opts.find("response_format"))
    o.response_format_json = f->dump(Value::Numbers::kAsParsed);
  if (const Value* a = opts.find("add_generation_prompt"))
    o.add_generation_prompt = a->as_bool();
  if (const Value* p = c.find("preserve_thinking"))
    o.preserve_thinking = p->as_bool();
  return o;
}

void TestGoldens() {
  const Value g = LoadJson(kGoldens + "/glimmer_render_cases.json");
  CHECK(g.find("bos_token")->str() == kBeginOfText, "bos token");
  std::size_t passed = 0;
  std::size_t total = 0;
  for (const auto& c : g.find("cases")->items()) {
    ++total;
    const std::string name = c.member_str("name");
    std::vector<Tool> tools;
    if (const Value* t = c.find("tools"); t && t->is_array()) {
      for (const auto& tool : t->items())
        tools.push_back({tool.dump(Value::Numbers::kAsParsed)});
    }
    Rendered r;
    std::string error;
    const bool ok = RenderChat(ToMessages(*c.find("messages")), tools,
                               ToOptions(c), &r, &error);
    const std::string& want = c.find("expected")->str();
    if (c.find("error")->as_bool()) {
      CHECK(!ok && error == want, "%s: error '%s', want '%s'", name.c_str(),
            ok ? "(rendered)" : error.c_str(), want.c_str());
      passed += !ok && error == want;
      continue;
    }
    const std::string got = ok ? r.Text() : "render failed: " + error;
    CHECK(got == want, "%s: text differs\n  want %s\n  got  %s", name.c_str(),
          PythonJson(Value(want)).c_str(), PythonJson(Value(got)).c_str());
    passed += got == want;
    // Text spans never spell a control token: the template breaks "<|".
    for (const auto& item : r.items) {
      CHECK(item.control || item.text.find("<|") == std::string::npos,
            "%s: text span holds a control spelling", name.c_str());
    }
  }
  std::printf("render goldens: %zu/%zu\n", passed, total);
}

void TestStructure() {
  // Media placeholders are control items, in order.
  Message user;
  user.role = "user";
  user.content_kind = Message::Content::kParts;
  user.parts = {{ContentPart::Kind::kText, "a"},
                {ContentPart::Kind::kImage, {}},
                {ContentPart::Kind::kVideo, {}}};
  RenderOptions o;
  o.add_generation_prompt = true;
  Rendered r;
  CHECK(RenderChat({user}, {}, o, &r, nullptr), "render media");
  CHECK(r.media_items.size() == 2, "media items %zu", r.media_items.size());
  if (r.media_items.size() == 2) {
    CHECK(r.items[r.media_items[0]].text == kPatch, "image placeholder");
    CHECK(r.items[r.media_items[1]].text == kVideo, "video placeholder");
  }
  // The generation prompt ends in "<|start|>assistant": the model writes the
  // recipient.
  const std::string text = r.Text();
  CHECK(text.ends_with("<|start|>assistant"), "generation prompt");

  // A rendered tool call re-renders as the model wrote it, in the next turn's
  // prompt: header, block, and the end the turn gives it.
  Message call;
  call.role = "assistant";
  call.content_kind = Message::Content::kNone;
  call.tool_calls = {{"c1", "get_weather", R"({"city":"Paris","days":3})"}};
  Rendered with_call;
  CHECK(RenderChat({Message::Text("user", "w?"), call}, {}, {}, &with_call,
                   nullptr),
        "render call");
  CHECK(with_call.Text().ends_with(
            "<|start|>assistant to=get_weather<|message|>"
            "<atem:function_calls>\n<atem:invoke name=\"get_weather\">\n"
            "<atem:parameter name=\"city\">Paris</atem:parameter>\n"
            "<atem:parameter name=\"days\">3</atem:parameter>\n"
            "</atem:invoke>\n</atem:function_calls><|eot|>"),
        "call rendering");

  // Malformed inputs are errors, not prompts.
  Rendered bad;
  std::string error;
  CHECK(!RenderChat({Message::Text("user", "x")}, {{"{"}}, {}, &bad, &error),
        "malformed tool JSON");
  CHECK(error.starts_with("tool definition is not valid JSON"), "%s",
        error.c_str());
}

}  // namespace

int main() {
  TestGoldens();
  TestStructure();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("ok\n");
  return 0;
}
