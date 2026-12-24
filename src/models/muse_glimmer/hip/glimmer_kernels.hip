#include <hip/hip_fp16.h>
#include <hip/hip_runtime.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "src/models/muse_glimmer/hip/glimmer_kernels.hpp"

namespace gufo::models::muse_glimmer::hip {
namespace {

constexpr int kHeadDim = 128;
constexpr int kAttnThreads = 256;

__global__ void RopeNormKernel(float* __restrict__ q, int q_heads,
                               float* __restrict__ k, int k_heads, int head_dim,
                               std::int64_t pos0, float theta_scale) {
  const int row = static_cast<int>(blockIdx.y);
  const int head = static_cast<int>(blockIdx.x);
  float* x =
      head < q_heads
          ? q + (static_cast<std::size_t>(row) * q_heads + head) * head_dim
          : k + (static_cast<std::size_t>(row) * k_heads + (head - q_heads)) *
                    head_dim;
  for (int i = static_cast<int>(threadIdx.x); i < head_dim / 2;
       i += static_cast<int>(blockDim.x)) {
    // ggml_rope_cache_init: theta starts at the position and is multiplied
    // by theta_scale once per pair.
    float theta = static_cast<float>(pos0 + row);
    for (int j = 0; j < i; ++j)
      theta *= theta_scale;
    const float c = cosf(theta);
    const float s = sinf(theta);
    const float x0 = x[2 * i];
    const float x1 = x[2 * i + 1];
    x[2 * i] = x0 * c - x1 * s;
    x[2 * i + 1] = x0 * s + x1 * c;
  }
}

__global__ void StoreKvKernel(const float* __restrict__ k,
                              const float* __restrict__ v,
                              __half* __restrict__ k_cache,
                              __half* __restrict__ v_cache, int width,
                              std::int64_t pos0, std::int64_t cap) {
  const int row = static_cast<int>(blockIdx.x);
  const std::int64_t slot = (pos0 + row) % cap;
  const float* kr = k + static_cast<std::size_t>(row) * width;
  const float* vr = v + static_cast<std::size_t>(row) * width;
  __half* kc = k_cache + static_cast<std::size_t>(slot) * width;
  __half* vc = v_cache + static_cast<std::size_t>(slot) * width;
  for (int e = static_cast<int>(threadIdx.x); e < width;
       e += static_cast<int>(blockDim.x)) {
    kc[e] = __float2half(kr[e]);
    vc[e] = __float2half(vr[e]);
  }
}

__device__ float BlockMax(float v, float* red) {
  const int tid = static_cast<int>(threadIdx.x);
  red[tid] = v;
  __syncthreads();
  for (int stride = kAttnThreads / 2; stride > 0; stride /= 2) {
    if (tid < stride)
      red[tid] = fmaxf(red[tid], red[tid + stride]);
    __syncthreads();
  }
  const float out = red[0];
  __syncthreads();
  return out;
}

__device__ float BlockSum(float v, float* red) {
  const int tid = static_cast<int>(threadIdx.x);
  red[tid] = v;
  __syncthreads();
  for (int stride = kAttnThreads / 2; stride > 0; stride /= 2) {
    if (tid < stride)
      red[tid] += red[tid + stride];
    __syncthreads();
  }
  const float out = red[0];
  __syncthreads();
  return out;
}

/// One block per (query head, query row): a tile of 256 keys at a time, one
/// key's dot product per thread, then an online-softmax update of the 128
/// output dims, which two thread halves split over even and odd keys.
__global__ __launch_bounds__(kAttnThreads) void AttentionKernel(
    const float* __restrict__ q, const __half* __restrict__ k_cache,
    const __half* __restrict__ v_cache, float* __restrict__ out, int n_head,
    int n_kv, std::int64_t pos0, std::int64_t cap, int window, float scale) {
  __shared__ float qs[kHeadDim];
  __shared__ float p[kAttnThreads];
  __shared__ float red[kAttnThreads];
  const int tid = static_cast<int>(threadIdx.x);
  const int head = static_cast<int>(blockIdx.x);
  const int row = static_cast<int>(blockIdx.y);
  const int kv_head = head / (n_head / n_kv);
  const std::int64_t pos = pos0 + row;
  const std::int64_t lo =
      window > 0 && pos - window + 1 > 0 ? pos - window + 1 : 0;
  const std::int64_t n = pos - lo + 1;
  const std::size_t q_off =
      (static_cast<std::size_t>(row) * n_head + head) * kHeadDim;
  if (tid < kHeadDim)
    qs[tid] = q[q_off + tid];
  __syncthreads();

  const int dim = tid % kHeadDim;
  const int part = tid / kHeadDim;
  const std::size_t kv_stride = static_cast<std::size_t>(n_kv) * kHeadDim;
  const std::size_t kv_off = static_cast<std::size_t>(kv_head) * kHeadDim;
  float m = -INFINITY;
  float l = 0.0F;
  float acc = 0.0F;
  for (std::int64_t base = 0; base < n; base += kAttnThreads) {
    const std::int64_t j = base + tid;
    float s = -INFINITY;
    if (j < n) {
      const std::int64_t slot = (lo + j) % cap;
      const __half* kr =
          k_cache + static_cast<std::size_t>(slot) * kv_stride + kv_off;
      float dot = 0.0F;
      for (int d = 0; d < kHeadDim; ++d)
        dot += qs[d] * __half2float(kr[d]);
      s = dot * scale;
    }
    const float m_new = fmaxf(m, BlockMax(s, red));
    const float factor = expf(m - m_new);
    const float pj = j < n ? expf(s - m_new) : 0.0F;
    p[tid] = pj;
    l = l * factor + BlockSum(pj, red);  // BlockSum's barriers publish p
    acc *= factor;
    const std::int64_t count =
        n - base < kAttnThreads ? n - base : kAttnThreads;
    for (std::int64_t jj = part; jj < count; jj += 2) {
      const std::int64_t slot = (lo + base + jj) % cap;
      acc += p[jj] *
             __half2float(v_cache[static_cast<std::size_t>(slot) * kv_stride +
                                  kv_off + dim]);
    }
    m = m_new;
    __syncthreads();
  }
  if (part == 1)
    red[dim] = acc;
  __syncthreads();
  if (part == 0)
    out[q_off + dim] = (acc + red[dim]) / l;
}

__global__ void SigmoidGateKernel(float* __restrict__ x,
                                  const float* __restrict__ gate,
                                  std::size_t n) {
  const std::size_t i =
      static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (i < n)
    x[i] *= 1.0F / (1.0F + expf(-gate[i]));
}

__global__ void ScaleSoftcapKernel(float* __restrict__ x, std::size_t n,
                                   float scale, float cap) {
  const std::size_t i =
      static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (i < n)
    x[i] = tanhf(x[i] * scale * (1.0F / cap)) * cap;
}

unsigned Blocks(std::size_t n, unsigned threads) {
  return static_cast<unsigned>((n + threads - 1) / threads);
}

}  // namespace

void RopeNorm(hipStream_t stream, float* q, int q_heads, float* k, int k_heads,
              int rows, int head_dim, std::int64_t pos0, float base) {
  if (rows == 0)
    return;
  const float theta_scale =
      std::pow(base, -2.0F / static_cast<float>(head_dim));
  const int heads = q_heads + (k != nullptr ? k_heads : 0);
  RopeNormKernel<<<dim3(heads, rows), 64, 0, stream>>>(
      q, q_heads, k, k_heads, head_dim, pos0, theta_scale);
}

void StoreKv(hipStream_t stream, const float* k, const float* v, void* k_cache,
             void* v_cache, int rows, int width, std::int64_t pos0,
             std::int64_t cap) {
  if (rows == 0)
    return;
  StoreKvKernel<<<rows, 256, 0, stream>>>(k, v, static_cast<__half*>(k_cache),
                                          static_cast<__half*>(v_cache), width,
                                          pos0, cap);
}

void Attention(hipStream_t stream, const float* q, const void* k_cache,
               const void* v_cache, float* out, int rows, int n_head, int n_kv,
               int head_dim, std::int64_t pos0, std::int64_t cap, int window,
               float scale) {
  if (rows == 0)
    return;
  if (head_dim != kHeadDim || n_kv <= 0 || n_head % n_kv != 0)
    std::abort();
  AttentionKernel<<<dim3(n_head, rows), kAttnThreads, 0, stream>>>(
      q, static_cast<const __half*>(k_cache),
      static_cast<const __half*>(v_cache), out, n_head, n_kv, pos0, cap, window,
      scale);
}

void SigmoidGate(hipStream_t stream, float* x, const float* gate,
                 std::size_t n) {
  if (n == 0)
    return;
  SigmoidGateKernel<<<Blocks(n, 256), 256, 0, stream>>>(x, gate, n);
}

void ScaleSoftcap(hipStream_t stream, float* x, std::size_t n, float scale,
                  float cap) {
  if (n == 0)
    return;
  ScaleSoftcapKernel<<<Blocks(n, 256), 256, 0, stream>>>(x, n, scale, cap);
}

}  // namespace gufo::models::muse_glimmer::hip
