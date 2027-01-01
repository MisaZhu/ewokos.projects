#include "kllm/dense.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

#include <cstdio>

#include "kllm/quant.hpp"

namespace kllm {

namespace {

const TensorInfo* need(const GGUFSet& set, const std::string& name) {
  const TensorInfo* t = set.find(name);
  if (!t) throw std::runtime_error("missing tensor " + name);
  return t;
}

float meta_f32_or(const GGUFSet& set, const std::string& key, float def) {
  const MetaValue* v = set.meta_arch(key);
  if (!v || v->is_array) return def;
  if (v->type == MetaType::FLOAT32 || v->type == MetaType::FLOAT64) {
    return static_cast<float>(v->f);
  }
  return def;
}


// Packed layouts expected by the KUDA IMMA kernels (same byte layout the
// projects/llm engine repacks at upload): 16-row groups with the block
// headers together and the quant words lane-interleaved.
void repack_q4k(uint8_t* dst, const uint8_t* src, int N, int K) {
  const int nb = K / 256;
  for (int rg = 0; rg < (N + 15) / 16; ++rg) {
    for (int b = 0; b < nb; ++b) {
      uint8_t* G = dst + (static_cast<size_t>(rg) * nb + b) * 2304;
      for (int g = 0; g < 16; ++g) {
        int r = rg * 16 + g;
        if (r >= N) r = N - 1;
        const uint8_t* s = src + (static_cast<size_t>(r) * nb + b) * 144;
        std::memcpy(G + g * 16, s, 16);
      }
      for (int p = 0; p < 4; ++p) {
        for (int half = 0; half < 2; ++half) {
          for (int g = 0; g < 8; ++g) {
            for (int t = 0; t < 4; ++t) {
              int r = rg * 16 + half * 8 + g;
              if (r >= N) r = N - 1;
              const int lane = g * 4 + t;
              std::memcpy(G + 256 + p * 512 + half * 256 + lane * 8,
                          src + (static_cast<size_t>(r) * nb + b) * 144 + 16 + p * 32 + t * 8, 8);
            }
          }
        }
      }
    }
  }
}

static uint64_t q6k_read64(const uint8_t* s) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(s[i]) << (8 * i);
  return v;
}

void repack_q6k(uint8_t* dst, const uint8_t* src, int N, int K) {
  const int nb = K / 256;
  for (int rg = 0; rg < (N + 15) / 16; ++rg) {
    for (int b = 0; b < nb; ++b) {
      uint8_t* G = dst + (static_cast<size_t>(rg) * nb + b) * 3360;
      for (int g = 0; g < 16; ++g) {
        int r = rg * 16 + g;
        if (r >= N) r = N - 1;
        const uint8_t* s = src + (static_cast<size_t>(r) * nb + b) * 210;
        const uint64_t lo = q6k_read64(s + 192);
        const uint64_t hi = q6k_read64(s + 200);
        std::memcpy(G + g * 16, &lo, 8);
        std::memcpy(G + g * 16 + 8, &hi, 8);
        std::memcpy(G + 256 + g * 2, s + 208, 2);
      }
      for (int nh = 0; nh < 2; ++nh) {
        for (int part = 0; part < 2; ++part) {
          for (int half = 0; half < 2; ++half) {
            for (int g = 0; g < 8; ++g) {
              for (int t = 0; t < 4; ++t) {
                int r = rg * 16 + half * 8 + g;
                if (r >= N) r = N - 1;
                const int lane = g * 4 + t;
                const uint8_t* s =
                    src + (static_cast<size_t>(r) * nb + b) * 210 + nh * 64 + part * 32 + t * 8;
                const uint64_t v = q6k_read64(s);
                std::memcpy(G + 288 + (nh * 2 + part) * 512 + half * 256 + lane * 8, &v, 8);
              }
            }
          }
        }
      }
      for (int nh = 0; nh < 2; ++nh) {
        for (int half = 0; half < 2; ++half) {
          for (int g = 0; g < 8; ++g) {
            for (int t = 0; t < 4; ++t) {
              int r = rg * 16 + half * 8 + g;
              if (r >= N) r = N - 1;
              const int lane = g * 4 + t;
              const uint8_t* s =
                  src + (static_cast<size_t>(r) * nb + b) * 210 + 128 + nh * 32 + t * 8;
              const uint64_t v = q6k_read64(s);
              std::memcpy(G + 2336 + nh * 512 + half * 256 + lane * 8, &v, 8);
            }
          }
        }
      }
    }
  }
}

void repack_q4k16(uint8_t* dst, const uint8_t* src, int N, int K) {
  const int nb = K / 256;
  const int ng = (N + 15) / 16;
  for (int rg = 0; rg < ng; ++rg) {
    for (int b = 0; b < nb; ++b) {
      uint8_t* G = dst + (static_cast<size_t>(rg) * nb + b) * 2304;
      for (int g = 0; g < 16; ++g) {
        int r = rg * 16 + g;
        if (r >= N) r = N - 1;
        std::memcpy(G + g * 144, src + (static_cast<size_t>(r) * nb + b) * 144, 144);
      }
    }
  }
}

void repack_q6k16(uint8_t* dst, const uint8_t* src, int N, int K) {
  const int nb = K / 256;
  const int ng = (N + 15) / 16;
  for (int rg = 0; rg < ng; ++rg) {
    for (int b = 0; b < nb; ++b) {
      uint8_t* G = dst + (static_cast<size_t>(rg) * nb + b) * 3360;
      for (int g = 0; g < 16; ++g) {
        int r = rg * 16 + g;
        if (r >= N) r = N - 1;
        std::memcpy(G + g * 210, src + (static_cast<size_t>(r) * nb + b) * 210, 210);
      }
    }
  }
}

}  // namespace

DenseEngine::DenseEngine(const std::vector<std::string>& shards, const DenseOptions& opt)
    : set_(GGUFSet::open(shards)), index_(TensorIndex::build(set_)) {
  cfg_.arch_name = set_.meta_str("general.architecture", "llama");
  if (cfg_.arch_name == "gemma4") {
    cfg_.arch = ModelArch::Gemma4;
    cfg_.neox_rope = true;
    cfg_.has_qk_norm = true;
    cfg_.embd_scale = true;
  } else if (cfg_.arch_name == "qwen3") {
    cfg_.arch = ModelArch::Qwen3;
    cfg_.neox_rope = true;
  } else if (cfg_.arch_name == "qwen2") {
    cfg_.arch = ModelArch::Qwen3;
    cfg_.neox_rope = true;
  }
  cfg_.n_embd = static_cast<uint32_t>(set_.meta_u64_arch("embedding_length", 0));
  cfg_.n_layer = static_cast<uint32_t>(set_.meta_u64_arch("block_count", 0));
  cfg_.n_head = static_cast<uint32_t>(set_.meta_u64_arch("attention.head_count", 0));
  cfg_.n_head_kv = static_cast<uint32_t>(set_.meta_u64_arch("attention.head_count_kv", cfg_.n_head));
  cfg_.head_dim = static_cast<uint32_t>(set_.meta_u64_arch("attention.key_length", 0));
  cfg_.n_ff = static_cast<uint32_t>(set_.meta_u64_arch("feed_forward_length", 0));
  cfg_.n_rot = static_cast<uint32_t>(set_.meta_u64_arch("rope.dimension_count", cfg_.head_dim));
  cfg_.n_ctx = opt.n_ctx;
  pack16_ = std::getenv("KLLM_PACK16") != nullptr;
  const MetaValue* eps = set_.meta_arch("attention.layer_norm_rms_epsilon");
  if (eps && (eps->type == MetaType::FLOAT32 || eps->type == MetaType::FLOAT64)) {
    cfg_.eps = static_cast<float>(eps->f);
  }
  const MetaValue* rb = set_.meta_arch("rope.freq_base");
  if (rb && (rb->type == MetaType::FLOAT32 || rb->type == MetaType::FLOAT64)) {
    cfg_.rope_base = static_cast<float>(rb->f);
  }
  cfg_.final_softcap = meta_f32_or(set_, "final_logit_softcapping", 0.0f);
  if (cfg_.arch == ModelArch::Gemma4) {
    cfg_.head_dim_swa =
        static_cast<uint32_t>(set_.meta_u64_arch("attention.key_length_swa", cfg_.head_dim / 2));
    cfg_.rope_base_swa = meta_f32_or(set_, "rope.freq_base_swa", 10000.0f);
    cfg_.sliding_window =
        static_cast<uint32_t>(set_.meta_u64_arch("attention.sliding_window", 0));
    cfg_.ple_dim =
        static_cast<uint32_t>(set_.meta_u64_arch("embedding_length_per_layer_input", 0));
    const uint32_t shared = static_cast<uint32_t>(
        set_.meta_u64_arch("attention.shared_kv_layers", 0));
    cfg_.producer_layers = shared < cfg_.n_layer ? cfg_.n_layer - shared : 0;
    cfg_.swa_layer.assign(cfg_.n_layer, 1);
    const MetaValue* pat = set_.meta_arch("attention.sliding_window_pattern");
    if (pat && pat->is_array && pat->arr.size() == cfg_.n_layer) {
      for (uint32_t i = 0; i < cfg_.n_layer; ++i) {
        cfg_.swa_layer[i] = (pat->arr[i].type == MetaType::BOOL) ? (pat->arr[i].b ? 1 : 0)
                                                                  : (pat->arr[i].u ? 1 : 0);
      }
    } else {
      for (uint32_t i = 0; i < cfg_.n_layer; ++i) cfg_.swa_layer[i] = (i % 6 == 5) ? 0 : 1;
    }
  }
  if (cfg_.head_dim == 0 && cfg_.n_head != 0) cfg_.head_dim = cfg_.n_embd / cfg_.n_head;
  if (cfg_.n_rot == 0) cfg_.n_rot = cfg_.head_dim;

  emb_tensor_ = need(set_, "token_embd.weight");
  out_norm_tensor_ = need(set_, "output_norm.weight");
  out_tensor_ = set_.find("output.weight");
  cfg_.tied_output = out_tensor_ == nullptr;
  if (!out_tensor_) out_tensor_ = emb_tensor_;
  if (emb_tensor_->dims.size() != 2 || out_tensor_->dims.size() != 2) {
    throw std::runtime_error("unexpected embedding/output tensor rank");
  }
  cfg_.n_embd = static_cast<uint32_t>(emb_tensor_->dims[0]);
  cfg_.n_vocab = static_cast<uint32_t>(emb_tensor_->dims[1]);
  if (cfg_.n_embd == 0 || cfg_.n_layer == 0 || cfg_.n_head == 0 || cfg_.n_head_kv == 0 ||
      cfg_.n_ff == 0 || cfg_.head_dim == 0 || (cfg_.n_head % cfg_.n_head_kv) != 0 ||
      (cfg_.n_rot % 2) != 0 || cfg_.n_rot > cfg_.head_dim) {
    throw std::runtime_error("dense model metadata missing or inconsistent");
  }
  if (cfg_.arch == ModelArch::Gemma4) {
    if (cfg_.head_dim_swa == 0 || cfg_.ple_dim == 0 || cfg_.producer_layers < 2 ||
        cfg_.producer_layers >= cfg_.n_layer) {
      throw std::runtime_error("gemma4 metadata missing or inconsistent");
    }
  }
  const uint32_t kv_dim = cfg_.n_head_kv * cfg_.head_dim;
  if (cfg_.n_embd % 256 != 0 || cfg_.n_ff % 256 != 0 || kv_dim % 256 != 0) {
    throw std::runtime_error("dense model dimensions must be multiples of 256 for K-quant matvec");
  }

  cfg_.has_rope_freqs = set_.find("rope_freqs.weight") != nullptr;

  WeightStoreOptions wopt;
  wopt.mmap = true;
#ifdef EWOKOS_BUILD
  // EwokOS has no page-cache file mapping; emulate it with a heap copy is too
  // large for many shards, so read tensors directly from the shard fds.
  wopt.mmap = false;
#endif
  wopt.direct_io = opt.direct_io;
  wopt.prefault_resident = opt.prefault_resident;
  store_ = WeightStore::open(set_, index_, wopt);
  cache_ = std::make_unique<TensorCache>(*store_);
  emb_ = std::make_unique<TokenEmbedding>(set_, *store_);

  if (cfg_.has_rope_freqs) {
    const TensorInfo& rf = *set_.find("rope_freqs.weight");
    if (rf.type != GGMLType::F32 || rf.dims.size() != 1 || rf.dims[0] != cfg_.n_rot / 2) {
      throw std::runtime_error("unexpected rope_freqs.weight shape");
    }
    const std::vector<uint8_t> raw = read_tensor_bytes(rf);
    const float* src = reinterpret_cast<const float*>(raw.data());
    cfg_.rope_freqs.assign(src, src + rf.dims[0]);
  }

  layers_.resize(cfg_.n_layer);
  for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
    const std::string p = "blk." + std::to_string(il) + ".";
    LayerWeights& lw = layers_[il];
    lw.attn_norm = need(set_, p + "attn_norm.weight");
    lw.q = need(set_, p + "attn_q.weight");
    lw.o = need(set_, p + "attn_output.weight");
    lw.ffn_norm = need(set_, p + "ffn_norm.weight");
    lw.gate = need(set_, p + "ffn_gate.weight");
    lw.up = need(set_, p + "ffn_up.weight");
    lw.down = need(set_, p + "ffn_down.weight");
    if (cfg_.arch == ModelArch::Gemma4) {
      const bool swa = cfg_.swa_layer[il] != 0;
      const uint32_t hd = swa ? cfg_.head_dim_swa : cfg_.head_dim;
      const uint32_t qd = cfg_.n_head * hd;
      const uint32_t kd = cfg_.n_head_kv * hd;
      const bool producer = il < cfg_.producer_layers;
      lw.q_norm = need(set_, p + "attn_q_norm.weight");
      lw.attn_post_norm = need(set_, p + "post_attention_norm.weight");
      lw.ffn_post_norm = need(set_, p + "post_ffw_norm.weight");
      lw.ple_gate = need(set_, p + "inp_gate.weight");
      lw.ple_proj = need(set_, p + "proj.weight");
      lw.ple_post_norm = need(set_, p + "post_norm.weight");
      lw.layer_scale = need(set_, p + "layer_output_scale.weight");
      if (producer) {
        lw.k = need(set_, p + "attn_k.weight");
        lw.v = need(set_, p + "attn_v.weight");
        lw.k_norm = need(set_, p + "attn_k_norm.weight");
      }
      const uint32_t LP = cfg_.n_layer * cfg_.ple_dim;
      if (lw.q->dims[0] != cfg_.n_embd || lw.q->dims[1] != qd ||
          lw.o->dims[0] != qd || lw.o->dims[1] != cfg_.n_embd ||
          lw.q_norm->dims[0] != hd ||
          lw.gate->dims[0] != cfg_.n_embd || lw.gate->dims[1] != cfg_.n_ff ||
          lw.up->dims[0] != cfg_.n_embd || lw.up->dims[1] != cfg_.n_ff ||
          lw.down->dims[0] != cfg_.n_ff || lw.down->dims[1] != cfg_.n_embd ||
          lw.ple_gate->dims[0] != cfg_.n_embd || lw.ple_gate->dims[1] != cfg_.ple_dim ||
          lw.ple_proj->dims[0] != cfg_.ple_dim || lw.ple_proj->dims[1] != cfg_.n_embd ||
          lw.attn_norm->dims[0] != cfg_.n_embd || lw.ffn_norm->dims[0] != cfg_.n_embd ||
          lw.attn_post_norm->dims[0] != cfg_.n_embd ||
          lw.ffn_post_norm->dims[0] != cfg_.n_embd ||
          lw.ple_post_norm->dims[0] != cfg_.n_embd || lw.layer_scale->dims[0] != 1 ||
          (producer && (lw.k->dims[0] != cfg_.n_embd || lw.k->dims[1] != kd ||
                        lw.v->dims[0] != cfg_.n_embd || lw.v->dims[1] != kd ||
                        lw.k_norm->dims[0] != hd))) {
        throw std::runtime_error("gemma4 layer " + std::to_string(il) +
                                 " tensor shapes disagree with metadata");
      }
      (void)LP;
    } else {
      lw.k = need(set_, p + "attn_k.weight");
      lw.v = need(set_, p + "attn_v.weight");
      if (cfg_.arch == ModelArch::Qwen3 || set_.find(p + "attn_q_norm.weight") != nullptr) {
        lw.q_norm = need(set_, p + "attn_q_norm.weight");
        lw.k_norm = need(set_, p + "attn_k_norm.weight");
        cfg_.has_qk_norm = true;
        if (lw.q_norm->dims[0] != cfg_.head_dim || lw.k_norm->dims[0] != cfg_.head_dim) {
          throw std::runtime_error("qk norm shape disagrees with head_dim");
        }
      }
      if (lw.q->dims[0] != cfg_.n_embd || lw.q->dims[1] != cfg_.n_head * cfg_.head_dim ||
          lw.k->dims[0] != cfg_.n_embd || lw.k->dims[1] != kv_dim ||
          lw.v->dims[0] != cfg_.n_embd || lw.v->dims[1] != kv_dim ||
          lw.o->dims[0] != cfg_.n_head * cfg_.head_dim || lw.o->dims[1] != cfg_.n_embd ||
          lw.gate->dims[0] != cfg_.n_embd || lw.gate->dims[1] != cfg_.n_ff ||
          lw.up->dims[0] != cfg_.n_embd || lw.up->dims[1] != cfg_.n_ff ||
          lw.down->dims[0] != cfg_.n_ff || lw.down->dims[1] != cfg_.n_embd) {
        throw std::runtime_error("layer " + std::to_string(il) +
                                 " tensor shapes disagree with metadata");
      }
    }
  }

  if (cfg_.arch == ModelArch::Gemma4) {
    const uint32_t LP = cfg_.n_layer * cfg_.ple_dim;
    ple_emb_tensor_ = need(set_, "per_layer_token_embd.weight");
    ple_model_proj_ = need(set_, "per_layer_model_proj.weight");
    ple_proj_norm_ = need(set_, "per_layer_proj_norm.weight");
    if (ple_emb_tensor_->dims.size() != 2 || ple_emb_tensor_->dims[0] != LP ||
        ple_emb_tensor_->dims[1] != cfg_.n_vocab) {
      throw std::runtime_error("unexpected per_layer_token_embd.weight shape");
    }
    if (ple_model_proj_->dims.size() != 2 || ple_model_proj_->dims[0] != cfg_.n_embd ||
        ple_model_proj_->dims[1] != LP) {
      throw std::runtime_error("unexpected per_layer_model_proj.weight shape");
    }
    if (ple_proj_norm_->dims.size() != 1 || ple_proj_norm_->dims[0] != cfg_.ple_dim) {
      throw std::runtime_error("unexpected per_layer_proj_norm.weight shape");
    }
    if (!cfg_.has_rope_freqs) throw std::runtime_error("gemma4 requires rope_freqs.weight");
    const BlockInfo bi = block_info(ple_emb_tensor_->type);
    if (!can_dequantize(ple_emb_tensor_->type) || (LP % bi.block_size) != 0) {
      throw std::runtime_error("gemma4 per_layer_token_embd type not usable on host");
    }
    ple_row_bytes_ = static_cast<uint64_t>(LP / bi.block_size) * bi.type_size;
    ple_row_buf_.resize(static_cast<size_t>(ple_row_bytes_));
    ple_host_.assign(LP, 0.0f);
    layer_scales_host_.resize(cfg_.n_layer);
    for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
      layer_scales_host_[il] = read_scalar_f32(*layers_[il].layer_scale);
    }
  }
  emb_host_.assign(cfg_.n_embd, 0.0f);
}

