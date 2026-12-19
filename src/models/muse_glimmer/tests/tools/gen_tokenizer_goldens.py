#!/usr/bin/env python3
"""Writes tests/goldens/glimmer_tokenizer.tsv from llama.cpp's tokenizer.

Each case is tokenized by `llama-tokenize` (a CPU build of llama.cpp with
muse-glimmer support) with --no-bos --no-escape, so the ids are those of the
BPE and special-token parsing alone; glimmer_tokenizer_test checks the BOS
separately. Output lines: `<P|O>\\t<hex of the UTF-8 text>\\t<ids>`, P with
special-token parsing, O without.

  gen_tokenizer_goldens.py --llama-tokenize BIN --model GGUF > glimmer_tokenizer.tsv
"""
import argparse
import os
import subprocess
import sys
import tempfile

SPECIAL = [
    "<|start|>system<|message|>You are a helpful assistant.<|eot|>",
    "<|start|>user<|message|>What is 2+2?<|eot|><|start|>assistant",
    "<|start|>assistant to=self<|message|>Thinking about it.<|eom|>"
    "<|start|>assistant to=commentary<|message|>Let me check.<|eom|>",
    "<|start|>assistant to=get_weather<|message|><atem:function_calls>\n"
    "<atem:invoke name=\"get_weather\">\n<atem:parameter name=\"city\">Paris"
    "</atem:parameter>\n</atem:invoke>\n</atem:function_calls><|eom|>",
    "<|start|>tool get_weather<|message|><tool_output name=\"get_weather\">\n"
    "{\"temp\": 21}\n</tool_output><|eot|>",
    "<|start|>assistant to=user<|message|>It is 21 °C.<|eot|>",
    "<|begin_of_text|><|end_of_text|><|eom|><|eot|><|finetune_right_pad|>",
    "<|image_start|><|patch|><|patch|><|image_end|><|video|>"
    "<|vid_start|><|vid_frame_separator|><|vid_end|><|image|>",
    "<|reserved_special_token_2|><|reserved_special_token_2047|>",
    "text<|start|>text<|message|> spaced <|eot|>\n",
    "< |start|> is escaped, <|start is partial, |> dangles, <|unknown|>",
    "<|start|><|start|><|message|><|message|>",
    "<image> and <video> placeholders",
]

TEXT = [
    "Hello world",
    "Hello, World! How are you doing today?",
    " leading space",
    "  two leading spaces",
    "trailing spaces   ",
    "tabs\tand\t\ttabs",
    "line\nbreaks\n\nand\r\nCRLF\r\n",
    "\n\n\n",
    "   \n  \n\t\n",
    "a      b       c",
    "",
    " ",
    "I'm sure you're right, they've said we'll go and he'd agree.",
    "DON'T SHOUT, IT'S LOUD; HE'LL HEAR. She'S, We'RE",
    "CamelCaseIdentifier and snake_case_identifier and SCREAMING_CASE",
    "HTTPServerError XMLHttpRequest iPhone eBay McDonald's",
    "1 12 123 1234 12345 123456 1234567 12345678",
    "3.14159 2.71828 -42 +7 1e-10 0x1F 0b1010 1_000_000 1,000,000.00",
    "Prices: CHF 1250.00, $9.99, €5, £3, ¥100",
    "2026-12-19T14:41:00Z 192.168.0.1 v1.2.3-rc.4",
    "def f(x):\n    return x * 2  # double\n\nprint(f(21))\n",
    "#include <vector>\nint main() {\n  std::vector<int> v{1, 2, 3};\n"
    "  for (auto& x : v) x += 1;\n  return v.size() > 2 ? 0 : 1;\n}\n",
    "{\"key\": \"value\", \"list\": [1, 2.5, null, true], \"nested\": {\"a\": {}}}",
    "SELECT name, COUNT(*) FROM users WHERE age >= 18 GROUP BY name;",
    "<div class=\"x\">&nbsp;&lt;tag&gt;</div>",
    "https://example.com/path/to/file.html?query=1&other=two#frag",
    "a/b/c//d///e\\f\\\\g",
    "!!!??? ... --- *** ___ === +++ ~~~ ``` '''",
    "C:\\Users\\name\\file.txt",
    "../../relative/path.md\n/absolute/path/\n",
    "你好，世界！今天天气很好。",
    "日本語のテキストとカタカナ、ひらがな。東京タワー",
    "한국어 문장입니다. 안녕하세요!",
    "Привет, мир! Это тест токенизатора.",
    "Ελληνικά γράμματα: αβγδε ΑΒΓΔΕ",
    "مرحبا بالعالم، هذا اختبار.",
    "שלום עולם",
    "नमस्ते दुनिया, यह एक परीक्षण है।",
    "สวัสดีชาวโลก ภาษาไทยไม่มีช่องว่าง",
    "Tiếng Việt có dấu: Xin chào thế giới",
    "Grüße aus Zürich: Straße, Äpfel, Öl, Übermut",
    "café naïve résumé coöperate façade",
    "cafe\u0301 nai\u0308ve combining marks e\u0301\u0302\u0303",
    "\u0301leading combining mark",
    "emoji 😀😃😄 👍🏽 👨‍👩‍👧‍👦 🇨🇭🇯🇵 ❤️ ✅",
    "🙂🙂🙂🙂🙂🙂🙂🙂",
    "mixed中文English日本語한국어Русский",
    "full\u3000width\u3000space and nbsp\u00a0here and thin\u2009space",
    "zero\u200bwidth\u200djoiner\ufeffbom",
    "superscripts x² y³ fractions ½ ¾ roman Ⅻ circled ①②",
    "math ∑ ∫ √ ∞ ≠ ≤ ≥ ∂ ∇ → ⇒ ∀ ∃",
    "ＦＵＬＬＷＩＤＴＨ　ｔｅｘｔ １２３",
    "ǅungla ǈubljana title-case digraphs",
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
    "................................................................",
    "\x00\x01\x07 control chars \x1b[31m red \x1b[0m",
]

# Without special-token parsing, llama.cpp still splits <|start|> and
# <|message|> out as tokens (a vocabulary-wide gpt-oss rule that marks them
# user defined); Gufo keeps them text, as tiktoken's encode_ordinary does, so
# the ordinary cases avoid them. glimmer_tokenizer_test checks that rule.
ORDINARY = [
    "user not special<|eot|>",
    "plain text with <|eom|> spelled out",
    "Hello world",
]


def tokenize(binary, model, text, special):
    with tempfile.NamedTemporaryFile("wb", delete=False) as f:
        f.write(text.encode("utf-8"))
        path = f.name
    try:
        args = [binary, "-m", model, "-f", path, "--ids", "--no-bos",
                "--no-escape", "--log-disable"]
        if not special:
            args.append("--no-parse-special")
        out = subprocess.run(args, check=True, capture_output=True, text=True).stdout
    finally:
        os.unlink(path)
    line = [l for l in out.splitlines() if l.startswith("[")][-1]
    return [int(x) for x in line.strip("[]").split(",") if x.strip()]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--llama-tokenize", required=True)
    parser.add_argument("--model", required=True)
    a = parser.parse_args()
    out = sys.stdout
    for special, cases in ((True, SPECIAL + TEXT), (False, ORDINARY)):
        for text in cases:
            ids = tokenize(a.llama_tokenize, a.model, text, special)
            out.write("%s\t%s\t%s\n" % ("P" if special else "O",
                                        text.encode("utf-8").hex(),
                                        " ".join(map(str, ids))))


if __name__ == "__main__":
    main()
