#include "kllm/mtp.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace kllm {

MtpBlock::MtpBlock(const GGUFSet& set, const TensorIndex& index, WeightStore& store,
                   TensorCache& cache, TokenEmbedding& emb, const OutputHead& head,
                   const HcConfig& hc, const AttnConfig& attn, uint32_t layer, uint32_t n_ctx)
    : store_(store),
      cache_(cache),
      emb_(emb),
      head_(head),
      hc_cfg_(hc),
      attn_cfg_(attn),
      layer_(layer),
      n_embd_(hc.n_embd),
      hc_(hc.hc),
      n_vocab_(head.n_vocab()),
      attn_mix_(set, "blk." + std::to_string(layer) + ".hc_attn", hc),
      ffn_mix_(set, "blk." + std::to_string(layer) + ".hc_ffn", hc),
      head_mix_(set, "blk." + std::to_string(layer) + ".nextn.hc_head", hc),
      attn_(set, store, layer, attn),
      moe_(set, index, store, layer) {
  const std::string p = "blk." + std::to_string(layer) + ".nextn.";
  eh_proj_ = set.find(p + "eh_proj.weight");
  enorm_ = set.find(p + "enorm.weight");
  hnorm_ = set.find(p + "hnorm.weight");
  if (!eh_proj_ || !enorm_ || !hnorm_)
    throw std::runtime_error("kllm mtp: nextn tensors missing for blk." + std::to_string(layer));
  state_.reset(attn, attn_.kpool(), n_ctx, 0, KvRows::Format::F32, 0);
}

void MtpBlock::reset() {
  state_.reset(attn_cfg_, attn_.kpool(), state_.capacity, 0, KvRows::Format::F32, 0);
}

void MtpBlock::truncate(uint32_t n_kv) {
  if (n_kv < state_.n_kv) state_.n_kv = n_kv;
}

void MtpBlock::ensure(Backend& be) {
  if (ready_) return;
  const size_t e = n_embd_ * sizeof(float);
  const size_t w = static_cast<size_t>(hc_) * n_embd_ * sizeof(float);
  emb_buf_ = be.alloc(e);
  e_norm_ = be.alloc(e);
  h_norm_ = be.alloc(w);
  cat_ = be.alloc(2 * e);
  res_ = be.alloc(w);
  cur_ = be.alloc(e);
  blk_ = be.alloc(e);
  ffn_ = be.alloc(e);
  inj_a_ = be.alloc(hc_ * sizeof(float));
  inj_f_ = be.alloc(hc_ * sizeof(float));
  logits_ = be.alloc(static_cast<size_t>(n_vocab_) * sizeof(float));
  active_ = be.alloc(moe_.slot_bytes() * moe_.n_expert_used());
  ready_ = true;
}

