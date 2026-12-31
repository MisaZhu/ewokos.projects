#include "kllm/quant.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <stdexcept>
#include <string>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <atomic>
#endif

#include "kllm/iquant_tables.hpp"
#include "kllm/ops.hpp"
#include "kllm/q4k_layout.hpp"

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3")
#endif
namespace kllm {

int g_cpu_matvec_threads = 0;
bool g_cpu_matvec_profile = true;

void set_cpu_matvec_threads(int n) { g_cpu_matvec_threads = n; }
void set_cpu_matvec_profile(bool on) { g_cpu_matvec_profile = on; }

namespace {

constexpr uint32_t kQKK = kQK_K;
constexpr uint32_t kQK4NL = 32;
constexpr uint32_t kQK8 = 32;

// The non-linear 4-bit codebook, matching ggml's kvalues_iq4nl.
constexpr int8_t kIq4Nl[16] = {-127, -104, -83, -65, -49, -35, -22, -10,
                               1,    13,   25,  38,  53,  69,  89,  113};

constexpr float kIq1sDelta = 0.125f;

// The i-quant codebooks hold int8 values packed into wider integers, and the
// reference dequantizers read them back through a byte cast of the same storage,
// so the byte order here has to stay little-endian.
inline float g8(const uint8_t* p, int j) {
  const int v = p[j];
  return float(v > 127 ? v - 256 : v);
}

inline float sign_of(uint8_t signs, int j) {
  return (signs & iq::kmask_iq2xs[j]) ? -1.0f : 1.0f;
}

void deq_q4_k(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 144, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const float dmin = half_to_float(read_le16(src + 2));
    const uint8_t* scales = src + kQ4KScalesOffset;
    const uint8_t* q = src + kQ4KQuantsOffset;

    int is = 0;
    for (uint32_t j = 0; j < kQKK; j += 64) {
      const ScaleMin a = scale_min_k4(is + 0, scales);
      const float d1 = d * a.d, m1 = dmin * a.m;
      const ScaleMin b = scale_min_k4(is + 1, scales);
      const float d2 = d * b.d, m2 = dmin * b.m;
      float* y = dst + j;
      for (int l = 0; l < 32; ++l) y[l] = d1 * (q[l] & 0xF) - m1;
      for (int l = 0; l < 32; ++l) y[l + 32] = d2 * (q[l] >> 4) - m2;
      q += 32;
      is += 2;
    }
  }
}

void deq_q5_k(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 176, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const float dmin = half_to_float(read_le16(src + 2));
    const uint8_t* scales = src + kQ4KScalesOffset;
    const uint8_t* qh = src + 16;
    const uint8_t* ql = src + 48;

    int is = 0;
    uint8_t u1 = 1, u2 = 2;
    for (uint32_t j = 0; j < kQKK; j += 64) {
      const ScaleMin a = scale_min_k4(is + 0, scales);
      const float d1 = d * a.d, m1 = dmin * a.m;
      const ScaleMin b = scale_min_k4(is + 1, scales);
      const float d2 = d * b.d, m2 = dmin * b.m;
      float* y = dst + j;
      for (int l = 0; l < 32; ++l) {
        y[l] = d1 * ((ql[l] & 0xF) + ((qh[l] & u1) ? 16 : 0)) - m1;
      }
      for (int l = 0; l < 32; ++l) {
        y[l + 32] = d2 * ((ql[l] >> 4) + ((qh[l] & u2) ? 16 : 0)) - m2;
      }
      ql += 32;
      is += 2;
      u1 = static_cast<uint8_t>(u1 << 2);
      u2 = static_cast<uint8_t>(u2 << 2);
    }
  }
}

void deq_q6_k(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 210, dst += kQKK) {
    const uint8_t* ql = src;
    const uint8_t* qh = src + 128;
    const int8_t* sc = reinterpret_cast<const int8_t*>(src + 192);
    const float d = half_to_float(read_le16(src + 208));

    for (uint32_t n0 = 0; n0 < kQKK; n0 += 128) {
      float* y = dst + n0;
      for (int l = 0; l < 32; ++l) {
        const int is = l / 16;
        const int8_t q1 =
            static_cast<int8_t>((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32;
        const int8_t q2 =
            static_cast<int8_t>((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32;
        const int8_t q3 =
            static_cast<int8_t>((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32;
        const int8_t q4 =
            static_cast<int8_t>((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32;
        y[l] = d * sc[is + 0] * q1;
        y[l + 32] = d * sc[is + 2] * q2;
        y[l + 64] = d * sc[is + 4] * q3;
        y[l + 96] = d * sc[is + 6] * q4;
      }
      ql += 64;
      qh += 32;
      sc += 8;
    }
  }
}

void deq_q8_0(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQK8; ++b, src += 34, dst += kQK8) {
    const float d = half_to_float(read_le16(src));
    const int8_t* qs = reinterpret_cast<const int8_t*>(src + 2);
    for (uint32_t j = 0; j < kQK8; ++j) dst[j] = d * qs[j];
  }
}

static inline float nvfp4_ue4m3_cpu(uint8_t u) {
  if (u == 0 || u == 0x7f) return 0.0f;
  const int exp = (u >> 3) & 0x0f;
  const int man = u & 0x07;
  if (exp == 0) return (float)man * (1.0f / 1024.0f);
  const uint32_t bits = ((uint32_t)(exp + 119) << 23) | ((uint32_t)man << 20);
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

void deq_nvfp4(const uint8_t* src, float* dst, uint64_t n) {
  static const int kVal[16] = {0, 1, 2, 3, 4, 6, 8, 12,
                               0, -1, -2, -3, -4, -6, -8, -12};
  for (uint64_t b = 0; b < n / 64; ++b, src += 36, dst += 64) {
    const uint8_t* qs = src + 4;
    for (int s = 0; s < 4; ++s) {
      const float d = nvfp4_ue4m3_cpu(src[s]);
      float* yb = dst + s * 16;
      for (int j = 0; j < 8; ++j) {
        const uint8_t q = qs[s * 8 + j];
        yb[j] = (float)kVal[q & 0x0f] * d;
        yb[j + 8] = (float)kVal[q >> 4] * d;
      }
    }
  }
}

void deq_iq4_nl(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQK4NL; ++b, src += 18, dst += kQK4NL) {
    const float d = half_to_float(read_le16(src));
    const uint8_t* qs = src + 2;
    for (uint32_t j = 0; j < kQK4NL / 2; ++j) {
      dst[j] = d * kIq4Nl[qs[j] & 0xF];
      dst[j + kQK4NL / 2] = d * kIq4Nl[qs[j] >> 4];
    }
  }
}

// Every i-quant block covers 256 elements as eight 32-element sub-blocks, each
// of which is four groups of eight. A group is one codebook entry plus, for the
// 2- and 3-bit types, a sign byte that flips individual coordinates.

void deq_iq2_xxs(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 66, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint16_t* qs = reinterpret_cast<const uint16_t*>(src + 2);
    for (uint32_t ib = 0; ib < 8; ++ib) {
      // The four group indices are the bytes of qs[4*ib] and qs[4*ib+1]; the
      // sign bits and the sub-block scale live in qs[4*ib+2] and qs[4*ib+3].
      const uint32_t aux1 = uint32_t(qs[4 * ib + 2]) | (uint32_t(qs[4 * ib + 3]) << 16);
      const float db = d * (0.5f + float(aux1 >> 28)) * 0.25f;
      for (int l = 0; l < 4; ++l) {
        const uint8_t gi = uint8_t(qs[4 * ib + (l >> 1)] >> (8 * (l & 1)));
        const uint8_t* grid = reinterpret_cast<const uint8_t*>(&iq::iq2xxs_grid[gi]);
        const uint8_t signs = iq::ksigns_iq2xs[(aux1 >> 7 * l) & 127];
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 8; ++j) y[j] = db * g8(grid, j) * sign_of(signs, j);
      }
    }
  }
}

void deq_iq2_xs(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 74, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint16_t* qs = reinterpret_cast<const uint16_t*>(src + 2);
    const uint8_t* scales = src + 66;
    for (uint32_t ib = 0; ib < 8; ++ib) {
      const float db[2] = {d * (0.5f + float(scales[ib] & 0xF)) * 0.25f,
                           d * (0.5f + float(scales[ib] >> 4)) * 0.25f};
      for (int l = 0; l < 4; ++l) {
        const uint16_t q = qs[4 * ib + l];
        const uint8_t* grid = reinterpret_cast<const uint8_t*>(&iq::iq2xs_grid[q & 511]);
        const uint8_t signs = iq::ksigns_iq2xs[q >> 9];
        const float dl = db[l >> 1];
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 8; ++j) y[j] = dl * g8(grid, j) * sign_of(signs, j);
      }
    }
  }
}

void deq_iq2_s(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 82, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint8_t* qs = src + 2;
    const uint8_t* qh = src + 66;
    const uint8_t* scales = src + 74;
    for (uint32_t ib = 0; ib < 8; ++ib) {
      const float db[2] = {d * (0.5f + float(scales[ib] & 0xF)) * 0.25f,
                           d * (0.5f + float(scales[ib] >> 4)) * 0.25f};
      for (int l = 0; l < 4; ++l) {
        const uint32_t gi =
            uint32_t(qs[4 * ib + l]) | ((uint32_t(qh[ib]) << (8 - 2 * l)) & 0x300);
        const uint8_t* grid = reinterpret_cast<const uint8_t*>(&iq::iq2s_grid[gi]);
        // Unlike the XXS and XS variants, IQ2_S stores the sign mask directly
        // rather than an index into ksigns_iq2xs.
        const uint8_t signs = qs[32 + 4 * ib + l];
        const float dl = db[l >> 1];
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 8; ++j) y[j] = dl * g8(grid, j) * sign_of(signs, j);
      }
    }
  }
}

void deq_iq3_xxs(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 98, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint8_t* qs = src + 2;
    for (uint32_t ib = 0; ib < 8; ++ib) {
      uint32_t aux;
      std::memcpy(&aux, qs + 64 + 4 * ib, sizeof(aux));
      const float db = d * (0.5f + float(aux >> 28)) * 0.5f;
      for (int l = 0; l < 4; ++l) {
        // A group is two 4-wide codebook entries rather than one 8-wide one.
        const uint8_t* g1 = reinterpret_cast<const uint8_t*>(&iq::iq3xxs_grid[qs[8 * ib + 2 * l]]);
        const uint8_t* g2 = reinterpret_cast<const uint8_t*>(&iq::iq3xxs_grid[qs[8 * ib + 2 * l + 1]]);
        const uint8_t signs = iq::ksigns_iq2xs[(aux >> 7 * l) & 127];
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 4; ++j) {
          y[j] = db * g8(g1, j) * sign_of(signs, j);
          y[j + 4] = db * g8(g2, j) * sign_of(signs, j + 4);
        }
      }
    }
  }
}

void deq_iq3_s(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 110, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint8_t* qs = src + 2;
    const uint8_t* qh = src + 66;
    const uint8_t* signs = src + 74;
    const uint8_t* scales = src + 106;
    for (uint32_t ib = 0; ib < 8; ++ib) {
      const float db = d * (1 + 2 * ((scales[ib >> 1] >> (4 * (ib & 1))) & 0xF));
      for (int l = 0; l < 4; ++l) {
        const uint32_t g1i =
            uint32_t(qs[8 * ib + 2 * l]) | ((uint32_t(qh[ib]) << (8 - 2 * l)) & 256);
        const uint32_t g2i =
            uint32_t(qs[8 * ib + 2 * l + 1]) | ((uint32_t(qh[ib]) << (7 - 2 * l)) & 256);
        const uint8_t* g1 = reinterpret_cast<const uint8_t*>(&iq::iq3s_grid[g1i]);
        const uint8_t* g2 = reinterpret_cast<const uint8_t*>(&iq::iq3s_grid[g2i]);
        const uint8_t sg = signs[4 * ib + l];
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 4; ++j) {
          y[j] = db * g8(g1, j) * sign_of(sg, j);
          y[j + 4] = db * g8(g2, j) * sign_of(sg, j + 4);
        }
      }
    }
  }
}

void deq_iq1_s(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 50, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint8_t* qs = src + 2;
    const uint16_t* qh = reinterpret_cast<const uint16_t*>(src + 34);
    for (uint32_t ib = 0; ib < 8; ++ib) {
      const float dl = d * float(2 * ((qh[ib] >> 12) & 7) + 1);
      const float delta = (qh[ib] & 0x8000) ? -kIq1sDelta : kIq1sDelta;
      for (int l = 0; l < 4; ++l) {
        const uint32_t gi =
            uint32_t(qs[4 * ib + l]) | (((qh[ib] >> 3 * l) & 7) << 8);
        const int8_t* grid = reinterpret_cast<const int8_t*>(&iq::iq1s_grid[gi]);
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 8; ++j) y[j] = dl * (float(grid[j]) + delta);
      }
    }
  }
}

void deq_iq1_m(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 56, dst += kQKK) {
    const uint8_t* qs = src;
    const uint8_t* qh = src + 32;
    // The block has no scale field of its own: it is reassembled from the top
    // nibbles of the four 16-bit words that also carry the sub-block scales.
    const uint16_t* sc = reinterpret_cast<const uint16_t*>(src + 48);
    const uint16_t su = static_cast<uint16_t>((sc[0] >> 12) | ((sc[1] >> 8) & 0x00F0) |
                                              ((sc[2] >> 4) & 0x0F00) | (sc[3] & 0xF000));
    const float d = half_to_float(su);
    for (uint32_t ib = 0; ib < 8; ++ib) {
      const float dl1 = d * float(2 * ((sc[ib >> 1] >> (6 * (ib & 1) + 0)) & 7) + 1);
      const float dl2 = d * float(2 * ((sc[ib >> 1] >> (6 * (ib & 1) + 3)) & 7) + 1);
      for (int l = 0; l < 4; ++l) {
        const uint8_t qb = qh[2 * ib + (l >> 1)];
        const uint32_t gi =
            uint32_t(qs[4 * ib + l]) | ((uint32_t(qb) << (8 - 4 * (l & 1))) & 0x700);
        const int8_t* grid = reinterpret_cast<const int8_t*>(&iq::iq1s_grid[gi]);
        const float delta = (qb & ((l & 1) ? 0x80 : 0x08)) ? -kIq1sDelta : kIq1sDelta;
        const float dl = (l < 2) ? dl1 : dl2;
        float* y = dst + ib * 32 + l * 8;
        for (int j = 0; j < 8; ++j) y[j] = dl * (float(grid[j]) + delta);
      }
    }
  }
}

void deq_iq4_xs(const uint8_t* src, float* dst, uint64_t n) {
  for (uint64_t b = 0; b < n / kQKK; ++b, src += 136, dst += kQKK) {
    const float d = half_to_float(read_le16(src));
    const uint16_t scales_h = read_le16(src + 2);
    const uint8_t* scales_l = src + 4;
    const uint8_t* qs = src + 8;
    for (uint32_t ib = 0; ib < 8; ++ib) {
      const int ls = int(((scales_l[ib >> 1] >> (4 * (ib & 1))) & 0xF) |
                         (((scales_h >> 2 * ib) & 3) << 4));
      const float dl = d * float(ls - 32);
      // Low nibbles fill the first 16 elements of the sub-block and high nibbles
      // the last 16, so the byte index runs over half the sub-block twice.
      for (int q = 0; q < 4; ++q) {
        const bool hi = q >= 2;
        float* y = dst + ib * 32 + q * 8;
        for (int j = 0; j < 8; ++j) {
          const uint8_t byte = qs[16 * ib + (q & 1) * 8 + j];
          y[j] = dl * float(kIq4Nl[hi ? (byte >> 4) : (byte & 0xF)]);
        }
      }
    }
  }
}


}  // namespace

