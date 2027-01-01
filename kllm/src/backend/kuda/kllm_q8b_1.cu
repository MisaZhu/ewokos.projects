/*
 * Q8_1 integer-dot dense GEMV for the Adreno 690 (q8b) target.
 *
 * Ported from spark/engine's Vulkan Q8_1 matvec optimizations:
 *   - 48-byte 16B-aligned Q8_1 activation blocks (12 uints: float d, two
 *     int16 half sums, 32 int8 quants + 2 pad words)
 *   - 128-bit uvec4 weight loads for Q4_K (9 uvec4 per super-block)
 *   - 4-way signed int8 dot (`__dp4a`) in place of per-nibble float casts
 *   - 16 lanes per row, 4 rows per 64-thread workgroup
 *
 * The Q8_1 block layout matches spark/engine kllm_q8_1.glsl:
 *   word 0      float d (amax / 127)
 *   word 1      int16 sum(q[0..15]) | int16 sum(q[16..31]) << 16
 *   word 2..3   padding (keeps 48-byte / 16-byte alignment)
 *   word 4..11  signed int8 q[0..31]
 */
#ifdef KUDA_SIM
#include "kuda_sim_shim.h"
#endif
#include "quant.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef KUDA_SIM

__device__ static inline uint32_t kllm_q8_rd16(const uint8_t *p, uint32_t off)
{
    return (uint32_t)(*(const uint16_t *)(p + off));
}

__device__ static inline uint32_t kllm_q8_rd32(const uint8_t *p, uint32_t off)
{
    return kllm_q8_rd16(p, off) | (kllm_q8_rd16(p, off + 2u) << 16);
}

__device__ static inline int kllm_q8_s8(uint32_t v)
{
    return (int)((v & 255u) ^ 128u) - 128;
}

__device__ static inline int kllm_q8_dot4(uint32_t a, uint32_t b)
{
    return kllm_q8_s8(a) * kllm_q8_s8(b)
         + kllm_q8_s8(a >> 8u) * kllm_q8_s8(b >> 8u)
         + kllm_q8_s8(a >> 16u) * kllm_q8_s8(b >> 16u)
         + kllm_q8_s8(a >> 24u) * kllm_q8_s8(b >> 24u);
}

__device__ static inline int kllm_q8_sign16(uint32_t v)
{
    int s = (int)(v & 0xffffu);
    return (s & 0x8000) ? (s - 65536) : s;
}

/* Quantize n floats into n/32 Q8_1 blocks.  64 threads cover two 32-element
 * blocks: one element per thread, shared-memory reductions for the block
 * abs-max and the two half sums. */
