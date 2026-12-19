#include "src/models/muse_glimmer/text/glimmer_request.hpp"

#include <algorithm>
#include <exception>
#include <gufo/ext/json.hpp>
#include <utility>
#include <vector>

namespace gufo::models::muse_glimmer::text {
namespace {

std::string Role(ext::ChatRole role) {
  switch (role) {
    case ext::ChatRole::kSystem:
      return "system";
    case ext::ChatRole::kDeveloper:
      return "developer";
    case ext::ChatRole::kUser:
      return "user";
    case ext::ChatRole::kAssistant:
      return "assistant";
    case ext::ChatRole::kTool:
      return "tool";
  }
  return {};
}

}  // namespace

bool RenderRequest(const ext::ChatRequest& request,
                   std::string_view current_date, Rendered* out,
                   std::string* error) {
  std::string scratch;
  if (!error)
    error = &scratch;
  *out = {};
  RenderOptions options;
  options.current_date = current_date;
  options.add_generation_prompt = true;
  options.preserve_thinking = request.reasoning.preserve_thinking;
  if (request.reasoning.enabled == false) {
    *error = "Muse Glimmer's template does not support reasoning off";
    return false;
  }
  if (request.reasoning.budget_tokens) {
    *error = "Muse Glimmer's template has no numeric reasoning budget";
    return false;
  }
  if (request.reasoning.effort) {
    switch (*request.reasoning.effort) {
      case ReasoningEffort::kLow:
        options.reasoning_effort = "low";
        break;
      case ReasoningEffort::kMedium:
        options.reasoning_effort = "medium";
        break;
      case ReasoningEffort::kHigh:
        options.reasoning_effort = "high";
        break;
      case ReasoningEffort::kXHigh:
        options.reasoning_effort = "xhigh";
        break;
      case ReasoningEffort::kMinimal:
      case ReasoningEffort::kMax:
        *error =
            "Muse Glimmer supports only low, medium, high and xhigh reasoning "
            "effort";
        return false;
    }
  }
  std::vector<Message> messages;
  messages.reserve(request.messages.size());
  std::vector<Tool> tools;
  try {
    for (const auto& m : request.messages) {
      Message r = Message::Text(Role(m.role), m.content + m.framing_suffix);
      r.name = m.name;
      r.reasoning_content = m.thought;
      r.tool_call_id = m.tool_call_id;
      // The template renders reasoning before content, independent of the
      // order of ChatMessage::parts. Images retain their content offsets.
      if (!m.images.empty()) {
        r.content_kind = Message::Content::kParts;
        std::size_t cursor = 0;
        for (const auto& image : m.images) {
          const auto at = std::min(image.offset, m.content.size());
          if (at > cursor)
            r.parts.push_back({ContentPart::Kind::kText,
                               r.content.substr(cursor, at - cursor)});
          r.parts.push_back({ContentPart::Kind::kImage, {}});
          cursor = std::max(cursor, at);
        }
        if (cursor < r.content.size())
          r.parts.push_back(
              {ContentPart::Kind::kText, r.content.substr(cursor)});
      }
      for (const auto& c : m.tool_calls) {
        if (c.partial_arguments) {
          *error = "Cannot render an unfinished Muse Glimmer tool call";
          return false;
        }
        json::Value args = json::Value::object();
        for (const auto& a : c.arguments)
          args[a.name] =
              a.is_string ? json::Value(a.value) : json::parse(a.value);
        r.tool_calls.push_back(
            {c.id, c.name, args.dump(json::Value::Numbers::kAsParsed)});
      }
      messages.push_back(std::move(r));
    }
    // Like the template, declarations remain when tool_choice is none: it
    // changes call admission, not the conversation's historical tool names.
    for (const auto& tool : request.tools) {
      if (!tool.definition_json.empty()) {
        tools.push_back({tool.definition_json});
        continue;
      }
      json::Value fn = json::Value::object();
      fn["name"] = tool.name;
      fn["description"] = tool.description;
      fn["parameters"] = json::parse(tool.parameters_json);
      tools.push_back({fn.dump(json::Value::Numbers::kAsParsed)});
    }
    if (!request.response_format_json.empty()) {
      json::Value format = json::parse(request.response_format_json);
      if (request.response_format_responses &&
          format.member_str("type") == "json_schema") {
        json::Value spec = json::Value::object();
        if (const auto* schema = format.find("schema"))
          spec["schema"] = *schema;
        json::Value openai = json::Value::object();
        openai["type"] = "json_schema";
        openai["json_schema"] = std::move(spec);
        format = std::move(openai);
      }
      options.response_format_json =
          format.dump(json::Value::Numbers::kAsParsed);
    }
  } catch (const std::runtime_error& e) {
    *error = std::string("Invalid request JSON: ") + e.what();
    return false;
  }
  return RenderChat(messages, tools, options, out, error);
}

}  // namespace gufo::models::muse_glimmer::text