float fp16_to_fp32(uint16_t h) { return half_to_float(h); }

uint16_t fp32_to_fp16(float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, sizeof(bits));
  const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
  const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFF) - 127 + 15;
  const uint32_t man = bits & 0x7FFFFF;
  if (((bits >> 23) & 0xFF) == 0xFF) return sign | 0x7C00 | (man ? 0x200 : 0);
  if (exp >= 0x1F) return sign | 0x7C00;
  if (exp <= 0) {
    if (exp < -10) return sign;
    const uint32_t m = (man | 0x800000) >> (1 - exp);
    return static_cast<uint16_t>(sign | ((m + 0x0FFF + ((m >> 13) & 1)) >> 13));
  }
  // Round to nearest even, and ADD the rounded mantissa: a carry out of the
  // mantissa has to increment the exponent, which an OR would swallow whenever
  // the exponent's low bit is already set.
  const uint32_t rounded = man + 0x0FFF + ((man >> 13) & 1);
  return static_cast<uint16_t>(sign | ((exp << 10) + (rounded >> 13)));
}

bool can_dequantize(GGMLType type) {
  switch (type) {
    case GGMLType::F32:
    case GGMLType::F16:
    case GGMLType::BF16:
    case GGMLType::Q4_K:
    case GGMLType::Q5_K:
    case GGMLType::Q6_K:
    case GGMLType::Q8_0:
    case GGMLType::IQ4_NL:
    case GGMLType::IQ2_XXS:
    case GGMLType::IQ2_XS:
    case GGMLType::IQ2_S:
    case GGMLType::IQ3_XXS:
    case GGMLType::IQ3_S:
    case GGMLType::IQ1_S:
    case GGMLType::IQ1_M:
    case GGMLType::IQ4_XS:
    case GGMLType::NVFP4:
      return true;
    default:
      return false;
  }
}

void dequantize(GGMLType type, const void* src, float* dst, uint64_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(src);
  switch (type) {
    case GGMLType::F32:
      std::memcpy(dst, src, n * sizeof(float));
      return;
    case GGMLType::F16: {
      const uint16_t* h = reinterpret_cast<const uint16_t*>(p);
      for (uint64_t i = 0; i < n; ++i) dst[i] = fp16_to_fp32(h[i]);
      return;
    }
    case GGMLType::BF16: {
      const uint16_t* h = reinterpret_cast<const uint16_t*>(p);
      for (uint64_t i = 0; i < n; ++i) {
        const uint32_t bits = static_cast<uint32_t>(h[i]) << 16;
        float f;
        std::memcpy(&f, &bits, sizeof(f));
        dst[i] = f;
      }
      return;
    }
    case GGMLType::Q4_K: deq_q4_k(p, dst, n); return;
    case GGMLType::Q5_K: deq_q5_k(p, dst, n); return;
    case GGMLType::Q6_K: deq_q6_k(p, dst, n); return;
    case GGMLType::Q8_0: deq_q8_0(p, dst, n); return;
    case GGMLType::IQ4_NL: deq_iq4_nl(p, dst, n); return;
    case GGMLType::IQ2_XXS: deq_iq2_xxs(p, dst, n); return;
    case GGMLType::IQ2_XS: deq_iq2_xs(p, dst, n); return;
    case GGMLType::IQ2_S: deq_iq2_s(p, dst, n); return;
    case GGMLType::IQ3_XXS: deq_iq3_xxs(p, dst, n); return;
    case GGMLType::IQ3_S: deq_iq3_s(p, dst, n); return;
    case GGMLType::IQ1_S: deq_iq1_s(p, dst, n); return;
    case GGMLType::IQ1_M: deq_iq1_m(p, dst, n); return;
    case GGMLType::IQ4_XS: deq_iq4_xs(p, dst, n); return;
    case GGMLType::NVFP4: deq_nvfp4(p, dst, n); return;
    default:
      throw std::runtime_error(std::string("cannot dequantize ") + type_name(type));
  }
}

namespace {

uint16_t float_to_half(float f) {
  uint32_t x;
  std::memcpy(&x, &f, 4);
  uint32_t sign = (x >> 16) & 0x8000;
  int32_t exp = ((x >> 23) & 0xFF) - 127 + 15;
  uint32_t man = x & 0x7FFFFF;
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    man |= 0x800000;
    uint32_t shift = static_cast<uint32_t>(14 - exp);
    uint32_t m = man >> shift;
    uint32_t rem = man & ((1u << shift) - 1);
    uint32_t half = 1u << (shift - 1);
    if (rem > half || (rem == half && (m & 1))) ++m;
    return static_cast<uint16_t>(sign | m);
  }
  if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00);
  uint32_t m = man >> 13;
  uint32_t rem = man & 0x1FFF;
  if (rem > 0x1000 || (rem == 0x1000 && (m & 1))) {
    ++m;
    if (m == 0x400) { m = 0; ++exp; if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00); }
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | m);
}

struct Q8_0Block { float d; int8_t qs[32]; };
struct Q8KBlock { float d; int8_t qs[256]; int16_t bsums[16]; };

void quantize_row_q8_0(const float* x, Q8_0Block* y, uint64_t k) {
  for (uint64_t i = 0; i < k / 32; ++i) {
#if defined(__aarch64__)
    const float* xb = x + i * 32;
    float32x4_t mx = vdupq_n_f32(0.0f);
    for (int j = 0; j < 32; j += 8) {
      mx = vmaxq_f32(mx, vabsq_f32(vld1q_f32(xb + j)));
      mx = vmaxq_f32(mx, vabsq_f32(vld1q_f32(xb + j + 4)));
    }
    const float amax = vmaxvq_f32(mx);
    const float d = amax / 127.0f;
    const float id = d ? 1.0f / d : 0.0f;
    y[i].d = half_to_float(float_to_half(d));
    const float32x4_t vid = vdupq_n_f32(id);
    int16x8_t s0, s1;
    {
      const int32x4_t q0 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb), vid));
      const int32x4_t q1 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 4), vid));
      const int32x4_t q2 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 8), vid));
      const int32x4_t q3 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 12), vid));
      s0 = vcombine_s16(vmovn_s32(q0), vmovn_s32(q1));
      s1 = vcombine_s16(vmovn_s32(q2), vmovn_s32(q3));
    }
    vst1q_s8(y[i].qs, vcombine_s8(vmovn_s16(s0), vmovn_s16(s1)));
    {
      const int32x4_t q0 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 16), vid));
      const int32x4_t q1 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 20), vid));
      const int32x4_t q2 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 24), vid));
      const int32x4_t q3 = vcvtaq_s32_f32(vmulq_f32(vld1q_f32(xb + 28), vid));
      s0 = vcombine_s16(vmovn_s32(q0), vmovn_s32(q1));
      s1 = vcombine_s16(vmovn_s32(q2), vmovn_s32(q3));
    }
    vst1q_s8(y[i].qs + 16, vcombine_s8(vmovn_s16(s0), vmovn_s16(s1)));
#else
    float amax = 0.0f;
    for (int j = 0; j < 32; ++j) amax = std::max(amax, std::fabs(x[i * 32 + j]));
    const float d = amax / 127.0f;
    const float id = d ? 1.0f / d : 0.0f;
    y[i].d = half_to_float(float_to_half(d));
    for (int j = 0; j < 32; ++j) y[i].qs[j] = static_cast<int8_t>(std::round(x[i * 32 + j] * id));
#endif
  }
}

void quantize_row_q8_k(const float* x, Q8KBlock* y, uint64_t k) {
  for (uint64_t i = 0; i < k / 256; ++i) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    const float* xb = x + i * 256;
    float32x4_t vpmax0 = vdupq_n_f32(0.0f), vpmax1 = vdupq_n_f32(0.0f);
    float32x4_t vnmin0 = vdupq_n_f32(0.0f), vnmin1 = vdupq_n_f32(0.0f);
    for (int j = 0; j < 256; j += 8) {
      const float32x4_t xv0 = vld1q_f32(xb + j);
      const float32x4_t xv1 = vld1q_f32(xb + j + 4);
      vpmax0 = vmaxq_f32(vpmax0, xv0);
      vpmax1 = vmaxq_f32(vpmax1, xv1);
      vnmin0 = vminq_f32(vnmin0, xv0);
      vnmin1 = vminq_f32(vnmin1, xv1);
    }
    const float pos = vmaxvq_f32(vmaxq_f32(vpmax0, vpmax1));
    const float neg = vminvq_f32(vminq_f32(vnmin0, vnmin1));
    if (pos == 0.0f && neg == 0.0f) {
      y[i].d = 0.0f;
      std::memset(y[i].qs, 0, 256);
      std::memset(y[i].bsums, 0, sizeof(y[i].bsums));
      continue;
    }
    float max;
    if (pos > -neg) {
      max = pos;
    } else if (-neg > pos) {
      max = neg;
    } else {
      const float amax = pos;
      max = 0.0f;
      for (int j = 0; j < 256; ++j) {
        if (std::fabs(xb[j]) == amax) { max = xb[j]; break; }
      }
    }
    const float iscale = -127.0f / max;
    const float32x4_t vis = vdupq_n_f32(iscale);
    for (int j = 0; j < 256; j += 16) {
      const int32x4_t i0 = vcvtaq_s32_f32(vmulq_f32(vis, vld1q_f32(xb + j)));
      const int32x4_t i1 = vcvtaq_s32_f32(vmulq_f32(vis, vld1q_f32(xb + j + 4)));
      const int32x4_t i2 = vcvtaq_s32_f32(vmulq_f32(vis, vld1q_f32(xb + j + 8)));
      const int32x4_t i3 = vcvtaq_s32_f32(vmulq_f32(vis, vld1q_f32(xb + j + 12)));
      int16x8_t s01 = vcombine_s16(vmovn_s32(i0), vmovn_s32(i1));
      int16x8_t s23 = vcombine_s16(vmovn_s32(i2), vmovn_s32(i3));
      int8x16_t b = vcombine_s8(vmovn_s16(s01), vmovn_s16(s23));
      vst1q_s8(y[i].qs + j, b);
      y[i].bsums[j / 16] = static_cast<int16_t>(vaddlvq_s8(b));
    }
    y[i].d = 1.0f / iscale;
#else
    float max = 0.0f, amax = 0.0f;
    for (int j = 0; j < 256; ++j) {
      float ax = std::fabs(x[i * 256 + j]);
      if (ax > amax) { amax = ax; max = x[i * 256 + j]; }
    }
    if (!amax) { y[i].d = 0.0f; std::memset(y[i].qs, 0, 256); std::memset(y[i].bsums, 0, sizeof(y[i].bsums)); continue; }
    const float iscale = -127.0f / max;
    for (int j = 0; j < 256; ++j) y[i].qs[j] = static_cast<int8_t>(std::min(127, static_cast<int>(std::lround(iscale * x[i * 256 + j]))));
    for (int j = 0; j < 16; ++j) { int s = 0; for (int ii = 0; ii < 16; ++ii) s += y[i].qs[j * 16 + ii]; y[i].bsums[j] = static_cast<int16_t>(s); }
    y[i].d = 1.0f / iscale;
#endif
  }
}

float vec_dot_q8_0_q8_0(uint64_t n, const uint8_t* w, const Q8_0Block* y) {
  float sumf = 0.0f;
  for (uint64_t ib = 0; ib < n / 32; ++ib) {
    const uint8_t* blk = w + ib * 34;
    const float dw = half_to_float(read_le16(blk));
    const int8_t* qw = reinterpret_cast<const int8_t*>(blk + 2);
    int sumi = 0;
    for (int j = 0; j < 32; ++j) sumi += qw[j] * y[ib].qs[j];
    sumf += sumi * (dw * y[ib].d);
  }
  return sumf;
}

