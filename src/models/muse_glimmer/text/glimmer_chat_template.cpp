#include "src/models/muse_glimmer/text/glimmer_chat_template.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <gufo/ext/json.hpp>
#include <utility>

#include "src/models/muse_glimmer/text/glimmer_python_json.hpp"

namespace gufo::models::muse_glimmer::text {

namespace {

using json::Value;

/// Rendered items under construction; adjacent text spans merge.
class Out {
public:
  void Text(std::string_view s) {
    if (s.empty())
      return;
    if (!items_.empty() && !items_.back().control)
      items_.back().text.append(s);
    else
      items_.push_back({false, std::string(s)});
  }
  void Control(std::string_view s) { items_.push_back({true, std::string(s)}); }
  void Append(const Out& other) {
    for (const auto& item : other.items_) {
      if (item.control)
        Control(item.text);
      else
        Text(item.text);
    }
  }
  [[nodiscard]] bool Empty() const { return items_.empty(); }
  [[nodiscard]] std::string Joined() const {
    std::string s;
    for (const auto& item : items_)
      s += item.text;
    return s;
  }
  /// Replaces `from` by `to` in every text span, as Python's str.replace.
  void Replace(std::string_view from, std::string_view to) {
    for (auto& item : items_) {
      if (!item.control)
        item.text = ReplaceAll(item.text, from, to);
    }
  }
  std::vector<Rendered::Item>& items() { return items_; }

private:
  std::vector<Rendered::Item> items_;
};

/// Caller text cannot spell structure: "<|" is broken, as are the bare media
/// placeholders the multimodal processor rewrites.
std::string Esc(std::string_view s) {
  std::string out = ReplaceAll(s, "<|", "< |");
  out = ReplaceAll(out, "<image>", "< image>");
  return ReplaceAll(out, "<video>", "< video>");
}

std::string EscHeader(std::string_view s) {
  std::string out = Esc(s);
  std::ranges::replace(out, '\r', ' ');
  std::ranges::replace(out, '\n', ' ');
  return out;
}

std::string EscAttr(std::string_view s) {
  std::string out = EscHeader(s);
  out = ReplaceAll(out, "&", "&amp;");
  out = ReplaceAll(out, "\"", "&quot;");
  out = ReplaceAll(out, "'", "&#39;");
  out = ReplaceAll(out, "<", "&lt;");
  return ReplaceAll(out, ">", "&gt;");
}

/// Jinja's `is defined` on a mapping key.
const Value* Member(const Value& obj, const char* key) {
  return obj.is_object() ? obj.find(key) : nullptr;
}

bool Truthy(const Value* v) {
  if (v == nullptr)
    return false;
  switch (v->type()) {
    case Value::Type::kNull:
      return false;
    case Value::Type::kBool:
      return v->as_bool();
    case Value::Type::kNumber:
      return v->as_double() != 0.0;
    case Value::Type::kString:
      return !v->str().empty();
    case Value::Type::kArray:
    case Value::Type::kObject:
      return !v->empty();
  }
  return false;
}

/// `x is sameas false`.
bool IsFalse(const Value* v) {
  return v != nullptr && v->is_bool() && !v->as_bool();
}

void RenderContent(const Message& m, Out* out) {
  if (m.content_kind == Message::Content::kString) {
    out->Text(Esc(m.content));
    return;
  }
  for (const auto& part : m.parts) {
    switch (part.kind) {
      case ContentPart::Kind::kImage:
        out->Control(kPatch);
        break;
      case ContentPart::Kind::kVideo:
        out->Control(kVideo);
        break;
      case ContentPart::Kind::kText:
        out->Text(Esc(part.text));
        break;
    }
  }
}

bool ParseJson(std::string_view text, const char* what, Value* out,
               std::string* error) {
  try {
    *out = json::parse(text);
    return true;
  } catch (const std::exception& e) {
    *error = std::string(what) + " is not valid JSON: " + e.what();
    return false;
  }
}

// ---- tool declarations ----

constexpr std::string_view kNameOnly = "tool_name_only";

class ToolDefs {
public:
  explicit ToolDefs(const RenderOptions& o) : options_(o) {}

