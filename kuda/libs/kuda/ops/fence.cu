/* fence.cu - device-scope memory fence ordering a global write before a
 * cross-thread read.  The fence makes the store visible device-wide; the
 * barrier then guarantees every thread has stored before any reads. */
#ifdef KUDA_SIM
#include "kuda_sim_shim.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* GPU-only ordering probe: the CPU sim runs threads sequentially and has
 * no cross-thread ordering to probe (sim_kernels.c never dispatches it),
 * so the whole kernel compiles out under KUDA_SIM. */
#ifndef KUDA_SIM
__global__ void fence_probe(const int *unused, int *p, int *q, int n)
{
    int t = blockIdx.x * blockDim.x + threadIdx.x;
    if (t < n)
        p[t] = t * 3 + 1;
    __threadfence();
    __syncthreads();
    if (t < n) {
        int s = t ^ 1;
        q[t] = p[s < n ? s : t];
    }
}

/* SIMD-group shuffle lane-pattern probe (Apple9 VIR_SHUFFLE device gate):
 * y[t] = butterfly sum of a[] over t's 32-lane group (5 xor steps), z[t] =
 * a[t^1] within the group.  Verifies the full 32-lane SIMD window (not the
 * 4-lane quad), the xor variant, and group isolation at blockDim 256 across
 * workgroups.  Launch n a multiple of blockDim so no lane diverges. */
__global__ void shuffle_probe(const int *a, int *y, int *z)
{
    int t = blockIdx.x * blockDim.x + threadIdx.x;
    int v = a[t];
    int s = v;
    s += __shfl_xor_sync(0xffffffffu, s, 16);
    s += __shfl_xor_sync(0xffffffffu, s, 8);
    s += __shfl_xor_sync(0xffffffffu, s, 4);
    s += __shfl_xor_sync(0xffffffffu, s, 2);
    s += __shfl_xor_sync(0xffffffffu, s, 1);
    y[t] = s;
    z[t] = __shfl_xor_sync(0xffffffffu, v, 1);
}
#endif

#ifdef __cplusplus
}
#endif
