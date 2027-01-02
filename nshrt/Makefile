# nshrt (ewokos/projects/nshrt) — NSH-framework apps on xserverd, no desktop.
#
# Reference: sibling project nshdesk, minus deskd/desktop/window management.
# xserverd + xwm own the screen; `/bin/nshrt` links the nshdesk Rust runtime
# against bridge/desk_x.c (desk_* client API on libx/xwin) instead of libdesk.
#
#   make            Build /bin/nshrt and install apps/ into $(SDK_DIR)/rootfs:
#                     /bin/nshrt                 runtime ELF
#                     /apps/nsh/<app>            nshrt apps (precompiled bundle.nshb)
#                     /apps/nsh/shared           shared NSH modules (from nshdesk)
#   make apps       Stage + precompile apps only (build/rootfs_overlay/apps/nsh)
#   make nshrt-bin  Build the runtime ELF only (build/ewokos/$(ARCH)/nshrt)
#
# Requires: aarch64-none-elf toolchain, EwokOS SDK (system/build_aarch64/virt),
# Rust (cargo/rustc + aarch64-unknown-linux-musl target) and an initialized
# nshdesk sibling checkout (third_party/nsh submodule).

PROJS_ROOT_DIR  ?= ..
ifneq ($(wildcard $(PROJS_ROOT_DIR)/make.inc),)
include $(PROJS_ROOT_DIR)/make.inc
# system/platform/$(ARCH)/make.rule clears .DEFAULT_GOAL; restore ours.
.DEFAULT_GOAL   := all
endif

EWOKOS_ROOT_DIR ?= $(abspath ../..)
EWOKOS_DIR      := $(abspath $(EWOKOS_ROOT_DIR))
SDK_DIR         ?= $(EWOKOS_DIR)/system/build_$(ARCH)/$(HW)
NSHDESK_DIR     ?= ../nshdesk
TARGET_DIR      ?= $(SDK_DIR)/rootfs

BUILD           := build
EWOK_OUT        := $(BUILD)/ewokos/$(ARCH)
OVERLAY         := $(BUILD)/rootfs_overlay
APPS_OUT        := $(OVERLAY)/apps/nsh

NSH_FEATURES    ?= profile-slim
BOARD_BSP_LIBS  := $(if $(strip $(BSP_LFLAGS)),$(strip $(BSP_LFLAGS)),-lbsp -larch_virt)
EWOK_TC         ?= $(patsubst %/,%,$(dir $(shell command -v aarch64-none-elf-gcc 2>/dev/null)))