DenseEngine::~DenseEngine() = default;

bool DenseEngine::is_special(const TensorInfo& t) const {
  if (cfg_.arch != ModelArch::Gemma4) return false;
  if (t.type == GGMLType::BF16) return true;
  if (t.type == GGMLType::F32 && t.name.find("_norm.weight") != std::string::npos &&
      (cfg_.norm_plus_one || t.name == "per_layer_proj_norm.weight")) {
    return true;
  }
  return false;
}

bool DenseEngine::is_packed(const Backend& be, const TensorInfo& t) const {
  if (be.packed_weight(t.type) && t.dims.size() == 2 && (t.dims[0] % 256) == 0)
    return true;
  return pack16_ && be.kind() == DeviceKind::Kuda && t.dims.size() == 2 &&
         (t.dims[0] % 256) == 0 && (t.dims[1] % 16) == 0 &&
         (t.type == GGMLType::Q4_K || t.type == GGMLType::Q6_K) && !is_special(t);
}

std::vector<uint8_t> DenseEngine::read_tensor_bytes(const TensorInfo& t) const {
  std::vector<uint8_t> buf(static_cast<size_t>(t.nbytes));
  if (t.nbytes == 0) return buf;
  if (store_->mapped()) {
    std::memcpy(buf.data(), store_->tensor_data(t), static_cast<size_t>(t.nbytes));
  } else {
    store_->read(t.shard, t.file_offset, t.nbytes, buf.data());
  }
  return buf;
}

float DenseEngine::read_scalar_f32(const TensorInfo& t) const {
  if (t.type != GGMLType::F32 || t.nbytes < 4) throw std::runtime_error("bad scalar tensor");
  float v = 0.0f;
  if (store_->mapped()) {
    std::memcpy(&v, store_->tensor_data(t), sizeof(float));
  } else {
    store_->read(t.shard, t.file_offset, sizeof(float), &v);
  }
  return v;
}

void DenseEngine::repack_upload_tiled(Backend& be, const TensorInfo& t, Buffer& out,
                                      bool force16) {
  const uint64_t N = t.dims[1], K = t.dims[0];
  const uint64_t nb = K / 256;
  const uint64_t row_bytes = nb * (t.type == GGMLType::Q4_K ? 144 : 210);
  const uint64_t group_bytes = (t.type == GGMLType::Q4_K) ? 2304 : 3360;
  uint64_t tile = (8ull << 20) / row_bytes;
  tile = (tile / 16) * 16;
  if (tile < 16) tile = 16;
  if (tile > 4096) tile = 4096;
  std::vector<uint8_t> src, packed;
  for (uint64_t row = 0; row < N;) {
    const uint64_t nr = std::min<uint64_t>(tile, N - row);
    src.resize(static_cast<size_t>(nr * row_bytes));
    store_->read(t.shard, t.file_offset + row * row_bytes, nr * row_bytes, src.data());
    const uint64_t groups = (nr + 15) / 16;
    const size_t packed_bytes = static_cast<size_t>(groups * nb * group_bytes);
    packed.resize(packed_bytes);
    if (t.type == GGMLType::Q4_K) {
      if ((pack16_ || force16) && be.kind() == DeviceKind::Kuda)
        repack_q4k16(packed.data(), src.data(), static_cast<int>(nr), static_cast<int>(K));
      else
        repack_q4k(packed.data(), src.data(), static_cast<int>(nr), static_cast<int>(K));
    } else {
      if ((pack16_ || force16) && be.kind() == DeviceKind::Kuda)
        repack_q6k16(packed.data(), src.data(), static_cast<int>(nr), static_cast<int>(K));
      else
        repack_q6k(packed.data(), src.data(), static_cast<int>(nr), static_cast<int>(K));
    }
    const size_t dst_off = static_cast<size_t>((row / 16) * nb * group_bytes);
    be.copy_host_visible(static_cast<uint8_t*>(out.data()) + dst_off, packed.data(), packed_bytes);
    row += nr;
  }
}

bool DenseEngine::ensure_prefill_buffers(Backend& be, uint32_t T) {
  if (pf_be_ != &be) {
    pf_xb_.reset(); pf_normb_.reset(); pf_projb_.reset(); pf_qb_.reset();
    pf_attnb_.reset(); pf_ktb_.reset(); pf_vtb_.reset(); pf_gateb_.reset();
    pf_upb_.reset(); pf_hb_.reset(); pf_tokb_.reset();
    pf_be_ = &be;
    pf_cap_t_ = 0;
  }
  if (pf_cap_t_ >= T && pf_xb_ && pf_normb_ && pf_projb_ && pf_qb_ &&
      pf_attnb_ && pf_ktb_ && pf_vtb_ && pf_gateb_ && pf_upb_ && pf_hb_ &&
      pf_tokb_)
    return true;
  const uint32_t E = cfg_.n_embd;
  const uint32_t q_dim = cfg_.n_head * cfg_.head_dim;
  const uint32_t kv_dim = cfg_.n_head_kv * cfg_.head_dim;
  const uint32_t FF = cfg_.n_ff;
  const uint32_t cap = T;
  const size_t f4 = sizeof(float);
  auto xb = be.alloc(static_cast<size_t>(cap) * E * f4);
  auto normb = be.alloc(static_cast<size_t>(cap) * E * f4);
  auto projb = be.alloc(static_cast<size_t>(cap) * E * f4);
  auto qb = be.alloc(static_cast<size_t>(cap) * q_dim * f4);
  auto attnb = be.alloc(static_cast<size_t>(cap) * q_dim * f4);
  auto ktb = be.alloc(static_cast<size_t>(cap) * kv_dim * f4);
  auto vtb = be.alloc(static_cast<size_t>(cap) * kv_dim * f4);
  auto gateb = be.alloc(static_cast<size_t>(cap) * FF * f4);
  auto upb = be.alloc(static_cast<size_t>(cap) * FF * f4);
  auto hb = be.alloc(static_cast<size_t>(cap) * FF * f4);
  auto tokb = be.alloc(static_cast<size_t>(cap) * sizeof(int));
  if (!xb || !normb || !projb || !qb || !attnb || !ktb || !vtb || !gateb ||
      !upb || !hb || !tokb)
    return false;
  for (auto* bp : {&xb, &normb, &projb, &qb, &attnb, &ktb, &vtb, &gateb,
                   &upb, &hb, &tokb})
    if (*bp) be.fill_zero((*bp)->data(), (*bp)->size());
  pf_xb_ = std::move(xb); pf_normb_ = std::move(normb);
  pf_projb_ = std::move(projb); pf_qb_ = std::move(qb);
  pf_attnb_ = std::move(attnb); pf_ktb_ = std::move(ktb);
  pf_vtb_ = std::move(vtb); pf_gateb_ = std::move(gateb);
  pf_upb_ = std::move(upb); pf_hb_ = std::move(hb); pf_tokb_ = std::move(tokb);
  pf_cap_t_ = cap;
  return true;
}

void DenseEngine::prepare(Backend& be) {
  if (dev_.be == &be) return;
  if (pf_be_ != &be) {
    pf_xb_.reset(); pf_normb_.reset(); pf_projb_.reset(); pf_qb_.reset();
    pf_attnb_.reset(); pf_ktb_.reset(); pf_vtb_.reset(); pf_gateb_.reset();
    pf_upb_.reset(); pf_hb_.reset(); pf_tokb_.reset();
    pf_be_ = nullptr;
    pf_cap_t_ = 0;
  }
  dev_ = DeviceState{};
  kv_half_ = false;
  persist_checked_ = false;
  persist_ok_ = false;
  fused_checked_ = false;
  fused_ok_ = false;
  fused3_ok_ = false;
  packed_bufs_.clear();
  b16_.clear();
  packed_bytes_ = 0;
  packed_count_ = 0;
  extra_bufs_.clear();
  extra_bytes_ = 0;
  extra_count_ = 0;
  dev_.be = &be;
  const size_t f4 = sizeof(float);
  const uint32_t n_embd = cfg_.n_embd;
  dev_.x = be.alloc(static_cast<size_t>(n_embd) * f4);
  dev_.xn = be.alloc(static_cast<size_t>(n_embd) * f4);
  dev_.q = be.alloc(static_cast<size_t>(cfg_.n_head) * cfg_.head_dim * f4);
  dev_.attn = be.alloc(static_cast<size_t>(cfg_.n_head) * cfg_.head_dim * f4);
  dev_.proj = be.alloc(static_cast<size_t>(n_embd) * f4);
  dev_.gate = be.alloc(static_cast<size_t>(cfg_.n_ff) * f4);
  dev_.up = be.alloc(static_cast<size_t>(cfg_.n_ff) * f4);
  dev_.h = be.alloc(static_cast<size_t>(cfg_.n_ff) * f4);
  dev_.down = be.alloc(static_cast<size_t>(n_embd) * f4);
  dev_.logits = be.alloc(static_cast<size_t>(cfg_.n_vocab) * f4);
  if (cfg_.has_rope_freqs) {
    dev_.ff = be.alloc(cfg_.rope_freqs.size() * f4);
    be.copy_to_device(dev_.ff->data(), cfg_.rope_freqs.data(), cfg_.rope_freqs.size() * f4);
  }
  if (cfg_.arch != ModelArch::Gemma4 && cfg_.n_ctx > 0 && cfg_.head_dim <= 128u &&
      cfg_.head_dim > 0) {
    const uint32_t hd = cfg_.head_dim, half = hd / 2u;
    const size_t n = static_cast<size_t>(cfg_.n_ctx) * hd;
    std::vector<float> tab(n, 0.0f);
    for (uint32_t p = 0; p < cfg_.n_ctx; ++p) {
      for (uint32_t j = 0; j < half; ++j) {
        float freq = std::pow(cfg_.rope_base, -(float)(2 * j) / (float)hd);
        if (cfg_.has_rope_freqs && j < cfg_.rope_freqs.size())
          freq /= cfg_.rope_freqs[j];
        const float ang = static_cast<float>(p) * freq;
        tab[static_cast<size_t>(p) * hd + j] = std::cos(ang);
        tab[static_cast<size_t>(p) * hd + half + j] = std::sin(ang);
      }
    }
    dev_.ropecs = be.alloc(n * f4);
    if (dev_.ropecs) {
      be.copy_to_device(dev_.ropecs->data(), tab.data(), n * f4);
      be.set_rope_lut(dev_.ropecs->data(), cfg_.n_ctx, hd);
    }
  }
  bool want_kv_half = cfg_.arch == ModelArch::Llama && !cfg_.has_qk_norm &&
                      !cfg_.neox_rope && !cfg_.norm_plus_one &&
                      !cfg_.embd_scale && cfg_.sliding_window == 0 &&
                      cfg_.producer_layers == 0 && cfg_.ple_dim == 0 &&
                      (cfg_.head_dim == 64 || cfg_.head_dim == 128) &&
                      cfg_.n_rot == cfg_.head_dim &&
                      cfg_.n_head <= 32 && cfg_.n_embd <= 3072 &&
                      (cfg_.n_embd % 256) == 0 &&
                      be.dense_norm_fusion() && be.dense_qkv_rope_fusion() &&
                      !std::getenv("KLLM_KV_FP32") &&
                      !std::getenv("KLLM_PACK16") &&
                      !std::getenv("KLLM_PACK16_GEN") &&
                      !std::getenv("KLLM_V6_SEP") &&
                      !std::getenv("KLLM_QKV_SEP") &&
                      !std::getenv("KLLM_QKV3P");
  if (want_kv_half) {
    auto q4_ok = [&](const TensorInfo* t) {
      return t && t->type == GGMLType::Q4_K && !is_special(*t);
    };
    auto q46_ok = [&](const TensorInfo* t) {
      return t && (t->type == GGMLType::Q4_K || t->type == GGMLType::Q6_K) &&
             !is_special(*t);
    };
    auto f32_ok = [&](const TensorInfo* t) {
      return t && t->type == GGMLType::F32 && !is_special(*t);
    };
    for (const LayerWeights& lw : layers_) {
      if (!q4_ok(lw.q) || !q4_ok(lw.k) || !q46_ok(lw.v) || !q4_ok(lw.o) ||
          !q4_ok(lw.gate) || !q4_ok(lw.up) || !q46_ok(lw.down) ||
          !f32_ok(lw.attn_norm) || !f32_ok(lw.ffn_norm)) {
        want_kv_half = false;
        break;
      }
    }
  }
  kv_half_ = want_kv_half && be.set_kv_fp16(true);
  if (!kv_half_) be.set_kv_fp16(false);
  const size_t kv_elem_bytes = kv_half_ ? 2u : f4;
  if (std::getenv("KLLM_DBG"))
    std::fprintf(stderr, "dbg kv_half=%d elem=%zu want=%d\n", (int)kv_half_,
                 kv_elem_bytes, (int)want_kv_half);
  dev_.kcache.clear();
  dev_.vcache.clear();
  dev_.kcache.reserve(cfg_.n_layer);
  dev_.vcache.reserve(cfg_.n_layer);
  if (cfg_.arch == ModelArch::Gemma4) {
    const uint32_t LP = cfg_.n_layer * cfg_.ple_dim;
    dev_.xn2 = be.alloc(static_cast<size_t>(n_embd) * f4);
    dev_.ple_val = be.alloc(static_cast<size_t>(LP) * f4);
    dev_.ple_u = be.alloc(static_cast<size_t>(LP) * f4);
    dev_.ones = be.alloc(static_cast<size_t>(cfg_.head_dim) * f4);
    std::vector<float> ones(cfg_.head_dim, 1.0f);
    be.copy_host_visible(dev_.ones->data(), ones.data(), ones.size() * f4);
    dev_.zero = be.alloc(static_cast<size_t>(n_embd) * f4);
    std::vector<float> zeros(n_embd, 0.0f);
    be.copy_host_visible(dev_.zero->data(), zeros.data(), zeros.size() * f4);
    if (ple_row_bytes_ > 0) dev_.ple_raw = be.alloc(static_cast<size_t>(ple_row_bytes_));
    dev_.layer_scales = be.alloc(static_cast<size_t>(cfg_.n_layer) * f4);
    be.copy_host_visible(dev_.layer_scales->data(), layer_scales_host_.data(),
                         layer_scales_host_.size() * f4);
    for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
      if (il < cfg_.producer_layers) {
        const uint32_t hd = cfg_.swa_layer[il] ? cfg_.head_dim_swa : cfg_.head_dim;
        const size_t kv_bytes =
            static_cast<size_t>(cfg_.n_ctx) * cfg_.n_head_kv * hd * f4;
        dev_.kcache.push_back(be.alloc(kv_bytes));
        dev_.vcache.push_back(be.alloc(kv_bytes));
        if (dev_.kcache.back()) be.fill_zero(dev_.kcache.back()->data(), kv_bytes);
        if (dev_.vcache.back()) be.fill_zero(dev_.vcache.back()->data(), kv_bytes);
      } else {
        dev_.kcache.push_back(nullptr);
        dev_.vcache.push_back(nullptr);
      }
    }
  } else {
    const size_t kv_bytes =
        static_cast<size_t>(cfg_.n_ctx) * cfg_.n_head_kv * cfg_.head_dim * kv_elem_bytes;
    for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
      dev_.kcache.push_back(be.alloc(kv_bytes));
      dev_.vcache.push_back(be.alloc(kv_bytes));
      if (dev_.kcache.back()) be.fill_zero(dev_.kcache.back()->data(), kv_bytes);
      if (dev_.vcache.back()) be.fill_zero(dev_.vcache.back()->data(), kv_bytes);
    }
  }

  dev_.orin_fused = false;
  if (be.dense_gemv_fusion() && cfg_.arch != ModelArch::Gemma4 &&
      cfg_.n_embd >= 256 && cfg_.n_embd <= 2560 &&
      (cfg_.n_embd % 256u) == 0 && (cfg_.n_ff % 256u) == 0 &&
      cfg_.n_rot == cfg_.head_dim && (cfg_.head_dim % 2u) == 0) {
    bool ok = true;
    auto f32_ok = [&](const TensorInfo* t) {
      return t && t->type == GGMLType::F32 && !is_special(*t);
    };
    auto q4_ok = [&](const TensorInfo* t) {
      return t && t->type == GGMLType::Q4_K && is_packed(be, *t) && !is_special(*t);
    };
    auto q46_ok = [&](const TensorInfo* t) {
      return t && (t->type == GGMLType::Q4_K || t->type == GGMLType::Q6_K) &&
             is_packed(be, *t) && !is_special(*t);
    };
    if (cfg_.has_qk_norm) {
      if (cfg_.neox_rope == false) {
        /* rms_rope_qk supports both orders, so only require qk norms. */
      }
    } else if (cfg_.neox_rope) {
      ok = false;
    }
    for (const LayerWeights& lw : layers_) {
      if (!q4_ok(lw.q) || !q4_ok(lw.k) || !q46_ok(lw.v) || !q46_ok(lw.o) ||
          !q4_ok(lw.gate) || !q4_ok(lw.up) || !q46_ok(lw.down) ||
          !f32_ok(lw.attn_norm) || !f32_ok(lw.ffn_norm) ||
          (cfg_.has_qk_norm && (!f32_ok(lw.q_norm) || !f32_ok(lw.k_norm)))) {
        ok = false;
        break;
      }
    }
    if (ok && !cfg_.has_qk_norm) {
      const uint32_t hd = cfg_.head_dim;
      const uint32_t nctx = cfg_.n_ctx;
      if (nctx == 0) {
        ok = false;
      } else {
        std::vector<float> tab(static_cast<size_t>(nctx) * hd);
        const uint32_t half = hd / 2;
        for (uint32_t p = 0; p < nctx; ++p) {
          for (uint32_t j = 0; j < half; ++j) {
            float freq = std::pow(cfg_.rope_base, -(float)(2 * j) / (float)hd);
            if (cfg_.has_rope_freqs && j < cfg_.rope_freqs.size())
              freq /= cfg_.rope_freqs[j];
            const float ang = static_cast<float>(p) * freq;
            tab[static_cast<size_t>(p) * hd + 2 * j] = std::cos(ang);
            tab[static_cast<size_t>(p) * hd + 2 * j + 1] = std::sin(ang);
          }
        }
        if (!be.set_rope_table(tab.data(), tab.size())) ok = false;
      }
    }
    dev_.orin_fused = ok;
  }
}