float vec_dot_q4_k_q8_k(uint64_t n, const uint8_t* x, const Q8KBlock* y) {
  float sums[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  float sumf = 0.0f;
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 144;
    const float dw = half_to_float(read_le16(blk));
    const float dminw = half_to_float(read_le16(blk + 2));
    const uint8_t* scales = blk + 4;
    const uint8_t* q = blk + 16;
    uint8_t sc[8], mn[8];
    for (int j = 0; j < 8; ++j) { ScaleMin sm = scale_min_k4(j, scales); sc[j] = sm.d; mn[j] = sm.m; }
    int8_t a[256];
    for (int j = 0; j < 4; ++j) {
      for (int l = 0; l < 32; ++l) a[j * 64 + l] = static_cast<int8_t>(q[j * 32 + l] & 0xF);
      for (int l = 0; l < 32; ++l) a[j * 64 + 32 + l] = static_cast<int8_t>(q[j * 32 + l] >> 4);
    }
    int sumi = 0;
    for (int j = 0; j < 16; ++j) sumi += y[i].bsums[j] * mn[j / 2];
    int32_t aux32[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const int8_t* q8 = y[i].qs;
    for (int sb = 0; sb < 8; ++sb) {
      const int32_t scale = sc[sb];
      for (int g = 0; g < 4; ++g)
        for (int l = 0; l < 8; ++l)
          aux32[l] += scale * (q8[sb * 32 + g * 8 + l] * a[sb * 32 + g * 8 + l]);
    }
    const float d = dw * y[i].d;
    for (int l = 0; l < 8; ++l) sums[l] += d * aux32[l];
    sumf -= (dminw * y[i].d) * sumi;
  }
  for (int l = 0; l < 8; ++l) sumf += sums[l];
  return sumf;
}

float vec_dot_q5_k_q8_k(uint64_t n, const uint8_t* x, const Q8KBlock* y) {
  float sums[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  float sumf = 0.0f;
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 176;
    const float dw = half_to_float(read_le16(blk));
    const float dminw = half_to_float(read_le16(blk + 2));
    const uint8_t* scales = blk + 4;
    const uint8_t* qh = blk + 16;
    const uint8_t* q = blk + 48;
    uint8_t sc[8], mn[8];
    for (int j = 0; j < 8; ++j) { ScaleMin sm = scale_min_k4(j, scales); sc[j] = sm.d; mn[j] = sm.m; }
    int8_t a[256];
    for (int j = 0; j < 4; ++j) {
      for (int l = 0; l < 32; ++l)
        a[j * 64 + l] = static_cast<int8_t>((q[j * 32 + l] & 0xF) | (((qh[l] >> (2 * j)) & 1) << 4));
      for (int l = 0; l < 32; ++l)
        a[j * 64 + 32 + l] = static_cast<int8_t>((q[j * 32 + l] >> 4) | (((qh[l] >> (2 * j + 1)) & 1) << 4));
    }
    int sumi = 0;
    for (int j = 0; j < 16; ++j) sumi += y[i].bsums[j] * mn[j / 2];
    int32_t aux32[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const int8_t* q8 = y[i].qs;
    for (int sb = 0; sb < 8; ++sb) {
      const int32_t scale = sc[sb];
      for (int g = 0; g < 4; ++g)
        for (int l = 0; l < 8; ++l)
          aux32[l] += scale * (q8[sb * 32 + g * 8 + l] * a[sb * 32 + g * 8 + l]);
    }
    const float d = dw * y[i].d;
    for (int l = 0; l < 8; ++l) sums[l] += d * aux32[l];
    sumf -= (dminw * y[i].d) * sumi;
  }
  for (int l = 0; l < 8; ++l) sumf += sums[l];
  return sumf;
}

float vec_dot_q6_k_q8_k(uint64_t n, const uint8_t* x, const Q8KBlock* y) {
  float sums[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  float sumf = 0.0f;
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 210;
    const uint8_t* ql = blk;
    const uint8_t* qh = blk + 128;
    const int8_t* sc = reinterpret_cast<const int8_t*>(blk + 192);
    const float dw = half_to_float(read_le16(blk + 208));
    int8_t a[256];
    int8_t* ap = a;
    const uint8_t* q4 = ql;
    const uint8_t* qh_p = qh;
    for (int j = 0; j < 256; j += 128) {
      for (int l = 0; l < 32; ++l) {
        ap[l + 0] = static_cast<int8_t>((q4[l + 0] & 0xF) | (((qh_p[l] >> 0) & 3) << 4)) - 32;
        ap[l + 32] = static_cast<int8_t>((q4[l + 32] & 0xF) | (((qh_p[l] >> 2) & 3) << 4)) - 32;
        ap[l + 64] = static_cast<int8_t>((q4[l + 0] >> 4) | (((qh_p[l] >> 4) & 3) << 4)) - 32;
        ap[l + 96] = static_cast<int8_t>((q4[l + 32] >> 4) | (((qh_p[l] >> 6) & 3) << 4)) - 32;
      }
      ap += 128;
      q4 += 64;
      qh_p += 32;
    }
    int32_t aux32[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const int8_t* q8 = y[i].qs;
    const int8_t* aa = a;
    int is = 0;
    for (int j = 0; j < 16; ++j) {
      const int32_t scale = sc[is++];
      for (int l = 0; l < 8; ++l) aux32[l] += scale * (q8[l] * aa[l]);
      q8 += 8; aa += 8;
      for (int l = 0; l < 8; ++l) aux32[l] += scale * (q8[l] * aa[l]);
      q8 += 8; aa += 8;
    }
    const float d = dw * y[i].d;
    for (int l = 0; l < 8; ++l) sums[l] += d * aux32[l];
  }
  for (int l = 0; l < 8; ++l) sumf += sums[l];
  return sumf;
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
static inline void cpu_pause() {
  __asm__ volatile("yield" ::: "memory");
}


static std::atomic<uint64_t> g_mv_ns{0};
static std::atomic<uint64_t> g_mv_quant_ns{0};
static std::atomic<uint64_t> g_mv_calls{0};
static std::atomic<uint64_t> g_mv_q4_ns{0};
static std::atomic<uint64_t> g_mv_q6_ns{0};
static inline uint64_t mv_now_ns() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct RowCursor {
  std::atomic<uint64_t> next{0};
};

static inline uint64_t row_chunk(uint64_t units) {
  uint64_t c = units >> 8;
  if (c < 1) c = 1;
  if (c > 64) c = 64;
  return c;
}

static inline bool claim_rows(RowCursor* cur, uint64_t units, uint64_t chunk,
                              uint64_t* r0, uint64_t* r1) {
  const uint64_t start = cur->next.fetch_add(chunk, std::memory_order_relaxed);
  if (start >= units) return false;
  uint64_t end = start + chunk;
  if (end > units) end = units;
  *r0 = start;
  *r1 = end;
  return true;
}

static inline bool next_row_range(RowCursor* cur, uint64_t units,
                                  uint64_t* r0, uint64_t* r1) {
  return claim_rows(cur, units, row_chunk(units), r0, r1);
}

static inline bool next_q4_rows(RowCursor* cur, uint64_t units, uint64_t cols,
                                uint64_t* r0, uint64_t* r1) {
#if defined(KLLM_RASPI5)
  // For short Q4_K rows the default can require 256 atomic claims per
  // projection. Keep at least 16 chunks for load balancing on the four
  // Cortex-A76 cores. Wider rows and large matrices keep the default.
  if (cols <= 2048 && units >= 32 && units < 8192) {
    const uint64_t chunk = std::min<uint64_t>(units / 16, 32);
    return claim_rows(cur, units, chunk, r0, r1);
  }
#endif
  return next_row_range(cur, units, r0, r1);
}

class RowPool {
 public:
  using Fn = void (*)(void*, int, int);
  static RowPool& get() {
    static RowPool p;
    return p;
  }

  void run(Fn fn, void* arg) {
    if (nthreads_ <= 1) {
      fn(arg, 0, 1);
      return;
    }
    fn_ = fn;
    arg_ = arg;
    const uint64_t round = ++round_;
    for (int i = 1; i < nthreads_; ++i)
      go_[i].v.store(round, std::memory_order_release);
    fn(arg, 0, nthreads_);
    for (int i = 1; i < nthreads_; ++i) {
      while (done_[i].v.load(std::memory_order_acquire) != round) cpu_pause();
    }
  }

 private:
  struct WorkerArg {
    RowPool* pool;
    int tid;
  };
  struct alignas(64) Flag {
    std::atomic<uint64_t> v{0};
  };
  static constexpr int kMaxThreads = 16;

  RowPool() {
    int cpus = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    const char* env = std::getenv("KLLM_THREADS");
    if (env != nullptr) {
      int v = std::atoi(env);
      if (v > 0) cpus = v;
    } else if (g_cpu_matvec_threads > 0) {
      cpus = g_cpu_matvec_threads;
    }
    if (cpus < 1) cpus = 1;
    if (cpus > kMaxThreads) cpus = kMaxThreads;
    total_ = cpus;
    nthreads_ = 1;
    for (int i = 1; i < cpus; ++i) {
      wargs_[i] = WorkerArg{this, i};
      if (pthread_create(&workers_[i], nullptr, &RowPool::worker_entry,
                         &wargs_[i]) != 0)
        break;
      nthreads_++;
    }
    if (nthreads_ != total_) total_ = nthreads_;
    if (g_cpu_matvec_profile)
      std::fprintf(stderr, "cpu rowpool: %d threads\n", total_);
  }

  ~RowPool() {
    if (g_cpu_matvec_profile) {
      std::fprintf(stderr, "cpu matvec: %llu calls, %.1f ms, quant %.1f ms\n",
                   static_cast<unsigned long long>(g_mv_calls.load()),
                   g_mv_ns.load() / 1e6, g_mv_quant_ns.load() / 1e6);
    }
    stop_.store(true, std::memory_order_release);
    const uint64_t round = ++round_;
    for (int i = 1; i < nthreads_; ++i)
      go_[i].v.store(round, std::memory_order_release);
    for (int i = 1; i < nthreads_; ++i) pthread_join(workers_[i], nullptr);
  }

  static void* worker_entry(void* p) {
    WorkerArg* a = static_cast<WorkerArg*>(p);
    a->pool->worker(a->tid);
    return nullptr;
  }

  void worker(int tid) {
    uint64_t seen = 0;
    for (;;) {
      uint64_t s;
      while ((s = go_[tid].v.load(std::memory_order_acquire)) == seen) cpu_pause();
      seen = s;
      if (stop_.load(std::memory_order_acquire)) break;
      fn_(arg_, tid, nthreads_);
      done_[tid].v.store(s, std::memory_order_release);
    }
  }

  int total_ = 1;
  int nthreads_ = 1;
  uint64_t round_ = 0;
  pthread_t workers_[kMaxThreads];
  WorkerArg wargs_[kMaxThreads];
  Flag go_[kMaxThreads];
  Flag done_[kMaxThreads];
  std::atomic<bool> stop_{false};
  Fn fn_ = nullptr;
  void* arg_ = nullptr;
};

static inline int32x4_t vdot_pair(int32x4_t acc, int8x16_t a0, int8x16_t b0,
                                  int8x16_t a1, int8x16_t b1) {
  acc = vdotq_s32(acc, a0, b0);
  return vdotq_s32(acc, a1, b1);
}

/* Q4_K x Q8_K: per 32-weight subblock dot via 16-byte sdot, then scale and
   fold into a single int32x4 accumulator to avoid per-subblock horizontal
   reductions. */
static float dot_q4_k_q8_k_arm(const uint8_t* x, const Q8KBlock* y,
                               uint64_t n) {
  float sumf = 0.0f;
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 144;
    const float dw = half_to_float(read_le16(blk));
    const float dminw = half_to_float(read_le16(blk + 2));
    const uint8_t* scales = blk + 4;
    const uint8_t* q = blk + 16;
    uint8_t sc[8], mn[8];
    for (int j = 0; j < 8; ++j) {
      const ScaleMin sm = scale_min_k4(j, scales);
      sc[j] = sm.d;
      mn[j] = sm.m;
    }
    int sumi = 0;
    for (int j = 0; j < 8; ++j)
      sumi += (static_cast<int>(y[i].bsums[2 * j]) +
               static_cast<int>(y[i].bsums[2 * j + 1])) *
              static_cast<int>(mn[j]);

    const uint8_t* yq = reinterpret_cast<const uint8_t*>(y[i].qs);
    int32x4_t accv = vdupq_n_s32(0);
    const uint8x16_t m0f = vdupq_n_u8(0x0f);
    for (int j = 0; j < 4; ++j) {
      const uint8x16_t q0 = vld1q_u8(q + j * 32);
      const uint8x16_t q1 = vld1q_u8(q + j * 32 + 16);
      const int8x16_t lo0 =
          vreinterpretq_s8_u8(vandq_u8(q0, m0f));
      const int8x16_t lo1 =
          vreinterpretq_s8_u8(vandq_u8(q1, m0f));
      const int8x16_t hi0 =
          vreinterpretq_s8_u8(vshrq_n_u8(q0, 4));
      const int8x16_t hi1 =
          vreinterpretq_s8_u8(vshrq_n_u8(q1, 4));
      const uint8_t* yl = yq + j * 64;
      const uint8_t* yh = yl + 32;
      int32x4_t dl = vdot_pair(vdupq_n_s32(0), lo0, vld1q_s8(
          reinterpret_cast<const int8_t*>(yl)), lo1,
          vld1q_s8(reinterpret_cast<const int8_t*>(yl + 16)));
      int32x4_t dh = vdot_pair(vdupq_n_s32(0), hi0, vld1q_s8(
          reinterpret_cast<const int8_t*>(yh)), hi1,
          vld1q_s8(reinterpret_cast<const int8_t*>(yh + 16)));
      accv = vmlaq_s32(accv, dl, vdupq_n_s32(sc[2 * j]));
      accv = vmlaq_s32(accv, dh, vdupq_n_s32(sc[2 * j + 1]));
    }
    const float d = dw * y[i].d;
    sumf += d * static_cast<float>(vaddvq_s32(accv)) -
            (dminw * y[i].d) * static_cast<float>(sumi);
  }
  return sumf;
}

static float dot_q6_k_q8_k_arm(const uint8_t* x, const Q8KBlock* y,
                               uint64_t n) {
  float sumf = 0.0f;
  const uint8x16_t m0f = vdupq_n_u8(0x0f);
  const uint8x16_t m3 = vdupq_n_u8(0x03);
  const uint8x16_t b32 = vdupq_n_u8(32);
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 210;
    const uint8_t* ql = blk;
    const uint8_t* qh = blk + 128;
    const int8_t* sc = reinterpret_cast<const int8_t*>(blk + 192);
    const float dw = half_to_float(read_le16(blk + 208));
    const int8_t* yqs = y[i].qs;
    int32x4_t accv = vdupq_n_s32(0);
    for (int h = 0; h < 2; ++h) {
      const uint8_t* qlb = ql + h * 64;
      const uint8_t* qhb = qh + h * 32;
      const int8_t* scb = sc + h * 8;
      const int8_t* yb = yqs + h * 128;
      for (int lv = 0; lv < 2; ++lv) {
        const uint8x16_t ql0 = vld1q_u8(qlb + lv * 16);
        const uint8x16_t ql1 = vld1q_u8(qlb + 32 + lv * 16);
        const uint8x16_t qhv = vld1q_u8(qhb + lv * 16);
        const uint8x16_t q1u = vorrq_u8(vandq_u8(ql0, m0f),
                                        vshlq_n_u8(vandq_u8(qhv, m3), 4));
        const uint8x16_t q2u = vorrq_u8(
            vandq_u8(ql1, m0f),
            vshlq_n_u8(vandq_u8(vshrq_n_u8(qhv, 2), m3), 4));
        const uint8x16_t q3u = vorrq_u8(
            vshrq_n_u8(ql0, 4),
            vshlq_n_u8(vandq_u8(vshrq_n_u8(qhv, 4), m3), 4));
        const uint8x16_t q4u = vorrq_u8(
            vshrq_n_u8(ql1, 4),
            vshlq_n_u8(vandq_u8(vshrq_n_u8(qhv, 6), m3), 4));
        const int8x16_t q1 = vreinterpretq_s8_u8(vsubq_u8(q1u, b32));
        const int8x16_t q2 = vreinterpretq_s8_u8(vsubq_u8(q2u, b32));
        const int8x16_t q3 = vreinterpretq_s8_u8(vsubq_u8(q3u, b32));
        const int8x16_t q4 = vreinterpretq_s8_u8(vsubq_u8(q4u, b32));
        const int32x4_t d1 =
            vdotq_s32(vdupq_n_s32(0), q1,
                      vld1q_s8(yb + lv * 16));
        const int32x4_t d2 =
            vdotq_s32(vdupq_n_s32(0), q2,
                      vld1q_s8(yb + 32 + lv * 16));
        const int32x4_t d3 =
            vdotq_s32(vdupq_n_s32(0), q3,
                      vld1q_s8(yb + 64 + lv * 16));
        const int32x4_t d4 =
            vdotq_s32(vdupq_n_s32(0), q4,
                      vld1q_s8(yb + 96 + lv * 16));
        accv = vmlaq_s32(accv, d1, vdupq_n_s32(scb[lv]));
        accv = vmlaq_s32(accv, d2, vdupq_n_s32(scb[2 + lv]));
        accv = vmlaq_s32(accv, d3, vdupq_n_s32(scb[4 + lv]));
        accv = vmlaq_s32(accv, d4, vdupq_n_s32(scb[6 + lv]));
      }
    }
    sumf += (dw * y[i].d) * static_cast<float>(vaddvq_s32(accv));
  }
  return sumf;
}

static inline void unpack_scales_k4(const uint8_t* q, uint8_t sc[8], uint8_t mn[8]) {
  for (int j = 0; j < 4; ++j) {
    sc[j] = q[j] & 63;
    mn[j] = q[j + 4] & 63;
    sc[j + 4] = static_cast<uint8_t>((q[j + 8] & 0xF) | ((q[j] >> 6) << 4));
    mn[j + 4] = static_cast<uint8_t>((q[j + 8] >> 4) | ((q[j + 4] >> 6) << 4));
  }
}

static inline void dot_q4_k_q8_k_arm_x2(const uint8_t* x0, const uint8_t* x1,
                                        const Q8KBlock* y, uint64_t n,
                                        float* o0, float* o1) {
  float sumf0 = 0.0f, sumf1 = 0.0f;
  const uint8x16_t m0f = vdupq_n_u8(0x0f);
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk0 = x0 + i * 144;
    const uint8_t* blk1 = x1 + i * 144;
    const float dw0 = half_to_float(read_le16(blk0));
    const float dminw0 = half_to_float(read_le16(blk0 + 2));
    const float dw1 = half_to_float(read_le16(blk1));
    const float dminw1 = half_to_float(read_le16(blk1 + 2));
    uint8_t sc0[8], mn0[8], sc1[8], mn1[8];
    unpack_scales_k4(blk0 + 4, sc0, mn0);
    unpack_scales_k4(blk1 + 4, sc1, mn1);
    int sumi0 = 0, sumi1 = 0;
    for (int j = 0; j < 8; ++j) {
      const int bs = static_cast<int>(y[i].bsums[2 * j]) +
                     static_cast<int>(y[i].bsums[2 * j + 1]);
      sumi0 += bs * static_cast<int>(mn0[j]);
      sumi1 += bs * static_cast<int>(mn1[j]);
    }
    const uint8_t* q0 = blk0 + 16;
    const uint8_t* q1 = blk1 + 16;
    const uint8_t* yq = reinterpret_cast<const uint8_t*>(y[i].qs);
    int32x4_t acc0a = vdupq_n_s32(0), acc0b = vdupq_n_s32(0);
    int32x4_t acc1a = vdupq_n_s32(0), acc1b = vdupq_n_s32(0);
    for (int j = 0; j < 4; ++j) {
      const uint8x16_t yv0 = vld1q_u8(yq + j * 64);
      const uint8x16_t yv1 = vld1q_u8(yq + j * 64 + 16);
      const uint8x16_t yv2 = vld1q_u8(yq + j * 64 + 32);
      const uint8x16_t yv3 = vld1q_u8(yq + j * 64 + 48);
      const uint8x16_t a0 = vld1q_u8(q0 + j * 32);
      const uint8x16_t a1 = vld1q_u8(q0 + j * 32 + 16);
      const uint8x16_t b0 = vld1q_u8(q1 + j * 32);
      const uint8x16_t b1 = vld1q_u8(q1 + j * 32 + 16);
      const int8x16_t alo0 = vreinterpretq_s8_u8(vandq_u8(a0, m0f));
      const int8x16_t alo1 = vreinterpretq_s8_u8(vandq_u8(a1, m0f));
      const int8x16_t ahi0 = vreinterpretq_s8_u8(vshrq_n_u8(a0, 4));
      const int8x16_t ahi1 = vreinterpretq_s8_u8(vshrq_n_u8(a1, 4));
      const int8x16_t blo0 = vreinterpretq_s8_u8(vandq_u8(b0, m0f));
      const int8x16_t blo1 = vreinterpretq_s8_u8(vandq_u8(b1, m0f));
      const int8x16_t bhi0 = vreinterpretq_s8_u8(vshrq_n_u8(b0, 4));
      const int8x16_t bhi1 = vreinterpretq_s8_u8(vshrq_n_u8(b1, 4));
      const int8x16_t y0s = vreinterpretq_s8_u8(yv0);
      const int8x16_t y1s = vreinterpretq_s8_u8(yv1);
      const int8x16_t y2s = vreinterpretq_s8_u8(yv2);
      const int8x16_t y3s = vreinterpretq_s8_u8(yv3);
      const int32x4_t av = vdupq_n_s32(sc0[2 * j]);
      const int32x4_t bv = vdupq_n_s32(sc0[2 * j + 1]);
      const int32x4_t cv = vdupq_n_s32(sc1[2 * j]);
      const int32x4_t dv = vdupq_n_s32(sc1[2 * j + 1]);
      acc0a = vmlaq_s32(acc0a,
          vdot_pair(vdupq_n_s32(0), alo0, y0s, alo1, y1s), av);
      acc0b = vmlaq_s32(acc0b,
          vdot_pair(vdupq_n_s32(0), ahi0, y2s, ahi1, y3s), bv);
      acc1a = vmlaq_s32(acc1a,
          vdot_pair(vdupq_n_s32(0), blo0, y0s, blo1, y1s), cv);
      acc1b = vmlaq_s32(acc1b,
          vdot_pair(vdupq_n_s32(0), bhi0, y2s, bhi1, y3s), dv);
    }
    const float d0 = dw0 * y[i].d;
    const float d1 = dw1 * y[i].d;
    const int32x4_t a0v = vaddq_s32(acc0a, acc0b);
    const int32x4_t a1v = vaddq_s32(acc1a, acc1b);
    sumf0 += d0 * static_cast<float>(vaddvq_s32(a0v)) -
             (dminw0 * y[i].d) * static_cast<float>(sumi0);
    sumf1 += d1 * static_cast<float>(vaddvq_s32(a1v)) -
             (dminw1 * y[i].d) * static_cast<float>(sumi1);
  }
  *o0 = sumf0;
  *o1 = sumf1;
}

static inline float h2f_hw(uint16_t h) {
#if defined(__aarch64__)
  float f;
  __asm__("fcvt %s0, %h1" : "=w"(f) : "w"(h));
  return f;
#else
  return half_to_float(h);
#endif
}

static inline __attribute__((always_inline)) float dot_q4_k_q8_k_arm_opt(
    const uint8_t* x, const Q8KBlock* y, uint64_t n) {
  float sumf = 0.0f;
  const uint8x16_t m0f = vdupq_n_u8(0x0f);
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 144;
    const float dw = h2f_hw(read_le16(blk));
    const float dminw = h2f_hw(read_le16(blk + 2));
    uint32_t a, b, c;
    __builtin_memcpy(&a, blk + 4, 4);
    __builtin_memcpy(&b, blk + 8, 4);
    __builtin_memcpy(&c, blk + 12, 4);
    const uint32_t sc_lo4 = a & 0x3f3f3f3fu;
    const uint32_t mn_lo4 = b & 0x3f3f3f3fu;
    const uint32_t sc_hi4 = (c & 0x0f0f0f0fu) | (((a >> 6) & 0x03030303u) << 4);
    const uint32_t mn_hi4 = ((c >> 4) & 0x0f0f0f0fu) | (((b >> 6) & 0x03030303u) << 4);
    const int16x8_t b0 = vld1q_s16(reinterpret_cast<const int16_t*>(&y[i].bsums[0]));
    const int16x8_t b1 = vld1q_s16(reinterpret_cast<const int16_t*>(&y[i].bsums[8]));
    const int16x8_t bp = vpaddq_s16(b0, b1);
    const uint64_t mn64 = (uint64_t)mn_lo4 | ((uint64_t)mn_hi4 << 32);
    const int16x8_t mn16 = vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(mn64)));
    const int32x4_t s0 = vmull_s16(vget_low_s16(bp), vget_low_s16(mn16));
    const int32x4_t s1 = vmull_s16(vget_high_s16(bp), vget_high_s16(mn16));
    const int sumi = vaddvq_s32(vaddq_s32(s0, s1));
    const uint8_t* q = blk + 16;
    const uint8_t* yq = reinterpret_cast<const uint8_t*>(y[i].qs);
    int32x4_t acc0 = vdupq_n_s32(0), acc1 = vdupq_n_s32(0);
