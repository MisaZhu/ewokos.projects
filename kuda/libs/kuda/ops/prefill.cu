/* Batched dense Llama prefill kernels for gfx1151:
 *   - q4k_gemm_bt / q6k_gemm_bt: quantized projection over a tile of N
 *     tokens per warp (N = 2, 4 or 16 chosen by the caller), reusing each
 *     weight load across the tile so a prompt reads the weights once.
 *   - prefill_rope_q / prefill_rope_kv: RoPE and fp16/fp32 KV row stores.
 *   - attention_prefill_gqa_h64: causal GQA attention over T query rows.
 */
#ifdef KUDACC_AMDGPU
#include "quant.h"
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef _Float16 pg_h2 __attribute__((ext_vector_type(2)));
static inline __device__ pg_h2 pg_pack_h2(float a, float b)
{
    pg_h2 r = { (_Float16)a, (_Float16)b };
    return r;
}
static inline __device__ float pg_dot2(pg_h2 a, pg_h2 b, float c)
{
    return __builtin_amdgcn_fdot2(a, b, c, false);
}
static inline __device__ uint32_t pg_pack_h2u(float a, float b)
{
    pg_h2 r = { (_Float16)a, (_Float16)b };
    return __builtin_bit_cast(uint32_t, r);
}
static inline __device__ pg_h2 pg_h2_from_u(uint32_t u)
{
    return __builtin_bit_cast(pg_h2, u);
}

/* 6-bit packed scale/min decode for the two sub-blocks lane p (0..3) owns,
 * from the 12 scale bytes in the 16-byte block header.  Lanes p<2 hold the
 * low-6-bit layout, lanes p>=2 the nibble/high-bit layout; both read one
 * 16-bit halfword per lane and merge with a predicated mask. */
static inline __device__ void pg_q4k_scales(uint32_t w0, uint32_t w1,
        uint32_t w2, uint32_t sh, uint32_t msk,
        float *s0, float *m0, float *s1, float *m1)
{
    uint32_t Y = w0 >> sh;
    uint32_t Z = w1 >> sh;
    uint32_t W = w2 >> sh;
    uint32_t Slow = Y & 0x3F3Fu;
    uint32_t Mlow = Z & 0x3F3Fu;
    uint32_t Shigh = (W & 0x0F0Fu) | ((Y & 0xC0C0u) >> 2);
    uint32_t Mhigh = ((W >> 4) & 0x0F0Fu) | ((Z & 0xC0C0u) >> 2);
    uint32_t S16 = msk ? Shigh : Slow;
    uint32_t M16 = msk ? Mhigh : Mlow;
    *s0 = (float)(S16 & 63u);
    *m0 = (float)(M16 & 63u);
    *s1 = (float)((S16 >> 8) & 63u);
    *m1 = (float)((M16 >> 8) & 63u);
}


__global__ void prefill_pack_q4k_x(const float *x, uint4 *xh, int T,
                                   int Tpad, int K)
{
    int lane = (int)threadIdx.x;
    int t = (int)blockIdx.x;
    int b = (int)blockIdx.y;
    int nb = K / 256;
    if (t >= Tpad || b >= nb) return;
    uint4 *dst = xh + (((size_t)b * Tpad + t) * 32) + lane;
    if (t >= T) {
        dst[0] = make_uint4(0u, 0u, 0u, 0u);
        return;
    }
    int p = lane >> 3, off = (lane & 7) * 4;
    const float *s = x + (size_t)t * K + b * 256 + 64 * p + off;
    float4 A = *(const float4 *)s;
    float4 C = *(const float4 *)(s + 32);
    dst[0] = make_uint4(pg_pack_h2u(A.x, C.x), pg_pack_h2u(A.y, C.y),
                        pg_pack_h2u(A.z, C.z), pg_pack_h2u(A.w, C.w));
}

#define PG_Q4K_KERNEL(NAME, NT) \
__global__ void NAME(const uint8_t *W, const float *x, float *y, \
                     int N, int K, int T, int stride, int toff) \
{ \
    int warp = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    int row0 = warp * 2; \
    int row1 = row0 + 1; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int lane = threadIdx.x & 31; \
    int nb = K / 256; \
    int p = lane >> 3, off = (lane & 7) * 4; \
    uint32_t sh = 16u * (uint32_t)(p & 1); \
    uint32_t msk = -(uint32_t)(p >> 1); \
    const uint8_t *rp0 = W + (size_t)row0 * nb * 144; \
    const uint8_t *rp1 = W + (size_t)row1 * nb * 144; \
    const uint4 *xp = (const uint4 *)x; \
    float a0[NT], a1[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { a0[t] = 0.0f; a1[t] = 0.0f; } \
    for (int b = 0; b < nb; b++) { \
        const uint8_t *blk0 = rp0 + (size_t)b * 144; \
        const uint8_t *blk1 = rp1 + (size_t)b * 144; \
        uint4 hd0 = *(const uint4 *)blk0; \
        uint4 hd1 = *(const uint4 *)blk1; \
        uint32_t q0 = *(const uint32_t *)(blk0 + 16 + lane * 4); \
        uint32_t q1 = *(const uint32_t *)(blk1 + 16 + lane * 4); \
        float s00, m00, s01, m01, s10, m10, s11, m11; \
        pg_q4k_scales(hd0.y, hd0.z, hd0.w, sh, msk, &s00, &m00, &s01, &m01); \
        pg_q4k_scales(hd1.y, hd1.z, hd1.w, sh, msk, &s10, &m10, &s11, &m11); \
        float d0 = qk_h2f((uint16_t)(hd0.x & 0xffffu)); \
        float dm0 = qk_h2f((uint16_t)(hd0.x >> 16)); \
        float d1 = qk_h2f((uint16_t)(hd1.x & 0xffffu)); \
        float dm1 = qk_h2f((uint16_t)(hd1.x >> 16)); \
        float ds00 = d0 * s00, mm00 = dm0 * m00; \
        float ds01 = d0 * s01, mm01 = dm0 * m01; \
        float ds10 = d1 * s10, mm10 = dm1 * m10; \
        float ds11 = d1 * s11, mm11 = dm1 * m11; \
        float w00 = ds00 * (float)(q0 & 0xFu) - mm00; \
        float w01 = ds01 * (float)((q0 >> 4) & 0xFu) - mm01; \
        float w02 = ds00 * (float)((q0 >> 8) & 0xFu) - mm00; \
        float w03 = ds01 * (float)((q0 >> 12) & 0xFu) - mm01; \
        float w04 = ds00 * (float)((q0 >> 16) & 0xFu) - mm00; \
        float w05 = ds01 * (float)((q0 >> 20) & 0xFu) - mm01; \
        float w06 = ds00 * (float)((q0 >> 24) & 0xFu) - mm00; \
        float w07 = ds01 * (float)(q0 >> 28) - mm01; \
        float w10 = ds10 * (float)(q1 & 0xFu) - mm10; \
        float w11 = ds11 * (float)((q1 >> 4) & 0xFu) - mm11; \
        float w12 = ds10 * (float)((q1 >> 8) & 0xFu) - mm10; \
        float w13 = ds11 * (float)((q1 >> 12) & 0xFu) - mm11; \
        float w14 = ds10 * (float)((q1 >> 16) & 0xFu) - mm10; \
        float w15 = ds11 * (float)((q1 >> 20) & 0xFu) - mm11; \
        float w16 = ds10 * (float)((q1 >> 24) & 0xFu) - mm10; \
        float w17 = ds11 * (float)(q1 >> 28) - mm11; \
        pg_h2 h00 = pg_pack_h2(w00, w01); \
        pg_h2 h01 = pg_pack_h2(w02, w03); \
        pg_h2 h02 = pg_pack_h2(w04, w05); \
        pg_h2 h03 = pg_pack_h2(w06, w07); \
        pg_h2 h10 = pg_pack_h2(w10, w11); \
        pg_h2 h11 = pg_pack_h2(w12, w13); \
        pg_h2 h12 = pg_pack_h2(w14, w15); \
        pg_h2 h13 = pg_pack_h2(w16, w17); \
        const uint4 *xr = xp + ((((size_t)b * stride + (toff + tt)) * 32) + lane); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
                uint4 xv = xr[t * 32]; \
                pg_h2 xa = pg_h2_from_u(xv.x); \
                pg_h2 xb = pg_h2_from_u(xv.y); \
                pg_h2 xc = pg_h2_from_u(xv.z); \
                pg_h2 xd = pg_h2_from_u(xv.w); \
                a0[t] = pg_dot2(h00, xa, a0[t]); a0[t] = pg_dot2(h01, xb, a0[t]); \
                a0[t] = pg_dot2(h02, xc, a0[t]); a0[t] = pg_dot2(h03, xd, a0[t]); \
                a1[t] = pg_dot2(h10, xa, a1[t]); a1[t] = pg_dot2(h11, xb, a1[t]); \
                a1[t] = pg_dot2(h12, xc, a1[t]); a1[t] = pg_dot2(h13, xd, a1[t]); \
            } \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k = 16; k > 0; k >>= 1) { \
            a0[t] += __shfl_xor_sync(0xffffffffu, a0[t], k); \
            a1[t] += __shfl_xor_sync(0xffffffffu, a1[t], k); \
        } \
    } \
    if (lane == 0) { \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
                y[(size_t)(tt + t) * N + row0] = a0[t]; \
                y[(size_t)(tt + t) * N + row1] = a1[t]; \
            } \
        } \
    } \
}


