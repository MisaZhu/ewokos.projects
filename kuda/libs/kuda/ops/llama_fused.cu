/*
 * Fused single-layer kernels for the Llama dense decode path (gfx1151):
 *   llama_qkv_attn: RMSNorm + Q4_K Q/K + V(Q4_K/Q6_K) + GQA attention
 *   llama_back:     O residual + RMSNorm + Q4_K gate/up SwiGLU + down residual
 * Both use a grid barrier over the resident block set (padded per-block lines).
 */
#ifdef KUDACC_AMDGPU
#include "quant.h"
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline __device__ void lf_scale_pair(uint32_t w0, uint32_t w1,
        uint32_t w2, int p, float *s0, float *m0, float *s1, float *m1)
{
    int sh = 8 * (2 * (p & 1));
    uint32_t ls0 = (w0 >> sh) & 63u, lm0 = (w1 >> sh) & 63u;
    uint32_t ls1 = (w0 >> (sh + 8)) & 63u, lm1 = (w1 >> (sh + 8)) & 63u;
    uint32_t b0 = (w2 >> sh) & 0xffu, bm0 = (w0 >> sh) & 0xffu;
    uint32_t bn0 = (w1 >> sh) & 0xffu;
    uint32_t hs0 = (b0 & 15u) | ((bm0 >> 6) << 4);
    uint32_t hm0 = (b0 >> 4) | ((bn0 >> 6) << 4);
    b0 = (w2 >> (sh + 8)) & 0xffu; bm0 = (w0 >> (sh + 8)) & 0xffu;
    bn0 = (w1 >> (sh + 8)) & 0xffu;
    uint32_t hs1 = (b0 & 15u) | ((bm0 >> 6) << 4);
    uint32_t hm1 = (b0 >> 4) | ((bn0 >> 6) << 4);
    uint32_t mask = -(uint32_t)(p >> 1);
    *s0 = (float)((ls0 & ~mask) | (hs0 & mask));
    *m0 = (float)((lm0 & ~mask) | (hm0 & mask));
    *s1 = (float)((ls1 & ~mask) | (hs1 & mask));
    *m1 = (float)((lm1 & ~mask) | (hm1 & mask));
}

#define LF_ACC8(acc, q, A, C, ds0, mm0, ds1, mm1) do { \
    (acc) += ((ds0) * (float)((q) & 0xFu) - (mm0)) * (A).x; \
    (acc) += ((ds1) * (float)(((q) >> 4) & 0xFu) - (mm1)) * (C).x; \
    (acc) += ((ds0) * (float)(((q) >> 8) & 0xFu) - (mm0)) * (A).y; \
    (acc) += ((ds1) * (float)(((q) >> 12) & 0xFu) - (mm1)) * (C).y; \
    (acc) += ((ds0) * (float)(((q) >> 16) & 0xFu) - (mm0)) * (A).z; \
    (acc) += ((ds1) * (float)(((q) >> 20) & 0xFu) - (mm1)) * (C).z; \
    (acc) += ((ds0) * (float)(((q) >> 24) & 0xFu) - (mm0)) * (A).w; \
    (acc) += ((ds1) * (float)((q) >> 28) - (mm1)) * (C).w; \
} while (0)

#define LF_Q4K_ROW(ACC, ROWP, NB, XEXPR) do { \
    float _acc = 0.0f; \
    const int _lane = threadIdx.x & 31; \
    const int _p = _lane >> 3; \
    const int _off = (_lane & 7) * 4; \
    for (int _b = 0; _b < (NB); ++_b) { \
        const uint8_t *_blk = (ROWP) + _b * 144; \
        uint4 _hd = *(const uint4 *)_blk; \
        float _d = qk_h2f((uint16_t)(_hd.x & 0xffffu)); \
        float _dm = qk_h2f((uint16_t)(_hd.x >> 16)); \
        uint32_t _q = *(const uint32_t *)(_blk + 16 + _lane * 4); \
        float _s0, _m0, _s1, _m1; \
        lf_scale_pair(_hd.y, _hd.z, _hd.w, _p, &_s0, &_m0, &_s1, &_m1); \
        const float *_xb = (XEXPR) + _b * 256 + 64 * _p + _off; \
        float4 _A = *(const float4 *)_xb; \
        float4 _C = *(const float4 *)(_xb + 32); \
        LF_ACC8(_acc, _q, _A, _C, _d * _s0, _dm * _m0, _d * _s1, _dm * _m1); \
    } \
    for (int _k = 16; _k > 0; _k >>= 1) \
        _acc += __shfl_down_sync(0xffffffffu, _acc, _k); \
    (ACC) = _acc; \
} while (0)

#define LF_Q4K_PAIR(A0, A1, P0, P1, NB, XEXPR) do { \
    float _a0 = 0.0f, _a1 = 0.0f; \
    const int _lane = threadIdx.x & 31; \
    const int _p = _lane >> 3; \
    const int _off = (_lane & 7) * 4; \
    for (int _b = 0; _b < (NB); ++_b) { \
        const float *_xb = (XEXPR) + _b * 256 + 64 * _p + _off; \
        float4 _A = *(const float4 *)_xb; \
        float4 _C = *(const float4 *)(_xb + 32); \
        const uint8_t *_b0 = (P0) + _b * 144; \
        uint4 _h0 = *(const uint4 *)_b0; \
        float _d0 = qk_h2f((uint16_t)(_h0.x & 0xffffu)); \
        float _dm0 = qk_h2f((uint16_t)(_h0.x >> 16)); \
        uint32_t _q0 = *(const uint32_t *)(_b0 + 16 + _lane * 4); \
        float _s00, _m00, _s01, _m01; \
        lf_scale_pair(_h0.y, _h0.z, _h0.w, _p, &_s00, &_m00, &_s01, &_m01); \
        LF_ACC8(_a0, _q0, _A, _C, _d0 * _s00, _dm0 * _m00, _d0 * _s01, _dm0 * _m01); \
        const uint8_t *_b1 = (P1) + _b * 144; \
        uint4 _h1 = *(const uint4 *)_b1; \
        float _d1 = qk_h2f((uint16_t)(_h1.x & 0xffffu)); \
        float _dm1 = qk_h2f((uint16_t)(_h1.x >> 16)); \
        uint32_t _q1 = *(const uint32_t *)(_b1 + 16 + _lane * 4); \
        float _s10, _m10, _s11, _m11; \
        lf_scale_pair(_h1.y, _h1.z, _h1.w, _p, &_s10, &_m10, &_s11, &_m11); \
        LF_ACC8(_a1, _q1, _A, _C, _d1 * _s10, _dm1 * _m10, _d1 * _s11, _dm1 * _m11); \
    } \
    for (int _k = 16; _k > 0; _k >>= 1) { \
        _a0 += __shfl_down_sync(0xffffffffu, _a0, _k); \
        _a1 += __shfl_down_sync(0xffffffffu, _a1, _k); \
    } \
    (A0) = _a0; (A1) = _a1; \
} while (0)