__global__ void __launch_bounds__(64) kllm_quant_q8_1(const float *x, uint32_t *q, int n)
{
    __shared__ float sh[64];
    __shared__ int si[64];
    __shared__ int sq[64];
    uint32_t li = threadIdx.x;
    uint32_t half = li >> 5u;
    uint32_t lane = li & 31u;
    uint32_t blk = blockIdx.x * 2u + half;
    uint32_t nblk = (uint32_t)n >> 5u;
    uint32_t sbase = half * 32u;
    bool valid = blk < nblk;
    uint32_t idx = valid ? (blk * 32u + lane) : 0u;
    float v = valid ? x[idx] : 0.0f;

    sh[sbase + lane] = v < 0.0f ? -v : v;
    __syncthreads();
    for (int off = 16; off > 0; off >>= 1) {
        if ((int)lane < off) {
            float a = sh[sbase + lane], b = sh[sbase + lane + (uint32_t)off];
            sh[sbase + lane] = a > b ? a : b;
        }
        __syncthreads();
    }
    float amax = sh[sbase];
    float d = amax / 127.0f;
    float inv = amax > 0.0f ? (127.0f / amax) : 0.0f;
    float scaled = v * inv;
    int qi = scaled >= 0.0f ? (int)(scaled + 0.5f) : (int)(scaled - 0.5f);
    if (qi > 127) qi = 127;
    if (qi < -127) qi = -127;

    si[sbase + lane] = lane < 16u ? qi : 0;
    __syncthreads();
    for (int off = 8; off > 0; off >>= 1) {
        if ((int)lane < off)
            si[sbase + lane] += si[sbase + lane + (uint32_t)off];
        __syncthreads();
    }
    int s0 = si[sbase];
    __syncthreads();
    si[sbase + lane] = lane >= 16u ? qi : 0;
    __syncthreads();
    for (int off = 8; off > 0; off >>= 1) {
        if (lane >= 16u && lane < 16u + (uint32_t)off)
            si[sbase + lane] += si[sbase + lane + (uint32_t)off];
        __syncthreads();
    }
    int s1 = si[sbase + 16u];
    __syncthreads();

    sq[sbase + lane] = qi;
    __syncthreads();
    if (valid) {
        if (lane == 0u) {
            const uint32_t wb = blk * 12u;
            q[wb + 0u] = __float_as_uint(d);
            q[wb + 1u] = ((uint32_t)s0 & 0xffffu) | (((uint32_t)s1 & 0xffffu) << 16);
            q[wb + 2u] = 0u;
            q[wb + 3u] = 0u;
        }
        if (lane < 8u) {
            const uint32_t p = (uint32_t)(lane * 4u);
            uint32_t w0 = (uint32_t)sq[sbase + p + 0u] & 0xffu;
            uint32_t w1 = (uint32_t)sq[sbase + p + 1u] & 0xffu;
            uint32_t w2 = (uint32_t)sq[sbase + p + 2u] & 0xffu;
            uint32_t w3 = (uint32_t)sq[sbase + p + 3u] & 0xffu;
            q[blk * 12u + 4u + lane] = w0 | (w1 << 8) | (w2 << 16) | (w3 << 24);
        }
    }
}

/* Q4_K Q8_1 GEMV: 4 rows per 64-thread workgroup, 16 lanes per row.  Lane
 * lane16 = 2*sub + hs: sub selects the 32-weight sub-block, hs the 16-element
 * half.  Each weight uvec4 is loaded once per (sub, hs) as in the Vulkan v4
 * kernel; low/high nibbles are selected by the sub-block parity. */
// q8b_rows_per_group 4 N
__global__ void __launch_bounds__(64) kllm_q4k_gemv_q8(
    const uint8_t *W, const uint8_t *XQ, float *Y, int N, int K)
{
    __shared__ float red[64];
    uint32_t li = threadIdx.x;
    uint32_t lane = li & 15u;
    uint32_t row = blockIdx.x * 4u + (li >> 4u);
    uint32_t n = (uint32_t)N;
    uint32_t last = n > 0u ? n - 1u : 0u;
    uint32_t r = row < n ? row : last;
    uint32_t nb = (uint32_t)K >> 8u;

    uint32_t sub = lane >> 1u;
    uint32_t hs = lane & 1u;
    uint32_t g = sub >> 1u;
    uint32_t hi = sub & 1u;
    uint32_t qm = hi ? 0xF0F0F0F0u : 0x0F0F0F0Fu;
    uint32_t qsh = hi ? 4u : 0u;

    const uint4 *w4 = (const uint4 *)(W + (size_t)r * nb * 144u);
    const uint4 *x4 = (const uint4 *)XQ;
    float acc = 0.0f;
    for (uint32_t b = 0u; b < nb; b++) {
        const uint4 hdr = w4[b * 9u];
        const uint4 qs = w4[b * 9u + 1u + g * 2u + hs];
        float d = qk_h2f((uint16_t)(hdr.x & 0xffffu));
        float dmin = qk_h2f((uint16_t)(hdr.x >> 16));
        float sd, sm;
        qk_scale_min_w(hdr.y, hdr.z, hdr.w, (int)sub, &sd, &sm);
        const uint4 xh = x4[(b * 8u + sub) * 3u];
        const uint4 xv = x4[(b * 8u + sub) * 3u + 1u + hs];
        float dx = __uint_as_float(xh.x);
        int bs = kllm_q8_sign16(xh.y >> (hs * 16u));
        int dsum = kllm_q8_dot4((qs.x & qm) >> qsh, xv.x)
                 + kllm_q8_dot4((qs.y & qm) >> qsh, xv.y)
                 + kllm_q8_dot4((qs.z & qm) >> qsh, xv.z)
                 + kllm_q8_dot4((qs.w & qm) >> qsh, xv.w);
        acc += (d * sd * (float)dsum - dmin * sm * (float)bs) * dx;
    }

    red[li] = acc;
    __syncthreads();
    if (lane < 8u) red[li] = red[li] + red[li + 8u];
    __syncthreads();
    if (lane < 4u) red[li] = red[li] + red[li + 4u];
    __syncthreads();
    if (lane < 2u) red[li] = red[li] + red[li + 2u];
    __syncthreads();
    if (lane < 1u) red[li] = red[li] + red[li + 1u];
    __syncthreads();
    if (lane == 0u && row < n) Y[row] = red[li];
}

