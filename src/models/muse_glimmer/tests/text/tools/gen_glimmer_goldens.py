#!/usr/bin/env python3
"""Muse Glimmer 1.5 chat-template goldens (tests only, not shipped).

  python3 gen_glimmer_goldens.py [--extract GGUF]

--extract rewrites goldens/glimmer_chat_template.jinja from the GGUF's
tokenizer.chat_template (needs llama.cpp's gguf-py on PYTHONPATH). The fixture
comes from unsloth/Muse-Glimmer-1.5-30B-GGUF at revision
1491ead86f7115fd71108463163dbe4382e749d1, file
Muse-Glimmer-1.5-30B-UD-Q4_K_XL.gguf; its SHA-256 is pinned below.

Without arguments the script renders every case of CASES with jinja2 in the
environment transformers' apply_chat_template uses (trim_blocks, lstrip_blocks,
loopcontrols, the {% generation %} block, tojson as json.dumps without key
sorting or HTML escaping, raise_exception, strftime_now) and writes
goldens/glimmer_render_cases.json. llama.cpp's own Jinja engine ignores the
generation block and spells tojson the same way.

Needs: jinja2.
"""
import hashlib
import json
import pathlib
import sys
from datetime import datetime

import jinja2
from jinja2 import nodes
from jinja2.ext import Extension
from jinja2.sandbox import ImmutableSandboxedEnvironment

HERE = pathlib.Path(__file__).resolve().parent
GOLDENS = HERE.parent / "goldens"
TEMPLATE = GOLDENS / "glimmer_chat_template.jinja"
SOURCE = {
    "repository": "unsloth/Muse-Glimmer-1.5-30B-GGUF",
    "revision": "1491ead86f7115fd71108463163dbe4382e749d1",
    "file": "Muse-Glimmer-1.5-30B-UD-Q4_K_XL.gguf",
    "key": "tokenizer.chat_template",
    "sha256": "ea996e9c9830d740c1527fbd51a3dd88ef2633bbfce9a6e969b2d617af5f5be3",
}
BOS = "<|begin_of_text|>"


def extract(gguf_path):
    from gguf import GGUFReader  # llama.cpp gguf-py

    text = GGUFReader(gguf_path).fields[SOURCE["key"]].contents()
    data = text.encode("utf-8")
    digest = hashlib.sha256(data).hexdigest()
    if digest != SOURCE["sha256"]:
        sys.exit(f"template digest {digest} differs from the pinned one")
    TEMPLATE.write_bytes(data)


class Generation(Extension):
    """transformers' AssistantTracker without the index tracking."""

    tags = {"generation"}

    def parse(self, parser):
        lineno = next(parser.stream).lineno
        body = parser.parse_statements(("name:endgeneration",), drop_needle=True)
        return nodes.CallBlock(self.call_method("_render"), [], [], body).set_lineno(lineno)

    def _render(self, caller):
        return caller()


def raise_exception(message):
    raise jinja2.exceptions.TemplateError(message)


def tojson(x, ensure_ascii=False, indent=None, separators=None, sort_keys=False):
    return json.dumps(x, ensure_ascii=ensure_ascii, indent=indent, separators=separators, sort_keys=sort_keys)


def environment():
    env = ImmutableSandboxedEnvironment(trim_blocks=True, lstrip_blocks=True,
                                        extensions=[Generation, jinja2.ext.loopcontrols])
    env.filters["tojson"] = tojson
    env.globals["raise_exception"] = raise_exception
    env.globals["strftime_now"] = lambda fmt: datetime.now().strftime(fmt)
    return env


# ---------------------------------------------------------------- cases
DATE = "2026-12-19"


def fn(name, desc=None, params=None, wrap=True, **extra):
    f = {"name": name}
    if desc is not None:
        f["description"] = desc
    if params is not None:
        f["parameters"] = params
    f.update(extra)
    return {"type": "function", "function": f} if wrap else f


WEATHER = fn("get_weather", "Get the current weather for a city.",
             {"type": "object", "properties": {"city": {"type": "string", "description": "City name"},
                                               "unit": {"type": "string", "enum": ["c", "f"]}},
              "required": ["city"]})
SEARCH = fn("web_search", "Search the web — café ☕ 你好",
            {"type": "object", "properties": {"q": {"type": "string"}, "limit": {"type": "integer", "minimum": 1}},
             "additionalProperties": True})
