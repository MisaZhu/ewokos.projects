#!/bin/sh
# Build the nshrt EwokOS ELF: build/ewokos/aarch64/nshrt — NSH apps on xserverd.
#
# Reuses the nshdesk sibling project (no desktop, no deskd):
#   1. Cross-compile nshdesk's `nsh-ewokos-runtime` Rust staticlib (profile-slim)
#      exactly like nshdesk/scripts/build-nsh-native.sh (musl ABI redirect via
#      musl_redefine.syms, zero Linux svc).
#   2. Compile nshdesk's ewok_abi/{musl_shim,desk_bridge,term_bridge}.c plus
#      nshrt's own runtime/main.c (no zygote) and bridge/desk_x.c (desk_* client
#      API implemented on libx/xwin — replaces libdesk.a + /dev/desk).
#   3. Build libdui.a / libplatform.a from nshdesk sources locally.
#   4. Link with nshdesk's ewok_rust.ld against libx + EwokOS SDK libs.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

NSHDESK="${NSHDESK_DIR:-$ROOT/../nshdesk}"
if [ ! -f "$NSHDESK/Cargo.toml" ]; then
    echo "error: nshdesk sibling project not found at $NSHDESK (set NSHDESK_DIR=...)" >&2
    exit 1
fi
NSHDESK="$(cd "$NSHDESK" && pwd)"
ABI="$NSHDESK/nsh/runtime/ewok_abi"

if [ -n "${EWOKOS_DIR:-}" ]; then
    EWOKOS_DIR="$EWOKOS_DIR"
elif [ -d "$ROOT/../../system/basic" ] || [ -d "$ROOT/../../kernel" ]; then
    EWOKOS_DIR="$(cd "$ROOT/../.." && pwd)"
else
    EWOKOS_DIR="$ROOT/../ewokos"
fi
EWOK_SDK="${EWOKOS_SDK:-$EWOKOS_DIR/system/build_aarch64/virt}"
if [ -z "${EWOK_TC:-}" ]; then
    CC_PATH="$(command -v aarch64-none-elf-gcc 2>/dev/null || true)"
    if [ -n "$CC_PATH" ]; then
        EWOK_TC="$(dirname "$CC_PATH")"
    fi
fi
if [ -z "${EWOK_TC:-}" ] || [ ! -x "$EWOK_TC/aarch64-none-elf-gcc" ]; then
    echo "error: aarch64-none-elf-gcc not found. Add arm-gnu-toolchain bin/ to PATH or set EWOK_TC=/path/to/toolchain/bin" >&2
    exit 1
fi
if [ ! -d "$EWOK_SDK/include" ]; then
    echo "error: EwokOS SDK not found at $EWOK_SDK. Set EWOKOS_DIR=/path/to/ewokos (or EWOKOS_SDK=...)" >&2
    exit 1
fi
EWOK_SDK="$(cd "$EWOK_SDK" && pwd)"
EWOK_TC="$(cd "$EWOK_TC" && pwd)"
EWOK_TC_ROOT="$(cd "$EWOK_TC/.." && pwd)"

EWOK_CC="$EWOK_TC/aarch64-none-elf-gcc"
EWOK_AR="$EWOK_TC/aarch64-none-elf-ar"
EWOK_LD="$EWOK_TC/aarch64-none-elf-ld"
EWOK_OBJCOPY="$EWOK_TC/aarch64-none-elf-objcopy"
EWOK_OBJDUMP="$EWOK_TC/aarch64-none-elf-objdump"
EWOK_STRIP="$EWOK_TC/aarch64-none-elf-strip"

GCC_INC="$("$EWOK_CC" -print-file-name=include)"
NEWLIB_INC="$EWOK_TC_ROOT/aarch64-none-elf/include"
LIBGCC="$("$EWOK_CC" -print-libgcc-file-name)"
COMPAT_H="$ABI/ewok_compat.h"

OUT_DIR="${EWOK_OUT:-$ROOT/build/ewokos/aarch64}"
BOARD_BSP_LIBS="${BOARD_BSP_LIBS:--lbsp -larch_virt}"
OBJ_DIR="$OUT_DIR/obj"
mkdir -p "$OBJ_DIR"