# Every package directory under apps/ with a package.json (shared modules come
# from nshdesk; nshrt apps import them via ../../shared/*).
NSH_APPS        ?= $(filter-out shared,$(patsubst apps/%/package.json,%,$(wildcard apps/*/package.json)))
NSH_PRECOMPILE_BIN := $(NSHDESK_DIR)/target/release/nsh-precompile

NSHRT_SRCS := runtime/main.c bridge/desk_x.c scripts/build-nshrt.sh \
	$(wildcard $(NSHDESK_DIR)/nsh/runtime/ewok_abi/*.c \
		$(NSHDESK_DIR)/nsh/runtime/ewok_abi/*.h \
		$(NSHDESK_DIR)/nsh/runtime/ewok_abi/*.ld \
		$(NSHDESK_DIR)/nsh/runtime/ewok_abi/*.syms) \
	$(NSHDESK_DIR)/bin/media/desk_sokol3d.c \
	$(NSHDESK_DIR)/bin/media/ewok_pcm.h \
	$(NSHDESK_DIR)/bin/media/sokol_three_shm.h \
	$(SDK_DIR)/lib/libsokol.a

.PHONY: all nshrt-bin apps install clean

all:
	@if [ "$(ARCH)" != "aarch64" ]; then \
		echo "[nshrt] skipping: requires ARCH=aarch64 (current ARCH=$(ARCH))"; \
	elif [ ! -f "$(NSHDESK_DIR)/Cargo.toml" ]; then \
		echo "[nshrt] skipping: nshdesk sibling project not found at $(NSHDESK_DIR)"; \
	elif ! command -v cargo >/dev/null 2>&1; then \
		echo "[nshrt] skipping: Rust toolchain (cargo) not found on PATH"; \
	else \
		$(MAKE) --no-print-directory install; \
	fi

nshrt-bin: $(EWOK_OUT)/nshrt

$(EWOK_OUT)/nshrt: $(NSHRT_SRCS)
	NSH_FEATURES="$(NSH_FEATURES)" NSHDESK_DIR="$(abspath $(NSHDESK_DIR))" \
	EWOKOS_SDK="$(abspath $(SDK_DIR))" EWOK_OUT="$(abspath $(EWOK_OUT))" \
	BOARD_BSP_LIBS="$(BOARD_BSP_LIBS)" EWOK_TC="$(EWOK_TC)" ./scripts/build-nshrt.sh

$(NSH_PRECOMPILE_BIN):
	cd "$(NSHDESK_DIR)" && NSH_DIR="$$PWD/third_party/nsh" ./scripts/sync-nsh-patches.sh
	cd "$(NSHDESK_DIR)" && cargo build --release -p nsh-precompile

# Stage apps into the overlay exactly like nshdesk's deploy-rootfs app loop,
# but rooted at apps/nsh so `../../shared/*` imports resolve to /apps/nsh/shared.
apps: $(NSH_PRECOMPILE_BIN)
	rm -rf $(OVERLAY)/apps
	mkdir -p $(APPS_OUT)/shared
	@for f in $(NSHDESK_DIR)/apps/shared/*.tsx $(NSHDESK_DIR)/apps/shared/*.ts \
	          $(NSHDESK_DIR)/apps/shared/*.jsx $(NSHDESK_DIR)/apps/shared/*.js \
	          $(NSHDESK_DIR)/apps/shared/package.json; do \
		case "$$f" in *.test.*|*'*'*) continue ;; esac; \
		if [ -f "$$f" ]; then cp "$$f" "$(APPS_OUT)/shared/"; fi; \
	done
	@for app in $(NSH_APPS); do \
		mkdir -p "$(APPS_OUT)/$$app"; \
		find "apps/$$app" -type f \( -name '*.tsx' -o -name '*.ts' -o -name '*.jsx' -o -name '*.js' -o -name '*.json' -o -name '*.md' \) ! -name '*.test.*' ! -name '*.d.ts' ! -path '*/node_modules/*' | while IFS= read -r f; do \
			rel="$${f#apps/$$app/}"; \
			mkdir -p "$(APPS_OUT)/$$app/$$(dirname "$$rel")"; \
			cp "$$f" "$(APPS_OUT)/$$app/$$rel"; \
		done; \
		if [ -d "apps/$$app/assets" ]; then cp -R "apps/$$app/assets" "$(APPS_OUT)/$$app/"; fi; \
	done
	./$(NSH_PRECOMPILE_BIN) "$(APPS_OUT)"

install: nshrt-bin apps
	mkdir -p "$(TARGET_DIR)/bin" "$(TARGET_DIR)/apps"
	cp "$(EWOK_OUT)/nshrt" "$(TARGET_DIR)/bin/nshrt"
	chmod 755 "$(TARGET_DIR)/bin/nshrt"
	cp "$(EWOK_OUT)/desk-sokol3d" "$(TARGET_DIR)/bin/desk-sokol3d"
	chmod 755 "$(TARGET_DIR)/bin/desk-sokol3d"
	rm -rf "$(TARGET_DIR)/apps/nsh"
	cp -R "$(APPS_OUT)" "$(TARGET_DIR)/apps/nsh"
	chmod 777 "$(TARGET_DIR)/apps/nsh"
	@if [ ! -f "$(TARGET_DIR)/usr/system/fonts/SarasaMonoSC-Regular.ttf" ] && \
	    [ -f "$(NSHDESK_DIR)/usr/system/fonts/SarasaMonoSC-Regular.ttf" ]; then \
		mkdir -p "$(TARGET_DIR)/usr/system/fonts"; \
		cp "$(NSHDESK_DIR)/usr/system/fonts/SarasaMonoSC-Regular.ttf" "$(TARGET_DIR)/usr/system/fonts/"; \
	fi
	@echo "[nshrt] installed $(TARGET_DIR)/bin/nshrt and $(TARGET_DIR)/apps/nsh ($(NSH_APPS))"

clean:
	rm -rf $(BUILD)
	rm -f "$(TARGET_DIR)/bin/nshrt" "$(TARGET_DIR)/bin/desk-sokol3d"
	rm -rf "$(TARGET_DIR)/apps/nsh"