/*
 * attention_decode_gqa.cu - single-query grouped-query attention over a KV
 * cache.  Like attention_decode.cu but q/out have `heads` heads while the
 * K/V cache has `kv_heads` (heads must be a multiple of kv_heads); query
 * head h attends with kv head h * kv_heads / heads.
 *
 * Launch gridDim.x == heads with blockDim.x in {128, 256} for the
 * block-per-head path (GPU: warp per position for the scores with float4
 * lanes over hd, smem softmax with block reductions, output accumulated by
 * groups of hd lanes; requires plen <= 2048, hd <= 128, blockDim % hd == 0).
 * Orin tensor builds also vectorize hd=256 for plen <= 64. Larger heads
 * use the position-split path or fall back to scalar attention.
 *
 * attention_decode_gqa_sc adds Gemma-2 style attention logit softcapping:
 * score = cap * tanh(score / cap) after scaling (cap <= 0 disables, which
 * is exactly the plain attention_decode_gqa path).
 * Single source: nvcc -arch=sm_87 -cubin (GPU) or cc -x c -DKUDA_SIM (sim).
 */
#ifdef KUDA_SIM
#include "kuda_sim_shim.h"
typedef struct { float x, y, z, w; } float4;
static float4 make_float4(float a, float b, float c, float d)
{
    float4 r = { a, b, c, d };
    return r;
}
#endif
#include <math.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GQA_MAX_PLEN 2048
#define GQA_MAX_HD 512

__device__ static inline int gqa_block_per_head(int heads, int hd, int plen)
{
    return gridDim.x == (unsigned)heads &&
           (blockDim.x == 128 || blockDim.x == 256 || blockDim.x == 512 ||
            blockDim.x == 768) &&
           blockDim.y == 1 &&
           plen <= GQA_MAX_PLEN && hd <= GQA_MAX_HD && (blockDim.x % hd) == 0;
}

__device__ static inline float gqa_cap(float s, float cap)
{
    return cap > 0.0f ? cap * tanhf(s / cap) : s;
}

__device__ static void gqa_head_scalar(const float *q, const float *K,
                                       const float *V, float *out, int h,
                                       int heads, int kv_heads, int hd,
                                       int plen, float scale, float cap)
{
    int kvh = h * kv_heads / heads;
    const float *qh = q + h * hd;

    /* Match the tensor path's fixed-max normalization order in the simulator. */
    float m = -3.402823466e38f;
    for (int p = 0; p < plen; p++) {
        const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
        float s = 0.0f;
        for (int d = 0; d < hd; d++)
            s += kp[d] * qh[d];
        s = gqa_cap(s * scale, cap);
        if (s > m)
            m = s;
    }

    float sum = 0.0f;
    for (int p = 0; p < plen; p++) {
        const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
        float s = 0.0f;
        for (int d = 0; d < hd; d++)
            s += kp[d] * qh[d];
        sum += expf(gqa_cap(s * scale, cap) - m);
    }

    float *oh = out + h * hd;
    for (int d = 0; d < hd; d++)
        oh[d] = 0.0f;
    for (int p = 0; p < plen; p++) {
        const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
        float s = 0.0f;
        for (int d = 0; d < hd; d++)
            s += kp[d] * qh[d];
        float w = expf(gqa_cap(s * scale, cap) - m) / sum;
        const float *vp = V + ((size_t)p * kv_heads + kvh) * hd;
        for (int d = 0; d < hd; d++)
            oh[d] += w * vp[d];
    }
}

#ifdef KUDA_SIM
__device__ static void gqa_body(const float *q, const float *K,
                                const float *V, float *out, int heads,
                                int kv_heads, int hd, int plen,
                                float scale, float cap)
{
    int h;
    if (gqa_block_per_head(heads, hd, plen)) {
        if (threadIdx.x != 0)
            return;
        h = blockIdx.x;
    } else {
        h = blockIdx.x * blockDim.x + threadIdx.x;
        if (h >= heads)
            return;
    }
    gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen, scale, cap);
}
__device__ static void gqa_rows_body(const float *q, const float *K,
                                     const float *V, float *out, int heads,
                                     int kv_heads, int hd, int plen,
                                     float scale, float cap)
{
    int idx = blockIdx.x * blockDim.x + threadIdx.x;
    /* the engine launches T*heads*64 threads in blocks of 64, so the grid is
     * T*heads blocks and one row per block */
    int rows = gridDim.x / heads;
    if (rows < 1)
        rows = 1;
    if (idx >= rows * heads)
        return;
    int row = idx / heads, h = idx % heads;
    gqa_head_scalar(q + (size_t)row * heads * hd, K, V,
                    out + (size_t)row * heads * hd, h, heads, kv_heads, hd,
                    plen + row, scale, cap);
}
#else
__device__ __forceinline__ float gqa_warp_reduce(float v, int is_max)
{
    for (int o = 16; o; o >>= 1) {
        float w = __shfl_down_sync(0xffffffffu, v, o);
        v = is_max ? fmaxf(v, w) : v + w;
    }
    return v;
}

__device__ __forceinline__ float gqa_block_reduce(float v, float *red, int is_max)
{
    __syncthreads();
    v = gqa_warp_reduce(v, is_max);
    int lane = threadIdx.x & 31, wid = threadIdx.x >> 5;
    if (lane == 0)
        red[wid] = v;
    __syncthreads();
    int nw = (blockDim.x + 31) >> 5;
    if (wid == 0) {
        v = (lane < nw) ? red[lane] : (is_max ? -INFINITY : 0.0f);
        v = gqa_warp_reduce(v, is_max);
        if (lane == 0)
            red[0] = v;
    }
    __syncthreads();
    return red[0];
}

#ifndef KUDACC_PORTABLE
__device__ static inline float gqa_v8(const float *sc, const float *V, int p,
                                       int vb, int vs, float acc)
{
    acc += ((sc[p] * V[vb] + sc[p + 1] * V[vb + vs]) +
            (sc[p + 2] * V[vb + 2 * vs] + sc[p + 3] * V[vb + 3 * vs]));
    acc += ((sc[p + 4] * V[vb + 4 * vs] + sc[p + 5] * V[vb + 5 * vs]) +
            (sc[p + 6] * V[vb + 6 * vs] + sc[p + 7] * V[vb + 7 * vs]));
    return acc;
}
#endif

__device__ static void gqa_body(const float *q, const float *K,
                                const float *V, float *out, int heads,
                                int kv_heads, int hd, int plen,
                                float scale, float cap)
{
#if (defined(KUDACC_PORTABLE) && !defined(KUDACC_RV) && !defined(KUDACC_VK)) || defined(KUDACC_QC)
    /* V3D / portable: no shared memory on the CSD CL route, so one thread
     * per query head runs the three-pass scalar softmax.  Grid-stride over
     * heads: any 1D launch covers every head and the launcher may collapse
     * the dispatch grid. */
    int stride = gridDim.x * blockDim.x;
    for (int h = blockIdx.x * blockDim.x + threadIdx.x; h < heads;
         h += stride)
        gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen,
                        scale, cap);
#else
    if (gqa_block_per_head(heads, hd, plen) &&
        (hd <= 128 || plen <= 64)) {
        __shared__ float sc[GQA_MAX_PLEN];
        __shared__ __align__(16) float qh[GQA_MAX_HD];
        __shared__ float partial[768];
        __shared__ float red[32];
        int h = blockIdx.x;
        int kvh = h * kv_heads / heads;
        int tid = threadIdx.x, lane = tid & 31, wid = tid >> 5;
        int nwarp = blockDim.x >> 5;
        for (int d = tid; d < hd; d += blockDim.x)
            qh[d] = q[h * hd + d];
        __syncthreads();
        /* scores: warp per position, lanes stride over hd */
        int vec = (hd & 3) == 0 && ((uintptr_t)K & 15) == 0;
        for (int p = wid; p < plen; p += nwarp) {
            const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
            float s = 0.0f;
            if (vec) {
                const float4 *kp4 = (const float4 *)kp;
                const float4 *qh4 = (const float4 *)qh;
                for (int d = lane; d < hd >> 2; d += 32) {
                    float4 a = kp4[d], b = qh4[d];
                    s += a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
                }
            } else {
                for (int d = lane; d < hd; d += 32)
                    s += kp[d] * qh[d];
            }
            s = gqa_warp_reduce(s, 0);
            if (lane == 0)
                sc[p] = gqa_cap(s * scale, cap);
        }
        __syncthreads();
        float m = -INFINITY;
        for (int p = tid; p < plen; p += blockDim.x)
            m = fmaxf(m, sc[p]);
        m = gqa_block_reduce(m, red, 1);
        float sum = 0.0f;
        for (int p = tid; p < plen; p += blockDim.x) {
            float e = expf(sc[p] - m);
            sc[p] = e;
            sum += e;
        }
        sum = gqa_block_reduce(sum, red, 0);
        float inv = 1.0f / sum;
        __syncthreads();
        /* output: groups of hd lanes, each group sums a position subset */
        int groups = blockDim.x / hd;
        int g = tid / hd, d = tid % hd;
        int vs = kv_heads * hd, vb = kvh * hd + d;
        const float *Vd = V + vb;
        float acc = 0.0f;
        int p = g;
        for (; p + 7 * groups < plen; p += 8 * groups) {
            float w0 = sc[p], w1 = sc[p + groups];
            float w2 = sc[p + 2 * groups], w3 = sc[p + 3 * groups];
            float w4 = sc[p + 4 * groups], w5 = sc[p + 5 * groups];
            float w6 = sc[p + 6 * groups], w7 = sc[p + 7 * groups];
            float v0 = Vd[(size_t)p * vs];
            float v1 = Vd[(size_t)(p + groups) * vs];
            float v2 = Vd[(size_t)(p + 2 * groups) * vs];
            float v3 = Vd[(size_t)(p + 3 * groups) * vs];
            float v4 = Vd[(size_t)(p + 4 * groups) * vs];
            float v5 = Vd[(size_t)(p + 5 * groups) * vs];
            float v6 = Vd[(size_t)(p + 6 * groups) * vs];
            float v7 = Vd[(size_t)(p + 7 * groups) * vs];
            acc += w0 * v0;
            acc += w1 * v1;
            acc += w2 * v2;
            acc += w3 * v3;
            acc += w4 * v4;
            acc += w5 * v5;
            acc += w6 * v6;
            acc += w7 * v7;
        }
        for (; p < plen; p += groups)
            acc += sc[p] * Vd[(size_t)p * vs];
        partial[tid] = acc * inv;
        __syncthreads();
        if (tid < hd) {
            float o = 0.0f;
            for (int gg = 0; gg < groups; gg++)
                o += partial[gg * hd + tid];
            out[h * hd + tid] = o;
        }
        return;
    }
    if (gridDim.x == (unsigned)heads && plen <= GQA_MAX_PLEN) {
        /* large-hd path (gemma4 hd 256/512): block per head, lanes split
         * POSITIONS (each lane dots the full hd serially), then lanes split
         * hd for the output accumulation.  No hd upper bound. */
        __shared__ float sc[GQA_MAX_PLEN];
        __shared__ float red[32];
        __shared__ float partial[1024];
        int h = blockIdx.x;
        int kvh = h * kv_heads / heads;
        const float *qh = q + (size_t)h * hd;
        int tid = threadIdx.x;
        float lmax = -INFINITY;
        for (int p = tid; p < plen; p += blockDim.x) {
            const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
            float s = 0.0f;
#ifdef KUDACC_PORTABLE
            for (int d = 0; d < hd; d++)
                s += kp[d] * qh[d];
#else
            int d = 0;
            if ((hd & 3) == 0 && (((uintptr_t)q | (uintptr_t)K) & 15) == 0) {
                size_t k4 = ((size_t)p * kv_heads + kvh) * (hd >> 2);
                size_t q4 = (size_t)h * (hd >> 2);
                int u = 0;
                for (; u + 4 <= (hd >> 2); u += 4) {
                    float4 a = ((const float4 *)K)[k4 + u];
                    float4 b = ((const float4 *)q)[q4 + u];
                    float4 c = ((const float4 *)K)[k4 + u + 1];
                    float4 e = ((const float4 *)q)[q4 + u + 1];
                    s += (((a.x * b.x + a.y * b.y) + (a.z * b.z + a.w * b.w)) +
                          ((c.x * e.x + c.y * e.y) + (c.z * e.z + c.w * e.w)));
                    a = ((const float4 *)K)[k4 + u + 2];
                    b = ((const float4 *)q)[q4 + u + 2];
                    c = ((const float4 *)K)[k4 + u + 3];
                    e = ((const float4 *)q)[q4 + u + 3];
                    s += (((a.x * b.x + a.y * b.y) + (a.z * b.z + a.w * b.w)) +
                          ((c.x * e.x + c.y * e.y) + (c.z * e.z + c.w * e.w)));
                }
                if (u + 2 <= (hd >> 2)) {
                    float4 a = ((const float4 *)K)[k4 + u];
                    float4 b = ((const float4 *)q)[q4 + u];
                    float4 c = ((const float4 *)K)[k4 + u + 1];
                    float4 e = ((const float4 *)q)[q4 + u + 1];
                    s += (((a.x * b.x + a.y * b.y) + (a.z * b.z + a.w * b.w)) +
                          ((c.x * e.x + c.y * e.y) + (c.z * e.z + c.w * e.w)));
                }
                d = hd & ~7;
            } else {
                for (; d + 8 <= hd; d += 8)
                    s += (((kp[d] * qh[d] + kp[d + 1] * qh[d + 1]) +
                           (kp[d + 2] * qh[d + 2] + kp[d + 3] * qh[d + 3])) +
                          ((kp[d + 4] * qh[d + 4] + kp[d + 5] * qh[d + 5]) +
                           (kp[d + 6] * qh[d + 6] + kp[d + 7] * qh[d + 7])));
            }
            for (; d < hd; d++)
                s += kp[d] * qh[d];
#endif
            s = gqa_cap(s * scale, cap);
            sc[p] = s;
            lmax = fmaxf(lmax, s);
        }
        float m = gqa_block_reduce(lmax, red, 1);
        float lsum = 0.0f;
        for (int p = tid; p < plen; p += blockDim.x) {
            float e = expf(sc[p] - m);
            sc[p] = e;
            lsum += e;
        }
        float sum = gqa_block_reduce(lsum, red, 0);
        float inv = 1.0f / sum;
        __syncthreads();
#ifdef KUDACC_PORTABLE
        float *oh = out + (size_t)h * hd;
        for (int d = tid; d < hd; d += blockDim.x)
            oh[d] = 0.0f;
        for (int p = 0; p < plen; p++) {
            float w = sc[p] * inv;
            const float *vp = V + ((size_t)p * kv_heads + kvh) * hd;
            for (int d = tid; d < hd; d += blockDim.x)
                oh[d] += w * vp[d];
        }
#else
        int vs = kv_heads * hd;
        int groups = (int)(blockDim.x / hd);
        if (groups >= 2) {
            int chunk = (plen + groups - 1) / groups;
            int g = tid / hd, d = tid - g * hd;
            if (g < groups && d < hd) {
                int p0 = g * chunk;
                if (p0 > plen)
                    p0 = plen;
                int p1 = p0 + chunk;
                if (p1 > plen)
                    p1 = plen;
                float acc = 0.0f;
                int vb = kvh * hd + d + p0 * vs;
                int p = p0;
                if (vs == 512) {
                    for (; p + 8 <= p1; p += 8) {
                        acc = gqa_v8(sc, V, p, vb, 512, acc);
                        vb += 8 * 512;
                    }
                }
                if (vs == 1024) {
                    for (; p + 8 <= p1; p += 8) {
                        acc = gqa_v8(sc, V, p, vb, 1024, acc);
                        vb += 8 * 1024;
                    }
                }
                for (; p + 4 <= p1; p += 4) {
                    acc += ((sc[p] * V[vb] + sc[p + 1] * V[vb + vs]) +
                            (sc[p + 2] * V[vb + 2 * vs] + sc[p + 3] * V[vb + 3 * vs]));
                    vb += 4 * vs;
                }
                for (; p < p1; p++) {
                    acc += sc[p] * V[vb];
                    vb += vs;
                }
                partial[g * hd + d] = acc;
            }
            __syncthreads();
            if (tid < hd) {
                float o = partial[tid];
                for (int gg = 1; gg < groups; gg++)
                    o += partial[gg * hd + tid];
                out[(size_t)h * hd + tid] = o * inv;
            }
            return;
        }
        for (int d = tid; d < hd; d += blockDim.x) {
            float acc = 0.0f;
            int vb = kvh * hd + d;
            int p = 0;
            if (vs == 512) {
                for (; p + 8 <= plen; p += 8) {
                    acc = gqa_v8(sc, V, p, vb, 512, acc);
                    vb += 8 * 512;
                }
            }
            if (vs == 1024) {
                for (; p + 8 <= plen; p += 8) {
                    acc = gqa_v8(sc, V, p, vb, 1024, acc);
                    vb += 8 * 1024;
                }
            }
            for (; p + 4 <= plen; p += 4) {
                acc += ((sc[p] * V[vb] + sc[p + 1] * V[vb + vs]) +
                        (sc[p + 2] * V[vb + 2 * vs] + sc[p + 3] * V[vb + 3 * vs]));
                vb += 4 * vs;
            }
            for (; p < plen; p++) {
                acc += sc[p] * V[vb];
                vb += vs;
            }
            out[(size_t)h * hd + d] = acc * inv;
        }
#endif
        return;
    }
    int h = blockIdx.x * blockDim.x + threadIdx.x;
    if (h >= heads)
        return;
    gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen, scale, cap);