#define PG_Q4K_KERNEL_GU_T(NAME, NT) \
__global__ void NAME(const uint8_t *Wg, const uint8_t *Wu, const float *x, float *y, \
                     int N, int K, int T, int stride, int toff) \
{ \
    int row = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    int wl = (threadIdx.x >> 5); \
    __shared__ float ep[8 * NT]; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int lane = threadIdx.x & 31; \
    int nb = K / 256; \
    int p = lane >> 3, off = (lane & 7) * 4; \
    uint32_t sh = 16u * (uint32_t)(p & 1); \
    uint32_t msk = -(uint32_t)(p >> 1); \
    const uint8_t *rp0 = Wg + (size_t)row * nb * 144; \
    const uint8_t *rp1 = Wu + (size_t)row * nb * 144; \
    const uint4 *xp = (const uint4 *)x; \
    float a0[NT], a1[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { a0[t] = 0.0f; a1[t] = 0.0f; } \
    for (int b = 0; b < nb; b++) { \
        const uint8_t *blk0 = rp0 + (size_t)b * 144; \
        const uint8_t *blk1 = rp1 + (size_t)b * 144; \
        uint4 hd0 = *(const uint4 *)blk0; \
        uint4 hd1 = *(const uint4 *)blk1; \
        uint32_t q0 = *(const uint32_t *)(blk0 + 16 + lane * 4); \
        uint32_t q1 = *(const uint32_t *)(blk1 + 16 + lane * 4); \
        float s00, m00, s01, m01, s10, m10, s11, m11; \
        pg_q4k_scales(hd0.y, hd0.z, hd0.w, sh, msk, &s00, &m00, &s01, &m01); \
        pg_q4k_scales(hd1.y, hd1.z, hd1.w, sh, msk, &s10, &m10, &s11, &m11); \
        float d0 = qk_h2f((uint16_t)(hd0.x & 0xffffu)); \
        float dm0 = qk_h2f((uint16_t)(hd0.x >> 16)); \
        float d1 = qk_h2f((uint16_t)(hd1.x & 0xffffu)); \
        float dm1 = qk_h2f((uint16_t)(hd1.x >> 16)); \
        float ds00 = d0 * s00, mm00 = dm0 * m00; \
        float ds01 = d0 * s01, mm01 = dm0 * m01; \
        float ds10 = d1 * s10, mm10 = dm1 * m10; \
        float ds11 = d1 * s11, mm11 = dm1 * m11; \
        float w00 = ds00 * (float)(q0 & 0xFu) - mm00; \
        float w01 = ds01 * (float)((q0 >> 4) & 0xFu) - mm01; \
        float w02 = ds00 * (float)((q0 >> 8) & 0xFu) - mm00; \
        float w03 = ds01 * (float)((q0 >> 12) & 0xFu) - mm01; \
        float w04 = ds00 * (float)((q0 >> 16) & 0xFu) - mm00; \
        float w05 = ds01 * (float)((q0 >> 20) & 0xFu) - mm01; \
        float w06 = ds00 * (float)((q0 >> 24) & 0xFu) - mm00; \
        float w07 = ds01 * (float)(q0 >> 28) - mm01; \
        float w10 = ds10 * (float)(q1 & 0xFu) - mm10; \
        float w11 = ds11 * (float)((q1 >> 4) & 0xFu) - mm11; \
        float w12 = ds10 * (float)((q1 >> 8) & 0xFu) - mm10; \
        float w13 = ds11 * (float)((q1 >> 12) & 0xFu) - mm11; \
        float w14 = ds10 * (float)((q1 >> 16) & 0xFu) - mm10; \
        float w15 = ds11 * (float)((q1 >> 20) & 0xFu) - mm11; \
        float w16 = ds10 * (float)((q1 >> 24) & 0xFu) - mm10; \
        float w17 = ds11 * (float)(q1 >> 28) - mm11; \
        pg_h2 h00 = pg_pack_h2(w00, w01); \
        pg_h2 h01 = pg_pack_h2(w02, w03); \
        pg_h2 h02 = pg_pack_h2(w04, w05); \
        pg_h2 h03 = pg_pack_h2(w06, w07); \
        pg_h2 h10 = pg_pack_h2(w10, w11); \
        pg_h2 h11 = pg_pack_h2(w12, w13); \
        pg_h2 h12 = pg_pack_h2(w14, w15); \
        pg_h2 h13 = pg_pack_h2(w16, w17); \
        const uint4 *xr = xp + ((((size_t)b * stride + (toff + tt)) * 32) + lane); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
                uint4 xv = xr[t * 32]; \
                pg_h2 xa = pg_h2_from_u(xv.x); \
                pg_h2 xb = pg_h2_from_u(xv.y); \
                pg_h2 xc = pg_h2_from_u(xv.z); \
                pg_h2 xd = pg_h2_from_u(xv.w); \
                a0[t] = pg_dot2(h00, xa, a0[t]); a0[t] = pg_dot2(h01, xb, a0[t]); \
                a0[t] = pg_dot2(h02, xc, a0[t]); a0[t] = pg_dot2(h03, xd, a0[t]); \
                a1[t] = pg_dot2(h10, xa, a1[t]); a1[t] = pg_dot2(h11, xb, a1[t]); \
                a1[t] = pg_dot2(h12, xc, a1[t]); a1[t] = pg_dot2(h13, xd, a1[t]); \
            } \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k = 16; k > 0; k >>= 1) { \
            a0[t] += __shfl_xor_sync(0xffffffffu, a0[t], k); \
            a1[t] += __shfl_xor_sync(0xffffffffu, a1[t], k); \
        } \
    } \
    if (lane == 0) { \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
                ep[(wl * 2 + 0) * NT + t] = a0[t]; \
                ep[(wl * 2 + 1) * NT + t] = a1[t]; \
            } \
        } \
    } \
    __syncthreads(); \
    if (lane < ntok) { \
        float gv = ep[(wl * 2 + 0) * NT + lane]; \
        float uv = ep[(wl * 2 + 1) * NT + lane]; \
        float dd = 1.0f + expf(-gv); \
        y[(size_t)(tt + lane) * N + row] = (dd == INFINITY ? gv * 0.0f : gv / dd) * uv; \
    } \
}


#define PG_Q4K_KERNEL_GU4_F(NAME, NT) \
__global__ void NAME(const uint8_t *Wg, const uint8_t *Wu, const float *x, float *y, \
                     int N, int K, int T) \
{ \
    int warp = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    int row0 = warp * 2; \
    int row1 = row0 + 1; \
    int wl = (threadIdx.x >> 5); \
    __shared__ float ep[16 * NT]; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int xstride = ((T + 19) / 20) * 20; \
    int lane = threadIdx.x & 31; \
    int nb = K / 256; \
    int p = lane >> 3, off = (lane & 7) * 4; \
    uint32_t sh = 16u * (uint32_t)(p & 1); \
    uint32_t msk = -(uint32_t)(p >> 1); \
    const uint8_t *rp0 = Wg + (size_t)row0 * nb * 144; \
    const uint8_t *rp1 = Wg + (size_t)row1 * nb * 144; \
    const uint8_t *rp2 = Wu + (size_t)row0 * nb * 144; \
    const uint8_t *rp3 = Wu + (size_t)row1 * nb * 144; \
    const uint4 *xp = (const uint4 *)x; \
    float a0[NT], a1[NT], a2[NT], a3[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { a0[t] = 0.0f; a1[t] = 0.0f; a2[t] = 0.0f; a3[t] = 0.0f; } \
    for (int b = 0; b < nb; b++) { \
        pg_h2 h[4][4]; \
        _Pragma("unroll") \
        for (int q = 0; q < 4; q++) { \
            const uint8_t *rp = (q == 0) ? rp0 : (q == 1) ? rp1 : (q == 2) ? rp2 : rp3; \
            const uint8_t *blk = rp + (size_t)b * 144; \
            uint4 hd = *(const uint4 *)blk; \
            uint32_t qv = *(const uint32_t *)(blk + 16 + lane * 4); \
            float s0, m0, s1, m1; \
            pg_q4k_scales(hd.y, hd.z, hd.w, sh, msk, &s0, &m0, &s1, &m1); \
            float d = qk_h2f((uint16_t)(hd.x & 0xffffu)); \
            float dm = qk_h2f((uint16_t)(hd.x >> 16)); \
            float ds0 = d * s0, mm0 = dm * m0, ds1 = d * s1, mm1 = dm * m1; \
            float w0 = ds0 * (float)(qv & 0xFu) - mm0; \
            float w1 = ds1 * (float)((qv >> 4) & 0xFu) - mm1; \
            float w2 = ds0 * (float)((qv >> 8) & 0xFu) - mm0; \
            float w3 = ds1 * (float)((qv >> 12) & 0xFu) - mm1; \
            float w4 = ds0 * (float)((qv >> 16) & 0xFu) - mm0; \
            float w5 = ds1 * (float)((qv >> 20) & 0xFu) - mm1; \
            float w6 = ds0 * (float)((qv >> 24) & 0xFu) - mm0; \
            float w7 = ds1 * (float)(qv >> 28) - mm1; \
            h[q][0] = pg_pack_h2(w0, w1); \
            h[q][1] = pg_pack_h2(w2, w3); \
            h[q][2] = pg_pack_h2(w4, w5); \
            h[q][3] = pg_pack_h2(w6, w7); \
        } \
        const uint4 *xr = xp + (((size_t)b * xstride + tt) * 32 + lane); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            uint4 xv = xr[t * 32]; \
            pg_h2 xa = pg_h2_from_u(xv.x); \
            pg_h2 xb = pg_h2_from_u(xv.y); \
            pg_h2 xc = pg_h2_from_u(xv.z); \
            pg_h2 xd = pg_h2_from_u(xv.w); \
            a0[t] = pg_dot2(h[0][0], xa, a0[t]); a0[t] = pg_dot2(h[0][1], xb, a0[t]); \
            a0[t] = pg_dot2(h[0][2], xc, a0[t]); a0[t] = pg_dot2(h[0][3], xd, a0[t]); \
            a1[t] = pg_dot2(h[1][0], xa, a1[t]); a1[t] = pg_dot2(h[1][1], xb, a1[t]); \
            a1[t] = pg_dot2(h[1][2], xc, a1[t]); a1[t] = pg_dot2(h[1][3], xd, a1[t]); \
            a2[t] = pg_dot2(h[2][0], xa, a2[t]); a2[t] = pg_dot2(h[2][1], xb, a2[t]); \
            a2[t] = pg_dot2(h[2][2], xc, a2[t]); a2[t] = pg_dot2(h[2][3], xd, a2[t]); \
            a3[t] = pg_dot2(h[3][0], xa, a3[t]); a3[t] = pg_dot2(h[3][1], xb, a3[t]); \
            a3[t] = pg_dot2(h[3][2], xc, a3[t]); a3[t] = pg_dot2(h[3][3], xd, a3[t]); \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k = 16; k > 0; k >>= 1) { \
            a0[t] += __shfl_xor_sync(0xffffffffu, a0[t], k); \
            a1[t] += __shfl_xor_sync(0xffffffffu, a1[t], k); \
            a2[t] += __shfl_xor_sync(0xffffffffu, a2[t], k); \
            a3[t] += __shfl_xor_sync(0xffffffffu, a3[t], k); \
        } \
    } \
    if (lane == 0) { \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            ep[(wl * 4 + 0) * NT + t] = a0[t]; \
            ep[(wl * 4 + 1) * NT + t] = a1[t]; \
            ep[(wl * 4 + 2) * NT + t] = a2[t]; \
            ep[(wl * 4 + 3) * NT + t] = a3[t]; \
        } \
    } \
    __syncthreads(); \
    if (lane < ntok) { \
        size_t tok = (size_t)(tt + lane); \
        float gv0 = ep[(wl * 4 + 0) * NT + lane]; \
        float uv0 = ep[(wl * 4 + 2) * NT + lane]; \
        float d0 = 1.0f + expf(-gv0); \
        float h0 = (d0 == INFINITY ? gv0 * 0.0f : gv0 / d0) * uv0; \
        float gv1 = ep[(wl * 4 + 1) * NT + lane]; \
        float uv1 = ep[(wl * 4 + 3) * NT + lane]; \
        float d1 = 1.0f + expf(-gv1); \
        float h1 = (d1 == INFINITY ? gv1 * 0.0f : gv1 / d1) * uv1; \
        *(float2 *)(y + tok * N + row0) = make_float2(h0, h1); \
    } \
}

