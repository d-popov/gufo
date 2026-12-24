// Muse Glimmer HIP operators against their CPU references on synthetic data:
// adjacent-pair RoPE, the K/V store and windowed attention over a ring that
// wraps past 2,048 positions, full causal attention, the sigmoid gate and the
// scaled soft cap. Needs a GPU; no model file.

#include "src/models/muse_glimmer/hip/glimmer_kernels.hpp"

#include <hip/hip_runtime.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "src/models/muse_glimmer/glimmer_reference.hpp"

namespace {

namespace kk = gufo::models::muse_glimmer::hip;
namespace ref = gufo::models::muse_glimmer::reference;

int g_failures = 0;

#define CHECK(cond)                                                         \
  do {                                                                      \
    if (!(cond)) {                                                          \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                                  \
      ++g_failures;                                                         \
    }                                                                       \
  } while (false)

void HipOk(hipError_t e, const char* what) {
  if (e != hipSuccess) {
    std::fprintf(stderr, "%s: %s\n", what, hipGetErrorString(e));
    std::exit(1);
  }
}

template<typename T>
T* Device(std::size_t n) {
  void* p = nullptr;
  HipOk(hipMalloc(&p, std::max<std::size_t>(n * sizeof(T), 1)), "hipMalloc");
  return static_cast<T*>(p);
}

void Upload(float* dst, const float* src, std::size_t n) {
  HipOk(hipMemcpy(dst, src, n * 4, hipMemcpyHostToDevice), "upload");
}

std::vector<float> Download(const float* src, std::size_t n) {
  std::vector<float> out(n);
  HipOk(hipDeviceSynchronize(), "kernel");
  HipOk(hipMemcpy(out.data(), src, n * 4, hipMemcpyDeviceToHost), "download");
  return out;
}

float MaxAbsDiff(const std::vector<float>& a, const std::vector<float>& b) {
  float worst = 0;
  for (std::size_t i = 0; i < a.size(); ++i)
    worst = std::max(worst, std::fabs(a[i] - b[i]));
  return worst;
}

/// Uniform in [-range, range] on a 1/1024 grid, exact in f16 for range <= 2,
/// so the K/V the GPU stores as f16 equal the reference's F32 history.
std::vector<float> Grid(std::mt19937& rng, std::size_t n, int range) {
  std::uniform_int_distribution<int> dist(-range * 1024, range * 1024);
  std::vector<float> out(n);
  for (auto& x : out)
    x = static_cast<float>(dist(rng)) / 1024.0F;
  return out;
}

void TestRope(std::mt19937& rng) {
  constexpr int kRows = 7, kQHeads = 4, kKHeads = 2, kDim = 128;
  constexpr float kBase = 500000.0F;
  float* q = Device<float>(kRows * kQHeads * kDim);
  float* k = Device<float>(kRows * kKHeads * kDim);
  for (const std::int64_t pos0 :
       {std::int64_t{0}, std::int64_t{4093}, std::int64_t{1048000}}) {
    auto hq = Grid(rng, kRows * kQHeads * kDim, 2);
    auto hk = Grid(rng, kRows * kKHeads * kDim, 2);
    Upload(q, hq.data(), hq.size());
    Upload(k, hk.data(), hk.size());
    kk::RopeNorm(nullptr, q, kQHeads, k, kKHeads, kRows, kDim, pos0, kBase);
    const auto gq = Download(q, hq.size());
    const auto gk = Download(k, hk.size());
    ref::RopeNorm(hq.data(), kRows, kQHeads, kDim, pos0, kBase);
    ref::RopeNorm(hk.data(), kRows, kKHeads, kDim, pos0, kBase);
    const float dq = MaxAbsDiff(gq, hq);
    const float dk = MaxAbsDiff(gk, hk);
    std::printf("rope pos0=%lld: max|d| q %.2e k %.2e\n",
                static_cast<long long>(pos0), dq, dk);
    CHECK(dq < 1e-4F);
    CHECK(dk < 1e-4F);
  }
  // Position 0 turns nothing.
  auto hq = Grid(rng, kRows * kQHeads * kDim, 2);
  auto first = std::vector<float>(hq.begin(), hq.begin() + kQHeads * kDim);
  Upload(q, hq.data(), hq.size());
  kk::RopeNorm(nullptr, q, kQHeads, nullptr, 0, kRows, kDim, 0, kBase);
  const auto gq = Download(q, kQHeads * kDim);
  CHECK(MaxAbsDiff(gq, first) == 0.0F);
  (void)hipFree(q);
  (void)hipFree(k);
}

/// Feeds passes of varying width through StoreKv into a sliding ring of
/// window + ubatch rows and into linear context rows, and compares the
/// attention of the passes that wrap the ring, cross a window boundary, start
/// or end the sequence, with the reference over the plain history.
void TestAttention(std::mt19937& rng) {
  constexpr int kHeads = 8, kKv = 2, kDim = 128, kWindow = 2048, kUbatch = 64;
  constexpr int kWidth = kKv * kDim;
  constexpr std::int64_t kRing = kWindow + kUbatch;
  constexpr std::int64_t kTotal = 4500;
  constexpr float kScale = 0.25F;
  const auto keys = Grid(rng, kTotal * kWidth, 2);
  const auto values = Grid(rng, kTotal * kWidth, 2);

  float* dk = Device<float>(kUbatch * kWidth);
  float* dv = Device<float>(kUbatch * kWidth);
  float* dq = Device<float>(kUbatch * kHeads * kDim);
  float* dout = Device<float>(kUbatch * kHeads * kDim);
  void* ring_k = Device<std::uint16_t>(kRing * kWidth);
  void* ring_v = Device<std::uint16_t>(kRing * kWidth);
  void* ctx_k = Device<std::uint16_t>(kTotal * kWidth);
  void* ctx_v = Device<std::uint16_t>(kTotal * kWidth);

  const int widths[] = {kUbatch, 37, 1, 50, kUbatch, kUbatch};
  int checked = 0, wrapped = 0;
  std::vector<float> want(kUbatch * kHeads * kDim);
  std::int64_t pos0 = 0;
  for (int pass = 0; pos0 < kTotal; ++pass) {
    const int rows = static_cast<int>(
        std::min<std::int64_t>(widths[pass % 6], kTotal - pos0));
    const std::int64_t end = pos0 + rows;
    Upload(dk, keys.data() + pos0 * kWidth, rows * kWidth);
    Upload(dv, values.data() + pos0 * kWidth, rows * kWidth);
    kk::StoreKv(nullptr, dk, dv, ring_k, ring_v, rows, kWidth, pos0, kRing);
    kk::StoreKv(nullptr, dk, dv, ctx_k, ctx_v, rows, kWidth, pos0, kTotal);
    // Passes that write across or from the start of a ring lap, cross a
    // multiple of the window, start or end the sequence, and every fifth
    // pass whose keys span a lap.
    const std::int64_t lo = std::max<std::int64_t>(0, pos0 - kWindow + 1);
    const bool wraps =
        pos0 / kRing != (end - 1) / kRing || (pos0 > 0 && pos0 % kRing == 0);
    const bool spans = lo / kRing != (end - 1) / kRing;
    const bool crosses = pos0 / kWindow != (end - 1) / kWindow;
    if (pos0 == 0 || end == kTotal || wraps || crosses ||
        (spans && pass % 5 == 0)) {
      wrapped += wraps ? 1 : 0;
      const auto q =
          Grid(rng, static_cast<std::size_t>(rows) * kHeads * kDim, 1);
      Upload(dq, q.data(), q.size());
      std::vector<float> window_out;
      for (const bool sliding : {true, false}) {
        if (sliding)
          kk::Attention(nullptr, dq, ring_k, ring_v, dout, rows, kHeads, kKv,
                        kDim, pos0, kRing, kWindow, kScale);
        else
          kk::Attention(nullptr, dq, ctx_k, ctx_v, dout, rows, kHeads, kKv,
                        kDim, pos0, kTotal, 0, kScale);
        const auto got = Download(dout, q.size());
        want.resize(q.size());
        ref::Attention(q.data(), keys.data(), values.data(), want.data(), rows,
                       kHeads, kKv, kDim, pos0, sliding ? kWindow : 0, kScale);
        const float d = MaxAbsDiff(got, want);
        std::printf("attention %s pos [%lld, %lld)%s%s: max|d| %.2e\n",
                    sliding ? "window" : "global", static_cast<long long>(pos0),
                    static_cast<long long>(end), wraps ? " (writes wrap)" : "",
                    spans ? " (keys span a lap)" : "", d);
        CHECK(d < 2e-4F);
        if (sliding) {
          window_out = got;
        } else if (end > kWindow) {
          // Past the window the mask drops keys, so the two must differ.
          CHECK(MaxAbsDiff(window_out, got) > 1e-2F);
        }
      }
      ++checked;
    }
    pos0 = end;
  }
  CHECK(wrapped >= 2);  // the ring of 2,112 rows wraps at 2,112 and 4,224
  CHECK(checked >= 8);
  for (void* p :
       {static_cast<void*>(dk), static_cast<void*>(dv), static_cast<void*>(dq),
        static_cast<void*>(dout), ring_k, ring_v, ctx_k, ctx_v})
    (void)hipFree(p);
}

void TestElementwise(std::mt19937& rng) {
  constexpr std::size_t kN = 1000;
  const auto x = Grid(rng, kN, 2);
  auto gate = Grid(rng, kN, 2);
  for (std::size_t i = 0; i < kN; ++i)
    gate[i] *= 4.0F;
  float* dx = Device<float>(kN);
  float* dg = Device<float>(kN);
  Upload(dx, x.data(), kN);
  Upload(dg, gate.data(), kN);
  kk::SigmoidGate(nullptr, dx, dg, kN);
  auto got = Download(dx, kN);
  std::vector<float> want(kN);
  for (std::size_t i = 0; i < kN; ++i)
    want[i] = x[i] / (1.0F + std::exp(-gate[i]));
  CHECK(MaxAbsDiff(got, want) < 1e-6F);

  // Logits far past the cap saturate at +-20.
  std::vector<float> logits(kN);
  for (std::size_t i = 0; i < kN; ++i)
    logits[i] = (static_cast<float>(i) - 500.0F) * 0.8F;
  Upload(dx, logits.data(), kN);
  kk::ScaleSoftcap(nullptr, dx, kN, 0.19611613F, 20.0F);
  got = Download(dx, kN);
  for (std::size_t i = 0; i < kN; ++i)
    want[i] = std::tanh(logits[i] * 0.19611613F / 20.0F) * 20.0F;
  CHECK(MaxAbsDiff(got, want) < 1e-5F);
  CHECK(got.front() > -20.0F && got.front() < -19.0F);
  (void)hipFree(dx);
  (void)hipFree(dg);
}

}  // namespace

int main() {
  int devices = 0;
  if (hipGetDeviceCount(&devices) != hipSuccess || devices == 0) {
    std::fprintf(stderr, "no HIP device\n");
    return 1;
  }
  std::mt19937 rng(20261224);
  TestRope(rng);
  TestAttention(rng);
  TestElementwise(rng);
  if (g_failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("muse_glimmer kernels: all checks passed\n");
  return 0;
}
