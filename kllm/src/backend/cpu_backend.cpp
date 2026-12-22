#include <cstdlib>
#include <cstring>
#include <string>
#include <new>
#include <cmath>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <vector>

#include "kllm/backend.hpp"
#include "kllm/ops.hpp"
#include "kllm/quant.hpp"

namespace kllm {

namespace {

class CpuBuffer : public Buffer {
 public:
  // The counter is shared with the backend rather than referenced, so a buffer
  // that outlives the backend it came from still decrements live memory.
  CpuBuffer(size_t bytes, std::shared_ptr<std::atomic<uint64_t>> live)
      : size_(bytes), live_(std::move(live)) {
    if (bytes != 0 && ::posix_memalign(&p_, 4096, bytes) != 0) throw std::bad_alloc();
    live_->fetch_add(size_);
  }
  ~CpuBuffer() override {
    std::free(p_);
    live_->fetch_sub(size_);
  }
  void* data() override { return p_; }
  const void* data() const override { return p_; }
  size_t size() const override { return size_; }

 private:
  void* p_ = nullptr;
  size_t size_;
  std::shared_ptr<std::atomic<uint64_t>> live_;
};

// Reference implementation: correct and slow. Every device kernel is checked
// against this.
class CpuBackend : public Backend {
 public:
  const char* name() const override { return "cpu"; }
  DeviceKind kind() const override { return DeviceKind::Cpu; }
  std::string describe() const override { return "cpu reference"; }

  std::unique_ptr<Buffer> alloc(size_t bytes) override {
    return std::unique_ptr<Buffer>(new CpuBuffer(bytes, live_));
  }
  uint64_t allocated_bytes() const override { return live_->load(); }
  void memory_info(uint64_t* free_bytes, uint64_t* total_bytes) const override {
    *free_bytes = 0;
    *total_bytes = 0;
  }
  void copy_to_device(void* dst, const void* src, size_t bytes) override {
    std::memcpy(dst, src, bytes);
  }
  void copy_to_host(void* dst, const void* src, size_t bytes) override {
    std::memcpy(dst, src, bytes);
  }
  void synchronize() override {}

  bool has_matvec(GGMLType type) const override { return can_dequantize(type); }

  void matvec(GGMLType type, const void* w, const float* x, void* y,
              uint64_t rows, uint64_t cols) override {
    matvec_quant(type, w, x, static_cast<float*>(y), rows, cols);
  }

  void matvec_batch(GGMLType type, const void* w, const float* xs, void* y,
                    uint64_t rows, uint64_t cols, uint32_t n) override {
    matvec_quant_batch(type, w, xs, static_cast<float*>(y), rows, cols, n);
  }

  void silu_mul(const float* a, const float* b, float* out, uint64_t n) override {
    for (uint64_t i = 0; i < n; ++i) {
      const float v = a[i];
      out[i] = v / (1.0f + std::exp(-v)) * b[i];
    }
  }

  void add_inplace(float* dst, const float* src, uint64_t n) override {
    for (uint64_t i = 0; i < n; ++i) dst[i] += src[i];
  }

  void rope_pairs(float* x, uint32_t rows, uint32_t cols, uint32_t pos, float base,
                  const float* ff) override {
    const uint32_t half = cols / 2;
    const float theta_scale = std::pow(base, -2.0f / static_cast<float>(cols));
    for (uint32_t r = 0; r < rows; ++r) {
      float* p = x + static_cast<size_t>(r) * cols;
      float theta = 1.0f;
      for (uint32_t j = 0; j < half; ++j) {
        const float freq = ff ? theta / ff[j] : theta;
        const float ang = static_cast<float>(pos) * freq;
        const float c = std::cos(ang);
        const float s = std::sin(ang);
        const float x0 = p[2 * j];
        const float x1 = p[2 * j + 1];
        p[2 * j] = x0 * c - x1 * s;
        p[2 * j + 1] = x0 * s + x1 * c;
        theta *= theta_scale;
      }
    }
  }