#endif /* KUDACC_PORTABLE */
}

/* T rows in one launch: blockIdx.x is (row * heads + head).  Same shape as the
 * large-hd path (lanes split positions, then hd), with a per-row causal
 * length plen + row. */
__device__ static void gqa_rows_body(const float *q, const float *K,
                                     const float *V, float *out, int heads,
                                     int kv_heads, int hd, int plen,
                                     float scale, float cap)
{
    __shared__ float sc[GQA_MAX_PLEN];
    __shared__ float red[32];
    int row = blockIdx.x / heads, h = blockIdx.x % heads;
    int pr = plen + row;
    if (pr > GQA_MAX_PLEN)
        return;
    int kvh = h * kv_heads / heads;
    const float *qh = q + (size_t)row * heads * hd + (size_t)h * hd;
    float *op = out + (size_t)row * heads * hd + (size_t)h * hd;
    int tid = threadIdx.x;
    float lmax = -INFINITY;
    for (int p = tid; p < pr; p += blockDim.x) {
        const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
        float s = 0.0f;
#ifdef KUDACC_PORTABLE
        for (int d = 0; d < hd; d++)
            s += kp[d] * qh[d];
#else
        int d = 0;
        for (; d + 8 <= hd; d += 8)
            s += (((kp[d] * qh[d] + kp[d + 1] * qh[d + 1]) +
                   (kp[d + 2] * qh[d + 2] + kp[d + 3] * qh[d + 3])) +
                  ((kp[d + 4] * qh[d + 4] + kp[d + 5] * qh[d + 5]) +
                   (kp[d + 6] * qh[d + 6] + kp[d + 7] * qh[d + 7])));
        for (; d < hd; d++)
            s += kp[d] * qh[d];
#endif
        s = gqa_cap(s * scale, cap);
        sc[p] = s;
        lmax = fmaxf(lmax, s);
    }
    float m = gqa_block_reduce(lmax, red, 1);
    float lsum = 0.0f;
    for (int p = tid; p < pr; p += blockDim.x) {
        float e = expf(sc[p] - m);
        sc[p] = e;
        lsum += e;
    }
    float sum = gqa_block_reduce(lsum, red, 0);
    float inv = 1.0f / sum;
    __syncthreads();
#ifdef KUDACC_PORTABLE
    for (int d = tid; d < hd; d += blockDim.x)
        op[d] = 0.0f;
    for (int p = 0; p < pr; p++) {
        float w = sc[p] * inv;
        const float *vp = V + ((size_t)p * kv_heads + kvh) * hd;
        for (int d = tid; d < hd; d += blockDim.x)
            op[d] += w * vp[d];
    }
#else
    int vs = kv_heads * hd;
    for (int d = tid; d < hd; d += blockDim.x) {
        float acc = 0.0f;
        int vb = kvh * hd + d;
        int p = 0;
        for (; p + 4 <= pr; p += 4) {
            acc += ((sc[p] * V[vb] + sc[p + 1] * V[vb + vs]) +
                    (sc[p + 2] * V[vb + 2 * vs] + sc[p + 3] * V[vb + 3 * vs]));
            vb += 4 * vs;
        }
        for (; p < pr; p++) {
            acc += sc[p] * V[vb];
            vb += vs;
        }
        op[d] = acc * inv;
    }
#endif
}
#endif

#ifndef KUDACC_QC
// v3d_grid_stride
// q8b_rows_per_group 1 heads
__global__ void attention_decode_gqa(const float *q, const float *K,
                                     const float *V, float *out, int heads,
                                     int kv_heads, int hd, int plen,
                                     int maxpos, float scale)
{
    (void)maxpos;
    gqa_body(q, K, V, out, heads, kv_heads, hd, plen, scale, 0.0f);
}

/* T rows, one launch: gridDim.x == T * heads.  plen is the causal length of
 * row 0; row r attends to plen + r positions. */
__global__ void attention_decode_gqa_rows(const float *q, const float *K,
                                          const float *V, float *out, int heads,
                                          int kv_heads, int hd, int plen,
                                          int maxpos, float scale)
{
    (void)maxpos;
    gqa_rows_body(q, K, V, out, heads, kv_heads, hd, plen, scale, 0.0f);
}
#endif /* !KUDACC_QC */

#ifdef KUDACC_QC
/* Workgroup-cooperative GQA attention (attention_decode_gqa.comp): one
 * 64-thread workgroup per head, lanes split positions for the scores and
 * hd for the output; two-level shared reductions (8 groups of 8) and the
 * 8-wide unrolled dot / 4-wide V accumulation keep every serial chain
 * short.  The per-lane FP op order matches the .comp exactly (acc / sum,
 * not acc * (1/sum)), so greedy ids stay bit-identical. */
// q8b_rows_per_group 1 heads
__global__ void __launch_bounds__(64) attention_decode_gqa(const float *q, const float *K,
                                     const float *V, float *out, int heads,
                                     int kv_heads, int hd, int plen,
                                     int maxpos, float scale)
{
    __shared__ float scores[2048];
    __shared__ float red[64];
    __shared__ float red2[8];
    __shared__ float qc[64];
    (void)maxpos;
    uint32_t h = blockIdx.x;
    if (h >= (uint32_t)heads)
        return;
    uint32_t lane = threadIdx.x;
    uint32_t n = (uint32_t)heads, kv = (uint32_t)kv_heads, d64 = (uint32_t)hd;
    uint32_t pr = (uint32_t)plen;
    uint32_t kvh = h * kv / n;
    uint32_t qb = h * d64;
    if (pr > 2048u) {
        /* scalar fallback: thread 0 recomputes the scores three times */
        if (lane != 0u)
            return;
        float m = -3.402823466e38f;
        for (uint32_t pos = 0u; pos < pr; pos++) {
            uint32_t kb = (pos * kv + kvh) * d64;
            float s = 0.0f;
            for (uint32_t d = 0u; d < d64; d++)
                s += K[kb + d] * q[qb + d];
            s = s * scale;
            m = fmaxf(m, s);
        }
        for (uint32_t d = 0u; d < d64; d++)
            out[h * d64 + d] = 0.0f;
        float sum = 0.0f;
        for (uint32_t pos = 0u; pos < pr; pos++) {
            uint32_t kb = (pos * kv + kvh) * d64;
            float s = 0.0f;
            for (uint32_t d = 0u; d < d64; d++)
                s += K[kb + d] * q[qb + d];
            float e = expf(s * scale - m);
            sum += e;
            uint32_t vb = (pos * kv + kvh) * d64;
            for (uint32_t d = 0u; d < d64; d++)
                out[h * d64 + d] += e * V[vb + d];
        }
        for (uint32_t d = 0u; d < d64; d++)
            out[h * d64 + d] /= sum;
        return;
    }
    if (d64 == 64u) {
        qc[lane] = q[qb + lane];
        __syncthreads();
    }
    float local_max = -3.402823466e38f;
    if (d64 == 64u) {
        for (uint32_t pos = lane; pos < pr; pos += 64u) {
            uint32_t kb = (pos * kv + kvh) * 64u;
            float s = 0.0f;
            uint32_t d = 0u;
            for (; d + 8u <= 64u; d += 8u)
                s += (((K[kb + d] * qc[d] + K[kb + d + 1u] * qc[d + 1u]) + (K[kb + d + 2u] * qc[d + 2u] + K[kb + d + 3u] * qc[d + 3u])) + ((K[kb + d + 4u] * qc[d + 4u] + K[kb + d + 5u] * qc[d + 5u]) + (K[kb + d + 6u] * qc[d + 6u] + K[kb + d + 7u] * qc[d + 7u])));
            for (; d < 64u; d++)
                s += K[kb + d] * qc[d];
            s *= scale;
            scores[pos] = s;
            local_max = fmaxf(local_max, s);
        }
    } else {
        for (uint32_t pos = lane; pos < pr; pos += 64u) {
            uint32_t kb = (pos * kv + kvh) * d64;
            float s = 0.0f;
            uint32_t d = 0u;
            for (; d + 8u <= d64; d += 8u)
                s += (((K[kb + d] * q[qb + d] + K[kb + d + 1u] * q[qb + d + 1u]) + (K[kb + d + 2u] * q[qb + d + 2u] + K[kb + d + 3u] * q[qb + d + 3u])) + ((K[kb + d + 4u] * q[qb + d + 4u] + K[kb + d + 5u] * q[qb + d + 5u]) + (K[kb + d + 6u] * q[qb + d + 6u] + K[kb + d + 7u] * q[qb + d + 7u])));
            for (; d < d64; d++)
                s += K[kb + d] * q[qb + d];
            s *= scale;
            scores[pos] = s;
            local_max = fmaxf(local_max, s);
        }
    }
    red[lane] = local_max;
    __syncthreads();
    if (lane < 8u) {
        uint32_t b = lane * 8u;
        red2[lane] = fmaxf(fmaxf(fmaxf(red[b], red[b + 1u]), fmaxf(red[b + 2u], red[b + 3u])), fmaxf(fmaxf(red[b + 4u], red[b + 5u]), fmaxf(red[b + 6u], red[b + 7u])));
    }
    __syncthreads();
    float m = fmaxf(fmaxf(fmaxf(red2[0], red2[1]), fmaxf(red2[2], red2[3])), fmaxf(fmaxf(red2[4], red2[5]), fmaxf(red2[6], red2[7])));
    float local_sum = 0.0f;
    for (uint32_t pos = lane; pos < pr; pos += 64u) {
        float e = expf(scores[pos] - m);
        scores[pos] = e;
        local_sum += e;
    }
    red[lane] = local_sum;
    __syncthreads();
    if (lane < 8u) {
        uint32_t b = lane * 8u;
        red2[lane] = (((red[b] + red[b + 1u]) + (red[b + 2u] + red[b + 3u])) + ((red[b + 4u] + red[b + 5u]) + (red[b + 6u] + red[b + 7u])));
    }
    __syncthreads();
    float sum = (((red2[0] + red2[1]) + (red2[2] + red2[3])) + ((red2[4] + red2[5]) + (red2[6] + red2[7])));
    uint32_t vs = kv * d64;
    for (uint32_t d = lane; d < d64; d += 64u) {
        float acc = 0.0f;
        uint32_t vb = kvh * d64 + d;
        uint32_t pos = 0u;
        for (; pos + 4u <= pr; pos += 4u) {
            acc += ((scores[pos] * V[vb] + scores[pos + 1u] * V[vb + vs]) + (scores[pos + 2u] * V[vb + 2u * vs] + scores[pos + 3u] * V[vb + 3u * vs]));
            vb += 4u * vs;
        }
        for (; pos < pr; pos++) {
            acc += scores[pos] * V[vb];
            vb += vs;
        }
        out[h * d64 + d] = acc / sum;
    }
}

/* T rows, one launch (attention_decode_gqa_rows.comp): blockIdx.x is
 * (row * heads + head); row t attends to the first plen + t positions.
 * Same cooperative shape as attention_decode_gqa minus the hd==64 q cache
 * and the >2048 scalar fallback (the caller keeps every row in range). */
// q8b_rows_per_group 1 heads
__global__ void __launch_bounds__(64) attention_decode_gqa_rows(const float *q, const float *K,
                                          const float *V, float *out, int heads,
                                          int kv_heads, int hd, int plen,
                                          int maxpos, float scale)
{
    __shared__ float scores[2048];
    __shared__ float red[64];
    __shared__ float red2[8];
    (void)maxpos;
    uint32_t g = blockIdx.x;
    uint32_t n = (uint32_t)heads, kv = (uint32_t)kv_heads, d64 = (uint32_t)hd;
    uint32_t t = g / n;
    uint32_t h = g - t * n;
    uint32_t pr = (uint32_t)plen + t;
    uint32_t lane = threadIdx.x;
    uint32_t kvh = h * kv / n;
    uint32_t qb = g * d64;
    float local_max = -3.402823466e38f;
    for (uint32_t pos = lane; pos < pr; pos += 64u) {
        uint32_t kb = (pos * kv + kvh) * d64;
        float s = 0.0f;
        uint32_t d = 0u;
        for (; d + 8u <= d64; d += 8u)
            s += (((K[kb + d] * q[qb + d] + K[kb + d + 1u] * q[qb + d + 1u]) + (K[kb + d + 2u] * q[qb + d + 2u] + K[kb + d + 3u] * q[qb + d + 3u])) + ((K[kb + d + 4u] * q[qb + d + 4u] + K[kb + d + 5u] * q[qb + d + 5u]) + (K[kb + d + 6u] * q[qb + d + 6u] + K[kb + d + 7u] * q[qb + d + 7u])));
        for (; d < d64; d++)
            s += K[kb + d] * q[qb + d];
        s *= scale;
        scores[pos] = s;
        local_max = fmaxf(local_max, s);
    }
    red[lane] = local_max;
    __syncthreads();
    if (lane < 8u) {
        uint32_t b = lane * 8u;
        red2[lane] = fmaxf(fmaxf(fmaxf(red[b], red[b + 1u]), fmaxf(red[b + 2u], red[b + 3u])), fmaxf(fmaxf(red[b + 4u], red[b + 5u]), fmaxf(red[b + 6u], red[b + 7u])));
    }
    __syncthreads();
    float m = fmaxf(fmaxf(fmaxf(red2[0], red2[1]), fmaxf(red2[2], red2[3])), fmaxf(fmaxf(red2[4], red2[5]), fmaxf(red2[6], red2[7])));
    float local_sum = 0.0f;
    for (uint32_t pos = lane; pos < pr; pos += 64u) {
        float e = expf(scores[pos] - m);
        scores[pos] = e;
        local_sum += e;
    }
    red[lane] = local_sum;
    __syncthreads();
    if (lane < 8u) {
        uint32_t b = lane * 8u;
        red2[lane] = (((red[b] + red[b + 1u]) + (red[b + 2u] + red[b + 3u])) + ((red[b + 4u] + red[b + 5u]) + (red[b + 6u] + red[b + 7u])));
    }
    __syncthreads();
    float sum = (((red2[0] + red2[1]) + (red2[2] + red2[3])) + ((red2[4] + red2[5]) + (red2[6] + red2[7])));
    uint32_t vs = kv * d64;
    for (uint32_t d = lane; d < d64; d += 64u) {
        float acc = 0.0f;
        uint32_t vb = kvh * d64 + d;
        uint32_t pos = 0u;
        for (; pos + 4u <= pr; pos += 4u) {
            acc += ((scores[pos] * V[vb] + scores[pos + 1u] * V[vb + vs]) + (scores[pos + 2u] * V[vb + 2u * vs] + scores[pos + 3u] * V[vb + 3u * vs]));
            vb += 4u * vs;
        }
        for (; pos < pr; pos++) {
            acc += scores[pos] * V[vb];
            vb += vs;
        }
        out[g * d64 + d] = acc / sum;
    }
}
#endif /* KUDACC_QC */