#pragma GCC unroll 4
    for (int j = 0; j < 4; ++j) {
      const uint32_t scw = (j < 2) ? (sc_lo4 >> (16 * j)) : (sc_hi4 >> (16 * (j - 2)));
      const int sce = (int)(scw & 0xffu), sco = (int)((scw >> 8) & 0xffu);
      const uint8x16x4_t yv = vld1q_u8_x4(yq + j * 64);
      const uint8x16x2_t qv = vld1q_u8_x2(q + j * 32);
      const uint8x16_t yv0 = yv.val[0], yv1 = yv.val[1];
      const uint8x16_t yv2 = yv.val[2], yv3 = yv.val[3];
      const uint8x16_t q0v = qv.val[0], q1v = qv.val[1];
      const int8x16_t lo0 = vreinterpretq_s8_u8(vandq_u8(q0v, m0f));
      const int8x16_t lo1 = vreinterpretq_s8_u8(vandq_u8(q1v, m0f));
      const int8x16_t hi0 = vreinterpretq_s8_u8(vshrq_n_u8(q0v, 4));
      const int8x16_t hi1 = vreinterpretq_s8_u8(vshrq_n_u8(q1v, 4));
      const int8x16_t y0s = vreinterpretq_s8_u8(yv0);
      const int8x16_t y1s = vreinterpretq_s8_u8(yv1);
      const int8x16_t y2s = vreinterpretq_s8_u8(yv2);
      const int8x16_t y3s = vreinterpretq_s8_u8(yv3);
      acc0 = vmlaq_n_s32(acc0,
          vdot_pair(vdupq_n_s32(0), lo0, y0s, lo1, y1s), sce);
      acc1 = vmlaq_n_s32(acc1,
          vdot_pair(vdupq_n_s32(0), hi0, y2s, hi1, y3s), sco);
    }
    const int32x4_t acc = vaddq_s32(acc0, acc1);
    const float d = dw * y[i].d;
    sumf += d * static_cast<float>(vaddvq_s32(acc)) -
            (dminw * y[i].d) * static_cast<float>(sumi);
  }
  return sumf;
}

static inline __attribute__((always_inline)) float dot_q5_k_q8_k_arm_opt(
    const uint8_t* x, const Q8KBlock* y, uint64_t n) {
  float sumf = 0.0f;
  const uint8x16_t m0f = vdupq_n_u8(0x0f);
  const uint8x16_t b10 = vdupq_n_u8(0x10);
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 176;
    const float dw = h2f_hw(read_le16(blk));
    const float dminw = h2f_hw(read_le16(blk + 2));
    uint32_t a, b, c;
    __builtin_memcpy(&a, blk + 4, 4);
    __builtin_memcpy(&b, blk + 8, 4);
    __builtin_memcpy(&c, blk + 12, 4);
    const uint32_t sc_lo4 = a & 0x3f3f3f3fu;
    const uint32_t mn_lo4 = b & 0x3f3f3f3fu;
    const uint32_t sc_hi4 = (c & 0x0f0f0f0fu) | (((a >> 6) & 0x03030303u) << 4);
    const uint32_t mn_hi4 = ((c >> 4) & 0x0f0f0f0fu) | (((b >> 6) & 0x03030303u) << 4);
    const int16x8_t bs0 = vld1q_s16(reinterpret_cast<const int16_t*>(&y[i].bsums[0]));
    const int16x8_t bs1 = vld1q_s16(reinterpret_cast<const int16_t*>(&y[i].bsums[8]));
    const int16x8_t bp = vpaddq_s16(bs0, bs1);
    const uint64_t mn64 = (uint64_t)mn_lo4 | ((uint64_t)mn_hi4 << 32);
    const int16x8_t mn16 = vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(mn64)));
    const int sumi = vaddvq_s32(vaddq_s32(
        vmull_s16(vget_low_s16(bp), vget_low_s16(mn16)),
        vmull_s16(vget_high_s16(bp), vget_high_s16(mn16))));
    const uint8_t* qh = blk + 16;
    const uint8_t* ql = blk + 48;
    const uint8_t* yq = reinterpret_cast<const uint8_t*>(y[i].qs);
    const uint8x16_t qh0 = vld1q_u8(qh);
    const uint8x16_t qh1 = vld1q_u8(qh + 16);
    int32x4_t acc0 = vdupq_n_s32(0), acc1 = vdupq_n_s32(0);
#pragma GCC unroll 4
    for (int j = 0; j < 4; ++j) {
      const uint32_t scw = (j < 2) ? (sc_lo4 >> (16 * j))
                                   : (sc_hi4 >> (16 * (j - 2)));
      const int sce = (int)(scw & 0xffu);
      const int sco = (int)((scw >> 8) & 0xffu);
      const uint8x16_t ql0 = vld1q_u8(ql + j * 32);
      const uint8x16_t ql1 = vld1q_u8(ql + j * 32 + 16);
      const uint8x16_t bitlo = vdupq_n_u8(static_cast<uint8_t>(1u << (2 * j)));
      const uint8x16_t bithi = vdupq_n_u8(static_cast<uint8_t>(1u << (2 * j + 1)));
      const uint8_t* yb = yq + j * 64;
      const uint8x16_t ml0 = vceqq_u8(vandq_u8(qh0, bitlo), bitlo);
      const uint8x16_t ml1 = vceqq_u8(vandq_u8(qh1, bitlo), bitlo);
      const uint8x16_t wl0 = vorrq_u8(vandq_u8(ql0, m0f), vandq_u8(ml0, b10));
      const uint8x16_t wl1 = vorrq_u8(vandq_u8(ql1, m0f), vandq_u8(ml1, b10));
      int32x4_t dl = vdotq_s32(vdupq_n_s32(0), vreinterpretq_s8_u8(wl0),
                               vreinterpretq_s8_u8(vld1q_u8(yb)));
      dl = vdotq_s32(dl, vreinterpretq_s8_u8(wl1),
                     vreinterpretq_s8_u8(vld1q_u8(yb + 16)));
      acc0 = vmlaq_n_s32(acc0, dl, sce);
      const uint8x16_t mh0 = vceqq_u8(vandq_u8(qh0, bithi), bithi);
      const uint8x16_t mh1 = vceqq_u8(vandq_u8(qh1, bithi), bithi);
      const uint8x16_t wh0 = vorrq_u8(vshrq_n_u8(ql0, 4), vandq_u8(mh0, b10));
      const uint8x16_t wh1 = vorrq_u8(vshrq_n_u8(ql1, 4), vandq_u8(mh1, b10));
      int32x4_t dh = vdotq_s32(vdupq_n_s32(0), vreinterpretq_s8_u8(wh0),
                               vreinterpretq_s8_u8(vld1q_u8(yb + 32)));
      dh = vdotq_s32(dh, vreinterpretq_s8_u8(wh1),
                     vreinterpretq_s8_u8(vld1q_u8(yb + 48)));
      acc1 = vmlaq_n_s32(acc1, dh, sco);
    }
    const float d = dw * y[i].d;
    sumf += d * static_cast<float>(vaddvq_s32(vaddq_s32(acc0, acc1))) -
            (dminw * y[i].d) * static_cast<float>(sumi);
  }
  return sumf;
}