uint32_t MtpBlock::step(Backend& be, uint32_t token, const float* h_prev, uint32_t pos,
                        float* h_next) {
  ensure(be);
  const uint32_t e = n_embd_, hc = hc_;
  const float eps = hc_cfg_.eps;
  float* res = static_cast<float*>(res_->data());
  float* h_norm = static_cast<float*>(h_norm_->data());
  float* e_norm = static_cast<float*>(e_norm_->data());
  float* cat = static_cast<float*>(cat_->data());
  float* cur = static_cast<float*>(cur_->data());
  float* inj_a = static_cast<float*>(inj_a_->data());
  float* inj_f = static_cast<float*>(inj_f_->data());

  // hnorm: the reference normalizes the full hc*n_embd hidden as one group;
  // llama.cpp's per-stream grouped variant is unverified. KLLM_MTP_HNORM_GROUPED
  // selects the grouped variant for an on-board A/B.
  std::memcpy(res, h_prev, static_cast<size_t>(hc) * e * sizeof(float));
  const float* hnorm_w = static_cast<const float*>(cache_.get(be, *hnorm_));
  static const bool hnorm_grouped = std::getenv("KLLM_MTP_HNORM_GROUPED") != nullptr;
  if (hnorm_grouped)
    be.rms_norm_grouped(res, hnorm_w, h_norm, hc, e, eps, hc);
  else
    be.rms_norm_grouped(res, hnorm_w, h_norm, 1, hc * e, eps, 1);
  emb_.lookup(token, static_cast<float*>(emb_buf_->data()));
  const float* enorm_w = static_cast<const float*>(cache_.get(be, *enorm_));
  be.rms_norm_grouped(static_cast<const float*>(emb_buf_->data()), enorm_w, e_norm, 1, e, eps, 1);

  // eh_proj([enorm(e); hnorm(h)_s]) per hc stream, shared projection.
  const void* eh_w = cache_.get(be, *eh_proj_);
  for (uint32_t s = 0; s < hc; ++s) {
    std::memcpy(cat, e_norm, e * sizeof(float));
    std::memcpy(cat + e, h_norm + static_cast<size_t>(s) * e, e * sizeof(float));
    be.matvec(eh_proj_->type, eh_w, cat, res + static_cast<size_t>(s) * e, e, 2 * e);
  }

  // v3 device path: attention and MoE run on the same CDM kernels as the trunk so
  // the block matches the trunk's numeric drift (the host path diverges from it).
  if (v3_active()) {
    const size_t wbytes = static_cast<size_t>(hc) * e * sizeof(float);
    const bool dbg = std::getenv("KLLM_MTP_DEBUG") != nullptr;
    auto chk = [&](const char* tag) {
      if (!dbg) return;
      uint64_t h = 1469598103934665603ull;
      const uint8_t* rb = reinterpret_cast<const uint8_t*>(res);
      for (size_t i = 0; i < wbytes; ++i) { h ^= rb[i]; h *= 1099511628211ull; }
      std::fprintf(stderr, "MTPSTAGE pos=%u %s chk=%016llx r0=%.4f r1=%.4f\n",
                   pos, tag, (unsigned long long)h, res[0], res[1]);
    };
    chk("ehproj");
    be.flush_host_range(res, wbytes);
    if (!attn_.forward_v3(be, res, state_, pos))
      throw std::runtime_error("kllm mtp: v3 attention path failed");
    be.invalidate_host_range(res, wbytes);
    chk("attn");
    be.flush_host_range(res, wbytes);
    if (!be.musa_v3_moe(v3_layer_, res))
      throw std::runtime_error("kllm mtp: v3 moe path failed");
    be.invalidate_host_range(res, wbytes);
    chk("moe");
    std::memcpy(h_next, res, wbytes);
    head_mix_.forward(be, cache_, res, cur, nullptr);
    const void* out_w = cache_.get(be, *head_.out_tensor());
    float* logits = static_cast<float*>(logits_->data());
    be.flush_host_range(cur, static_cast<size_t>(e) * sizeof(float));
    be.matvec(head_.out_type(), out_w, cur, logits, n_vocab_, e);
    be.synchronize();
    be.invalidate_host_range(logits, static_cast<size_t>(n_vocab_) * sizeof(float));
    uint32_t best = 0;
    float bv = logits[0];
    for (uint32_t i = 1; i < n_vocab_; ++i) {
      if (logits[i] > bv) { bv = logits[i]; best = i; }
    }
    if (std::getenv("KLLM_MTP_DEBUG")) {
      uint64_t h = 1469598103934665603ull;
      const uint8_t* rb = reinterpret_cast<const uint8_t*>(res);
      for (size_t i = 0; i < wbytes; ++i) { h ^= rb[i]; h *= 1099511628211ull; }
      std::fprintf(stderr, "MTPDBG pos=%u tok=%u draft=%u logit=%.4f res=%016llx r0=%.4f r1=%.4f\n",
                   pos, token, best, bv, (unsigned long long)h, res[0], res[1]);
    }
    return best;
  }

  // attention half
  attn_mix_.forward(be, cache_, res, cur, inj_a);
  attn_.forward(be, cache_, cur, static_cast<float*>(blk_->data()), state_, pos);
  if (!(skip_mask & 1u))
    hc_combine(res, static_cast<const float*>(blk_->data()), inj_a, hc, e, 1, hc);

  // mixture half
  ffn_mix_.forward(be, cache_, res, cur, inj_f);
  const ExpertSelection sel = moe_.route(cur);
  moe_.gather(sel, active_->data());
  moe_.forward(be, active_->data(), sel, cur, static_cast<float*>(ffn_->data()));
  if (!(skip_mask & 2u))
    hc_combine(res, static_cast<const float*>(ffn_->data()), inj_f, hc, e, 1, hc);

  std::memcpy(h_next, res, static_cast<size_t>(hc) * e * sizeof(float));

  // nextn head mixer (no inject) then the shared output projection
  head_mix_.forward(be, cache_, res, cur, nullptr);
  const void* out_w = cache_.get(be, *head_.out_tensor());
  float* logits = static_cast<float*>(logits_->data());
  be.matvec(head_.out_type(), out_w, cur, logits, n_vocab_, e);
  be.synchronize();
  uint32_t best = 0;
  float bv = logits[0];
  for (uint32_t i = 1; i < n_vocab_; ++i) {
    if (logits[i] > bv) {
      bv = logits[i];
      best = i;
    }
  }
  return best;
}