/* Block-per-head online softmax: warps split the positions, one pass over
 * K/V, partial (m, l, acc) merged through shared memory.  4.6 KB of smem
 * (the three-pass path above needs 9 KB, and the carve-out squeezes L1).
 * Launch gridDim.x == heads, blockDim.x a multiple of 32; hd <= 128, %4 == 0. */
#ifndef KUDA_SIM
__device__ __forceinline__ float gqa2_wsum(float v)
{
    for (int o = 16; o; o >>= 1)
        v += __shfl_xor_sync(0xffffffffu, v, o);
    return v;
}

#if defined(KUDACC_AMDGPU)
__device__ __forceinline__ float gqa2_exp(float x)
{
    return __builtin_amdgcn_exp2f(x * 1.4426950408889634f);
}
#else
__device__ __forceinline__ float gqa2_exp(float x) { return expf(x); }
#endif

__device__ static void gqa2_body(const float *q, const float *K,
                                 const float *V, float *out, int heads,
                                 int kv_heads, int hd, int plen,
                                 float scale, float cap)
{
    __shared__ __align__(16) float qh[GQA_MAX_HD];
    __shared__ float pm[8], pl[8];
    __shared__ float pa[8][GQA_MAX_HD];
    int h = blockIdx.x;
    if (h >= heads)
        return;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    if (hd > 128 || (hd & 3) != 0) {
        if (tid == 0)
            gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen,
                            scale, cap);
        return;
    }
    int nd = hd >> 2;
    for (int d = tid; d < hd; d += blockDim.x)
        qh[d] = q[h * hd + d];
    __syncthreads();
    const float4 *qh4 = (const float4 *)qh;
    float4 q0 = qh4[lane < nd ? lane : 0];
    float m = -INFINITY, l = 0.0f;
    float a0x = 0, a0y = 0, a0z = 0, a0w = 0;
    for (int p = wid; p < plen; p += nwarp) {
        const float4 *kp = (const float4 *)(K + ((size_t)p * kv_heads + kvh) * hd);
        float4 k0 = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
        float s = k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w;
        s = gqa_cap(gqa2_wsum(s) * scale, cap);
        float mn = fmaxf(m, s);
        float r = gqa2_exp(m - mn), e = gqa2_exp(s - mn);
        l = l * r + e;
        const float4 *vp = (const float4 *)(V + ((size_t)p * kv_heads + kvh) * hd);
        float4 v0 = lane < nd ? vp[lane] : make_float4(0, 0, 0, 0);
        a0x = a0x * r + e * v0.x; a0y = a0y * r + e * v0.y;
        a0z = a0z * r + e * v0.z; a0w = a0w * r + e * v0.w;
        m = mn;
    }
    if (lane == 0) {
        pm[wid] = m;
        pl[wid] = l;
    }
    if (lane < nd) {
        pa[wid][lane * 4 + 0] = a0x;
        pa[wid][lane * 4 + 1] = a0y;
        pa[wid][lane * 4 + 2] = a0z;
        pa[wid][lane * 4 + 3] = a0w;
    }
    __syncthreads();
    if (tid < hd) {
        float M = pm[0];
        for (int w = 1; w < nwarp; w++)
            M = fmaxf(M, pm[w]);
        float acc = 0.0f, L = 0.0f;
        for (int w = 0; w < nwarp; w++) {
            float r = gqa2_exp(pm[w] - M);
            acc += r * pa[w][tid];
            L += r * pl[w];
        }
        out[h * hd + tid] = acc / L;
    }
}
#endif

#if !defined(KUDACC_QC) && !defined(KUDA_SIM) && !defined(KUDACC_PORTABLE)
#define GQA2_WIDE_RUN(CH) do { \
    for (int d = tid; d < hd; d += blockDim.x) \
        qh[d] = q[h * hd + d]; \
    __syncthreads(); \
    const float4 *qh4 = (const float4 *)qh; \
    float4 qv[CH], a[CH]; \
    _Pragma("unroll") \
    for (int c = 0; c < CH; c++) { \
        qv[c] = qh4[lane + c * 32]; \
        a[c] = make_float4(0.0f, 0.0f, 0.0f, 0.0f); \
    } \
    float m = -INFINITY, l = 0.0f; \
    size_t row = (size_t)kv_heads * hd; \
    const float *Kh = K + (size_t)kvh * hd; \
    const float *Vh = V + (size_t)kvh * hd; \
    for (int p = wid; p < plen; p += nwarp) { \
        const float4 *kp = (const float4 *)(Kh + (size_t)p * row); \
        float s = 0.0f; \
        _Pragma("unroll") \
        for (int c = 0; c < CH; c++) { \
            float4 k = kp[lane + c * 32], qq = qv[c]; \
            s += k.x * qq.x + k.y * qq.y + k.z * qq.z + k.w * qq.w; \
        } \
        s = gqa_cap(gqa2_wsum(s) * scale, cap); \
        float mn = fmaxf(m, s); \
        float r = expf(m - mn), e = expf(s - mn); \
        l = l * r + e; \
        const float4 *vp = (const float4 *)(Vh + (size_t)p * row); \
        _Pragma("unroll") \
        for (int c = 0; c < CH; c++) { \
            float4 v = vp[lane + c * 32]; \
            a[c].x = a[c].x * r + e * v.x; \
            a[c].y = a[c].y * r + e * v.y; \
            a[c].z = a[c].z * r + e * v.z; \
            a[c].w = a[c].w * r + e * v.w; \
        } \
        m = mn; \
    } \
    if (lane == 0) { pm[wid] = m; pl[wid] = l; } \
    _Pragma("unroll") \
    for (int c = 0; c < CH; c++) { \
        int d = (lane + c * 32) * 4; \
        pa[wid][d + 0] = a[c].x; \
        pa[wid][d + 1] = a[c].y; \
        pa[wid][d + 2] = a[c].z; \
        pa[wid][d + 3] = a[c].w; \
    } \
    __syncthreads(); \
    if (tid < hd) { \
        float M = pm[0]; \
        for (int w = 1; w < nwarp; w++) M = fmaxf(M, pm[w]); \
        float acc = 0.0f, L = 0.0f; \
        for (int w = 0; w < nwarp; w++) { \
            float r = expf(pm[w] - M); \
            acc += r * pa[w][tid]; \
            L += r * pl[w]; \
        } \
        out[h * hd + tid] = acc / L; \
    } \
} while (0)

__global__ void attention_decode_gqa2w(const float *q, const float *K,
                                       const float *V, float *out, int heads,
                                       int kv_heads, int hd, int plen,
                                       int maxpos, float scale)
{
    (void)maxpos;
    __shared__ __align__(16) float qh[GQA_MAX_HD];
    __shared__ float pm[16], pl[16];
    __shared__ float pa[16][GQA_MAX_HD];
    int h = blockIdx.x;
    if (h >= heads)
        return;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    float cap = 0.0f;
    if (hd == 256) {
        GQA2_WIDE_RUN(2);
    } else if (hd == 512) {
        GQA2_WIDE_RUN(4);
    } else if (tid == 0) {
        gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen,
                        scale, cap);
    }
}
#endif

#ifndef KUDA_SIM
/* Block-per-head online softmax tuned for hd<=128: up to 16 warps per block
 * and two positions per warp iteration, so the two K/V loads and their dot
 * reductions overlap and one rescale consumes both scores. */
__global__ void attention_decode_gqa2_h16(const float *q, const float *K,
                                          const float *V, float *out,
                                          int heads, int kv_heads, int hd,
                                          int plen, int maxpos, float scale)
{
    (void)maxpos;
    __shared__ __align__(16) float qh[128];
    __shared__ float pm[16], pl[16];
    __shared__ float pa[16][128];
    int h = blockIdx.x;
    if (h >= heads)
        return;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    int nd = hd >> 2;
    for (int d = tid; d < hd; d += blockDim.x)
        qh[d] = q[h * hd + d];
    __syncthreads();
    const float4 *qh4 = (const float4 *)qh;
    float4 q0 = qh4[lane < nd ? lane : 0];
    float m = -INFINITY, l = 0.0f;
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    size_t row = (size_t)kv_heads * hd;
    const float *Kh = K + (size_t)kvh * hd;
    const float *Vh = V + (size_t)kvh * hd;
    for (int p = wid; p < plen; p += 2 * nwarp) {
        int p2 = p + nwarp;
        int has2 = p2 < plen;
        const float4 *kp = (const float4 *)(Kh + (size_t)p * row);
        const float4 *vp = (const float4 *)(Vh + (size_t)p * row);
        float4 kA = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
        float4 vA = lane < nd ? vp[lane] : make_float4(0, 0, 0, 0);
        float4 kB = make_float4(0, 0, 0, 0), vB = make_float4(0, 0, 0, 0);
        if (has2) {
            const float4 *kp2 = (const float4 *)(Kh + (size_t)p2 * row);
            const float4 *vp2 = (const float4 *)(Vh + (size_t)p2 * row);
            kB = lane < nd ? kp2[lane] : make_float4(0, 0, 0, 0);
            vB = lane < nd ? vp2[lane] : make_float4(0, 0, 0, 0);
        }
        float sA = kA.x * q0.x + kA.y * q0.y + kA.z * q0.z + kA.w * q0.w;
        float sB = kB.x * q0.x + kB.y * q0.y + kB.z * q0.z + kB.w * q0.w;
        sA = gqa2_wsum(sA) * scale;
        sB = gqa2_wsum(sB) * scale;
        if (!has2)
            sB = -INFINITY;
        float mn = fmaxf(fmaxf(m, sA), sB);
        float r = gqa2_exp(m - mn);
        float eA = gqa2_exp(sA - mn);
        float eB = has2 ? gqa2_exp(sB - mn) : 0.0f;
        l = l * r + eA + eB;
        a0 = a0 * r + eA * vA.x + eB * vB.x;
        a1 = a1 * r + eA * vA.y + eB * vB.y;
        a2 = a2 * r + eA * vA.z + eB * vB.z;
        a3 = a3 * r + eA * vA.w + eB * vB.w;
        m = mn;
    }
    if (lane == 0) {
        pm[wid] = m;
        pl[wid] = l;
    }
    if (lane < nd) {
        pa[wid][lane * 4 + 0] = a0;
        pa[wid][lane * 4 + 1] = a1;
        pa[wid][lane * 4 + 2] = a2;
        pa[wid][lane * 4 + 3] = a3;
    }
    __syncthreads();
    if (tid < hd) {
        float M = pm[0];
        for (int w = 1; w < nwarp; w++)
            M = fmaxf(M, pm[w]);
        float acc = 0.0f, L = 0.0f;
        for (int w = 0; w < nwarp; w++) {
            float r = gqa2_exp(pm[w] - M);
            acc += r * pa[w][tid];
            L += r * pl[w];
        }
        out[h * hd + tid] = acc / L;
    }
}

/* hd<=128 online-softmax attention with optional fp16 KV cache (kv_half). */
#if defined(KUDACC_AMDGPU)
__device__ static inline float4 gqa2h_ld4(const float *P, size_t kvo,
                                          size_t ro, int lane, int nd, int kh)
{
    if (lane >= nd)
        return make_float4(0, 0, 0, 0);
    if (kh) {
        const __half *hp = (const __half *)P + kvo + ro + (size_t)lane * 4;
        float2 a = __half22float2(*(const __half2 *)hp);
        float2 b = __half22float2(*(const __half2 *)(hp + 2));
        return make_float4(a.x, a.y, b.x, b.y);
    }
    return ((const float4 *)(P + kvo + ro))[lane];
}
#endif

__global__ void attention_decode_gqa2_h16_h(const float *q, const float *K,
                                            const float *V, float *out,
                                            int heads, int kv_heads, int hd,
                                            int plen, int maxpos, float scale,
                                            int kv_half)
{
    (void)maxpos;
    __shared__ __align__(16) float qh[128];
    __shared__ float pm[16], pl[16];
    __shared__ float pa[16][128];
    int h = blockIdx.x;
    if (h >= heads)
        return;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    int nd = hd >> 2;
    for (int d = tid; d < hd; d += blockDim.x)
        qh[d] = q[h * hd + d];
    __syncthreads();
    const float4 *qh4 = (const float4 *)qh;
    float4 q0 = qh4[lane < nd ? lane : 0];
    float m = -INFINITY, l = 0.0f;
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    size_t row = (size_t)kv_heads * hd;
    size_t kvo = (size_t)kvh * hd;
    for (int p = wid; p < plen; p += 2 * nwarp) {
        int p2 = p + nwarp;
        int has2 = p2 < plen;
#if defined(KUDACC_AMDGPU)
        float4 kA = gqa2h_ld4(K, kvo, (size_t)p * row, lane, nd, kv_half);
        float4 vA = gqa2h_ld4(V, kvo, (size_t)p * row, lane, nd, kv_half);
        float4 kB = make_float4(0, 0, 0, 0), vB = make_float4(0, 0, 0, 0);
        if (has2) {
            kB = gqa2h_ld4(K, kvo, (size_t)p2 * row, lane, nd, kv_half);
            vB = gqa2h_ld4(V, kvo, (size_t)p2 * row, lane, nd, kv_half);
        }
#else
        const float4 *kp = (const float4 *)(K + kvo + (size_t)p * row);
        const float4 *vp = (const float4 *)(V + kvo + (size_t)p * row);
        float4 kA = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
        float4 vA = lane < nd ? vp[lane] : make_float4(0, 0, 0, 0);
        float4 kB = make_float4(0, 0, 0, 0), vB = make_float4(0, 0, 0, 0);
        if (has2) {
            const float4 *kp2 = (const float4 *)(K + kvo + (size_t)p2 * row);
            const float4 *vp2 = (const float4 *)(V + kvo + (size_t)p2 * row);
            kB = lane < nd ? kp2[lane] : make_float4(0, 0, 0, 0);
            vB = lane < nd ? vp2[lane] : make_float4(0, 0, 0, 0);
        }
#endif
        float sA = kA.x * q0.x + kA.y * q0.y + kA.z * q0.z + kA.w * q0.w;
        float sB = kB.x * q0.x + kB.y * q0.y + kB.z * q0.z + kB.w * q0.w;
        sA = gqa2_wsum(sA) * scale;
        sB = gqa2_wsum(sB) * scale;
        if (!has2)
            sB = -INFINITY;
        float mn = fmaxf(fmaxf(m, sA), sB);
        float r = gqa2_exp(m - mn);
        float eA = gqa2_exp(sA - mn);
        float eB = has2 ? gqa2_exp(sB - mn) : 0.0f;
        l = l * r + eA + eB;
        a0 = a0 * r + eA * vA.x + eB * vB.x;
        a1 = a1 * r + eA * vA.y + eB * vB.y;
        a2 = a2 * r + eA * vA.z + eB * vB.z;
        a3 = a3 * r + eA * vA.w + eB * vB.w;
        m = mn;
    }
    if (lane == 0) {
        pm[wid] = m;
        pl[wid] = l;
    }
    if (lane < nd) {
        pa[wid][lane * 4 + 0] = a0;
        pa[wid][lane * 4 + 1] = a1;
        pa[wid][lane * 4 + 2] = a2;
        pa[wid][lane * 4 + 3] = a3;
    }
    __syncthreads();
    if (tid < hd) {
        float M = pm[0];
        for (int w = 1; w < nwarp; w++)
            M = fmaxf(M, pm[w]);
        float acc = 0.0f, L = 0.0f;
        for (int w = 0; w < nwarp; w++) {
            float r = gqa2_exp(pm[w] - M);
            acc += r * pa[w][tid];
            L += r * pl[w];
        }
        out[h * hd + tid] = acc / L;
    }
}