#define PG_Q4K_KERNEL_R4(NAME, NT) \
__global__ void NAME(const uint8_t *W, const float *x, float *y, \
                     int N, int K, int T) \
{ \
    int warp = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    int row0 = warp * 4; \
    int r1 = row0 + 1; \
    int r2 = row0 + 2; \
    int r3 = row0 + 3; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int xstride = ((T + 19) / 20) * 20; \
    int lane = threadIdx.x & 31; \
    int nb = K / 256; \
    int p = lane >> 3, off = (lane & 7) * 4; \
    uint32_t sh = 16u * (uint32_t)(p & 1); \
    uint32_t msk = -(uint32_t)(p >> 1); \
    const uint8_t *rp0 = W + (size_t)row0 * nb * 144; \
    const uint8_t *rp1 = W + (size_t)r1 * nb * 144; \
    const uint8_t *rp2 = W + (size_t)r2 * nb * 144; \
    const uint8_t *rp3 = W + (size_t)r3 * nb * 144; \
    const uint4 *xp = (const uint4 *)x; \
    float a0[NT], a1[NT], a2[NT], a3[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { a0[t] = 0.0f; a1[t] = 0.0f; a2[t] = 0.0f; a3[t] = 0.0f; } \
    for (int b = 0; b < nb; b++) { \
        pg_h2 h[4][4]; \
        _Pragma("unroll") \
        for (int q = 0; q < 4; q++) { \
            const uint8_t *rp = (q == 0) ? rp0 : (q == 1) ? rp1 : (q == 2) ? rp2 : rp3; \
            const uint8_t *blk = rp + (size_t)b * 144; \
            uint4 hd = *(const uint4 *)blk; \
            uint32_t qv = *(const uint32_t *)(blk + 16 + lane * 4); \
            float s0, m0, s1, m1; \
            pg_q4k_scales(hd.y, hd.z, hd.w, sh, msk, &s0, &m0, &s1, &m1); \
            float d = qk_h2f((uint16_t)(hd.x & 0xffffu)); \
            float dm = qk_h2f((uint16_t)(hd.x >> 16)); \
            float ds0 = d * s0, mm0 = dm * m0, ds1 = d * s1, mm1 = dm * m1; \
            float w0 = ds0 * (float)(qv & 0xFu) - mm0; \
            float w1 = ds1 * (float)((qv >> 4) & 0xFu) - mm1; \
            float w2 = ds0 * (float)((qv >> 8) & 0xFu) - mm0; \
            float w3 = ds1 * (float)((qv >> 12) & 0xFu) - mm1; \
            float w4 = ds0 * (float)((qv >> 16) & 0xFu) - mm0; \
            float w5 = ds1 * (float)((qv >> 20) & 0xFu) - mm1; \
            float w6 = ds0 * (float)((qv >> 24) & 0xFu) - mm0; \
            float w7 = ds1 * (float)(qv >> 28) - mm1; \
            h[q][0] = pg_pack_h2(w0, w1); \
            h[q][1] = pg_pack_h2(w2, w3); \
            h[q][2] = pg_pack_h2(w4, w5); \
            h[q][3] = pg_pack_h2(w6, w7); \
        } \
        const uint4 *xr = xp + (((size_t)b * xstride + tt) * 32 + lane); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            uint4 xv = xr[t * 32]; \
            pg_h2 xa = pg_h2_from_u(xv.x); \
            pg_h2 xb = pg_h2_from_u(xv.y); \
            pg_h2 xc = pg_h2_from_u(xv.z); \
            pg_h2 xd = pg_h2_from_u(xv.w); \
            a0[t] = pg_dot2(h[0][0], xa, a0[t]); a0[t] = pg_dot2(h[0][1], xb, a0[t]); \
            a0[t] = pg_dot2(h[0][2], xc, a0[t]); a0[t] = pg_dot2(h[0][3], xd, a0[t]); \
            a1[t] = pg_dot2(h[1][0], xa, a1[t]); a1[t] = pg_dot2(h[1][1], xb, a1[t]); \
            a1[t] = pg_dot2(h[1][2], xc, a1[t]); a1[t] = pg_dot2(h[1][3], xd, a1[t]); \
            a2[t] = pg_dot2(h[2][0], xa, a2[t]); a2[t] = pg_dot2(h[2][1], xb, a2[t]); \
            a2[t] = pg_dot2(h[2][2], xc, a2[t]); a2[t] = pg_dot2(h[2][3], xd, a2[t]); \
            a3[t] = pg_dot2(h[3][0], xa, a3[t]); a3[t] = pg_dot2(h[3][1], xb, a3[t]); \
            a3[t] = pg_dot2(h[3][2], xc, a3[t]); a3[t] = pg_dot2(h[3][3], xd, a3[t]); \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k = 16; k > 0; k >>= 1) { \
            a0[t] += __shfl_xor_sync(0xffffffffu, a0[t], k); \
            a1[t] += __shfl_xor_sync(0xffffffffu, a1[t], k); \
            a2[t] += __shfl_xor_sync(0xffffffffu, a2[t], k); \
            a3[t] += __shfl_xor_sync(0xffffffffu, a3[t], k); \
        } \
    } \
    if (lane == 0) { \
        float *yp = y + (size_t)tt * N + row0; \
        if (ntok == NT) { \
            _Pragma("unroll") \
            for (int t = 0; t < NT; t++) { \
                *(float4 *)yp = make_float4(a0[t], a1[t], a2[t], a3[t]); \
                yp += N; \
            } \
        } else { \
            _Pragma("unroll") \
            for (int t = 0; t < NT; t++) { \
                if (t < ntok) *(float4 *)yp = make_float4(a0[t], a1[t], a2[t], a3[t]); \
                yp += N; \
            } \
        } \
    } \
}
PG_Q4K_KERNEL_R4(q4k_gemm_bt20f, 20)
PG_Q4K_KERNEL_R4(q4k_gemm_r4t13, 13)
PG_Q4K_KERNEL_R4(q4k_gemm_r4t15, 15)

#define PG_Q6K_KERNEL(NAME, NT) \
__global__ void NAME(const uint8_t *W, const float *x, float *y, \
                     int N, int K, int T) \
{ \
    int row = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    if (row >= N) return; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int lane = threadIdx.x & 31; \
    int c = lane >> 4; \
    int k = lane & 15; \
    int ck = k >> 3; \
    int kk = k & 7; \
    int fo = 2 * (kk >> 2); \
    int is = ck * 8 + (kk >> 1); \
    int nb = K / 256; \
    const uint8_t *rowp = W + (size_t)row * nb * 210; \
    float a[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) a[t] = 0.0f; \
    for (int b = 0; b < nb; b += 2) { \
        int bb = b + c; \
        if (bb >= nb) continue; \
        const uint8_t *blk = rowp + (size_t)bb * 210; \
        float d = qk_h2f(qk_rd16(blk + 208)); \
        uint64_t q64 = *(const uint64_t *)(blk + k * 8); \
        uint64_t h64 = *(const uint64_t *)(blk + 128 + ck * 32 + ((kk * 8) & 31)); \
        uint32_t q0 = (uint32_t)q64, q1 = (uint32_t)(q64 >> 32); \
        uint32_t h0 = (uint32_t)h64, h1 = (uint32_t)(h64 >> 32); \
        float s0 = d * (float)((const int8_t *)blk)[192 + is]; \
        float s1 = d * (float)((const int8_t *)blk)[196 + is]; \
        float w0 = s0 * (float)((int)((q0 & 15u) | ((int)(((h0 >> fo) & 3u) << 4))) - 32); \
        float w1 = s0 * (float)((int)(((q0 >> 8) & 15u) | ((int)(((h0 >> fo) >> 8) & 3u) << 4)) - 32); \
        float w2 = s0 * (float)((int)(((q0 >> 16) & 15u) | ((int)(((h0 >> fo) >> 16) & 3u) << 4)) - 32); \
        float w3 = s0 * (float)((int)(((q0 >> 24) & 15u) | ((int)(((h0 >> fo) >> 24) & 3u) << 4)) - 32); \
        float w4 = s0 * (float)((int)((q1 & 15u) | ((int)(((h1 >> fo) & 3u) << 4))) - 32); \
        float w5 = s0 * (float)((int)(((q1 >> 8) & 15u) | ((int)(((h1 >> fo) >> 8) & 3u) << 4)) - 32); \
        float w6 = s0 * (float)((int)(((q1 >> 16) & 15u) | ((int)(((h1 >> fo) >> 16) & 3u) << 4)) - 32); \
        float w7 = s0 * (float)((int)(((q1 >> 24) & 15u) | ((int)(((h1 >> fo) >> 24) & 3u) << 4)) - 32); \
        float w8 = s1 * (float)((int)(((q0 >> 4) & 15u) | ((int)(((h0 >> fo) >> 4) & 3u) << 4)) - 32); \
        float w9 = s1 * (float)((int)(((q0 >> 12) & 15u) | ((int)(((h0 >> fo) >> 12) & 3u) << 4)) - 32); \
        float w10 = s1 * (float)((int)(((q0 >> 20) & 15u) | ((int)(((h0 >> fo) >> 20) & 3u) << 4)) - 32); \
        float w11 = s1 * (float)((int)(((q0 >> 28) & 15u) | ((int)(((h0 >> fo) >> 28) & 3u) << 4)) - 32); \
        float w12 = s1 * (float)((int)(((q1 >> 4) & 15u) | ((int)(((h1 >> fo) >> 4) & 3u) << 4)) - 32); \
        float w13 = s1 * (float)((int)(((q1 >> 12) & 15u) | ((int)(((h1 >> fo) >> 12) & 3u) << 4)) - 32); \
        float w14 = s1 * (float)((int)(((q1 >> 20) & 15u) | ((int)(((h1 >> fo) >> 20) & 3u) << 4)) - 32); \
        float w15 = s1 * (float)((int)(((q1 >> 28) & 15u) | ((int)(((h1 >> fo) >> 28) & 3u) << 4)) - 32); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
                const float *_xb = x + (size_t)(tt + t) * K + bb * 256 + ck * 128 + kk * 8; \
                float4 x0 = *(const float4 *)_xb; \
                float4 x1 = *(const float4 *)(_xb + 4); \
                float4 x2 = *(const float4 *)(_xb + 64); \
                float4 x3 = *(const float4 *)(_xb + 68); \
                a[t] += w0 * x0.x; \
                a[t] += w1 * x0.y; \
                a[t] += w2 * x0.z; \
                a[t] += w3 * x0.w; \
                a[t] += w4 * x1.x; \
                a[t] += w5 * x1.y; \
                a[t] += w6 * x1.z; \
                a[t] += w7 * x1.w; \
                a[t] += w8 * x2.x; \
                a[t] += w9 * x2.y; \
                a[t] += w10 * x2.z; \
                a[t] += w11 * x2.w; \
                a[t] += w12 * x3.x; \
                a[t] += w13 * x3.y; \
                a[t] += w14 * x3.z; \
                a[t] += w15 * x3.w; \
            } \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k2 = 16; k2 > 0; k2 >>= 1) \
            a[t] += __shfl_xor_sync(0xffffffffu, a[t], k2); \
    } \
    if (lane == 0) { \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) \
            if (t < ntok) y[(size_t)(tt + t) * N + row] = a[t]; \
    } \
}