static inline __attribute__((always_inline)) float dot_iq4_xs_q8_k_arm_opt(
    const uint8_t* x, const Q8KBlock* y, uint64_t n) {
  float sumf = 0.0f;
  const uint8x16_t m0f = vdupq_n_u8(0x0f);
  const int8x16_t lut = vld1q_s8(kIq4Nl);
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk = x + i * 136;
    const float dw = h2f_hw(read_le16(blk));
    const uint16_t sh = read_le16(blk + 2);
    const uint8_t* sl = blk + 4;
    const uint8_t* qs = blk + 8;
    const uint8_t* yq = reinterpret_cast<const uint8_t*>(y[i].qs);
    int ls[8];
    for (int ib = 0; ib < 8; ++ib) {
      ls[ib] = static_cast<int>(
          ((sl[ib >> 1] >> (4 * (ib & 1))) & 0xf) |
          (((sh >> (2 * ib)) & 3) << 4)) - 32;
    }
    int32x4_t acc0 = vdupq_n_s32(0), acc1 = vdupq_n_s32(0);
#pragma GCC unroll 8
    for (int ib = 0; ib < 8; ++ib) {
      const uint8x16_t q = vld1q_u8(qs + 16 * ib);
      const int8x16_t wl = vqtbl1q_s8(lut, vandq_u8(q, m0f));
      const int8x16_t wh = vqtbl1q_s8(lut, vshrq_n_u8(q, 4));
      const int8x16_t yl = vreinterpretq_s8_u8(vld1q_u8(yq + 32 * ib));
      const int8x16_t yh = vreinterpretq_s8_u8(vld1q_u8(yq + 32 * ib + 16));
      int32x4_t d = vdotq_s32(vdupq_n_s32(0), wl, yl);
      d = vdotq_s32(d, wh, yh);
      if (ib & 1) acc1 = vmlaq_n_s32(acc1, d, ls[ib]);
      else acc0 = vmlaq_n_s32(acc0, d, ls[ib]);
    }
    sumf += (dw * y[i].d) *
            static_cast<float>(vaddvq_s32(vaddq_s32(acc0, acc1)));
  }
  return sumf;
}

static inline __attribute__((always_inline)) float dot_q8_0_q8_0_arm_opt(
    const uint8_t* x, const Q8_0Block* y, uint64_t n) {
  float32x4_t acc0 = vdupq_n_f32(0.0f);
  float32x4_t acc1 = vdupq_n_f32(0.0f);
  const uint64_t nb = n / 32;
  uint64_t ib = 0;
  for (; ib + 2 <= nb; ib += 2) {
    const uint8_t* b0 = x + ib * 34;
    const uint8_t* b1 = b0 + 34;
    const float dw0 = h2f_hw(read_le16(b0));
    const float dw1 = h2f_hw(read_le16(b1));
    const int8x16_t w00 = vreinterpretq_s8_u8(vld1q_u8(b0 + 2));
    const int8x16_t w01 = vreinterpretq_s8_u8(vld1q_u8(b0 + 18));
    const int8x16_t w10 = vreinterpretq_s8_u8(vld1q_u8(b1 + 2));
    const int8x16_t w11 = vreinterpretq_s8_u8(vld1q_u8(b1 + 18));
    int32x4_t d0 = vdotq_s32(vdupq_n_s32(0), w00, vld1q_s8(y[ib].qs));
    d0 = vdotq_s32(d0, w01, vld1q_s8(y[ib].qs + 16));
    int32x4_t d1 = vdotq_s32(vdupq_n_s32(0), w10, vld1q_s8(y[ib + 1].qs));
    d1 = vdotq_s32(d1, w11, vld1q_s8(y[ib + 1].qs + 16));
    acc0 = vmlaq_n_f32(acc0, vcvtq_f32_s32(d0), dw0 * y[ib].d);
    acc1 = vmlaq_n_f32(acc1, vcvtq_f32_s32(d1), dw1 * y[ib + 1].d);
  }
  if (ib < nb) {
    const uint8_t* b0 = x + ib * 34;
    const float dw0 = h2f_hw(read_le16(b0));
    const int8x16_t w00 = vreinterpretq_s8_u8(vld1q_u8(b0 + 2));
    const int8x16_t w01 = vreinterpretq_s8_u8(vld1q_u8(b0 + 18));
    int32x4_t d0 = vdotq_s32(vdupq_n_s32(0), w00, vld1q_s8(y[ib].qs));
    d0 = vdotq_s32(d0, w01, vld1q_s8(y[ib].qs + 16));
    acc0 = vmlaq_n_f32(acc0, vcvtq_f32_s32(d0), dw0 * y[ib].d);
  }
  return vaddvq_f32(vaddq_f32(acc0, acc1));
}

static inline void unpack_q6_group16(uint8x16_t ql0, uint8x16_t ql1,
                                     uint8x16_t qhv, uint8x16_t m30,
                                     uint8x16_t m0f, uint8x16_t b32,
                                     int8x16_t* q1, int8x16_t* q2,
                                     int8x16_t* q3, int8x16_t* q4) {
  const uint8x16_t lo1 = vandq_u8(ql0, m0f);
  const uint8x16_t lo2 = vandq_u8(ql1, m0f);
  const uint8x16_t lo3 = vshrq_n_u8(ql0, 4);
  const uint8x16_t lo4 = vshrq_n_u8(ql1, 4);
  const uint8x16_t h1 = vandq_u8(vshlq_n_u8(qhv, 4), m30);
  const uint8x16_t h2 = vandq_u8(vshlq_n_u8(qhv, 2), m30);
  const uint8x16_t h3 = vandq_u8(qhv, m30);
  const uint8x16_t h4 = vandq_u8(vshrq_n_u8(qhv, 2), m30);
  *q1 = vreinterpretq_s8_u8(vsubq_u8(vorrq_u8(lo1, h1), b32));
  *q2 = vreinterpretq_s8_u8(vsubq_u8(vorrq_u8(lo2, h2), b32));
  *q3 = vreinterpretq_s8_u8(vsubq_u8(vorrq_u8(lo3, h3), b32));
  *q4 = vreinterpretq_s8_u8(vsubq_u8(vorrq_u8(lo4, h4), b32));
}

static inline __attribute__((always_inline)) void dot_q6_k_q8_k_arm_x2(
    const uint8_t* x0, const uint8_t* x1, const Q8KBlock* y, uint64_t n,
    float* o0, float* o1) {
  float sumf0 = 0.0f, sumf1 = 0.0f;
  const uint8x16_t m0f = vdupq_n_u8(0x0f);
  const uint8x16_t m30 = vdupq_n_u8(0x30);
  const uint8x16_t b32 = vdupq_n_u8(32);
  for (uint64_t i = 0; i < n / 256; ++i) {
    const uint8_t* blk0 = x0 + i * 210;
    const uint8_t* blk1 = x1 + i * 210;
    const float dw0 = h2f_hw(read_le16(blk0 + 208));
    const float dw1 = h2f_hw(read_le16(blk1 + 208));
    const int8_t* sc0 = reinterpret_cast<const int8_t*>(blk0 + 192);
    const int8_t* sc1 = reinterpret_cast<const int8_t*>(blk1 + 192);
    const int8_t* yqs = y[i].qs;
    int32x4_t a0 = vdupq_n_s32(0), a1 = vdupq_n_s32(0);
    int32x4_t a2 = vdupq_n_s32(0), a3 = vdupq_n_s32(0);
    int32x4_t b0 = vdupq_n_s32(0), b1 = vdupq_n_s32(0);
    int32x4_t b2 = vdupq_n_s32(0), b3 = vdupq_n_s32(0);
    for (int h = 0; h < 2; ++h) {
      const uint8_t* ql0b = blk0 + h * 64;
      const uint8_t* qh0b = blk0 + 128 + h * 32;
      const uint8_t* ql1b = blk1 + h * 64;
      const uint8_t* qh1b = blk1 + 128 + h * 32;
      const int8_t* sc0b = sc0 + h * 8;
      const int8_t* sc1b = sc1 + h * 8;
      const int8_t* yb = yqs + h * 128;
      for (int lv = 0; lv < 2; ++lv) {
        const int8x16_t y0 = vld1q_s8(yb + lv * 16);
        const int8x16_t y1 = vld1q_s8(yb + 32 + lv * 16);
        const int8x16_t y2 = vld1q_s8(yb + 64 + lv * 16);
        const int8x16_t y3 = vld1q_s8(yb + 96 + lv * 16);
        int8x16_t qa1, qa2, qa3, qa4, qb1, qb2, qb3, qb4;
        unpack_q6_group16(vld1q_u8(ql0b + lv * 16),
                          vld1q_u8(ql0b + 32 + lv * 16),
                          vld1q_u8(qh0b + lv * 16), m30, m0f, b32,
                          &qa1, &qa2, &qa3, &qa4);
        unpack_q6_group16(vld1q_u8(ql1b + lv * 16),
                          vld1q_u8(ql1b + 32 + lv * 16),
                          vld1q_u8(qh1b + lv * 16), m30, m0f, b32,
                          &qb1, &qb2, &qb3, &qb4);
        a0 = vmlaq_s32(a0, vdotq_s32(vdupq_n_s32(0), qa1, y0),
                       vdupq_n_s32(sc0b[lv]));
        a1 = vmlaq_s32(a1, vdotq_s32(vdupq_n_s32(0), qa2, y1),
                       vdupq_n_s32(sc0b[2 + lv]));
        a2 = vmlaq_s32(a2, vdotq_s32(vdupq_n_s32(0), qa3, y2),
                       vdupq_n_s32(sc0b[4 + lv]));
        a3 = vmlaq_s32(a3, vdotq_s32(vdupq_n_s32(0), qa4, y3),
                       vdupq_n_s32(sc0b[6 + lv]));
        b0 = vmlaq_s32(b0, vdotq_s32(vdupq_n_s32(0), qb1, y0),
                       vdupq_n_s32(sc1b[lv]));
        b1 = vmlaq_s32(b1, vdotq_s32(vdupq_n_s32(0), qb2, y1),
                       vdupq_n_s32(sc1b[2 + lv]));
        b2 = vmlaq_s32(b2, vdotq_s32(vdupq_n_s32(0), qb3, y2),
                       vdupq_n_s32(sc1b[4 + lv]));
        b3 = vmlaq_s32(b3, vdotq_s32(vdupq_n_s32(0), qb4, y3),
                       vdupq_n_s32(sc1b[6 + lv]));
      }
    }
    const int32x4_t av = vaddq_s32(vaddq_s32(a0, a1), vaddq_s32(a2, a3));
    const int32x4_t bv = vaddq_s32(vaddq_s32(b0, b1), vaddq_s32(b2, b3));
    sumf0 += (dw0 * y[i].d) * static_cast<float>(vaddvq_s32(av));
    sumf1 += (dw1 * y[i].d) * static_cast<float>(vaddvq_s32(bv));
  }
  *o0 = sumf0;
  *o1 = sumf1;
}

struct Q8KMatvecJob {
  GGMLType type;
  const uint8_t* w;
  const Q8KBlock* xq;
  float* y;
  uint64_t rows;
  uint64_t cols;
  uint64_t row_bytes;
  uint32_t n_tokens;
  RowCursor* cur = nullptr;
};

static void q8k_matvec_rows(void* vp, int tid, int nthreads) {
  Q8KMatvecJob* j = static_cast<Q8KMatvecJob*>(vp);
  (void)tid; (void)nthreads;
  const uint64_t nb = j->cols / 256;
  if (j->type == GGMLType::Q4_K) {
    uint64_t r0, r1;
    while (next_q4_rows(j->cur, j->rows, j->cols, &r0, &r1)) {
      for (uint64_t r = r0; r < r1; ++r) {
        const uint8_t* row = j->w + r * j->row_bytes;
        for (uint32_t t = 0; t < j->n_tokens; ++t) {
          const Q8KBlock* xq = j->xq + static_cast<uint64_t>(t) * nb;
          j->y[static_cast<uint64_t>(t) * j->rows + r] =
              dot_q4_k_q8_k_arm_opt(row, xq, j->cols);
        }
      }
    }
    return;
  }
  if (j->type == GGMLType::Q5_K || j->type == GGMLType::IQ4_XS) {
    uint64_t r0, r1;
    while (next_row_range(j->cur, j->rows, &r0, &r1)) {
      for (uint64_t r = r0; r < r1; ++r) {
        const uint8_t* row = j->w + r * j->row_bytes;
        for (uint32_t t = 0; t < j->n_tokens; ++t) {
          const Q8KBlock* xq = j->xq + static_cast<uint64_t>(t) * nb;
          float v;
          if (j->type == GGMLType::Q5_K)
            v = dot_q5_k_q8_k_arm_opt(row, xq, j->cols);
          else
            v = dot_iq4_xs_q8_k_arm_opt(row, xq, j->cols);
          j->y[static_cast<uint64_t>(t) * j->rows + r] = v;
        }
      }
    }
    return;
  }
  const uint64_t pairs = (j->rows + 1) / 2;
  uint64_t p0, p1;
  while (next_row_range(j->cur, pairs, &p0, &p1)) {
    for (uint64_t p = p0; p < p1; ++p) {
      const uint64_t r = p * 2;
      const uint8_t* row0 = j->w + r * j->row_bytes;
      const bool has1 = (r + 1 < j->rows);
      const uint8_t* row1 = has1 ? row0 + j->row_bytes : row0;
      for (uint32_t t = 0; t < j->n_tokens; ++t) {
        const Q8KBlock* xq = j->xq + static_cast<uint64_t>(t) * nb;
        float o0, o1;
        dot_q6_k_q8_k_arm_x2(row0, row1, xq, j->cols, &o0, &o1);
        float* dst = j->y + static_cast<uint64_t>(t) * j->rows + r;
        dst[0] = o0;
        if (has1) dst[1] = o1;
      }
    }
  }
}

struct Q8MatvecJob {
  const uint8_t* w;
  const Q8_0Block* xq;
  float* y;
  uint64_t rows;
  uint64_t cols;
  uint64_t row_bytes;
  uint32_t n_tokens;
  RowCursor* cur = nullptr;
};

static void q8_matvec_rows(void* vp, int tid, int nthreads) {
  Q8MatvecJob* j = static_cast<Q8MatvecJob*>(vp);
  (void)tid; (void)nthreads;
  const uint64_t nb = j->cols / 32;
  uint64_t r0, r1;
  while (next_row_range(j->cur, j->rows, &r0, &r1)) {
    for (uint64_t r = r0; r < r1; ++r) {
      const uint8_t* row = j->w + r * j->row_bytes;
      for (uint32_t t = 0; t < j->n_tokens; ++t) {
        const Q8_0Block* xq = j->xq + static_cast<uint64_t>(t) * nb;
        j->y[static_cast<uint64_t>(t) * j->rows + r] =
            dot_q8_0_q8_0_arm_opt(row, xq, j->cols);
      }
    }
  }
}

struct ArmFloatMatvecJob {
  GGMLType type;
  const uint8_t* w;
  const float* x;
  float* y;
  uint64_t rows;
  uint64_t cols;
  uint64_t row_bytes;
  uint32_t n_tokens;
  RowCursor* cur = nullptr;
};

static inline float bf16_to_f32_arm(uint16_t h) {
  const uint32_t bits = static_cast<uint32_t>(h) << 16;
  float f;
  __builtin_memcpy(&f, &bits, sizeof(f));
  return f;
}