/* 4-position-per-iteration hd<=128 attention with optional fp16 KV. */
__global__ void attention_decode_gqa2_h16_h4(const float *q, const float *K,
                                             const float *V, float *out,
                                             int heads, int kv_heads, int hd,
                                             int plen, int maxpos, float scale,
                                             int kv_half)
{
    (void)maxpos;
    __shared__ __align__(16) float qh[128];
    __shared__ float pm[32], pl[32];
    __shared__ float pa[32][128];
    int h = blockIdx.x;
    if (h >= heads)
        return;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    int nd = hd >> 2;
    for (int d = tid; d < hd; d += blockDim.x)
        qh[d] = q[h * hd + d];
    __syncthreads();
    const float4 *qh4 = (const float4 *)qh;
    float4 q0 = qh4[lane < nd ? lane : 0];
    float m = -INFINITY, l = 0.0f;
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    size_t row = (size_t)kv_heads * hd;
    size_t kvo = (size_t)kvh * hd;
    for (int p = wid; p < plen; p += 4 * nwarp) {
        int p1 = p + nwarp, p2 = p + 2 * nwarp, p3 = p + 3 * nwarp;
        int h1 = p1 < plen, h2 = p2 < plen, h3 = p3 < plen;
#if defined(KUDACC_AMDGPU)
        float4 k0 = gqa2h_ld4(K, kvo, (size_t)p * row, lane, nd, kv_half);
        float4 v0 = gqa2h_ld4(V, kvo, (size_t)p * row, lane, nd, kv_half);
        float4 k1 = make_float4(0, 0, 0, 0), v1 = k1, k2 = k1, v2 = k1,
               k3 = k1, v3 = k1;
        if (h1) {
            k1 = gqa2h_ld4(K, kvo, (size_t)p1 * row, lane, nd, kv_half);
            v1 = gqa2h_ld4(V, kvo, (size_t)p1 * row, lane, nd, kv_half);
        }
        if (h2) {
            k2 = gqa2h_ld4(K, kvo, (size_t)p2 * row, lane, nd, kv_half);
            v2 = gqa2h_ld4(V, kvo, (size_t)p2 * row, lane, nd, kv_half);
        }
        if (h3) {
            k3 = gqa2h_ld4(K, kvo, (size_t)p3 * row, lane, nd, kv_half);
            v3 = gqa2h_ld4(V, kvo, (size_t)p3 * row, lane, nd, kv_half);
        }
#else
        const float4 *kp0 = (const float4 *)(K + kvo + (size_t)p * row);
        const float4 *vp0 = (const float4 *)(V + kvo + (size_t)p * row);
        float4 k0 = lane < nd ? kp0[lane] : make_float4(0, 0, 0, 0);
        float4 v0 = lane < nd ? vp0[lane] : make_float4(0, 0, 0, 0);
        float4 k1 = k0, v1 = v0, k2 = k0, v2 = v0, k3 = k0, v3 = v0;
        if (h1) {
            const float4 *kp = (const float4 *)(K + kvo + (size_t)p1 * row);
            const float4 *vp = (const float4 *)(V + kvo + (size_t)p1 * row);
            k1 = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
            v1 = lane < nd ? vp[lane] : make_float4(0, 0, 0, 0);
        }
        if (h2) {
            const float4 *kp = (const float4 *)(K + kvo + (size_t)p2 * row);
            const float4 *vp = (const float4 *)(V + kvo + (size_t)p2 * row);
            k2 = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
            v2 = lane < nd ? vp[lane] : make_float4(0, 0, 0, 0);
        }
        if (h3) {
            const float4 *kp = (const float4 *)(K + kvo + (size_t)p3 * row);
            const float4 *vp = (const float4 *)(V + kvo + (size_t)p3 * row);
            k3 = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
            v3 = lane < nd ? vp[lane] : make_float4(0, 0, 0, 0);
        }
#endif
        float s0 = gqa2_wsum(k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w) * scale;
        float s1 = gqa2_wsum(k1.x * q0.x + k1.y * q0.y + k1.z * q0.z + k1.w * q0.w) * scale;
        float s2 = gqa2_wsum(k2.x * q0.x + k2.y * q0.y + k2.z * q0.z + k2.w * q0.w) * scale;
        float s3 = gqa2_wsum(k3.x * q0.x + k3.y * q0.y + k3.z * q0.z + k3.w * q0.w) * scale;
        if (!h1) s1 = -INFINITY;
        if (!h2) s2 = -INFINITY;
        if (!h3) s3 = -INFINITY;
        float mn = fmaxf(fmaxf(fmaxf(m, s0), fmaxf(s1, s2)), s3);
        float r = gqa2_exp(m - mn);
        float e0 = gqa2_exp(s0 - mn);
        float e1 = h1 ? gqa2_exp(s1 - mn) : 0.0f;
        float e2 = h2 ? gqa2_exp(s2 - mn) : 0.0f;
        float e3 = h3 ? gqa2_exp(s3 - mn) : 0.0f;
        l = l * r + e0 + e1 + e2 + e3;
        a0 = a0 * r + e0 * v0.x + e1 * v1.x + e2 * v2.x + e3 * v3.x;
        a1 = a1 * r + e0 * v0.y + e1 * v1.y + e2 * v2.y + e3 * v3.y;
        a2 = a2 * r + e0 * v0.z + e1 * v1.z + e2 * v2.z + e3 * v3.z;
        a3 = a3 * r + e0 * v0.w + e1 * v1.w + e2 * v2.w + e3 * v3.w;
        m = mn;
    }
    if (lane == 0) {
        pm[wid] = m;
        pl[wid] = l;
    }
    if (lane < nd) {
        pa[wid][lane * 4 + 0] = a0;
        pa[wid][lane * 4 + 1] = a1;
        pa[wid][lane * 4 + 2] = a2;
        pa[wid][lane * 4 + 3] = a3;
    }
    __syncthreads();
    if (tid < hd) {
        float M = pm[0];
        for (int w = 1; w < nwarp; w++)
            M = fmaxf(M, pm[w]);
        float acc = 0.0f, L = 0.0f;
        for (int w = 0; w < nwarp; w++) {
            float r = gqa2_exp(pm[w] - M);
            acc += r * pa[w][tid];
            L += r * pl[w];
        }
        out[h * hd + tid] = acc / L;
    }
}

#ifdef KUDACC_AMDGPU
typedef _Float16 gq_v2h __attribute__((ext_vector_type(2)));
static inline __device__ float gq_fdot(float acc, gq_v2h a, gq_v2h b)
{
    return __builtin_amdgcn_fdot2(a, b, acc, false);
}
#endif
__global__ void attention_decode_gqa2_h16_h4_d2(const float *q, const float *K,
                                             const float *V, float *out,
                                             int heads, int kv_heads, int hd,
                                             int plen, int maxpos, float scale,
                                             int kv_half)
{
    (void)maxpos;
    __shared__ __align__(16) float qh[128];
    __shared__ float pm[32], pl[32];
    __shared__ float pa[32][128];
    int h = blockIdx.x;
    if (h >= heads)
        return;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = blockDim.x >> 5;
    int kvh = h * kv_heads / heads;
    int nd = hd >> 2;
    for (int d = tid; d < hd; d += blockDim.x)
        qh[d] = q[h * hd + d];
    __syncthreads();
    const float4 *qh4 = (const float4 *)qh;
    float4 q0 = qh4[lane < nd ? lane : 0];
    gq_v2h q01, q23;
    q01.x = (_Float16)q0.x; q01.y = (_Float16)q0.y;
    q23.x = (_Float16)q0.z; q23.y = (_Float16)q0.w;
    float m = -INFINITY, l = 0.0f;
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    size_t row = (size_t)kv_heads * hd;
    size_t kvo = (size_t)kvh * hd;
    for (int p = wid; p < plen; p += 4 * nwarp) {
        int p1 = p + nwarp, p2 = p + 2 * nwarp, p3 = p + 3 * nwarp;
        int h1 = p1 < plen, h2 = p2 < plen, h3 = p3 < plen;
        const __half *Kh = (const __half *)K;
        const size_t hbase = kvo + (size_t)lane * 4;
        gq_v2h zz; zz.x = zz.y = (_Float16)0;
        gq_v2h k01 = zz, k23 = zz, k11 = zz, k13 = zz,
              k21 = zz, k23b = zz, k31 = zz, k33 = zz;
#define GQLD(D0, D1, PP) do { \
            uint2 _u = *(const uint2 *)(Kh + hbase + (size_t)(PP) * row); \
            __builtin_memcpy(&(D0), &_u.x, 4); \
            __builtin_memcpy(&(D1), &_u.y, 4); \
        } while (0)
        GQLD(k01, k23, p);
        float4 v0 = gqa2h_ld4(V, kvo, (size_t)p * row, lane, nd, kv_half);
        float4 v1 = make_float4(0, 0, 0, 0), v2 = v1, v3 = v1;
        if (h1) {
            GQLD(k11, k13, p1);
            v1 = gqa2h_ld4(V, kvo, (size_t)p1 * row, lane, nd, kv_half);
        }
        if (h2) {
            GQLD(k21, k23b, p2);
            v2 = gqa2h_ld4(V, kvo, (size_t)p2 * row, lane, nd, kv_half);
        }
        if (h3) {
            GQLD(k31, k33, p3);
            v3 = gqa2h_ld4(V, kvo, (size_t)p3 * row, lane, nd, kv_half);
        }
#undef GQLD
        float s0 = gqa2_wsum(gq_fdot(gq_fdot(0.0f, k01, q01), k23, q23)) * scale;
        float s1 = gqa2_wsum(gq_fdot(gq_fdot(0.0f, k11, q01), k13, q23)) * scale;
        float s2 = gqa2_wsum(gq_fdot(gq_fdot(0.0f, k21, q01), k23b, q23)) * scale;
        float s3 = gqa2_wsum(gq_fdot(gq_fdot(0.0f, k31, q01), k33, q23)) * scale;
        if (!h1) s1 = -INFINITY;
        if (!h2) s2 = -INFINITY;
        if (!h3) s3 = -INFINITY;
        float mn = fmaxf(fmaxf(fmaxf(m, s0), fmaxf(s1, s2)), s3);
        float r = gqa2_exp(m - mn);
        float e0 = gqa2_exp(s0 - mn);
        float e1 = h1 ? gqa2_exp(s1 - mn) : 0.0f;
        float e2 = h2 ? gqa2_exp(s2 - mn) : 0.0f;
        float e3 = h3 ? gqa2_exp(s3 - mn) : 0.0f;
        l = l * r + e0 + e1 + e2 + e3;
        a0 = a0 * r + e0 * v0.x + e1 * v1.x + e2 * v2.x + e3 * v3.x;
        a1 = a1 * r + e0 * v0.y + e1 * v1.y + e2 * v2.y + e3 * v3.y;
        a2 = a2 * r + e0 * v0.z + e1 * v1.z + e2 * v2.z + e3 * v3.z;
        a3 = a3 * r + e0 * v0.w + e1 * v1.w + e2 * v2.w + e3 * v3.w;
        m = mn;
    }
    if (lane == 0) {
        pm[wid] = m;
        pl[wid] = l;
    }
    if (lane < nd) {
        pa[wid][lane * 4 + 0] = a0;
        pa[wid][lane * 4 + 1] = a1;
        pa[wid][lane * 4 + 2] = a2;
        pa[wid][lane * 4 + 3] = a3;
    }
    __syncthreads();
    if (tid < hd) {
        float M = pm[0];
        for (int w = 1; w < nwarp; w++)
            M = fmaxf(M, pm[w]);
        float acc = 0.0f, L = 0.0f;
        for (int w = 0; w < nwarp; w++) {
            float r = gqa2_exp(pm[w] - M);
            acc += r * pa[w][tid];
            L += r * pl[w];
        }
        out[h * hd + tid] = acc / L;
    }
}
#endif

// q8b_rows_per_group 1 heads
__global__ void attention_decode_gqa2(const float *q, const float *K,
                                      const float *V, float *out, int heads,
                                      int kv_heads, int hd, int plen,
                                      int maxpos, float scale)
{
    (void)maxpos;
#ifdef KUDA_SIM
    /* lane-parallel twin of the GPU block-per-head online-softmax path:
     * same float4 lane mapping, butterfly sum order, position split and
     * partial merge as gqa2_body */
    {
        int h = blockIdx.x;
        if (h >= heads)
            return;
        if (hd > 128 || (hd & 3) != 0 || plen > GQA_MAX_PLEN) {
            if (threadIdx.x == 0)
                gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen,
                                scale, 0.0f);
            return;
        }
        int kvh = h * kv_heads / heads, nd = hd >> 2;
        int nwarp = blockDim.x >> 5;
        float qh[GQA_MAX_HD];
        for (int d = 0; d < hd; d++)
            qh[d] = q[h * hd + d];
        const float4 *qh4 = (const float4 *)qh;
        float pm[8], pl[8], pa[8][GQA_MAX_HD];
        for (int w = 0; w < nwarp; w++) {
            pm[w] = -INFINITY;
            pl[w] = 0.0f;
            for (int d = 0; d < hd; d++)
                pa[w][d] = 0.0f;
        }
        for (int p = 0; p < plen; p++) {
            int w = p % nwarp;
            const float4 *kp = (const float4 *)(K + ((size_t)p * kv_heads + kvh) * hd);
            const float4 *vp = (const float4 *)(V + ((size_t)p * kv_heads + kvh) * hd);
            float sv[32];
            for (int lane = 0; lane < 32; lane++) {
                float4 q0 = qh4[lane < nd ? lane : 0];
                float4 k0 = lane < nd ? kp[lane] : make_float4(0, 0, 0, 0);
                sv[lane] = k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w;
            }
            for (int o = 16; o; o >>= 1) {
                float tv[32];
                for (int lane = 0; lane < 32; lane++)
                    tv[lane] = sv[lane] + sv[lane ^ o];
                for (int lane = 0; lane < 32; lane++)
                    sv[lane] = tv[lane];
            }
            float s = gqa_cap(sv[0] * scale, 0.0f);
            float mn = fmaxf(pm[w], s);
            float r = expf(pm[w] - mn), e = expf(s - mn);
            pl[w] = pl[w] * r + e;
            for (int lane = 0; lane < nd; lane++) {
                float4 v0 = vp[lane];
                pa[w][lane * 4 + 0] = pa[w][lane * 4 + 0] * r + e * v0.x;
                pa[w][lane * 4 + 1] = pa[w][lane * 4 + 1] * r + e * v0.y;
                pa[w][lane * 4 + 2] = pa[w][lane * 4 + 2] * r + e * v0.z;
                pa[w][lane * 4 + 3] = pa[w][lane * 4 + 3] * r + e * v0.w;
            }
            pm[w] = mn;
        }
        float M = pm[0];
        for (int w = 1; w < nwarp; w++)
            M = fmaxf(M, pm[w]);
        for (int d = 0; d < hd; d++) {
            float acc = 0.0f, L = 0.0f;
            for (int w = 0; w < nwarp; w++) {
                float r = expf(pm[w] - M);
                acc += r * pa[w][d];
                L += r * pl[w];
            }
            out[h * hd + d] = acc / L;
        }
    }
#else
    if (hd > 128 || (hd & 3) != 0 || plen > GQA_MAX_PLEN) {
        gqa_body(q, K, V, out, heads, kv_heads, hd, plen, scale, 0.0f);
        return;
    }
    gqa2_body(q, K, V, out, heads, kv_heads, hd, plen, scale, 0.0f);
#endif
}

// q8b_rows_per_group 1 heads
__global__ void attention_decode_gqa_sc(const float *q, const float *K,
                                        const float *V, float *out, int heads,
                                        int kv_heads, int hd, int plen,
                                        int maxpos, float scale, float softcap)
{
    (void)maxpos;
    gqa_body(q, K, V, out, heads, kv_heads, hd, plen, scale, softcap);
}

/* Split decode attention for subsets without shared memory / barriers /
 * shuffle (Apple9, V3D CSD): the scalar gqa_head_scalar body runs one thread
 * per query head and re-reads K twice and V once per head (G times per KV
 * row).  These three kernels keep every FP reduction in the SAME serial
 * order as gqa_head_scalar (d ascending for the dot, p ascending for
 * max/exp/sum and the output accumulation), so logits stay bit-identical,
 * but parallelize across the independent work items:
 *   scores:  one thread per (head, position)  - K read once total
 *   softmax: one thread per head (in-place scores -> weights)
 *   out:     one thread per (head, dim)       - V read once per group
 * The two extra launches are near-free inside a batched driver Work. */
// v3d_grid_stride
__global__ void attention_gqa_scores(const float *q, const float *K,
                                     float *scores, int heads, int kv_heads,
                                     int hd, int plen, float scale)
{
    int n = heads * plen;
    int stride = gridDim.x * blockDim.x;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int h = i / plen, p = i - h * plen;
        int kvh = h * kv_heads / heads;
        const float *qh = q + (size_t)h * hd;
        const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
        float s = 0.0f;
        for (int d = 0; d < hd; d++)
            s += kp[d] * qh[d];
        scores[i] = s * scale;
    }
}