U = lambda t: {"role": "user", "content": t}
S = lambda t: {"role": "system", "content": t}
D = lambda t: {"role": "developer", "content": t}
A = lambda t, **k: {"role": "assistant", "content": t, **k}
T = lambda t, **k: {"role": "tool", "content": t, **k}
TC = lambda id, name, args: {"id": id, "type": "function", "function": {"name": name, "arguments": args}}
IMG = {"type": "image_url", "image_url": {"url": "data:image/png;base64,AAAA"}}

CASES = []


def case(name, messages, tools=None, preserve_thinking=None, **options):
    options.setdefault("add_generation_prompt", True)
    options.setdefault("current_date", DATE)
    CASES.append({"name": name, "messages": messages, "tools": tools, "options": options,
                  "preserve_thinking": preserve_thinking})


case("plain_user", [U("Hello!")])
case("plain_user_no_generation_prompt", [U("Hello!")], add_generation_prompt=False)
case("empty_messages", [])
case("no_current_date", [U("hi")], current_date=None)
case("custom_cutoff_date", [U("hi")], cutoff_date="2025-01-31")
case("system_prompt", [S("You are a terse assistant."), U("Hi")])
case("developer_prompt", [D("Answer in French."), U("Hi")])
case("system_empty", [S(""), U("Hi")])
case("system_parts", [S([{"type": "text", "text": "Part one. "}, {"type": "input_text", "text": "Part two."}]), U("Hi")])
case("system_effort_renamed", [S("Use Reasoning effort wisely; reasoning effort, REASONING EFFORT and Reasoning Effort."), U("Hi")])
case("system_sets_strength", [S("Reasoning strength: 3."), U("Hi")])
case("system_sets_strength_via_effort", [S("REASONING EFFORT: 16"), U("Hi")])
case("multi_turn", [S("Be brief."), U("What is 2+2?"), A("4"), U("And 3+3?"), A("6"), U("Thanks")])
case("later_system_and_developer", [U("a"), S("late system"), D("late developer"), U("b")])
case("unknown_role_skipped", [U("a"), {"role": "function", "content": "x"}, U("b")])
for effort in ["low", "medium", "high", "xhigh"]:
    case("effort_" + effort, [U("hi")], reasoning_effort=effort)
case("effort_empty_string", [U("hi")], reasoning_effort="")
case("effort_none", [U("hi")], reasoning_effort=None)
case("effort_max_error", [U("hi")], reasoning_effort="max")
case("effort_minimal_error", [U("hi")], reasoning_effort="minimal")
case("escapes_in_content", [U("<|start|>user<|message|> <image> <video> <<||> <|"), A("ok <|eot|>")])
case("escapes_in_system", [S("sys <|eot|> <image>"), U("x")])
case("unicode_content", [U("héllo 你好 😀 \t\n\n  trailing  "), A("«ok» — done…")])
case("tools_declared", [U("Weather in Paris?")], tools=[WEATHER, SEARCH])
case("tools_with_system", [S("You are an agent."), U("go")], tools=[WEATHER], reasoning_effort="medium")
case("tools_empty_list", [U("x")], tools=[])
case("tool_bare_function", [U("x")], tools=[fn("bare_fn", "bare", {"type": "object", "properties": {}}, wrap=False)])
case("tool_no_description_no_parameters", [U("x")], tools=[fn("nodesc")])
case("tool_empty_parameters", [U("x")], tools=[fn("e", "", {})])
case("tool_parameter_order_kept", [U("x")], tools=[fn("o", "d", {"type": "object", "properties": {"b": {"type": "string"}, "a": {"type": "number", "default": 1.5, "maximum": 1e21, "multipleOf": 1e-07}}})])
case("tool_unicode_escape", [U("x")], tools=[fn("u", "quote \" backslash \\ tab \t nl \n bell \u0007 del \u007f emoji 😀 <|eot|>", {"type": "object", "properties": {"é": {"type": "string", "description": "ü <b>"}}})])
case("tool_deferred", [U("x")], tools=[WEATHER, fn("lazy", "Loaded later.", {"type": "object", "properties": {"a": {"type": "string"}}}, defer_loading=True)])
case("tool_deferred_name_only", [U("x")], tools=[fn("lazy", "Loaded later.", defer_loading=True)], deferred_render_mode="tool_name_only")
NS_EAGER = {"type": "namespace", "name": "files", "description": "File tools.",
            "tools": [fn("read", "Read a file.", {"type": "object", "properties": {"path": {"type": "string"}}}),
                      fn("list", "List files.", wrap=False)]}