#define LF_Q6K_ROW(ACC, ROWP, NB, XEXPR) do { \
    float _acc = 0.0f; \
    const int _lane = threadIdx.x & 31; \
    int _c = _lane >> 4; \
    int _k = _lane & 15; \
    int _ck = _k >> 3; \
    int _kk = _k & 7; \
    int _fo = 2 * (_kk >> 2); \
    int _is = _ck * 8 + (_kk >> 1); \
    for (int _b = 0; _b < (NB); _b += 2) { \
        int _bb = _b + _c; \
        if (_bb >= (NB)) continue; \
        const uint8_t *_blk = (ROWP) + (size_t)_bb * 210; \
        float _d = qk_h2f(qk_rd16(_blk + 208)); \
        uint64_t _q64 = *(const uint64_t *)(_blk + _k * 8); \
        uint64_t _h64 = *(const uint64_t *)(_blk + 128 + _ck * 32 + ((_kk * 8) & 31)); \
        uint32_t _q0 = (uint32_t)_q64, _q1 = (uint32_t)(_q64 >> 32); \
        uint32_t _h0 = (uint32_t)_h64, _h1 = (uint32_t)(_h64 >> 32); \
        float _s0 = _d * (float)((const int8_t *)_blk)[192 + _is]; \
        float _s1 = _d * (float)((const int8_t *)_blk)[196 + _is]; \
        const float *_xb = (XEXPR) + (size_t)_bb * 256 + _ck * 128 + _kk * 8; \
        float4 _x0 = *(const float4 *)_xb; \
        float4 _x1 = *(const float4 *)(_xb + 4); \
        float4 _x2 = *(const float4 *)(_xb + 64); \
        float4 _x3 = *(const float4 *)(_xb + 68); \
        float _dl = 0.0f, _dh = 0.0f; \
        int _u; \
        _u = (int)((_q0 >> 0) & 15u) | ((int)((_h0 >> (_fo + 0)) & 3u) << 4); _dl += (float)(_u - 32) * _x0.x; \
        _u = (int)((_q0 >> 8) & 15u) | ((int)((_h0 >> (_fo + 8)) & 3u) << 4); _dl += (float)(_u - 32) * _x0.y; \
        _u = (int)((_q0 >> 16) & 15u) | ((int)((_h0 >> (_fo + 16)) & 3u) << 4); _dl += (float)(_u - 32) * _x0.z; \
        _u = (int)((_q0 >> 24) & 15u) | ((int)((_h0 >> (_fo + 24)) & 3u) << 4); _dl += (float)(_u - 32) * _x0.w; \
        _u = (int)((_q1 >> 0) & 15u) | ((int)((_h1 >> (_fo + 0)) & 3u) << 4); _dl += (float)(_u - 32) * _x1.x; \
        _u = (int)((_q1 >> 8) & 15u) | ((int)((_h1 >> (_fo + 8)) & 3u) << 4); _dl += (float)(_u - 32) * _x1.y; \
        _u = (int)((_q1 >> 16) & 15u) | ((int)((_h1 >> (_fo + 16)) & 3u) << 4); _dl += (float)(_u - 32) * _x1.z; \
        _u = (int)((_q1 >> 24) & 15u) | ((int)((_h1 >> (_fo + 24)) & 3u) << 4); _dl += (float)(_u - 32) * _x1.w; \
        _u = (int)((_q0 >> 4) & 15u) | ((int)((_h0 >> (_fo + 4)) & 3u) << 4); _dh += (float)(_u - 32) * _x2.x; \
        _u = (int)((_q0 >> 12) & 15u) | ((int)((_h0 >> (_fo + 12)) & 3u) << 4); _dh += (float)(_u - 32) * _x2.y; \
        _u = (int)((_q0 >> 20) & 15u) | ((int)((_h0 >> (_fo + 20)) & 3u) << 4); _dh += (float)(_u - 32) * _x2.z; \
        _u = (int)((_q0 >> 28) & 15u) | ((int)((_h0 >> (_fo + 28)) & 3u) << 4); _dh += (float)(_u - 32) * _x2.w; \
        _u = (int)((_q1 >> 4) & 15u) | ((int)((_h1 >> (_fo + 4)) & 3u) << 4); _dh += (float)(_u - 32) * _x3.x; \
        _u = (int)((_q1 >> 12) & 15u) | ((int)((_h1 >> (_fo + 12)) & 3u) << 4); _dh += (float)(_u - 32) * _x3.y; \
        _u = (int)((_q1 >> 20) & 15u) | ((int)((_h1 >> (_fo + 20)) & 3u) << 4); _dh += (float)(_u - 32) * _x3.z; \
        _u = (int)((_q1 >> 28) & 15u) | ((int)((_h1 >> (_fo + 28)) & 3u) << 4); _dh += (float)(_u - 32) * _x3.w; \
        _acc += _s0 * _dl + _s1 * _dh; \
    } \
    for (int _k2 = 16; _k2 > 0; _k2 >>= 1) \
        _acc += __shfl_down_sync(0xffffffffu, _acc, _k2); \
    (ACC) = _acc; \
} while (0)

__global__ void __attribute__((amdgpu_num_vgpr(64))) llama_qkv_attn(
    const uint8_t *Wq, float *q,
    const uint8_t *Wk, float *kc,
    const uint8_t *Wv, float *vc, int v_q6,
    const float *x, const float *gamma,
    float *attn, float eps, int pos0,
    float base, const float *ff,
    int *bar, int gen)
{
    __shared__ float xs[2048];
    __shared__ float red[32];
    __shared__ float qh[64];
    __shared__ float ctab[64], stab[64];
    __shared__ float pm[32], pl[32];
    __shared__ float pa[32][64];
    const int tid = threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = blockDim.x >> 5;
    const int gw = wid * gridDim.x + blockIdx.x;
    const int total_warps = nwarp * gridDim.x;

#define LF_SYNC(G) do { \
    __syncthreads(); \
    if (blockIdx.x == 0) { \
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = (G); } \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) { \
            volatile int *_fl = (volatile int *)(bar + _i * 32); \
            while (*_fl < (G)) { } \
        } \
        __syncthreads(); \
        if (tid == 0) __threadfence(); \
        __syncthreads(); \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) \
            ((volatile int *)(bar + _i * 32))[1] = (G); \
    } else if (tid == 0) { \
        __threadfence(); \
        ((volatile int *)(bar + blockIdx.x * 32))[0] = (G); \
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1); \
        while (*_rl < (G)) { } \
        __threadfence(); \
    } \
    __syncthreads(); \
} while (0)

    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = x4[j];
            s4[j] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 2048.0f + eps);
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = s4[j];
            float4 g = g4[j];
            s4[j] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        }
        if (tid < 32) {
            int jj = tid;
            float freq = powf(base, -(float)(2 * jj) / 64.0f);
            if (ff) freq /= ff[jj];
            float ang = (float)pos0 * freq;
            ctab[jj] = cosf(ang);
            stab[jj] = sinf(ang);
        }
        __syncthreads();
    }
    {
        const int P0 = 1024, P1 = 256;
        const int P2 = v_q6 ? 0 : 256;
        const int total = P0 + P1 + P2;
        const int u0 = (int)(((uint64_t)blockIdx.x * (unsigned)total) / gridDim.x);
        const int u1 = (int)(((uint64_t)(blockIdx.x + 1u) * (unsigned)total) / gridDim.x);
        for (int u = u0 + wid; u < u1; u += nwarp) {
            const uint8_t *W;
            float *Y;
            int local;
            if (u < P0) { W = Wq; Y = q; local = u; }
            else if (u < P0 + P1) { W = Wk; Y = kc + (size_t)pos0 * 512; local = u - P0; }
            else { W = Wv; Y = vc + (size_t)pos0 * 512; local = u - P0 - P1; }
            int r0 = local * 2, r1 = r0 + 1;
            const uint8_t *p0 = W + (size_t)r0 * 1152;
            const uint8_t *p1 = W + (size_t)r1 * 1152;
            float a0, a1;
            LF_Q4K_PAIR(a0, a1, p0, p1, 8, xs);
            if (lane == 0) {
                if (u < P0 + P1) {
                    int j = local & 31;
                    float c = ctab[j], s = stab[j];
                    Y[r0] = a0 * c - a1 * s;
                    Y[r1] = a0 * s + a1 * c;
                } else {
                    Y[r0] = a0;
                    Y[r1] = a1;
                }
            }
        }
        if (v_q6) {
            const int v0 = (int)(((uint64_t)blockIdx.x * 512u) / gridDim.x);
            const int v1 = (int)(((uint64_t)(blockIdx.x + 1u) * 512u) / gridDim.x);
            for (int vr = v0 + wid; vr < v1; vr += nwarp) {
                const uint8_t *rowp = Wv + (size_t)vr * 8 * 210;
                float a;
                LF_Q6K_ROW(a, rowp, 8, xs);
                if (lane == 0) vc[(size_t)pos0 * 512 + vr] = a;
            }
        }
    }
    LF_SYNC(gen);
    if (blockIdx.x < 32u) {
        int h = blockIdx.x;
        int kvh = h >> 2;
        for (int d = tid; d < 64; d += blockDim.x)
            qh[d] = q[h * 64 + d];
        __syncthreads();
        const float4 *qh4 = (const float4 *)qh;
        float4 q0 = qh4[lane < 16 ? lane : 0];
        float m = -INFINITY, l = 0.0f;
        float a0x = 0, a0y = 0, a0z = 0, a0w = 0;
        int plen = pos0 + 1;
        for (int p = wid; p < plen; p += nwarp) {
            const float4 *kp = (const float4 *)(kc + ((size_t)p * 8 + kvh) * 64);
            float4 k0 = lane < 16 ? kp[lane] : make_float4(0, 0, 0, 0);
            float s = k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w;
            for (int o = 16; o; o >>= 1)
                s += __shfl_xor_sync(0xffffffffu, s, o);
            s *= 0.125f;
            float mn = fmaxf(m, s);
            float r = expf(m - mn), e = expf(s - mn);
            l = l * r + e;
            const float4 *vp = (const float4 *)(vc + ((size_t)p * 8 + kvh) * 64);
            float4 v0 = lane < 16 ? vp[lane] : make_float4(0, 0, 0, 0);
            a0x = a0x * r + e * v0.x; a0y = a0y * r + e * v0.y;
            a0z = a0z * r + e * v0.z; a0w = a0w * r + e * v0.w;
            m = mn;
        }
        if (lane == 0) {
            pm[wid] = m;
            pl[wid] = l;
        }
        if (lane < 16) {
            pa[wid][lane * 4 + 0] = a0x;
            pa[wid][lane * 4 + 1] = a0y;
            pa[wid][lane * 4 + 2] = a0z;
            pa[wid][lane * 4 + 3] = a0w;
        }
        __syncthreads();
        if (tid < 64) {
            float M = pm[0];
            for (int w = 1; w < nwarp; w++) M = fmaxf(M, pm[w]);
            float acc = 0.0f, L = 0.0f;
            for (int w = 0; w < nwarp; w++) {
                float r = expf(pm[w] - M);
                acc += r * pa[w][tid];
                L += r * pl[w];
            }
            attn[h * 64 + tid] = acc / L;
        }
    }
