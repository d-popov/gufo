#pragma once

#include <cstddef>
#include <cstdint>

namespace gufo::models::muse_glimmer::reference {

/// CPU reference of hip::RopeNorm for one tensor: rotates adjacent pairs of
/// every head of x [rows][heads][head_dim] in place, row r at position
/// pos0 + r, pair i by pos * base^(-2i/head_dim) (the angle built by repeated
/// F32 multiplication, as ggml's CPU rope cache builds it).
void RopeNorm(float* x, std::size_t rows, std::size_t heads,
              std::size_t head_dim, std::int64_t pos0, float base);

/// CPU reference of hip::Attention over a plain history instead of a ring:
/// k and v are [pos0 + rows][n_kv][head_dim], indexed by position. A query at
/// position p (row r has p = pos0 + r) attends to keys
/// [max(0, p - window + 1), p], or [0, p] when `window` is 0; query head h
/// reads K/V head h / (n_head / n_kv). Softmax in double;
/// out [rows][n_head][head_dim].
void Attention(const float* q, const float* k, const float* v, float* out,
               std::size_t rows, std::size_t n_head, std::size_t n_kv,
               std::size_t head_dim, std::int64_t pos0, int window,
               float scale);

}  // namespace gufo::models::muse_glimmer::reference