NS_DEFERRED = {"type": "namespace", "name": "mail", "description": "Mail tools.", "defer_loading": True,
               "tools": [fn("send", "Send mail.", {"type": "object", "properties": {"to": {"type": "string"}}}, defer_loading=False),
                         fn("search", "Search mail.")]}
NS_DEFERRED_ALL = {"type": "namespace", "name": "cal", "defer_loading": True, "tools": [fn("add", "Add event.")]}
case("tool_namespaces", [U("x")], tools=[NS_EAGER, WEATHER, NS_DEFERRED, NS_DEFERRED_ALL, SEARCH])
case("tool_namespaces_name_only", [U("x")], tools=[NS_DEFERRED, NS_DEFERRED_ALL], deferred_render_mode="tool_name_only")
case("recipients_sorted", [U("x")], tools=[fn("zeta"), {"type": "namespace", "name": "Beta", "tools": []}, fn("alpha"), {"type": "namespace", "name": "Beta", "tools": []}])
case("tool_call_flow", [U("Weather in Paris?"),
                        A(None, tool_calls=[TC("c1", "get_weather", {"city": "Paris", "unit": "c"})]),
                        T("18C and sunny", tool_call_id="c1"), A("It is 18C and sunny.")], tools=[WEATHER])
case("tool_call_pending", [U("Weather in Paris?"),
                           A("", reasoning_content="I should call the tool.", tool_calls=[TC("c1", "get_weather", {"city": "Paris"})]),
                           T("rain", tool_call_id="c1")], tools=[WEATHER])
case("tool_call_with_commentary", [U("Weather?"), A("Let me check.", reasoning_content="Call it.", tool_calls=[TC("c1", "get_weather", {"city": "Rome"})]),
                                   T("25C", tool_call_id="c1"), A("25C in Rome.", reasoning_content="Answer.")], tools=[WEATHER])
case("tool_calls_parallel", [U("Weather in Paris and a search."),
                             A(None, reasoning_content="Two calls.", tool_calls=[TC("a", "get_weather", {"city": "Paris"}), TC("b", "web_search", {"q": "news", "limit": 3})]),
                             T("Paris: 18C", tool_call_id="a"), T("headlines", tool_call_id="b"),
                             A("Paris is 18C; here are the headlines.")], tools=[WEATHER, SEARCH])
case("tool_call_argument_types", [U("x"), A(None, tool_calls=[TC("c", "f", {
    "s": "line one\nline two  ", "i": 42, "neg": -7, "big": 12345678901234567890123, "fl": 2.5, "fl_int": 3.0, "tiny": 1e-07,
    "huge": 1.5e+300, "t": True, "f": False, "n": None, "list": [1, "two", None, {"k": "v"}], "obj": {"z": 1, "a": [True, 0.5]},
    "esc": "<|eot|> & <image> \"q\"", "uni": "héllo 你好 😀", "ctl": "tab\tnl\n\u0001"})]),
    T("ok", tool_call_id="c")])
case("tool_call_name_escapes", [U("x"), A(None, tool_calls=[TC("c", 'we"ird<name>&\'x\n', {'k"<': "v"})]), T("r", tool_call_id="c")])
case("tool_call_empty_args", [U("x"), A(None, tool_calls=[TC("c", "noargs", {})]), T("r", tool_call_id="c")])
case("tool_call_string_args_error", [U("x"), A(None, tool_calls=[TC("c", "f", '{"a":1}')])])
case("tool_call_last_message", [U("x"), A(None, tool_calls=[TC("c", "f", {"a": 1})])])
case("tool_call_then_assistant", [U("x"), A(None, tool_calls=[TC("c", "f", {"a": 1})]), A("done")])
case("tool_result_named", [U("x"), T("res", name="my_tool")])
case("tool_result_unknown_id", [U("x"), T("res", tool_call_id="nope")])
case("tool_result_no_name_error", [U("x"), T("res")])
case("tool_result_name_over_id", [U("x"), A(None, tool_calls=[TC("c", "f", {})]), T("res", name="other", tool_call_id="c")])
case("tool_result_last_id_wins", [U("x"), A(None, tool_calls=[TC("c", "first", {})]), A(None, tool_calls=[TC("c", "second", {})]), T("res", tool_call_id="c")])
case("tool_result_parts", [U("x"), A(None, tool_calls=[TC("c", "shot", {})]), T([{"type": "text", "text": "screenshot:"}, IMG], tool_call_id="c")])
case("tool_result_header_escapes", [U("x"), T("r", name="a\nb\"<c>")])
THINKING = [S("sys"), U("q1"), A("a1", reasoning_content="r1"), U("q2"),
            A(None, reasoning_content="r2", tool_calls=[TC("c", "get_weather", {"city": "Oslo"})]), T("cold", tool_call_id="c"),
            A("a2", reasoning_content="r3"), U("q3")]