/* Q6_K Q8_1 GEMV.  Q6_K super-blocks are 210 bytes (16-bit aligned only), so
 * the quant bytes are read as 16-bit pairs; the math mirrors the Vulkan
 * KLLM_Q8_1_DOT_U16 Q6_K branch. */
// q8b_rows_per_group 4 N
__global__ void __launch_bounds__(64) kllm_q6k_gemv_q8(
    const uint8_t *W, const uint8_t *XQ, float *Y, int N, int K)
{
    __shared__ float red[64];
    uint32_t li = threadIdx.x;
    uint32_t lane = li & 15u;
    uint32_t row = blockIdx.x * 4u + (li >> 4u);
    uint32_t n = (uint32_t)N;
    uint32_t last = n > 0u ? n - 1u : 0u;
    uint32_t r = row < n ? row : last;
    uint32_t nb = (uint32_t)K >> 8u;

    uint32_t sub = lane >> 1u;
    uint32_t hs = lane & 1u;
    uint32_t hf = sub >> 2u;
    uint32_t t = sub & 3u;
    uint32_t sci = hf * 8u + 2u * t + hs;
    uint32_t qm = t >= 2u ? 0xF0F0F0F0u : 0x0F0F0F0Fu;
    uint32_t qsh = t >= 2u ? 4u : 0u;
    uint32_t qhsh = t * 2u;
    uint32_t qlob = hf * 64u + ((t & 1u) != 0u ? 32u : 0u) + hs * 16u;
    uint32_t qhob = 128u + hf * 32u + hs * 16u;

    const uint4 *x4 = (const uint4 *)XQ;
    const uint8_t *rowp = W + (size_t)r * nb * 210u;
    float acc = 0.0f;
    for (uint32_t b = 0u; b < nb; b++) {
        const uint8_t *blk = rowp + b * 210u;
        float dw = qk_h2f((uint16_t)kllm_q8_rd16(blk, 208u));
        int sc = (int)blk[192u + sci];
        if (sc > 127) sc -= 256;
        const uint4 xh = x4[(b * 8u + sub) * 3u];
        const uint4 xv = x4[(b * 8u + sub) * 3u + 1u + hs];
        float dx = __uint_as_float(xh.x);
        int bs = kllm_q8_sign16(xh.y >> (hs * 16u));
        uint32_t ql = kllm_q8_rd32(blk, qlob);
        uint32_t qh = kllm_q8_rd32(blk, qhob);
        int dsum = kllm_q8_dot4(((ql & qm) >> qsh) | (((qh >> qhsh) & 0x03030303u) << 4u), xv.x);
        ql = kllm_q8_rd32(blk, qlob + 4u);
        qh = kllm_q8_rd32(blk, qhob + 4u);
        dsum += kllm_q8_dot4(((ql & qm) >> qsh) | (((qh >> qhsh) & 0x03030303u) << 4u), xv.y);
        ql = kllm_q8_rd32(blk, qlob + 8u);
        qh = kllm_q8_rd32(blk, qhob + 8u);
        dsum += kllm_q8_dot4(((ql & qm) >> qsh) | (((qh >> qhsh) & 0x03030303u) << 4u), xv.z);
        ql = kllm_q8_rd32(blk, qlob + 12u);
        qh = kllm_q8_rd32(blk, qhob + 12u);
        dsum += kllm_q8_dot4(((ql & qm) >> qsh) | (((qh >> qhsh) & 0x03030303u) << 4u), xv.w);
        acc += (dw * dx) * (float)(sc * (dsum - 32 * bs));
    }

    red[li] = acc;
    __syncthreads();
    if (lane < 8u) red[li] = red[li] + red[li + 8u];
    __syncthreads();
    if (lane < 4u) red[li] = red[li] + red[li + 4u];
    __syncthreads();
    if (lane < 2u) red[li] = red[li] + red[li + 2u];
    __syncthreads();
    if (lane < 1u) red[li] = red[li] + red[li + 1u];
    __syncthreads();
    if (lane == 0u && row < n) Y[row] = red[li];
}