void DenseEngine::prepare_persist(Backend& be) {
  persist_ok_ = false;
  if (!be.llama_persist_supported()) return;
  if (cfg_.arch != ModelArch::Llama || cfg_.has_qk_norm || cfg_.neox_rope ||
      cfg_.norm_plus_one || cfg_.embd_scale || cfg_.sliding_window != 0 ||
      cfg_.producer_layers != 0 || cfg_.ple_dim != 0)
    return;
  if (cfg_.n_embd != 2048 || cfg_.n_layer != 16 || cfg_.n_head != 32 ||
      cfg_.n_head_kv != 8 || cfg_.head_dim != 64 || cfg_.n_ff != 8192 ||
      cfg_.n_rot != 64 || layers_.size() != 16)
    return;
  auto q4_ok = [&](const TensorInfo* t) {
    return t && t->type == GGMLType::Q4_K && !is_packed(be, *t) && !is_special(*t);
  };
  auto q46_ok = [&](const TensorInfo* t) {
    return t && (t->type == GGMLType::Q4_K || t->type == GGMLType::Q6_K) &&
           !is_packed(be, *t) && !is_special(*t);
  };
  auto f32_ok = [&](const TensorInfo* t) {
    return t && t->type == GGMLType::F32 && !is_special(*t);
  };
  for (const LayerWeights& lw : layers_) {
    if (!q4_ok(lw.q) || !q4_ok(lw.k) || !q46_ok(lw.v) || !q4_ok(lw.o) ||
        !q4_ok(lw.gate) || !q4_ok(lw.up) || !q46_ok(lw.down) ||
        !f32_ok(lw.attn_norm) || !f32_ok(lw.ffn_norm))
      return;
  }
  auto addr = [&](const void* ptr) -> uint64_t {
    return ptr ? be.device_address(ptr) : 0;
  };
  const uint64_t ax = addr(dev_.x->data());
  const uint64_t aq = addr(dev_.q->data());
  const uint64_t aa = addr(dev_.attn->data());
  const uint64_t ah = addr(dev_.h->data());
  if (!ax || !aq || !aa || !ah) return;
  const uint64_t aff = dev_.ff ? addr(dev_.ff->data()) : 0;
  if (dev_.ff && !aff) return;
  std::vector<uint64_t> d(16 + 16u * 16u, 0);
  d[0] = ax;
  d[1] = aq;
  d[2] = aa;
  d[3] = ah;
  d[4] = aff;
  for (uint32_t il = 0; il < 16; ++il) {
    const LayerWeights& lw = layers_[il];
    const uint64_t base = 16u + il * 16u;
    const uint64_t an = addr(weight(be, *lw.attn_norm));
    const uint64_t wq = addr(weight(be, *lw.q));
    const uint64_t wk = addr(weight(be, *lw.k));
    const uint64_t wv = addr(weight(be, *lw.v));
    const uint64_t wo = addr(weight(be, *lw.o));
    const uint64_t fn = addr(weight(be, *lw.ffn_norm));
    const uint64_t wg = addr(weight(be, *lw.gate));
    const uint64_t wu = addr(weight(be, *lw.up));
    const uint64_t wd = addr(weight(be, *lw.down));
    const uint64_t kc = addr(dev_.kcache[il]->data());
    const uint64_t vc = addr(dev_.vcache[il]->data());
    if (!an || !wq || !wk || !wv || !wo || !fn || !wg || !wu || !wd ||
        !kc || !vc)
      return;
    d[base + 0] = an;
    d[base + 1] = wq;
    d[base + 2] = wk;
    d[base + 3] = wv;
    d[base + 4] = wo;
    d[base + 5] = fn;
    d[base + 6] = wg;
    d[base + 7] = wu;
    d[base + 8] = wd;
    d[base + 9] = kc;
    d[base + 10] = vc;
    uint64_t flags = 0;
    if (lw.v->type == GGMLType::Q4_K) flags |= 1u;
    if (lw.down->type == GGMLType::Q4_K) flags |= 2u;
    d[base + 11] = flags;
  }
  const size_t nbar = 2048;
  dev_.pbar = be.alloc(nbar * sizeof(uint32_t));
  std::vector<uint32_t> zb(nbar, 0);
  be.copy_host_visible(dev_.pbar->data(), zb.data(), nbar * sizeof(uint32_t));
  const uint64_t ab = addr(dev_.pbar->data());
  if (!ab) {
    dev_.pbar.reset();
    return;
  }
  d[5] = ab;
  dev_.pdesc = be.alloc(d.size() * sizeof(uint64_t));
  be.copy_host_visible(dev_.pdesc->data(), d.data(), d.size() * sizeof(uint64_t));
  if (!addr(dev_.pdesc->data())) {
    dev_.pdesc.reset();
    dev_.pbar.reset();
    return;
  }
  be.set_persist_output(
      out_norm_tensor_ ? weight(be, *out_norm_tensor_) : nullptr,
      out_tensor_ ? weight(be, *out_tensor_) : nullptr,
      dev_.logits ? dev_.logits->data() : nullptr,
      dev_.xn ? dev_.xn->data() : nullptr,
      dev_.proj ? dev_.proj->data() : nullptr,
      dev_.gate ? dev_.gate->data() : nullptr,
      dev_.up ? dev_.up->data() : nullptr,
      dev_.down ? dev_.down->data() : nullptr,
      dev_.ropecs ? dev_.ropecs->data() : nullptr,
      dev_.pbar ? dev_.pbar->data() : nullptr,
      cfg_.n_vocab);
  persist_ok_ = true;
}

const void* DenseEngine::weight(Backend& be, const TensorInfo& t) {
  auto eit = extra_bufs_.find(&t);
  if (eit != extra_bufs_.end()) return eit->second->data();
  if (is_special(t)) {
    if (t.type == GGMLType::BF16 && be.has_matvec(GGMLType::BF16)) {
      return cache_->get(be, t);
    }
    std::vector<uint8_t> raw = read_tensor_bytes(t);
    uint64_t bytes = t.nbytes;
    if (t.type == GGMLType::F32) {
      float* fp = reinterpret_cast<float*>(raw.data());
      const size_t n = static_cast<size_t>(t.nbytes / 4);
      if (cfg_.norm_plus_one) {
        for (size_t i = 0; i < n; ++i) fp[i] += 1.0f;
      }
      if (t.name == "per_layer_proj_norm.weight") {
        for (size_t i = 0; i < n; ++i) fp[i] *= 0.7071067811865475244f;
      }
    } else if (t.type == GGMLType::BF16) {
      const size_t n = static_cast<size_t>(t.nbytes / 2);
      const uint16_t* h = reinterpret_cast<const uint16_t*>(raw.data());
      std::vector<uint8_t> outb(n * sizeof(float));
      float* fp = reinterpret_cast<float*>(outb.data());
      for (size_t i = 0; i < n; ++i) {
        const uint32_t bits = static_cast<uint32_t>(h[i]) << 16;
        std::memcpy(&fp[i], &bits, sizeof(float));
      }
      raw.swap(outb);
      bytes = static_cast<uint64_t>(n) * sizeof(float);
    } else {
      throw std::runtime_error("unhandled special tensor " + t.name);
    }
    std::unique_ptr<Buffer> buf = be.alloc(static_cast<size_t>(bytes));
    be.copy_host_visible(buf->data(), raw.data(), static_cast<size_t>(bytes));
    const void* ptr = buf->data();
    extra_bytes_ += bytes;
    ++extra_count_;
    extra_bufs_.emplace(&t, std::move(buf));
    return ptr;
  }
  if (!is_packed(be, t)) return cache_->get(be, t);
  auto it = packed_bufs_.find(&t);
  if (it != packed_bufs_.end()) return it->second->data();
  const uint64_t N = t.dims[1], K = t.dims[0];
  const size_t group_bytes = (t.type == GGMLType::Q4_K) ? 2304 : 3360;
  const size_t nb = static_cast<size_t>(K / 256);
  const size_t groups = static_cast<size_t>((N + 15) / 16);
  const size_t bytes = groups * nb * group_bytes;
  const bool b16dbg = std::getenv("KLLM_DBG") != nullptr;
  if (b16dbg) std::fprintf(stderr, "dbg pack %s bytes=%llu\n", t.name.c_str(),
                           (unsigned long long)bytes);
  std::unique_ptr<Buffer> buf = be.alloc(bytes);
  if (!buf) { std::fprintf(stderr, "dbg pack alloc failed %s\n", t.name.c_str()); return nullptr; }
  if (!store_->mapped()) {
    repack_upload_tiled(be, t, *buf);
    if (b16dbg) std::fprintf(stderr, "dbg tiled %s ok\n", t.name.c_str());
  } else {
    std::vector<uint8_t> tmp(bytes);
    if (store_->mapped()) {
      const uint8_t* src = static_cast<const uint8_t*>(store_->tensor_data(t));
      if (t.type == GGMLType::Q4_K) {
        if (pack16_ && be.kind() == DeviceKind::Kuda)
          repack_q4k16(tmp.data(), src, static_cast<int>(N), static_cast<int>(K));
        else
          repack_q4k(tmp.data(), src, static_cast<int>(N), static_cast<int>(K));
      } else {
        if (pack16_ && be.kind() == DeviceKind::Kuda)
          repack_q6k16(tmp.data(), src, static_cast<int>(N), static_cast<int>(K));
        else
          repack_q6k(tmp.data(), src, static_cast<int>(N), static_cast<int>(K));
      }
    } else {
      std::vector<uint8_t> raw = read_tensor_bytes(t);
      if (t.type == GGMLType::Q4_K) {
        if (pack16_ && be.kind() == DeviceKind::Kuda)
          repack_q4k16(tmp.data(), raw.data(), static_cast<int>(N), static_cast<int>(K));
        else
          repack_q4k(tmp.data(), raw.data(), static_cast<int>(N), static_cast<int>(K));
      } else {
        if (pack16_ && be.kind() == DeviceKind::Kuda)
          repack_q6k16(tmp.data(), raw.data(), static_cast<int>(N), static_cast<int>(K));
        else
          repack_q6k(tmp.data(), raw.data(), static_cast<int>(N), static_cast<int>(K));
      }
    }
    be.copy_host_visible(buf->data(), tmp.data(), bytes);
  }
  if (b16dbg) std::fprintf(stderr, "dbg packed %s ok\n", t.name.c_str());
  const void* ptr = buf->data();
  packed_bytes_ += bytes;
  ++packed_count_;
  packed_bufs_.emplace(&t, std::move(buf));
  return ptr;
}

void DenseEngine::matvec(Backend& be, const TensorInfo& t, const void* x, void* y, uint64_t rows,
                         uint64_t cols) {
  const void* w = weight(be, t);
  if (is_packed(be, t)) {
    be.matvec_packed(t.type, w, x, y, rows, cols);
  } else if (is_special(t) && t.type == GGMLType::BF16 &&
             !be.has_matvec(GGMLType::BF16)) {
    be.matvec_device(GGMLType::F32, w, x, y, rows, cols);
  } else {
    be.matvec_device(t.type, w, x, y, rows, cols);
  }
}