std::vector<MtpAcceptance> mtp_measure(Backend& be, MtpBlock& mtp,
                                      const std::vector<uint32_t>& full_seq,
                                      const std::vector<std::vector<float>>& hid,
                                      const std::vector<std::vector<uint32_t>>& trunk_top5,
                                      uint32_t prompt_len, uint32_t max_k, uint32_t hc_dim) {
  std::vector<uint64_t> prefix(max_k, 0);
  uint64_t positions = 0, draft_steps = 0, top5_hits = 0;
  mtp.reset();
  std::vector<float> h_prev(hc_dim, 0.0f), h_next(hc_dim, 0.0f);
  std::vector<uint32_t> draft(max_k);
  const auto t0 = std::chrono::steady_clock::now();
  const uint32_t total = static_cast<uint32_t>(full_seq.size());
  for (uint32_t pos = 0; pos < total; ++pos) {
    const bool measure = pos >= prompt_len && pos + 1 < total;
    draft[0] = mtp.step(be, full_seq[pos], h_prev.data(), pos, h_next.data());
    if (measure) {
      const uint32_t base = mtp.n_kv();
      std::vector<float> h = h_next;
      uint32_t tok = draft[0];
      uint32_t nd = 1;
      for (uint32_t j = 1; j < max_k; ++j) {
        if (pos + j >= total) break;
        draft[j] = mtp.step(be, tok, h.data(), pos + j, h_next.data());
        h = h_next;
        tok = draft[j];
        ++draft_steps;
        ++nd;
      }
      mtp.truncate(base);
      ++positions;
      if (pos < trunk_top5.size()) {
        for (uint32_t id : trunk_top5[pos])
          if (id == draft[0]) {
            ++top5_hits;
            break;
          }
      }
      bool run = true;
      for (uint32_t j = 0; j < nd; ++j) {
        if (pos + j + 1 >= total) break;
        if (run && draft[j] == full_seq[pos + j + 1]) {
          ++prefix[j];
        } else {
          run = false;
        }
      }
    }
    if (pos + 1 < total) h_prev = hid[pos];
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::vector<MtpAcceptance> out;
  for (uint32_t k = 1; k <= max_k; ++k) {
    MtpAcceptance a;
    a.k = k;
    a.positions = positions;
    a.prefix_match.assign(prefix.begin(), prefix.begin() + k);
    a.draft_steps = draft_steps;
    a.draft_seconds = secs;
    a.top5_overlap = positions ? static_cast<double>(top5_hits) / static_cast<double>(positions) : 0.0;
    if (positions) {
      uint64_t sum = 0;
      for (uint32_t j = 0; j < k; ++j) sum += prefix[j];
      a.mean_accepted = static_cast<double>(sum) / static_cast<double>(positions);
      a.mean_gained = a.mean_accepted + 1.0;
    }
    out.push_back(a);
  }
  return out;
}

}  // namespace kllm