static void arm_float_matvec_rows(void* vp, int tid, int nthreads) {
  ArmFloatMatvecJob* j = static_cast<ArmFloatMatvecJob*>(vp);
  (void)tid; (void)nthreads;
#if defined(__aarch64__)
  if (j->type == GGMLType::F32) {
    const uint64_t pairs = (j->rows + 1) / 2;
    uint64_t p0, p1;
    while (next_row_range(j->cur, pairs, &p0, &p1)) {
      for (uint64_t p = p0; p < p1; ++p) {
        const uint64_t r = p * 2;
        const bool has1 = r + 1 < j->rows;
        const float* w0 = reinterpret_cast<const float*>(j->w + r * j->row_bytes);
        const float* w1 = has1
            ? reinterpret_cast<const float*>(j->w + (r + 1) * j->row_bytes) : w0;
        for (uint32_t t = 0; t < j->n_tokens; ++t) {
          const float* x = j->x + static_cast<uint64_t>(t) * j->cols;
          float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
          float32x4_t a2 = vdupq_n_f32(0.0f), a3 = vdupq_n_f32(0.0f);
          float32x4_t b0 = a0, b1 = a0, b2 = a0, b3 = a0;
          uint64_t c = 0;
          for (; c + 16 <= j->cols; c += 16) {
            const float32x4_t x0 = vld1q_f32(x + c);
            const float32x4_t x1 = vld1q_f32(x + c + 4);
            const float32x4_t x2 = vld1q_f32(x + c + 8);
            const float32x4_t x3 = vld1q_f32(x + c + 12);
            a0 = vmlaq_f32(a0, vld1q_f32(w0 + c), x0);
            a1 = vmlaq_f32(a1, vld1q_f32(w0 + c + 4), x1);
            a2 = vmlaq_f32(a2, vld1q_f32(w0 + c + 8), x2);
            a3 = vmlaq_f32(a3, vld1q_f32(w0 + c + 12), x3);
            b0 = vmlaq_f32(b0, vld1q_f32(w1 + c), x0);
            b1 = vmlaq_f32(b1, vld1q_f32(w1 + c + 4), x1);
            b2 = vmlaq_f32(b2, vld1q_f32(w1 + c + 8), x2);
            b3 = vmlaq_f32(b3, vld1q_f32(w1 + c + 12), x3);
          }
          float acc0 = vaddvq_f32(vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3)));
          float acc1 = vaddvq_f32(vaddq_f32(vaddq_f32(b0, b1), vaddq_f32(b2, b3)));
          for (; c < j->cols; ++c) {
            acc0 += w0[c] * x[c];
            acc1 += w1[c] * x[c];
          }
          float* dst = j->y + static_cast<uint64_t>(t) * j->rows + r;
          dst[0] = acc0;
          if (has1) dst[1] = acc1;
        }
      }
    }
    return;
  }
#endif
  uint64_t r0, r1;
  while (next_row_range(j->cur, j->rows, &r0, &r1)) {
  for (uint64_t r = r0; r < r1; ++r) {
    const uint8_t* row = j->w + r * j->row_bytes;
    for (uint32_t t = 0; t < j->n_tokens; ++t) {
      const float* x = j->x + static_cast<uint64_t>(t) * j->cols;
      float acc = 0.0f;
#if defined(__aarch64__)
      if (j->type == GGMLType::F32) {
        const float* wf = reinterpret_cast<const float*>(row);
        float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
        float32x4_t a2 = vdupq_n_f32(0.0f), a3 = vdupq_n_f32(0.0f);
        uint64_t c = 0;
        for (; c + 16 <= j->cols; c += 16) {
          a0 = vmlaq_f32(a0, vld1q_f32(wf + c), vld1q_f32(x + c));
          a1 = vmlaq_f32(a1, vld1q_f32(wf + c + 4), vld1q_f32(x + c + 4));
          a2 = vmlaq_f32(a2, vld1q_f32(wf + c + 8), vld1q_f32(x + c + 8));
          a3 = vmlaq_f32(a3, vld1q_f32(wf + c + 12), vld1q_f32(x + c + 12));
        }
        a0 = vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3));
        acc = vaddvq_f32(a0);
        for (; c < j->cols; ++c) acc += wf[c] * x[c];
      } else if (j->type == GGMLType::BF16) {
        const uint16_t* wh = reinterpret_cast<const uint16_t*>(row);
        float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
        uint64_t c = 0;
        for (; c + 8 <= j->cols; c += 8) {
          const uint16x8_t h = vld1q_u16(wh + c);
          const float32x4_t w0 = vreinterpretq_f32_u32(vshlq_n_u32(vmovl_u16(vget_low_u16(h)), 16));
          const float32x4_t w1 = vreinterpretq_f32_u32(vshlq_n_u32(vmovl_u16(vget_high_u16(h)), 16));
          a0 = vmlaq_f32(a0, w0, vld1q_f32(x + c));
          a1 = vmlaq_f32(a1, w1, vld1q_f32(x + c + 4));
        }
        acc = vaddvq_f32(vaddq_f32(a0, a1));
        for (; c < j->cols; ++c) acc += bf16_to_f32_arm(wh[c]) * x[c];
      } else {
        const uint16_t* wh = reinterpret_cast<const uint16_t*>(row);
        float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
        uint64_t c = 0;
        for (; c + 8 <= j->cols; c += 8) {
          const uint16x8_t h = vld1q_u16(wh + c);
          const float32x4_t w0 = vcvt_f32_f16(vreinterpret_f16_u16(vget_low_u16(h)));
          const float32x4_t w1 = vcvt_f32_f16(vreinterpret_f16_u16(vget_high_u16(h)));
          a0 = vmlaq_f32(a0, w0, vld1q_f32(x + c));
          a1 = vmlaq_f32(a1, w1, vld1q_f32(x + c + 4));
        }
        acc = vaddvq_f32(vaddq_f32(a0, a1));
        for (; c < j->cols; ++c) acc += h2f_hw(wh[c]) * x[c];
      }
#else
      if (j->type == GGMLType::F32) {
        const float* wf = reinterpret_cast<const float*>(row);
        for (uint64_t c = 0; c < j->cols; ++c) acc += wf[c] * x[c];
      } else if (j->type == GGMLType::BF16) {
        const uint16_t* wh = reinterpret_cast<const uint16_t*>(row);
        for (uint64_t c = 0; c < j->cols; ++c)
          acc += bf16_to_f32_arm(wh[c]) * x[c];
      } else {
        const uint16_t* wh = reinterpret_cast<const uint16_t*>(row);
        for (uint64_t c = 0; c < j->cols; ++c)
          acc += h2f_hw(wh[c]) * x[c];
      }
#endif
      j->y[static_cast<uint64_t>(t) * j->rows + r] = acc;
    }
  }
  }
}

struct Q4FullJob {
  const uint8_t* w;
  const Q8KBlock* xq;
  float* y;
  uint64_t rows;
  uint64_t cols;
  RowCursor* cur = nullptr;
};

static void q4_full_rows(void* vp, int tid, int nthreads) {
  Q4FullJob* j = static_cast<Q4FullJob*>(vp);
  (void)tid; (void)nthreads;
  const uint64_t nb = j->cols / 256;
  const uint64_t row_bytes = nb * 144;
  uint64_t r0, r1;
  while (next_row_range(j->cur, j->rows, &r0, &r1)) {
    for (uint64_t r = r0; r < r1; ++r)
      j->y[r] = dot_q4_k_q8_k_arm_opt(j->w + r * row_bytes, j->xq, j->cols);
  }
}

struct QkvJob {
  CpuMatvecOp op[3];
  uint64_t row_bytes[3];
  const Q8KBlock* xq;
  uint64_t cols;
  RowCursor* cur = nullptr;
};

static void qkv_rows(void* vp, int tid, int nthreads) {
  QkvJob* j = static_cast<QkvJob*>(vp);
  (void)tid; (void)nthreads;
  for (int i = 0; i < 3; ++i) {
    const CpuMatvecOp& op = j->op[i];
    const uint8_t* w = static_cast<const uint8_t*>(op.w);
    float* y = static_cast<float*>(op.y);
    if (op.type == GGMLType::Q4_K) {
      uint64_t r0, r1;
      while (next_row_range(&j->cur[i], op.rows, &r0, &r1)) {
        for (uint64_t r = r0; r < r1; ++r)
          y[r] = dot_q4_k_q8_k_arm_opt(w + r * j->row_bytes[i], j->xq, j->cols);
      }
    } else {
      const uint64_t pairs = (op.rows + 1) / 2;
      uint64_t p0, p1;
      while (next_row_range(&j->cur[i], pairs, &p0, &p1)) {
        for (uint64_t p = p0; p < p1; ++p) {
          const uint64_t r = p * 2;
          const uint8_t* r0 = w + r * j->row_bytes[i];
          const bool has1 = r + 1 < op.rows;
          const uint8_t* r1 = has1 ? r0 + j->row_bytes[i] : r0;
          float o0, o1;
          dot_q6_k_q8_k_arm_x2(r0, r1, j->xq, j->cols, &o0, &o1);
          y[r] = o0;
          if (has1) y[r + 1] = o1;
        }
      }
    }
  }
}

struct MultiMatvecOp {
  GGMLType type;
  const uint8_t* w;
  float* y;
  uint64_t rows;
  uint64_t row_bytes;
};

struct MultiMatvecJob {
  const Q8KBlock* xq;
  uint64_t cols;
  int nops;
  MultiMatvecOp ops[3];
  RowCursor* cur = nullptr;
};

static void multi_matvec_rows(void* vp, int tid, int nthreads) {
  MultiMatvecJob* j = static_cast<MultiMatvecJob*>(vp);
  (void)tid; (void)nthreads;
  for (int oi = 0; oi < j->nops; ++oi) {
    const MultiMatvecOp& op = j->ops[oi];
    if (op.type == GGMLType::Q4_K) {
      uint64_t r0, r1;
      while (next_q4_rows(&j->cur[oi], op.rows, j->cols, &r0, &r1)) {
        for (uint64_t r = r0; r < r1; ++r)
          op.y[r] = dot_q4_k_q8_k_arm_opt(op.w + r * op.row_bytes, j->xq, j->cols);
      }
    } else if (op.type == GGMLType::Q5_K || op.type == GGMLType::IQ4_XS) {
      uint64_t r0, r1;
      while (next_row_range(&j->cur[oi], op.rows, &r0, &r1)) {
        for (uint64_t r = r0; r < r1; ++r) {
          const uint8_t* row = op.w + r * op.row_bytes;
          op.y[r] = (op.type == GGMLType::Q5_K)
                        ? dot_q5_k_q8_k_arm_opt(row, j->xq, j->cols)
                        : dot_iq4_xs_q8_k_arm_opt(row, j->xq, j->cols);
        }
      }
    } else {
      const uint64_t pairs = (op.rows + 1) / 2;
      uint64_t p0, p1;
      while (next_row_range(&j->cur[oi], pairs, &p0, &p1)) {
        for (uint64_t p = p0; p < p1; ++p) {
          const uint64_t r = p * 2;
          const uint8_t* row0 = op.w + r * op.row_bytes;
          const bool has1 = (r + 1 < op.rows);
          const uint8_t* row1 = has1 ? row0 + op.row_bytes : row0;
          float o0, o1;
          dot_q6_k_q8_k_arm_x2(row0, row1, j->xq, j->cols, &o0, &o1);
          op.y[r] = o0;
          if (has1) op.y[r + 1] = o1;
        }
      }
    }
  }
}

struct Q8MultiMatvecOp {
  const uint8_t* w;
  float* y;
  uint64_t rows;
  uint64_t row_bytes;
};

struct Q8MultiMatvecJob {
  const Q8_0Block* xq;
  uint64_t cols;
  int nops;
  Q8MultiMatvecOp ops[3];
  RowCursor* cur = nullptr;
};

static void q8_multi_matvec_rows(void* vp, int tid, int nthreads) {
  Q8MultiMatvecJob* j = static_cast<Q8MultiMatvecJob*>(vp);
  (void)tid; (void)nthreads;
  for (int oi = 0; oi < j->nops; ++oi) {
    const Q8MultiMatvecOp& op = j->ops[oi];
    uint64_t r0, r1;
    while (next_row_range(&j->cur[oi], op.rows, &r0, &r1)) {
      for (uint64_t r = r0; r < r1; ++r)
        op.y[r] = dot_q8_0_q8_0_arm_opt(op.w + r * op.row_bytes, j->xq, j->cols);
    }
  }
}

