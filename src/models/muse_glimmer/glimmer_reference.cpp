#include "src/models/muse_glimmer/glimmer_reference.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace gufo::models::muse_glimmer::reference {

void RopeNorm(float* x, std::size_t rows, std::size_t heads,
              std::size_t head_dim, std::int64_t pos0, float base) {
  const float theta_scale =
      std::pow(base, -2.0F / static_cast<float>(head_dim));
  for (std::size_t r = 0; r < rows; ++r) {
    float theta = static_cast<float>(pos0 + static_cast<std::int64_t>(r));
    for (std::size_t i = 0; i < head_dim / 2; ++i) {
      const float c = std::cos(theta);
      const float s = std::sin(theta);
      for (std::size_t h = 0; h < heads; ++h) {
        float* p = x + (r * heads + h) * head_dim + 2 * i;
        const float x0 = p[0];
        const float x1 = p[1];
        p[0] = x0 * c - x1 * s;
        p[1] = x0 * s + x1 * c;
      }
      theta *= theta_scale;
    }
  }
}

void Attention(const float* q, const float* k, const float* v, float* out,
               std::size_t rows, std::size_t n_head, std::size_t n_kv,
               std::size_t head_dim, std::int64_t pos0, int window,
               float scale) {
  const std::size_t group = n_head / n_kv;
  std::vector<double> scores;
  std::vector<double> acc(head_dim);
  for (std::size_t r = 0; r < rows; ++r) {
    const std::int64_t pos = pos0 + static_cast<std::int64_t>(r);
    const std::int64_t lo =
        window > 0 ? std::max<std::int64_t>(0, pos - window + 1) : 0;
    for (std::size_t h = 0; h < n_head; ++h) {
      const float* qh = q + (r * n_head + h) * head_dim;
      const std::size_t kvh = h / group;
      scores.assign(static_cast<std::size_t>(pos - lo + 1), 0.0);
      double mx = -std::numeric_limits<double>::infinity();
      for (std::int64_t p = lo; p <= pos; ++p) {
        const float* kr =
            k + (static_cast<std::size_t>(p) * n_kv + kvh) * head_dim;
        double dot = 0;
        for (std::size_t d = 0; d < head_dim; ++d)
          dot += static_cast<double>(qh[d]) * kr[d];
        const double s = dot * scale;
        scores[static_cast<std::size_t>(p - lo)] = s;
        mx = std::max(mx, s);
      }
      double sum = 0;
      for (auto& s : scores) {
        s = std::exp(s - mx);
        sum += s;
      }
      std::fill(acc.begin(), acc.end(), 0.0);
      for (std::int64_t p = lo; p <= pos; ++p) {
        const float* vr =
            v + (static_cast<std::size_t>(p) * n_kv + kvh) * head_dim;
        const double w = scores[static_cast<std::size_t>(p - lo)] / sum;
        for (std::size_t d = 0; d < head_dim; ++d)
          acc[d] += w * vr[d];
      }
      float* o = out + (r * n_head + h) * head_dim;
      for (std::size_t d = 0; d < head_dim; ++d)
        o[d] = static_cast<float>(acc[d]);
    }
  }
}

}  // namespace gufo::models::muse_glimmer::reference
