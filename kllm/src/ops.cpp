#include "kllm/ops.hpp"

#include <cmath>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace kllm {

void rms_norm(const float* x, const float* w, float* y, uint64_t n, float eps) {
  double sum = 0.0;
#if defined(__aarch64__)
  uint64_t i = 0;
  float64x2_t acc0 = vdupq_n_f64(0.0), acc1 = vdupq_n_f64(0.0);
  for (; i + 4 <= n; i += 4) {
    const float32x4_t xv = vld1q_f32(x + i);
    const float64x2_t lo = vcvt_f64_f32(vget_low_f32(xv));
    const float64x2_t hi = vcvt_f64_f32(vget_high_f32(xv));
    acc0 = vfmaq_f64(acc0, lo, lo);
    acc1 = vfmaq_f64(acc1, hi, hi);
  }
  sum = vgetq_lane_f64(acc0, 0) + vgetq_lane_f64(acc0, 1) +
        vgetq_lane_f64(acc1, 0) + vgetq_lane_f64(acc1, 1);
  for (; i + 2 <= n; i += 2) {
    const float64x2_t xd = vcvt_f64_f32(vld1_f32(x + i));
    sum += xd[0] * xd[0] + xd[1] * xd[1];
  }
  for (; i < n; ++i) sum += static_cast<double>(x[i]) * x[i];
#else
  for (uint64_t i = 0; i < n; ++i) sum += static_cast<double>(x[i]) * x[i];
#endif
  const float inv = 1.0f / std::sqrt(static_cast<float>(sum / static_cast<double>(n)) + eps);
#if defined(__aarch64__)
  const float32x4_t vi = vdupq_n_f32(inv);
  uint64_t k = 0;
  if (w) {
    for (; k + 8 <= n; k += 8) {
      const float32x4_t a = vmulq_f32(vld1q_f32(x + k), vi);
      const float32x4_t b = vmulq_f32(vld1q_f32(x + k + 4), vi);
      vst1q_f32(y + k, vmulq_f32(a, vld1q_f32(w + k)));
      vst1q_f32(y + k + 4, vmulq_f32(b, vld1q_f32(w + k + 4)));
    }
    for (; k + 4 <= n; k += 4) {
      const float32x4_t vx = vld1q_f32(x + k);
      const float32x4_t vw = vld1q_f32(w + k);
      vst1q_f32(y + k, vmulq_f32(vmulq_f32(vx, vi), vw));
    }
    for (; k < n; ++k) y[k] = x[k] * inv * w[k];
  } else {
    for (; k + 8 <= n; k += 8) {
      vst1q_f32(y + k, vmulq_f32(vld1q_f32(x + k), vi));
      vst1q_f32(y + k + 4, vmulq_f32(vld1q_f32(x + k + 4), vi));
    }
    for (; k + 4 <= n; k += 4)
      vst1q_f32(y + k, vmulq_f32(vld1q_f32(x + k), vi));
    for (; k < n; ++k) y[k] = x[k] * inv;
  }
#else
  if (w) {
    for (uint64_t i = 0; i < n; ++i) y[i] = x[i] * inv * w[i];
  } else {
    for (uint64_t i = 0; i < n; ++i) y[i] = x[i] * inv;
  }
#endif
}

float silu(float v) { return v / (1.0f + std::exp(-v)); }

float sigmoid(float v) { return 1.0f / (1.0f + std::exp(-v)); }

float softplus(float v) { return std::log1pf(std::exp(v)); }

void rope_neox(float* x, uint64_t n_heads, uint64_t head_dim, uint64_t n_rot,
               float freq_base, float pos) {
  const uint64_t half = n_rot / 2;
  const float theta_scale = std::pow(freq_base, -2.0f / static_cast<float>(n_rot));
  float theta = 1.0f;
  for (uint64_t j = 0; j < half; ++j) {
    const float c = std::cos(theta * pos);
    const float s = std::sin(theta * pos);
    for (uint64_t h = 0; h < n_heads; ++h) {
      float* v = x + h * head_dim;
      const float x0 = v[j];
      const float x1 = v[j + half];
      v[j] = x0 * c - x1 * s;
      v[j + half] = x0 * s + x1 * c;
    }
    theta *= theta_scale;
  }
}

}  // namespace kllm