void DenseEngine::preload(Backend& be) {
  prepare(be);
  std::vector<const TensorInfo*> all;
  all.reserve(4 + layers_.size() * 18);
  all.push_back(emb_tensor_);
  all.push_back(out_norm_tensor_);
  if (!cfg_.tied_output) all.push_back(out_tensor_);
  if (cfg_.arch == ModelArch::Gemma4) {
    all.push_back(ple_model_proj_);
    all.push_back(ple_proj_norm_);
  }
  for (const LayerWeights& lw : layers_) {
    all.push_back(lw.attn_norm);
    all.push_back(lw.q);
    all.push_back(lw.k);
    all.push_back(lw.v);
    all.push_back(lw.o);
    all.push_back(lw.q_norm);
    all.push_back(lw.k_norm);
    all.push_back(lw.ffn_norm);
    all.push_back(lw.gate);
    all.push_back(lw.up);
    all.push_back(lw.down);
    if (cfg_.arch == ModelArch::Gemma4) {
      all.push_back(lw.attn_post_norm);
      all.push_back(lw.ffn_post_norm);
      all.push_back(lw.ple_gate);
      all.push_back(lw.ple_proj);
      all.push_back(lw.ple_post_norm);
    }
  }
  const bool head16_plan = !pack16_ && cfg_.tied_output &&
                           out_tensor_ && out_tensor_->type == GGMLType::Q6_K &&
                           out_tensor_->dims.size() == 2 &&
                           (out_tensor_->dims[0] % 256) == 0 &&
                           (out_tensor_->dims[1] % 16) == 0 && be.has_head_pack16();
  std::vector<const TensorInfo*> raw;
  raw.reserve(all.size());
  for (const TensorInfo* tp : all) {
    if (tp == nullptr) continue;
    if (head16_plan && tp == out_tensor_) continue;
    if (is_packed(be, *tp) || is_special(*tp)) continue;
    raw.push_back(tp);
  }
  cache_->preload(be, raw);
  for (const TensorInfo* tp : all) {
    if (tp == nullptr) continue;
    if (head16_plan && tp == out_tensor_) continue;
    if (is_packed(be, *tp) || is_special(*tp)) weight(be, *tp);
  }
  if (!pack16_ && std::getenv("KLLM_B16")) {
    const bool gateonly = std::getenv("KLLM_B16_GATEONLY") != nullptr;
    const bool pg = gateonly || std::getenv("KLLM_B16_GATEPACK") != nullptr;
    for (const LayerWeights& lw : layers_) {
      const TensorInfo* ts[7] = {
          gateonly ? nullptr : lw.q, gateonly ? nullptr : lw.k,
          gateonly ? nullptr : lw.v, gateonly ? nullptr : lw.o,
          pg ? lw.gate : nullptr, pg ? lw.up : nullptr,
          gateonly ? nullptr : lw.down};
      for (const TensorInfo* tp : ts) {
        if (!tp || tp->dims.size() != 2) continue;
        const GGMLType ty = tp->type;
        if (ty != GGMLType::Q4_K && ty != GGMLType::Q6_K) continue;
        if (std::getenv("KLLM_B16_Q4ONLY") && ty != GGMLType::Q4_K) continue;
        if (std::getenv("KLLM_B16_Q6ONLY") && ty != GGMLType::Q6_K) continue;
        const uint64_t rows = tp->dims[1], cols = tp->dims[0];
        if ((cols % 256u) != 0 || (rows % 16u) != 0) continue;
        if (packed_bufs_.find(tp) != packed_bufs_.end()) continue;
        std::unique_ptr<Buffer> buf = be.alloc(static_cast<size_t>(tp->nbytes));
        if (!buf) continue;
        repack_upload_tiled(be, *tp, *buf, true);
        const void* p = buf->data();
        packed_bufs_.emplace(tp, std::move(buf));
        b16_[tp] = p;
      }
    }
    be.synchronize();
  }
  if (head16_plan && !dev_.out_packed) {
    const uint64_t N = out_tensor_->dims[1], K = out_tensor_->dims[0];
    const size_t nb = static_cast<size_t>(K / 256);
    const size_t groups = static_cast<size_t>(N / 16);
    const size_t total_bytes = groups * nb * 3360;
    auto buf = be.alloc(total_bytes);
    if (buf) {
      const uint64_t row_bytes = nb * 210;
      const uint64_t tile = 4096;
      std::vector<uint8_t> src, packed;
      bool ok = true;
      for (uint64_t row = 0; row < N;) {
        const uint64_t nr = std::min<uint64_t>(tile, N - row);
        src.resize(static_cast<size_t>(nr * row_bytes));
        if (store_->mapped()) {
          std::memcpy(src.data(),
                      static_cast<const uint8_t*>(store_->tensor_data(*out_tensor_)) +
                          row * row_bytes,
                      src.size());
        } else {
          store_->read(out_tensor_->shard,
                       out_tensor_->file_offset + row * row_bytes, src.size(),
                       src.data());
        }
        const size_t pb = static_cast<size_t>((nr / 16) * nb * 3360);
        packed.resize(pb);
        repack_q6k16(packed.data(), src.data(), static_cast<int>(nr),
                     static_cast<int>(K));
        be.copy_host_visible(static_cast<uint8_t*>(buf->data()) +
                                 (row / 16) * nb * 3360,
                             packed.data(), pb);
        row += nr;
      }
      if (ok) dev_.out_packed = std::move(buf);
    }
  }
  if (!persist_checked_) {
    prepare_persist(be);
    persist_checked_ = true;
  }
  if (cfg_.arch == ModelArch::Llama && cfg_.n_ctx > 0 &&
      (cfg_.head_dim == 64 || cfg_.head_dim == 128) &&
      cfg_.n_rot == cfg_.head_dim && be.has_prefill_batch()) {
    const uint32_t cap = cfg_.n_ctx < 512u ? cfg_.n_ctx : 512u;
    ensure_prefill_buffers(be, cap);
    const uint32_t maxcols = cfg_.n_ff > cfg_.n_embd ? cfg_.n_ff : cfg_.n_embd;
    be.prefill_reserve_scratch(static_cast<size_t>(cap) * maxcols * 2u,
                               static_cast<size_t>(cap) * cfg_.n_embd * 4u * 4u);
    if (dev_.out_packed && pf_xb_ && pf_tokb_)
      be.embed_rows_q6k16(dev_.out_packed->data(),
                          static_cast<const int*>(pf_tokb_->data()),
                          static_cast<float*>(pf_xb_->data()), 1, cfg_.n_embd);
  }
  be.synchronize();
}

void DenseEngine::forward_token_fused(Backend& be) {
  const uint32_t E = cfg_.n_embd;
  const uint32_t H = cfg_.n_head;
  const uint32_t KV = cfg_.n_head_kv;
  const uint32_t hd = cfg_.head_dim;
  const uint32_t QD = H * hd;
  const uint32_t KD = KV * hd;
  const uint32_t FF = cfg_.n_ff;
  const uint32_t L = cfg_.n_layer;
  const float eps = cfg_.eps;
  const float scale = 1.0f / std::sqrt(static_cast<float>(hd));
  float* x = static_cast<float*>(dev_.x->data());
  float* xn = static_cast<float*>(dev_.xn->data());
  float* q = static_cast<float*>(dev_.q->data());
  float* attn = static_cast<float*>(dev_.attn->data());
  float* proj = static_cast<float*>(dev_.proj->data());
  float* h = static_cast<float*>(dev_.h->data());
  float* down = static_cast<float*>(dev_.down->data());
  const float* ff = dev_.ff ? static_cast<const float*>(dev_.ff->data()) : nullptr;
  const uint32_t pos = pos_;

  for (uint32_t il = 0; il < L; ++il) {
    const LayerWeights& lw = layers_[il];
    float* kc = static_cast<float*>(dev_.kcache[il]->data());
    float* vc = static_cast<float*>(dev_.vcache[il]->data());
    const size_t row_off = static_cast<size_t>(pos) * KD;
    const float* attn_gamma = static_cast<const float*>(weight(be, *lw.attn_norm));
    const void* wq = weight(be, *lw.q);
    const void* wk = weight(be, *lw.k);
    const void* wv = weight(be, *lw.v);
    const bool qk_norm = cfg_.has_qk_norm && lw.q_norm && lw.k_norm;
    if (il == 0) {
      be.rms_norm_grouped(x, attn_gamma, xn, 1, E, eps, 1);
      if (!be.matvec_qkv_packed(wq, q, QD, wk, kc + row_off, KD, wv, vc + row_off, KD,
                                lw.q->type, lw.k->type, lw.v->type, xn, E)) {
        throw std::runtime_error("fused decode: layer0 qkv failed");
      }
      if (qk_norm) {
        const float* qn = static_cast<const float*>(weight(be, *lw.q_norm));
        const float* kn = static_cast<const float*>(weight(be, *lw.k_norm));
        if (!be.rms_rope_qk_fused(q, H, H, qn, kc + row_off, KV, KV, kn, hd, pos,
                                  cfg_.rope_base, ff, cfg_.neox_rope, eps)) {
          throw std::runtime_error("fused decode: layer0 rms_rope failed");
        }
      } else if (!be.rope_qk_fused(q, H, kc + row_off, KV, hd, pos, cfg_.rope_base, ff,
                                   cfg_.neox_rope)) {
        throw std::runtime_error("fused decode: layer0 rope failed");
      }
    } else {
      if (!be.matvec_qkv_add_norm(wq, q, QD, wk, kc + row_off, KD, wv, vc + row_off, KD,
                                  lw.q->type, lw.k->type, lw.v->type,
                                  xn, down, x, attn_gamma, E, eps, pos, hd, !qk_norm)) {
        throw std::runtime_error("fused decode: qkv_an failed");
      }
      if (qk_norm) {
        const float* qn = static_cast<const float*>(weight(be, *lw.q_norm));
        const float* kn = static_cast<const float*>(weight(be, *lw.k_norm));
        if (!be.rms_rope_qk_fused(q, H, H, qn, kc + row_off, KV, KV, kn, hd, pos,
                                  cfg_.rope_base, ff, cfg_.neox_rope, eps)) {
          throw std::runtime_error("fused decode: rms_rope failed");
        }
      }
    }

    be.gqa_decode(q, kc, vc, pos + 1, H, KV, hd, scale, attn);
    be.matvec_packed(lw.o->type, weight(be, *lw.o), attn, proj, E, QD);
    if (!be.matvec_ffn_add_norm_silu(weight(be, *lw.gate), weight(be, *lw.up), h, FF,
                                     x, proj, xn,
                                     static_cast<const float*>(weight(be, *lw.ffn_norm)),
                                     E, eps, false)) {
      throw std::runtime_error("fused decode: ffn_an failed");
    }
    be.matvec_packed(lw.down->type, weight(be, *lw.down), h, down, E, FF);
  }

  const float* out_norm = static_cast<const float*>(weight(be, *out_norm_tensor_));
  if (!be.add_rms_norm_to(xn, down, x, out_norm, proj, E, eps)) {
    throw std::runtime_error("fused decode: final norm failed");
  }
}

