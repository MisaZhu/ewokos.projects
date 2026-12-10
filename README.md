# evokes.apps
more apps for evokes

Larger standalone projects built by `make projs` (see `Makefile`'s `DIRS`).
Highlights:

- **PyTorch** (`PyTorch/`) — milestone: an inference-first, PyTorch-compatible
  `torch` subset (libtorch.a C core + static `_torch` CPython builtin +
  pure-Python `torch`/`torch.nn` package) dispatching through KUDA on the
  CPython 3.12 port; guest suite in `data/test/pytorch/`
- **python** (`python/3.12/`) — static CPython 3.12 port; picks up `libtorch.a`
  conditionally (`WITH_TORCH`) and compiles `_torch` into the interpreter
- **kuda** (`kuda/`) — CUDA-driver-API-compatible compute layer (CPU sim +
  per-machine BSP back ends)
- **llm** (`llm/`) — on-device quantized LLM inference over KUDA
- GPU API stacks (`opengl/`, `vulkan/`, `opencl/`), `sdl2`, `imgui`, `nx11`,
  browser, `lighttpd`, `git`, emulators (`macemu`, `minivmac`, `nesemu`,
  `re3`) and games