#define PG_Q6K_KERNEL_F2(NAME, NT) \
__global__ void NAME(const uint8_t *W, const float *x, float *y, \
                     int N, int K, int T) \
{ \
    int warp = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    int row0 = warp * 2; \
    int row1 = row0 + 1; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int xstride = ((T + 19) / 20) * 20; \
    int lane = threadIdx.x & 31; \
    int c = lane >> 4; \
    int k = lane & 15; \
    int ck = k >> 3; \
    int kk = k & 7; \
    int fo = 2 * (kk >> 2); \
    int is = ck * 8 + (kk >> 1); \
    int nb = K / 256; \
    const uint8_t *rp0 = W + (size_t)row0 * nb * 210; \
    const uint8_t *rp1 = W + (size_t)row1 * nb * 210; \
    const uint4 *xp = (const uint4 *)x; \
    float a0[NT], a1[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { a0[t] = 0.0f; a1[t] = 0.0f; } \
    for (int b = 0; b < nb; b += 2) { \
        int bb = b + c; \
        if (bb >= nb) continue; \
        const uint8_t *blk0 = rp0 + (size_t)bb * 210; \
        const uint8_t *blk1 = rp1 + (size_t)bb * 210; \
        float d0 = qk_h2f(qk_rd16(blk0 + 208)); \
        float d1 = qk_h2f(qk_rd16(blk1 + 208)); \
        uint64_t q0 = *(const uint64_t *)(blk0 + k * 8); \
        uint64_t h0 = *(const uint64_t *)(blk0 + 128 + ck * 32 + ((kk * 8) & 31)); \
        uint64_t q1 = *(const uint64_t *)(blk1 + k * 8); \
        uint64_t h1 = *(const uint64_t *)(blk1 + 128 + ck * 32 + ((kk * 8) & 31)); \
        uint32_t q00 = (uint32_t)q0, q01 = (uint32_t)(q0 >> 32); \
        uint32_t h00 = (uint32_t)h0, h01 = (uint32_t)(h0 >> 32); \
        uint32_t q10 = (uint32_t)q1, q11 = (uint32_t)(q1 >> 32); \
        uint32_t h10 = (uint32_t)h1, h11 = (uint32_t)(h1 >> 32); \
        float s00 = d0 * (float)((const int8_t *)blk0)[192 + is]; \
        float s01 = d0 * (float)((const int8_t *)blk0)[196 + is]; \
        float s10 = d1 * (float)((const int8_t *)blk1)[192 + is]; \
        float s11 = d1 * (float)((const int8_t *)blk1)[196 + is]; \
        uint32_t hf00 = h00 >> fo, hf01 = h01 >> fo; \
        uint32_t hf10 = h10 >> fo, hf11 = h11 >> fo; \
        uint32_t cw00 = (q00 & 0x0F0F0F0Fu) | ((hf00 & 0x03030303u) << 4); \
        uint32_t cw01 = (q01 & 0x0F0F0F0Fu) | ((hf01 & 0x03030303u) << 4); \
        uint32_t cw10 = (q10 & 0x0F0F0F0Fu) | ((hf10 & 0x03030303u) << 4); \
        uint32_t cw11 = (q11 & 0x0F0F0F0Fu) | ((hf11 & 0x03030303u) << 4); \
        uint32_t ch00 = ((q00 >> 4) & 0x0F0F0F0Fu) | (((hf00 >> 4) & 0x03030303u) << 4); \
        uint32_t ch01 = ((q01 >> 4) & 0x0F0F0F0Fu) | (((hf01 >> 4) & 0x03030303u) << 4); \
        uint32_t ch10 = ((q10 >> 4) & 0x0F0F0F0Fu) | (((hf10 >> 4) & 0x03030303u) << 4); \
        uint32_t ch11 = ((q11 >> 4) & 0x0F0F0F0Fu) | (((hf11 >> 4) & 0x03030303u) << 4); \
        float b00 = -32.0f * s00, b01 = -32.0f * s01; \
        float b10 = -32.0f * s10, b11 = -32.0f * s11; \
        float w00 = (float)(cw00 & 0xFFu) * s00 + b00; \
        float w01 = (float)((cw00 >> 8) & 0xFFu) * s00 + b00; \
        float w02 = (float)((cw00 >> 16) & 0xFFu) * s00 + b00; \
        float w03 = (float)((cw00 >> 24) & 0xFFu) * s00 + b00; \
        float w04 = (float)(cw01 & 0xFFu) * s00 + b00; \
        float w05 = (float)((cw01 >> 8) & 0xFFu) * s00 + b00; \
        float w06 = (float)((cw01 >> 16) & 0xFFu) * s00 + b00; \
        float w07 = (float)((cw01 >> 24) & 0xFFu) * s00 + b00; \
        float w08 = (float)(ch00 & 0xFFu) * s01 + b01; \
        float w09 = (float)((ch00 >> 8) & 0xFFu) * s01 + b01; \
        float w10 = (float)((ch00 >> 16) & 0xFFu) * s01 + b01; \
        float w11 = (float)((ch00 >> 24) & 0xFFu) * s01 + b01; \
        float w12 = (float)(ch01 & 0xFFu) * s01 + b01; \
        float w13 = (float)((ch01 >> 8) & 0xFFu) * s01 + b01; \
        float w14 = (float)((ch01 >> 16) & 0xFFu) * s01 + b01; \
        float w15 = (float)((ch01 >> 24) & 0xFFu) * s01 + b01; \
        float v00 = (float)(cw10 & 0xFFu) * s10 + b10; \
        float v01 = (float)((cw10 >> 8) & 0xFFu) * s10 + b10; \
        float v02 = (float)((cw10 >> 16) & 0xFFu) * s10 + b10; \
        float v03 = (float)((cw10 >> 24) & 0xFFu) * s10 + b10; \
        float v04 = (float)(cw11 & 0xFFu) * s10 + b10; \
        float v05 = (float)((cw11 >> 8) & 0xFFu) * s10 + b10; \
        float v06 = (float)((cw11 >> 16) & 0xFFu) * s10 + b10; \
        float v07 = (float)((cw11 >> 24) & 0xFFu) * s10 + b10; \
        float v08 = (float)(ch10 & 0xFFu) * s11 + b11; \
        float v09 = (float)((ch10 >> 8) & 0xFFu) * s11 + b11; \
        float v10 = (float)((ch10 >> 16) & 0xFFu) * s11 + b11; \
        float v11 = (float)((ch10 >> 24) & 0xFFu) * s11 + b11; \
        float v12 = (float)(ch11 & 0xFFu) * s11 + b11; \
        float v13 = (float)((ch11 >> 8) & 0xFFu) * s11 + b11; \
        float v14 = (float)((ch11 >> 16) & 0xFFu) * s11 + b11; \
        float v15 = (float)((ch11 >> 24) & 0xFFu) * s11 + b11; \
        pg_h2 qw0 = pg_pack_h2(w00, w01); \
        pg_h2 qw1 = pg_pack_h2(w02, w03); \
        pg_h2 qw2 = pg_pack_h2(w04, w05); \
        pg_h2 qw3 = pg_pack_h2(w06, w07); \
        pg_h2 qw4 = pg_pack_h2(w08, w09); \
        pg_h2 qw5 = pg_pack_h2(w10, w11); \
        pg_h2 qw6 = pg_pack_h2(w12, w13); \
        pg_h2 qw7 = pg_pack_h2(w14, w15); \
        pg_h2 qv0 = pg_pack_h2(v00, v01); \
        pg_h2 qv1 = pg_pack_h2(v02, v03); \
        pg_h2 qv2 = pg_pack_h2(v04, v05); \
        pg_h2 qv3 = pg_pack_h2(v06, v07); \
        pg_h2 qv4 = pg_pack_h2(v08, v09); \
        pg_h2 qv5 = pg_pack_h2(v10, v11); \
        pg_h2 qv6 = pg_pack_h2(v12, v13); \
        pg_h2 qv7 = pg_pack_h2(v14, v15); \
        const uint4 *xr = xp + ((((size_t)bb * xstride + tt) * 16 + k) * 2); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            uint4 xv0 = xr[t * 32]; \
            uint4 xv1 = xr[t * 32 + 1]; \
            pg_h2 xa = pg_h2_from_u(xv0.x); \
            pg_h2 xb2 = pg_h2_from_u(xv0.y); \
            pg_h2 xc = pg_h2_from_u(xv0.z); \
            pg_h2 xd = pg_h2_from_u(xv0.w); \
            pg_h2 xe = pg_h2_from_u(xv1.x); \
            pg_h2 xf = pg_h2_from_u(xv1.y); \
            pg_h2 xg = pg_h2_from_u(xv1.z); \
            pg_h2 xh = pg_h2_from_u(xv1.w); \
            a0[t] = pg_dot2(qw0, xa, a0[t]); a1[t] = pg_dot2(qv0, xa, a1[t]); \
            a0[t] = pg_dot2(qw1, xb2, a0[t]); a1[t] = pg_dot2(qv1, xb2, a1[t]); \
            a0[t] = pg_dot2(qw2, xc, a0[t]); a1[t] = pg_dot2(qv2, xc, a1[t]); \
            a0[t] = pg_dot2(qw3, xd, a0[t]); a1[t] = pg_dot2(qv3, xd, a1[t]); \
            a0[t] = pg_dot2(qw4, xe, a0[t]); a1[t] = pg_dot2(qv4, xe, a1[t]); \
            a0[t] = pg_dot2(qw5, xf, a0[t]); a1[t] = pg_dot2(qv5, xf, a1[t]); \
            a0[t] = pg_dot2(qw6, xg, a0[t]); a1[t] = pg_dot2(qv6, xg, a1[t]); \
            a0[t] = pg_dot2(qw7, xh, a0[t]); a1[t] = pg_dot2(qv7, xh, a1[t]); \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k2 = 16; k2 > 0; k2 >>= 1) { \
            a0[t] += __shfl_xor_sync(0xffffffffu, a0[t], k2); \
            a1[t] += __shfl_xor_sync(0xffffffffu, a1[t], k2); \
        } \
    } \
    if (lane == 0) { \
        if (ntok == NT) { \
            _Pragma("unroll") \
            for (int t = 0; t < NT; t++) { \
                y[(size_t)(tt + t) * N + row0] = a0[t]; \
                y[(size_t)(tt + t) * N + row1] = a1[t]; \
            } \
        } else { \
            _Pragma("unroll") \
            for (int t = 0; t < NT; t++) { \
                if (t < ntok) { \
                    y[(size_t)(tt + t) * N + row0] = a0[t]; \
                    y[(size_t)(tt + t) * N + row1] = a1[t]; \
                } \
            } \
        } \
    } \
}
#define PG_Q6K_KERNEL_T2(NAME, NT) \
__global__ void NAME(const uint8_t *W, const float *x, float *y, \
                     int N, int K, int T, int stride, int toff) \
{ \
    int warp = (blockIdx.y * blockDim.x + threadIdx.x) >> 5; \
    int row0 = warp * 2; \
    int row1 = row0 + 1; \
    int tt = blockIdx.x * NT; \
    int ntok = T - tt; \
    if (ntok > NT) ntok = NT; \
    if (ntok <= 0) return; \
    int lane = threadIdx.x & 31; \
    int c = lane >> 4; \
    int k = lane & 15; \
    int ck = k >> 3; \
    int kk = k & 7; \
    int fo = 2 * (kk >> 2); \
    int is = ck * 8 + (kk >> 1); \
    int nb = K / 256; \
    const uint8_t *rp0 = W + (size_t)row0 * nb * 210; \
    const uint8_t *rp1 = W + (size_t)row1 * nb * 210; \
    const uint4 *xp = (const uint4 *)x; \
    float a0[NT], a1[NT]; \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { a0[t] = 0.0f; a1[t] = 0.0f; } \
    for (int b = 0; b < nb; b += 2) { \
        int bb = b + c; \
        if (bb >= nb) continue; \
        const uint8_t *blk0 = rp0 + (size_t)bb * 210; \
        const uint8_t *blk1 = rp1 + (size_t)bb * 210; \
        float d0 = qk_h2f(qk_rd16(blk0 + 208)); \
        float d1 = qk_h2f(qk_rd16(blk1 + 208)); \
        uint64_t q0 = *(const uint64_t *)(blk0 + k * 8); \
        uint64_t h0 = *(const uint64_t *)(blk0 + 128 + ck * 32 + ((kk * 8) & 31)); \
        uint64_t q1 = *(const uint64_t *)(blk1 + k * 8); \
        uint64_t h1 = *(const uint64_t *)(blk1 + 128 + ck * 32 + ((kk * 8) & 31)); \
        uint32_t q00 = (uint32_t)q0, q01 = (uint32_t)(q0 >> 32); \
        uint32_t h00 = (uint32_t)h0, h01 = (uint32_t)(h0 >> 32); \
        uint32_t q10 = (uint32_t)q1, q11 = (uint32_t)(q1 >> 32); \
        uint32_t h10 = (uint32_t)h1, h11 = (uint32_t)(h1 >> 32); \
        float s00 = d0 * (float)((const int8_t *)blk0)[192 + is]; \
        float s01 = d0 * (float)((const int8_t *)blk0)[196 + is]; \
        float s10 = d1 * (float)((const int8_t *)blk1)[192 + is]; \
        float s11 = d1 * (float)((const int8_t *)blk1)[196 + is]; \
        uint32_t hf00 = h00 >> fo, hf01 = h01 >> fo; \
        uint32_t hf10 = h10 >> fo, hf11 = h11 >> fo; \
        uint32_t cw00 = (q00 & 0x0F0F0F0Fu) | ((hf00 & 0x03030303u) << 4); \
        uint32_t cw01 = (q01 & 0x0F0F0F0Fu) | ((hf01 & 0x03030303u) << 4); \
        uint32_t cw10 = (q10 & 0x0F0F0F0Fu) | ((hf10 & 0x03030303u) << 4); \
        uint32_t cw11 = (q11 & 0x0F0F0F0Fu) | ((hf11 & 0x03030303u) << 4); \
        uint32_t ch00 = ((q00 >> 4) & 0x0F0F0F0Fu) | (((hf00 >> 4) & 0x03030303u) << 4); \
        uint32_t ch01 = ((q01 >> 4) & 0x0F0F0F0Fu) | (((hf01 >> 4) & 0x03030303u) << 4); \
        uint32_t ch10 = ((q10 >> 4) & 0x0F0F0F0Fu) | (((hf10 >> 4) & 0x03030303u) << 4); \
        uint32_t ch11 = ((q11 >> 4) & 0x0F0F0F0Fu) | (((hf11 >> 4) & 0x03030303u) << 4); \
        float b00 = -32.0f * s00, b01 = -32.0f * s01; \
        float b10 = -32.0f * s10, b11 = -32.0f * s11; \
        float w00 = (float)(cw00 & 0xFFu) * s00 + b00; \
        float w01 = (float)((cw00 >> 8) & 0xFFu) * s00 + b00; \
        float w02 = (float)((cw00 >> 16) & 0xFFu) * s00 + b00; \
        float w03 = (float)((cw00 >> 24) & 0xFFu) * s00 + b00; \
        float w04 = (float)(cw01 & 0xFFu) * s00 + b00; \
        float w05 = (float)((cw01 >> 8) & 0xFFu) * s00 + b00; \
        float w06 = (float)((cw01 >> 16) & 0xFFu) * s00 + b00; \
        float w07 = (float)((cw01 >> 24) & 0xFFu) * s00 + b00; \
        float w08 = (float)(ch00 & 0xFFu) * s01 + b01; \
        float w09 = (float)((ch00 >> 8) & 0xFFu) * s01 + b01; \
        float w10 = (float)((ch00 >> 16) & 0xFFu) * s01 + b01; \
        float w11 = (float)((ch00 >> 24) & 0xFFu) * s01 + b01; \
        float w12 = (float)(ch01 & 0xFFu) * s01 + b01; \
        float w13 = (float)((ch01 >> 8) & 0xFFu) * s01 + b01; \
        float w14 = (float)((ch01 >> 16) & 0xFFu) * s01 + b01; \
        float w15 = (float)((ch01 >> 24) & 0xFFu) * s01 + b01; \
        float v00 = (float)(cw10 & 0xFFu) * s10 + b10; \
        float v01 = (float)((cw10 >> 8) & 0xFFu) * s10 + b10; \
        float v02 = (float)((cw10 >> 16) & 0xFFu) * s10 + b10; \
        float v03 = (float)((cw10 >> 24) & 0xFFu) * s10 + b10; \
        float v04 = (float)(cw11 & 0xFFu) * s10 + b10; \
        float v05 = (float)((cw11 >> 8) & 0xFFu) * s10 + b10; \
        float v06 = (float)((cw11 >> 16) & 0xFFu) * s10 + b10; \
        float v07 = (float)((cw11 >> 24) & 0xFFu) * s10 + b10; \
        float v08 = (float)(ch10 & 0xFFu) * s11 + b11; \
        float v09 = (float)((ch10 >> 8) & 0xFFu) * s11 + b11; \
        float v10 = (float)((ch10 >> 16) & 0xFFu) * s11 + b11; \
        float v11 = (float)((ch10 >> 24) & 0xFFu) * s11 + b11; \
        float v12 = (float)(ch11 & 0xFFu) * s11 + b11; \
        float v13 = (float)((ch11 >> 8) & 0xFFu) * s11 + b11; \
        float v14 = (float)((ch11 >> 16) & 0xFFu) * s11 + b11; \
        float v15 = (float)((ch11 >> 24) & 0xFFu) * s11 + b11; \
        pg_h2 qw0 = pg_pack_h2(w00, w01); \
        pg_h2 qw1 = pg_pack_h2(w02, w03); \
        pg_h2 qw2 = pg_pack_h2(w04, w05); \
        pg_h2 qw3 = pg_pack_h2(w06, w07); \
        pg_h2 qw4 = pg_pack_h2(w08, w09); \
        pg_h2 qw5 = pg_pack_h2(w10, w11); \
        pg_h2 qw6 = pg_pack_h2(w12, w13); \
        pg_h2 qw7 = pg_pack_h2(w14, w15); \
        pg_h2 qv0 = pg_pack_h2(v00, v01); \
        pg_h2 qv1 = pg_pack_h2(v02, v03); \
        pg_h2 qv2 = pg_pack_h2(v04, v05); \
        pg_h2 qv3 = pg_pack_h2(v06, v07); \
        pg_h2 qv4 = pg_pack_h2(v08, v09); \
        pg_h2 qv5 = pg_pack_h2(v10, v11); \
        pg_h2 qv6 = pg_pack_h2(v12, v13); \
        pg_h2 qv7 = pg_pack_h2(v14, v15); \
        const uint4 *xr = xp + ((((size_t)bb * stride + (toff + tt)) * 16 + k) * 2); \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
            uint4 xv0 = xr[t * 32]; \
            uint4 xv1 = xr[t * 32 + 1]; \
            pg_h2 xa = pg_h2_from_u(xv0.x); \
            pg_h2 xb2 = pg_h2_from_u(xv0.y); \
            pg_h2 xc = pg_h2_from_u(xv0.z); \
            pg_h2 xd = pg_h2_from_u(xv0.w); \
            pg_h2 xe = pg_h2_from_u(xv1.x); \
            pg_h2 xf = pg_h2_from_u(xv1.y); \
            pg_h2 xg = pg_h2_from_u(xv1.z); \
            pg_h2 xh = pg_h2_from_u(xv1.w); \
            a0[t] = pg_dot2(qw0, xa, a0[t]); a0[t] = pg_dot2(qw1, xb2, a0[t]); \
            a0[t] = pg_dot2(qw2, xc, a0[t]); a0[t] = pg_dot2(qw3, xd, a0[t]); \
            a0[t] = pg_dot2(qw4, xe, a0[t]); a0[t] = pg_dot2(qw5, xf, a0[t]); \
            a0[t] = pg_dot2(qw6, xg, a0[t]); a0[t] = pg_dot2(qw7, xh, a0[t]); \
            a1[t] = pg_dot2(qv0, xa, a1[t]); a1[t] = pg_dot2(qv1, xb2, a1[t]); \
            a1[t] = pg_dot2(qv2, xc, a1[t]); a1[t] = pg_dot2(qv3, xd, a1[t]); \
            a1[t] = pg_dot2(qv4, xe, a1[t]); a1[t] = pg_dot2(qv5, xf, a1[t]); \
            a1[t] = pg_dot2(qv6, xg, a1[t]); a1[t] = pg_dot2(qv7, xh, a1[t]); \
            } \
        } \
    } \
    _Pragma("unroll") \
    for (int t = 0; t < NT; t++) { \
        for (int k2 = 16; k2 > 0; k2 >>= 1) { \
            a0[t] += __shfl_xor_sync(0xffffffffu, a0[t], k2); \
            a1[t] += __shfl_xor_sync(0xffffffffu, a1[t], k2); \
        } \
    } \
    if (lane == 0) { \
        _Pragma("unroll") \
        for (int t = 0; t < NT; t++) { \
            if (t < ntok) { \
                y[(size_t)(tt + t) * N + row0] = a0[t]; \
                y[(size_t)(tt + t) * N + row1] = a1[t]; \
            } \
        } \
    } \
}
PG_Q6K_KERNEL_F2(q6k_gemm_bt20f, 20)
PG_Q6K_KERNEL_F2(q6k_gemm_bt39f, 39)