void DenseEngine::forward_token(Backend& be, uint32_t token, const int* dev_row,
                                bool emb_ready) {
  if (cfg_.arch == ModelArch::Gemma4) {
    forward_token_gemma(be, token);
    return;
  }
  if (std::getenv("KLLM_STRICT_DECODE")) be.set_strict_order(true);
  else be.set_strict_order(false);
  prepare(be);
  if (!persist_checked_) {
    prepare_persist(be);
    persist_checked_ = true;
  }
  if (pos_ >= cfg_.n_ctx) throw std::runtime_error("context full");
  if (!dev_row && token >= cfg_.n_vocab) throw std::out_of_range("token id out of range");
  const uint32_t n_embd = cfg_.n_embd;
  const uint32_t q_dim = cfg_.n_head * cfg_.head_dim;
  const uint32_t kv_dim = cfg_.n_head_kv * cfg_.head_dim;
  const uint32_t hd = cfg_.head_dim;
  const size_t f4 = sizeof(float);

  bool gpu_emb = emb_ready;
  if (!emb_ready && emb_tensor_ && emb_tensor_->type == GGMLType::Q6_K &&
      emb_tensor_->dims.size() == 2 && (cfg_.n_embd % 256u) == 0 &&
      !is_special(*emb_tensor_)) {
    if (dev_.out_packed && cfg_.tied_output) {
      const void* wemb = dev_.out_packed->data();
      if (dev_row) {
        if (be.embed_row_q6k16_dev(wemb, dev_row, static_cast<float*>(dev_.x->data()),
                                   n_embd))
          gpu_emb = true;
      } else if (be.embed_row_q6k16(wemb, token, static_cast<float*>(dev_.x->data()),
                                    n_embd)) {
        gpu_emb = true;
      }
    } else {
      const void* wemb = weight(be, *emb_tensor_);
      if (dev_row) {
        if (be.embed_row_q6k_dev(wemb, dev_row, static_cast<float*>(dev_.x->data()),
                                 n_embd))
          gpu_emb = true;
      } else if (be.embed_row_q6k(wemb, token, static_cast<float*>(dev_.x->data()),
                                  n_embd)) {
        gpu_emb = true;
      }
    }
  }
  if (!gpu_emb && !emb_ready && emb_tensor_ && emb_tensor_->type == GGMLType::NVFP4 &&
      emb_tensor_->dims.size() == 2 && (cfg_.n_embd % 256u) == 0 &&
      !is_special(*emb_tensor_) && !std::getenv("KLLM_NO_NVFP4_EMBED")) {
    const void* wemb = weight(be, *emb_tensor_);
    if (dev_row) {
      if (be.embed_row_nvfp4_dev(wemb, dev_row, static_cast<float*>(dev_.x->data()), n_embd))
        gpu_emb = true;
    } else if (be.embed_row_nvfp4(wemb, token, static_cast<float*>(dev_.x->data()), n_embd)) {
      gpu_emb = true;
    }
  }
  if (!gpu_emb) {
    if (dev_row) throw std::runtime_error("device token embedding unavailable");
    be.synchronize();
    const void* emb_data = nullptr;
    if (emb_tensor_ && !is_special(*emb_tensor_))
      emb_data = weight(be, *emb_tensor_);
    if (!(emb_data && emb_tensor_ &&
          be.unpack_weight_row(emb_tensor_->type, emb_data, token, emb_host_.data(), n_embd)))
      emb_->lookup_preloaded(token, emb_data, emb_host_.data());
    be.copy_to_device_async(dev_.x->data(), emb_host_.data(), static_cast<size_t>(n_embd) * f4);
  }

  if (std::getenv("KLLM_BW_PROBE") && out_tensor_) {
    uint64_t bytes = out_tensor_->nbytes;
    if (const char* e = std::getenv("KLLM_BW_BYTES"))
      bytes = std::strtoull(e, nullptr, 10);
    int reps = 1;
    if (const char* e = std::getenv("KLLM_BW_REPS"))
      reps = std::max(1, std::atoi(e));
    for (int r = 0; r < reps; ++r)
      be.bw_probe(weight(be, *out_tensor_), bytes, dev_.logits->data());
    ++pos_;
    return;
  }
  if (persist_ok_) {
    const uint32_t gen0 = (++persist_epoch_) * 128u;
    if (be.llama_persist_step(dev_.pdesc->data(), pos_, cfg_.eps, cfg_.rope_base, gen0)) {
      ++pos_;
      return;
    }
  }
  if (std::getenv("KLLM_NO_LAYERS")) {
    ++pos_;
    return;
  }
  if (dev_.orin_fused) {
    forward_token_fused(be);
    ++pos_;
    return;
  }

  float* x = static_cast<float*>(dev_.x->data());
  float* xn = static_cast<float*>(dev_.xn->data());
  float* q = static_cast<float*>(dev_.q->data());
  float* attn = static_cast<float*>(dev_.attn->data());
  float* proj = static_cast<float*>(dev_.proj->data());
  float* gate = static_cast<float*>(dev_.gate->data());
  float* up = static_cast<float*>(dev_.up->data());
  float* h = static_cast<float*>(dev_.h->data());
  float* down = static_cast<float*>(dev_.down->data());
  const float* ff = dev_.ff ? static_cast<const float*>(dev_.ff->data()) : nullptr;
  const float scale = 1.0f / std::sqrt(static_cast<float>(hd));

  if (cfg_.arch == ModelArch::Llama && !cfg_.has_qk_norm && !cfg_.neox_rope &&
      !cfg_.norm_plus_one && !cfg_.embd_scale && cfg_.sliding_window == 0 &&
      cfg_.producer_layers == 0 && cfg_.ple_dim == 0 &&
      n_embd == 2048 && cfg_.n_ff == 8192 && cfg_.n_head == 32 &&
      cfg_.n_head_kv == 8 && hd == 64 && q_dim == 2048 && kv_dim == 512 &&
      !kv_half_) {
    bool lay_ok = true;
    for (const LayerWeights& lw : layers_) {
      const TensorInfo* ts[7] = {lw.q, lw.k, lw.v, lw.o, lw.gate, lw.up, lw.down};
      for (const TensorInfo* t : ts)
        if (!t || t->type != GGMLType::NVFP4 || is_special(*t)) lay_ok = false;
      if (!lw.attn_norm || !lw.ffn_norm || lw.attn_norm->type != GGMLType::F32 ||
          lw.ffn_norm->type != GGMLType::F32 || is_special(*lw.attn_norm) ||
          is_special(*lw.ffn_norm))
        lay_ok = false;
    }
    if (lay_ok) {
      bool launched = false;
      for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
        const LayerWeights& lw = layers_[il];
        const float* ag = static_cast<const float*>(weight(be, *lw.attn_norm));
        const float* fg = static_cast<const float*>(weight(be, *lw.ffn_norm));
        const float* nag =
            il + 1 < cfg_.n_layer
                ? static_cast<const float*>(weight(be, *layers_[il + 1].attn_norm))
                : nullptr;
        float* kc = static_cast<float*>(dev_.kcache[il]->data());
        float* vc = static_cast<float*>(dev_.vcache[il]->data());
        if (!be.nvfp4_decode_layer(
                weight(be, *lw.q), weight(be, *lw.k), weight(be, *lw.v),
                weight(be, *lw.o), weight(be, *lw.gate), weight(be, *lw.up),
                weight(be, *lw.down), ag, fg, nag, x, kc, vc,
                n_embd, cfg_.n_ff, q_dim, kv_dim, cfg_.n_head, cfg_.n_head_kv,
                hd, pos_, cfg_.eps, il == 0, il + 1 == cfg_.n_layer)) {
          if (il == 0) { lay_ok = false; break; }
          throw std::runtime_error("nvfp4 decode layer failed");
        }
        launched = true;
      }
      if (lay_ok && launched) {
        ++pos_;
        return;
      }
    }
  }

  auto q4_ok = [&](const TensorInfo* t) {
    return t && t->type == GGMLType::Q4_K && (!is_packed(be, *t) || pack16_) &&
           !is_special(*t);
  };
  auto q4q6_ok = [&](const TensorInfo* t) {
    return t && (t->type == GGMLType::Q4_K || t->type == GGMLType::Q6_K) &&
           (!is_packed(be, *t) || pack16_) && !is_special(*t);
  };
  bool fused_norm = be.dense_norm_fusion() && !cfg_.has_qk_norm &&
                    n_embd <= 3072 && (n_embd % 256) == 0 &&
                    !std::getenv("KLLM_PACK16_GEN");
  if (fused_norm) {
    for (const LayerWeights& lw : layers_) {
      if (!q4_ok(lw.q) || !q4_ok(lw.k) || !q4q6_ok(lw.v) || !q4_ok(lw.o) ||
          !q4_ok(lw.gate) || !q4_ok(lw.up) || !q4q6_ok(lw.down)) {
        fused_norm = false;
        break;
      }
    }
  }

  if (!fused_checked_ || std::getenv("KLLM_DYN_ENV")) {
    fused_checked_ = true;
    fused_ok_ = !std::getenv("KLLM_FUSED_OFF") &&
                be.llama_fused_supported() && cfg_.arch == ModelArch::Llama &&
                !cfg_.has_qk_norm && !cfg_.neox_rope && !cfg_.norm_plus_one &&
                !cfg_.embd_scale && cfg_.sliding_window == 0 &&
                cfg_.producer_layers == 0 && cfg_.ple_dim == 0 &&
                n_embd == 2048 && cfg_.n_layer == 16 && cfg_.n_head == 32 &&
                cfg_.n_head_kv == 8 && hd == 64 && cfg_.n_ff == 8192 &&
                cfg_.n_rot == 64 && layers_.size() == 16;
    if (fused_ok_) {
      for (const LayerWeights& lw : layers_) {
        const TensorInfo* qk[5] = {lw.q, lw.k, lw.o, lw.gate, lw.up};
        for (const TensorInfo* t : qk)
          if (!q4_ok(t)) { fused_ok_ = false; break; }
        if (!q4q6_ok(lw.v) || !q4q6_ok(lw.down) ||
            !lw.attn_norm || lw.attn_norm->type != GGMLType::F32 ||
            !lw.ffn_norm || lw.ffn_norm->type != GGMLType::F32) {
          fused_ok_ = false;
        }
        if (!fused_ok_) break;
      }
    }
    fused3_ok_ = std::getenv("KLLM_FUSED3") && be.llama_fused_supported() &&
                 be.kv_fp16_enabled() &&
                 cfg_.arch == ModelArch::Llama && !cfg_.has_qk_norm &&
                 !cfg_.neox_rope && !cfg_.norm_plus_one && !cfg_.embd_scale &&
                 cfg_.sliding_window == 0 && cfg_.producer_layers == 0 &&
                 cfg_.ple_dim == 0 && n_embd == 3072 && cfg_.n_layer == 28 &&
                 cfg_.n_head == 24 && cfg_.n_head_kv == 8 && hd == 128 &&
                 cfg_.n_ff == 8192 && cfg_.n_rot == 128 &&
                 layers_.size() == 28;
    if (fused3_ok_) {
      for (const LayerWeights& lw : layers_) {
        const TensorInfo* qk[5] = {lw.q, lw.k, lw.o, lw.gate, lw.up};
        for (const TensorInfo* t : qk)
          if (!q4_ok(t)) { fused3_ok_ = false; break; }
        if (!q4q6_ok(lw.v) || !q4q6_ok(lw.down) ||
            !lw.attn_norm || lw.attn_norm->type != GGMLType::F32 ||
            !lw.ffn_norm || lw.ffn_norm->type != GGMLType::F32) {
          fused3_ok_ = false;
        }
        if (!fused3_ok_) break;
      }
    }
  }

  const bool qkv_sep = std::getenv("KLLM_QKV_SEP") != nullptr;
  const bool rope_fused = fused_norm && be.dense_qkv_rope_fusion() &&
                          !cfg_.neox_rope && cfg_.n_rot == hd && !qkv_sep;
  const bool norm_split = false;
  const bool env_fused_og = std::getenv("KLLM_FUSED_OG") != nullptr;
  const bool env_skip_qkv = std::getenv("KLLM_SKIP_QKV") != nullptr;
  const bool env_skip_qk = std::getenv("KLLM_SKIP_QK") != nullptr;
  const bool env_skip_attn = std::getenv("KLLM_SKIP_ATTN") != nullptr;
  const bool env_skip_o = std::getenv("KLLM_SKIP_O") != nullptr;
  const bool env_skip_vq6 = std::getenv("KLLM_SKIP_VQ6") != nullptr;
  const bool env_qkv3p = std::getenv("KLLM_QKV3P") != nullptr;
  const bool env_v6_sep = std::getenv("KLLM_V6_SEP") != nullptr;
  const bool env_no_ropeqk = std::getenv("KLLM_NO_ROPEQK") != nullptr;
  const bool env_fused_back = std::getenv("KLLM_FUSED_BACK") != nullptr;
  const bool env_skip_gate = std::getenv("KLLM_SKIP_GATE") != nullptr;
  const bool env_gate_2p = std::getenv("KLLM_GATE_2P") != nullptr;
  const bool env_gate_seq2 = std::getenv("KLLM_GATE_SEQ2") != nullptr;
  const bool env_gate_seq = std::getenv("KLLM_GATE_SEQ") != nullptr;
  const bool env_gate_fuse2 = std::getenv("KLLM_GATE_FUSE2") != nullptr;
  const bool env_gate_std = std::getenv("KLLM_GATE_STD") != nullptr;
  const bool env_upfuse = std::getenv("KLLM_UPFUSE") != nullptr;
  const bool env_gate_sep = std::getenv("KLLM_GATE_SEP") != nullptr;
  const bool env_skip_down = std::getenv("KLLM_SKIP_DOWN") != nullptr;
  const char* env_qkv_rep_s = std::getenv("KLLM_REPEAT_QKV");
  const int env_repeat_qkv = env_qkv_rep_s ? std::max(1, std::atoi(env_qkv_rep_s)) : 1;
  const char* env_gate_rep_s = std::getenv("KLLM_REPEAT_GATE");
  const int env_repeat_gate = env_gate_rep_s ? std::max(1, std::atoi(env_gate_rep_s)) : 1;
  for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
    const LayerWeights& lw = layers_[il];
    float* kc = static_cast<float*>(dev_.kcache[il]->data());
    float* vc = static_cast<float*>(dev_.vcache[il]->data());
    const size_t row_off = static_cast<size_t>(pos_) * kv_dim;
    const size_t kv_eb = kv_half_ ? 2u : f4;
    void* k_row = static_cast<uint8_t*>(dev_.kcache[il]->data()) + row_off * kv_eb;
    void* v_row = static_cast<uint8_t*>(dev_.vcache[il]->data()) + row_off * kv_eb;
    const float* attn_gamma = static_cast<const float*>(weight(be, *lw.attn_norm));
    const bool nv4_fuse =
        std::getenv("KLLM_NV4_NORM_FUSE") != nullptr &&
        !std::getenv("KLLM_NO_NV4_NORM_FUSE") &&
        !std::getenv("KLLM_NO_NV4_QKV_ROPE") &&
        !std::getenv("KLLM_NO_NVFP4_GATE_SILU") &&
        lw.q && lw.k && lw.v && lw.o && lw.gate && lw.up && lw.down &&
        lw.q->type == GGMLType::NVFP4 && lw.k->type == GGMLType::NVFP4 &&
        lw.v->type == GGMLType::NVFP4 && lw.o->type == GGMLType::NVFP4 &&
        lw.gate->type == GGMLType::NVFP4 && lw.up->type == GGMLType::NVFP4 &&
        lw.down->type == GGMLType::NVFP4 &&
        !is_special(*lw.o) && !is_special(*lw.gate) &&
        !is_special(*lw.up) && !is_special(*lw.down) &&
        !cfg_.has_qk_norm && !cfg_.neox_rope && cfg_.n_rot == hd &&
        !kv_half_ && (cfg_.n_embd % 256) == 0 && (cfg_.n_ff % 256) == 0;
    bool nv4_next_ok = true;
    if (il + 1 < cfg_.n_layer) {
      const LayerWeights& nl = layers_[il + 1];
      nv4_next_ok = nl.q && nl.k && nl.v && nl.q->type == GGMLType::NVFP4 &&
                    nl.k->type == GGMLType::NVFP4 &&
                    nl.v->type == GGMLType::NVFP4 &&
                    !is_special(*nl.q) && !is_special(*nl.k) &&
                    !is_special(*nl.v);
    }
    const bool nv4_down_res = nv4_fuse && nv4_next_ok;

    bool did_fused_qa = false;
    if ((fused_ok_ || fused3_ok_) && !env_fused_og &&
        !std::getenv("KLLM_F3_BACKONLY") &&
        !env_skip_qkv &&
        !env_skip_attn && !env_skip_o) {
      const void* wq = weight(be, *lw.q);
      const void* wk = weight(be, *lw.k);
      const void* wv = weight(be, *lw.v);
      const bool v_q6 = lw.v->type == GGMLType::Q6_K;
      float* kc_base = static_cast<float*>(dev_.kcache[il]->data());
      float* vc_base = static_cast<float*>(dev_.vcache[il]->data());
      if (be.llama_fused_qkv_attn(wq, q, q_dim, wk, kc_base, kv_dim,
                                  wv, vc_base, kv_dim, v_q6,
                                  x, attn_gamma, attn, pos_, cfg_.n_head,
                                  cfg_.n_head_kv, hd, n_embd, cfg_.eps,
                                  cfg_.rope_base, ff)) {
        if (std::getenv("KLLM_F3_QKVONLY")) {
          did_fused_qa = true;
        } else {
          const bool down_q6 = lw.down->type == GGMLType::Q6_K;
          if (be.llama_fused_back(weight(be, *lw.o), n_embd, attn, x,
                                  static_cast<const float*>(weight(be, *lw.ffn_norm)),
                                  weight(be, *lw.gate), weight(be, *lw.up),
                                  cfg_.n_ff, h, weight(be, *lw.down), n_embd,
                                  down_q6, n_embd, cfg_.n_ff, cfg_.eps)) {
            continue;
          }
        }
      }
    }

    if (!env_skip_qkv && !did_fused_qa) {
    bool did_rope_fused = false;
    {
      bool did_norm_qkv = false;
      if (!std::getenv("KLLM_NO_NV4_QKV_ROPE") &&
          !cfg_.has_qk_norm && !cfg_.neox_rope && cfg_.n_rot == hd &&
          lw.q && lw.k && lw.v &&
          lw.q->type == GGMLType::NVFP4 && lw.k->type == GGMLType::NVFP4 &&
          lw.v->type == GGMLType::NVFP4 &&
          !is_special(*lw.q) && !is_special(*lw.k) && !is_special(*lw.v) &&
          !kv_half_) {
        if (il == 0) {
          be.rms_norm_grouped(x, attn_gamma, xn, 1, n_embd, cfg_.eps, 1);
          did_norm_qkv = be.matvec_qkv_norm_rope(
              GGMLType::NVFP4,
              weight(be, *lw.q), q, q_dim,
              weight(be, *lw.k), kc + row_off, kv_dim,
              weight(be, *lw.v), vc + row_off, kv_dim,
              xn, nullptr, xn, n_embd, 0.0f, pos_, cfg_.rope_base,
              nullptr, hd);
        } else if (nv4_fuse) {
          did_norm_qkv = be.matvec_qkv_norm_rope(
              GGMLType::NVFP4,
              weight(be, *lw.q), q, q_dim,
              weight(be, *lw.k), kc + row_off, kv_dim,
              weight(be, *lw.v), vc + row_off, kv_dim,
              x, attn_gamma, xn, n_embd, cfg_.eps, pos_, cfg_.rope_base,
              nullptr, hd);
          if (!did_norm_qkv) {
            be.rms_norm_grouped(x, attn_gamma, xn, 1, n_embd, cfg_.eps, 1);
            did_norm_qkv = be.matvec_qkv_norm_rope(
                GGMLType::NVFP4,
                weight(be, *lw.q), q, q_dim,
                weight(be, *lw.k), kc + row_off, kv_dim,
                weight(be, *lw.v), vc + row_off, kv_dim,
                xn, nullptr, xn, n_embd, 0.0f, pos_, cfg_.rope_base,
                nullptr, hd);
          }
        } else {
          did_norm_qkv = be.matvec_qkv_norm_rope(
              GGMLType::NVFP4,
              weight(be, *lw.q), q, q_dim,
              weight(be, *lw.k), kc + row_off, kv_dim,
              weight(be, *lw.v), vc + row_off, kv_dim,
              xn, nullptr, xn, n_embd, 0.0f, pos_, cfg_.rope_base,
              nullptr, hd);
        }
        did_rope_fused = did_norm_qkv;
      }
      if (!did_norm_qkv && rope_fused) {
        const void* wq = weight(be, *lw.q);
        const void* wk = weight(be, *lw.k);
        const bool v_q4 = lw.v->type == GGMLType::Q4_K;
        const void* wv = weight(be, *lw.v);
        const int n2arg = v_q4 ? static_cast<int>(kv_dim) : -static_cast<int>(kv_dim);
        if (env_qkv3p) {
          did_norm_qkv = be.matvec_qkv_norm(
              GGMLType::Q4_K, wq, q, q_dim, wk, k_row, kv_dim,
              wv, v_q4 ? v_row : nullptr, v_q4 ? kv_dim : 0,
              x, attn_gamma, xn, n_embd, cfg_.eps);
          did_rope_fused = false;
          if (did_norm_qkv && !v_q4 && !env_skip_vq6 && !kv_half_)
            matvec(be, *lw.v, xn, vc + row_off, kv_dim, n_embd);
        } else if (env_skip_qk) {
          did_norm_qkv = true;
          did_rope_fused = true;
        } else if (norm_split) {
          be.rms_norm_grouped(x, attn_gamma, xn, 1, n_embd, cfg_.eps, 1);
          for (int qr = 0; qr < env_repeat_qkv; ++qr) {
            did_norm_qkv = be.qkv_rope_from_xn(
                wq, q, q_dim, wk, k_row, kv_dim,
                wv, v_row, n2arg,
                xn, n_embd, pos_, cfg_.rope_base, ff, hd);
            if (!did_norm_qkv) break;
          }
          did_rope_fused = did_norm_qkv;
        } else {
          const auto qit = b16_.find(lw.q);
          const auto kit = b16_.find(lw.k);
          const auto vit = b16_.find(lw.v);
          if (qit != b16_.end() && kit != b16_.end() && vit != b16_.end() &&
              std::getenv("KLLM_B16") && !std::getenv("KLLM_NO_B16_QKV") &&
              env_repeat_qkv == 1 &&
              be.matvec_qkv_norm_rope_b16(
                  GGMLType::Q4_K, qit->second, q, q_dim, kit->second, k_row,
                  kv_dim, vit->second, v_row, n2arg, x, attn_gamma, xn,
                  n_embd, cfg_.eps, pos_, cfg_.rope_base, ff, hd)) {
            did_norm_qkv = true;
          } else {
            for (int qr = 0; qr < env_repeat_qkv; ++qr) {
              did_norm_qkv = be.matvec_qkv_norm_rope(
                  GGMLType::Q4_K, wq, q, q_dim, wk, k_row, kv_dim,
                  wv, v_row, n2arg,
                  x, attn_gamma, xn, n_embd, cfg_.eps, pos_, cfg_.rope_base, ff, hd);
              if (!did_norm_qkv) break;
            }
          }
          did_rope_fused = did_norm_qkv;
        }
        if (did_norm_qkv && !v_q4 && env_v6_sep &&
            !env_skip_vq6 && !kv_half_)
          matvec(be, *lw.v, xn, vc + row_off, kv_dim, n_embd);
      } else if (!did_norm_qkv && fused_norm && il > 0 && !qkv_sep) {
        const void* wq = weight(be, *lw.q);
        const void* wk = weight(be, *lw.k);
        const bool v_q4 = lw.v->type == GGMLType::Q4_K;
        const void* wv = v_q4 ? weight(be, *lw.v) : nullptr;
        did_norm_qkv = be.matvec_qkv_norm(
            GGMLType::Q4_K, wq, q, q_dim, wk, kc + row_off, kv_dim,
            wv, v_q4 ? vc + row_off : nullptr, v_q4 ? kv_dim : 0,
            x, attn_gamma, xn, n_embd, cfg_.eps);
        if (did_norm_qkv && !v_q4)
          matvec(be, *lw.v, xn, vc + row_off, kv_dim, n_embd);
      }
      if (!did_norm_qkv) {
        if (il == 0 || fused_norm)
          be.rms_norm_grouped(x, attn_gamma, xn, 1, n_embd, cfg_.eps, 1);
        bool did_qkv3 = false;
        if (lw.q && lw.k && lw.v &&
            !is_special(*lw.q) && !is_special(*lw.k) && !is_special(*lw.v)) {
          did_qkv3 = be.matvec_qkv_packed(
              weight(be, *lw.q), q, q_dim,
              weight(be, *lw.k), kc + row_off, kv_dim,
              weight(be, *lw.v), vc + row_off, kv_dim,
              lw.q->type, lw.k->type, lw.v->type, xn, n_embd);
        }
        if (!did_qkv3) {
        const TensorInfo* ts[3] = {lw.q, lw.k, lw.v};
        float* ys[3] = {q, kc + row_off, vc + row_off};
        const uint32_t ns[3] = {q_dim, kv_dim, kv_dim};
        int i = 0;
        while (i < 3) {
          if (!ts[i]) { ++i; continue; }
          int j = i + 1;
          if (!is_packed(be, *ts[i]) && !is_special(*ts[i])) {
            while (j < 3 && ts[j] && !is_packed(be, *ts[j]) &&
                   !is_special(*ts[j]) && ts[j]->type == ts[i]->type)
              ++j;
          }
          if (j - i >= 2) {
            const void* w0 = weight(be, *ts[i]);
            const void* w1 = weight(be, *ts[i + 1]);
            const void* w2 = j - i == 3 ? weight(be, *ts[i + 2]) : nullptr;
            if (be.matvec_fused3(ts[i]->type, w0, ys[i], ns[i],
                                 w1, ys[i + 1], ns[i + 1],
                                 w2, w2 ? ys[i + 2] : nullptr, w2 ? ns[i + 2] : 0,
                                 xn, n_embd)) {
              i = j;
              continue;
            }
          }
          matvec(be, *ts[i], xn, ys[i], ns[i], n_embd);
          ++i;
        }
        }
      }
    }
    if (cfg_.has_qk_norm && lw.q_norm && lw.k_norm) {
      be.rms_norm_grouped(q, static_cast<const float*>(weight(be, *lw.q_norm)), q, cfg_.n_head,
                          hd, cfg_.eps, 1);
      be.rms_norm_grouped(kc + row_off, static_cast<const float*>(weight(be, *lw.k_norm)),
                          kc + row_off, cfg_.n_head_kv, hd, cfg_.eps, 1);
    }
    if (!did_rope_fused && !std::getenv("KLLM_SKIP_ROPE")) {
      if (cfg_.n_rot == hd && !env_no_ropeqk &&
          be.rope_qk_fused(q, cfg_.n_head, kc + row_off, cfg_.n_head_kv, hd, pos_,
                           cfg_.rope_base, ff, cfg_.neox_rope)) {
        /* fused query+key rotary launch */
      } else if (cfg_.neox_rope) {
        be.rope_neox(q, cfg_.n_head, hd, cfg_.n_rot, pos_, cfg_.rope_base, ff);
        be.rope_neox(kc + row_off, cfg_.n_head_kv, hd, cfg_.n_rot, pos_, cfg_.rope_base, ff);
      } else {
        be.rope_pairs(q, cfg_.n_head, hd, pos_, cfg_.rope_base, ff);
        be.rope_pairs(kc + row_off, cfg_.n_head_kv, hd, pos_, cfg_.rope_base, ff);
      }
    }
    }
    if (!env_skip_attn && !did_fused_qa)
      be.gqa_decode(q, kc, vc, pos_ + 1, cfg_.n_head, cfg_.n_head_kv, hd, scale, attn);
    if (std::getenv("KLLM_F3_BACKONLY") && fused3_ok_ &&
        !env_skip_o && !env_skip_gate && !env_skip_down) {
      const bool down_q6 = lw.down->type == GGMLType::Q6_K;
      if (be.llama_fused_back(weight(be, *lw.o), n_embd, attn, x,
                              static_cast<const float*>(weight(be, *lw.ffn_norm)),
                              weight(be, *lw.gate), weight(be, *lw.up),
                              cfg_.n_ff, h, weight(be, *lw.down), n_embd,
                              down_q6, n_embd, cfg_.n_ff, cfg_.eps)) {
        continue;
      }
    }
    bool did_fused_back = false;
    if (env_fused_back && !env_skip_qkv &&
        !env_skip_attn && !env_skip_o &&
        cfg_.n_embd == 2048 && cfg_.n_ff == 8192 && cfg_.n_head == 32 &&
        cfg_.n_head_kv == 8 && hd == 64 && cfg_.n_layer == 16 &&
        cfg_.arch == ModelArch::Llama && !cfg_.has_qk_norm && !cfg_.neox_rope &&
        !cfg_.norm_plus_one && !cfg_.embd_scale && cfg_.sliding_window == 0 &&
        cfg_.producer_layers == 0 && cfg_.ple_dim == 0) {
      const bool down_q6 = lw.down->type == GGMLType::Q6_K;
      did_fused_back = be.llama_fused_back(
          weight(be, *lw.o), n_embd, attn, x,
          static_cast<const float*>(weight(be, *lw.ffn_norm)),
          weight(be, *lw.gate), weight(be, *lw.up), cfg_.n_ff, h,
          weight(be, *lw.down), n_embd, down_q6, n_embd, cfg_.n_ff, cfg_.eps);
    }
    if (!did_fused_back) {
    bool did_o_gate_fused = false;
    if ((fused_ok_ || env_fused_og) &&
        !env_skip_qkv &&
        !env_skip_attn && !env_skip_o) {
      if (be.llama_fused_o_gate(
              weight(be, *lw.o), attn, x,
              static_cast<const float*>(weight(be, *lw.ffn_norm)),
              weight(be, *lw.gate), weight(be, *lw.up), h, cfg_.eps))
        did_o_gate_fused = true;
    }
    if (!did_o_gate_fused) {
      const float* ffn_gamma = static_cast<const float*>(weight(be, *lw.ffn_norm));
      bool did_res_o = false, did_gate_norm = false;
      if (fused_norm) {
        const void* wo = weight(be, *lw.o);
        const auto oit = b16_.find(lw.o);
        if (env_skip_o) {
          did_res_o = true;
        } else if (oit != b16_.end() && std::getenv("KLLM_B16") &&
                   !std::getenv("KLLM_NO_B16_RES") &&
                   !std::getenv("KLLM_NO_B16_O") &&
                   be.matvec_add_residual_b16(GGMLType::Q4_K, oit->second,
                                               attn, x, n_embd, q_dim)) {
          did_res_o = true;
        } else {
          did_res_o = be.matvec_add_residual(GGMLType::Q4_K, wo, attn, x,
                                             n_embd, q_dim);
        }
        if (did_res_o) {
          const void* wg = weight(be, *lw.gate);
          const void* wu = weight(be, *lw.up);
          if (env_skip_gate) {
            did_gate_norm = true;
          } else if (env_gate_2p) {
            be.rms_norm_grouped(x, ffn_gamma, xn, 1, n_embd, cfg_.eps, 1);
            const void* wg2 = weight(be, *lw.gate);
            const void* wu2 = weight(be, *lw.up);
            did_gate_norm = be.matvec_gate_2phase(
                wg2, wu2, gate, h, cfg_.n_ff, xn, n_embd);
          } else if (env_gate_seq2) {
            be.rms_norm_grouped(x, ffn_gamma, xn, 1, n_embd, cfg_.eps, 1);
            const void* wg2 = weight(be, *lw.gate);
            const void* wu2 = weight(be, *lw.up);
            did_gate_norm = be.matvec_gate_seq(
                wg2, wu2, h, cfg_.n_ff, xn, n_embd);
          } else if (env_gate_seq) {
            const void* wg2 = weight(be, *lw.gate);
            const void* wu2 = weight(be, *lw.up);
            did_gate_norm = be.matvec_gate_seq_norm(
                wg2, wu2, h, cfg_.n_ff, x, ffn_gamma, n_embd, cfg_.eps);
          } else if (env_gate_fuse2) {
            const void* wg2 = weight(be, *lw.gate);
            const void* wu2 = weight(be, *lw.up);
            did_gate_norm =
                be.matvec_norm_gate(wg2, gate, cfg_.n_ff, x, ffn_gamma, xn, n_embd, cfg_.eps) &&
                be.matvec_gate_up_silu(wu2, gate, h, cfg_.n_ff, xn, n_embd);
          } else if (env_gate_std) {
            did_gate_norm = false;
          } else if (norm_split) {
            be.rms_norm_grouped(x, ffn_gamma, xn, 1, n_embd, cfg_.eps, 1);
            did_gate_norm = be.gate_silu_from_xn(wg, wu, h, cfg_.n_ff, xn, n_embd);
          }
          if (!did_gate_norm) {
            const auto git = b16_.find(lw.gate);
            const auto uit = b16_.find(lw.up);
            if (git != b16_.end() && uit != b16_.end() &&
                std::getenv("KLLM_B16") &&
                !std::getenv("KLLM_NO_B16_GATE") && env_repeat_gate == 1) {
              did_gate_norm = be.matvec_gate_silu_norm_b16(
                  GGMLType::Q4_K, git->second, uit->second, h, cfg_.n_ff, x,
                  ffn_gamma, n_embd, cfg_.eps);
            }
          }
          if (!did_gate_norm) {
            for (int gr = 0; gr < env_repeat_gate; ++gr) {
              did_gate_norm = be.matvec_gate_silu_norm(
                  GGMLType::Q4_K, wg, wu, h, cfg_.n_ff, x, ffn_gamma, n_embd, cfg_.eps);
              if (!did_gate_norm) break;
            }
          }
        }
      }
      if (!did_gate_norm) {
        bool did_norm_gate = false;
        if (nv4_fuse) {
          did_res_o = env_skip_o || be.matvec_add_residual(
                                         GGMLType::NVFP4, weight(be, *lw.o),
                                         attn, x, n_embd, q_dim);
        }
        if (!did_res_o)
          matvec(be, *lw.o, attn, proj, n_embd, q_dim);
        if (did_res_o && nv4_fuse && !env_skip_gate && !env_gate_sep &&
            !env_upfuse) {
          did_norm_gate = be.matvec_gate_silu_norm(
              GGMLType::NVFP4, weight(be, *lw.gate), weight(be, *lw.up), h,
              cfg_.n_ff, x, ffn_gamma, n_embd, cfg_.eps);
          if (!did_norm_gate)
            be.rms_norm_grouped(x, ffn_gamma, xn, 1, n_embd, cfg_.eps, 1);
        } else if (did_res_o) {
          be.rms_norm_grouped(x, ffn_gamma, xn, 1, n_embd, cfg_.eps, 1);
        } else if (!std::getenv("KLLM_SKIP_NORM")) {
          be.add_rms_norm(x, proj, ffn_gamma, xn, n_embd, cfg_.eps);
        }
        if (!did_norm_gate) {
          bool swiglu = false;
          bool fused = false;
          if (lw.gate && lw.up && env_upfuse &&
              !is_special(*lw.gate) && !is_special(*lw.up) &&
              lw.gate->type == GGMLType::Q4_K && lw.up->type == GGMLType::Q4_K) {
            matvec(be, *lw.gate, xn, gate, cfg_.n_ff, n_embd);
            swiglu = be.matvec_gate_up_silu(weight(be, *lw.up), gate, h,
                                            cfg_.n_ff, xn, n_embd);
          }
          if (lw.gate && lw.up && !env_gate_sep &&
              !env_upfuse &&
              !is_special(*lw.gate) && !is_special(*lw.up) &&
              lw.gate->type == lw.up->type) {
            const void* wg = weight(be, *lw.gate);
            const void* wu = weight(be, *lw.up);
            swiglu = be.matvec_gate_silu(lw.gate->type, wg, wu, h, cfg_.n_ff, xn, n_embd);
            if (!swiglu)
              fused = be.matvec_fused3_ro(lw.gate->type, wg, gate, cfg_.n_ff,
                                          wu, up, cfg_.n_ff, nullptr, nullptr, 0, xn, n_embd);
          }
          if (!swiglu) {
            if (!fused) {
              matvec(be, *lw.gate, xn, gate, cfg_.n_ff, n_embd);
              matvec(be, *lw.up, xn, up, cfg_.n_ff, n_embd);
            }
            if (!std::getenv("KLLM_SKIP_SILU"))
              be.silu_mul(gate, up, h, cfg_.n_ff);
          }
        }
      }
    }
    {
      bool did_res_down = false;
      if (fused_norm) {
        const void* wd = weight(be, *lw.down);
        const auto dit = b16_.find(lw.down);
        if (env_skip_down) {
          did_res_down = true;
        } else if (dit != b16_.end() && std::getenv("KLLM_B16") &&
                   !std::getenv("KLLM_NO_B16_RES") &&
                   !std::getenv("KLLM_NO_B16_DOWN") &&
                   be.matvec_add_residual_b16(lw.down->type, dit->second, h, x,
                                               n_embd, cfg_.n_ff)) {
          did_res_down = true;
        } else {
          did_res_down = be.matvec_add_residual(lw.down->type, wd, h, x,
                                                n_embd, cfg_.n_ff);
        }
      }
      if (!did_res_down && nv4_down_res && !env_skip_down) {
        did_res_down = be.matvec_add_residual(GGMLType::NVFP4,
                                              weight(be, *lw.down), h, x,
                                              n_embd, cfg_.n_ff);
      }
      if (!did_res_down) {
        matvec(be, *lw.down, h, down, n_embd, cfg_.n_ff);
        if (il + 1 < cfg_.n_layer) {
          if (!std::getenv("KLLM_SKIP_NORM"))
            be.add_rms_norm(x, down,
                            static_cast<const float*>(weight(be, *layers_[il + 1].attn_norm)),
                            xn, n_embd, cfg_.eps);
        } else {
          be.add_inplace(x, down, n_embd);
        }
      }
    }
    }
  }
  ++pos_;
}