static bool matvec_multi_arm(const CpuMatvecOp* ops, int nops,
                             const float* x, uint64_t cols) {
  if (nops <= 0 || nops > 3 || cols == 0 || x == nullptr) return false;
  bool all_q8 = true;
  for (int i = 0; i < nops; ++i) {
    const CpuMatvecOp& src = ops[i];
    if (src.rows == 0 || src.w == nullptr || src.y == nullptr) return false;
    if (src.type == GGMLType::Q8_0) {
      if ((cols % 32) != 0) return false;
    } else if (src.type == GGMLType::Q4_K || src.type == GGMLType::Q5_K ||
               src.type == GGMLType::Q6_K || src.type == GGMLType::IQ4_XS) {
      if ((cols % 256) != 0) return false;
      all_q8 = false;
    } else {
      return false;
    }
  }
  const uint64_t t0 = g_cpu_matvec_profile ? mv_now_ns() : 0;
  if (all_q8) {
    const uint64_t nb = cols / 32;
    const uint64_t row_bytes = nb * 34;
    std::vector<Q8_0Block> xq(static_cast<size_t>(nb));
    quantize_row_q8_0(x, xq.data(), cols);
    const uint64_t t1 = g_cpu_matvec_profile ? mv_now_ns() : 0;
    Q8MultiMatvecJob job{};
    job.xq = xq.data();
    job.cols = cols;
    job.nops = nops;
    for (int i = 0; i < nops; ++i) {
      const CpuMatvecOp& src = ops[i];
      job.ops[i] = Q8MultiMatvecOp{static_cast<const uint8_t*>(src.w),
                                   static_cast<float*>(src.y), src.rows, row_bytes};
    }
    RowCursor cursors[3];
    job.cur = cursors;
    RowPool::get().run(q8_multi_matvec_rows, &job);
    if (g_cpu_matvec_profile) {
      const uint64_t t2 = mv_now_ns();
      g_mv_quant_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
      g_mv_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
      g_mv_calls.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
  }
  const uint64_t nb = cols / 256;
  MultiMatvecJob job{};
  job.cols = cols;
  job.nops = nops;
  for (int i = 0; i < nops; ++i) {
    const CpuMatvecOp& src = ops[i];
    MultiMatvecOp& dst = job.ops[i];
    dst.type = src.type;
    dst.w = static_cast<const uint8_t*>(src.w);
    dst.y = static_cast<float*>(src.y);
    dst.rows = src.rows;
    dst.row_bytes = nb * (src.type == GGMLType::Q4_K ? 144
                          : src.type == GGMLType::Q5_K ? 176
                          : src.type == GGMLType::Q6_K ? 210 : 136);
  }
  std::vector<Q8KBlock> xq(static_cast<size_t>(nb));
  quantize_row_q8_k(x, xq.data(), cols);
  const uint64_t t1 = g_cpu_matvec_profile ? mv_now_ns() : 0;
  job.xq = xq.data();
  RowCursor cursors[3];
  job.cur = cursors;
  RowPool::get().run(multi_matvec_rows, &job);
  if (g_cpu_matvec_profile) {
    const uint64_t t2 = mv_now_ns();
    g_mv_quant_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
    g_mv_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
    g_mv_calls.fetch_add(1, std::memory_order_relaxed);
  }
  return true;
}

static bool matvec_quant_arm(GGMLType type, const void* w, const float* xs, float* y,
                             uint64_t rows, uint64_t cols, uint32_t n_tokens) {
  if (rows == 0 || n_tokens == 0) return false;
  const uint64_t t0 = g_cpu_matvec_profile ? mv_now_ns() : 0;
  if (type == GGMLType::F32 || type == GGMLType::F16 || type == GGMLType::BF16) {
    const uint64_t elem = (type == GGMLType::F32) ? 4 : 2;
    if ((type != GGMLType::F32 && (cols % 2) != 0)) return false;
    const uint64_t row_bytes = cols * elem;
    if (rows == 1 && n_tokens == 1) {
      const float* wf = static_cast<const float*>(w);
      if (type == GGMLType::F32 && wf != nullptr) {
        float acc = 0.0f;
#if defined(__aarch64__)
        float32x4_t a0 = vdupq_n_f32(0.0f), a1 = vdupq_n_f32(0.0f);
        float32x4_t a2 = vdupq_n_f32(0.0f), a3 = vdupq_n_f32(0.0f);
        uint64_t c = 0;
        for (; c + 16 <= cols; c += 16) {
          a0 = vmlaq_f32(a0, vld1q_f32(wf + c), vld1q_f32(xs + c));
          a1 = vmlaq_f32(a1, vld1q_f32(wf + c + 4), vld1q_f32(xs + c + 4));
          a2 = vmlaq_f32(a2, vld1q_f32(wf + c + 8), vld1q_f32(xs + c + 8));
          a3 = vmlaq_f32(a3, vld1q_f32(wf + c + 12), vld1q_f32(xs + c + 12));
        }
        acc = vaddvq_f32(vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3)));
        for (; c < cols; ++c) acc += wf[c] * xs[c];
#else
        for (uint64_t c = 0; c < cols; ++c) acc += wf[c] * xs[c];
#endif
        y[0] = acc;
        if (g_cpu_matvec_profile) {
          const uint64_t t2 = mv_now_ns();
          g_mv_ns.fetch_add(t2 - t0, std::memory_order_relaxed);
          g_mv_calls.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
      }
    }
    ArmFloatMatvecJob job{type, static_cast<const uint8_t*>(w), xs, y, rows, cols,
                          row_bytes, n_tokens};
    RowCursor cursor;
    job.cur = &cursor;
    RowPool::get().run(arm_float_matvec_rows, &job);
    if (g_cpu_matvec_profile) {
      const uint64_t t2 = mv_now_ns();
      g_mv_ns.fetch_add(t2 - t0, std::memory_order_relaxed);
      g_mv_calls.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
  }
  if (type == GGMLType::Q8_0) {
    if ((cols % 32) != 0) return false;
    const uint64_t nb = cols / 32;
    const uint64_t row_bytes = nb * 34;
    std::vector<Q8_0Block> xq(static_cast<size_t>(n_tokens * nb));
    for (uint32_t t = 0; t < n_tokens; ++t)
      quantize_row_q8_0(xs + static_cast<uint64_t>(t) * cols,
                        xq.data() + static_cast<uint64_t>(t) * nb, cols);
    const uint64_t t1 = g_cpu_matvec_profile ? mv_now_ns() : 0;
    Q8MatvecJob job{static_cast<const uint8_t*>(w), xq.data(), y, rows, cols,
                    row_bytes, n_tokens};
    RowCursor cursor;
    job.cur = &cursor;
    RowPool::get().run(q8_matvec_rows, &job);
    if (g_cpu_matvec_profile) {
      const uint64_t t2 = mv_now_ns();
      g_mv_quant_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
      g_mv_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
      g_mv_calls.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
  }
  if (type != GGMLType::Q4_K && type != GGMLType::Q6_K &&
      type != GGMLType::Q5_K && type != GGMLType::IQ4_XS)
    return false;
  if ((cols % 256) != 0) return false;
  const uint64_t nb = cols / 256;
  const uint64_t row_bytes =
      nb * (type == GGMLType::Q4_K ? 144 : type == GGMLType::Q6_K ? 210
          : type == GGMLType::Q5_K ? 176 : 136);
  std::vector<Q8KBlock> xq(static_cast<size_t>(n_tokens * nb));
  for (uint32_t t = 0; t < n_tokens; ++t)
    quantize_row_q8_k(xs + static_cast<uint64_t>(t) * cols,
                      xq.data() + static_cast<uint64_t>(t) * nb, cols);
  const uint64_t t1 = g_cpu_matvec_profile ? mv_now_ns() : 0;
  Q8KMatvecJob job{type, static_cast<const uint8_t*>(w), xq.data(), y, rows, cols,
                   row_bytes, n_tokens};
  RowCursor cursor;
  job.cur = &cursor;
  RowPool::get().run(q8k_matvec_rows, &job);
  if (g_cpu_matvec_profile) {
    const uint64_t t2 = mv_now_ns();
    g_mv_quant_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
    g_mv_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
    g_mv_calls.fetch_add(1, std::memory_order_relaxed);
    if (type == GGMLType::Q4_K) g_mv_q4_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
    else if (type == GGMLType::Q6_K) g_mv_q6_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
  }
  return true;
}

struct ArmGroupJob {
  GGMLType type;
  const uint8_t* const* w;
  const void* const* xq;
  float* y;
  uint64_t rows;
  uint64_t cols;
  uint64_t row_bytes;
  uint32_t count;
  RowCursor* cur = nullptr;
};

static void arm_group_rows(void* vp, int tid, int nthreads) {
  ArmGroupJob* j = static_cast<ArmGroupJob*>(vp);
  (void)tid; (void)nthreads;
  if (j->type == GGMLType::Q6_K) {
    const uint64_t pair_rows = (j->rows + 1) / 2;
    const uint64_t total_pairs = static_cast<uint64_t>(j->count) * pair_rows;
    uint64_t p0, p1;
    while (next_row_range(j->cur, total_pairs, &p0, &p1)) {
      for (uint64_t p = p0; p < p1; ++p) {
        const uint32_t m = static_cast<uint32_t>(p / pair_rows);
        const uint64_t lp = p - static_cast<uint64_t>(m) * pair_rows;
        const uint64_t r = lp * 2;
        const uint8_t* wbase = j->w[m];
        float* ybase = j->y + static_cast<uint64_t>(m) * j->rows;
        const uint8_t* row0 = wbase + r * j->row_bytes;
        const bool has1 = (r + 1 < j->rows);
        const uint8_t* row1 = has1 ? row0 + j->row_bytes : row0;
        float o0, o1;
        dot_q6_k_q8_k_arm_x2(row0, row1, static_cast<const Q8KBlock*>(j->xq[m]),
                             j->cols, &o0, &o1);
        ybase[r] = o0;
        if (has1) ybase[r + 1] = o1;
      }
    }
    return;
  }
  const uint64_t total = static_cast<uint64_t>(j->count) * j->rows;
  uint64_t r0, r1;
  while (next_row_range(j->cur, total, &r0, &r1)) {
    for (uint64_t r = r0; r < r1; ++r) {
      const uint32_t m = static_cast<uint32_t>(r / j->rows);
      const uint64_t lr = r - static_cast<uint64_t>(m) * j->rows;
      const uint8_t* wbase = j->w[m];
      float* ybase = j->y + static_cast<uint64_t>(m) * j->rows;
      if (j->type == GGMLType::Q8_0) {
        const Q8_0Block* xq = static_cast<const Q8_0Block*>(j->xq[m]);
        ybase[lr] = dot_q8_0_q8_0_arm_opt(wbase + lr * j->row_bytes, xq, j->cols);
      } else if (j->type == GGMLType::Q4_K) {
        const Q8KBlock* xq = static_cast<const Q8KBlock*>(j->xq[m]);
        ybase[lr] = dot_q4_k_q8_k_arm_opt(wbase + lr * j->row_bytes, xq, j->cols);
      } else if (j->type == GGMLType::Q5_K) {
        const Q8KBlock* xq = static_cast<const Q8KBlock*>(j->xq[m]);
        ybase[lr] = dot_q5_k_q8_k_arm_opt(wbase + lr * j->row_bytes, xq, j->cols);
      } else {
        const Q8KBlock* xq = static_cast<const Q8KBlock*>(j->xq[m]);
        ybase[lr] = dot_iq4_xs_q8_k_arm_opt(wbase + lr * j->row_bytes, xq, j->cols);
      }
    }
  }
}

static constexpr uint32_t kAgMaxCount = 64u;
static constexpr uint64_t kAgMaxBlocks = 64ull * 32ull;
static const uint8_t* g_ag_ws[kAgMaxCount];
static const void* g_ag_xqs[kAgMaxCount];
static Q8KBlock g_ag_xk[kAgMaxBlocks];
static Q8_0Block g_ag_x8[kAgMaxBlocks];
static Q8_0Block g_hc_xq[512];

static bool matvec_group_arm(GGMLType type, const void* w, const uint32_t* w_off,
                             const void* x, const uint32_t* x_off, uint32_t count,
                             void* y, uint64_t rows, uint64_t cols) {
  if (w == nullptr || x == nullptr || y == nullptr || count == 0 || rows == 0 ||
      cols == 0)
    return false;
  if (type != GGMLType::Q8_0 && type != GGMLType::Q4_K &&
      type != GGMLType::Q5_K && type != GGMLType::Q6_K &&
      type != GGMLType::IQ4_XS)
    return false;
  if (type == GGMLType::Q8_0) {
    if ((cols % 32) != 0) return false;
  } else if ((cols % 256) != 0) {
    return false;
  }
  const uint64_t nb = (type == GGMLType::Q8_0) ? cols / 32 : cols / 256;
  const uint64_t row_bytes =
      (type == GGMLType::Q8_0) ? nb * 34
      : nb * (type == GGMLType::Q4_K ? 144
              : type == GGMLType::Q5_K ? 176
              : type == GGMLType::Q6_K ? 210 : 136);
  if (count > kAgMaxCount || static_cast<uint64_t>(count) * nb > kAgMaxBlocks)
    return false;
  const uint8_t* wbase = static_cast<const uint8_t*>(w);
  const uint8_t* xbase = static_cast<const uint8_t*>(x);
  for (uint32_t i = 0; i < count; ++i) g_ag_ws[i] = wbase + w_off[i];
  if (type == GGMLType::Q8_0) {
    for (uint32_t i = 0; i < count; ++i) {
      const float* xi = reinterpret_cast<const float*>(xbase + x_off[i]);
      quantize_row_q8_0(xi, g_ag_x8 + static_cast<uint64_t>(i) * nb, cols);
      g_ag_xqs[i] = g_ag_x8 + static_cast<uint64_t>(i) * nb;
    }
  } else {
    for (uint32_t i = 0; i < count; ++i) {
      const float* xi = reinterpret_cast<const float*>(xbase + x_off[i]);
      quantize_row_q8_k(xi, g_ag_xk + static_cast<uint64_t>(i) * nb, cols);
      g_ag_xqs[i] = g_ag_xk + static_cast<uint64_t>(i) * nb;
    }
  }
  const uint64_t t0 = g_cpu_matvec_profile ? mv_now_ns() : 0;
  ArmGroupJob job{type, g_ag_ws, g_ag_xqs, static_cast<float*>(y), rows, cols,
                  row_bytes, count};
  RowCursor cursor;
  job.cur = &cursor;
  RowPool::get().run(arm_group_rows, &job);
  if (g_cpu_matvec_profile) {
    const uint64_t t2 = mv_now_ns();
    g_mv_ns.fetch_add(t2 - t0, std::memory_order_relaxed);
    g_mv_calls.fetch_add(1, std::memory_order_relaxed);
  }
  return true;
}

struct HcDownJob {
  const uint8_t* w;
  const Q8_0Block* xq;
  float* lo;
  uint64_t rows;
  uint64_t cols;
  uint64_t row_bytes;
  uint32_t n_lo;
  float scale;
};

static void hc_down_worker(void* vp, int tid, int nthreads) {
  const HcDownJob* j = static_cast<const HcDownJob*>(vp);
  const uint64_t nt = static_cast<uint64_t>(nthreads);
  const uint64_t utid = static_cast<uint64_t>(tid);
  const uint64_t r0 = j->rows * utid / nt;
  const uint64_t r1 = j->rows * (utid + 1) / nt;
  for (uint64_t r = r0; r < r1; ++r) {
    const float v = dot_q8_0_q8_0_arm_opt(j->w + r * j->row_bytes, j->xq, j->cols);
    j->lo[r] = (r < j->n_lo) ? silu(v * j->scale) : (v * j->scale);
  }
}

static bool hc_down_post_impl(GGMLType type, const void* w, const float* x, float* lo,
                              uint64_t rows, uint64_t cols, uint32_t n_lo, float scale) {
  if (type != GGMLType::Q8_0 || w == nullptr || x == nullptr || lo == nullptr ||
      rows == 0 || (cols % 32) != 0 || n_lo > rows)
    return false;
  const uint64_t nb = cols / 32;
  if (nb > 512) return false;
  quantize_row_q8_0(x, g_hc_xq, cols);
  HcDownJob job{static_cast<const uint8_t*>(w), g_hc_xq, lo, rows, cols,
                nb * 34, n_lo, scale};
  RowPool::get().run(hc_down_worker, &job);
  return true;
}

struct HcUpMixJob {
  const uint8_t* w;
  const Q8_0Block* xq;
  const float* xn;
  float* out;
  uint64_t cols;
  uint64_t row_bytes;
  uint32_t hc;
  uint32_t n_embd;
  float scale;
};

static void hc_up_mix_worker(void* vp, int tid, int nthreads) {
  const HcUpMixJob* j = static_cast<const HcUpMixJob*>(vp);
  const uint64_t nt = static_cast<uint64_t>(nthreads);
  const uint64_t utid = static_cast<uint64_t>(tid);
  const uint32_t n = j->n_embd;
  const uint32_t i0 = static_cast<uint32_t>(static_cast<uint64_t>(n) * utid / nt);
  const uint32_t i1 = static_cast<uint32_t>(static_cast<uint64_t>(n) * (utid + 1) / nt);
  for (uint32_t i = i0; i < i1; ++i) {
    float acc = 0.0f;
    for (uint32_t c = 0; c < j->hc; ++c) {
      const uint64_t row = static_cast<uint64_t>(c) * n + i;
      const float g =
          dot_q8_0_q8_0_arm_opt(j->w + row * j->row_bytes, j->xq, j->cols);
      acc += j->xn[row] * sigmoid(g);
    }
    j->out[i] = acc * j->scale;
  }
}

static bool hc_up_mix_impl(GGMLType type, const void* w, const float* lo, const float* xn,
                           float* out, uint64_t rows, uint64_t cols, uint32_t hc,
                           uint32_t n_embd, float scale) {
  if (type != GGMLType::Q8_0 || w == nullptr || lo == nullptr || xn == nullptr ||
      out == nullptr || hc == 0 || n_embd == 0 || (cols % 32) != 0 ||
      rows != static_cast<uint64_t>(hc) * n_embd)
    return false;
  const uint64_t nb = cols / 32;
  if (nb > 512) return false;
  quantize_row_q8_0(lo, g_hc_xq, cols);
  HcUpMixJob job{static_cast<const uint8_t*>(w), g_hc_xq, xn, out, cols,
                 nb * 34, hc, n_embd, scale};
  RowPool::get().run(hc_up_mix_worker, &job);
  return true;
}
#endif


}  // namespace

bool cpu_hc_down_post(GGMLType type, const void* w, const float* x, float* lo,
                      uint64_t rows, uint64_t cols, uint32_t n_lo, float scale) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  return hc_down_post_impl(type, w, x, lo, rows, cols, n_lo, scale);
#else
  (void)type; (void)w; (void)x; (void)lo; (void)rows; (void)cols; (void)n_lo; (void)scale;
  return false;
#endif
}