  void rope_neox(float* x, uint32_t rows, uint32_t cols, uint32_t n_rot, uint32_t pos, float base,
                 const float* ff) override {
    const uint32_t half = n_rot / 2;
    const float theta_scale = std::pow(base, -2.0f / static_cast<float>(n_rot));
    for (uint32_t r = 0; r < rows; ++r) {
      float* p = x + static_cast<size_t>(r) * cols;
      float theta = 1.0f;
      for (uint32_t j = 0; j < half; ++j) {
        const float freq = ff ? theta / ff[j] : theta;
        const float ang = static_cast<float>(pos) * freq;
        const float c = std::cos(ang);
        const float s = std::sin(ang);
        const float x0 = p[j];
        const float x1 = p[j + half];
        p[j] = x0 * c - x1 * s;
        p[j + half] = x0 * s + x1 * c;
        theta *= theta_scale;
      }
    }
  }

  void gelu_mul(const float* a, const float* b, float* out, uint64_t n) override {
    for (uint64_t i = 0; i < n; ++i) {
      const float v = a[i];
      const float t = (0.044715f * v) * v;
      const float inner = 0.7978845608f * (v + v * t);
      out[i] = 0.5f * v * (1.0f + std::tanh(inner)) * b[i];
    }
  }

  void scale_inplace(float* x, float scale, uint64_t n) override {
    for (uint64_t i = 0; i < n; ++i) x[i] *= scale;
  }

  void rms_add(const float* x, const float* gamma, const float* residual, float* y, uint64_t n,
               float eps) override {
    double ss = 0.0;
    for (uint64_t i = 0; i < n; ++i) ss += static_cast<double>(x[i]) * x[i];
    const float inv = 1.0f / std::sqrt(static_cast<float>(ss / static_cast<double>(n)) + eps);
    for (uint64_t i = 0; i < n; ++i) {
      const float v = residual[i] + gamma[i] * x[i] * inv;
      y[i] = v;
    }
  }

  void rms_add_scale_norm(const float* x, const float* gamma, const float* residual,
                          const float* scale, float* y, const float* gamma2, float* y2,
                          uint64_t n, float eps) override {
    double ss = 0.0;
    for (uint64_t i = 0; i < n; ++i) ss += static_cast<double>(x[i]) * x[i];
    const float inv = 1.0f / std::sqrt(static_cast<float>(ss / static_cast<double>(n)) + eps);
    const float sc = scale[0];
    double ss2 = 0.0;
    for (uint64_t i = 0; i < n; ++i) {
      const float v = (residual[i] + gamma[i] * x[i] * inv) * sc;
      y[i] = v;
      ss2 += static_cast<double>(v) * v;
    }
    const float inv2 = 1.0f / std::sqrt(static_cast<float>(ss2 / static_cast<double>(n)) + eps);
    for (uint64_t i = 0; i < n; ++i) y2[i] = gamma2[i] * y[i] * inv2;
  }

  void gqa_decode(const float* q, const float* k_cache, const float* v_cache, uint32_t n_kv,
                  uint32_t n_head, uint32_t n_head_kv, uint32_t head_dim, float scale,
                  float* out) override {
    const uint32_t group = n_head / n_head_kv;
    std::vector<float> scores(n_kv);
    for (uint32_t h = 0; h < n_head; ++h) {
      const uint32_t kvh = h / group;
      const float* qh = q + static_cast<size_t>(h) * head_dim;
      float mx = -INFINITY;
      for (uint32_t i = 0; i < n_kv; ++i) {
        const float* kr = k_cache + (static_cast<size_t>(i) * n_head_kv + kvh) * head_dim;
        float d = 0.0f;
        for (uint32_t j = 0; j < head_dim; ++j) d += qh[j] * kr[j];
        scores[i] = d * scale;
        if (scores[i] > mx) mx = scores[i];
      }
      double sum = 0.0;
      for (uint32_t i = 0; i < n_kv; ++i) {
        scores[i] = std::exp(scores[i] - mx);
        sum += scores[i];
      }
      float* oh = out + static_cast<size_t>(h) * head_dim;
      for (uint32_t j = 0; j < head_dim; ++j) oh[j] = 0.0f;
      for (uint32_t i = 0; i < n_kv; ++i) {
        const float wgt = static_cast<float>(scores[i] / sum);
        const float* vr = v_cache + (static_cast<size_t>(i) * n_head_kv + kvh) * head_dim;
        for (uint32_t j = 0; j < head_dim; ++j) oh[j] += wgt * vr[j];
      }
    }
  }

