// Synthetic K-quant rows for test_raspi5_q4_rows.py. No model file required.
#include "kllm/quant.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if !defined(__aarch64__) || !defined(__ARM_FEATURE_DOTPROD)
#error "This test needs AArch64 dot product support"
#endif

using namespace kllm;
using Bytes = std::vector<uint8_t>;
using Floats = std::vector<float>;
constexpr auto Q4 = GGMLType::Q4_K, Q6 = GGMLType::Q6_K;

static uint32_t next_word() {
  static uint32_t state = 12345;
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

static Bytes weights(GGMLType type, unsigned rows, unsigned cols) {
  const unsigned stride = type == Q4 ? 144 : 210;
  Bytes data(rows * (cols / 256) * stride);
  for (size_t i = 0; i < data.size(); i += stride) {
    uint8_t* block = data.data() + i;
    for (unsigned j = 0; j < stride; ++j) block[j] = uint8_t(next_word());
    // All quant and scale bit patterns are valid. Use finite binary16 multipliers.
    if (type == Q4) {
      block[1] = 0x10 + block[1] % 24;
      block[3] = 0x10 + block[3] % 24;
    } else {
      block[209] = 0x10 + block[209] % 24;
    }
  }
  return data;
}

// Guard the ends, and fail if a worker skipped an output or wrote a non-finite result.
static void emit(const char* label, unsigned cols, unsigned batch, unsigned op, const Floats& y) {
  if (!std::isnan(y.front()) || !std::isnan(y.back())) std::exit(2);
  std::printf("%s %u %zu %u %u", label, cols, (y.size() - 2) / batch, batch, op);
  for (size_t i = 1; i + 1 < y.size(); ++i) {
    if (!std::isfinite(y[i])) std::exit(3);
    uint32_t bits;
    std::memcpy(&bits, &y[i], sizeof(bits));
    std::printf(" %08x", bits);
  }
  std::puts("");
}

static void check(unsigned rows, unsigned cols) {
  const unsigned side = (rows == 2048 && cols == 2048) ? 512 : rows / 2 + 1;
  Floats x(4 * cols);
  for (float& v : x) v = (int(next_word() % 65537) - 32768) / 12345.0f;
  std::fill(x.begin() + 3 * cols, x.end(), 0.0f);
  const Bytes a = weights(Q4, rows, cols), b = weights(Q4, rows, cols);
  const Bytes c = weights(Q6, side, cols), v = weights(Q4, side, cols);
  Floats y(rows + 2, NAN);
  matvec_quant(Q4, a.data(), x.data(), y.data() + 1, rows, cols);
  emit("single", cols, 1, 0, y);
  for (unsigned n : {1u, 2u, 3u, 4u}) {
    y.assign(n * rows + 2, NAN);
    matvec_quant_batch(Q4, a.data(), x.data(), y.data() + 1, rows, cols, n);
    emit("batch", cols, n, 0, y);
  }
  for (bool mixed : {false, true}) {
    for (int count : {2, 3}) {
      const unsigned k = (!mixed && count == 2) ? rows : side;
      Floats p(rows + 2, NAN), q(k + 2, NAN), r(side + 2, NAN);
      CpuMatvecOp ops[] = {{Q4, a.data(), p.data() + 1, rows},
                           {Q4, b.data(), q.data() + 1, k},
                           {mixed ? Q6 : Q4, mixed ? c.data() : v.data(), r.data() + 1, side}};
      if (count == 2 && mixed) ops[1] = {Q6, c.data(), q.data() + 1, side};
      if (!cpu_matvec_multi(ops, count, x.data(), cols)) std::exit(4);
      const char* label = mixed ? (count == 2 ? "mixed2" : "mixed3")
                                : (count == 2 ? "multi2" : "multi3");
      emit(label, cols, 1, 0, p);
      emit(label, cols, 1, 1, q);
      if (count == 3) emit(label, cols, 1, 2, r);
    }
  }
}

int main() {
  set_cpu_matvec_profile(false);
  const char* requested = std::getenv("KLLM_THREADS");
  if (!requested) return 5;
  int threads = std::atoi(requested);
  if (!cpu_parallel_run([](void* p, int, int n) {
        if (n != *static_cast<int*>(p)) std::exit(5);
      }, &threads)) return 5;
  for (unsigned rows : {1, 2, 3, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255, 257, 513}) {
    check(rows, 256);
    check(rows, 768);
  }
  for (unsigned rows : {511, 512, 513, 1023, 1024, 1025, 2047, 2048, 2049, 8191, 8192, 8193}) check(rows, 2048);
  check(513, 2304);
  check(2048, 8192);
}