#undef LF_SYNC
}

__global__ void __attribute__((amdgpu_num_vgpr(64))) llama_back(
    const uint8_t *Wo, const float *attn, float *x,
    const float *ffn_gamma,
    const uint8_t *Wg, const uint8_t *Wu, float *h,
    const uint8_t *Wd, int down_q6, float eps,
    int *bar, int gen)
{
    __shared__ float xs[2048];
    __shared__ float red[32];
    const int tid = threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = blockDim.x >> 5;
    const int gw = wid * gridDim.x + blockIdx.x;
    const int total_warps = nwarp * gridDim.x;

#define LF_SYNC2(G) do { \
    __syncthreads(); \
    if (blockIdx.x == 0) { \
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = (G); } \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) { \
            volatile int *_fl = (volatile int *)(bar + _i * 32); \
            while (*_fl < (G)) { } \
        } \
        __syncthreads(); \
        if (tid == 0) __threadfence(); \
        __syncthreads(); \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) \
            ((volatile int *)(bar + _i * 32))[1] = (G); \
    } else if (tid == 0) { \
        __threadfence(); \
        ((volatile int *)(bar + blockIdx.x * 32))[0] = (G); \
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1); \
        while (*_rl < (G)) { } \
        __threadfence(); \
    } \
    __syncthreads(); \
} while (0)

    {
        const int r0 = (int)(((uint64_t)blockIdx.x * 2048u) / gridDim.x);
        const int r1 = (int)(((uint64_t)(blockIdx.x + 1u) * 2048u) / gridDim.x);
        for (int row = r0 + wid; row < r1; row += nwarp) {
            const uint8_t *rowp = Wo + (size_t)row * 1152;
            float a;
            LF_Q4K_ROW(a, rowp, 8, attn);
            if (lane == 0) x[row] += a;
        }
    }
    LF_SYNC2(gen);
    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)ffn_gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = x4[j];
            s4[j] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 2048.0f + eps);
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = s4[j];
            float4 g = g4[j];
            s4[j] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        }
        __syncthreads();
    }
    {
        const int r0 = (int)(((uint64_t)blockIdx.x * 8192u) / gridDim.x);
        const int r1 = (int)(((uint64_t)(blockIdx.x + 1u) * 8192u) / gridDim.x);
        for (int row = r0 + wid; row < r1; row += nwarp) {
            const uint8_t *pg = Wg + (size_t)row * 1152;
            const uint8_t *pu = Wu + (size_t)row * 1152;
            float ag, au;
            LF_Q4K_PAIR(ag, au, pg, pu, 8, xs);
            if (lane == 0) {
                float v = ag;
                float d = 1.0f + expf(-v);
                h[row] = (d == INFINITY ? v * 0.0f : v / d) * au;
            }
        }
    }
    LF_SYNC2(gen + 1);
    {
        const int r0 = (int)(((uint64_t)blockIdx.x * 2048u) / gridDim.x);
        const int r1 = (int)(((uint64_t)(blockIdx.x + 1u) * 2048u) / gridDim.x);
        for (int row = r0 + wid; row < r1; row += nwarp) {
            if (down_q6) {
                const uint8_t *rowp = Wd + (size_t)row * 6720;
                float a;
                LF_Q6K_ROW(a, rowp, 32, h);
                if (lane == 0) x[row] += a;
            } else {
                const uint8_t *rowp = Wd + (size_t)row * 4608;
                float a;
                LF_Q4K_ROW(a, rowp, 32, h);
                if (lane == 0) x[row] += a;
            }
        }
    }
#undef LF_SYNC2
}


__global__ void llama_qkv_v(
    const uint8_t *Wq, float *q,
    const uint8_t *Wk, float *kc,
    const uint8_t *Wv, float *vc, int v_q6,
    const float *x, const float *gamma,
    float eps, int pos0, float base, const float *ff)
{
    __shared__ float xs[2048];
    __shared__ float red[32];
    const int tid = threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = blockDim.x >> 5;
    const int gw = wid * gridDim.x + blockIdx.x;
    const int total_warps = nwarp * gridDim.x;
    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = x4[j];
            s4[j] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 2048.0f + eps);
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = s4[j];
            float4 g = g4[j];
            s4[j] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        }
        __syncthreads();
    }
    {
        const int P0 = 1024, P1 = 256;
        const int P2 = v_q6 ? 0 : 256;
        const int total = P0 + P1 + P2;
        for (int u = gw; u < total; u += total_warps) {
            const uint8_t *W;
            float *Y;
            int local;
            if (u < P0) { W = Wq; Y = q; local = u; }
            else if (u < P0 + P1) { W = Wk; Y = kc + (size_t)pos0 * 512; local = u - P0; }
            else { W = Wv; Y = vc + (size_t)pos0 * 512; local = u - P0 - P1; }
            int r0 = local * 2, r1 = r0 + 1;
            const uint8_t *p0 = W + (size_t)r0 * 1152;
            const uint8_t *p1 = W + (size_t)r1 * 1152;
            float a0, a1;
            LF_Q4K_PAIR(a0, a1, p0, p1, 8, xs);
            if (lane == 0) {
                if (u < P0 + P1) {
                    int j = local & 31;
                    float freq = powf(base, -(float)(2 * j) / 64.0f);
                    if (ff) freq /= ff[j];
                    float ang = (float)pos0 * freq;
                    float c = cosf(ang), s = sinf(ang);
                    Y[r0] = a0 * c - a1 * s;
                    Y[r1] = a0 * s + a1 * c;
                } else {
                    Y[r0] = a0;
                    Y[r1] = a1;
                }
            }
        }
        if (v_q6) {
            for (int vr = gw; vr < 512; vr += total_warps) {
                const uint8_t *rowp = Wv + (size_t)vr * 8 * 210;
                float a;
                LF_Q6K_ROW(a, rowp, 8, xs);
                if (lane == 0) vc[(size_t)pos0 * 512 + vr] = a;
            }
        }
    }
}