  void gated_add(float* out, const float* x, const float* gate, uint64_t n,
                 uint32_t n_tokens) override {
    for (uint32_t t = 0; t < n_tokens; ++t) {
      const float g = 1.0f / (1.0f + std::exp(-gate[t]));
      for (uint64_t i = 0; i < n; ++i) out[t * n + i] += g * x[t * n + i];
    }
  }

  void weighted_sum(const float* d, const float* w, uint32_t n_slots, uint64_t n,
                    float* out, const uint32_t* order = nullptr) override {
    for (uint64_t c = 0; c < n; ++c) {
      float acc = 0.0f;
      for (uint32_t s = 0; s < n_slots; ++s) {
        const uint32_t slot = order ? order[s] : s;
        acc += w[slot] * d[static_cast<uint64_t>(slot) * n + c];
      }
      out[c] = acc;
    }
  }

  void copy_to_device_async(void* dst, const void* src, size_t bytes) override {
    std::memcpy(dst, src, bytes);
  }
  void copy_to_host_async(void* dst, const void* src, size_t bytes) override {
    std::memcpy(dst, src, bytes);
  }
  void matvec_device(GGMLType type, const void* w, const void* x, void* y,
                     uint64_t rows, uint64_t cols) override {
    matvec_quant(type, w, static_cast<const float*>(x), static_cast<float*>(y), rows, cols);
  }
  void rms_norm_grouped(const float* x, const float* gamma, float* y, uint32_t groups,
                        uint32_t n, float eps, uint32_t gamma_groups) override {
    for (uint32_t g = 0; g < groups; ++g) {
      const size_t o = static_cast<size_t>(g) * n;
      const size_t go = static_cast<size_t>(g % gamma_groups) * n;
      rms_norm(x + o, gamma + go, y + o, n, eps);
    }
  }
  void hc_lo_post(float* lo, float* out, uint32_t n_lo, uint32_t n_tail, float scale,
                  uint32_t n_tokens) override {
    const uint32_t n_rows = n_lo + n_tail;
    for (uint32_t t = 0; t < n_tokens; ++t) {
      float* l = lo + static_cast<size_t>(t) * n_rows;
      float* o = out + static_cast<size_t>(t) * n_lo;
      for (uint32_t j = 0; j < n_lo; ++j) o[j] = silu(l[j] * scale);
      for (uint32_t j = 0; j < n_tail; ++j) l[n_lo + j] *= scale;
    }
  }
  void hc_mix(const float* xn, const float* gate, float* out, uint32_t hc, uint32_t n_embd,
              float scale, uint32_t n_tokens, bool fused = true) override {
    const size_t hc_dim = static_cast<size_t>(hc) * n_embd;
    for (uint32_t t = 0; t < n_tokens; ++t) {
      const float* xt = xn + t * hc_dim;
      const float* gt = gate + t * hc_dim;
      float* ot = out + static_cast<size_t>(t) * n_embd;
      for (uint32_t i = 0; i < n_embd; ++i) {
        float acc;
        if (fused) {
          acc = 0.0f;
          for (uint32_t c = 0; c < hc; ++c) {
            const size_t o = static_cast<size_t>(c) * n_embd + i;
            acc += xt[o] * sigmoid(gt[o]);
          }
        } else {
          acc = xt[i] * sigmoid(gt[i]);
          for (uint32_t c = 1; c < hc; ++c) {
            const size_t o = static_cast<size_t>(c) * n_embd + i;
            acc = acc + xt[o] * sigmoid(gt[o]);
          }
        }
        ot[i] = acc * scale;
      }
    }
  }
  void hc_combine(float* res, const float* block, const float* inject, uint32_t hc,
                  uint32_t n_embd, uint32_t n_tokens, uint32_t inj_stride) override {
    for (uint32_t t = 0; t < n_tokens; ++t) {
      const float* b = block + static_cast<uint64_t>(t) * n_embd;
      for (uint32_t c = 0; c < hc; ++c) {
        const float w = 2.0f * sigmoid(inject[static_cast<uint64_t>(t) * inj_stride + c]);
        float* r = res + (static_cast<uint64_t>(t) * hc + c) * n_embd;
        for (uint32_t i = 0; i < n_embd; ++i) r[i] += b[i] * w;
      }
    }
  }

