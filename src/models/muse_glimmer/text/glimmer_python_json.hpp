// Python's spellings of JSON values, as the chat template's Jinja writes them:
// `tojson` is json.dumps(ensure_ascii=False) without key sorting, and
// `value | string` and `~` are str(). Numbers read by json::parse keep their
// kind: a token with a fraction or exponent is a Python float (repr), any
// other an exact int.
#pragma once

#include <gufo/ext/json.hpp>
#include <string>
#include <string_view>

namespace gufo::models::muse_glimmer::text {

/// json.dumps(v, ensure_ascii=False): ", " and ": " separators, members in
/// order.
[[nodiscard]] std::string PythonJson(const json::Value& v);

/// str(v) of a Python scalar: strings unquoted, True/False/None for literals.
/// Containers are passed through PythonJson by the template; using one as a
/// name or description is an invalid tool definition.
[[nodiscard]] std::string PythonStr(const json::Value& v);

/// Python's str.replace: every non-overlapping `from`, left to right.
[[nodiscard]] std::string ReplaceAll(std::string_view s, std::string_view from,
                                     std::string_view to);

}  // namespace gufo::models::muse_glimmer::text