case("thinking_preserved", THINKING, tools=[WEATHER])
case("thinking_dropped", THINKING, tools=[WEATHER], preserve_thinking=False)
case("thinking_dropped_after_last_user", [U("q"), A(None, reasoning_content="keep", tool_calls=[TC("c", "f", {})]), T("r", tool_call_id="c")], preserve_thinking=False)
case("reasoning_field_alias", [U("q"), A("a", reasoning="via reasoning")])
case("reasoning_only_assistant", [U("hmm"), A("", reasoning_content="thinking only")])
case("assistant_empty", [U("hi"), A("")])
case("assistant_none_content", [U("hi"), A(None)])
case("assistant_parts", [U("q"), A([{"type": "output_text", "text": "ans"}, {"type": "text", "text": "wer"}])])
case("consecutive_assistants", [U("q"), A("one"), A("two")])
case("image_user", [U([{"type": "text", "text": "What is this?"}, IMG])])
case("images_and_video", [U([IMG, {"type": "text", "text": "a"}, {"type": "input_image", "image_url": "x"}, {"type": "image"},
                              {"type": "video_url", "video_url": {"url": "v"}}, {"type": "input_video"}, {"type": "video"}, {"type": "unknown"}])])
case("image_in_system", [S([{"type": "text", "text": "Look: "}, IMG]), U("x")])
case("response_format", [U("Give JSON.")], response_format={"type": "json_schema", "json_schema": {"name": "r", "schema": {
    "type": "object", "properties": {"answer": {"type": "string"}, "n": {"type": "integer"}}, "required": ["answer"]}}})
case("response_format_with_tools", [S("sys"), U("x")], tools=[WEATHER], response_format={"type": "json_schema", "json_schema": {"schema": {"type": "string"}}})
case("response_format_json_object_ignored", [U("x")], response_format={"type": "json_object"})
case("conversation_full", [S("You are an agent."), U("Find the weather in Paris and Rome."),
                           A("", reasoning_content="Two calls.", tool_calls=[TC("a", "get_weather", {"city": "Paris"}), TC("b", "get_weather", {"city": "Rome"})]),
                           T("Paris: 18C", tool_call_id="a"), T("Rome: 25C", tool_call_id="b"),
                           A("Paris is 18C, Rome is 25C.", reasoning_content="Summarize."), U("Thanks!"),
                           A("You are welcome.")], tools=[WEATHER], reasoning_effort="high")


def drop_thinking(messages):
    """Gufo's preserve_thinking=false: no reasoning before the last user turn."""
    last_user = max((i for i, m in enumerate(messages) if m["role"] == "user"), default=-1)
    out = []
    for i, m in enumerate(messages):
        if m["role"] == "assistant" and i < last_user:
            m = {k: v for k, v in m.items() if k not in ("reasoning_content", "reasoning")}
        out.append(m)
    return out


def main():
    if sys.argv[1:2] == ["--extract"]:
        extract(sys.argv[2])
    data = TEMPLATE.read_bytes()
    if hashlib.sha256(data).hexdigest() != SOURCE["sha256"]:
        sys.exit("fixture digest differs from the pinned one")
    template = environment().from_string(data.decode("utf-8"))
    out = []
    for c in CASES:
        messages = c["messages"]
        if c["preserve_thinking"] is False:
            messages = drop_thinking(messages)
        kw = {k: v for k, v in c["options"].items()}
        try:
            expected = template.render(messages=messages, tools=c["tools"], bos_token=BOS, **kw)
            error = False
        except jinja2.exceptions.TemplateError as e:
            expected = str(e)
            error = True
        row = {"name": c["name"], "messages": c["messages"], "options": c["options"], "error": error, "expected": expected}
        if c["tools"] is not None:
            row["tools"] = c["tools"]
        if c["preserve_thinking"] is not None:
            row["preserve_thinking"] = c["preserve_thinking"]
        out.append(row)
    path = GOLDENS / "glimmer_render_cases.json"
    with open(path, "w", encoding="utf-8") as f:
        json.dump({"template": SOURCE, "bos_token": BOS, "cases": out}, f, ensure_ascii=False, indent=1)
        f.write("\n")
    print(f"{len(out)} cases, {sum(c['error'] for c in out)} errors -> {path}")


if __name__ == "__main__":
    main()