bool cpu_hc_up_mix(GGMLType type, const void* w, const float* lo, const float* xn,
                   float* out, uint64_t rows, uint64_t cols, uint32_t hc,
                   uint32_t n_embd, float scale) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  return hc_up_mix_impl(type, w, lo, xn, out, rows, cols, hc, n_embd, scale);
#else
  (void)type; (void)w; (void)lo; (void)xn; (void)out; (void)rows; (void)cols;
  (void)hc; (void)n_embd; (void)scale;
  return false;
#endif
}

void cpu_matvec_init() {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  RowPool::get();
#endif
}

bool cpu_parallel_run(void (*fn)(void*, int, int), void* arg) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  RowPool::get().run(fn, arg);
  return true;
#else
  (void)fn; (void)arg;
  return false;
#endif
}

bool cpu_matvec_q4_full(const void* w, const float* x, float* y,
                        uint64_t rows, uint64_t cols) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  if (w == nullptr || x == nullptr || y == nullptr || rows == 0 ||
      (cols % 256) != 0)
    return false;
  const uint64_t nb = cols / 256;
  if (nb > 32) return false;
  Q8KBlock xq[32];
  quantize_row_q8_k(x, xq, cols);
  Q4FullJob job{static_cast<const uint8_t*>(w), xq, y, rows, cols};
  RowCursor cursor;
  job.cur = &cursor;
  RowPool::get().run(q4_full_rows, &job);
  return true;
#else
  (void)w; (void)x; (void)y; (void)rows; (void)cols;
  return false;
#endif
}

bool cpu_matvec_qkv_full(const void* wq, GGMLType tq, float* yq, uint64_t nq,
                         const void* wk, GGMLType tk, float* yk, uint64_t nk,
                         const void* wv, GGMLType tv, float* yv, uint64_t nv,
                         const float* x, uint64_t cols) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  if (wq == nullptr || wk == nullptr || wv == nullptr || x == nullptr ||
      yq == nullptr || yk == nullptr || yv == nullptr ||
      (cols % 256) != 0 || nq == 0 || nk == 0 || nv == 0)
    return false;
  const uint64_t nb = cols / 256;
  if (nb > 32) return false;
  const GGMLType ts[3] = {tq, tk, tv};
  const void* ws[3] = {wq, wk, wv};
  float* ys[3] = {yq, yk, yv};
  const uint64_t ns[3] = {nq, nk, nv};
  QkvJob job{};
  for (int i = 0; i < 3; ++i) {
    if (ts[i] != GGMLType::Q4_K && ts[i] != GGMLType::Q6_K) return false;
    job.op[i] = CpuMatvecOp{ts[i], ws[i], ys[i], ns[i]};
    job.row_bytes[i] = nb * (ts[i] == GGMLType::Q4_K ? 144 : 210);
  }
  job.cols = cols;
  Q8KBlock xq[32];
  quantize_row_q8_k(x, xq, cols);
  job.xq = xq;
  RowCursor cursors[3];
  job.cur = cursors;
  RowPool::get().run(qkv_rows, &job);
  return true;
#else
  (void)wq; (void)tq; (void)yq; (void)nq; (void)wk; (void)tk; (void)yk; (void)nk;
  (void)wv; (void)tv; (void)yv; (void)nv; (void)x; (void)cols;
  return false;
#endif
}

bool cpu_matvec_multi(const CpuMatvecOp* ops, int nops, const float* x,
                      uint64_t cols) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  return matvec_multi_arm(ops, nops, x, cols);
#else
  (void)ops; (void)nops; (void)x; (void)cols;
  return false;
#endif
}

bool cpu_matvec_group(GGMLType type, const void* w, const uint32_t* w_off,
                      const void* x, const uint32_t* x_off, uint32_t count,
                      void* y, uint64_t rows, uint64_t cols) {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  return matvec_group_arm(type, w, w_off, x, x_off, count, y, rows, cols);
#else
  (void)type; (void)w; (void)w_off; (void)x; (void)x_off; (void)count;
  (void)y; (void)rows; (void)cols;
  return false;
#endif
}

void cpu_matvec_print_profile() {
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  std::fprintf(stderr, "cpu matvec: %llu calls, %.1f ms (q4 %.1f q6 %.1f), quant %.1f ms\n",
               static_cast<unsigned long long>(g_mv_calls.load()),
               g_mv_ns.load() / 1e6, g_mv_q4_ns.load() / 1e6,
               g_mv_q6_ns.load() / 1e6, g_mv_quant_ns.load() / 1e6);
#endif
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
struct BwJob {
  const uint64_t* p;
  uint64_t n64;
  volatile uint64_t sink;
};

static void bw_worker(void* vp, int tid, int nthreads) {
  BwJob* j = static_cast<BwJob*>(vp);
  const uint64_t n = j->n64;
  uint64_t b = (n * static_cast<uint64_t>(tid)) / static_cast<uint64_t>(nthreads);
  uint64_t e = (n * static_cast<uint64_t>(tid + 1)) / static_cast<uint64_t>(nthreads);
  const uint64_t* p = j->p;
  uint64_t acc = 0;
  for (uint64_t i = b; i + 8 <= e; i += 8) {
    uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
    const uint64_t* q = p + i;
    __asm__ volatile("ldp %0,%1,[%8]\n ldp %2,%3,[%8,#16]\n"
                     "ldp %4,%5,[%8,#32]\n ldp %6,%7,[%8,#48]\n"
                     : "=&r"(a0), "=&r"(a1), "=&r"(a2), "=&r"(a3),
                       "=&r"(a4), "=&r"(a5), "=&r"(a6), "=&r"(a7)
                     : "r"(q)
                     : "memory");
    acc += a0 ^ a1 ^ a2 ^ a3 ^ a4 ^ a5 ^ a6 ^ a7;
  }
  j->sink = acc;
}
#endif

#if !defined(__aarch64__) || !defined(__ARM_FEATURE_DOTPROD)
static inline uint64_t mv_now_ns() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}
#endif

void cpu_membw_probe(uint64_t bytes, uint32_t reps) {
  uint64_t align = 64;
  uint64_t alloc = bytes + align;
  void* raw = std::malloc(alloc);
  if (!raw) { std::fprintf(stderr, "membw: alloc failed\n"); return; }
  uint8_t* base = static_cast<uint8_t*>(raw);
  base = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(base) + align - 1) & ~(align - 1));
  std::memset(base, 0x5a, bytes);
  const uint64_t t0 = mv_now_ns();
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  BwJob job{reinterpret_cast<const uint64_t*>(base), bytes / 8, 0};
  for (uint32_t r = 0; r < reps; ++r)
    RowPool::get().run(bw_worker, &job);
#else
  const uint64_t* p = reinterpret_cast<const uint64_t*>(base);
  const uint64_t n = bytes / 8;
  volatile uint64_t sink = 0;
  for (uint32_t r = 0; r < reps; ++r) {
    uint64_t acc = 0;
    for (uint64_t i = 0; i < n; ++i) acc += p[i];
    sink = acc;
  }
#endif
  const uint64_t t1 = mv_now_ns();
  const double dt = (t1 > t0) ? static_cast<double>(t1 - t0) / 1e9 : 1e-9;
  const double gb = (static_cast<double>(bytes) * reps) / 1e9;
  std::fprintf(stderr, "membw: %.0f MiB x%u in %.1f ms, %.1f GB/s\n",
               bytes / 1048576.0, reps, dt * 1e3, gb / dt);
  std::free(raw);
}

void matvec_quant(GGMLType type, const void* w, const float* x, float* y,
                  uint64_t rows, uint64_t cols) {
  const BlockInfo bi = block_info(type);
  if (cols % bi.block_size != 0) {
    throw std::runtime_error("row length is not a multiple of the block size");
  }
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  if (matvec_quant_arm(type, w, x, y, rows, cols, 1)) return;
#endif
  static const bool q8k_act = std::getenv("KLLM_Q8K_ACT") != nullptr;
  const uint8_t* p = static_cast<const uint8_t*>(w);
  if (q8k_act && type == GGMLType::Q8_0) {
    std::vector<Q8_0Block> xq(cols / 32);
    quantize_row_q8_0(x, xq.data(), cols);
    const uint64_t row_bytes = cols / 32 * 34;
    for (uint64_t r = 0; r < rows; ++r, p += row_bytes) y[r] = vec_dot_q8_0_q8_0(cols, p, xq.data());
    return;
  }
  if (q8k_act && type == GGMLType::Q4_K) {
    std::vector<Q8KBlock> xq(cols / 256);
    quantize_row_q8_k(x, xq.data(), cols);
    const uint64_t row_bytes = cols / 256 * 144;
    for (uint64_t r = 0; r < rows; ++r, p += row_bytes) y[r] = vec_dot_q4_k_q8_k(cols, p, xq.data());
    return;
  }
  if (q8k_act && type == GGMLType::Q5_K) {
    std::vector<Q8KBlock> xq(cols / 256);
    quantize_row_q8_k(x, xq.data(), cols);
    const uint64_t row_bytes = cols / 256 * 176;
    for (uint64_t r = 0; r < rows; ++r, p += row_bytes) y[r] = vec_dot_q5_k_q8_k(cols, p, xq.data());
    return;
  }
  if (q8k_act && type == GGMLType::Q6_K) {
    std::vector<Q8KBlock> xq(cols / 256);
    quantize_row_q8_k(x, xq.data(), cols);
    const uint64_t row_bytes = cols / 256 * 210;
    for (uint64_t r = 0; r < rows; ++r, p += row_bytes) y[r] = vec_dot_q6_k_q8_k(cols, p, xq.data());
    return;
  }
  const uint64_t row_bytes = cols / bi.block_size * bi.type_size;
  std::vector<float> row(cols);
  for (uint64_t r = 0; r < rows; ++r, p += row_bytes) {
    dequantize(type, p, row.data(), cols);
    float acc = 0.0f;
    for (uint64_t c = 0; c < cols; ++c) acc += row[c] * x[c];
    y[r] = acc;
  }
}

void matvec_quant_batch(GGMLType type, const void* w, const float* xs, float* y,
                        uint64_t rows, uint64_t cols, uint32_t n) {
  if (n == 0) return;
  const BlockInfo bi = block_info(type);
  if (cols % bi.block_size != 0) {
    throw std::runtime_error("row length is not a multiple of the block size");
  }
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
  if (matvec_quant_arm(type, w, xs, y, rows, cols, n)) return;
#endif
  static const bool q8k_act = std::getenv("KLLM_Q8K_ACT") != nullptr;
  if (q8k_act && (type == GGMLType::Q8_0 || type == GGMLType::Q4_K || type == GGMLType::Q5_K ||
                  type == GGMLType::Q6_K)) {
    const uint8_t* p = static_cast<const uint8_t*>(w);
    if (type == GGMLType::Q8_0) {
      const uint64_t nb = cols / 32;
      std::vector<Q8_0Block> xq(static_cast<uint64_t>(n) * nb);
      for (uint32_t t = 0; t < n; ++t)
        quantize_row_q8_0(xs + static_cast<uint64_t>(t) * cols, xq.data() + t * nb, cols);
      const uint64_t row_bytes = nb * 34;
      for (uint64_t r = 0; r < rows; ++r)
        for (uint32_t t = 0; t < n; ++t)
          y[static_cast<uint64_t>(t) * rows + r] =
              vec_dot_q8_0_q8_0(cols, p + r * row_bytes, xq.data() + t * nb);
      return;
    }
    const uint64_t nb = cols / 256;
    std::vector<Q8KBlock> xq(static_cast<uint64_t>(n) * nb);
    for (uint32_t t = 0; t < n; ++t)
      quantize_row_q8_k(xs + static_cast<uint64_t>(t) * cols, xq.data() + t * nb, cols);
    const uint64_t row_bytes =
        nb * (type == GGMLType::Q4_K ? 144 : type == GGMLType::Q5_K ? 176 : 210);
    auto dot = type == GGMLType::Q4_K ? vec_dot_q4_k_q8_k
             : type == GGMLType::Q5_K ? vec_dot_q5_k_q8_k
                                      : vec_dot_q6_k_q8_k;
    for (uint64_t r = 0; r < rows; ++r)
      for (uint32_t t = 0; t < n; ++t)
        y[static_cast<uint64_t>(t) * rows + r] = dot(cols, p + r * row_bytes, xq.data() + t * nb);
    return;
  }
  const uint64_t row_bytes = cols / bi.block_size * bi.type_size;
  std::vector<float> row(cols);
  const uint8_t* p = static_cast<const uint8_t*>(w);
  for (uint64_t r = 0; r < rows; ++r, p += row_bytes) {
    dequantize(type, p, row.data(), cols);
    for (uint32_t t = 0; t < n; ++t) {
      const float* x = xs + static_cast<uint64_t>(t) * cols;
      float acc = 0.0f;
      for (uint64_t c = 0; c < cols; ++c) acc += row[c] * x[c];
      y[static_cast<uint64_t>(t) * rows + r] = acc;
    }
  }
}

void fake_quant_activation(GGMLType type, const float* x, float* out, uint64_t n) {
  if (type == GGMLType::Q8_0) {
    for (uint64_t i = 0; i < n / 32; ++i) {
      float amax = 0.0f;
      for (int j = 0; j < 32; ++j) amax = std::max(amax, std::fabs(x[i * 32 + j]));
      const float d = half_to_float(float_to_half(amax / 127.0f));
      const float id = d ? 1.0f / d : 0.0f;
      for (int j = 0; j < 32; ++j)
        out[i * 32 + j] = static_cast<float>(static_cast<int>(std::round(x[i * 32 + j] * id))) * d;
    }
    return;
  }
  for (uint64_t i = 0; i < n / 256; ++i) {
    float max = 0.0f, amax = 0.0f;
    for (int j = 0; j < 256; ++j) {
      float ax = std::fabs(x[i * 256 + j]);
      if (ax > amax) { amax = ax; max = x[i * 256 + j]; }
    }
    if (!amax) { for (int j = 0; j < 256; ++j) out[i * 256 + j] = 0.0f; continue; }
    const float iscale = -127.0f / max;
    const float d = 1.0f / iscale;
    for (int j = 0; j < 256; ++j) {
      int q = static_cast<int>(std::lround(iscale * x[i * 256 + j]));
      if (q > 127) q = 127;
      out[i * 256 + j] = static_cast<float>(q) * d;
    }
  }
}

void quantize_row_q8k(const float* x, uint8_t* out, uint64_t n) {
  quantize_row_q8_k(x, reinterpret_cast<Q8KBlock*>(out), n);
}

void quantize_activation(GGMLType type, const float* x, uint8_t* out, uint64_t n) {
  if (type == GGMLType::Q8_0) {
    std::vector<Q8_0Block> blocks(n / 32);
    quantize_row_q8_0(x, blocks.data(), n);
    std::memcpy(out, blocks.data(), blocks.size() * sizeof(Q8_0Block));
    return;
  }
  std::vector<Q8KBlock> blocks(n / 256);
  quantize_row_q8_k(x, blocks.data(), n);
  std::memcpy(out, blocks.data(), blocks.size() * sizeof(Q8KBlock));
}

}  // namespace kllm
