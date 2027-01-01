/*
 * iq3xxs_gemv.cu - y = W * x with W in ggml IQ3_XXS blocks, row-major [N, K].
 * K must be a multiple of 256.  Super-blocks (98 B = 256 weights) are
 * dequantized on the fly into the dot product, no per-thread scratch.
 *
 * grid points at the uploaded 1024-byte iq3xxs_grid codebook (256 uint32
 * entries, 4 bytes each); ksigns at the uploaded 128-byte ksigns_iq2xs
 * table.  Same bytes iquant.c reads.
 *
 * Each group of 8 weights comes from two 4-value grid entries: the first
 * four weights then the last four, matching the reference write order so
 * the accumulation stays ascending in k.
 *
 * Portable scalar formulation: one thread per row, grid-stride, so any 1D
 * launch config works and the GPU and CPU-sim paths accumulate in the same
 * order.  Single source: nvcc -cubin (GPU) or cc -x c -DKUDA_SIM (sim).
 */
#ifdef KUDA_SIM
#include "kuda_sim_shim.h"
#endif
#include "iq_common.h"

/* ksigns_iq2xs[idx] == idx | ((popcount(idx) & 1) << 7): parity by ALU
 * replaces the SSBO table load (spark/engine Vulkan kllm_iq_sign port). */
#ifndef KLLM_IQ_KSIGNS
#define KLLM_IQ_KSIGNS
__device__ static inline uint8_t iq_ksigns(uint32_t idx)
{
    uint32_t p = (idx ^ (idx >> 4u)) & 127u;
    p ^= p >> 2u;
    p ^= p >> 1u;
    return (uint8_t)(idx | ((p & 1u) << 7u));
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

__device__ static inline float iq3xxs_row_dot(const uint8_t *row,
                                              const float *x, int nb,
                                              const uint8_t *grid,
                                              const uint8_t *ksigns)
{
    (void)ksigns;
    float acc = 0.0f;
    int k = 0;
    for (int b = 0; b < nb; b++) {
        const uint8_t *blk = row + b * 98;
        float d = qk_h2f(qk_rd16(blk));
        const uint8_t *qs = blk + 2;
        const uint8_t *ss = blk + 66;
        for (int ib32 = 0; ib32 < 8; ib32++) {
            uint32_t aux = iq_rd32(ss + 4 * ib32);
            float db = d * (0.5f + (float)(aux >> 28)) * 0.5f;
            for (int l = 0; l < 4; l++) {
                uint8_t signs = iq_ksigns((aux >> (7u * (uint32_t)l)) & 127u);
                const uint8_t *g1 = grid + (uint32_t)qs[8 * ib32 + 2 * l] * 4;
                const uint8_t *g2 =
                    grid + (uint32_t)qs[8 * ib32 + 2 * l + 1] * 4;
                for (int j = 0; j < 4; j++) {
                    float w = db * (float)g1[j] * iq_sgn(signs, j);
                    acc += w * x[k++];
                }
                for (int j = 0; j < 4; j++) {
                    float w = db * (float)g2[j] * iq_sgn(signs, j + 4);
                    acc += w * x[k++];
                }
            }
        }
    }
    return acc;
}

// v3d_grid_stride
__global__ void iq3xxs_gemv(const uint8_t *W, const float *x, float *y,
                            int N, int K, const uint8_t *grid,
                            const uint8_t *ksigns)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    int stride = gridDim.x * blockDim.x;
    int nb = K / 256;
    for (int r = i; r < N; r += stride)
        y[r] = iq3xxs_row_dot(W + (size_t)r * nb * 98, x, nb, grid, ksigns);
}

#ifdef KUDA_SIM
float iq3xxs_row_dot_sim(const uint8_t *row, const float *x, int nb,
                         const uint8_t *grid, const uint8_t *ksigns)
{
    return iq3xxs_row_dot(row, x, nb, grid, ksigns);
}
#endif

#ifdef __cplusplus
}
#endif