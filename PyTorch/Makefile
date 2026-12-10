include ../make.inc
SYS_DIR = $(ewokos)/system

BUILD_DIR = $(SYS_DIR)/build_$(ARCH)/$(HW)
TARGET_DIR = $(BUILD_DIR)/rootfs

# python3.12 installs its stdlib under /lib/python3.12; the pure-Python torch
# package rides along in site-packages (python install-lib only mkdirs, so
# build order between the two projects does not matter for this copy).
PY_SITE = $(TARGET_DIR)/lib/python3.12/site-packages

all: libs install-py

# kuda is not in projects/Makefile DIRS; auto-build it when its staged lib
# is absent (same idiom as qt's build.sh auto-run).
libs:
	@if [ ! -f $(BUILD_DIR)/lib/libkuda.a ]; then \
		$(MAKE) -C ../kuda ARCH=$(ARCH) HW=$(HW); \
	fi
	@$(MAKE) -C libs/torch ARCH=$(ARCH) HW=$(HW)

install-py: libs
	mkdir -p $(PY_SITE)/torch/examples
	cp torch/*.py $(PY_SITE)/torch/
	cp examples/*.py $(PY_SITE)/torch/examples/

clean:
	@$(MAKE) -C libs/torch ARCH=$(ARCH) HW=$(HW) clean
	rm -rf $(PY_SITE)/torch

.PHONY: all libs install-py clean