// v3d_grid_stride
__global__ void attention_gqa_softmax(float *scores, int heads, int plen)
{
    int stride = gridDim.x * blockDim.x;
    for (int h = blockIdx.x * blockDim.x + threadIdx.x; h < heads;
         h += stride) {
        float *sc = scores + (size_t)h * plen;
        float m = -3.402823466e38f;
        for (int p = 0; p < plen; p++)
            if (sc[p] > m)
                m = sc[p];
        float sum = 0.0f;
        for (int p = 0; p < plen; p++)
            sum += expf(sc[p] - m);
        for (int p = 0; p < plen; p++)
            sc[p] = expf(sc[p] - m) / sum;
    }
}

/* Split softmax for the same subsets: the fused body above pays 2*plen
 * serial expf per head (the expf ALU latency dominates, ~70us at plen 133).
 * These keep the FP result BIT-IDENTICAL: max is order-free, the exp values
 * are precomputed once in parallel, the sum still accumulates in ascending
 * p order per head, and apply divides the SAME precomputed exp value (the
 * fused body recomputes expf(sc[p]-m) with identical operands).
 *   sm_max: one thread per head (cheap compare walk)
 *   sm_exp: one thread per (head,pos), exp -> escratch in place of scores
 *   sm_sum: one thread per head, ascending-p sum of escratch -> sums[h]
 *   sm_apply: one thread per (head,pos), escratch/sum -> scores in place
 * sums lives at escratch + heads*plen (caller scratch). */
// v3d_grid_stride
__global__ void attention_gqa_sm_max(const float *scores, float *maxv,
                                     int heads, int plen)
{
    int stride = gridDim.x * blockDim.x;
    for (int h = blockIdx.x * blockDim.x + threadIdx.x; h < heads;
         h += stride) {
        const float *sc = scores + (size_t)h * plen;
        float m = -3.402823466e38f;
        for (int p = 0; p < plen; p++)
            if (sc[p] > m)
                m = sc[p];
        maxv[h] = m;
    }
}

// v3d_grid_stride
__global__ void attention_gqa_sm_exp(const float *scores, const float *maxv,
                                     float *exps, int heads, int plen)
{
    int n = heads * plen;
    int stride = gridDim.x * blockDim.x;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int h = i / plen;
        exps[i] = expf(scores[i] - maxv[h]);
    }
}

// v3d_grid_stride
__global__ void attention_gqa_sm_sum(const float *exps, float *sums,
                                     int heads, int plen)
{
    int stride = gridDim.x * blockDim.x;
    for (int h = blockIdx.x * blockDim.x + threadIdx.x; h < heads;
         h += stride) {
        const float *e = exps + (size_t)h * plen;
        float sum = 0.0f;
        for (int p = 0; p < plen; p++)
            sum += e[p];
        sums[h] = sum;
    }
}

// v3d_grid_stride
__global__ void attention_gqa_sm_apply(const float *exps, const float *sums,
                                       float *weights, int heads, int plen)
{
    int n = heads * plen;
    int stride = gridDim.x * blockDim.x;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int h = i / plen;
        weights[i] = exps[i] / sums[h];
    }
}

// v3d_grid_stride
__global__ void attention_gqa_out(const float *weights, const float *V,
                                  float *out, int heads, int kv_heads,
                                  int hd, int plen)
{
    int n = heads * hd;
    int stride = gridDim.x * blockDim.x;
    int vs = kv_heads * hd;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int h = i / hd, d = i - h * hd;
        int kvh = h * kv_heads / heads;
        const float *w = weights + (size_t)h * plen;
        const float *Vd = V + (size_t)kvh * hd + d;
        float acc = 0.0f;
        for (int p = 0; p < plen; p++)
            acc += w[p] * Vd[(size_t)p * vs];
        out[(size_t)h * hd + d] = acc;
    }
}

/* Batched causal prefill rows for the same no-smem subsets: T consecutive
 * query rows, row t attends to plen + t KV entries (plen = pos0 + 1).  The
 * six phases mirror the decode split trio above with the SAME per-row FP
 * order (d ascending dot, p ascending max/exp/sum/apply/out), so each row
 * is bit-identical to its serial decode launch, but the T rows ride one
 * launch per phase instead of T.  Caller scratch: scores is
 * [T, heads, plen + T - 1] (only p < plen + t is touched), maxv/sums are
 * [T * heads] past the scores region. */
// v3d_grid_stride
__global__ void attention_gqa_rows_scores(const float *q, const float *K,
                                          float *scores, int T, int heads,
                                          int kv_heads, int hd, int plen,
                                          float scale)
{
    int pmax = plen + T - 1;
    int n = T * heads * pmax;
    int stride = gridDim.x * blockDim.x;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int t = i / (heads * pmax);
        int r = i - t * heads * pmax;
        int h = r / pmax, p = r - h * pmax;
        if (p >= plen + t)
            continue;
        int kvh = h * kv_heads / heads;
        const float *qh = q + ((size_t)t * heads + h) * hd;
        const float *kp = K + ((size_t)p * kv_heads + kvh) * hd;
        float s = 0.0f;
        for (int d = 0; d < hd; d++)
            s += kp[d] * qh[d];
        scores[i] = s * scale;
    }
}

// v3d_grid_stride
__global__ void attention_gqa_rows_sm_max(const float *scores, float *maxv,
                                          int T, int heads, int plen)
{
    int pmax = plen + T - 1;
    int stride = gridDim.x * blockDim.x;
    for (int r = blockIdx.x * blockDim.x + threadIdx.x; r < T * heads;
         r += stride) {
        int t = r / heads;
        const float *sc = scores + (size_t)r * pmax;
        float m = -3.402823466e38f;
        for (int p = 0; p < plen + t; p++)
            if (sc[p] > m)
                m = sc[p];
        maxv[r] = m;
    }
}

// v3d_grid_stride
__global__ void attention_gqa_rows_sm_exp(const float *scores,
                                          const float *maxv, float *exps,
                                          int T, int heads, int plen)
{
    int pmax = plen + T - 1;
    int n = T * heads * pmax;
    int stride = gridDim.x * blockDim.x;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int t = i / (heads * pmax);
        int r = i - t * heads * pmax;
        int h = r / pmax, p = r - h * pmax;
        if (p >= plen + t)
            continue;
        exps[i] = expf(scores[i] - maxv[t * heads + h]);
    }
}

// v3d_grid_stride
__global__ void attention_gqa_rows_sm_sum(const float *exps, float *sums,
                                          int T, int heads, int plen)
{
    int pmax = plen + T - 1;
    int stride = gridDim.x * blockDim.x;
    for (int r = blockIdx.x * blockDim.x + threadIdx.x; r < T * heads;
         r += stride) {
        int t = r / heads;
        const float *e = exps + (size_t)r * pmax;
        float sum = 0.0f;
        for (int p = 0; p < plen + t; p++)
            sum += e[p];
        sums[r] = sum;
    }
}

// v3d_grid_stride
__global__ void attention_gqa_rows_sm_apply(const float *exps,
                                            const float *sums, float *weights,
                                            int T, int heads, int plen)
{
    int pmax = plen + T - 1;
    int n = T * heads * pmax;
    int stride = gridDim.x * blockDim.x;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int t = i / (heads * pmax);
        int r = i - t * heads * pmax;
        int h = r / pmax, p = r - h * pmax;
        if (p >= plen + t)
            continue;
        weights[i] = exps[i] / sums[t * heads + h];
    }
}

// v3d_grid_stride
__global__ void attention_gqa_rows_out(const float *weights, const float *V,
                                       float *out, int T, int heads,
                                       int kv_heads, int hd, int plen)
{
    int pmax = plen + T - 1;
    int n = T * heads * hd;
    int stride = gridDim.x * blockDim.x;
    int vs = kv_heads * hd;
    for (int i = blockIdx.x * blockDim.x + threadIdx.x; i < n; i += stride) {
        int t = i / (heads * hd);
        int r = i - t * heads * hd;
        int h = r / hd, d = r - h * hd;
        int kvh = h * kv_heads / heads;
        const float *w = weights + ((size_t)t * heads + h) * pmax;
        const float *Vd = V + (size_t)kvh * hd + d;
        float acc = 0.0f;
        for (int p = 0; p < plen + t; p++)
            acc += w[p] * Vd[(size_t)p * vs];
        out[((size_t)t * heads + h) * hd + d] = acc;
    }
}

/* Block-per-KV-head online softmax: a block serves its whole group of
 * G = heads / kv_heads query heads in one pass, so every K/V row is fetched
 * once (the block-per-query-head kernels above fetch it G times).  A row of
 * hd <= 64 floats fills half a warp of float4 lanes and each warp then runs
 * two position streams; stream partials (m, l, acc) merge by shuffle inside
 * the warp and through shared memory across warps.
 * Launch gridDim.x == kv_heads, blockDim.x = 32 * W with
 * W * G * (hd + 3) + 3 <= GQA3_SMEM; G in {1, 2, 4}, hd <= 128, hd % 4 == 0,
 * q/K/V 16-byte aligned.  Any other config runs one thread per query head. */
#ifdef KUDACC_QC
#define GQA3_SMEM 8192
#else
#define GQA3_SMEM 10240
#endif
#define GQA3_NEG (-3.0e38f)

__device__ static inline int gqa3_fast(const float *q, const float *K,
                                       const float *V, int heads,
                                       int kv_heads, int hd)
{
    int G = kv_heads > 0 ? heads / kv_heads : 0;
    int W = blockDim.x >> 5;
    return gridDim.x == (unsigned)kv_heads && G * kv_heads == heads &&
           (G == 1 || G == 2 || G == 4) && hd <= GQA_MAX_HD && (hd & 3) == 0 &&
           (blockDim.x & 31) == 0 && W >= 1 && blockDim.y == 1 &&
           W * G * (hd + 3) + 3 <= GQA3_SMEM &&
           (((uintptr_t)q | (uintptr_t)K | (uintptr_t)V) & 15) == 0;
}

#ifndef KUDA_SIM
}   /* templates need C++ linkage */

template<int G, int full, int HD>
__device__ __forceinline__ void gqa3_run(const float *q, const float *K,
                                         const float *V, float *out,
                                         int kv_heads, int hd, int plen,
                                         float scale, float *sm)
{
    if (HD)
        hd = HD;
    int kvh = blockIdx.x;
    int tid = threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int W = blockDim.x >> 5;
    int nd = hd >> 2;
    int hs = full ? 1 : (nd <= 16 ? 2 : 1);  /* position streams per warp */
    int lw = 32 / hs;
    int li = lane & (lw - 1), half = hs == 2 ? lane >> 4 : 0;
    int act = full ? 1 : li < nd;
    /* A predicated expression may issue the load before selecting its result. */
    int col = li & -act;
    int S = W * hs;
    float4 z4 = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 qv[G], a[G];
    float m[G], l[G];
    for (int g = 0; g < G; g++) {
        if (full)
            qv[g] = ((const float4 *)q)[(size_t)kvh * G * 32 + lane + g * 32];
        else
            qv[g] = act ? ((const float4 *)(q + (size_t)(kvh * G + g) * hd))[col] : z4;
    }
    for (int g = 0; g < G; g++) {
        a[g] = z4;
        m[g] = GQA3_NEG;
        l[g] = 0.0f;
    }
    size_t row = (size_t)kv_heads * hd;
    const float *Kh = K + (size_t)kvh * hd, *Vh = V + (size_t)kvh * hd;
    /* the trip count depends on the warp only: both halves stay converged
     * for the shuffles, a half past the end idles on a neutral update */
    for (int p0 = wid * hs; p0 < plen; p0 += S) {
        int p = full ? p0 : p0 + half;
        int ok = p < plen;
        float4 k0 = z4, v0 = z4;
        if (full) {
            size_t at = ((size_t)p0 * kv_heads + kvh) * 32 + lane;
            k0 = ((const float4 *)K)[at];
            v0 = ((const float4 *)V)[at];
        } else {
            int pos = ok ? p : p0;
            if (act && ok) {
                k0 = ((const float4 *)(Kh + (size_t)pos * row))[col];
                v0 = ((const float4 *)(Vh + (size_t)pos * row))[col];
            }
        }
        float s[G];
        for (int g = 0; g < G; g++)
            s[g] = k0.x * qv[g].x + k0.y * qv[g].y + k0.z * qv[g].z +
                   k0.w * qv[g].w;
        for (int o = lw >> 1; o; o >>= 1)
            for (int g = 0; g < G; g++)
                s[g] += __shfl_xor_sync(0xffffffffu, s[g], o);
        float score[G], delta[G], arg[G], prob[G];
        for (int g = 0; g < G; g++)
            score[g] = s[g] * scale;
        for (int g = 0; g < G; g++)
            delta[g] = score[g] - m[g];
        for (int g = 0; g < G; g++)
            arg[g] = -fabsf(delta[g]);
        for (int g = 0; g < G; g++)
            prob[g] = expf(arg[g]);
        for (int g = 0; g < G; g++) {
            float sg = score[g], d = delta[g], t = prob[g];
            float r = d > 0.0f ? t : 1.0f, e = d > 0.0f ? 1.0f : t;
            if (!full && !ok) {
                r = 1.0f;
                e = 0.0f;
                sg = m[g];
            }
            l[g] = l[g] * r + e;
            a[g].x = a[g].x * r + e * v0.x;
            a[g].y = a[g].y * r + e * v0.y;
            a[g].z = a[g].z * r + e * v0.z;
            a[g].w = a[g].w * r + e * v0.w;
            m[g] = fmaxf(m[g], sg);
        }
    }
    for (int g = 0; g < G; g++) {
        if (!full && hs == 2) {
            float mo = __shfl_xor_sync(0xffffffffu, m[g], 16);
            float lo = __shfl_xor_sync(0xffffffffu, l[g], 16);
            float ox = __shfl_xor_sync(0xffffffffu, a[g].x, 16);
            float oy = __shfl_xor_sync(0xffffffffu, a[g].y, 16);
            float oz = __shfl_xor_sync(0xffffffffu, a[g].z, 16);
            float ow = __shfl_xor_sync(0xffffffffu, a[g].w, 16);
            float M = fmaxf(m[g], mo);
            float r1 = expf(m[g] - M), r2 = expf(mo - M);
            l[g] = l[g] * r1 + lo * r2;
            a[g].x = a[g].x * r1 + ox * r2;
            a[g].y = a[g].y * r1 + oy * r2;
            a[g].z = a[g].z * r1 + oz * r2;
            a[g].w = a[g].w * r1 + ow * r2;
            m[g] = M;
        }
    }
    int WG = W * G;
    float *pm = sm, *pl = sm + WG, *rr = sm + 2 * WG;
    float *pa = sm + ((3 * WG + 3) & ~3);
    for (int g = 0; g < G; g++) {
        if (lane == 0) {
            pm[wid * G + g] = m[g];
            pl[wid * G + g] = l[g];
        }
        if (half == 0 && act)
            *(float4 *)(pa + (size_t)(wid * G + g) * hd + li * 4) = a[g];
    }
    __syncthreads();
    if (tid < WG) {
        int g = tid % G;
        float M = pm[g];
        for (int w = 1; w < W; w++)
            M = fmaxf(M, pm[w * G + g]);
        rr[tid] = expf(pm[tid] - M);
    }
    __syncthreads();
    for (int i = tid; i < G * hd; i += blockDim.x) {
        int g = i / hd, d = i - g * hd;
        float acc = 0.0f, L = 0.0f;
        int w = 0;
        if (full || HD == 64) {
            int rb = 2 * WG + g, lb = WG + g, ab = ((3 * WG + 3) & ~3) + i;
            for (; w + 5 <= W; w += 5) {
                for (int j = 0; j < 5; j++) {
                    float r = sm[rb + j * G];
                    acc += r * sm[ab + j * G * hd];
                    L += r * sm[lb + j * G];
                }
                rb += 5 * G;
                lb += 5 * G;
                ab += 5 * G * hd;
            }
        }
        for (; w < W; w++) {
            float r = rr[w * G + g];
            acc += r * pa[(size_t)(w * G + g) * hd + d];
            L += r * pl[w * G + g];
        }
        out[(size_t)(kvh * G + g) * hd + d] = acc / L;
    }
}