#if defined(KUDACC_QC)

/* Adreno 690 gate/up + SwiGLU kernel: the q4k_gemv3 body (16 rows per
 * workgroup, digit table per warp) run once per matrix, combined in the
 * epilogue. */
#define KLLM_Q4K_GS_BODY(W, Y, N, BASE)                                          \
    do {                                                                        \
        uint32_t n = (N);                                                       \
        uint32_t base = (BASE);                                                 \
        if (base < n) {                                                         \
            uint32_t last = n - 1u;                                             \
            uint32_t rb = base + grp * 8u;                                      \
            uint32_t o0 = (rb + 0u < last ? rb + 0u : last) * unb * 36u;        \
            float a0 = 0.0f;                                                    \
            uint32_t o1 = (rb + 1u < last ? rb + 1u : last) * unb * 36u;        \
            float a1 = 0.0f;                                                    \
            uint32_t o2 = (rb + 2u < last ? rb + 2u : last) * unb * 36u;        \
            float a2 = 0.0f;                                                    \
            uint32_t o3 = (rb + 3u < last ? rb + 3u : last) * unb * 36u;        \
            float a3 = 0.0f;                                                    \
            uint32_t o4 = (rb + 4u < last ? rb + 4u : last) * unb * 36u;        \
            float a4 = 0.0f;                                                    \
            uint32_t o5 = (rb + 5u < last ? rb + 5u : last) * unb * 36u;        \
            float a5 = 0.0f;                                                    \
            uint32_t o6 = (rb + 6u < last ? rb + 6u : last) * unb * 36u;        \
            float a6 = 0.0f;                                                    \
            uint32_t o7 = (rb + 7u < last ? rb + 7u : last) * unb * 36u;        \
            float a7 = 0.0f;                                                    \
            uint32_t pt0 = (rb + trl < last ? rb + trl : last) * unb * 36u;     \
            uint32_t pt1 = (rb + trl + 4u < last ? rb + trl + 4u : last) * unb * 36u; \
            uint32_t xo = xbase;                                                \
            uint32_t bo = 0u;                                                   \
            for (uint32_t ch = 0u; ch < nch; ch++) {                            \
                uint32_t cb = ch * 2u;                                          \
                uint32_t tblk = (cb + tbl_l < unb ? cb + tbl_l : unb - 1u) * 36u; \
                {                                                               \
                    uint32_t p = (pt0 + tblk) * 4u;                             \
                    uint32_t h0 = qk_w32(W, p), h1 = qk_w32(W, p + 4u), h2 = qk_w32(W, p + 8u), h3 = qk_w32(W, p + 12u); \
                    uint32_t ca = h1 >> sha, cb2 = h2 >> sha, cc = h3 >> sha;   \
                    uint32_t xs = hi ? cc : ca;                                 \
                    uint32_t xn = hi ? cc >> 4 : cb2;                           \
                    uint32_t s0 = (xs & smask) | ((ca >> 2) & hmask);           \
                    uint32_t n0 = (xn & smask) | ((cb2 >> 2) & hmask);          \
                    uint32_t s1 = ((xs >> 8) & smask) | ((ca >> 10) & hmask);   \
                    uint32_t n1 = ((xn >> 8) & smask) | ((cb2 >> 10) & hmask);  \
                    float d = qk_h2f((uint16_t)(h0 & 65535u));                  \
                    float dmin = qk_h2f((uint16_t)(h0 >> 16));                  \
                    uint32_t tq = tbase + lane * 4u;                            \
                    red[tq] = d * (float)(int)s0; red[tq + 1u] = d * (float)(int)s1; \
                    red[tq + 2u] = dmin * (float)(int)n0; red[tq + 3u] = dmin * (float)(int)n1; \
                }                                                               \
                {                                                               \
                    uint32_t p = (pt1 + tblk) * 4u;                             \
                    uint32_t h0 = qk_w32(W, p), h1 = qk_w32(W, p + 4u), h2 = qk_w32(W, p + 8u), h3 = qk_w32(W, p + 12u); \
                    uint32_t ca = h1 >> sha, cb2 = h2 >> sha, cc = h3 >> sha;   \
                    uint32_t xs = hi ? cc : ca;                                 \
                    uint32_t xn = hi ? cc >> 4 : cb2;                           \
                    uint32_t s0 = (xs & smask) | ((ca >> 2) & hmask);           \
                    uint32_t n0 = (xn & smask) | ((cb2 >> 2) & hmask);          \
                    uint32_t s1 = ((xs >> 8) & smask) | ((ca >> 10) & hmask);   \
                    uint32_t n1 = ((xn >> 8) & smask) | ((cb2 >> 10) & hmask);  \
                    float d = qk_h2f((uint16_t)(h0 & 65535u));                  \
                    float dmin = qk_h2f((uint16_t)(h0 >> 16));                  \
                    uint32_t tq = tbase + (lane + 32u) * 4u;                    \
                    red[tq] = d * (float)(int)s0; red[tq + 1u] = d * (float)(int)s1; \
                    red[tq + 2u] = dmin * (float)(int)n0; red[tq + 3u] = dmin * (float)(int)n1; \
                }                                                               \
                __syncthreads();                                                \
                uint32_t cend = cb + 2u < unb ? cb + 2u : unb;                  \
                uint32_t tp = tbase + m * 4u;                                   \
                for (uint32_t b = cb; b < cend; b++) {                          \
                    float xl0 = x[xo + 0u], xl1 = x[xo + 1u];                   \
                    float xl2 = x[xo + 2u], xl3 = x[xo + 3u];                   \
                    float xh0 = x[xo + 32u], xh1 = x[xo + 33u];                 \
                    float xh2 = x[xo + 34u], xh3 = x[xo + 35u];                 \
                    float sxl = ((xl0 + xl1) + (xl2 + xl3));                    \
                    float sxh = ((xh0 + xh1) + (xh2 + xh3));                    \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o0 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 0u;                                  \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a0 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o1 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 32u;                                 \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a1 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o2 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 64u;                                 \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a2 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o3 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 96u;                                 \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a3 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o4 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 128u;                                \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a4 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o5 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 160u;                                \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a5 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o6 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 192u;                                \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a6 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    {                                                           \
                        uint32_t q = qk_w32(W, (o7 + bo + 4u + lane) * 4u);     \
                        uint32_t tq = tp + 224u;                                \
                        float t0 = (((float)(int)((q >> 0u) & 15u) * xl0 + (float)(int)((q >> 8u) & 15u) * xl1) + ((float)(int)((q >> 16u) & 15u) * xl2 + (float)(int)((q >> 24u) & 15u) * xl3)); \
                        float t1 = (((float)(int)((q >> 4u) & 15u) * xh0 + (float)(int)((q >> 12u) & 15u) * xh1) + ((float)(int)((q >> 20u) & 15u) * xh2 + (float)(int)((q >> 28u) & 15u) * xh3)); \
                        a7 += (red[tq] * t0 + red[tq + 1u] * t1) -              \
                              (red[tq + 2u] * sxl + red[tq + 3u] * sxh);        \
                    }                                                           \
                    xo += 256u; bo += 36u; tp += 16u;                           \
                }                                                               \
                __syncthreads();                                                \
            }                                                                   \
            red[li * 8u + 0u] = a0;                                             \
            red[li * 8u + 1u] = a1;                                             \
            red[li * 8u + 2u] = a2;                                             \
            red[li * 8u + 3u] = a3;                                             \
            red[li * 8u + 4u] = a4;                                             \
            red[li * 8u + 5u] = a5;                                             \
            red[li * 8u + 6u] = a6;                                             \
            red[li * 8u + 7u] = a7;                                             \
            __syncthreads();                                                    \
            uint32_t pr = lane & 7u;                                            \
            uint32_t pb = (li - pr) * 8u + pr;                                  \
            float ps = (((red[pb + 0u] + red[pb + 8u]) + (red[pb + 16u] + red[pb + 24u])) + ((red[pb + 32u] + red[pb + 40u]) + (red[pb + 48u] + red[pb + 56u]))); \
            red[li * 8u + pr] = ps;                                             \
            __syncthreads();                                                    \
            if (lane < 8u) {                                                    \
                uint32_t row = rb + lane;                                       \
                if (row < n) {                                                  \
                    uint32_t sb = li * 8u + lane;                               \
                    Y[row] = ((red[sb + 0u] + red[sb + 64u]) + (red[sb + 128u] + red[sb + 192u])); \
                }                                                               \
            }                                                                   \
            __syncthreads();                                                    \
        }                                                                       \
    } while (0)