  bool Add(const Value& tool, std::string* error) {
    const Value* type = Member(tool, "type");
    if (type != nullptr && type->is_string() && type->str() == "namespace")
      return AddNamespace(tool, error);
    const Value* function = Member(tool, "function");
    const Value& fn = function != nullptr ? *function : tool;
    if (!loose_)
      meta_ += "\n{\"name\": \"\", \"description\": \"\"}";
    loose_ = true;
    const Value* name = Member(fn, "name");
    if (name == nullptr) {
      *error = "tool function has no name";
      return false;
    }
    FnLine(*name, fn, Truthy(Member(fn, "defer_loading")));
    return true;
  }

  [[nodiscard]] std::string Text() const {
    std::string s =
        "In this environment you have access to a set of tools you can use to "
        "answer the user's question.\n\n"
        "You can invoke a function by writing a \"<atem:function_calls>\" "
        "block like the following:\n"
        "<atem:function_calls>\n<atem:invoke "
        "name=\"$FUNCTION_NAME\">\n<atem:parameter "
        "name=\"$PARAMETER_NAME\">$PARAMETER_VALUE</atem:parameter>\n...\n</"
        "atem:invoke>\n</atem:function_calls>\n\n"
        "String and scalar parameters should be specified as is, while lists "
        "and objects should use JSON format. Note that spaces for string "
        "values are not stripped. The output is not expected to be valid XML "
        "and is parsed with regular expressions.\n"
        "Here are the functions available in JSONSchema format:\n";
    s += "// Tool metadata" + meta_ + "\n// Function schemas" + fns_;
    s += "\n\n";
    s += "Here are examples of how to call functions in the tool set. To make "
         "parallel tool calls, emit each call as its own message (one tool "
         "call per message) in consecutive messages, as shown below:\n"
         "(If the tool namespace is not specified, invoke the function "
         "directly as `example_function_name_1` rather than "
         "`example_tool_name_1.example_function_name_1`)\n\n"
         "to=example_tool_name_1.example_function_name_1\n\n"
         "<atem:function_calls>\n<atem:invoke "
         "name=\"example_tool_name_1.example_function_name_1\">\n"
         "<atem:parameter "
         "name=\"example_parameter_1\">value_1</atem:parameter>\n"
         "</atem:invoke>\n</atem:function_calls>\n\n"
         "to=example_tool_name_2.example_function_name_2\n\n"
         "<atem:function_calls>\n<atem:invoke "
         "name=\"example_tool_name_2.example_function_name_2\">\n"
         "<atem:parameter name=\"example_parameter_2\">This is the value for "
         "the second parameter\nthat can span\n\"multiple\" "
         "lines\n</atem:parameter>\n"
         "<atem:parameter "
         "name=\"example_parameter_3\">value_3</atem:parameter>\n"
         "</atem:invoke>\n</atem:function_calls>\n\n"
         "Tool Use Constraints:\n"
         "You can only invoke one tool call in a single message. To invoke "
         "multiple tools in parallel, emit them across separate messages in "
         "the same assistant turn, one per message.";
    return s;
  }

private:
  bool AddNamespace(const Value& tool, std::string* error) {
    const Value* name = Member(tool, "name");
    if (name == nullptr) {
      *error = "tool namespace has no name";
      return false;
    }
    const bool deferred = Truthy(Member(tool, "defer_loading"));
    const Value* desc_value = Member(tool, "description");
    Value desc = Truthy(desc_value) ? *desc_value : Value("");
    const Value* members_value = Member(tool, "tools");
    const bool has_members = Truthy(members_value) && members_value->is_array();
    bool any_deferred = false;
    bool any_eager = false;
    if (has_members) {
      for (const auto& m : members_value->items()) {
        const Value* d = Member(Fn(m), "defer_loading");
        any_deferred = any_deferred || !IsFalse(d);
        any_eager = any_eager || IsFalse(d);
      }
    }
    if (deferred) {
      if (options_.deferred_render_mode == kNameOnly) {
        desc = Value(
            "[deferred: use tool_search to load descriptions and schemas]");
      } else {
        desc = Value((Truthy(&desc) ? PythonStr(desc) + " " : std::string()) +
                     "[deferred: use tool_search to discover functions]");
      }
    }
    meta_ += "\n{\"name\": " + Esc(PythonJson(*name)) +
             ", \"description\": " + Esc(PythonJson(desc)) +
             (deferred ? ", \"has_deferred_functions\": true}" : "}");
    if (!has_members)
      return true;
    for (const auto& m : members_value->items()) {
      const Value& fn = Fn(m);
      const bool eager =
          any_deferred && any_eager && IsFalse(Member(fn, "defer_loading"));
      if (deferred && !eager && options_.deferred_render_mode != kNameOnly)
        continue;
      const Value* fn_name = Member(fn, "name");
      const std::string full = PythonStr(*name) + "." +
                               (fn_name != nullptr ? PythonStr(*fn_name) : "");
      FnLine(Value(full), fn,
             deferred ? !eager : Truthy(Member(fn, "defer_loading")));
    }
    return true;
  }

