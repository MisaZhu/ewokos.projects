#pragma once

#include <cstdint>

#include "kllm/gguf.hpp"

namespace kllm {

// True when dequantize() handles this type.
bool can_dequantize(GGMLType type);

// Converts `n` elements of `type` at `src` into `n` floats at `dst`. `n` must
// be a multiple of the type's block size.
void dequantize(GGMLType type, const void* src, float* dst, uint64_t n);

// y[rows] = W * x, where W is a `rows` x `cols` matrix stored as GGUF does it:
// `cols` contiguous elements per row (dims[0] is the fastest-moving dimension).
void matvec_quant(GGMLType type, const void* w, const float* x, float* y,
                  uint64_t rows, uint64_t cols);

// y[t][rows] = W * xs[t] for every t in [0, n). `xs` holds n * cols floats and
// `y` n * rows floats; each row of W is unpacked once for all n vectors.
void matvec_quant_batch(GGMLType type, const void* w, const float* xs, float* y,
                        uint64_t rows, uint64_t cols, uint32_t n);

float fp16_to_fp32(uint16_t h);
uint16_t fp32_to_fp16(float f);

// Round the activation `x` onto the Q8_K (for K-quants) or Q8_0 (for Q8_0)
// integer grid and back to F32, reproducing ggml's activation quantisation
// error without changing the matvec reduction order. `n` must be a multiple of
// the relevant block size (256 or 32).
void fake_quant_activation(GGMLType type, const float* x, float* out, uint64_t n);

// Quantise activation `x` (n elements) into ggml Q8_K blocks (292-byte stride,
// for Q4_K/Q5_K/Q6_K) or Q8_0 blocks (36-byte stride, for Q8_0) at `out`.
void quantize_activation(GGMLType type, const float* x, uint8_t* out, uint64_t n);
void quantize_row_q8k(const float* x, uint8_t* out, uint64_t n);

struct CpuMatvecOp {
  GGMLType type;
  const void* w;
  void* y;
  uint64_t rows;
};

// Runs up to three independent Q4_K/Q6_K matvecs sharing one activation x
// under a single row-pool dispatch (Q/K/V and gate/up decode pairs).
bool cpu_matvec_multi(const CpuMatvecOp* ops, int nops, const float* x,
                      uint64_t cols);

// Group matvec over `count` weight/x pairs sharing one row pool dispatch.
bool cpu_matvec_group(GGMLType type, const void* w, const uint32_t* w_off,
                      const void* x, const uint32_t* x_off, uint32_t count,
                      void* y, uint64_t rows, uint64_t cols);

// Full-row Q4_K matvec on original GGUF row layout using the CPU row pool.
bool cpu_matvec_q4_full(const void* w, const float* x, float* y,
                        uint64_t rows, uint64_t cols);
bool cpu_matvec_qkv_full(const void* wq, GGMLType tq, float* yq, uint64_t nq,
                         const void* wk, GGMLType tk, float* yk, uint64_t nk,
                         const void* wv, GGMLType tv, float* yv, uint64_t nv,
                         const float* x, uint64_t cols);

// Fused hyper-connection Q8_0 projections: down projection followed by the
// SiLU/scaled low-rank epilogue, and the up projection followed by the
// sigmoid-gated stream mix.
bool cpu_hc_down_post(GGMLType type, const void* w, const float* x, float* lo,
                      uint64_t rows, uint64_t cols, uint32_t n_lo, float scale);
bool cpu_hc_up_mix(GGMLType type, const void* w, const float* lo, const float* xn,
                   float* out, uint64_t rows, uint64_t cols, uint32_t hc,
                   uint32_t n_embd, float scale);

void set_cpu_matvec_threads(int n);
bool cpu_parallel_run(void (*fn)(void*, int, int), void* arg);
void cpu_matvec_init();
void set_cpu_matvec_profile(bool on);
void cpu_matvec_print_profile();
void cpu_membw_probe(uint64_t bytes, uint32_t reps);

}  // namespace kllm