extern "C" {
#endif

// q8b_rows_per_group 1 kv_heads
#ifndef KUDACC_AMDGPU
__global__ void attention_decode_gqa3(const float *q, const float *K,
                                      const float *V, float *out, int heads,
                                      int kv_heads, int hd, int plen,
                                      int maxpos, float scale)
{
    (void)maxpos;
#ifndef KUDA_SIM
    __shared__ __align__(16) float sm[GQA3_SMEM];
#endif
    if (!gqa3_fast(q, K, V, heads, kv_heads, hd)) {
        int h = blockIdx.x * blockDim.x + threadIdx.x;
        if (h < heads)
            gqa_head_scalar(q, K, V, out, h, heads, kv_heads, hd, plen,
                            scale, 0.0f);
        return;
    }
#ifdef KUDA_SIM
    /* scalar twin of gqa3_run: same lane mapping, butterfly sum order,
     * stream split, half merge and warp merge */
    {
        if (threadIdx.x != 0)
            return;
        int kvh = blockIdx.x, G = heads / kv_heads;
        int W = blockDim.x >> 5, nd = hd >> 2;
        int hs = nd <= 16 ? 2 : 1, lw = 32 / hs, S = W * hs;
        size_t row = (size_t)kv_heads * hd;
        for (int g = 0; g < G; g++) {
            const float *qh = q + (size_t)(kvh * G + g) * hd;
            float wm[32], wl[32], wa[32][GQA_MAX_HD];
            for (int w = 0; w < W; w++) {
                float hm[2], hl[2], ha[2][GQA_MAX_HD];
                for (int half = 0; half < hs; half++) {
                    float m = GQA3_NEG, l = 0.0f;
                    float *a = ha[half];
                    for (int d = 0; d < hd; d++)
                        a[d] = 0.0f;
                    for (int p = w * hs + half; p < plen; p += S) {
                        const float *kp = K + (size_t)p * row + (size_t)kvh * hd;
                        const float *vp = V + (size_t)p * row + (size_t)kvh * hd;
                        float sv[32], tv[32];
                        for (int i = 0; i < lw; i++)
                            sv[i] = i < nd ?
                                kp[4 * i] * qh[4 * i] +
                                kp[4 * i + 1] * qh[4 * i + 1] +
                                kp[4 * i + 2] * qh[4 * i + 2] +
                                kp[4 * i + 3] * qh[4 * i + 3] : 0.0f;
                        for (int o = lw >> 1; o; o >>= 1) {
                            for (int i = 0; i < lw; i++)
                                tv[i] = sv[i] + sv[i ^ o];
                            for (int i = 0; i < lw; i++)
                                sv[i] = tv[i];
                        }
                        float sg = sv[0] * scale;
                        float dd = sg - m;
                        float t = expf(-fabsf(dd));
                        float r = dd > 0.0f ? t : 1.0f;
                        float e = dd > 0.0f ? 1.0f : t;
                        l = l * r + e;
                        for (int d = 0; d < hd; d++)
                            a[d] = a[d] * r + e * vp[d];
                        m = fmaxf(m, sg);
                    }
                    hm[half] = m;
                    hl[half] = l;
                }
                if (hs == 2) {
                    float M = fmaxf(hm[0], hm[1]);
                    float r1 = expf(hm[0] - M), r2 = expf(hm[1] - M);
                    wm[w] = M;
                    wl[w] = hl[0] * r1 + hl[1] * r2;
                    for (int d = 0; d < hd; d++)
                        wa[w][d] = ha[0][d] * r1 + ha[1][d] * r2;
                } else {
                    wm[w] = hm[0];
                    wl[w] = hl[0];
                    for (int d = 0; d < hd; d++)
                        wa[w][d] = ha[0][d];
                }
            }
            float M = wm[0], rw[32];
            for (int w = 1; w < W; w++)
                M = fmaxf(M, wm[w]);
            for (int w = 0; w < W; w++)
                rw[w] = expf(wm[w] - M);
            for (int d = 0; d < hd; d++) {
                float acc = 0.0f, L = 0.0f;
                for (int w = 0; w < W; w++) {
                    acc += rw[w] * wa[w][d];
                    L += rw[w] * wl[w];
                }
                out[(size_t)(kvh * G + g) * hd + d] = acc / L;
            }
        }
    }
#else
    switch (heads / kv_heads) {
    case 1:
        gqa3_run<1, 0, 0>(q, K, V, out, kv_heads, hd, plen, scale, sm);
        break;
    case 2:
        gqa3_run<2, 0, 0>(q, K, V, out, kv_heads, hd, plen, scale, sm);
        break;
    default:
        if (hd == 128) {
            gqa3_run<4, 1, 0>(q, K, V, out, kv_heads, hd, plen, scale, sm);
        } else if (hd == 64) {
            gqa3_run<4, 0, 64>(q, K, V, out, kv_heads, hd, plen, scale, sm);
        } else {
            gqa3_run<4, 0, 0>(q, K, V, out, kv_heads, hd, plen, scale, sm);
        }
        break;
    }
#endif
}
#endif /* !KUDACC_AMDGPU: gfx1151 backend has no scratch backing */

#if !defined(KUDA_SIM) && !defined(KUDACC_QC) && !defined(KUDACC_PORTABLE)
__global__ void attention_decode_gqa3_hd64(const float *q, const float *K,
                                           const float *V, float *out, int heads,
                                           int kv_heads, int hd, int plen,
                                           int maxpos, float scale)
{
    (void)maxpos;
    __shared__ __align__(16) float sm[GQA3_SMEM];
    if (hd != 64 || heads != 4 * kv_heads || !gqa3_fast(q, K, V, heads, kv_heads, 64))
        return;
    gqa3_run<4, 0, 64>(q, K, V, out, kv_heads, 64, plen, scale, sm);
}
#endif

#ifdef KUDACC_AMDGPU
__device__ static inline float g3_expf(float x)
{
    return __builtin_amdgcn_exp2f(x * 1.4426950408889634f);
}
__device__ static inline float g3_wsum(float v)
{
    for (int o = 16; o; o >>= 1)
        v += __shfl_xor_sync(0xffffffffu, v, o);
    return v;
}
__device__ static inline float4 g3_ld4(const float *P, size_t kvo, size_t ro,
                                       int lane, int khalf)
{
    if (khalf) {
        const __half *hp = (const __half *)P + kvo + ro + (size_t)lane * 4;
        float2 a = __half22float2(*(const __half2 *)hp);
        float2 b = __half22float2(*(const __half2 *)(hp + 2));
        return make_float4(a.x, a.y, b.x, b.y);
    }
    return ((const float4 *)(P + kvo + ro))[lane];
}
/* GQA3 (3 q heads per kv head) hd=128 split-KV partial attention:
 * grid = kv_heads * nsplit, block 512 (16 warps). part layout:
 * [kv_heads][nsplit][3][130] (m,l,acc[128]). */
__global__ void attention_decode_gqa3_h128_split(
    const float *q, const float *K, const float *V, float *part,
    int heads, int kv_heads, int hd, int plen, float scale, int nsplit,
    int khalf)
{
    __shared__ __align__(16) float qh[3][128];
    __shared__ float pm[16][3], pl[16][3];
    __shared__ float pa[16][3][128];
    int blk = (int)blockIdx.x;
    int kvh = blk / nsplit;
    int sp = blk - kvh * nsplit;
    int tid = (int)threadIdx.x;
    int wid = tid >> 5, lane = tid & 31;
    int nwarp = (int)(blockDim.x >> 5);
    if (kvh >= kv_heads) return;
    for (int g = 0; g < 3; g++) {
        int h = kvh * 3 + g;
        for (int d = tid; d < 128; d += (int)blockDim.x)
            qh[g][d] = q[h * hd + d];
    }
    __syncthreads();
    float4 qv0 = ((const float4 *)qh[0])[lane];
    float4 qv1 = ((const float4 *)qh[1])[lane];
    float4 qv2 = ((const float4 *)qh[2])[lane];
    float m0 = -INFINITY, m1 = m0, m2 = m0;
    float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f;
    float a00 = 0, a01 = 0, a02 = 0, a03 = 0;
    float a10 = 0, a11 = 0, a12 = 0, a13 = 0;
    float a20 = 0, a21 = 0, a22 = 0, a23 = 0;
    int chunk = (plen + nsplit - 1) / nsplit;
    int p_lo = sp * chunk;
    int p_hi = p_lo + chunk;
    if (p_hi > plen) p_hi = plen;
    size_t kvo = (size_t)kvh * hd;
    size_t row = (size_t)kv_heads * hd;
    for (int p = p_lo + wid; p < p_hi; p += 4 * nwarp) {
        int p1 = p + nwarp, p2 = p + 2 * nwarp, p3 = p + 3 * nwarp;
        int e1 = p1 < p_hi, e2 = p2 < p_hi, e3 = p3 < p_hi;
        float4 k0 = g3_ld4(K, kvo, (size_t)p * row, lane, khalf);
        float4 v0 = g3_ld4(V, kvo, (size_t)p * row, lane, khalf);
        float4 k1 = make_float4(0, 0, 0, 0), v1 = k1, k2 = k1, v2 = k1,
               k3 = k1, v3 = k1;
        if (e1) {
            k1 = g3_ld4(K, kvo, (size_t)p1 * row, lane, khalf);
            v1 = g3_ld4(V, kvo, (size_t)p1 * row, lane, khalf);
        }
        if (e2) {
            k2 = g3_ld4(K, kvo, (size_t)p2 * row, lane, khalf);
            v2 = g3_ld4(V, kvo, (size_t)p2 * row, lane, khalf);
        }
        if (e3) {
            k3 = g3_ld4(K, kvo, (size_t)p3 * row, lane, khalf);
            v3 = g3_ld4(V, kvo, (size_t)p3 * row, lane, khalf);
        }
#define G3_UPDATE(QQ, MM, LL, A0, A1, A2, A3) do { \
            float s0 = g3_wsum(k0.x * (QQ).x + k0.y * (QQ).y + k0.z * (QQ).z + k0.w * (QQ).w) * scale; \
            float s1 = g3_wsum(k1.x * (QQ).x + k1.y * (QQ).y + k1.z * (QQ).z + k1.w * (QQ).w) * scale; \
            float s2 = g3_wsum(k2.x * (QQ).x + k2.y * (QQ).y + k2.z * (QQ).z + k2.w * (QQ).w) * scale; \
            float s3 = g3_wsum(k3.x * (QQ).x + k3.y * (QQ).y + k3.z * (QQ).z + k3.w * (QQ).w) * scale; \
            if (!e1) s1 = -INFINITY; if (!e2) s2 = -INFINITY; if (!e3) s3 = -INFINITY; \
            float mn = fmaxf(fmaxf(fmaxf((MM), s0), fmaxf(s1, s2)), s3); \
            float r = g3_expf((MM) - mn); \
            float f0 = g3_expf(s0 - mn); \
            float f1 = e1 ? g3_expf(s1 - mn) : 0.0f; \
            float f2 = e2 ? g3_expf(s2 - mn) : 0.0f; \
            float f3 = e3 ? g3_expf(s3 - mn) : 0.0f; \
            (LL) = (LL) * r + f0 + f1 + f2 + f3; \
            (A0) = (A0) * r + f0 * v0.x + f1 * v1.x + f2 * v2.x + f3 * v3.x; \
            (A1) = (A1) * r + f0 * v0.y + f1 * v1.y + f2 * v2.y + f3 * v3.y; \
            (A2) = (A2) * r + f0 * v0.z + f1 * v1.z + f2 * v2.z + f3 * v3.z; \
            (A3) = (A3) * r + f0 * v0.w + f1 * v1.w + f2 * v2.w + f3 * v3.w; \
            (MM) = mn; \
        } while (0)
        G3_UPDATE(qv0, m0, l0, a00, a01, a02, a03);
        G3_UPDATE(qv1, m1, l1, a10, a11, a12, a13);
        G3_UPDATE(qv2, m2, l2, a20, a21, a22, a23);
#undef G3_UPDATE
    }
    if (lane == 0) {
        pm[wid][0] = m0; pl[wid][0] = l0;
        pm[wid][1] = m1; pl[wid][1] = l1;
        pm[wid][2] = m2; pl[wid][2] = l2;
    }
    pa[wid][0][lane * 4 + 0] = a00; pa[wid][0][lane * 4 + 1] = a01;
    pa[wid][0][lane * 4 + 2] = a02; pa[wid][0][lane * 4 + 3] = a03;
    pa[wid][1][lane * 4 + 0] = a10; pa[wid][1][lane * 4 + 1] = a11;
    pa[wid][1][lane * 4 + 2] = a12; pa[wid][1][lane * 4 + 3] = a13;
    pa[wid][2][lane * 4 + 0] = a20; pa[wid][2][lane * 4 + 1] = a21;
    pa[wid][2][lane * 4 + 2] = a22; pa[wid][2][lane * 4 + 3] = a23;
    __syncthreads();
    if (tid < 128) {
        for (int g = 0; g < 3; g++) {
            float M = -INFINITY;
            for (int w = 0; w < nwarp; w++)
                if (pl[w][g] > 0.0f && pm[w][g] > M) M = pm[w][g];
            float acc = 0.0f, L = 0.0f;
            for (int w = 0; w < nwarp; w++) {
                if (pl[w][g] <= 0.0f) continue;
                float r = g3_expf(pm[w][g] - M);
                acc += r * pa[w][g][tid];
                L += r * pl[w][g];
            }
            float *po = part + (size_t)(kvh * nsplit + sp) * 3 * 130 + g * 130;
            if (tid == 0) { po[0] = M; po[1] = L; }
            po[2 + tid] = acc;
        }
    }
}

/* GQA3 hd=128 split attention with in-kernel grid barrier + merge (single
 * launch). grid = kv_heads * nsplit, block 512; all blocks must be resident. */
