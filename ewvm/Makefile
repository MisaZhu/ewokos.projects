# ewvm - AArch64 virtual machine for EwokOS (projects/ewvm)
#
# Self-contained full-system emulator (virt machine compatible): PL011,
# PL031, GICv2, virtio-mmio (blk, net, gpu, input, rng), FDT builder and
# Linux arm64 Image/initrd boot.  Runs as a normal EwokOS xwin app
# (virtio-gpu scanout + keyboard/mouse/network via the host) and also on
# the build host through `make test` (headerless/serial mode).

PROJS_ROOT_DIR=..
include $(PROJS_ROOT_DIR)/make.inc

SRCS = src/cpu.c \
        src/jit.c \
	src/mem.c \
	src/gic.c \
	src/uart.c \
	src/rtc.c \
	src/fdt.c \
	src/disk.c \
	src/virtio_mmio.c \
	src/virtio_blk.c \
	src/virtio_net.c \
	src/virtio_gpu.c \
	src/virtio_input.c \
	src/virtio_rng.c \
	src/machine.c \
	src/inflate.c \
	src/vm.c \
	src/host.c \
	src/main.c

TASK_OBJS = $(patsubst src/%.c,$(ARCH)/src/%.o,$(SRCS))

TASK = ewvm
BUILD_DIR = $(EWOKOS_ROOT_DIR)/system/build_$(ARCH)/$(HW)/rootfs/apps/$(TASK)

HOST_CC ?= cc
HOST_TEST_SRCS = $(filter-out src/main.c,$(SRCS))
HOST_TEST_BIN = tests/test_ewvm

all: $(TASK)

$(TASK): $(TASK_OBJS) \
		$(SDK_DIR)/lib/libewoksys.a \
		$(SDK_DIR)/lib/libx.a \
		$(SDK_DIR)/lib/libgraph.a \
		$(SDK_DIR)/lib/libfont.a \
		$(SDK_DIR)/lib/libgterminal.a \
		$(SDK_DIR)/lib/libtextgrid.a \
		$(SDK_DIR)/lib/libewokstl.a \
		$(SDK_DIR)/lib/libopenlibm.a
	mkdir -p $(BUILD_DIR)
	$(LD) -Ttext=100 $(TASK_OBJS) -o $(BUILD_DIR)/$(TASK) $(LDFLAGS) $(EWOK_LIB_X) -lgterminal -ltextgrid $(EWOK_LIB_GRAPH) -lntpc -lsocket -lopenlibm $(EWOK_LIBC)
	cp -r res $(BUILD_DIR)

# Host-side unit tests: build the emulator core with the host compiler in
# headless/serial mode and run the built-in selftest guest plus a few disk
# and key-map checks.  Does not touch the cross objects.
test:
	$(HOST_CC) -std=c99 -O1 -g -Wall -Wextra -D_DEFAULT_SOURCE -Iinclude \
		$(HOST_TEST_SRCS) tests/test_ewvm.c -o $(HOST_TEST_BIN)
	./$(HOST_TEST_BIN)

clean:
	rm -f $(TASK_OBJS) $(HOST_TEST_BIN)

.PHONY: all test clean