FEATURES="${NSH_RUNTIME_FEATURES:-${NSH_FEATURES:-profile-slim}}"
RUST_LIB="$NSHDESK/target/aarch64-unknown-linux-musl/release/libnsh_ewokos_runtime.a"
NSHRT_BIN="$OUT_DIR/nshrt"
FEATURES_STAMP="$OUT_DIR/.nshrt-features"
BUILD_SIG="${FEATURES}|${EWOK_SDK}|${BOARD_BSP_LIBS}"

CFLAGS_COMMON="-march=armv8-a -Wall -Wextra -fPIC \
    -fno-builtin-memcpy -fno-builtin-memmove -fno-builtin-memset \
    -Wno-unused-parameter -mno-outline-atomics -std=gnu11 \
    -D__ewokos__=1 -DDESK_OS_EWOKOS=1 -DARCH_BOOST -DWOLFSSL_USER_SETTINGS -O3"
INC_COMMON="-I$EWOK_SDK/include \
    -I$NSHDESK/libs/protocol/include \
    -I$NSHDESK/libs/protocol/include/desk \
    -I$NSHDESK/libs/platform/include \
    -I$NSHDESK/libs/libdesk/include \
    -I$NSHDESK/libs/libdui/include"

prev_features=""
if [ -f "$FEATURES_STAMP" ]; then
    prev_features="$(cat "$FEATURES_STAMP" 2>/dev/null || true)"
fi
if [ "$prev_features" != "$BUILD_SIG" ]; then
    FORCE_NSHRT=1
fi

if [ ! -f "$NSHDESK/third_party/nsh/Cargo.toml" ]; then
    echo "error: nshdesk third_party/nsh submodule missing. Run: git -C $NSHDESK submodule update --init --recursive" >&2
    exit 1
fi
if ! command -v cargo >/dev/null 2>&1; then
    echo "error: cargo not found on PATH (nshrt reuses nshdesk's Rust runtime; install rustup + aarch64-unknown-linux-musl target)" >&2
    exit 1
fi

echo "[nshrt] syncing nshdesk NSH patch stack"
NSH_DIR="$NSHDESK/third_party/nsh" "$NSHDESK/scripts/sync-nsh-patches.sh"

echo "[nshrt] cargo build --release --target aarch64-unknown-linux-musl (features: $FEATURES)"
(
    cd "$NSHDESK"
    CC_aarch64_unknown_linux_musl="$EWOK_CC" \
    AR_aarch64_unknown_linux_musl="$EWOK_AR" \
    CFLAGS_aarch64_unknown_linux_musl="-march=armv8-a -I$EWOK_SDK/include -D__ewokos__=1 -DDESK_OS_EWOKOS=1 -mno-outline-atomics -include $COMPAT_H" \
    BINDGEN_EXTRA_CLANG_ARGS="--target=aarch64-unknown-linux-musl -I$EWOK_SDK/include -isystem $GCC_INC -isystem $NEWLIB_INC -D__ewokos__=1 -DDESK_OS_EWOKOS=1" \
    CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER="$ABI/rust_cdylib_linker.sh" \
    RUSTFLAGS="-C linker-flavor=ld.lld -C link-arg=--unresolved-symbols=ignore-all -C link-arg=--allow-shlib-undefined -C target-feature=-crt-static -C panic=abort -C relocation-model=pic --cfg rustix_use_libc" \
    cargo build --release --target aarch64-unknown-linux-musl -p nsh-ewokos-runtime --lib --no-default-features --features "$FEATURES"
)