__global__ void attention_decode_gqa3_h128_fused(
    const float *q, const float *K, const float *V, float *part, float *out,
    int heads, int kv_heads, int hd, int plen, float scale, int nsplit,
    int khalf, int *bar, int gen)
{
    __shared__ __align__(16) float qh[3][128];
    __shared__ float pm[16][3], pl[16][3];
    __shared__ float pa[16][3][128];
    int blk = (int)blockIdx.x;
    int kvh = blk / nsplit;
    int sp = blk - kvh * nsplit;
    int tid = (int)threadIdx.x;
    int wid = tid >> 5, lane = tid & 31;
    int nwarp = (int)(blockDim.x >> 5);
    if (kvh < kv_heads) {
        for (int g = 0; g < 3; g++) {
            int h = kvh * 3 + g;
            for (int d = tid; d < 128; d += (int)blockDim.x)
                qh[g][d] = q[h * hd + d];
        }
        __syncthreads();
        float4 qv0 = ((const float4 *)qh[0])[lane];
        float4 qv1 = ((const float4 *)qh[1])[lane];
        float4 qv2 = ((const float4 *)qh[2])[lane];
        float m0 = -INFINITY, m1 = m0, m2 = m0;
        float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f;
        float a00 = 0, a01 = 0, a02 = 0, a03 = 0;
        float a10 = 0, a11 = 0, a12 = 0, a13 = 0;
        float a20 = 0, a21 = 0, a22 = 0, a23 = 0;
        int chunk = (plen + nsplit - 1) / nsplit;
        int p_lo = sp * chunk;
        int p_hi = p_lo + chunk;
        if (p_hi > plen) p_hi = plen;
        size_t kvo = (size_t)kvh * hd;
        size_t row = (size_t)kv_heads * hd;
        for (int p = p_lo + wid; p < p_hi; p += 4 * nwarp) {
            int p1 = p + nwarp, p2 = p + 2 * nwarp, p3 = p + 3 * nwarp;
            int e1 = p1 < p_hi, e2 = p2 < p_hi, e3 = p3 < p_hi;
            float4 k0 = g3_ld4(K, kvo, (size_t)p * row, lane, khalf);
            float4 v0 = g3_ld4(V, kvo, (size_t)p * row, lane, khalf);
            float4 k1 = make_float4(0, 0, 0, 0), v1 = k1, k2 = k1, v2 = k1,
                   k3 = k1, v3 = k1;
            if (e1) {
                k1 = g3_ld4(K, kvo, (size_t)p1 * row, lane, khalf);
                v1 = g3_ld4(V, kvo, (size_t)p1 * row, lane, khalf);
            }
            if (e2) {
                k2 = g3_ld4(K, kvo, (size_t)p2 * row, lane, khalf);
                v2 = g3_ld4(V, kvo, (size_t)p2 * row, lane, khalf);
            }
            if (e3) {
                k3 = g3_ld4(K, kvo, (size_t)p3 * row, lane, khalf);
                v3 = g3_ld4(V, kvo, (size_t)p3 * row, lane, khalf);
            }
#define G3FU(QQ, MM, LL, A0, A1, A2, A3) do { \
                float s0 = g3_wsum(k0.x * (QQ).x + k0.y * (QQ).y + k0.z * (QQ).z + k0.w * (QQ).w) * scale; \
                float s1 = g3_wsum(k1.x * (QQ).x + k1.y * (QQ).y + k1.z * (QQ).z + k1.w * (QQ).w) * scale; \
                float s2 = g3_wsum(k2.x * (QQ).x + k2.y * (QQ).y + k2.z * (QQ).z + k2.w * (QQ).w) * scale; \
                float s3 = g3_wsum(k3.x * (QQ).x + k3.y * (QQ).y + k3.z * (QQ).z + k3.w * (QQ).w) * scale; \
                if (!e1) s1 = -INFINITY; if (!e2) s2 = -INFINITY; if (!e3) s3 = -INFINITY; \
                float mn = fmaxf(fmaxf(fmaxf((MM), s0), fmaxf(s1, s2)), s3); \
                float r = g3_expf((MM) - mn); \
                float f0 = g3_expf(s0 - mn); \
                float f1 = e1 ? g3_expf(s1 - mn) : 0.0f; \
                float f2 = e2 ? g3_expf(s2 - mn) : 0.0f; \
                float f3 = e3 ? g3_expf(s3 - mn) : 0.0f; \
                (LL) = (LL) * r + f0 + f1 + f2 + f3; \
                (A0) = (A0) * r + f0 * v0.x + f1 * v1.x + f2 * v2.x + f3 * v3.x; \
                (A1) = (A1) * r + f0 * v0.y + f1 * v1.y + f2 * v2.y + f3 * v3.y; \
                (A2) = (A2) * r + f0 * v0.z + f1 * v1.z + f2 * v2.z + f3 * v3.z; \
                (A3) = (A3) * r + f0 * v0.w + f1 * v1.w + f2 * v2.w + f3 * v3.w; \
                (MM) = mn; \
            } while (0)
            G3FU(qv0, m0, l0, a00, a01, a02, a03);
            G3FU(qv1, m1, l1, a10, a11, a12, a13);
            G3FU(qv2, m2, l2, a20, a21, a22, a23);
#undef G3FU
        }
        if (lane == 0) {
            pm[wid][0] = m0; pl[wid][0] = l0;
            pm[wid][1] = m1; pl[wid][1] = l1;
            pm[wid][2] = m2; pl[wid][2] = l2;
        }
        pa[wid][0][lane * 4 + 0] = a00; pa[wid][0][lane * 4 + 1] = a01;
        pa[wid][0][lane * 4 + 2] = a02; pa[wid][0][lane * 4 + 3] = a03;
        pa[wid][1][lane * 4 + 0] = a10; pa[wid][1][lane * 4 + 1] = a11;
        pa[wid][1][lane * 4 + 2] = a12; pa[wid][1][lane * 4 + 3] = a13;
        pa[wid][2][lane * 4 + 0] = a20; pa[wid][2][lane * 4 + 1] = a21;
        pa[wid][2][lane * 4 + 2] = a22; pa[wid][2][lane * 4 + 3] = a23;
        __syncthreads();
        if (tid < 128) {
            for (int g = 0; g < 3; g++) {
                float M = -INFINITY;
                for (int w = 0; w < nwarp; w++)
                    if (pl[w][g] > 0.0f && pm[w][g] > M) M = pm[w][g];
                float acc = 0.0f, L = 0.0f;
                for (int w = 0; w < nwarp; w++) {
                    if (pl[w][g] <= 0.0f) continue;
                    float r = g3_expf(pm[w][g] - M);
                    acc += r * pa[w][g][tid];
                    L += r * pl[w][g];
                }
                float *po = part + (size_t)(kvh * nsplit + sp) * 3 * 130 + g * 130;
                if (tid == 0) { po[0] = M; po[1] = L; }
                po[2 + tid] = acc;
            }
        }
    }
    __syncthreads();
    if (blockIdx.x == 0) {
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = gen; }
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) {
            volatile int *_fl = (volatile int *)(bar + _i * 32);
            while (*_fl < gen) { asm volatile("s_sleep 64;"); }
        }
        __syncthreads();
        if (tid == 0) __threadfence();
        __syncthreads();
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x)
            ((volatile int *)(bar + _i * 32))[1] = gen;
    } else if (tid == 0) {
        __threadfence();
        ((volatile int *)(bar + blockIdx.x * 32))[0] = gen;
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1);
        while (*_rl < gen) { asm volatile("s_sleep 64;"); }
        __threadfence();
    }
    __syncthreads();
    if ((int)blockIdx.x < heads && tid < 128) {
        int h = (int)blockIdx.x;
        int hv = h / 3;
        int g = h - hv * 3;
        float M = -INFINITY;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + (size_t)(hv * nsplit + s) * 3 * 130 + g * 130;
            if (po[1] > 0.0f && po[0] > M) M = po[0];
        }
        float acc = 0.0f, L = 0.0f;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + (size_t)(hv * nsplit + s) * 3 * 130 + g * 130;
            if (po[1] <= 0.0f) continue;
            float r = g3_expf(po[0] - M);
            acc += r * po[2 + tid];
            L += r * po[1];
        }
        out[h * 128 + tid] = acc / L;
    }
}

/* Low-register GQA3 hd=128 fused attention: 1 position per warp iteration to
 * fit 64 VGPRs, allowing 64x512 blocks (2/CU) with resident grid barrier. */
__global__ void __attribute__((amdgpu_num_vgpr(64)))
attention_decode_gqa3_h128_fused1(
    const float *q, const float *K, const float *V, float *part, float *out,
    int heads, int kv_heads, int hd, int plen, float scale, int nsplit,
    int khalf, int *bar, int gen)
{
    __shared__ __align__(16) float qh[3][128];
    __shared__ float pm[16][3], pl[16][3];
    __shared__ float pa[16][3][128];
    int blk = (int)blockIdx.x;
    int kvh = blk / nsplit;
    int sp = blk - kvh * nsplit;
    int tid = (int)threadIdx.x;
    int wid = tid >> 5, lane = tid & 31;
    int nwarp = (int)(blockDim.x >> 5);
    if (kvh < kv_heads) {
        for (int g = 0; g < 3; g++) {
            int h = kvh * 3 + g;
            for (int d = tid; d < 128; d += (int)blockDim.x)
                qh[g][d] = q[h * hd + d];
        }
        __syncthreads();
        float4 qv0 = ((const float4 *)qh[0])[lane];
        float4 qv1 = ((const float4 *)qh[1])[lane];
        float4 qv2 = ((const float4 *)qh[2])[lane];
        float m0 = -INFINITY, m1 = m0, m2 = m0;
        float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f;
        float a00 = 0, a01 = 0, a02 = 0, a03 = 0;
        float a10 = 0, a11 = 0, a12 = 0, a13 = 0;
        float a20 = 0, a21 = 0, a22 = 0, a23 = 0;
        int chunk = (plen + nsplit - 1) / nsplit;
        int p_lo = sp * chunk;
        int p_hi = p_lo + chunk;
        if (p_hi > plen) p_hi = plen;
        size_t kvo = (size_t)kvh * hd;
        size_t row = (size_t)kv_heads * hd;
        for (int p = p_lo + wid; p < p_hi; p += nwarp) {
            float4 k0 = g3_ld4(K, kvo, (size_t)p * row, lane, khalf);
            float4 v0 = g3_ld4(V, kvo, (size_t)p * row, lane, khalf);
#define G3U1(QQ, MM, LL, A0, A1, A2, A3) do { \
                float s = g3_wsum(k0.x * (QQ).x + k0.y * (QQ).y + k0.z * (QQ).z + k0.w * (QQ).w) * scale; \
                float mn = fmaxf((MM), s); \
                float r = g3_expf((MM) - mn); \
                float e = g3_expf(s - mn); \
                (LL) = (LL) * r + e; \
                (A0) = (A0) * r + e * v0.x; \
                (A1) = (A1) * r + e * v0.y; \
                (A2) = (A2) * r + e * v0.z; \
                (A3) = (A3) * r + e * v0.w; \
                (MM) = mn; \
            } while (0)
            G3U1(qv0, m0, l0, a00, a01, a02, a03);
            G3U1(qv1, m1, l1, a10, a11, a12, a13);
            G3U1(qv2, m2, l2, a20, a21, a22, a23);
#undef G3U1
        }
        if (lane == 0) {
            pm[wid][0] = m0; pl[wid][0] = l0;
            pm[wid][1] = m1; pl[wid][1] = l1;
            pm[wid][2] = m2; pl[wid][2] = l2;
        }
        pa[wid][0][lane * 4 + 0] = a00; pa[wid][0][lane * 4 + 1] = a01;
        pa[wid][0][lane * 4 + 2] = a02; pa[wid][0][lane * 4 + 3] = a03;
        pa[wid][1][lane * 4 + 0] = a10; pa[wid][1][lane * 4 + 1] = a11;
        pa[wid][1][lane * 4 + 2] = a12; pa[wid][1][lane * 4 + 3] = a13;
        pa[wid][2][lane * 4 + 0] = a20; pa[wid][2][lane * 4 + 1] = a21;
        pa[wid][2][lane * 4 + 2] = a22; pa[wid][2][lane * 4 + 3] = a23;
        __syncthreads();
        if (tid < 128) {
            for (int g = 0; g < 3; g++) {
                float M = -INFINITY;
                for (int w = 0; w < nwarp; w++)
                    if (pl[w][g] > 0.0f && pm[w][g] > M) M = pm[w][g];
                float acc = 0.0f, L = 0.0f;
                for (int w = 0; w < nwarp; w++) {
                    if (pl[w][g] <= 0.0f) continue;
                    float r = g3_expf(pm[w][g] - M);
                    acc += r * pa[w][g][tid];
                    L += r * pl[w][g];
                }
                float *po = part + (size_t)(kvh * nsplit + sp) * 3 * 130 + g * 130;
                if (tid == 0) { po[0] = M; po[1] = L; }
                po[2 + tid] = acc;
            }
        }
    }
    __syncthreads();
    if (blockIdx.x == 0) {
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = gen; }
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) {
            volatile int *_fl = (volatile int *)(bar + _i * 32);
            while (*_fl < gen) { asm volatile("s_sleep 64;"); }
        }
        __syncthreads();
        if (tid == 0) __threadfence();
        __syncthreads();
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x)
            ((volatile int *)(bar + _i * 32))[1] = gen;
    } else if (tid == 0) {
        __threadfence();
        ((volatile int *)(bar + blockIdx.x * 32))[0] = gen;
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1);
        while (*_rl < gen) { asm volatile("s_sleep 64;"); }
        __threadfence();
    }
    __syncthreads();
    if ((int)blockIdx.x < heads && tid < 128) {
        int h = (int)blockIdx.x;
        int hv = h / 3;
        int g = h - hv * 3;
        float M = -INFINITY;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + (size_t)(hv * nsplit + s) * 3 * 130 + g * 130;
            if (po[1] > 0.0f && po[0] > M) M = po[0];
        }
        float acc = 0.0f, L = 0.0f;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + (size_t)(hv * nsplit + s) * 3 * 130 + g * 130;
            if (po[1] <= 0.0f) continue;
            float r = g3_expf(po[0] - M);
            acc += r * po[2 + tid];
            L += r * po[1];
        }
        out[h * 128 + tid] = acc / L;
    }
}

__global__ void __attribute__((amdgpu_num_vgpr(64)))
attention_decode_gqa3_h128_fused2(
    const float *q, const float *K, const float *V, float *part, float *out,
    int heads, int kv_heads, int hd, int plen, float scale, int nsplit,
    int khalf, int *bar, int gen)
{
    __shared__ __align__(16) float qh[3][128];
    __shared__ float pm[16][3], pl[16][3];
    __shared__ float pa[16][3][128];
    int blk = (int)blockIdx.x;
    int kvh = blk / nsplit;
    int sp = blk - kvh * nsplit;
    int tid = (int)threadIdx.x;
    int wid = tid >> 5, lane = tid & 31;
    int nwarp = (int)(blockDim.x >> 5);
    if (kvh < kv_heads) {
        for (int g = 0; g < 3; g++) {
            int h = kvh * 3 + g;
            for (int d = tid; d < 128; d += (int)blockDim.x)
                qh[g][d] = q[h * hd + d];
        }
        __syncthreads();
        float m0 = -INFINITY, m1 = m0, m2 = m0;
        float l0 = 0.0f, l1 = 0.0f, l2 = 0.0f;
        float a00 = 0, a01 = 0, a02 = 0, a03 = 0;
        float a10 = 0, a11 = 0, a12 = 0, a13 = 0;
        float a20 = 0, a21 = 0, a22 = 0, a23 = 0;
        int chunk = (plen + nsplit - 1) / nsplit;
        int p_lo = sp * chunk;
        int p_hi = p_lo + chunk;
        if (p_hi > plen) p_hi = plen;
        size_t kvo = (size_t)kvh * hd;
        size_t row = (size_t)kv_heads * hd;
        for (int p = p_lo + wid; p < p_hi; p += 2 * nwarp) {
            int p1 = p + nwarp;
            int e1 = p1 < p_hi;
            float4 k0 = g3_ld4(K, kvo, (size_t)p * row, lane, khalf);
            float4 v0 = g3_ld4(V, kvo, (size_t)p * row, lane, khalf);
            float4 k1 = make_float4(0, 0, 0, 0), v1 = k1;
            if (e1) {
                k1 = g3_ld4(K, kvo, (size_t)p1 * row, lane, khalf);
                v1 = g3_ld4(V, kvo, (size_t)p1 * row, lane, khalf);
            }
#define G3U2(GQ, MM, LL, A0, A1, A2, A3) do { \
                float4 QQ = ((const float4 *)qh[(GQ)])[lane]; \
                float s0 = g3_wsum(k0.x * QQ.x + k0.y * QQ.y + k0.z * QQ.z + k0.w * QQ.w) * scale; \
                float s1 = g3_wsum(k1.x * QQ.x + k1.y * QQ.y + k1.z * QQ.z + k1.w * QQ.w) * scale; \
                if (!e1) s1 = -INFINITY; \
                float mn = fmaxf(fmaxf((MM), s0), s1); \
                float r = g3_expf((MM) - mn); \
                float f0 = g3_expf(s0 - mn); \
                float f1 = e1 ? g3_expf(s1 - mn) : 0.0f; \
                (LL) = (LL) * r + f0 + f1; \
                (A0) = (A0) * r + f0 * v0.x + f1 * v1.x; \
                (A1) = (A1) * r + f0 * v0.y + f1 * v1.y; \
                (A2) = (A2) * r + f0 * v0.z + f1 * v1.z; \
                (A3) = (A3) * r + f0 * v0.w + f1 * v1.w; \
                (MM) = mn; \
            } while (0)
            G3U2(0, m0, l0, a00, a01, a02, a03);
            G3U2(1, m1, l1, a10, a11, a12, a13);
            G3U2(2, m2, l2, a20, a21, a22, a23);
#undef G3U2
        }
        if (lane == 0) {
            pm[wid][0] = m0; pl[wid][0] = l0;
            pm[wid][1] = m1; pl[wid][1] = l1;
            pm[wid][2] = m2; pl[wid][2] = l2;
        }
        pa[wid][0][lane * 4 + 0] = a00; pa[wid][0][lane * 4 + 1] = a01;
        pa[wid][0][lane * 4 + 2] = a02; pa[wid][0][lane * 4 + 3] = a03;
        pa[wid][1][lane * 4 + 0] = a10; pa[wid][1][lane * 4 + 1] = a11;
        pa[wid][1][lane * 4 + 2] = a12; pa[wid][1][lane * 4 + 3] = a13;
        pa[wid][2][lane * 4 + 0] = a20; pa[wid][2][lane * 4 + 1] = a21;
        pa[wid][2][lane * 4 + 2] = a22; pa[wid][2][lane * 4 + 3] = a23;
        __syncthreads();
        if (tid < 128) {
            for (int g = 0; g < 3; g++) {
                float M = -INFINITY;
                for (int w = 0; w < nwarp; w++)
                    if (pl[w][g] > 0.0f && pm[w][g] > M) M = pm[w][g];
                float acc = 0.0f, L = 0.0f;
                for (int w = 0; w < nwarp; w++) {
                    if (pl[w][g] <= 0.0f) continue;
                    float r = g3_expf(pm[w][g] - M);
                    acc += r * pa[w][g][tid];
                    L += r * pl[w][g];
                }
                float *po = part + (size_t)(kvh * nsplit + sp) * 3 * 130 + g * 130;
                if (tid == 0) { po[0] = M; po[1] = L; }
                po[2 + tid] = acc;
            }
        }
    }
    __syncthreads();
    if (blockIdx.x == 0) {
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = gen; }
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) {
            volatile int *_fl = (volatile int *)(bar + _i * 32);
            while (*_fl < gen) { asm volatile("s_sleep 64;"); }
        }
        __syncthreads();
        if (tid == 0) __threadfence();
        __syncthreads();
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x)
            ((volatile int *)(bar + _i * 32))[1] = gen;
    } else if (tid == 0) {
        __threadfence();
        ((volatile int *)(bar + blockIdx.x * 32))[0] = gen;
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1);
        while (*_rl < gen) { asm volatile("s_sleep 64;"); }
        __threadfence();
    }
    __syncthreads();
    if ((int)blockIdx.x < heads && tid < 128) {
        int h = (int)blockIdx.x;
        int hv = h / 3;
        int g = h - hv * 3;
        float M = -INFINITY;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + (size_t)(hv * nsplit + s) * 3 * 130 + g * 130;
            if (po[1] > 0.0f && po[0] > M) M = po[0];
        }
        float acc = 0.0f, L = 0.0f;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + (size_t)(hv * nsplit + s) * 3 * 130 + g * 130;
            if (po[1] <= 0.0f) continue;
            float r = g3_expf(po[0] - M);
            acc += r * po[2 + tid];
            L += r * po[1];
        }
        out[h * 128 + tid] = acc / L;
    }
}