  void deltanet_conv(const float* x, const float* kernel, float* window, float* out,
                     uint32_t channels, uint32_t ksize) override {
    const uint32_t w = ksize - 1;
    for (uint32_t c = 0; c < channels; ++c) {
      const float* k = kernel + static_cast<size_t>(c) * ksize;
      float* win = window + static_cast<size_t>(c) * w;
      float sum = 0.0f;
      for (uint32_t j = 0; j < w; ++j) sum += k[j] * win[j];
      sum += k[ksize - 1] * x[c];
      out[c] = silu(sum);
    }
    for (uint32_t c = 0; c < channels; ++c) {
      float* win = window + static_cast<size_t>(c) * w;
      for (uint32_t j = 0; j + 1 < w; ++j) win[j] = win[j + 1];
      win[w - 1] = x[c];
    }
  }

  void deltanet_step(const float* conv_out, const float* z, const float* ba,
                     const float* dt_bias, const float* a, const float* norm, float* ssm,
                     float* out, uint32_t nk, uint32_t nv, uint32_t S, float eps) override {
    const float* q_all = conv_out;
    const float* k_all = conv_out + static_cast<size_t>(S) * nk;
    const float* v_all = conv_out + 2 * static_cast<size_t>(S) * nk;
    const float inv_sqrt = 1.0f / std::sqrt(static_cast<float>(S));
    std::vector<float> delta(S);
    for (uint32_t h = 0; h < nv; ++h) {
      const uint32_t hk = h % nk;
      const float* q = q_all + static_cast<size_t>(hk) * S;
      const float* k = k_all + static_cast<size_t>(hk) * S;
      const float* v = v_all + static_cast<size_t>(h) * S;

      float qq = 0.0f, kk = 0.0f;
      for (uint32_t i = 0; i < S; ++i) {
        qq += q[i] * q[i];
        kk += k[i] * k[i];
      }
      const float q_inv = 1.0f / std::sqrt(qq + eps);
      const float k_inv = 1.0f / std::sqrt(kk + eps);

      float* M = ssm + static_cast<uint64_t>(h) * S * S;
      const float decay = std::exp(softplus(ba[nv + h] + dt_bias[h]) * a[h]);
      for (uint64_t i = 0; i < static_cast<uint64_t>(S) * S; ++i) M[i] *= decay;

      for (uint32_t j = 0; j < S; ++j) {
        float sum = 0.0f;
        for (uint32_t i = 0; i < S; ++i)
          sum += M[static_cast<uint64_t>(i) * S + j] * (k[i] * k_inv);
        delta[j] = (v[j] - sum) * sigmoid(ba[h]);
      }
      for (uint32_t j = 0; j < S; ++j) {
        const float d = delta[j];
        for (uint32_t i = 0; i < S; ++i)
          M[static_cast<uint64_t>(i) * S + j] += (k[i] * k_inv) * d;
      }

      float* o = out + static_cast<size_t>(h) * S;
      for (uint32_t j = 0; j < S; ++j) {
        float sum = 0.0f;
        for (uint32_t i = 0; i < S; ++i)
          sum += M[static_cast<uint64_t>(i) * S + j] * (q[i] * q_inv);
        o[j] = sum * inv_sqrt;
      }

      float ss = 0.0f;
      for (uint32_t j = 0; j < S; ++j) ss += o[j] * o[j];
      const float n_inv = 1.0f / std::sqrt(ss / static_cast<float>(S) + eps);
      const float* zz = z + static_cast<size_t>(h) * S;
      for (uint32_t j = 0; j < S; ++j) o[j] = o[j] * n_inv * norm[j] * sigmoid(zz[j]);
    }
  }

  uint32_t argmax_device(const float* x, uint32_t n) override {
    uint32_t best = 0;
    for (uint32_t i = 1; i < n; ++i) {
      if (x[i] > x[best]) best = i;
    }
    return best;
  }

  void fill_zero(void* p, size_t bytes) override { std::memset(p, 0, bytes); }

  void register_host(void*, size_t) override {}
  void unregister_host(void*) override {}
  bool is_device_addressable(const void*) const override { return true; }

 private:
  std::shared_ptr<std::atomic<uint64_t>> live_ = std::make_shared<std::atomic<uint64_t>>(0);
};

}  // namespace

std::unique_ptr<Backend> make_cpu_backend() {
  return std::unique_ptr<Backend>(new CpuBackend());
}

}  // namespace kllm
