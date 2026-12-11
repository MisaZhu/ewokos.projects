# kudacc — in-house nvcc-compatible device compiler for KUDA

`kudacc` compiles the KUDA CUDA subset (the `extern "C"` C-style kernels in
`projects/kuda/libs/kuda/ops/*.cu`) to per-platform GPU binaries **without any
NVIDIA toolchain**. One CUDA source produces both an NVIDIA `sm_87` cubin
(Orin Nano / GA10B) and a Qualcomm Adreno 690 `q8b` image (8gen3), unified by the
KUDA `kfatbin` container that `libkuda` selects from at load time by backend arch.

It replaces the OrbStack `nvcc` flow and the hand-written `kernel_spec[]` tables
in `hardwares/qcom/8gen3/system/libs/kuda/tools/generate.c` with a real frontend
+ metadata-driven backends.

## Pipeline

```
.cu ── host cc -E -nostdinc (include/ stub headers)
    ── kfe        CUDA C parser (fork of opencl clc) → AST
    ── codegen    GLSL ES 3.10 compute per kernel + kmeta sidecar
    ── kudacc-nv  pglcompiler FE + nvcompiler   → sm_87 SASS → cubin
    ── kudacc-qc  pglcompiler FE + adrenocompiler → ir3/a6xx → q8b image
    ── kfatbin pack {sm_87 entry, q8b entry}
libkuda: kfatbin probe/select by backend arch → existing module_load_image paths
```

The two backends are **separate executables** spawned by the driver (mirrors
nvcc's `cicc`/`ptxas` phase design): `nvcompiler` and `adrenocompiler` both
implement the `pglc_*` contract symbols and cannot link into one binary.

The intermediate is GLSL ES 3.10 + a binary metadata sidecar (`src/kmeta.h`):
the backends never re-parse CUDA. They compile the embedded GLSL through the
shared `pglcompiler` frontend, reflect scalar uniforms (`p<ordinal>`) to dword
offsets, remap SSBO bindings, and pack the per-target artifact.

## Build & test

Host clang/gcc only (no OrbStack/VM). Not part of the EwokOS target image.

```sh
make            # bin/kudacc + bin/kudacc-nv + bin/kudacc-qc
make test       # host suites: test_kfe / test_scope / test_codegen / test_pack
make check-ops  # compile scripts/ops_all.cu for BOTH targets + validate artifacts
```

`make check-ops` runs the whole device-compilation pipeline on the real ops TU
(33 kernels) and validates each artifact against its loader contract:

- `bin/verify_multi` parses the cubin with the **real** `projects/kuda`
  `cubin_parse` and checks every kernel's text/reg/exit/param-window fit.
- `bin/verify_q8b` validates the q8b image against the exact structural contract
  of the qcom8gen3 module loader (`kuda/src/image.c q8b_module_parse`).

Numerical on-device parity is hardware-gated (no Adreno model in QEMU; the
q8b board has no host ssh route, the GA10B path runs via `projects/llm` on
Orin Nano). `check-ops` proves the compilation pipeline + loader contracts.

## Usage

```sh
# default: both targets → ops.kfatbin
bin/kudacc -o ops.kfatbin projects/kuda/scripts/ops_all.cu

# single target
bin/kudacc --target orin.nano  -cubin -o ops.cubin ops.cu   # sm_87 cubin
bin/kudacc --target qcom8gen3        -o ops.q8b   ops.cu   # Adreno q8b image

# inspect intermediates (.i/.kmeta/.glsl/.cubin/.q8b kept in CWD)
bin/kudacc --target all -keep -v -o ops.kfatbin ops.cu
```

`projects/kuda/scripts/build_kfatbin.sh` wraps the default flow to regenerate
`projects/kuda/cubin/ops.kfatbin`.

### CLI matrix vs nvcc

| Flag | Status |
| --- | --- |
| `-o`, `-I`, `-D`, `-U`, `-E` | supported |
| `-std=c++11/14/17` | supported (preprocessor language mode) |
| `-arch=sm_87`, `-gencode arch=compute_87,code=sm_87` | supported (sm_87 only) |
| `-cubin`, `-fatbin`, `--kfatbin` (default) | supported output modes |
| `--target qcom8gen3\|orin.nano\|all` | kudacc extension (default `all`) |
| `-O0..3` | accepted; M1 optimization pipeline is fixed |
| `-Xcompiler`, `-Xptxas`, `-Xcicc`, `-ccbin`, `--threads` | forwarded / warn-and-ignore |
| `-lineinfo`, `-G`, `-w`, `--expt-relaxed-constexpr`, … | warn-and-ignore (benign) |
| unknown `-…` | warn-and-ignore |
| `-c`, `-dc`, `-rdc=true`, `-shared`, `-lib`, `-ptx` | **declined** (host phase / no PTX stage in M1) |
| `-use_fast_math`, `--fmad=false`, `-ftz=true`, `-prec-div=false` | **declined** (semantics-changing) |
| other `-arch`/`-gencode` | **declined** (M1 targets sm_87 only) |

`-fatbin` keeps the NVIDIA-fatbin meaning for sm_87-only builds; `--kfatbin`
is the explicit multi-arch container mode (also the default).

## gridDim / blockDim

Codegen emits `gridDim` as `u_gdimx/y/z` uniforms and `blockDim` as
`gl_WorkGroupSize`. Both backends rewrite the `u_gdim` loads to
`load_num_workgroups`, which each backend reads from the dispatch grid the
launcher already fills:

- **nv**: the QMD grid fields (`c[0][0x0c]`).
- **qc**: the ir3 `IR3_DP_CS(num_work_groups_x)` driver param, filled per
  dispatch by the g2dd daemon (`adreno_3d.c`).

`blockDim` (`gl_WorkGroupSize`) is constant-folded from the baked `local_size`,
so it needs no runtime wiring. This uses the *existing* grid fields on both
targets — no q8b record-format bump or launch-path change is required, and
`generate.c` v1 images keep loading unchanged.

## Milestones

- **M1 (this pass)** — device compilation of the entire in-tree ops subset
  end-to-end on both platforms (33 kernels, 0 TU failures). `extern "C"`
  C-style CUDA: no templates/WMMA/double/dynamic parallelism (declined with
  file:line diagnostics; `ops/gpu/*` tiled/wmma kernels skipped with a warning).
- **M2** — host compilation + `<<<grid,block,smem,stream>>>` lowering to
  `kuLaunchKernel`, generated registration ctor embedding the kfatbin,
  cudart-style stubs mapping onto the driver API.
- **M3** — templates/limited overloads, fp16 arithmetic, `-ptx` emission,
  WMMA/HMMA, additional archs (v3d via the same GLSL stage), multi-arch
  `-gencode` kfatbin entries.

"100% nvcc" is a staged target, not M1: the CLI and phase model are nvcc-shaped
from day one so coverage can grow without rework.

## Source layout

```
src/driver.c          nvcc-compatible CLI + phase orchestration
src/kfe/              CUDA frontend (fork of opencl clc): lex/parse/types/builtins
src/codegen/glsl.c    GLSL ES 3.10 emission + kmeta sidecar
src/kmeta.h           shared kernel-metadata sidecar format
src/kfatbin_pack.c    kudacc-side kfatbin packer
backends/nv/main.c    kmeta → sm_87 multi-kernel cubin
backends/qc/main.c    kmeta → Adreno 690 q8b image
include/              freestanding stub headers (stdint/math/float/…)
tests/                host suites + artifact verifiers (verify_multi/verify_q8b)
```

## License

MIT (see source headers). Vendored mesa frontend/backend trees keep their
upstream licenses.