__global__ void prefill_pack_q6k_x(const float *x, uint4 *xh, int T,
                                   int Tpad, int K)
{
    int lane = (int)threadIdx.x;
    int t = (int)blockIdx.x;
    int b = (int)blockIdx.y;
    int nb = K / 256;
    if (lane >= 16 || t >= Tpad || b >= nb) return;
    uint4 *dst = xh + ((((size_t)b * Tpad + t) * 16 + lane) * 2);
    if (t >= T) {
        dst[0] = make_uint4(0u, 0u, 0u, 0u);
        dst[1] = make_uint4(0u, 0u, 0u, 0u);
        return;
    }
    int ck = lane >> 3, kk = lane & 7;
    const float *s = x + (size_t)t * K + b * 256 + ck * 128 + kk * 8;
    float4 a0 = *(const float4 *)s;
    float4 a1 = *(const float4 *)(s + 4);
    float4 a2 = *(const float4 *)(s + 64);
    float4 a3 = *(const float4 *)(s + 68);
    dst[0] = make_uint4(pg_pack_h2u(a0.x, a0.y), pg_pack_h2u(a0.z, a0.w),
                        pg_pack_h2u(a1.x, a1.y), pg_pack_h2u(a1.z, a1.w));
    dst[1] = make_uint4(pg_pack_h2u(a2.x, a2.y), pg_pack_h2u(a2.z, a2.w),
                        pg_pack_h2u(a3.x, a3.y), pg_pack_h2u(a3.z, a3.w));
}