__global__ void __attribute__((amdgpu_num_vgpr(80))) llama_o_gate(
    const uint8_t *Wo, const float *attn, float *x,
    const float *ffn_gamma,
    const uint8_t *Wg, const uint8_t *Wu, float *h,
    float eps, int *bar, int gen)
{
    __shared__ float xs[2048];
    __shared__ float red[32];
    const int tid = threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = blockDim.x >> 5;
#define LF_SYNC3(G) do { \
    __syncthreads(); \
    if (blockIdx.x == 0) { \
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = (G); } \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) { \
            volatile int *_fl = (volatile int *)(bar + _i * 32); \
            while (*_fl < (G)) { } \
        } \
        __syncthreads(); \
        if (tid == 0) __threadfence(); \
        __syncthreads(); \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) \
            ((volatile int *)(bar + _i * 32))[1] = (G); \
    } else if (tid == 0) { \
        __threadfence(); \
        ((volatile int *)(bar + blockIdx.x * 32))[0] = (G); \
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1); \
        while (*_rl < (G)) { } \
        __threadfence(); \
    } \
    __syncthreads(); \
} while (0)
    {
        const int gw = (int)blockIdx.x * nwarp + wid;
        const int tw = nwarp * (int)gridDim.x;
        for (int row = gw; row < 2048; row += tw) {
            const uint8_t *rowp = Wo + (size_t)row * 1152;
            float a;
            LF_Q4K_ROW(a, rowp, 8 * gridDim.y, attn);
            if (lane == 0) x[row] += a;
        }
    }
    LF_SYNC3(gen);
    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)ffn_gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = x4[j];
            s4[j] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 2048.0f + eps);
        for (int j = tid; j < 512; j += blockDim.x) {
            float4 w = s4[j];
            float4 g = g4[j];
            s4[j] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        }
        __syncthreads();
    }
    {
        const int gw = (int)blockIdx.x * nwarp + wid;
        const int tw = nwarp * (int)gridDim.x;
        for (int row = gw; row < 8192; row += tw) {
            const uint8_t *pg = Wg + (size_t)row * 1152;
            const uint8_t *pu = Wu + (size_t)row * 1152;
            float ag, au;
            LF_Q4K_PAIR(ag, au, pg, pu, 8 * gridDim.y, xs);
            if (lane == 0) {
                float v = ag;
                float d = 1.0f + expf(-v);
                h[row] = (d == INFINITY ? v * 0.0f : v / d) * au;
            }
        }
    }
#undef LF_SYNC3
}


__device__ static inline float4 h64_ld4(const float *P, size_t off, int lane, int khalf)
{
    if (lane >= 16) return make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (khalf) {
        const __half *hp = (const __half *)P + off + lane * 4;
        float2 a = __half22float2(*(const __half2 *)hp);
        float2 b = __half22float2(*(const __half2 *)(hp + 2));
        return make_float4(a.x, a.y, b.x, b.y);
    }
    const float4 *fp = (const float4 *)(P + off);
    return fp[lane];
}

__global__ void attention_decode_gqa_h64(const float *q, const float *K,
                                         const float *V, float *out,
                                         int heads, int kv_heads, int hd,
                                         int plen, int maxpos, float scale,
                                         int kv_half)
{
    (void)maxpos;
    __shared__ __align__(16) float qh[64];
    __shared__ float pm[32], pl[32];
    __shared__ float pa[32][64];
    int h = blockIdx.x;
    if (h >= heads) return;
    int tid = threadIdx.x;
    int wid = tid >> 5;
    int lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    if (tid < 64) qh[tid] = q[h * 64 + tid];
    __syncthreads();
    const float4 *qh4 = (const float4 *)qh;
    float4 q0 = qh4[lane < 16 ? lane : 0];
    float m = -INFINITY, l = 0.0f;
    float a0x = 0, a0y = 0, a0z = 0, a0w = 0;
    for (int p = wid; p < plen; p += nwarp) {
        size_t roff = ((size_t)p * kv_heads + kvh) * 64;
        float4 k0 = h64_ld4(K, roff, lane, kv_half);
        float s = k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w;
        for (int o = 16; o; o >>= 1)
            s += __shfl_xor_sync(0xffffffffu, s, o);
        s *= scale;
        float mn = fmaxf(m, s);
        float r = expf(m - mn), e = expf(s - mn);
        l = l * r + e;
        float4 v0 = h64_ld4(V, roff, lane, kv_half);
        a0x = a0x * r + e * v0.x; a0y = a0y * r + e * v0.y;
        a0z = a0z * r + e * v0.z; a0w = a0w * r + e * v0.w;
        m = mn;
    }
    if (lane == 0) { pm[wid] = m; pl[wid] = l; }
    if (lane < 16) {
        pa[wid][lane * 4 + 0] = a0x;
        pa[wid][lane * 4 + 1] = a0y;
        pa[wid][lane * 4 + 2] = a0z;
        pa[wid][lane * 4 + 3] = a0w;
    }
    __syncthreads();
    if (tid < 64) {
        float M = pm[0];
        for (int w = 1; w < nwarp; w++) M = fmaxf(M, pm[w]);
        float acc = 0.0f, L = 0.0f;
        for (int w = 0; w < nwarp; w++) {
            float r = expf(pm[w] - M);
            acc += r * pa[w][tid];
            L += r * pl[w];
        }
        out[h * 64 + tid] = acc / L;
    }
}


__global__ void q4k_qkv_rope_x(
    const uint8_t *W0, float *y0, int N0,
    const uint8_t *W1, float *y1, int N1,
    const uint8_t *W2, float *y2, int N2,
    const float *xn, int K, int pos0, float base,
    const float *ff, int hd)
{
    __shared__ float xs[2048];
    __shared__ float red[32];
    __shared__ float ctab[64], stab[64];
    (void)red;
    const int tid = threadIdx.x;
    const int lane = tid & 31;
    const int nw = (gridDim.x * blockDim.x) >> 5;
    const int nb = K >> 8;
    const int n4 = K >> 2;
    const int half = hd >> 1;
    {
        const float4 *x4 = (const float4 *)xn;
        float4 *s4 = (float4 *)xs;
        for (int j = tid; j < n4; j += blockDim.x)
            s4[j] = x4[j];
        int half_t = half > 64 ? 64 : half;
        if (tid < half_t) {
            float freq = powf(base, -(float)(2 * tid) / (float)hd);
            if (ff) freq /= ff[tid];
            float ang = (float)pos0 * freq;
            ctab[tid] = cosf(ang);
            stab[tid] = sinf(ang);
        }
        __syncthreads();
    }
    const int p = lane >> 3, off = (lane & 7) * 4;
    const int P0 = (N0 + 1) >> 1, P1 = (N1 + 1) >> 1;
    const int P2 = (N2 + 1) >> 1;
    const int total = P0 + P1 + P2;
    for (int u = (blockIdx.x * blockDim.x + tid) >> 5; u < total; u += nw) {
        const uint8_t *W; float *y; int n, r0, local;
        if (u < P0) { W = W0; y = y0; n = N0; local = u; r0 = u * 2; }
        else if (u < P0 + P1) {
            W = W1; y = y1; n = N1; local = u - P0; r0 = local * 2;
        } else {
            W = W2; y = y2; n = N2; local = u - P0 - P1; r0 = local * 2;
        }
        int r1 = r0 + 1;
        int has2 = r1 < n;
        const uint8_t *p0 = W + (size_t)r0 * nb * 144;
        const uint8_t *p1 = has2 ? W + (size_t)r1 * nb * 144 : p0;
        float a0, a1;
        LF_Q4K_PAIR(a0, a1, p0, p1, nb, xs);
        if (lane == 0) {
            if (u < P0 + P1 && has2) {
                int j = local % half;
                float c, s;
                if (half <= 64) { c = ctab[j]; s = stab[j]; }
                else {
                    float freq = powf(base, -(float)(2 * j) / (float)hd);
                    if (ff) freq /= ff[j];
                    float ang = (float)pos0 * freq;
                    c = cosf(ang); s = sinf(ang);
                }
                y[r0] = a0 * c - a1 * s;
                y[r1] = a0 * s + a1 * c;
            } else {
                y[r0] = a0;
                if (has2) y[r1] = a1;
            }
        }
    }
}