if [ "${FORCE_NSHRT:-0}" != "1" ] && [ -x "$NSHRT_BIN" ]; then
    up_to_date=1
    if [ ! -x "$OUT_DIR/desk-sokol3d" ]; then
        up_to_date=0
    fi
    for dep in \
        "$RUST_LIB" \
        "$ROOT/runtime/main.c" \
        "$ROOT/bridge/desk_x.c" \
        "$ABI/musl_shim.c" \
        "$ABI/desk_bridge.c" \
        "$ABI/term_bridge.c" \
        "$ABI/ewok_compat.h" \
        "$ABI/ewok_rust.ld" \
        "$ABI/musl_redefine.syms" \
        "$NSHDESK/libs/libdui/src/dui_draw.c" \
        "$NSHDESK/libs/platform/src/ewokos/platform_ewokos.c" \
        "$NSHDESK/bin/media/desk_sokol3d.c" \
        "$EWOK_SDK/lib/libsokol.a" \
        "$0"; do
        if [ -e "$dep" ] && [ "$dep" -nt "$NSHRT_BIN" ]; then
            up_to_date=0
            break
        fi
    done
    if [ "$up_to_date" = "1" ]; then
        echo "[nshrt] $NSHRT_BIN is up to date (features: $FEATURES) — skipping objcopy/link/objdump"
        ls -lh "$NSHRT_BIN"
        exit 0
    fi
fi

echo "[nshrt] redefining musl ABI symbols on staticlib"
"$EWOK_OBJCOPY" --strip-debug \
    --redefine-syms="$ABI/musl_redefine.syms" \
    "$RUST_LIB" \
    "$OUT_DIR/libnsh_ewokos_runtime_ewok.a"

echo "[nshrt] compiling ewok_abi + nshrt runtime/bridge"
for f in musl_shim desk_bridge term_bridge; do
    "$EWOK_CC" $CFLAGS_COMMON $INC_COMMON \
        -c "$ABI/$f.c" -o "$OBJ_DIR/$f.o"
done
"$EWOK_CC" $CFLAGS_COMMON $INC_COMMON \
    -c "$ROOT/runtime/main.c" -o "$OBJ_DIR/nshrt_main.o"
"$EWOK_CC" $CFLAGS_COMMON $INC_COMMON \
    -c "$ROOT/bridge/desk_x.c" -o "$OBJ_DIR/desk_x.o"
# Pure protocol math (desk_shape_safe_rect & friends used by desk display.h
# inlines); no OS transport, so it links fine without libdesk.a.
"$EWOK_CC" $CFLAGS_COMMON $INC_COMMON \
    -c "$NSHDESK/libs/protocol/src/desk_geometry.c" -o "$OBJ_DIR/desk_geometry.o"