__global__ void prefill_pack_wmma_x(const float *x, uint4 *wh, int T, int K)
{
    int lane = (int)(threadIdx.x & 31u);
    int t = (int)blockIdx.x;
    int b = (int)blockIdx.y;
    int nb = K / 256;
    if (t >= 48 || b >= nb) return;
    uint4 *dst = wh + (((size_t)b * 48 + t) * 32) + lane;
    if (t >= T) {
        dst[0] = make_uint4(0u, 0u, 0u, 0u);
        return;
    }
    const float *s = x + (size_t)t * K + b * 256 + lane * 8;
    float4 A = *(const float4 *)s;
    float4 C = *(const float4 *)(s + 4);
    dst[0] = make_uint4(pg_pack_h2u(A.x, A.y), pg_pack_h2u(A.z, A.w),
                        pg_pack_h2u(C.x, C.y), pg_pack_h2u(C.z, C.w));
}

typedef _Float16 kf16x16 __attribute__((ext_vector_type(16)));
typedef float kf32x8 __attribute__((ext_vector_type(8)));

static inline __device__ void q4k_scale_p(uint32_t w0, uint32_t w1,
        uint32_t w2, int p, float *s0, float *m0, float *s1, float *m1)
{
    if (p == 0) {
        *s0 = (float)(w0 & 63u); *m0 = (float)(w1 & 63u);
        *s1 = (float)((w0 >> 8) & 63u); *m1 = (float)((w1 >> 8) & 63u);
    } else if (p == 1) {
        *s0 = (float)((w0 >> 16) & 63u); *m0 = (float)((w1 >> 16) & 63u);
        *s1 = (float)((w0 >> 24) & 63u); *m1 = (float)((w1 >> 24) & 63u);
    } else if (p == 2) {
        *s0 = (float)((w2 & 15u) | ((w0 >> 2) & 0x30u));
        *m0 = (float)(((w2 >> 4) & 15u) | ((w1 >> 2) & 0x30u));
        *s1 = (float)(((w2 >> 8) & 15u) | ((w0 >> 10) & 0x30u));
        *m1 = (float)(((w2 >> 12) & 15u) | ((w1 >> 10) & 0x30u));
    } else {
        *s0 = (float)(((w2 >> 16) & 15u) | ((w0 >> 18) & 0x30u));
        *m0 = (float)(((w2 >> 20) & 15u) | ((w1 >> 18) & 0x30u));
        *s1 = (float)(((w2 >> 24) & 15u) | ((w0 >> 26) & 0x30u));
        *m1 = (float)(((w2 >> 28) & 15u) | ((w1 >> 26) & 0x30u));
    }
}

#define W4_SET(R, Q, S) \
    R[0] = (_Float16)(ds * (float)(((Q).x >> (S + 0)) & 15u) - mm); \
    R[1] = (_Float16)(ds * (float)(((Q).x >> (S + 8)) & 15u) - mm); \
    R[2] = (_Float16)(ds * (float)(((Q).x >> (S + 16)) & 15u) - mm); \
    R[3] = (_Float16)(ds * (float)(((Q).x >> (S + 24)) & 15u) - mm); \
    R[4] = (_Float16)(ds * (float)(((Q).y >> (S + 0)) & 15u) - mm); \
    R[5] = (_Float16)(ds * (float)(((Q).y >> (S + 8)) & 15u) - mm); \
    R[6] = (_Float16)(ds * (float)(((Q).y >> (S + 16)) & 15u) - mm); \
    R[7] = (_Float16)(ds * (float)(((Q).y >> (S + 24)) & 15u) - mm); \
    R[8] = (_Float16)(ds * (float)(((Q).z >> (S + 0)) & 15u) - mm); \
    R[9] = (_Float16)(ds * (float)(((Q).z >> (S + 8)) & 15u) - mm); \
    R[10] = (_Float16)(ds * (float)(((Q).z >> (S + 16)) & 15u) - mm); \
    R[11] = (_Float16)(ds * (float)(((Q).z >> (S + 24)) & 15u) - mm); \
    R[12] = (_Float16)(ds * (float)(((Q).w >> (S + 0)) & 15u) - mm); \
    R[13] = (_Float16)(ds * (float)(((Q).w >> (S + 8)) & 15u) - mm); \
    R[14] = (_Float16)(ds * (float)(((Q).w >> (S + 16)) & 15u) - mm); \
    R[15] = (_Float16)(ds * (float)(((Q).w >> (S + 24)) & 15u) - mm);

static inline __device__ kf16x16 q4_deq_lo(uint4 q, float ds, float mm)
{
    kf16x16 r;
    W4_SET(r, q, 0)
    return r;
}
static inline __device__ kf16x16 q4_deq_hi(uint4 q, float ds, float mm)
{
    kf16x16 r;
    W4_SET(r, q, 4)
    return r;
}
#undef W4_SET

static inline __device__ kf16x16 wmma_ld_b(const uint4 *wh, int kb, int t, int sl)
{
    const uint4 *p = wh + (((size_t)kb * 48 + t) * 32 + sl * 2);
    return *(const kf16x16 *)p;
}

__global__ void q4k_gemm_wmma(const uint8_t *W, const uint4 *wh, float *y,
                              int N, int K, int T)
{
    int lane = (int)(threadIdx.x & 31u);
    int mbase = (int)blockIdx.x * 16;
    int nb = K / 256;
    int row = mbase + (lane & 15);
    const uint8_t *rp = W + (size_t)row * nb * 144;
    int t0 = lane & 15;
    int t1 = 16 + t0;
    int t2 = 32 + t0;
    kf32x8 c0 = {0,0,0,0,0,0,0,0};
    kf32x8 c1 = {0,0,0,0,0,0,0,0};
    kf32x8 c2 = {0,0,0,0,0,0,0,0};
    for (int kb = 0; kb < nb; kb++) {
        const uint8_t *blk = rp + (size_t)kb * 144;
        uint4 hd = *(const uint4 *)blk;
        float d = qk_h2f((uint16_t)(hd.x & 0xffffu));
        float dm = qk_h2f((uint16_t)(hd.x >> 16));
        _Pragma("clang loop unroll(disable)")
        for (int p = 0; p < 4; p++) {
            uint4 qa = *(const uint4 *)(blk + 16 + 32 * p);
            uint4 qb = *(const uint4 *)(blk + 16 + 32 * p + 16);
            float s0, m0, s1, m1;
            uint32_t shp = 16u * (uint32_t)(p & 1);
            uint32_t mskp = -(uint32_t)(p >> 1);
            pg_q4k_scales(hd.y, hd.z, hd.w, shp, mskp, &s0, &m0, &s1, &m1);
            float ds0 = d * s0, mm0 = dm * m0;
            float ds1 = d * s1, mm1 = dm * m1;
            _Pragma("unroll")
            for (int sl = 0; sl < 4; sl++) {
                kf16x16 a;
                if (sl == 0) a = q4_deq_lo(qa, ds0, mm0);
                else if (sl == 1) a = q4_deq_lo(qb, ds0, mm0);
                else if (sl == 2) a = q4_deq_hi(qa, ds1, mm1);
                else a = q4_deq_hi(qb, ds1, mm1);
                int ks = p * 4 + sl;
                kf16x16 b0 = wmma_ld_b(wh, kb, t0, ks);
                c0 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b0, c0);
                kf16x16 b1 = wmma_ld_b(wh, kb, t1, ks);
                c1 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b1, c1);
                kf16x16 b2 = wmma_ld_b(wh, kb, t2, ks);
                c2 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b2, c2);
            }
        }
    }
    int mh = lane >> 4;
    if (t0 < T) {
        float *yo = y + (size_t)t0 * N + mbase + mh;
        _Pragma("unroll")
        for (int j = 0; j < 8; j++) yo[j * 2] = c0[j];
    }
    if (t1 < T) {
        float *yo = y + (size_t)t1 * N + mbase + mh;
        _Pragma("unroll")
        for (int j = 0; j < 8; j++) yo[j * 2] = c1[j];
    }
    if (t2 < T) {
        float *yo = y + (size_t)t2 * N + mbase + mh;
        _Pragma("unroll")
        for (int j = 0; j < 8; j++) yo[j * 2] = c2[j];
    }
}



