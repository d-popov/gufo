#include "src/models/muse_glimmer/text/glimmer_python_json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <system_error>

namespace gufo::models::muse_glimmer::text {

namespace {

/// repr(float): the shortest round-trip digits, positional for decimal
/// exponents in [-4, 16) (with ".0" when integral), else d.ddde+XX.
std::string FloatRepr(double v, bool json) {
  if (std::isnan(v))
    return json ? "NaN" : "nan";
  if (std::isinf(v))
    return v < 0 ? (json ? "-Infinity" : "-inf") : (json ? "Infinity" : "inf");
  char buffer[64];
  const auto [end, ec] = std::to_chars(buffer, buffer + sizeof(buffer), v,
                                       std::chars_format::scientific);
  if (ec != std::errc{})
    throw std::runtime_error("Float serialization failed");
  std::string_view s(buffer, static_cast<std::size_t>(end - buffer));
  std::string out;
  if (s.front() == '-') {
    out = "-";
    s.remove_prefix(1);
  }
  const auto e = s.find('e');
  std::string digits;
  for (const char c : s.substr(0, e)) {
    if (c != '.')
      digits += c;
  }
  const int exp = std::atoi(std::string(s.substr(e + 1)).c_str());
  const int n = static_cast<int>(digits.size());
  if (exp >= -4 && exp < 16) {
    if (exp >= n - 1) {
      out += digits +
             std::string(static_cast<std::size_t>(exp - (n - 1)), '0') + ".0";
    } else if (exp >= 0) {
      out += digits.substr(0, static_cast<std::size_t>(exp + 1)) + "." +
             digits.substr(static_cast<std::size_t>(exp + 1));
    } else {
      out +=
          "0." + std::string(static_cast<std::size_t>(-exp - 1), '0') + digits;
    }
    return out;
  }
  out += digits.substr(0, 1);
  if (n > 1)
    out += "." + digits.substr(1);
  char tail[16];
  std::snprintf(tail, sizeof(tail), "e%c%02d", exp < 0 ? '-' : '+',
                std::abs(exp));
  return out + tail;
}

std::string Number(const json::Value& v, bool json) {
  const std::string token = v.dump(json::Value::Numbers::kAsParsed);
  if (token.find_first_of(".eE") != std::string::npos)
    return FloatRepr(v.as_double(), json);
  // An int: exact, and Python has no negative zero.
  if (token.find_first_not_of("-0") == std::string::npos)
    return "0";
  return token;
}

void Quote(std::string_view s, std::string* out) {
  *out += '"';
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"':
        *out += "\\\"";
        break;
      case '\\':
        *out += "\\\\";
        break;
      case '\n':
        *out += "\\n";
        break;
      case '\r':
        *out += "\\r";
        break;
      case '\t':
        *out += "\\t";
        break;
      case '\b':
        *out += "\\b";
        break;
      case '\f':
        *out += "\\f";
        break;
      default:
        if (c < 0x20) {
          char escaped[8];
          std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
          *out += escaped;
        } else {
          *out += ch;
        }
    }
  }
  *out += '"';
}

// NOLINTNEXTLINE(misc-no-recursion)
void Dump(const json::Value& v, std::string* out) {
  switch (v.type()) {
    case json::Value::Type::kNull:
      *out += "null";
      break;
    case json::Value::Type::kBool:
      *out += v.as_bool() ? "true" : "false";
      break;
    case json::Value::Type::kNumber:
      *out += Number(v, true);
      break;
    case json::Value::Type::kString:
      Quote(v.str(), out);
      break;
    case json::Value::Type::kArray: {
      *out += '[';
      bool first = true;
      for (const auto& item : v.items()) {
        if (!first)
          *out += ", ";
        first = false;
        Dump(item, out);
      }
      *out += ']';
      break;
    }
    case json::Value::Type::kObject: {
      *out += '{';
      bool first = true;
      for (const auto& [key, item] : v.members()) {
        if (!first)
          *out += ", ";
        first = false;
        Quote(key, out);
        *out += ": ";
        Dump(item, out);
      }
      *out += '}';
      break;
    }
  }
}

}  // namespace

std::string PythonJson(const json::Value& v) {
  std::string out;
  Dump(v, &out);
  return out;
}

std::string PythonStr(const json::Value& v) {
  switch (v.type()) {
    case json::Value::Type::kNull:
      return "None";
    case json::Value::Type::kBool:
      return v.as_bool() ? "True" : "False";
    case json::Value::Type::kNumber:
      return Number(v, false);
    case json::Value::Type::kString:
      return v.str();
    case json::Value::Type::kArray:
    case json::Value::Type::kObject:
      throw std::invalid_argument("Expected a scalar template value");
  }
  return {};
}

std::string ReplaceAll(std::string_view s, std::string_view from,
                       std::string_view to) {
  std::string out;
  out.reserve(s.size());
  std::size_t at = 0;
  while (true) {
    const auto hit = s.find(from, at);
    if (hit == std::string_view::npos)
      break;
    out.append(s.substr(at, hit - at));
    out.append(to);
    at = hit + from.size();
  }
  out.append(s.substr(at));
  return out;
}

}  // namespace gufo::models::muse_glimmer::text
