/*
 * kudacc freestanding stub <cuda_fp16.h>.
 * M1 supports fp16 only as a storage/bitcast format: __half is the kfe
 * native `half` type and the conversion helpers are kfe builtins.
 * fp16 arithmetic operators are M3 scope.
 */
#ifndef _KUDACC_CUDA_FP16_H
#define _KUDACC_CUDA_FP16_H

#include <stdint.h>

typedef half __half;

float          __half2float(__half h);
__half         __float2half(float f);
__half         __ushort_as_half(unsigned short u);
unsigned short __half_as_ushort(__half h);

#endif /* _KUDACC_CUDA_FP16_H */