__global__ void q4k_gemm_wmma_k4(const uint8_t *W, const uint4 *wh, float *y,
                              int N, int K, int T)
{
    int wid = (int)(threadIdx.x >> 5);
    int lane = (int)(threadIdx.x & 31u);
    int mbase = (int)blockIdx.x * 16;
    int nb = K / 256;
    int row = mbase + (lane & 15);
    const uint8_t *rp = W + (size_t)row * nb * 144;
    int t0 = lane & 15;
    int t1 = 16 + t0;
    int t2 = 32 + t0;
    kf32x8 c0 = {0,0,0,0,0,0,0,0};
    kf32x8 c1 = {0,0,0,0,0,0,0,0};
    kf32x8 c2 = {0,0,0,0,0,0,0,0};
    for (int kb = wid; kb < nb; kb += 4) {
        const uint8_t *blk = rp + (size_t)kb * 144;
        uint4 hd = *(const uint4 *)blk;
        float d = qk_h2f((uint16_t)(hd.x & 0xffffu));
        float dm = qk_h2f((uint16_t)(hd.x >> 16));
        _Pragma("clang loop unroll(disable)")
        for (int p = 0; p < 4; p++) {
            uint4 qa = *(const uint4 *)(blk + 16 + 32 * p);
            uint4 qb = *(const uint4 *)(blk + 16 + 32 * p + 16);
            float s0, m0, s1, m1;
            uint32_t shp = 16u * (uint32_t)(p & 1);
            uint32_t mskp = -(uint32_t)(p >> 1);
            pg_q4k_scales(hd.y, hd.z, hd.w, shp, mskp, &s0, &m0, &s1, &m1);
            float ds0 = d * s0, mm0 = dm * m0;
            float ds1 = d * s1, mm1 = dm * m1;
            _Pragma("unroll")
            for (int sl = 0; sl < 4; sl++) {
                kf16x16 a;
                if (sl == 0) a = q4_deq_lo(qa, ds0, mm0);
                else if (sl == 1) a = q4_deq_lo(qb, ds0, mm0);
                else if (sl == 2) a = q4_deq_hi(qa, ds1, mm1);
                else a = q4_deq_hi(qb, ds1, mm1);
                int ks = p * 4 + sl;
                kf16x16 b0 = wmma_ld_b(wh, kb, t0, ks);
                c0 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b0, c0);
                kf16x16 b1 = wmma_ld_b(wh, kb, t1, ks);
                c1 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b1, c1);
                kf16x16 b2 = wmma_ld_b(wh, kb, t2, ks);
                c2 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b2, c2);
            }
        }
    }
    __shared__ float sh[4][24][32];
    _Pragma("unroll")
    for (int j = 0; j < 8; j++) {
        sh[wid][j][lane] = c0[j];
        sh[wid][8 + j][lane] = c1[j];
        sh[wid][16 + j][lane] = c2[j];
    }
    __syncthreads();
    if (wid == 0) {
        int mh = lane >> 4;
        float r0[8], r1[8], r2[8];
        _Pragma("unroll")
        for (int j = 0; j < 8; j++) {
            r0[j] = sh[0][j][lane] + sh[1][j][lane] +
                    sh[2][j][lane] + sh[3][j][lane];
            r1[j] = sh[0][8 + j][lane] + sh[1][8 + j][lane] +
                    sh[2][8 + j][lane] + sh[3][8 + j][lane];
            r2[j] = sh[0][16 + j][lane] + sh[1][16 + j][lane] +
                    sh[2][16 + j][lane] + sh[3][16 + j][lane];
        }
        if (t0 < T) {
            float *yo = y + (size_t)t0 * N + mbase + mh;
            _Pragma("unroll")
            for (int j = 0; j < 8; j++) yo[j * 2] = r0[j];
        }
        if (t1 < T) {
            float *yo = y + (size_t)t1 * N + mbase + mh;
            _Pragma("unroll")
            for (int j = 0; j < 8; j++) yo[j * 2] = r1[j];
        }
        if (t2 < T) {
            float *yo = y + (size_t)t2 * N + mbase + mh;
            _Pragma("unroll")
            for (int j = 0; j < 8; j++) yo[j * 2] = r2[j];
        }
    }
}

__global__ void q4k_qkv_wmma_k4(const uint8_t *Wq, const uint8_t *Wk,
                             const uint8_t *Wv, const uint4 *wh,
                             float *yq, float *yk, float *yv,
                             int Nq, int Nk, int K, int T,
                             int k_start, int v_start)
{
    int gx = (int)blockIdx.x;
    const uint8_t *W = Wq;
    float *y = yq;
    int N = Nq;
    int mbase;
    if (gx < k_start) {
        mbase = gx * 16;
    } else if (v_start > 0 && gx >= v_start) {
        W = Wv; y = yv; N = Nk;
        mbase = (gx - v_start) * 16;
    } else {
        W = Wk; y = yk; N = Nk;
        mbase = (gx - k_start) * 16;
    }
    int wid = (int)(threadIdx.x >> 5);
    int lane = (int)(threadIdx.x & 31u);
    int nb = K / 256;
    int row = mbase + (lane & 15);
    const uint8_t *rp = W + (size_t)row * nb * 144;
    int t0 = lane & 15;
    int t1 = 16 + t0;
    int t2 = 32 + t0;
    kf32x8 c0 = {0,0,0,0,0,0,0,0};
    kf32x8 c1 = {0,0,0,0,0,0,0,0};
    kf32x8 c2 = {0,0,0,0,0,0,0,0};
    for (int kb = wid; kb < nb; kb += 4) {
        const uint8_t *blk = rp + (size_t)kb * 144;
        uint4 hd = *(const uint4 *)blk;
        float d = qk_h2f((uint16_t)(hd.x & 0xffffu));
        float dm = qk_h2f((uint16_t)(hd.x >> 16));
        _Pragma("clang loop unroll(disable)")
        for (int p = 0; p < 4; p++) {
            uint4 qa = *(const uint4 *)(blk + 16 + 32 * p);
            uint4 qb = *(const uint4 *)(blk + 16 + 32 * p + 16);
            float s0, m0, s1, m1;
            uint32_t shp = 16u * (uint32_t)(p & 1);
            uint32_t mskp = -(uint32_t)(p >> 1);
            pg_q4k_scales(hd.y, hd.z, hd.w, shp, mskp, &s0, &m0, &s1, &m1);
            float ds0 = d * s0, mm0 = dm * m0;
            float ds1 = d * s1, mm1 = dm * m1;
            _Pragma("unroll")
            for (int sl = 0; sl < 4; sl++) {
                kf16x16 a;
                if (sl == 0) a = q4_deq_lo(qa, ds0, mm0);
                else if (sl == 1) a = q4_deq_lo(qb, ds0, mm0);
                else if (sl == 2) a = q4_deq_hi(qa, ds1, mm1);
                else a = q4_deq_hi(qb, ds1, mm1);
                int ks = p * 4 + sl;
                kf16x16 b0 = wmma_ld_b(wh, kb, t0, ks);
                c0 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b0, c0);
                kf16x16 b1 = wmma_ld_b(wh, kb, t1, ks);
                c1 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b1, c1);
                kf16x16 b2 = wmma_ld_b(wh, kb, t2, ks);
                c2 = __builtin_amdgcn_wmma_f32_16x16x16_f16_w32(a, b2, c2);
            }
        }
    }
    __shared__ float sh[4][24][32];
    _Pragma("unroll")
    for (int j = 0; j < 8; j++) {
        sh[wid][j][lane] = c0[j];
        sh[wid][8 + j][lane] = c1[j];
        sh[wid][16 + j][lane] = c2[j];
    }
    __syncthreads();
    if (wid == 0) {
        int mh = lane >> 4;
        float r0[8], r1[8], r2[8];
        _Pragma("unroll")
        for (int j = 0; j < 8; j++) {
            r0[j] = sh[0][j][lane] + sh[1][j][lane] +
                    sh[2][j][lane] + sh[3][j][lane];
            r1[j] = sh[0][8 + j][lane] + sh[1][8 + j][lane] +
                    sh[2][8 + j][lane] + sh[3][8 + j][lane];
            r2[j] = sh[0][16 + j][lane] + sh[1][16 + j][lane] +
                    sh[2][16 + j][lane] + sh[3][16 + j][lane];
        }
        if (t0 < T) {
            float *yo = y + (size_t)t0 * N + mbase + mh;
            _Pragma("unroll")
            for (int j = 0; j < 8; j++) yo[j * 2] = r0[j];
        }
        if (t1 < T) {
            float *yo = y + (size_t)t1 * N + mbase + mh;
            _Pragma("unroll")
            for (int j = 0; j < 8; j++) yo[j * 2] = r1[j];
        }
        if (t2 < T) {
            float *yo = y + (size_t)t2 * N + mbase + mh;
            _Pragma("unroll")
            for (int j = 0; j < 8; j++) yo[j * 2] = r2[j];
        }
    }
}

