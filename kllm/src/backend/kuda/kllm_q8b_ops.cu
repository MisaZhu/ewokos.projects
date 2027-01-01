// Aggregation TU for the Adreno 690 (q8b) kllm ops image: the kuda ops the
// kllm shared-ops dense decode path binds, plus the Q8_1 dense GEMV kernels
// ported from spark/engine's Vulkan backend.  Kept minimal deliberately: the
// board's Adreno program table is bounded, so unused llm/qwen4 kernels are
// left out of the image.
#include "../../../../kuda/libs/kuda/ops/q4k_gemv.cu"
#include "../../../../kuda/libs/kuda/ops/q6k_gemv.cu"
#include "../../../../kuda/libs/kuda/ops/gemv.cu"
#include "../../../../kuda/libs/kuda/ops/vec_add.cu"
#include "../../../../kuda/libs/kuda/ops/rmsnorm.cu"
#include "../../../../kuda/libs/kuda/ops/silu_mul.cu"
#include "../../../../kuda/libs/kuda/ops/gelu_mul.cu"
#include "../../../../kuda/libs/kuda/ops/rms_add.cu"
#include "../../../../kuda/libs/kuda/ops/rms_add_scale_norm.cu"
#include "../../../../kuda/libs/kuda/ops/rope_freqs.cu"
#include "../../../../kuda/libs/kuda/ops/rope_qk.cu"
#include "../../../../kuda/libs/kuda/ops/attention_decode_gqa.cu"
#include "../../../../kuda/libs/kuda/ops/add_rmsnorm.cu"
#include "../../../../kuda/libs/kuda/ops/argmax_f32.cu"
#include "../../../../kuda/libs/kuda/ops/q4k_row.cu"
#include "../../../../kuda/libs/kuda/ops/q6k_row.cu"
#include "../../../../kuda/libs/kuda/ops/scale_f32.cu"
#include "../../../../kuda/libs/kuda/ops/iq2xxs_gemv.cu"
#include "../../../../kuda/libs/kuda/ops/iq2xs_gemv.cu"
#include "../../../../kuda/libs/kuda/ops/iq3xxs_gemv.cu"
#include "../../../../kuda/libs/kuda/ops/iq4xs_gemv.cu"
#include "kllm_q8b_1.cu"