void DenseEngine::forward_token_gemma(Backend& be, uint32_t token) {
  prepare(be);
  if (pos_ >= cfg_.n_ctx) throw std::runtime_error("context full");
  if (token >= cfg_.n_vocab) throw std::out_of_range("token id out of range");
  const uint32_t E = cfg_.n_embd;
  const uint32_t H = cfg_.n_head;
  const uint32_t KV = cfg_.n_head_kv;
  const uint32_t L = cfg_.n_layer;
  const uint32_t P = cfg_.ple_dim;
  const uint32_t LP = L * P;
  const size_t f4 = sizeof(float);

  {
    const void* emb_data = nullptr;
    if (emb_tensor_ && !is_special(*emb_tensor_))
      emb_data = weight(be, *emb_tensor_);
    if (!(emb_data && emb_tensor_ &&
          be.unpack_weight_row(emb_tensor_->type, emb_data, token, emb_host_.data(), E)))
      emb_->lookup_preloaded(token, emb_data, emb_host_.data());
  }
  const float escale = std::sqrt(static_cast<float>(E));
  for (uint32_t i = 0; i < E; ++i) emb_host_[i] *= escale;
  be.copy_to_device_async(dev_.x->data(), emb_host_.data(), static_cast<size_t>(E) * f4);

  // Per-layer token embedding (PLE): host-dequantise this token's Q5_K row,
  // scale by sqrt(P/2), and combine with the projected embedding.
  auto pc_it = ple_row_cache_.find(token);
  if (pc_it != ple_row_cache_.end()) {
    std::memcpy(ple_row_buf_.data(), pc_it->second.data(), ple_row_bytes_);
  } else {
    store_->read(ple_emb_tensor_->shard,
                 ple_emb_tensor_->file_offset + static_cast<uint64_t>(token) * ple_row_bytes_,
                 ple_row_bytes_, ple_row_buf_.data());
    if (ple_row_cache_.size() >= 256) ple_row_cache_.erase(ple_row_cache_.begin());
    ple_row_cache_.emplace(token,
                           std::vector<uint8_t>(ple_row_buf_.begin(), ple_row_buf_.end()));
  }
  const float pscale = std::sqrt(static_cast<float>(P) / 2.0f);
  bool gpu_ple = false;
  if (dev_.ple_raw && ple_emb_tensor_->type == GGMLType::Q5_K) {
    be.copy_to_device_async(dev_.ple_raw->data(), ple_row_buf_.data(), ple_row_bytes_);
    if (be.row_dequant_q5k(dev_.ple_raw->data(), 0,
                           static_cast<float*>(dev_.ple_val->data()), LP)) {
      be.scale_inplace(static_cast<float*>(dev_.ple_val->data()), pscale, LP);
      gpu_ple = true;
    }
  }
  if (!gpu_ple) {
    dequantize(ple_emb_tensor_->type, ple_row_buf_.data(), ple_host_.data(), LP);
    for (uint32_t i = 0; i < LP; ++i) ple_host_[i] *= pscale;
    be.copy_to_device_async(dev_.ple_val->data(), ple_host_.data(),
                            static_cast<size_t>(LP) * f4);
  }

  float* x = static_cast<float*>(dev_.x->data());
  float* xn = static_cast<float*>(dev_.xn->data());
  float* xn2 = static_cast<float*>(dev_.xn2->data());
  float* q = static_cast<float*>(dev_.q->data());
  float* attn = static_cast<float*>(dev_.attn->data());
  float* proj = static_cast<float*>(dev_.proj->data());
  float* gate = static_cast<float*>(dev_.gate->data());
  float* up = static_cast<float*>(dev_.up->data());
  float* h = static_cast<float*>(dev_.h->data());
  float* down = static_cast<float*>(dev_.down->data());
  float* ple_u = static_cast<float*>(dev_.ple_u->data());
  float* ones = static_cast<float*>(dev_.ones->data());
  const float* ff = dev_.ff ? static_cast<const float*>(dev_.ff->data()) : nullptr;

  matvec(be, *ple_model_proj_, x, ple_u, LP, E);
  be.rms_norm_grouped(ple_u, static_cast<const float*>(weight(be, *ple_proj_norm_)), ple_u, L, P,
                      cfg_.eps * static_cast<float>(E), 1);
  be.add_inplace(ple_u, static_cast<const float*>(dev_.ple_val->data()), LP);

  const LayerWeights& lw0 = layers_[0];
  be.rms_norm_grouped(x, static_cast<const float*>(weight(be, *lw0.attn_norm)), xn, 1, E,
                      cfg_.eps, 1);

  for (uint32_t il = 0; il < L; ++il) {
    const LayerWeights& lw = layers_[il];
    const bool swa = cfg_.swa_layer[il] != 0;
    const uint32_t hd = swa ? cfg_.head_dim_swa : cfg_.head_dim;
    const uint32_t QD = H * hd;
    const uint32_t KD = KV * hd;
    const float base = swa ? cfg_.rope_base_swa : cfg_.rope_base;
    const float* ffl = swa ? nullptr : ff;
    const float* qnorm = static_cast<const float*>(weight(be, *lw.q_norm));
    const bool producer = il < cfg_.producer_layers;

    float* kc = nullptr;
    float* vc = nullptr;
    if (producer) {
      kc = static_cast<float*>(dev_.kcache[il]->data()) +
           static_cast<size_t>(pos_) * KD;
      vc = static_cast<float*>(dev_.vcache[il]->data()) +
           static_cast<size_t>(pos_) * KD;
      const void* wq = weight(be, *lw.q);
      const void* wk = weight(be, *lw.k);
      const void* wv = weight(be, *lw.v);
      if (!be.matvec_qkv_packed(wq, q, QD, wk, kc, KD, wv, vc, KD,
                                lw.q->type, lw.k->type, lw.v->type, xn, E)) {
        matvec(be, *lw.q, xn, q, QD, E);
        matvec(be, *lw.k, xn, kc, KD, E);
        matvec(be, *lw.v, xn, vc, KD, E);
      }
      const float* knorm = static_cast<const float*>(weight(be, *lw.k_norm));
      if (!be.rms_rope_qkv_fused(q, qnorm, kc, knorm, vc, ones, H, KV, hd, pos_, base,
                                 ffl, cfg_.neox_rope, cfg_.eps)) {
        be.rms_norm_grouped(q, qnorm, q, H, hd, cfg_.eps, 1);
        be.rms_norm_grouped(kc, knorm, kc, KV, hd, cfg_.eps, 1);
        be.rms_norm_grouped(vc, ones, vc, KV, hd, cfg_.eps, 1);
        be.rope_neox(q, H, hd, hd, pos_, base, ffl);
        be.rope_neox(kc, KV, hd, hd, pos_, base, ffl);
      }
    } else {
      matvec(be, *lw.q, xn, q, QD, E);
      if (!be.rms_rope_qk_fused(q, H, H, qnorm, nullptr, 0, 0, nullptr, hd, pos_,
                                base, ffl, cfg_.neox_rope, cfg_.eps)) {
        be.rms_norm_grouped(q, qnorm, q, H, hd, cfg_.eps, 1);
        be.rope_neox(q, H, hd, hd, pos_, base, ffl);
      }
    }
    const uint32_t src = producer ? il : (swa ? cfg_.producer_layers - 2
                                              : cfg_.producer_layers - 1);
    const uint32_t start =
        (swa && cfg_.sliding_window > 0 && pos_ >= cfg_.sliding_window)
            ? pos_ - cfg_.sliding_window + 1
            : 0;
    const uint32_t n_kv = pos_ - start + 1;
    const float* ksrc = static_cast<const float*>(dev_.kcache[src]->data()) +
                        static_cast<size_t>(start) * KD;
    const float* vsrc = static_cast<const float*>(dev_.vcache[src]->data()) +
                        static_cast<size_t>(start) * KD;
    be.gqa_decode(q, ksrc, vsrc, n_kv, H, KV, hd, 1.0f, attn);
    matvec(be, *lw.o, attn, proj, E, QD);
    const float* attn_post = static_cast<const float*>(weight(be, *lw.attn_post_norm));
    const float* ffn_gamma = static_cast<const float*>(weight(be, *lw.ffn_norm));
    float* proj_res = proj;
    bool did_ffn_an = false;
    bool fused_ffn = false;
    if (lw.gate && lw.up && lw.gate->type == GGMLType::Q4_K &&
        lw.up->type == GGMLType::Q4_K) {
      if (be.matvec_gemma_ffn_pre_norm(
              weight(be, *lw.gate), weight(be, *lw.up), h, cfg_.n_ff, proj, x,
              attn_post, xn2, ffn_gamma, E, cfg_.eps, true)) {
        fused_ffn = true;
        proj_res = xn2;
      } else {
        be.rms_add(proj, attn_post, x, proj, E, cfg_.eps);
        did_ffn_an = be.matvec_ffn_add_norm_silu(
            weight(be, *lw.gate), weight(be, *lw.up), h, cfg_.n_ff, proj,
            static_cast<const float*>(dev_.zero->data()), xn2, ffn_gamma, E, cfg_.eps,
            true);
      }
    } else {
      be.rms_add(proj, attn_post, x, proj, E, cfg_.eps);
    }
    if (!fused_ffn && !did_ffn_an) {
      be.rms_norm_grouped(proj, ffn_gamma, xn2, 1, E, cfg_.eps, 1);
      matvec(be, *lw.gate, xn2, gate, cfg_.n_ff, E);
      matvec(be, *lw.up, xn2, up, cfg_.n_ff, E);
      be.gelu_mul(gate, up, h, cfg_.n_ff);
    }
    matvec(be, *lw.down, h, down, E, cfg_.n_ff);
    const float* ffn_post = static_cast<const float*>(weight(be, *lw.ffn_post_norm));
    bool fused_ple = false;
    if (fused_ffn && lw.ple_gate && lw.ple_gate->type == GGMLType::F32 &&
        !is_special(*lw.ple_gate)) {
      fused_ple = be.matvec_gemma_ple_gate(
          weight(be, *lw.ple_gate), down, ffn_post, proj_res, x,
          ple_u + static_cast<size_t>(il) * P, gate, P, E, cfg_.eps);
    }
    if (!fused_ple) {
      be.rms_add(down, ffn_post, proj_res, x, E, cfg_.eps);
      bool did_ple_gate = false;
      if (lw.ple_gate && lw.ple_gate->type == GGMLType::F32 && !is_special(*lw.ple_gate)) {
        did_ple_gate = be.matvec_f32_gelu(weight(be, *lw.ple_gate), x, gate,
                                          ple_u + static_cast<size_t>(il) * P, P, E);
      }
      if (!did_ple_gate) {
        matvec(be, *lw.ple_gate, x, gate, P, E);
        be.gelu_mul(gate, ple_u + static_cast<size_t>(il) * P, gate, P);
      }
    }
    matvec(be, *lw.ple_proj, gate, xn, E, P);

    const float* next_norm =
        (il + 1 < L) ? static_cast<const float*>(weight(be, *layers_[il + 1].attn_norm))
                     : static_cast<const float*>(weight(be, *out_norm_tensor_));
    const float* sptr = static_cast<const float*>(dev_.layer_scales->data()) + il;
    be.rms_add_scale_norm(xn, static_cast<const float*>(weight(be, *lw.ple_post_norm)), x,
                          sptr, x, next_norm, xn, E, cfg_.eps);
  }

  ++pos_;
}

