#pragma once

// Writes synthetic GGUF files for the Muse Glimmer refusal tests. Payloads are
// never written: the file is extended to its declared size with
// `resize_file`, which leaves a sparse file, so a header with every full-size
// tensor of the 30B layout costs only its metadata on disk.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gufo/ext/gguf_reader.hpp>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace muse_glimmer_test {

struct U32Array {
  std::vector<std::uint32_t> values;
};
struct BoolArray {
  std::vector<bool> values;
};
struct StringArray {
  std::vector<std::string> values;
};
using Value = std::variant<std::string, std::uint32_t, float, bool, U32Array,
                           BoolArray, StringArray>;
struct Kv {
  std::string key;
  Value value;
};
struct TensorSpec {
  std::string name;
  std::vector<std::uint64_t> dims;
  gufo::core::GgmlType type = gufo::core::GgmlType::kF32;
};

/// Payload bytes of the types the tests use.
inline std::uint64_t PayloadBytes(const TensorSpec& t) {
  std::uint64_t n = 1;
  for (const auto d : t.dims) {
    n *= d;
  }
  switch (t.type) {
    case gufo::core::GgmlType::kF32:
      return n * 4;
    case gufo::core::GgmlType::kF16:
      return n * 2;
    case gufo::core::GgmlType::kQ4_0:
      return n / 32 * 18;
    case gufo::core::GgmlType::kQ4_K:
      return n / 256 * 144;
    default:
      std::fprintf(stderr, "glimmer_gguf_builder: unsized test type\n");
      std::abort();
  }
}

class Writer {
public:
  template<class T>
  void Pod(const T& v) {
    const auto* p = reinterpret_cast<const char*>(&v);
    bytes_.insert(bytes_.end(), p, p + sizeof(T));
  }
  void Str(const std::string& s) {
    Pod<std::uint64_t>(s.size());
    bytes_.insert(bytes_.end(), s.begin(), s.end());
  }
  void Val(const Value& v) {
    if (const auto* s = std::get_if<std::string>(&v)) {
      Pod<std::uint32_t>(8);
      Str(*s);
    } else if (const auto* u = std::get_if<std::uint32_t>(&v)) {
      Pod<std::uint32_t>(4);
      Pod(*u);
    } else if (const auto* f = std::get_if<float>(&v)) {
      Pod<std::uint32_t>(6);
      Pod(*f);
    } else if (const auto* b = std::get_if<bool>(&v)) {
      Pod<std::uint32_t>(7);
      Pod<std::uint8_t>(*b);
    } else if (const auto* a = std::get_if<U32Array>(&v)) {
      Pod<std::uint32_t>(9);
      Pod<std::uint32_t>(4);
      Pod<std::uint64_t>(a->values.size());
      for (const auto x : a->values) {
        Pod(x);
      }
    } else if (const auto* a = std::get_if<BoolArray>(&v)) {
      Pod<std::uint32_t>(9);
      Pod<std::uint32_t>(7);
      Pod<std::uint64_t>(a->values.size());
      for (const bool x : a->values) {
        Pod<std::uint8_t>(x);
      }
    } else {
      const auto& strings = std::get<StringArray>(v);
      Pod<std::uint32_t>(9);
      Pod<std::uint32_t>(8);
      Pod<std::uint64_t>(strings.values.size());
      for (const auto& x : strings.values) {
        Str(x);
      }
    }
  }
  void Pad(std::size_t alignment) {
    while (bytes_.size() % alignment != 0) {
      bytes_.push_back(0);
    }
  }
  std::vector<char>& bytes() { return bytes_; }

private:
  std::vector<char> bytes_;
};

/// A GGUF v3 file holding `kvs` and `tensors` (32-byte aligned, back to
/// back), opened for reading. The file is removed when this is destroyed.
class TempGguf {
public:
  TempGguf(const std::vector<Kv>& kvs, const std::vector<TensorSpec>& tensors) {
    // A random run tag keeps concurrent test processes apart.
    static const auto run = std::random_device{}();
    static int serial = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("gufo_muse_glimmer_test_" + std::to_string(run) + "_" +
             std::to_string(++serial) + ".gguf");
    Writer w;
    for (const char c : {'G', 'G', 'U', 'F'}) {
      w.Pod(c);
    }
    w.Pod<std::uint32_t>(3);
    w.Pod<std::uint64_t>(tensors.size());
    w.Pod<std::uint64_t>(kvs.size());
    for (const auto& kv : kvs) {
      w.Str(kv.key);
      w.Val(kv.value);
    }
    std::uint64_t offset = 0;
    for (const auto& t : tensors) {
      w.Str(t.name);
      w.Pod<std::uint32_t>(static_cast<std::uint32_t>(t.dims.size()));
      for (const auto d : t.dims) {
        w.Pod(d);
      }
      w.Pod<std::uint32_t>(static_cast<std::uint32_t>(t.type));
      w.Pod(offset);
      offset += (PayloadBytes(t) + 31) / 32 * 32;
    }
    w.Pad(32);
    {
      std::ofstream out(path_, std::ios::binary | std::ios::trunc);
      out.write(w.bytes().data(),
                static_cast<std::streamsize>(w.bytes().size()));
    }
    std::filesystem::resize_file(path_, w.bytes().size() + offset);
    reader_ = gufo::core::GgufReader::OpenFile(path_, &error_);
  }
  ~TempGguf() {
    reader_.reset();
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
  TempGguf(const TempGguf&) = delete;
  TempGguf& operator=(const TempGguf&) = delete;

  /// Null when the reader refused the file; see `error()`.
  [[nodiscard]] const gufo::core::GgufReader* reader() const {
    return reader_.get();
  }
  [[nodiscard]] const std::string& error() const { return error_; }

private:
  std::filesystem::path path_;
  std::unique_ptr<gufo::core::GgufReader> reader_;
  std::string error_;
};

}  // namespace muse_glimmer_test