/* gate/up Q4_K GEMV with the SwiGLU combine folded in: the gate rows land in a
 * scratch buffer, the up rows straight into h, and the epilogue writes
 * h = silu(g) * u, so the separate silu_mul dispatch and its two
 * intermediates disappear. */
// q8b_rows_per_group 16 N
__global__ void __launch_bounds__(64) q4k_gate_silu(
    const uint8_t *Wg, const uint8_t *Wu, float *H, int N,
    const float *x, int K, float *gs)
{
    __shared__ float red[512];
    uint32_t li = threadIdx.x;
    uint32_t lane = li & 31u;
    uint32_t grp = li >> 5;
    uint32_t unb = (uint32_t)K / 256u;
    uint32_t m = lane >> 3;
    uint32_t xbase = m * 64u + (lane & 7u) * 4u;
    uint32_t nch = (unb + 1u) / 2u;
    uint32_t tbase = grp * 256u;
    uint32_t tm = lane & 3u;
    uint32_t sha = (tm & 1u) * 16u;
    uint32_t hi = tm >= 2u;
    uint32_t smask = hi ? 15u : 63u;
    uint32_t hmask = hi ? 48u : 0u;
    uint32_t tbl_l = (lane >> 2) & 1u;
    uint32_t trl = lane >> 3;
    uint32_t gbase = blockIdx.x * 16u;
    KLLM_Q4K_GS_BODY(Wg, gs, (uint32_t)N, gbase);
    __syncthreads();
    KLLM_Q4K_GS_BODY(Wu, H, (uint32_t)N, gbase);
    __syncthreads();
    if (li < 16u) {
        uint32_t row = gbase + li;
        if (row < (uint32_t)N) {
            float g = gs[row];
            H[row] = (g / (1.0f + expf(-g))) * H[row];
        }
    }
}





#endif /* KUDACC_QC */

#endif /* !KUDA_SIM */

#ifdef __cplusplus
}
#endif