__global__ void q4k_gate_silu_x(const uint8_t *Wg, const uint8_t *Wu,
                                float *h, int N, const float *xn, int K)
{
    __shared__ float xs[2048];
    const int tid = threadIdx.x;
    const int lane = tid & 31;
    const int nb = K >> 8;
    const int n4 = K >> 2;
    {
        const float4 *x4 = (const float4 *)xn;
        float4 *s4 = (float4 *)xs;
        for (int j = tid; j < n4; j += blockDim.x)
            s4[j] = x4[j];
        __syncthreads();
    }
    const int nw = (gridDim.x * blockDim.x) >> 5;
    for (int row = (blockIdx.x * blockDim.x + tid) >> 5; row < N; row += nw) {
        const uint8_t *pg = Wg + (size_t)row * nb * 144;
        const uint8_t *pu = Wu + (size_t)row * nb * 144;
        float ag, au;
        LF_Q4K_PAIR(ag, au, pg, pu, nb, xs);
        if (lane == 0) {
            float v = ag;
            float d = 1.0f + expf(-v);
            h[row] = (d == INFINITY ? v * 0.0f : v / d) * au;
        }
    }
}

/* 3B (E=3072, 24/8 heads x128, FF=8192) per-layer fused decode kernels. */
static inline __device__ float lf3_wsum(float v)
{
    for (int o = 16; o; o >>= 1)
        v += __shfl_xor_sync(0xffffffffu, v, o);
    return v;
}
#define LF3_EXP(x) __builtin_amdgcn_exp2f((x) * 1.4426950408889634f)
#define LF3_SYNC(G) do { \
    __syncthreads(); \
    if (blockIdx.x == 0) { \
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = (G); } \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) { \
            volatile int *_fl = (volatile int *)(bar + _i * 32); \
            while (*_fl < (G)) { } \
        } \
        __syncthreads(); \
        if (tid == 0) __threadfence(); \
        __syncthreads(); \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) \
            ((volatile int *)(bar + _i * 32))[1] = (G); \
    } else if (tid == 0) { \
        __threadfence(); \
        ((volatile int *)(bar + blockIdx.x * 32))[0] = (G); \
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1); \
        while (*_rl < (G)) { } \
        __threadfence(); \
    } \
    __syncthreads(); \
} while (0)

static inline __device__ float4 lf3_ld4(const float *P, size_t kvo,
                                        size_t ro, int lane, int khalf)
{
    if (khalf) {
        const __half *hp = (const __half *)P + kvo + ro + (size_t)lane * 4;
        float2 a = __half22float2(*(const __half2 *)hp);
        float2 b = __half22float2(*(const __half2 *)(hp + 2));
        return make_float4(a.x, a.y, b.x, b.y);
    }
    return ((const float4 *)(P + kvo + ro))[lane];
}

__global__ void __attribute__((amdgpu_num_vgpr(64))) llama3_qkv_attn(
    const uint8_t *Wq, float *q, const uint8_t *Wk, float *kc,
    const uint8_t *Wv, float *vc, int v_q6,
    const float *x, const float *gamma, float *attn, float eps, int pos0,
    float base, const float *ff, float *part, int *bar, int gen, int khalf)
{
    __shared__ float xs[3072];
    __shared__ float red[32];
    __shared__ float qh[128];
    __shared__ float ctab[64], stab[64];
    __shared__ float pm[32], pl[32];
    __shared__ float pa[32][128];
    const int tid = (int)threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = (int)(blockDim.x >> 5);
    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int j = tid; j < 768; j += (int)blockDim.x) {
            float4 w = x4[j];
            s4[j] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 3072.0f + eps);
        for (int j = tid; j < 768; j += (int)blockDim.x) {
            float4 w = s4[j];
            float4 g = g4[j];
            s4[j] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        }
        if (tid < 64) {
            int jj = tid;
            float freq = powf(base, -(float)(2 * jj) / 128.0f);
            if (ff) freq /= ff[jj];
            float ang = (float)pos0 * freq;
            ctab[jj] = cosf(ang);
            stab[jj] = sinf(ang);
        }
        __syncthreads();
    }
    {
        const int P0 = 1536, P1 = 512;
        const int P2 = v_q6 ? 0 : 512;
        const int total = P0 + P1 + P2;
        const int u0 = (int)(((uint64_t)blockIdx.x * (unsigned)total) / gridDim.x);
        const int u1 = (int)(((uint64_t)(blockIdx.x + 1u) * (unsigned)total) / gridDim.x);
        for (int u = u0 + wid; u < u1; u += nwarp) {
            const uint8_t *W;
            float *Y;
            int local;
            int is_kv = 0;
            if (u < P0) { W = Wq; Y = q; local = u; }
            else if (u < P0 + P1) {
                W = Wk; Y = kc; local = u - P0; is_kv = 1;
            } else {
                W = Wv; Y = vc; local = u - P0 - P1; is_kv = 2;
            }
            int r0 = local * 2, r1 = r0 + 1;
            const uint8_t *p0 = W + (size_t)r0 * 1728;
            const uint8_t *p1 = W + (size_t)r1 * 1728;
            float a0, a1;
            LF_Q4K_PAIR(a0, a1, p0, p1, 12, xs);
            if (lane == 0) {
                if (is_kv == 0) {
                    int j = local & 63;
                    float c = ctab[j], s = stab[j];
                    Y[r0] = a0 * c - a1 * s;
                    Y[r1] = a0 * s + a1 * c;
                } else if (is_kv == 1) {
                    int j = local & 63;
                    float c = ctab[j], s = stab[j];
                    size_t base_i = (size_t)pos0 * 1024;
                    qk_store_f16(Y, base_i + r0, a0 * c - a1 * s, khalf);
                    qk_store_f16(Y, base_i + r1, a0 * s + a1 * c, khalf);
                } else {
                    size_t base_i = (size_t)pos0 * 1024;
                    qk_store_f16(Y, base_i + r0, a0, khalf);
                    qk_store_f16(Y, base_i + r1, a1, khalf);
                }
            }
        }
        if (v_q6) {
            const int v0 = (int)(((uint64_t)blockIdx.x * 1024u) / gridDim.x);
            const int v1 = (int)(((uint64_t)(blockIdx.x + 1u) * 1024u) / gridDim.x);
            size_t vbase = (size_t)pos0 * 1024;
            for (int vr = v0 + wid; vr < v1; vr += nwarp) {
                const uint8_t *rowp = Wv + (size_t)vr * 2520;
                float a;
                LF_Q6K_ROW(a, rowp, 12, xs);
                if (lane == 0) qk_store_f16(vc, vbase + vr, a, khalf);
            }
        }
    }
    LF3_SYNC(gen);
    const int nblk3 = (int)gridDim.x;
    int nsp3 = nblk3 / 24;
    if (nsp3 > 3) nsp3 = 3;
    if (nsp3 < 1) nsp3 = 1;
    {
        const int plen = pos0 + 1;
        const int nsp = nsp3;
        if ((int)blockIdx.x < 24 * nsp) {
            int h = (int)blockIdx.x / nsp;
            int sp = (int)blockIdx.x - h * nsp;
            int kvh = h / 3;
            int chunk = (plen + nsp - 1) / nsp;
            int p0 = sp * chunk;
            int p1 = p0 + chunk;
            if (p1 > plen) p1 = plen;
            for (int d = tid; d < 128; d += (int)blockDim.x)
                qh[d] = q[h * 128 + d];
            __syncthreads();
            const float4 *qh4 = (const float4 *)qh;
            float4 q0 = qh4[lane];
            float m = -INFINITY, l = 0.0f;
            float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
            size_t kvo = (size_t)kvh * 128;
            for (int p = p0 + wid; p < p1; p += 4 * nwarp) {
                int q1 = p + nwarp, q2 = p + 2 * nwarp, q3 = p + 3 * nwarp;
                int e1 = q1 < p1, e2 = q2 < p1, e3 = q3 < p1;
                float4 k0 = lf3_ld4(kc, kvo, (size_t)p * 1024, lane, khalf);
                float4 v0 = lf3_ld4(vc, kvo, (size_t)p * 1024, lane, khalf);
                float4 k1 = make_float4(0, 0, 0, 0), v1 = k1, k2 = k1, v2 = k1,
                       k3 = k1, v3 = k1;
                if (e1) {
                    k1 = lf3_ld4(kc, kvo, (size_t)q1 * 1024, lane, khalf);
                    v1 = lf3_ld4(vc, kvo, (size_t)q1 * 1024, lane, khalf);
                }
                if (e2) {
                    k2 = lf3_ld4(kc, kvo, (size_t)q2 * 1024, lane, khalf);
                    v2 = lf3_ld4(vc, kvo, (size_t)q2 * 1024, lane, khalf);
                }
                if (e3) {
                    k3 = lf3_ld4(kc, kvo, (size_t)q3 * 1024, lane, khalf);
                    v3 = lf3_ld4(vc, kvo, (size_t)q3 * 1024, lane, khalf);
                }
                float s0 = lf3_wsum(k0.x * q0.x + k0.y * q0.y +
                                    k0.z * q0.z + k0.w * q0.w) * 0.08838834764831845f;
                float s1 = lf3_wsum(k1.x * q0.x + k1.y * q0.y +
                                    k1.z * q0.z + k1.w * q0.w) * 0.08838834764831845f;
                float s2 = lf3_wsum(k2.x * q0.x + k2.y * q0.y +
                                    k2.z * q0.z + k2.w * q0.w) * 0.08838834764831845f;
                float s3 = lf3_wsum(k3.x * q0.x + k3.y * q0.y +
                                    k3.z * q0.z + k3.w * q0.w) * 0.08838834764831845f;
                if (!e1) s1 = -INFINITY;
                if (!e2) s2 = -INFINITY;
                if (!e3) s3 = -INFINITY;
                float mn = fmaxf(fmaxf(fmaxf(m, s0), fmaxf(s1, s2)), s3);
                float r = LF3_EXP(m - mn);
                float ee0 = LF3_EXP(s0 - mn);
                float ee1 = e1 ? LF3_EXP(s1 - mn) : 0.0f;
                float ee2 = e2 ? LF3_EXP(s2 - mn) : 0.0f;
                float ee3 = e3 ? LF3_EXP(s3 - mn) : 0.0f;
                l = l * r + ee0 + ee1 + ee2 + ee3;
                a0 = a0 * r + ee0 * v0.x + ee1 * v1.x + ee2 * v2.x + ee3 * v3.x;
                a1 = a1 * r + ee0 * v0.y + ee1 * v1.y + ee2 * v2.y + ee3 * v3.y;
                a2 = a2 * r + ee0 * v0.z + ee1 * v1.z + ee2 * v2.z + ee3 * v3.z;
                a3 = a3 * r + ee0 * v0.w + ee1 * v1.w + ee2 * v2.w + ee3 * v3.w;
                m = mn;
            }
            if (lane == 0) { pm[wid] = m; pl[wid] = l; }
            pa[wid][lane * 4 + 0] = a0;
            pa[wid][lane * 4 + 1] = a1;
            pa[wid][lane * 4 + 2] = a2;
            pa[wid][lane * 4 + 3] = a3;
            __syncthreads();
            if (tid < 128) {
                float M = -INFINITY;
                for (int w = 0; w < nwarp; ++w)
                    if (pl[w] > 0.0f && pm[w] > M) M = pm[w];
                float acc = 0.0f, L = 0.0f;
                for (int w = 0; w < nwarp; ++w) {
                    if (pl[w] <= 0.0f) continue;
                    float r = LF3_EXP(pm[w] - M);
                    acc += r * pa[w][tid];
                    L += r * pl[w];
                }
                if (nsp == 1) {
                    attn[h * 128 + tid] = acc / L;
                } else {
                    float *po = part + (size_t)blockIdx.x * 130;
                    if (tid == 0) { po[0] = M; po[1] = L; }
                    po[2 + tid] = acc;
                }
            }
        }
    }
    if (nsp3 > 1) LF3_SYNC(gen + 1);
    if (nsp3 > 1) {
        const int nsp = nsp3;
        if ((int)blockIdx.x < 24 && tid < 128) {
            int h = (int)blockIdx.x;
            float M = -INFINITY;
            for (int s = 0; s < nsp; ++s) {
                const float *po = part + (size_t)(h * nsp + s) * 130;
                if (po[1] > 0.0f && po[0] > M) M = po[0];
            }
            float acc = 0.0f, L = 0.0f;
            for (int s = 0; s < nsp; ++s) {
                const float *po = part + (size_t)(h * nsp + s) * 130;
                if (po[1] <= 0.0f) continue;
                float r = LF3_EXP(po[0] - M);
                acc += r * po[2 + tid];
                L += r * po[1];
            }
            attn[h * 128 + tid] = acc / L;
        }
    }