  static const Value& Fn(const Value& m) {
    const Value* function = Member(m, "function");
    return function != nullptr ? *function : m;
  }

  void FnLine(const Value& name, const Value& fn, bool deferred) {
    const Value* desc_value = Member(fn, "description");
    const Value desc = Truthy(desc_value) ? *desc_value : Value("");
    if (deferred) {
      const std::string d =
          (options_.deferred_render_mode == kNameOnly ? std::string()
                                                      : PythonStr(desc) + " ") +
          "[deferred: use tool_search to load full schema]";
      fns_ += "\n{\"name\": " + Esc(PythonJson(name)) +
              ", \"description\": " + Esc(PythonJson(Value(d))) +
              ", \"defer_loading\": true}";
      return;
    }
    const Value* params_value = Member(fn, "parameters");
    std::string params;
    if (!Truthy(params_value)) {
      params =
          R"({"type": "object", "properties": {}, "additionalProperties": false})";
    } else if (params_value->is_object() &&
               !params_value->contains("additionalProperties")) {
      params = PythonJson(*params_value);
      params.pop_back();
      params += ", \"additionalProperties\": false}";
    } else {
      params = PythonJson(*params_value);
    }
    fns_ += "\n{\"name\": " + Esc(PythonJson(name)) +
            ", \"description\": " + Esc(PythonJson(desc)) +
            ", \"parameters\": " + Esc(params) + "}";
  }