__global__ __launch_bounds__(256) void rmsadd_pack_wh(
        const float *a, const float *b, const float *gamma,
        float *s, float *y, uint4 *wh, int cols, float eps, int T)
{
    __shared__ float red[32];
    int t = (int)blockIdx.x;
    int tid = (int)threadIdx.x, lane = tid & 31, wid = tid >> 5;
    int nb = cols >> 8;
    if (t >= T) {
        int n4 = nb * 32;
        for (int ii = tid; ii < n4; ii += 256)
            wh[((size_t)(ii >> 5) * 48 + t) * 32 + (ii & 31)] =
                make_uint4(0u, 0u, 0u, 0u);
        return;
    }
    const float4 *pa4 = (const float4 *)(a + (size_t)t * cols);
    const float4 *pb4 = (const float4 *)(b + (size_t)t * cols);
    float4 *ps4 = (float4 *)(s + (size_t)t * cols);
    float4 *py4 = (float4 *)(y + (size_t)t * cols);
    const float4 *pg4 = (const float4 *)gamma;
    int jc = cols >> 2;
    float ss = 0.0f;
    for (int j = tid; j < jc; j += 256) {
        float4 u = pa4[j], v = pb4[j];
        float4 w = make_float4(u.x + v.x, u.y + v.y, u.z + v.z, u.w + v.w);
        ps4[j] = w;
        ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
    }
    for (int o = 16; o; o >>= 1)
        ss += __shfl_down_sync(0xffffffffu, ss, o);
    if (lane == 0) red[wid] = ss;
    __syncthreads();
    float tot = 0.0f;
    for (int w = 0; w < 8; w++) tot += red[w];
    float inv = rsqrtf(tot / (float)cols + eps);
    for (int j = tid; j < jc; j += 256) {
        float4 w = ps4[j], g = pg4[j];
        float4 yv = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        py4[j] = yv;
        int blk = j >> 6;
        int ln = (j >> 1) & 31;
        int sub = (j & 1) * 2;
        uint32_t *dst = (uint32_t *)wh +
            ((((size_t)blk * 48 + t) * 32 + ln) * 4) + sub;
        dst[0] = pg_pack_h2u(yv.x, yv.y);
        dst[1] = pg_pack_h2u(yv.z, yv.w);
    }
}

__device__ static inline float pg_silu_mul1(float gv, float uv)
{
    float dd = 1.0f + expf(-gv);
    return (dd == INFINITY ? gv * 0.0f : gv / dd) * uv;
}

__global__ __launch_bounds__(256) void silu_mul_pack(
        const float *g, const float *u, uint4 *dst,
        int n_tokens, int tpad, int K, int mode)
{
    __shared__ float sh[256];
    int tid = (int)threadIdx.x;
    int t = (int)blockIdx.x;
    int b = (int)blockIdx.y;
    int nb = K / 256;
    if (b >= nb) return;
    if (mode == 0) {
        if (t >= 48) return;
        if (t >= n_tokens) {
            if (tid < 32)
                dst[(((size_t)b * 48 + t) * 32) + tid] =
                    make_uint4(0u, 0u, 0u, 0u);
            return;
        }
        size_t i = (size_t)t * K + b * 256 + tid;
        sh[tid] = pg_silu_mul1(g[i], u[i]);
        __syncthreads();
        if (tid < 32) {
            const float *sp = &sh[tid * 8];
            float4 a = *(const float4 *)sp;
            float4 c = *(const float4 *)(sp + 4);
            dst[(((size_t)b * 48 + t) * 32) + tid] =
                make_uint4(pg_pack_h2u(a.x, a.y), pg_pack_h2u(a.z, a.w),
                           pg_pack_h2u(c.x, c.y), pg_pack_h2u(c.z, c.w));
        }
        return;
    }
    if (t >= tpad) return;
    if (t >= n_tokens) {
        if (tid < 32) {
            int lane = tid >> 1, part = tid & 1;
            dst[((((size_t)b * tpad + t) * 16 + lane) * 2) + part] =
                make_uint4(0u, 0u, 0u, 0u);
        }
        return;
    }
    size_t i = (size_t)t * K + b * 256 + tid;
    sh[tid] = pg_silu_mul1(g[i], u[i]);
    __syncthreads();
    if (tid < 32) {
        int lane = tid >> 1, part = tid & 1;
        if (lane < 16) {
            int ck = lane >> 3, kk = lane & 7;
            const float *sp = &sh[ck * 128 + kk * 8 + part * 64];
            float4 a0 = *(const float4 *)sp;
            float4 a1 = *(const float4 *)(sp + 4);
            dst[((((size_t)b * tpad + t) * 16 + lane) * 2) + part] =
                make_uint4(pg_pack_h2u(a0.x, a0.y), pg_pack_h2u(a0.z, a0.w),
                           pg_pack_h2u(a1.x, a1.y), pg_pack_h2u(a1.z, a1.w));
        }
    }
}

__global__ void prefill_copy_f32(float *dst, const float *src, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) dst[i] = src[i];
}

__global__ void prefill_rope_q(const float *q, const float *ropecs,
                               int T, int pos0, int heads, int hd,
                               float base, const float *ff)
{
    int t = blockIdx.y;
    int h = blockIdx.x * (blockDim.x >> 5) + (threadIdx.x >> 5);
    if (t >= T || h >= heads) return;
    int lane = threadIdx.x & 31;
    int half = hd >> 1;
    if (lane >= half) return;
    float c, s;
    int pos = pos0 + t;
    if (ropecs) {
        c = ropecs[(size_t)pos * hd + lane];
        s = ropecs[(size_t)pos * hd + half + lane];
    } else {
        float freq = powf(base, -(float)(2 * lane) / (float)hd);
        if (ff) freq /= ff[lane];
        float ang = (float)pos * freq;
        c = cosf(ang); s = sinf(ang);
    }
    int qdim = heads * hd;
    float *row = (float *)q + (size_t)t * qdim + (size_t)h * hd;
    int i0 = 2 * lane, i1 = i0 + 1;
    float x0 = row[i0];
    float x1 = row[i1];
    row[i0] = x0 * c - x1 * s;
    row[i1] = x0 * s + x1 * c;
}

__global__ void prefill_rope_kv(const float *kt, const float *vt,
                                float *kcache, float *vcache,
                                const float *ropecs, int T, int pos0,
                                int kv_heads, int hd, float base, const float *ff,
                                int kv_half)
{
    int t = blockIdx.y;
    int h = blockIdx.x * (blockDim.x >> 5) + (threadIdx.x >> 5);
    if (t >= T || h >= kv_heads) return;
    int lane = threadIdx.x & 31;
    int half = hd >> 1;
    if (lane >= half) return;
    float c, s;
    int pos = pos0 + t;
    if (ropecs) {
        c = ropecs[(size_t)pos * hd + lane];
        s = ropecs[(size_t)pos * hd + half + lane];
    } else {
        float freq = powf(base, -(float)(2 * lane) / (float)hd);
        if (ff) freq /= ff[lane];
        float ang = (float)pos * freq;
        c = cosf(ang); s = sinf(ang);
    }
    int kv_dim = kv_heads * hd;
    const float *krow = kt + (size_t)t * kv_dim + (size_t)h * hd;
    const float *vrow = vt + (size_t)t * kv_dim + (size_t)h * hd;
    int i0 = 2 * lane, i1 = i0 + 1;
    float x0 = krow[i0], x1 = krow[i1];
    float r0 = x0 * c - x1 * s;
    float r1 = x0 * s + x1 * c;
    int kd = h * hd;
    int koff = (pos0 + t) * kv_dim + kd;
    qk_store_f16(kcache, koff + i0, r0, kv_half);
    qk_store_f16(kcache, koff + i1, r1, kv_half);
    qk_store_f16(vcache, koff + i0, vrow[i0], kv_half);
    qk_store_f16(vcache, koff + i1, vrow[i1], kv_half);
}

__global__ void attention_prefill_gqa_h64(const float *q, const void *Kp,
                                          const void *Vp, float *out,
                                          int T, int heads, int kv_heads,
                                          int hd, int pos0, float scale,
                                          int kv_half)
{
    (void)hd;
    int row = blockIdx.y;
    int h = blockIdx.x;
    if (row >= T || h >= heads) return;
    int pr = pos0 + row + 1;
    int lane = threadIdx.x & 31;
    int kvh = h * kv_heads / heads;
    int qdim = heads * 64;
    int kv_dim = kv_heads * 64;
    const float *qr = q + (size_t)row * qdim + h * 64;
    float q0 = qr[2 * lane], q1 = qr[2 * lane + 1];
    const float *K = (const float *)Kp;
    const __half *Kh = (const __half *)Kp;
    const float *V = (const float *)Vp;
    const __half *Vh = (const __half *)Vp;
    float m = -3.402823466e38f;
    float lsum = 0.0f;
    float acc0 = 0.0f, acc1 = 0.0f;
    for (int p = 0; p < pr; p++) {
        size_t off = (size_t)p * kv_dim + kvh * 64 + 2 * lane;
        float k0, k1, v0, v1;
        if (kv_half) {
            float2 kk = __half22float2(*(const __half2 *)(Kh + off));
            float2 vv = __half22float2(*(const __half2 *)(Vh + off));
            k0 = kk.x; k1 = kk.y; v0 = vv.x; v1 = vv.y;
        } else {
            k0 = K[off]; k1 = K[off + 1];
            v0 = V[off]; v1 = V[off + 1];
        }
        float dot = k0 * q0 + k1 * q1;
        for (int o = 16; o > 0; o >>= 1)
            dot += __shfl_xor_sync(0xffffffffu, dot, o);
        float s = dot * scale;
        float m_new = fmaxf(m, s);
        float alpha = expf(m - m_new);
        float w = expf(s - m_new);
        lsum = lsum * alpha + w;
        acc0 = acc0 * alpha + w * v0;
        acc1 = acc1 * alpha + w * v1;
        m = m_new;
    }
    float inv = 1.0f / lsum;
    out[(size_t)row * qdim + h * 64 + 2 * lane] = acc0 * inv;
    out[(size_t)row * qdim + h * 64 + 2 * lane + 1] = acc1 * inv;
}

__global__ void q6k_row_batch16(const uint8_t *W, const int *rows, float *y,
                                int T, int K)
{
    int t = blockIdx.y;
    int b = blockIdx.x;
    int nb = K / 256;
    if (t >= T || b >= nb) return;
    int out = threadIdx.x;
    if (out >= 256) return;
    int row = rows[t];
    const uint8_t *blk = W + (((size_t)(row >> 4) * nb + b) * 16 + (row & 15)) * 210;
    float d = qk_h2f(qk_rd16(blk + 208));
    int half = out >> 7;
    int o = out & 127;
    int slot = o >> 5;
    int l = o & 31;
    int is = l >> 4;
    const uint8_t *ql = blk + half * 64;
    const uint8_t *qh = blk + 128 + half * 32;
    const int8_t *sc = (const int8_t *)(blk + 192) + half * 8;
    uint8_t byte = ql[l + (slot & 1) * 32];
    int v = (slot >> 1) ? (byte >> 4) : (byte & 15);
    v |= ((qh[l] >> (2 * slot)) & 3) << 4;
    y[(size_t)t * K + b * 256 + out] = d * (float)sc[is + 2 * slot] * (float)(v - 32);
}

#ifdef __cplusplus
}
#endif
#endif