__global__ void attention_decode_gqa3_h128_merge(
    const float *part, float *out, int heads, int kv_heads, int nsplit)
{
    int h = (int)blockIdx.x;
    int tid = (int)threadIdx.x;
    if (h >= heads || tid >= 128) return;
    int kvh = h / 3;
    int g = h - kvh * 3;
    const float *base = part + (size_t)kvh * nsplit * 3 * 130 + g * 130;
    float M = -INFINITY;
    for (int sp = 0; sp < nsplit; sp++) {
        const float *po = base + (size_t)sp * 3 * 130;
        if (po[1] > 0.0f && po[0] > M) M = po[0];
    }
    float acc = 0.0f, L = 0.0f;
    for (int sp = 0; sp < nsplit; sp++) {
        const float *po = base + (size_t)sp * 3 * 130;
        if (po[1] <= 0.0f) continue;
        float r = g3_expf(po[0] - M);
        acc += r * po[2 + tid];
        L += r * po[1];
    }
    out[h * 128 + tid] = acc / L;
}
#endif

#ifdef KUDACC_AMDGPU
/* GQA2 hd=128 single-head split-N attention: block 256 (8 warps), grid
 * heads*nsplit, resident-grid barrier then merge. */
__global__ void attention_decode_gqa2_h16_hsplit(
    const float *q, const float *K, const float *V, float *out, float *part,
    int heads, int kv_heads, int hd, int plen, float scale, int khalf,
    int nsplit, int *bar, int gen)
{
    __shared__ __align__(16) float qh[128];
    __shared__ float pm[8], pl[8];
    __shared__ float pa[8][128];
    int blk = (int)blockIdx.x;
    int h = blk / nsplit;
    int sp = blk - h * nsplit;
    int tid = (int)threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = (int)(blockDim.x >> 5);
    if (h < heads) {
        int kvh = h * kv_heads / heads;
        int nd = hd >> 2;
        for (int d = tid; d < hd; d += (int)blockDim.x)
            qh[d] = q[h * hd + d];
        __syncthreads();
        const float4 *qh4 = (const float4 *)qh;
        float4 q0 = qh4[lane < nd ? lane : 0];
        int chunk = (plen + nsplit - 1) / nsplit;
        int p_lo = sp * chunk;
        int p_hi = p_lo + chunk;
        if (p_hi > plen) p_hi = plen;
        float m = -INFINITY, l = 0.0f;
        float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
        size_t row = (size_t)kv_heads * hd;
        size_t kvo = (size_t)kvh * hd;
        for (int p = p_lo + wid; p < p_hi; p += 4 * nwarp) {
            int p1 = p + nwarp, p2 = p + 2 * nwarp, p3 = p + 3 * nwarp;
            int e1 = p1 < p_hi, e2 = p2 < p_hi, e3 = p3 < p_hi;
            float4 k0 = g3_ld4(K, kvo, (size_t)p * row, lane, khalf);
            float4 v0 = g3_ld4(V, kvo, (size_t)p * row, lane, khalf);
            float4 k1 = make_float4(0, 0, 0, 0), v1 = k1, k2 = k1, v2 = k1,
                   k3 = k1, v3 = k1;
            if (e1) {
                k1 = g3_ld4(K, kvo, (size_t)p1 * row, lane, khalf);
                v1 = g3_ld4(V, kvo, (size_t)p1 * row, lane, khalf);
            }
            if (e2) {
                k2 = g3_ld4(K, kvo, (size_t)p2 * row, lane, khalf);
                v2 = g3_ld4(V, kvo, (size_t)p2 * row, lane, khalf);
            }
            if (e3) {
                k3 = g3_ld4(K, kvo, (size_t)p3 * row, lane, khalf);
                v3 = g3_ld4(V, kvo, (size_t)p3 * row, lane, khalf);
            }
            float s0 = g3_wsum(k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w) * scale;
            float s1 = g3_wsum(k1.x * q0.x + k1.y * q0.y + k1.z * q0.z + k1.w * q0.w) * scale;
            float s2 = g3_wsum(k2.x * q0.x + k2.y * q0.y + k2.z * q0.z + k2.w * q0.w) * scale;
            float s3 = g3_wsum(k3.x * q0.x + k3.y * q0.y + k3.z * q0.z + k3.w * q0.w) * scale;
            if (!e1) s1 = -INFINITY;
            if (!e2) s2 = -INFINITY;
            if (!e3) s3 = -INFINITY;
            float mn = fmaxf(fmaxf(fmaxf(m, s0), fmaxf(s1, s2)), s3);
            float r = g3_expf(m - mn);
            float f0 = g3_expf(s0 - mn);
            float f1 = e1 ? g3_expf(s1 - mn) : 0.0f;
            float f2 = e2 ? g3_expf(s2 - mn) : 0.0f;
            float f3 = e3 ? g3_expf(s3 - mn) : 0.0f;
            l = l * r + f0 + f1 + f2 + f3;
            a0 = a0 * r + f0 * v0.x + f1 * v1.x + f2 * v2.x + f3 * v3.x;
            a1 = a1 * r + f0 * v0.y + f1 * v1.y + f2 * v2.y + f3 * v3.y;
            a2 = a2 * r + f0 * v0.z + f1 * v1.z + f2 * v2.z + f3 * v3.z;
            a3 = a3 * r + f0 * v0.w + f1 * v1.w + f2 * v2.w + f3 * v3.w;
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
            for (int w = 0; w < nwarp; w++)
                if (pl[w] > 0.0f && pm[w] > M) M = pm[w];
            float acc = 0.0f, L = 0.0f;
            for (int w = 0; w < nwarp; w++) {
                if (pl[w] <= 0.0f) continue;
                float r = g3_expf(pm[w] - M);
                acc += r * pa[w][tid];
                L += r * pl[w];
            }
            float *po = part + ((size_t)h * nsplit + sp) * 130u;
            if (tid == 0) { po[0] = M; po[1] = L; }
            po[2 + tid] = acc;
        }
    }
    __syncthreads();
    if (blockIdx.x == 0) {
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = gen; }
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) {
            volatile int *_fl = (volatile int *)(bar + _i * 32);
            while (*_fl < gen) { asm volatile("s_sleep 32;"); }
        }
        __syncthreads();
        if (tid == 0) __threadfence();
        __syncthreads();
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x)
            ((volatile int *)(bar + _i * 32))[1] = gen;
    } else if (tid == 0) {
        __threadfence();
        ((volatile int *)(bar + blockIdx.x * 32))[0] = gen;
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1);
        while (*_rl < gen) { asm volatile("s_sleep 32;"); }
        __threadfence();
    }
    __syncthreads();
    if (sp == 0 && h < heads && tid < 128) {
        float M = -INFINITY;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + ((size_t)h * nsplit + s) * 130u;
            if (po[1] > 0.0f && po[0] > M) M = po[0];
        }
        float acc = 0.0f, L = 0.0f;
        for (int s = 0; s < nsplit; s++) {
            const float *po = part + ((size_t)h * nsplit + s) * 130u;
            if (po[1] <= 0.0f) continue;
            float r = g3_expf(po[0] - M);
            acc += r * po[2 + tid];
            L += r * po[1];
        }
        out[h * 128 + tid] = acc / L;
    }
}

/* GQA2 hd=128 single-head split-2 attention with in-kernel merge barrier:
 * grid = heads * 2 blocks of 512 threads. */
__global__ void attention_decode_gqa2_h16_split2(
    const float *q, const float *K, const float *V, float *out, float *part,
    int heads, int kv_heads, int hd, int plen, float scale, int khalf,
    int *bar, int gen)
{
    __shared__ __align__(16) float qh[128];
    __shared__ float pm[16], pl[16];
    __shared__ float pa[16][128];
    int blk = (int)blockIdx.x;
    int h = blk >> 1;
    int sp = blk & 1;
    int tid = (int)threadIdx.x, wid = tid >> 5, lane = tid & 31;
    int nwarp = (int)(blockDim.x >> 5);
    if (h < heads) {
        int kvh = h * kv_heads / heads;
        int nd = hd >> 2;
        for (int d = tid; d < hd; d += (int)blockDim.x)
            qh[d] = q[h * hd + d];
        __syncthreads();
        const float4 *qh4 = (const float4 *)qh;
        float4 q0 = qh4[lane < nd ? lane : 0];
        int chunk = (plen + 1) >> 1;
        int p_lo = sp * chunk;
        int p_hi = p_lo + chunk;
        if (p_hi > plen) p_hi = plen;
        float m = -INFINITY, l = 0.0f;
        float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
        size_t row = (size_t)kv_heads * hd;
        size_t kvo = (size_t)kvh * hd;
        for (int p = p_lo + wid; p < p_hi; p += 4 * nwarp) {
            int p1 = p + nwarp, p2 = p + 2 * nwarp, p3 = p + 3 * nwarp;
            int e1 = p1 < p_hi, e2 = p2 < p_hi, e3 = p3 < p_hi;
            float4 k0 = g3_ld4(K, kvo, (size_t)p * row, lane, khalf);
            float4 v0 = g3_ld4(V, kvo, (size_t)p * row, lane, khalf);
            float4 k1 = make_float4(0, 0, 0, 0), v1 = k1, k2 = k1, v2 = k1,
                   k3 = k1, v3 = k1;
            if (e1) {
                k1 = g3_ld4(K, kvo, (size_t)p1 * row, lane, khalf);
                v1 = g3_ld4(V, kvo, (size_t)p1 * row, lane, khalf);
            }
            if (e2) {
                k2 = g3_ld4(K, kvo, (size_t)p2 * row, lane, khalf);
                v2 = g3_ld4(V, kvo, (size_t)p2 * row, lane, khalf);
            }
            if (e3) {
                k3 = g3_ld4(K, kvo, (size_t)p3 * row, lane, khalf);
                v3 = g3_ld4(V, kvo, (size_t)p3 * row, lane, khalf);
            }
            float s0 = g3_wsum(k0.x * q0.x + k0.y * q0.y + k0.z * q0.z + k0.w * q0.w) * scale;
            float s1 = g3_wsum(k1.x * q0.x + k1.y * q0.y + k1.z * q0.z + k1.w * q0.w) * scale;
            float s2 = g3_wsum(k2.x * q0.x + k2.y * q0.y + k2.z * q0.z + k2.w * q0.w) * scale;
            float s3 = g3_wsum(k3.x * q0.x + k3.y * q0.y + k3.z * q0.z + k3.w * q0.w) * scale;
            if (!e1) s1 = -INFINITY;
            if (!e2) s2 = -INFINITY;
            if (!e3) s3 = -INFINITY;
            float mn = fmaxf(fmaxf(fmaxf(m, s0), fmaxf(s1, s2)), s3);
            float r = g3_expf(m - mn);
            float f0 = g3_expf(s0 - mn);
            float f1 = e1 ? g3_expf(s1 - mn) : 0.0f;
            float f2 = e2 ? g3_expf(s2 - mn) : 0.0f;
            float f3 = e3 ? g3_expf(s3 - mn) : 0.0f;
            l = l * r + f0 + f1 + f2 + f3;
            a0 = a0 * r + f0 * v0.x + f1 * v1.x + f2 * v2.x + f3 * v3.x;
            a1 = a1 * r + f0 * v0.y + f1 * v1.y + f2 * v2.y + f3 * v3.y;
            a2 = a2 * r + f0 * v0.z + f1 * v1.z + f2 * v2.z + f3 * v3.z;
            a3 = a3 * r + f0 * v0.w + f1 * v1.w + f2 * v2.w + f3 * v3.w;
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
            for (int w = 0; w < nwarp; w++)
                if (pl[w] > 0.0f && pm[w] > M) M = pm[w];
            float acc = 0.0f, L = 0.0f;
            for (int w = 0; w < nwarp; w++) {
                if (pl[w] <= 0.0f) continue;
                float r = g3_expf(pm[w] - M);
                acc += r * pa[w][tid];
                L += r * pl[w];
            }
            float *po = part + (size_t)h * 2u * 130u + sp * 130u;
            if (tid == 0) { po[0] = M; po[1] = L; }
            po[2 + tid] = acc;
        }
    }
    __syncthreads();
    if (blockIdx.x == 0) {
        if (tid == 0) { __threadfence(); ((volatile int *)bar)[0] = gen; }
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x) {
            volatile int *_fl = (volatile int *)(bar + _i * 32);
            while (*_fl < gen) { asm volatile("s_sleep 64;"); }
        }
        __syncthreads();
        if (tid == 0) __threadfence();
        __syncthreads();
        for (int _i = tid; _i < (int)gridDim.x; _i += (int)blockDim.x)
            ((volatile int *)(bar + _i * 32))[1] = gen;
    } else if (tid == 0) {
        __threadfence();
        ((volatile int *)(bar + blockIdx.x * 32))[0] = gen;
        volatile int *_rl = (volatile int *)(bar + blockIdx.x * 32 + 1);
        while (*_rl < gen) { asm volatile("s_sleep 64;"); }
        __threadfence();
    }
    __syncthreads();
    if ((blk & 1) == 0 && h < heads && tid < 128) {
        const float *pa0 = part + (size_t)h * 2u * 130u;
        const float *pa1 = pa0 + 130u;
        float M = -INFINITY;
        if (pa0[1] > 0.0f) M = pa0[0];
        if (pa1[1] > 0.0f && pa1[0] > M) M = pa1[0];
        float acc = 0.0f, L = 0.0f;
        if (pa0[1] > 0.0f) {
            float r = g3_expf(pa0[0] - M);
            acc += r * pa0[2 + tid];
            L += r * pa0[1];
        }
        if (pa1[1] > 0.0f) {
            float r = g3_expf(pa1[0] - M);
            acc += r * pa1[2 + tid];
            L += r * pa1[1];
        }
        out[h * 128 + tid] = acc / L;
    }
}
#endif

#ifdef __cplusplus
}
#endif