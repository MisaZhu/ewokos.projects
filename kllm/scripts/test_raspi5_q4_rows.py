"""Compare the Pi 5 and generic row kernels on an ARM64 host with dot product support."""
import os
from pathlib import Path
import subprocess
import tempfile


def run():
    root = Path(__file__).resolve().parents[1]
    compiler = [
        os.environ.get("CXX", "c++"), "-std=c++17", "-O3", "-pthread", "-march=armv8.2-a+dotprod",
        "-I", root / "include", root / "scripts" / "raspi5_q4_rows.cpp",
        root / "src" / "gguf.cpp", root / "src" / "ops.cpp", root / "src" / "quant.cpp",
    ]
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "rows"
        reference = None
        for target, flags in (("generic", []), ("raspi5", ["-DKLLM_RASPI5=1"])):
            subprocess.run(compiler + flags + ["-o", binary], check=True)
            for threads in range(1, 5):
                # The row pool reads the thread count once, on first use.
                env = dict(os.environ, KLLM_THREADS=str(threads))
                output = subprocess.check_output([binary], env=env, timeout=60)
                if reference is None:
                    reference = output
                    values = sum(len(line.split()) - 5 for line in output.splitlines())
                    if not values:
                        raise RuntimeError("No row results")
                if output != reference:
                    for a, b in zip(reference.splitlines(), output.splitlines()):
                        if a != b:
                            case = " ".join(a.decode().split()[:5])
                            raise RuntimeError(f"{target}, {threads} threads: mismatch in {case}")
                    raise RuntimeError(f"{target}, {threads} threads: result count differs")
                print(f"PASS {target}, {threads} threads, {values} floats")


if __name__ == "__main__":
    run()