echo "[nshrt] building libdui.a / libplatform.a from nshdesk sources"
for f in "$NSHDESK"/libs/libdui/src/*.c "$NSHDESK"/libs/libdui/src/ewokos/*.c; do
    "$EWOK_CC" $CFLAGS_COMMON $INC_COMMON \
        -c "$f" -o "$OBJ_DIR/dui_$(basename "$f" .c).o"
done
"$EWOK_AR" rcs "$OUT_DIR/libdui.a" "$OBJ_DIR"/dui_*.o
"$EWOK_CC" $CFLAGS_COMMON $INC_COMMON \
    -c "$NSHDESK/libs/platform/src/ewokos/platform_ewokos.c" -o "$OBJ_DIR/platform_ewokos.o"
"$EWOK_AR" rcs "$OUT_DIR/libplatform.a" "$OBJ_DIR/platform_ewokos.o"

echo "[nshrt] linking $NSHRT_BIN"
"$EWOK_LD" -T "$ABI/ewok_rust.ld" --gc-sections \
    "$OBJ_DIR/nshrt_main.o" \
    "$OBJ_DIR/musl_shim.o" \
    "$OBJ_DIR/desk_bridge.o" \
    "$OBJ_DIR/term_bridge.o" \
    "$OBJ_DIR/desk_x.o" \
    "$OBJ_DIR/desk_geometry.o" \
    "$OUT_DIR/libnsh_ewokos_runtime_ewok.a" \
    "$OUT_DIR/libdui.a" \
    "$OUT_DIR/libplatform.a" \
    -L"$EWOK_SDK/lib" \
    -lx \
    -lwolfssl -lsocket -ldisplayman -ldisplay -lgraph -lfont -lfreetype -liconbuf \
    -lg2dclient -lpng -ljpeg -lgif -ltga -lsvg -lz -lopenlibm -lkeyb -lmouse \
    $BOARD_BSP_LIBS -ltinyjson \
    --start-group -lewoksys -lc -lgloss -lopenlibm "$LIBGCC" --end-group \
    -o "$OUT_DIR/nshrt.unstripped"

# Safety audit: only EwokOS's native syscall stubs may contain `svc`.
SVC_CNT=$("$EWOK_OBJDUMP" -d "$OUT_DIR/nshrt.unstripped" | grep -cE '\bsvc\b' || true)
echo "[nshrt] total svc instructions in ELF: $SVC_CNT (expected <= 8, EwokOS syscall0..3 only)"
if [ "$SVC_CNT" -gt 8 ]; then
    echo "ERROR: unexpected Linux svc instructions detected in $OUT_DIR/nshrt.unstripped!" >&2
    "$EWOK_OBJDUMP" -d "$OUT_DIR/nshrt.unstripped" | grep -B2 -E '\bsvc\b' | head -n 30 >&2
    exit 1
fi

cp "$OUT_DIR/nshrt.unstripped" "$NSHRT_BIN"
"$EWOK_STRIP" --strip-all "$NSHRT_BIN"

# Subsurface engine: nshdesk's desk-sokol3d linked against the same desk_x
# bridge (offscreen surfaces + registration shm), so NSH apps embedding a 3D
# viewport work on xserverd without deskd. Plain C entry: -Ttext=100 like
# nshdesk's EWOK_LINK, no Rust runtime involved.
echo "[nshrt] building desk-sokol3d subsurface engine"
# GPU boards stage libEGL/libGLESv2 into the SDK; libsokol.a there carries
# the GLES backend and needs those archives plus libcxx (mesa frontend).
GLES_ARCH=""
GLES_EXTRA=""
if [ -f "$EWOK_SDK/lib/libEGL.a" ] && [ -f "$EWOK_SDK/lib/libGLESv2.a" ]; then
    GLES_ARCH="$EWOK_SDK/lib/libEGL.a $EWOK_SDK/lib/libGLESv2.a"
    GLES_EXTRA="-lcxx"
fi
"$EWOK_CC" $CFLAGS_COMMON $INC_COMMON -I"$NSHDESK/bin/media" \
    -c "$NSHDESK/bin/media/desk_sokol3d.c" -o "$OBJ_DIR/desk_sokol3d.o"
"$EWOK_LD" -Ttext=100 --gc-sections \
    "$OBJ_DIR/desk_sokol3d.o" \
    "$OBJ_DIR/desk_x.o" \
    "$OBJ_DIR/desk_geometry.o" \
    "$EWOK_SDK/lib/libsokol.a" \
    $GLES_ARCH \
    "$OUT_DIR/libplatform.a" \
    -L"$EWOK_SDK/lib" \
    -lx \
    -lwolfssl -lsocket -ldisplayman -ldisplay -lgraph -lfont -lfreetype -liconbuf \
    -lg2dclient -lpng -ljpeg -lgif -ltga -lsvg -lz -lopenlibm -lkeyb -lmouse \
    $BOARD_BSP_LIBS -ltinyjson $GLES_EXTRA \
    --start-group -lewoksys -lc -lgloss -lopenlibm "$LIBGCC" --end-group \
    -o "$OUT_DIR/desk-sokol3d.unstripped"
SVC_CNT=$("$EWOK_OBJDUMP" -d "$OUT_DIR/desk-sokol3d.unstripped" | grep -cE '\bsvc\b' || true)
echo "[nshrt] desk-sokol3d svc instructions: $SVC_CNT (expected <= 8)"
if [ "$SVC_CNT" -gt 8 ]; then
    echo "ERROR: unexpected Linux svc instructions in desk-sokol3d!" >&2
    exit 1
fi
"$EWOK_STRIP" --strip-all "$OUT_DIR/desk-sokol3d.unstripped" -o "$OUT_DIR/desk-sokol3d"

printf '%s' "$BUILD_SIG" > "$FEATURES_STAMP"
ls -lh "$NSHRT_BIN" "$OUT_DIR/desk-sokol3d"