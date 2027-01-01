#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "kllm/attention.hpp"
#include "kllm/backend.hpp"
#include "kllm/embedding.hpp"
#include "kllm/gguf.hpp"
#include "kllm/hc.hpp"
#include "kllm/moe.hpp"
#include "kllm/tensor_cache.hpp"
#include "kllm/tensor_index.hpp"
#include "kllm/weight_store.hpp"

namespace kllm {

// The model's built-in MTP (nextn) block: one full QSA attention + MoE layer
// fed by eh_proj([enorm(emb(tok)); hnorm(h)_s]) per hc stream, then the nextn
// head mixer and the shared output projection. It carries its own attention KV
// (no recurrent state), so a chained draft is rolled back by truncating n_kv.
//
// This runs the generic host-capable layer path (Q5_K projections fall back to
// the CPU matvec), so it is a correctness/acceptance reference rather than a
// speed path. step() pairs token at `pos` with the trunk hidden row of pos-1.
class MtpBlock {
 public:
  MtpBlock(const GGUFSet& set, const TensorIndex& index, WeightStore& store,
           TensorCache& cache, TokenEmbedding& emb, const OutputHead& head,
           const HcConfig& hc, const AttnConfig& attn, uint32_t layer, uint32_t n_ctx);

  void reset();
  uint32_t n_kv() const { return state_.n_kv; }
  // Debug isolation: bit0 skips the attention half, bit1 skips the MoE half.
  uint32_t skip_mask = 0;
  // Roll the attention cache back to `n_kv` entries (drops chained drafts).
  void truncate(uint32_t n_kv);

  // When the Engine has appended blk.40 to the v3 CDM pipeline (repacked Q5_K
  // attention -> Q8_0, Q5_K routed experts, Q8_0-repacked shared expert), it calls
  // set_v3_layer so step() runs the attention/MoE on the same device path as the
  // trunk, matching its numeric drift. UINT32_MAX keeps the host reference path.
  void set_v3_layer(uint32_t il) { v3_layer_ = il; }
  bool v3_active() const { return v3_layer_ != UINT32_MAX; }
  // Component access for Engine::setup_mtp_v3 (repack + append blk.40 to v3).
  AttnLayer& attn() { return attn_; }
  HcMix& attn_mix() { return attn_mix_; }
  HcMix& ffn_mix() { return ffn_mix_; }
  MoeLayer& moe() { return moe_; }
  AttnState& state() { return state_; }

  // One MTP forward. h_prev holds hc*n_embd floats (the trunk residual of the
  // previous position; zeros at position 0). Writes the block residual to
  // h_next (hc*n_embd floats) and returns the greedy draft token. Appends KV at
  // `pos`, which must equal state_.first_pos + state_.n_kv.
  uint32_t step(Backend& be, uint32_t token, const float* h_prev, uint32_t pos,
                float* h_next);

 private:
  void ensure(Backend& be);

  WeightStore& store_;
  TensorCache& cache_;
  TokenEmbedding& emb_;
  const OutputHead& head_;
  HcConfig hc_cfg_;
  AttnConfig attn_cfg_;
  uint32_t layer_;
  bool v3_active_ = false;
  uint32_t n_embd_ = 0, hc_ = 0, n_vocab_ = 0;

  HcMix attn_mix_, ffn_mix_, head_mix_;
  AttnLayer attn_;
  MoeLayer moe_;
  AttnState state_;
  const TensorInfo *eh_proj_ = nullptr, *enorm_ = nullptr, *hnorm_ = nullptr;

  bool ready_ = false;
  uint32_t v3_layer_ = UINT32_MAX;
  std::unique_ptr<Buffer> emb_buf_, e_norm_, h_norm_, cat_, res_, cur_, blk_, ffn_,
      inj_a_, inj_f_, logits_, active_;
};

// Acceptance of the model's MTP drafts against a recorded greedy sequence.
struct MtpAcceptance {
  uint32_t k = 0;
  uint64_t positions = 0;
  // accepted[j] = number of positions where draft j matched the greedy token,
  // counted only when every earlier draft also matched (longest-prefix).
  std::vector<uint64_t> prefix_match;
  // mean accepted draft length per step (longest matching prefix), and the
  // tokens gained per step including the bonus/correction token (+1).
  double mean_accepted = 0.0;
  double mean_gained = 0.0;
  double draft_seconds = 0.0;
  uint64_t draft_steps = 0;
  // Fraction of decode positions whose first MTP draft is among the trunk's
  // top-5 next tokens (a soft correctness probe: high overlap with low top-1
  // means the block is approximately right, low overlap means a math bug).
  double top5_overlap = 0.0;
};

// Runs the MTP block over a recorded greedy run. full_seq[pos] is the token at
// position pos; hid[pos] is the trunk residual after that token (hc*n_embd),
// for pos < full_seq.size()-1. prompt_len positions are caught up without
// drafting; acceptance is measured over the decode positions. max_k drafts are
// chained per decode position, and one result is returned for each k=1..max_k.
std::vector<MtpAcceptance> mtp_measure(Backend& be, MtpBlock& mtp,
                                      const std::vector<uint32_t>& full_seq,
                                      const std::vector<std::vector<float>>& hid,
                                      const std::vector<std::vector<uint32_t>>& trunk_top5,
                                      uint32_t prompt_len, uint32_t max_k, uint32_t hc_dim);

}  // namespace kllm