#undef LF3_SYNC
}

/* Efficient 3B back half: o residual + RMSNorm + gate/up SwiGLU + down
 * residual, grid 40 x 512 (one block per CU), wide 4-block loads / shared
 * activation staging. */
__global__ void llama3_back2(
    const uint8_t *Wo, const float *attn, float *x,
    const float *ffn_gamma,
    const uint8_t *Wg, const uint8_t *Wu, float *h,
    const uint8_t *Wd, int down_q6, float eps,
    int *bar, int gen)
{
    __shared__ float xs[8704];
    __shared__ float red[32];
    const int tid = (int)threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = (int)(blockDim.x >> 5);
    const int gw = wid * (int)gridDim.x + (int)blockIdx.x;
    const int nwarps_tot = nwarp * (int)gridDim.x;
    const int bl = lane >> 3;
    const int j = lane & 7;
    const int p = j >> 1;
    const int hf = j & 1;
#define LF3C_SYNC(G) do { \
    __syncthreads(); \
    if (blockIdx.x == 0) { \
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = (G); } \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) { \
            volatile int *_fl = (volatile int *)(bar + _i * 32); \
            while (*_fl < (G)) { } \
        } \
        __syncthreads(); \
        if (tid == 0) __threadfence(); \
        __syncthreads(); \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) \
            ((volatile int *)(bar + _i * 32))[1] = (G); \
    } else if (tid == 0) { \
        __threadfence(); \
        ((volatile int *)(bar + blockIdx.x * 32))[0] = (G); \
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1); \
        while (*_rl < (G)) { } \
        __threadfence(); \
    } \
    __syncthreads(); \
} while (0)
    {
        for (int i = tid; i < 3072; i += (int)blockDim.x) {
            int b0_ = i >> 8, rr = i & 255;
            xs[b0_ * 272 + (rr >> 6) * 68 + (rr & 63)] = attn[i];
        }
        __syncthreads();
        for (int row = gw; row < 3072; row += nwarps_tot) {
            const uint8_t *rowp = Wo + (size_t)row * 12 * 144;
            float acc = 0.0f;
            for (int b0 = 0; b0 < 12; b0 += 4) {
                int bb = b0 + bl;
                const uint8_t *blk = rowp + (size_t)bb * 144;
                uint4 hd = *(const uint4 *)blk;
                uint4 q4 = *(const uint4 *)(blk + 16 + j * 16);
                float d = qk_h2f((uint16_t)(hd.x & 0xffffu));
                float dm = qk_h2f((uint16_t)(hd.x >> 16));
                float s0, m0, s1, m1;
                q4k_scale_pair(hd.y, hd.z, hd.w, p, &s0, &m0, &s1, &m1);
                float ds0 = d * s0, mm0 = dm * m0;
                float ds1 = d * s1, mm1 = dm * m1;
                const float *xl = xs + (size_t)bb * 272 + 68 * p + 16 * hf;
                const float *xh = xl + 32;
#define LW4(acc, qw, av, cv) do { \
                    acc += (ds0 * (float)((qw) & 0xFu) - mm0) * (av).x; \
                    acc += (ds1 * (float)(((qw) >> 4) & 0xFu) - mm1) * (cv).x; \
                    acc += (ds0 * (float)(((qw) >> 8) & 0xFu) - mm0) * (av).y; \
                    acc += (ds1 * (float)(((qw) >> 12) & 0xFu) - mm1) * (cv).y; \
                    acc += (ds0 * (float)(((qw) >> 16) & 0xFu) - mm0) * (av).z; \
                    acc += (ds1 * (float)(((qw) >> 20) & 0xFu) - mm1) * (cv).z; \
                    acc += (ds0 * (float)(((qw) >> 24) & 0xFu) - mm0) * (av).w; \
                    acc += (ds1 * (float)((qw) >> 28) - mm1) * (cv).w; \
                } while (0)
                float4 av = *(const float4 *)xl;
                float4 cv = *(const float4 *)xh;
                LW4(acc, q4.x, av, cv);
                av = *(const float4 *)(xl + 4); cv = *(const float4 *)(xh + 4);
                LW4(acc, q4.y, av, cv);
                av = *(const float4 *)(xl + 8); cv = *(const float4 *)(xh + 8);
                LW4(acc, q4.z, av, cv);
                av = *(const float4 *)(xl + 12); cv = *(const float4 *)(xh + 12);
                LW4(acc, q4.w, av, cv);
#undef LW4
            }
            for (int k2 = 16; k2 > 0; k2 >>= 1)
                acc += __shfl_down_sync(0xffffffffu, acc, k2);
            if (lane == 0) x[row] += acc;
        }
    }
    LF3C_SYNC(gen);
    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)ffn_gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int ij = tid; ij < 768; ij += (int)blockDim.x) {
            float4 w = x4[ij];
            int b0_ = ij >> 6, jj_ = ij & 63;
            s4[b0_ * 68 + (jj_ >> 4) * 17 + (jj_ & 15)] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 3072.0f + eps);
        for (int ij = tid; ij < 768; ij += (int)blockDim.x) {
            int b0_ = ij >> 6, jj_ = ij & 63;
            int di = b0_ * 68 + (jj_ >> 4) * 17 + (jj_ & 15);
            float4 w = s4[di];
            float4 g = g4[ij];
            s4[di] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                 w.z * inv * g.z, w.w * inv * g.w);
        }
        __syncthreads();
    }
    {
        for (int row = gw; row < 8192; row += nwarps_tot) {
            const uint8_t *pg = Wg + (size_t)row * 12 * 144;
            const uint8_t *pu = Wu + (size_t)row * 12 * 144;
            float ag = 0.0f, au = 0.0f;
            for (int b0 = 0; b0 < 12; b0 += 4) {
                int bb = b0 + bl;
                const uint8_t *bg = pg + (size_t)bb * 144;
                const uint8_t *bu = pu + (size_t)bb * 144;
                uint4 hg = *(const uint4 *)bg;
                uint4 hu = *(const uint4 *)bu;
                uint4 qg = *(const uint4 *)(bg + 16 + j * 16);
                uint4 qu = *(const uint4 *)(bu + 16 + j * 16);
                float dg = qk_h2f((uint16_t)(hg.x & 0xffffu));
                float dmg = qk_h2f((uint16_t)(hg.x >> 16));
                float du = qk_h2f((uint16_t)(hu.x & 0xffffu));
                float dmu = qk_h2f((uint16_t)(hu.x >> 16));
                float sg0, mg0, sg1, mg1, su0, mu0, su1, mu1;
                q4k_scale_pair(hg.y, hg.z, hg.w, p, &sg0, &mg0, &sg1, &mg1);
                q4k_scale_pair(hu.y, hu.z, hu.w, p, &su0, &mu0, &su1, &mu1);
                float dsg0 = dg * sg0, mmg0 = dmg * mg0;
                float dsg1 = dg * sg1, mmg1 = dmg * mg1;
                float dsu0 = du * su0, mmu0 = dmu * mu0;
                float dsu1 = du * su1, mmu1 = dmu * mu1;
                const float *xl = xs + (size_t)bb * 272 + 68 * p + 16 * hf;
                const float *xh = xl + 32;
#define LWG(acc, qw, av, cv, dsa, mma, dsb, mmb) do { \
                    acc += (dsa * (float)((qw) & 0xFu) - mma) * (av).x; \
                    acc += (dsb * (float)(((qw) >> 4) & 0xFu) - mmb) * (cv).x; \
                    acc += (dsa * (float)(((qw) >> 8) & 0xFu) - mma) * (av).y; \
                    acc += (dsb * (float)(((qw) >> 12) & 0xFu) - mmb) * (cv).y; \
                    acc += (dsa * (float)(((qw) >> 16) & 0xFu) - mma) * (av).z; \
                    acc += (dsb * (float)(((qw) >> 20) & 0xFu) - mmb) * (cv).z; \
                    acc += (dsa * (float)(((qw) >> 24) & 0xFu) - mma) * (av).w; \
                    acc += (dsb * (float)((qw) >> 28) - mmb) * (cv).w; \
                } while (0)
                float4 av = *(const float4 *)xl;
                float4 cv = *(const float4 *)xh;
                LWG(ag, qg.x, av, cv, dsg0, mmg0, dsg1, mmg1);
                LWG(au, qu.x, av, cv, dsu0, mmu0, dsu1, mmu1);
                av = *(const float4 *)(xl + 4); cv = *(const float4 *)(xh + 4);
                LWG(ag, qg.y, av, cv, dsg0, mmg0, dsg1, mmg1);
                LWG(au, qu.y, av, cv, dsu0, mmu0, dsu1, mmu1);
                av = *(const float4 *)(xl + 8); cv = *(const float4 *)(xh + 8);
                LWG(ag, qg.z, av, cv, dsg0, mmg0, dsg1, mmg1);
                LWG(au, qu.z, av, cv, dsu0, mmu0, dsu1, mmu1);
                av = *(const float4 *)(xl + 12); cv = *(const float4 *)(xh + 12);
                LWG(ag, qg.w, av, cv, dsg0, mmg0, dsg1, mmg1);
                LWG(au, qu.w, av, cv, dsu0, mmu0, dsu1, mmu1);
#undef LWG
            }
            for (int k2 = 16; k2 > 0; k2 >>= 1) {
                ag += __shfl_down_sync(0xffffffffu, ag, k2);
                au += __shfl_down_sync(0xffffffffu, au, k2);
            }
            if (lane == 0) {
                float v = ag;
                float dd = 1.0f + expf(-v);
                h[row] = (dd == INFINITY ? v * 0.0f : v / dd) * au;
            }
        }
    }
    LF3C_SYNC(gen + 1);
    {
        for (int i = tid; i < 8192; i += (int)blockDim.x) {
            int b0_ = i >> 8, rr = i & 255;
            xs[b0_ * 272 + (rr >> 6) * 68 + (rr & 63)] = h[i];
        }
        __syncthreads();
        for (int row = gw; row < 3072; row += nwarps_tot) {
            float acc = 0.0f;
            if (down_q6) {
                const uint8_t *rowp = Wd + (size_t)row * 32 * 210;
                int c = lane >> 4;
                int k = lane & 15;
                int ck = k >> 3;
                int kk = k & 7;
                int fo = 2 * (kk >> 2);
                int is = ck * 8 + (kk >> 1);
                for (int b = 0; b < 32; b += 2) {
                    int bb = b + c;
                    const uint8_t *blk = rowp + (size_t)bb * 210;
                    float d = qk_h2f(qk_rd16(blk + 208));
                    uint64_t q64 = *(const uint64_t *)(blk + k * 8);
                    uint64_t h64 = *(const uint64_t *)(blk + 128 + ck * 32 + ((kk * 8) & 31));
                    uint32_t q0 = (uint32_t)q64, q1 = (uint32_t)(q64 >> 32);
                    uint32_t h0 = (uint32_t)h64, h1 = (uint32_t)(h64 >> 32);
                    float s0 = d * (float)((const int8_t *)blk)[192 + is];
                    float s1 = d * (float)((const int8_t *)blk)[196 + is];
                    const float *xb = xs + (size_t)bb * 272 + (2 * ck) * 68 + kk * 8;
                    float4 x0 = *(const float4 *)xb;
                    float4 x1 = *(const float4 *)(xb + 4);
                    float4 x2 = *(const float4 *)(xb + 68);
                    float4 x3 = *(const float4 *)(xb + 72);
                    float dl = 0.0f, dh = 0.0f;
                    int u;
#define LQ6(qw, hw, sh, xv) { u = (int)(((qw) >> (sh)) & 15u) | \
                        ((int)(((hw) >> (sh)) & 3u) << 4); dl += (float)(u - 32) * (xv); }
                    LQ6(q0, h0 >> fo, 0, x0.x)
                    LQ6(q0, h0 >> fo, 8, x0.y)
                    LQ6(q0, h0 >> fo, 16, x0.z)
                    LQ6(q0, h0 >> fo, 24, x0.w)
                    LQ6(q1, h1 >> fo, 0, x1.x)
                    LQ6(q1, h1 >> fo, 8, x1.y)
                    LQ6(q1, h1 >> fo, 16, x1.z)
                    LQ6(q1, h1 >> fo, 24, x1.w)
#undef LQ6
#define LQ6H(qw, hw, sh, xv) { u = (int)(((qw) >> ((sh) + 4)) & 15u) | \
                        ((int)(((hw) >> ((sh) + 4)) & 3u) << 4); dh += (float)(u - 32) * (xv); }
                    LQ6H(q0, h0 >> fo, 0, x2.x)
                    LQ6H(q0, h0 >> fo, 8, x2.y)
                    LQ6H(q0, h0 >> fo, 16, x2.z)
                    LQ6H(q0, h0 >> fo, 24, x2.w)
                    LQ6H(q1, h1 >> fo, 0, x3.x)
                    LQ6H(q1, h1 >> fo, 8, x3.y)
                    LQ6H(q1, h1 >> fo, 16, x3.z)
                    LQ6H(q1, h1 >> fo, 24, x3.w)
#undef LQ6H
                    acc += s0 * dl + s1 * dh;
                }
            } else {
                const uint8_t *rowp = Wd + (size_t)row * 32 * 144;
                for (int b0 = 0; b0 < 32; b0 += 4) {
                    int bb = b0 + bl;
                    const uint8_t *blk = rowp + (size_t)bb * 144;
                    uint4 hd = *(const uint4 *)blk;
                    uint4 q4 = *(const uint4 *)(blk + 16 + j * 16);
                    float d = qk_h2f((uint16_t)(hd.x & 0xffffu));
                    float dm = qk_h2f((uint16_t)(hd.x >> 16));
                    float s0, m0, s1, m1;
                    q4k_scale_pair(hd.y, hd.z, hd.w, p, &s0, &m0, &s1, &m1);
                    float ds0 = d * s0, mm0 = dm * m0;
                    float ds1 = d * s1, mm1 = dm * m1;
                    const float *xl = xs + (size_t)bb * 272 + 68 * p + 16 * hf;
                    const float *xh = xl + 32;
#define LW4(acc, qw, av, cv) do { \
                        acc += (ds0 * (float)((qw) & 0xFu) - mm0) * (av).x; \
                        acc += (ds1 * (float)(((qw) >> 4) & 0xFu) - mm1) * (cv).x; \
                        acc += (ds0 * (float)(((qw) >> 8) & 0xFu) - mm0) * (av).y; \
                        acc += (ds1 * (float)(((qw) >> 12) & 0xFu) - mm1) * (cv).y; \
                        acc += (ds0 * (float)(((qw) >> 16) & 0xFu) - mm0) * (av).z; \
                        acc += (ds1 * (float)(((qw) >> 20) & 0xFu) - mm1) * (cv).z; \
                        acc += (ds0 * (float)(((qw) >> 24) & 0xFu) - mm0) * (av).w; \
                        acc += (ds1 * (float)((qw) >> 28) - mm1) * (cv).w; \
                    } while (0)
                    float4 av = *(const float4 *)xl;
                    float4 cv = *(const float4 *)xh;
                    LW4(acc, q4.x, av, cv);
                    av = *(const float4 *)(xl + 4); cv = *(const float4 *)(xh + 4);
                    LW4(acc, q4.y, av, cv);
                    av = *(const float4 *)(xl + 8); cv = *(const float4 *)(xh + 8);
                    LW4(acc, q4.z, av, cv);
                    av = *(const float4 *)(xl + 12); cv = *(const float4 *)(xh + 12);
                    LW4(acc, q4.w, av, cv);
#undef LW4
                }
            }
            for (int k2 = 16; k2 > 0; k2 >>= 1)
                acc += __shfl_down_sync(0xffffffffu, acc, k2);
            if (lane == 0) x[row] += acc;
        }
    }
