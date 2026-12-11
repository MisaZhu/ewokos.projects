/*
 * glsl.h - kudacc CUDA -> GLSL ES 3.10 compute code generator.  Walks the kfe
 * AST for one __global__ kernel and emits a compute shader the on-device mesa
 * compiler accepts through pglc_compile_compute_raw(), plus the kmeta record
 * both backends consume.  See src/codegen/glsl.c for the lowering model.
 */
#ifndef KUDACC_GLSL_H
#define KUDACC_GLSL_H

#include "../kfe/kfe.h"
#include "../kmeta.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Emit GLSL for one kernel.  Returns malloc'd shader text (caller frees) or
 * NULL with a diagnostic in err.  Fills *meta (name, params, local_size,
 * shared_size, rows_per_group, grid_dim_present, ...).  uniform_dword and
 * blob fields are left for the backend to fill via reflection. */
char *kudacc_glsl_kernel(kfe_program *prog, kfe_function *kernel,
                         struct kmeta_kernel *meta, char *err, size_t errsz);

/* Build the complete binary sidecar (kmeta_header + records + GLSL payload)
 * for every kernel in prog.  Returns malloc'd bytes (caller frees) and sets
 * *out_bytes, or NULL with err.  Skips out-of-subset kernels with a warning
 * collected in err only when ALL kernels decline. */
uint8_t *kudacc_glsl_sidecar(kfe_program *prog, size_t *out_bytes,
                             char *err, size_t errsz);

#ifdef __cplusplus
}
#endif

#endif /* KUDACC_GLSL_H */