bool DenseEngine::prefill_run(Backend& be, const uint32_t* tokens, uint32_t n_tokens) {
  if (std::getenv("KLLM_PF_OFF")) return false;
  if (!tokens || n_tokens == 0) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  if (cfg_.arch != ModelArch::Llama || cfg_.has_qk_norm || cfg_.neox_rope ||
      cfg_.norm_plus_one || cfg_.embd_scale || cfg_.sliding_window != 0 ||
      cfg_.producer_layers != 0 || cfg_.ple_dim != 0)
    { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  if ((cfg_.head_dim != 64 && cfg_.head_dim != 128) ||
      cfg_.n_rot != cfg_.head_dim)
    { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  if (cfg_.head_dim == 128 && std::getenv("KLLM_PF_H128_OFF")) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  if ((cfg_.n_embd % 256u) != 0 || (cfg_.n_ff % 256u) != 0) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  const uint32_t T = n_tokens;
  if (T > 4u * 65535u) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  const bool pprof = std::getenv("KLLM_PREFILL_PROF") != nullptr;
  double ptimes[12] = {0};
  auto pnow = []() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  double pt = pprof ? pnow() : 0.0;
  auto plap = [&](int idx) {
    if (!pprof) return;
    be.synchronize();
    const double n = pnow();
    ptimes[idx] += n - pt;
    pt = n;
  };
  prepare(be);
  if (!be.has_prefill_batch() || !cfg_.tied_output || !emb_tensor_ ||
      emb_tensor_->dims.size() != 2 || is_special(*emb_tensor_))
    { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  const GGMLType emb_type = emb_tensor_->type;
  if (emb_type != GGMLType::Q6_K &&
      !(emb_type == GGMLType::NVFP4 && be.supports_embed_type(GGMLType::NVFP4)))
    { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  if (pos_ + T > cfg_.n_ctx) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  for (const LayerWeights& lw : layers_) {
    if (!lw.q || !lw.k || !lw.v || !lw.o || !lw.gate || !lw.up || !lw.down ||
        !lw.attn_norm || !lw.ffn_norm || lw.attn_norm->type != GGMLType::F32 ||
        lw.ffn_norm->type != GGMLType::F32 || lw.attn_post_norm || lw.ffn_post_norm ||
        lw.ple_gate || lw.ple_proj || lw.ple_post_norm || lw.layer_scale)
      { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
    auto qt = [&](const TensorInfo* t) {
      if (!t || is_special(*t)) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
      if (is_packed(be, *t) && !be.prefill_packed_weights()) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
      return t->type == GGMLType::Q4_K || t->type == GGMLType::Q6_K ||
             t->type == GGMLType::NVFP4;
    };
    if (!qt(lw.q) || !qt(lw.k) || !qt(lw.v) || !qt(lw.o) || !qt(lw.gate) ||
        !qt(lw.up) || !qt(lw.down))
      { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  }
  const uint32_t E = cfg_.n_embd;
  const uint32_t H = cfg_.n_head, KV = cfg_.n_head_kv, HD = cfg_.head_dim;
  const uint32_t q_dim = H * HD, kv_dim = KV * HD, FF = cfg_.n_ff;
  const size_t f4 = sizeof(float);
  if (!ensure_prefill_buffers(be, T)) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  struct PrefillStrictGuard {
    Backend& be;
    bool on;
    PrefillStrictGuard(Backend& b, bool en) : be(b), on(en) {
      if (on) be.set_strict_order(true);
    }
    ~PrefillStrictGuard() {
      if (on) be.set_strict_order(false);
    }
  } strict_guard(be, std::getenv("KLLM_PF_STRICT") != nullptr &&
                     !std::getenv("KLLM_PF_FAST"));
  Buffer* xb = pf_xb_.get();
  Buffer* normb = pf_normb_.get();
  Buffer* projb = pf_projb_.get();
  Buffer* qb = pf_qb_.get();
  Buffer* attnb = pf_attnb_.get();
  Buffer* ktb = pf_ktb_.get();
  Buffer* vtb = pf_vtb_.get();
  Buffer* gateb = pf_gateb_.get();
  Buffer* upb = pf_upb_.get();
  Buffer* hb = pf_hb_.get();
  Buffer* tokb = pf_tokb_.get();
  be.copy_to_device(tokb->data(), tokens, static_cast<size_t>(T) * sizeof(int));
  bool emb_done = false;
  if (dev_.out_packed)
    emb_done = be.embed_rows_q6k16(dev_.out_packed->data(),
                                   static_cast<const int*>(tokb->data()),
                                   xb->data(), T, E);
  if (!emb_done && emb_type == GGMLType::NVFP4) {
    const void* wemb = weight(be, *emb_tensor_);
    float* xbh = static_cast<float*>(xb->data());
    emb_done = true;
    for (uint32_t t = 0; t < T; ++t) {
      if (!be.embed_row_nvfp4(wemb, tokens[t], xbh + static_cast<size_t>(t) * E,
                              E)) {
        emb_done = false;
        break;
      }
    }
  }
  if (!emb_done) {
    const void* wemb = weight(be, *emb_tensor_);
    float* xbh = static_cast<float*>(xb->data());
    for (uint32_t t = 0; t < T; ++t) {
      if (!be.unpack_weight_row(emb_type, wemb, tokens[t], xbh + t * E, E))
        { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
    }
  }
  const float* ff = dev_.ff ? static_cast<const float*>(dev_.ff->data()) : nullptr;
  const float* ropecs = dev_.ropecs ? static_cast<const float*>(dev_.ropecs->data()) : nullptr;
  const float scale = 1.0f / std::sqrt(static_cast<float>(HD));
  plap(0);
  if (cfg_.n_layer > 0) {
    const float* g0 = static_cast<const float*>(weight(be, *layers_[0].attn_norm));
    be.rms_norm_grouped(static_cast<const float*>(xb->data()), g0,
                        static_cast<float*>(normb->data()), T, E, cfg_.eps, 1);
  }
  plap(1);
  for (uint32_t il = 0; il < cfg_.n_layer; ++il) {
    const LayerWeights& lw = layers_[il];
    float* kc = static_cast<float*>(dev_.kcache[il]->data());
    float* vc = static_cast<float*>(dev_.vcache[il]->data());
    const float* ffn_gamma = static_cast<const float*>(weight(be, *lw.ffn_norm));
    bool qkv_done = false;
    if ((lw.q->type == GGMLType::Q4_K && lw.k->type == GGMLType::Q4_K) ||
        (lw.q->type == GGMLType::NVFP4 && lw.k->type == GGMLType::NVFP4 &&
         lw.v->type == GGMLType::NVFP4))
      qkv_done = be.prefill_qkv_gemm(
          weight(be, *lw.q), weight(be, *lw.k), lw.v->type, weight(be, *lw.v),
          normb->data(), qb->data(), ktb->data(), vtb->data(), q_dim, kv_dim,
          E, T);
    if (!qkv_done &&
        (!be.prefill_gemm(lw.q->type, weight(be, *lw.q), normb->data(),
                         qb->data(), q_dim, E, T) ||
        !be.prefill_gemm(lw.k->type, weight(be, *lw.k), normb->data(),
                         ktb->data(), kv_dim, E, T) ||
        !be.prefill_gemm(lw.v->type, weight(be, *lw.v), normb->data(),
                         vtb->data(), kv_dim, E, T)))
      { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
    plap(2);
    if (!be.prefill_attention_rope_quant(
            static_cast<const float*>(qb->data()),
            static_cast<const float*>(ktb->data()),
            static_cast<const float*>(vtb->data()), kc, vc,
            static_cast<float*>(attnb->data()), ropecs, T, pos_, H, KV, HD,
            scale, kv_half_)) {
      if (!be.prefill_rope_kv(static_cast<float*>(qb->data()),
                              static_cast<const float*>(ktb->data()),
                              static_cast<const float*>(vtb->data()), kc, vc, ropecs,
                              T, pos_, H, KV, HD, cfg_.rope_base, ff, kv_half_))
        { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
      if (!be.prefill_attention(static_cast<const float*>(qb->data()), kc, vc,
                                static_cast<float*>(attnb->data()), T, H, KV, HD,
                                pos_, scale, kv_half_))
        { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
    }
    plap(3);
    if (!be.prefill_gemm(lw.o->type, weight(be, *lw.o), attnb->data(),
                         projb->data(), E, q_dim, T))
      { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
    plap(4);
    if (!be.prefill_add_rms_norm_pack_wh(
            static_cast<float*>(xb->data()),
            static_cast<const float*>(projb->data()), ffn_gamma,
            static_cast<float*>(normb->data()), T, E, cfg_.eps,
            normb->data()))
      be.add_rms_norm_rows(static_cast<float*>(xb->data()),
                           static_cast<const float*>(projb->data()), ffn_gamma,
                           static_cast<float*>(normb->data()), T, E, cfg_.eps);
    plap(5);
    bool gu_pair = false;
    bool gu_silu = false;
    if (lw.gate->type == GGMLType::Q4_K && lw.up->type == GGMLType::Q4_K) {
      gu_silu = be.prefill_gate_up_pair_silu(
          GGMLType::Q4_K, weight(be, *lw.gate), weight(be, *lw.up),
          normb->data(), hb->data(), FF, E, T);
      if (!gu_silu)
        gu_pair = be.prefill_gate_up_pair(
            GGMLType::Q4_K, weight(be, *lw.gate), weight(be, *lw.up),
            normb->data(), gateb->data(), upb->data(), FF, E, T);
    }
    if (!gu_pair && !gu_silu) {
      if ((lw.gate->type == GGMLType::Q4_K && lw.up->type == GGMLType::Q4_K) ||
          (lw.gate->type == GGMLType::NVFP4 &&
           lw.up->type == GGMLType::NVFP4))
        gu_silu = be.prefill_gate_up_silu(
            lw.gate->type, weight(be, *lw.gate), weight(be, *lw.up),
            normb->data(), hb->data(), FF, E, T);
      if (!gu_silu) {
        if (!be.prefill_gemm(lw.gate->type, weight(be, *lw.gate),
                             normb->data(), gateb->data(), FF, E, T) ||
            !be.prefill_gemm(lw.up->type, weight(be, *lw.up), normb->data(),
                             upb->data(), FF, E, T))
          { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
      }
    }
    plap(6);
    if (!gu_silu) {
      if (!be.prefill_silu_mul_pack(
              static_cast<const float*>(gateb->data()),
              static_cast<const float*>(upb->data()), hb->data(),
              static_cast<uint64_t>(T) * FF, FF, T, E, lw.down->type))
        be.silu_mul(static_cast<const float*>(gateb->data()),
                    static_cast<const float*>(upb->data()),
                    static_cast<float*>(hb->data()),
                    static_cast<uint64_t>(T) * FF);
      plap(7);
    }
    if (!be.prefill_gemm(lw.down->type, weight(be, *lw.down), hb->data(), projb->data(),
                         E, FF, T))
      { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
    plap(lw.down->type == GGMLType::Q6_K ? 10 : 8);
    if (il + 1u < cfg_.n_layer) {
      const float* ga = static_cast<const float*>(weight(be, *layers_[il + 1u].attn_norm));
      if (!be.prefill_add_rms_norm_pack_wh(
              static_cast<float*>(xb->data()),
              static_cast<const float*>(projb->data()), ga,
              static_cast<float*>(normb->data()), T, E, cfg_.eps,
              normb->data()))
        be.add_rms_norm_rows(static_cast<float*>(xb->data()),
                             static_cast<const float*>(projb->data()), ga,
                             static_cast<float*>(normb->data()), T, E, cfg_.eps);
    } else {
      be.add_inplace(static_cast<float*>(xb->data()),
                     static_cast<const float*>(projb->data()),
                     static_cast<uint64_t>(T) * E);
    }
  }
  plap(9);
  if (pprof) {
    std::fprintf(stdout,
                 "prefill prof: prep %.2f rms0 %.2f qkv %.2f attn %.2f o %.2f "
                 "add1 %.2f gu %.2f silu %.2f down4 %.2f down6 %.2f add2 %.2f ms\n",
                 ptimes[0]*1e3, ptimes[1]*1e3, ptimes[2]*1e3, ptimes[3]*1e3,
                 ptimes[4]*1e3, ptimes[5]*1e3, ptimes[6]*1e3, ptimes[7]*1e3,
                 ptimes[8]*1e3, ptimes[10]*1e3, ptimes[9]*1e3);
    std::fflush(stdout);
  }
  const uint8_t* last = static_cast<const uint8_t*>(xb->data()) +
                        static_cast<size_t>(T - 1) * E * f4;
  if (!be.copy_device_f32(dev_.x->data(), last, E)) { if (std::getenv("KLLM_PFDBG")) std::fprintf(stderr, "pf_fail L%d\n", __LINE__ + 2); return false; }
  be.synchronize();
  pos_ += T;
  return true;
}

bool DenseEngine::prefill_argmax(Backend& be, const uint32_t* tokens, uint32_t n_tokens,
                                 uint32_t* next_out) {
  if (!next_out) return false;
  if (!prefill_run(be, tokens, n_tokens)) return false;
  if (!std::getenv("KLLM_HEAD16_OFF") && !std::getenv("KLLM_REPEAT_HEAD") &&
      cfg_.arch != ModelArch::Gemma4 && dev_.out_packed &&
      out_norm_tensor_ && emb_tensor_ && emb_tensor_->type == GGMLType::Q6_K) {
    const float* out_gamma = static_cast<const float*>(weight(be, *out_norm_tensor_));
    const void* head_w = dev_.out_packed->data();
    int* dtok = static_cast<int*>(dev_.logits->data());
    if (be.head_argmax_next(head_w, dev_.x->data(), out_gamma, cfg_.eps,
                            cfg_.n_vocab, cfg_.n_embd, head_w,
                            static_cast<float*>(dev_.x->data()), dtok,
                            cfg_.n_embd)) {
      uint32_t res = 0;
      be.copy_to_host_async(&res, dtok, sizeof(res));
      be.synchronize();
      *next_out = res;
      return true;
    }
  }
  output_logits(be);
  *next_out = be.argmax_device(static_cast<const float*>(dev_.logits->data()), cfg_.n_vocab);
  return true;
}

bool DenseEngine::prefill_logits(Backend& be, const uint32_t* tokens, uint32_t n_tokens,
                                 float* logits_out) {
  if (!logits_out) return false;
  if (!prefill_run(be, tokens, n_tokens)) return false;
  output_logits(be);
  be.copy_to_host_async(logits_out, dev_.logits->data(),
                        static_cast<size_t>(cfg_.n_vocab) * sizeof(float));
  be.synchronize();
  if (cfg_.final_softcap > 0.0f) {
    const float cap = cfg_.final_softcap;
    for (uint32_t i = 0; i < cfg_.n_vocab; ++i)
      logits_out[i] = cap * std::tanh(logits_out[i] / cap);
  }
  return true;
}

void DenseEngine::output_logits(Backend& be) {
  if (be.persist_outputs_logits())
    return;
  float* xn = static_cast<float*>(dev_.xn->data());
  if (dev_.out_packed && !std::getenv("KLLM_HEAD16_OFF") &&
      cfg_.arch != ModelArch::Gemma4 &&
      be.matvec_q6k_i16_norm(dev_.out_packed->data(), dev_.x->data(),
                             weight(be, *out_norm_tensor_), cfg_.eps,
                             dev_.logits->data(), cfg_.n_vocab, cfg_.n_embd))
    return;
  if (cfg_.arch != ModelArch::Gemma4) {
    be.rms_norm_grouped(static_cast<const float*>(dev_.x->data()),
                        static_cast<const float*>(weight(be, *out_norm_tensor_)), xn, 1,
                        cfg_.n_embd, cfg_.eps, 1);
  }
  if (dev_.out_packed && !std::getenv("KLLM_HEAD16_OFF") &&
      be.matvec_q6k_i16(dev_.out_packed->data(), xn, dev_.logits->data(),
                        cfg_.n_vocab, cfg_.n_embd))
    return;
  {  matvec(be, *out_tensor_, xn, dev_.logits->data(), cfg_.n_vocab, cfg_.n_embd);
}
}

void DenseEngine::decode(Backend& be, uint32_t token, float* logits) {
  forward_token(be, token);
  if (logits == nullptr) return;
  output_logits(be);
  be.copy_to_host_async(logits, dev_.logits->data(),
                        static_cast<size_t>(cfg_.n_vocab) * sizeof(float));
  be.synchronize();
  if (cfg_.final_softcap > 0.0f) {
    const float cap = cfg_.final_softcap;
    for (uint32_t i = 0; i < cfg_.n_vocab; ++i) {
      logits[i] = cap * std::tanh(logits[i] / cap);
    }
  }
}

uint32_t DenseEngine::decode_argmax(Backend& be, uint32_t token) {
  forward_token(be, token);
  if (!std::getenv("KLLM_NO_HEAD")) {
    if (!std::getenv("KLLM_HEAD16_OFF") && !std::getenv("KLLM_REPEAT_HEAD") &&
        cfg_.arch != ModelArch::Gemma4 && dev_.out_packed &&
        out_norm_tensor_ && emb_tensor_ && emb_tensor_->type == GGMLType::Q6_K) {
      const float* out_gamma = static_cast<const float*>(weight(be, *out_norm_tensor_));
      const void* head_w = dev_.out_packed->data();
      int* dtok = static_cast<int*>(dev_.logits->data());
      if (be.head_argmax_next(head_w, dev_.x->data(), out_gamma, cfg_.eps,
                              cfg_.n_vocab, cfg_.n_embd, head_w,
                              static_cast<float*>(dev_.x->data()), dtok,
                              cfg_.n_embd)) {
        uint32_t res = 0;
        be.copy_to_host_async(&res, dtok, sizeof(res));
        be.synchronize();
        return res;
      }
    }
    int hreps = 1;
    if (const char* hr = std::getenv("KLLM_REPEAT_HEAD"))
      hreps = std::max(1, std::atoi(hr));
    for (int hr = 0; hr < hreps; ++hr) output_logits(be);
  }
  uint32_t res = be.argmax_device(static_cast<const float*>(dev_.logits->data()), cfg_.n_vocab);
  return res;
}

bool DenseEngine::decode_argmax_lookup(Backend& be, uint32_t token,
                                        uint32_t count, uint32_t* out,
                                        const uint32_t* hist_in,
                                        uint32_t hist_len) {
  if (count == 0) return true;
  if (!out || !hist_in || hist_len == 0) return false;
  if (std::getenv("KLLM_NO_LOOKUP")) return false;
  if (cfg_.arch != ModelArch::Llama || cfg_.has_qk_norm || cfg_.neox_rope ||
      cfg_.norm_plus_one || cfg_.embd_scale || cfg_.sliding_window != 0 ||
      cfg_.producer_layers != 0 || cfg_.ple_dim != 0)
    return false;
  if (cfg_.n_embd != 3072u || cfg_.n_ff != 8192u || cfg_.n_head != 24u ||
      cfg_.n_head_kv != 8u || cfg_.head_dim != 128u ||
      cfg_.n_layer != 28u || cfg_.n_vocab != 128256u ||
      !cfg_.tied_output || !dev_.out_packed || !out_norm_tensor_ ||
      !emb_tensor_ || emb_tensor_->type != GGMLType::Q6_K ||
      !be.has_prefill_batch())
    return false;
  if (!pf_xb_ || pf_cap_t_ < 16u) return false;
  const uint32_t E = cfg_.n_embd;
  const uint32_t V = cfg_.n_vocab;
  const float* out_gamma =
      static_cast<const float*>(weight(be, *out_norm_tensor_));
  float* xn = static_cast<float*>(dev_.xn->data());
  float* logits = static_cast<float*>(dev_.logits->data());
  const void* head_w = dev_.out_packed->data();
  int K = 8;
  if (const char* e = std::getenv("KLLM_LOOKUP_K")) {
    int v = std::atoi(e);
    if (v >= 1 && v <= 12) K = v;
  }
  std::vector<uint32_t> hist(hist_in, hist_in + hist_len);
  hist.reserve(hist.size() + count + 16);
  auto head_argmax_row = [&](int row) -> uint32_t {
    const float* hp = static_cast<const float*>(pf_xb_->data()) +
                      static_cast<size_t>(row) * E;
    be.rms_norm_grouped(hp, out_gamma, xn, 1, E, cfg_.eps, 1);
    if (!be.matvec_q6k_i16(head_w, xn, logits, V, E)) return UINT32_MAX;
    return be.argmax_device(logits, V);
  };
  uint32_t pending = token;
  uint32_t made = 0;
  while (made < count) {
    // Build temp = hist + pending for prompt-lookup drafting.
    std::vector<uint32_t> temp;
    temp.reserve(hist.size() + 1);
    temp.insert(temp.end(), hist.begin(), hist.end());
    temp.push_back(pending);
    const int n = static_cast<int>(temp.size());
    int best_i = -1, best_L = 0;
    const int maxL = n - 1 < 16 ? n - 1 : 16;
    for (int L = maxL; L >= 1 && best_i < 0; --L) {
      int s = n - L;
      for (int i = s - 1; i >= 0; --i) {
        if (i + L >= n) continue;
        bool ok = true;
        for (int t = 0; t < L; ++t)
          if (temp[i + t] != temp[s + t]) { ok = false; break; }
        if (ok) { best_i = i; best_L = L; break; }
      }
    }
    uint32_t draft[16];
    int D = 0;
    if (best_i >= 0) {
      int st = best_i + best_L;
      int avail = n - st;
      D = avail < K ? avail : K;
      if (D > 12) D = 12;
      for (int j = 0; j < D; ++j) draft[j] = temp[st + j];
    }
    if (std::getenv("KLLM_LOOKUP_DBG")) {
      std::fprintf(stderr, "lk round pending=%u D=%d draft0=%u best_i=%d best_L=%d made=%u\n",
                   pending, D, D > 0 ? draft[0] : 0u, best_i, best_L, made);
    }
    if (D <= 0) {
      forward_token(be, pending);
      hist.push_back(pending);
      output_logits(be);
      uint32_t nt = be.argmax_device(logits, V);
      out[made++] = nt;
      pending = nt;
      continue;
    }
    uint32_t seq[16];
    seq[0] = pending;
    for (int j = 0; j < D; ++j) seq[1 + j] = draft[j];
    const uint32_t old_pos = pos_;
    if (!prefill_run(be, seq, static_cast<uint32_t>(D + 1))) {
      // State was not advanced if prefill_run failed early; fall back to
      // normal single-step decoding for the rest.
      while (made < count) {
        forward_token(be, pending);
        hist.push_back(pending);
        output_logits(be);
        uint32_t nt = be.argmax_device(logits, V);
        out[made++] = nt;
        pending = nt;
      }
      return true;
    }
    int A = 0;
    uint32_t bonus = 0;
    for (int j = 0; j <= D; ++j) {
      uint32_t pred = head_argmax_row(j);
      if (std::getenv("KLLM_LOOKUP_DBG")) {
        std::fprintf(stderr, "lk j=%d pred=%u draft=%u D=%d\n", j,
                     pred, j < D ? draft[j] : 0u, D);
      }
      if (j < D) {
        if (pred == draft[j]) { A = j + 1; continue; }
        bonus = pred;
        break;
      }
      bonus = pred;
    }
    for (int k = 0; k < A && made < count; ++k) out[made++] = draft[k];
    if (made < count) out[made++] = bonus;
    hist.push_back(pending);
    for (int k = 0; k < A; ++k) hist.push_back(draft[k]);
    pos_ = old_pos + 1u + static_cast<uint32_t>(A);
    const float* hrow = static_cast<const float*>(pf_xb_->data()) +
                        static_cast<size_t>(A) * E;
    be.copy_device_f32(dev_.x->data(), hrow, E);
    pending = bonus;
  }
  be.synchronize();
  return true;
}

bool DenseEngine::decode_argmax_batch(Backend& be, uint32_t token, uint32_t count,
                                      uint32_t* out) {
  if (count == 0) return true;
  if (!out || cfg_.arch == ModelArch::Gemma4 || !be.supports_device_embed() ||
      !emb_tensor_ || !be.supports_embed_type(emb_tensor_->type) ||
      emb_tensor_->dims.size() != 2 || (cfg_.n_embd % 256u) != 0 ||
      is_special(*emb_tensor_)) {
    return false;
  }
  prepare(be);
  auto tokbuf = be.alloc(static_cast<size_t>(count) * sizeof(int));
  if (!tokbuf) return false;
  int* dtok = static_cast<int*>(tokbuf->data());
  const float* xcur = static_cast<const float*>(dev_.x->data());
  float* xnext = static_cast<float*>(dev_.x->data());
  const float* out_gamma = static_cast<const float*>(weight(be, *out_norm_tensor_));
  const void* head_w = (dev_.out_packed && !std::getenv("KLLM_HEAD16_OFF") &&
                        cfg_.arch != ModelArch::Gemma4)
                           ? dev_.out_packed->data() : nullptr;
  const void* emb_w = (dev_.out_packed && cfg_.tied_output) ? dev_.out_packed->data() : nullptr;
  bool emb_ready = false;
  for (uint32_t i = 0; i < count; ++i) {
    if (i == 0)
      forward_token(be, token);
    else
      forward_token(be, 0, dtok + (i - 1), emb_ready);
    emb_ready = false;
    if (!std::getenv("KLLM_NO_HEAD")) {
      bool fused = false;
      if (head_w && emb_w && !std::getenv("KLLM_REPEAT_HEAD") &&
          emb_tensor_ && emb_tensor_->type == GGMLType::Q6_K) {
        fused = be.head_argmax_next(head_w, xcur, out_gamma, cfg_.eps,
                                    cfg_.n_vocab, cfg_.n_embd,
                                    emb_w, xnext, dtok + i, cfg_.n_embd);
      }
      if (!fused) {
        int hreps = 1;
        if (const char* hr = std::getenv("KLLM_REPEAT_HEAD"))
          hreps = std::max(1, std::atoi(hr));
        for (int hr = 0; hr < hreps; ++hr) output_logits(be);
        if (!be.argmax_to_device(static_cast<const float*>(dev_.logits->data()),
                                 cfg_.n_vocab, dtok + i)) {
          return false;
        }
      } else {
        emb_ready = true;
      }
    } else {
      if (!be.argmax_to_device(static_cast<const float*>(dev_.logits->data()), cfg_.n_vocab,
                               dtok + i)) {
        return false;
      }
    }
  }
  be.copy_to_host_async(out, dtok, static_cast<size_t>(count) * sizeof(uint32_t));
  be.synchronize();
  return true;
}

}  // namespace kllm