#undef LF3C_SYNC
}

__global__ void __attribute__((amdgpu_num_vgpr(64))) llama3_back(
    const uint8_t *Wo, const float *attn, float *x,
    const float *ffn_gamma,
    const uint8_t *Wg, const uint8_t *Wu, float *h,
    const uint8_t *Wd, int down_q6, float eps,
    int *bar, int gen)
{
    __shared__ float xs[3072];
    __shared__ float red[32];
    const int tid = (int)threadIdx.x;
    const int lane = tid & 31;
    const int wid = tid >> 5;
    const int nwarp = (int)(blockDim.x >> 5);
#define LF3B_SYNC(G) do { \
    __syncthreads(); \
    if (blockIdx.x == 0) { \
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = (G); } \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) { \
            volatile int *_fl = (volatile int *)(bar + _i * 32); \
            while (*_fl < (G)) { } \
        } \
        __syncthreads(); \
        if (tid == 0) __threadfence(); \
        __syncthreads(); \
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) \
            ((volatile int *)(bar + _i * 32))[1] = (G); \
    } else if (tid == 0) { \
        __threadfence(); \
        ((volatile int *)(bar + blockIdx.x * 32))[0] = (G); \
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1); \
        while (*_rl < (G)) { } \
        __threadfence(); \
    } \
    __syncthreads(); \
} while (0)
    {
        const int r0 = (int)(((uint64_t)blockIdx.x * 3072u) / gridDim.x);
        const int r1 = (int)(((uint64_t)(blockIdx.x + 1u) * 3072u) / gridDim.x);
        for (int row = r0 + wid; row < r1; row += nwarp) {
            const uint8_t *rowp = Wo + (size_t)row * 1728;
            float a;
            LF_Q4K_ROW(a, rowp, 12, attn);
            if (lane == 0) x[row] += a;
        }
    }
    LF3B_SYNC(gen);
    {
        const float4 *x4 = (const float4 *)x;
        const float4 *g4 = (const float4 *)ffn_gamma;
        float4 *s4 = (float4 *)xs;
        float ss = 0.0f;
        for (int j = tid; j < 768; j += (int)blockDim.x) {
            float4 w = x4[j];
            s4[j] = w;
            ss += w.x * w.x + w.y * w.y + w.z * w.z + w.w * w.w;
        }
        for (int o = 16; o; o >>= 1)
            ss += __shfl_down_sync(0xffffffffu, ss, o);
        if (lane == 0) red[wid] = ss;
        __syncthreads();
        float tot = 0.0f;
        for (int w = 0; w < nwarp; ++w) tot += red[w];
        float inv = rsqrtf(tot / 3072.0f + eps);
        for (int j = tid; j < 768; j += (int)blockDim.x) {
            float4 w = s4[j];
            float4 g = g4[j];
            s4[j] = make_float4(w.x * inv * g.x, w.y * inv * g.y,
                                w.z * inv * g.z, w.w * inv * g.w);
        }
        __syncthreads();
    }
    {
        const int r0 = (int)(((uint64_t)blockIdx.x * 8192u) / gridDim.x);
        const int r1 = (int)(((uint64_t)(blockIdx.x + 1u) * 8192u) / gridDim.x);
        for (int row = r0 + wid; row < r1; row += nwarp) {
            const uint8_t *pg = Wg + (size_t)row * 1728;
            const uint8_t *pu = Wu + (size_t)row * 1728;
            float ag, au;
            LF_Q4K_PAIR(ag, au, pg, pu, 12, xs);
            if (lane == 0) {
                float v = ag;
                float d = 1.0f + expf(-v);
                h[row] = (d == INFINITY ? v * 0.0f : v / d) * au;
            }
        }
    }
    LF3B_SYNC(gen + 1);
    {
        const int r0 = (int)(((uint64_t)blockIdx.x * 3072u) / gridDim.x);
        const int r1 = (int)(((uint64_t)(blockIdx.x + 1u) * 3072u) / gridDim.x);
        for (int row = r0 + wid; row < r1; row += nwarp) {
            if (down_q6) {
                const uint8_t *rowp = Wd + (size_t)row * 6720;
                float a;
                LF_Q6K_ROW(a, rowp, 32, h);
                if (lane == 0) x[row] += a;
            } else {
                const uint8_t *rowp = Wd + (size_t)row * 4608;
                float a;
                LF_Q4K_ROW(a, rowp, 32, h);
                if (lane == 0) x[row] += a;
            }
        }
    }
#undef LF3B_SYNC
}

#ifdef __cplusplus
}
#endif
#endif