  const RenderOptions& options_;
  std::string meta_;
  std::string fns_;
  bool loose_{false};
};

std::string ValidRecipients(const std::vector<Value>& tools) {
  std::vector<std::string> recipients{"\"self\"", "\"commentary\""};
  std::string s =
      "Use the appropriate recipient for each message:\n\n"
      "- \"self\": private reasoning and tool planning.\n"
      "- \"commentary\": user-visible intermediate updates while the "
      "assistant will continue working, including messages sent to the user "
      "before or between tool calls.\n";
  if (!tools.empty()) {
    std::vector<std::string> names;
    bool first = false;
    for (const auto& tool : tools) {
      const Value* type = Member(tool, "type");
      const Value* name = Member(tool, "name");
      if (type != nullptr && type->is_string() && type->str() == "namespace") {
        names.push_back((name != nullptr ? PythonStr(*name) : "") + ".*");
      } else if (!first) {
        const Value* function = Member(tool, "function");
        const Value* fn_name =
            Member(function != nullptr ? *function : tool, "name");
        first = true;
        names.push_back("[func_name] (e.g., " +
                        (fn_name != nullptr ? PythonStr(*fn_name) : "") + ")");
      }
    }
    // Sorted by code point, as the training renderer does: UTF-8 byte order.
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    for (const auto& name : names)
      recipients.push_back("\"" + EscHeader(name) + "\"");
    s += "- \"tool\" or \"[tool name]\": the name of the tool to call.\n";
  }
  recipients.emplace_back("\"user\"");
  s += "- \"user\": messages that end the assistant turn, such as a completed "
       "response or clarification question that waits for the user's reply; "
       "do not use for pre-tool updates or partial responses.\n";
  s += "\n# Valid recipients: ";
  for (std::size_t i = 0; i < recipients.size(); ++i)
    s += (i ? ", " : "") + recipients[i];
  return s + ".";
}

/// The json_schema of an OpenAI response_format object, when the template
/// would declare it.
const Value* ResponseSchema(const Value& format) {
  const Value* type = Member(format, "type");
  if (type == nullptr || !type->is_string() || type->str() != "json_schema")
    return nullptr;
  const Value* spec = Member(format, "json_schema");
  if (spec == nullptr || !spec->is_object())
    return nullptr;
  const Value* schema = Member(*spec, "schema");
  return schema != nullptr && schema->is_object() ? schema : nullptr;
}

// ---- messages ----

bool RenderAtem(const ToolCall& call, Out* out, std::string* error) {
  Value args = Value::object();
  if (!call.arguments_json.empty() &&
      !ParseJson(call.arguments_json, "tool call arguments", &args, error))
    return false;
  if (!args.is_object()) {
    *error =
        "This chat template requires tool_call.function.arguments to be a "
        "dict (mapping). The jinja sandbox has no JSON parser, so deserialize "
        "the arguments string before calling apply_chat_template.";
    return false;
  }
  std::string s = "<atem:function_calls>\n<atem:invoke name=\"" +
                  EscAttr(call.name) + "\">\n";
  for (const auto& [key, v] : args.members()) {
    s += "<atem:parameter name=\"" + EscAttr(key) + "\">";
    if (v.is_bool())
      s += v.as_bool() ? "true" : "false";
    else if (v.is_null())
      s += "null";
    else if (v.is_object() || v.is_array())
      s += Esc(PythonJson(v));
    else
      s += Esc(PythonStr(v));
    s += "</atem:parameter>\n";
  }
  s += "</atem:invoke>\n</atem:function_calls>";
  out->Text(s);
  return true;
}

void Header(Out* out, std::string_view header) {
  out->Control(kStart);
  out->Text(header);
  out->Control(kMessage);
}

/// The function a tool result answers: its own name, else the last call with
/// its tool_call_id, else the id itself.
std::string ToolResultName(const Message& m,
                           const std::vector<Message>& messages) {
  if (!m.name.empty())
    return m.name;
  std::string name = m.tool_call_id;
  if (m.tool_call_id.empty())
    return name;
  for (const auto& other : messages) {
    for (const auto& call : other.tool_calls) {
      if (call.id == m.tool_call_id)
        name = call.name;
    }
  }
  return name;
}

bool IsInstructions(const Message& m) {
  return m.role == "system" || m.role == "developer";
}

}  // namespace

std::string Rendered::Text() const {
  std::string s;
  for (const auto& item : items)
    s += item.text;
  return s;
}

bool RenderChat(const std::vector<Message>& messages,
                const std::vector<Tool>& tools, const RenderOptions& options,
                Rendered* out, std::string* error) {
  std::string scratch;
  if (error == nullptr)
    error = &scratch;
  try {
    *out = {};
    const std::string effort = options.reasoning_effort.value_or("").empty()
                                   ? "xhigh"
                                   : *options.reasoning_effort;
    static constexpr std::pair<std::string_view, std::string_view> kStrength[] =
        {{"low", "8"}, {"medium", "32"}, {"high", "256"}, {"xhigh", "512"}};
    const auto* strength = std::ranges::find(
        kStrength, effort,
        &std::pair<std::string_view, std::string_view>::first);
    if (strength == std::end(kStrength)) {
      *error = "Unsupported reasoning_effort: " + effort +
               ". Expected one of: low, medium, high, xhigh.";
      return false;
    }

    std::vector<Value> tool_values;
    tool_values.reserve(tools.size());
    for (const auto& tool : tools) {
      Value v;
      if (!ParseJson(tool.definition_json, "tool definition", &v, error))
        return false;
      tool_values.push_back(std::move(v));
    }

    Out o;
    o.Control(kBeginOfText);

    // The system message.
    std::size_t first = 0;
    Out instructions;
    if (!messages.empty() && IsInstructions(messages.front())) {
      RenderContent(messages.front(), &instructions);
      instructions.Replace("Reasoning effort", "Reasoning strength");
      instructions.Replace("Reasoning Effort", "Reasoning Strength");
      instructions.Replace("reasoning effort", "reasoning strength");
      instructions.Replace("REASONING EFFORT", "REASONING STRENGTH");
      first = 1;
    }
    const std::string instruction_text = instructions.Joined();
    Out system;
    system.Text(
        "You are an open source large language model trained by Meta "
        "Superintelligence Labs\n\nKnowledge cutoff: " +
        options.cutoff_date + ".");
    if (!options.current_date.empty())
      system.Text("\n\nCurrent date: " + options.current_date + ".");
    if (!instruction_text.empty()) {
      system.Text("\n\n");
      system.Append(instructions);
    }
    if (!tool_values.empty()) {
      ToolDefs defs(options);
      for (const auto& tool : tool_values) {
        if (!defs.Add(tool, error))
          return false;
      }
      system.Text("\n\n" + defs.Text());
    }
    if (options.response_format_json) {
      Value format;
      if (!ParseJson(*options.response_format_json, "response format", &format,
                     error))
        return false;
      if (const Value* schema = ResponseSchema(format)) {
        system.Text(
            "\n\nIn your final response to the user's latest message the "
            "output "
            "must adhere to the following json schema: " +
            Esc(PythonJson(*schema)));
      }
    }
    std::string lowered = instruction_text;
    for (char& c : lowered) {
      if (c >= 'A' && c <= 'Z')
        c = static_cast<char>(c - 'A' + 'a');
    }
    if (lowered.find("reasoning strength:") == std::string::npos) {
      system.Text("\n\nReasoning strength: " + std::string(strength->second) +
                  ".");
    }
    system.Text("\n\n" + ValidRecipients(tool_values));
    Header(&o, "system");
    o.Append(system);
    o.Control(kEndOfTurn);

    // Reasoning before the last user message is dropped when not preserved.
    std::size_t keep_reasoning_from = 0;
    if (options.preserve_thinking == false) {
      for (std::size_t i = 0; i < messages.size(); ++i) {
        if (messages[i].role == "user")
          keep_reasoning_from = i;
      }
    }

    for (std::size_t i = first; i < messages.size(); ++i) {
      const Message& m = messages[i];
      const bool last = i + 1 == messages.size();
      const std::string_view end =
          !last && messages[i + 1].role == m.role ? kEndOfMessage : kEndOfTurn;
      if (IsInstructions(m) || m.role == "user") {
        Header(&o, m.role);
        RenderContent(m, &o);
        o.Control(kEndOfTurn);
      } else if (m.role == "tool") {
        const std::string name = ToolResultName(m, messages);
        if (name.empty()) {
          *error = "tool message has no name and no matching tool_call_id";
          return false;
        }
        Header(&o, "tool " + EscHeader(name));
        o.Text("<tool_output name=\"" + EscAttr(name) + "\">\n");
        RenderContent(m, &o);
        o.Text("\n</tool_output>");
        o.Control(kEndOfTurn);
      } else if (m.role == "assistant") {
        const bool reasoning =
            !m.reasoning_content.empty() && i >= keep_reasoning_from;
        if (reasoning) {
          Header(&o, "assistant to=self");
          o.Text(Esc(m.reasoning_content));
          o.Control(kEndOfMessage);
        }
        Out body;
        if (m.content_kind != Message::Content::kNone)
          RenderContent(m, &body);
        if (!m.tool_calls.empty()) {
          if (!body.Empty()) {
            Header(&o, "assistant to=commentary");
            o.Append(body);
            o.Control(kEndOfMessage);
          }
          for (std::size_t c = 0; c < m.tool_calls.size(); ++c) {
            const auto& call = m.tool_calls[c];
            Header(&o, "assistant to=" + EscHeader(call.name));
            if (!RenderAtem(call, &o, error))
              return false;
            o.Control(c + 1 == m.tool_calls.size() ? end : kEndOfMessage);
          }
        } else if (!body.Empty() || !reasoning) {
          Header(&o, "assistant to=user");
          o.Append(body);
          o.Control(kEndOfTurn);
        }
      }
    }
    if (options.add_generation_prompt) {
      o.Control(kStart);
      o.Text("assistant");
    }
    out->items = std::move(o.items());
    for (std::size_t i = 0; i < out->items.size(); ++i) {
      const auto& item = out->items[i];
      if (item.control && (item.text == kPatch || item.text == kVideo))
        out->media_items.push_back(i);
    }
    return true;
  } catch (const std::invalid_argument& e) {
    if (error != nullptr)
      *error = e.what();
    return false;
  }
}

}  // namespace gufo::models::muse_glimmer::text
