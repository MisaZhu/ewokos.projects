SYS_DIR = ../../../system
# Default ARCH/HW exactly like projects/make.inc so a bare `make` here works
# without a machine env (same idiom as projects/git).
ifeq ($(ARCH),)
ARCH=aarch64
endif
ifeq ($(HW),)
HW=virt
endif
include $(SYS_DIR)/platform/$(ARCH)/make.rule

BUILD_DIR = $(SYS_DIR)/build_$(ARCH)/$(HW)
TARGET_DIR = $(BUILD_DIR)/rootfs
UPSTREAM = upstream
PORT = port/ewokos
GEN = $(ARCH)/gen
HOST = host

# Runtime layout: the interpreter command lives in /bin and its stdlib in
# /lib/python3.12, which getpath.c finds relative to the executable
# (/bin/../lib/python3.12/os.py landmark).
PREFIX = /
VERSION = 3.12

# Host tools: _freeze_module is built with the host compiler from the same
# upstream C sources (it must marshal with the TARGET 3.12 bytecode format,
# so an external python3.13 cannot replace it); deepfreeze.py only unmarshals
# via Tools/build/umarshal.py and runs on any host python >= 3.10.
HOSTCC ?= cc
HOSTPYTHON ?= $(shell command -v python3.13 || command -v python3.12 || command -v python3.11 || command -v python3)

# --- source lists (mirror Makefile.pre.in, static build) ------------------
# bytecodes.c is the cases-generator input included by ceval.c via
# generated_cases.c.h, not a translation unit of its own.
PYTHON_SRCS = $(filter-out $(addprefix $(UPSTREAM)/Python/, bytecodes.c frozen.c \
	dynload_shlib.c dynload_win.c dynload_hpux.c emscripten_signal.c), \
	$(wildcard $(UPSTREAM)/Python/*.c))
OBJECT_SRCS = $(wildcard $(UPSTREAM)/Objects/*.c)
PARSER_SRCS = $(addprefix $(UPSTREAM)/Parser/, token.c pegen.c pegen_errors.c \
	action_helpers.c parser.c string_parser.c peg_api.c myreadline.c tokenizer.c)
MODULE_CORE_SRCS = $(addprefix $(UPSTREAM)/Modules/, main.c gcmodule.c getbuildinfo.c)
IO_SRCS = $(filter-out $(UPSTREAM)/Modules/_io/winconsoleio.c, \
	$(wildcard $(UPSTREAM)/Modules/_io/*.c))
CJK_SRCS = $(wildcard $(UPSTREAM)/Modules/cjkcodecs/*.c)
EXPAT_SRCS = $(addprefix $(UPSTREAM)/Modules/expat/, xmlparse.c xmlrole.c xmltok.c xcs.c)
BLAKE2_SRCS = $(addprefix $(UPSTREAM)/Modules/_blake2/, blake2module.c blake2b_impl.c blake2s_impl.c)
# HACL* verified implementations backing the builtin md5/sha1/sha2/sha3.
HACL_SRCS = $(addprefix $(UPSTREAM)/Modules/_hacl/, \
	Hacl_Hash_MD5.c Hacl_Hash_SHA1.c Hacl_Hash_SHA2.c Hacl_Hash_SHA3.c)

EXT_SRCS = $(addprefix $(UPSTREAM)/Modules/, \
	_abc.c _asynciomodule.c _bisectmodule.c _codecsmodule.c \
	_collectionsmodule.c _contextvarsmodule.c _csv.c _datetimemodule.c \
	_elementtree.c _functoolsmodule.c _heapqmodule.c _json.c _localemodule.c \
	_lsprof.c rotatingtree.c md5module.c sha1module.c sha2module.c sha3module.c \
	_opcode.c _operator.c _pickle.c _posixsubprocess.c \
	_queuemodule.c _randommodule.c socketmodule.c _stat.c _statisticsmodule.c \
	_struct.c symtablemodule.c _threadmodule.c _tracemalloc.c _typingmodule.c \
	_weakref.c _zoneinfo.c arraymodule.c atexitmodule.c binascii.c cmathmodule.c \
	errnomodule.c faulthandler.c fcntlmodule.c grpmodule.c itertoolsmodule.c \
	mathmodule.c mmapmodule.c posixmodule.c pwdmodule.c pyexpat.c resource.c \
	selectmodule.c signalmodule.c termios.c timemodule.c unicodedata.c zlibmodule.c) \
	$(UPSTREAM)/Modules/_sre/sre.c $(IO_SRCS) $(CJK_SRCS) $(EXPAT_SRCS) $(BLAKE2_SRCS) $(HACL_SRCS)

CORE_SRCS = $(PYTHON_SRCS) $(OBJECT_SRCS) $(PARSER_SRCS) $(MODULE_CORE_SRCS)
TARGET_SRCS = $(CORE_SRCS) $(EXT_SRCS) \
	$(UPSTREAM)/Modules/getpath.c $(UPSTREAM)/Python/frozen.c \
	$(UPSTREAM)/Programs/python.c
TARGET_OBJS = $(patsubst $(UPSTREAM)/%.c,$(ARCH)/obj/%.o,$(TARGET_SRCS)) \
	$(ARCH)/obj/port/config.o $(GEN)/deepfreeze.o

# Host _freeze_module: core only, dynload_shlib (host has dlopen), noop getpath.
# pylifecycle/pythonrun reference init/fini hooks of a few extension modules
# (upstream links them via MODOBJS), so they are compiled into the host tool.
HOST_EXT_SRCS = $(addprefix $(UPSTREAM)/Modules/, \
	signalmodule.c atexitmodule.c faulthandler.c timemodule.c posixmodule.c)
HOST_CORE_SRCS = $(filter-out $(UPSTREAM)/Python/dynload_stub.c,$(PYTHON_SRCS)) \
	$(UPSTREAM)/Python/dynload_shlib.c $(OBJECT_SRCS) $(PARSER_SRCS) \
	$(MODULE_CORE_SRCS) $(HOST_EXT_SRCS) $(UPSTREAM)/Modules/getpath_noop.c \
	$(UPSTREAM)/Programs/_freeze_module.c
HOST_OBJS = $(patsubst $(UPSTREAM)/%.c,$(HOST)/obj/%.o,$(HOST_CORE_SRCS)) \
	$(HOST)/obj/port/config.o

# --- target flags ----------------------------------------------------------
# C11 (stdatomic) instead of the platform default C99.
PY_CFLAGS = $(filter-out -std=c99,$(CFLAGS)) -std=c11 \
	-DPy_BUILD_CORE -DPy_BUILD_CORE_BUILTIN -DNDEBUG \
	-D_PYTHONFRAMEWORK='""' \
	-fno-strict-aliasing \
	-include $(PORT)/preinclude.h \
	-I$(PORT) -I$(UPSTREAM)/Include -I$(UPSTREAM)/Include/internal \
	-I$(UPSTREAM)/Modules -I$(UPSTREAM)/Modules/_io -I$(UPSTREAM)/Modules/expat \
	-I$(UPSTREAM)/Modules/_hacl/include \
	-I$(BUILD_DIR)/include

GETPATH_DEFS = -DPYTHONPATH='""' -DPREFIX='"$(PREFIX)"' \
	-DEXEC_PREFIX='"$(PREFIX)"' -DVERSION='"$(VERSION)"' -DVPATH='""' \
	-DPLATLIBDIR='"lib"' -DPYTHONFRAMEWORK='""'

# --- optional _torch builtin (projects/PyTorch) -----------------------------
# When libtorch.a is staged, compile the _torch extension into the binary
# (no dlopen in this port) and register it in port/ewokos/config.c via
# WITH_TORCH.  Without libtorch.a the build is exactly the plain interpreter.
# No header dep tracking: after torch.h changes remove
# $(ARCH)/obj/port/torchmodule.o manually.
# Pin the default goal: the torchmodule.o rule below would otherwise become
# the first explicit target and hijack a bare `make` (never linking $(TASK)).
.DEFAULT_GOAL := all
ifneq ($(wildcard $(BUILD_DIR)/lib/libtorch.a),)
PY_CFLAGS += -DWITH_TORCH
TARGET_OBJS += $(ARCH)/obj/port/torchmodule.o
TORCH_LIBS = -ltorch -lkuda

$(ARCH)/obj/port/torchmodule.o: ../../PyTorch/module/torchmodule.c
	@mkdir -p $(dir $@)
	$(CC) $(PY_CFLAGS) -c -o $@ $<
endif

# --- optional _vllm builtin (projects/vLLM) --------------------------------
# Same idiom as WITH_TORCH: when projects/llm's libllmgguf.a is staged,
# compile the _vllm bridge (GGUF + tokenizer) into the binary and register
# it in port/ewokos/config.c via WITH_VLLM.  gguf.h/tok.h are staged into
# $(BUILD_DIR)/include by the llm libs, already on the include path.
ifneq ($(wildcard $(BUILD_DIR)/lib/libllmgguf.a),)
PY_CFLAGS += -DWITH_VLLM
TARGET_OBJS += $(ARCH)/obj/port/vllmmodule.o
VLLM_LIBS = -lllmgguf -lllmtok

$(ARCH)/obj/port/vllmmodule.o: ../../vLLM/module/vllmmodule.c
	@mkdir -p $(dir $@)
	$(CC) $(PY_CFLAGS) -c -o $@ $<
endif

TASK = $(TARGET_DIR)/bin/python$(VERSION)
STDLIB = $(TARGET_DIR)/lib/python$(VERSION)

.PHONY: all clean install-lib
all: $(TASK) install-lib

$(TASK): $(TARGET_OBJS)
	@mkdir -p $(dir $@)
	$(LD) -Ttext=100 $(TARGET_OBJS) -o $@ -L$(BUILD_DIR)/lib \
		--start-group -lewoksys -lc -lgloss -lz -lopenlibm -lsocket $(TORCH_LIBS) $(VLLM_LIBS) --end-group

$(ARCH)/obj/%.o: $(UPSTREAM)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(PY_CFLAGS) -c -o $@ $<

$(ARCH)/obj/port/%.o: $(PORT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(PY_CFLAGS) -c -o $@ $<

$(ARCH)/obj/Modules/getpath.o: $(UPSTREAM)/Modules/getpath.c $(UPSTREAM)/Python/frozen_modules/getpath.h
	@mkdir -p $(dir $@)
	$(CC) $(PY_CFLAGS) $(GETPATH_DEFS) -c -o $@ $<

$(GEN)/deepfreeze.o: $(GEN)/deepfreeze.c
	@mkdir -p $(dir $@)
	$(CC) $(PY_CFLAGS) -c -o $@ $<

# --- host _freeze_module ---------------------------------------------------
# One native configure run supplies the host pyconfig.h; only its pyconfig.h
# is used, the generated Makefile is ignored (we compile the core ourselves).
$(HOST)/pyconfig.h:
	@mkdir -p $(HOST)
	cd $(HOST) && ../$(UPSTREAM)/configure --without-ensurepip > configure.log 2>&1 || \
		{ tail -30 configure.log; exit 1; }

HOST_CFLAGS = -std=c11 -O1 -w -DHAVE_CONFIG_H \
	-DPy_BUILD_CORE -DPy_BUILD_CORE_BUILTIN -DEWOKOS_FREEZE_HOST \
	-DSOABI='"cpython-312-host"' -DPYTHON_ABI_STRING='"3.12"' \
	-I$(HOST) -I$(UPSTREAM)/Include -I$(UPSTREAM)/Include/internal

$(HOST)/obj/%.o: $(UPSTREAM)/%.c $(HOST)/pyconfig.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -c -o $@ $<

$(HOST)/obj/port/config.o: $(PORT)/config.c $(HOST)/pyconfig.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -c -o $@ $<

$(HOST)/_freeze_module: $(HOST_OBJS)
	$(HOSTCC) $(HOST_OBJS) -o $@ -lm

# --- frozen modules --------------------------------------------------------
# name:source pairs (mirror FROZEN_FILES_IN + getpath in Makefile.pre.in).
FROZEN_PAIRS = \
	importlib._bootstrap:Lib/importlib/_bootstrap.py \
	importlib._bootstrap_external:Lib/importlib/_bootstrap_external.py \
	zipimport:Lib/zipimport.py \
	abc:Lib/abc.py \
	codecs:Lib/codecs.py \
	io:Lib/io.py \
	_collections_abc:Lib/_collections_abc.py \
	_sitebuiltins:Lib/_sitebuiltins.py \
	genericpath:Lib/genericpath.py \
	ntpath:Lib/ntpath.py \
	posixpath:Lib/posixpath.py \
	os:Lib/os.py \
	site:Lib/site.py \
	stat:Lib/stat.py \
	importlib.util:Lib/importlib/util.py \
	importlib.machinery:Lib/importlib/machinery.py \
	runpy:Lib/runpy.py \
	__hello__:Lib/__hello__.py \
	__phello__:Lib/__phello__/__init__.py \
	__phello__.ham:Lib/__phello__/ham/__init__.py \
	__phello__.ham.eggs:Lib/__phello__/ham/eggs.py \
	__phello__.spam:Lib/__phello__/spam.py \
	frozen_only:Tools/freeze/flag.py \
	getpath:Modules/getpath.py

FROZEN_HEADERS = $(foreach p,$(FROZEN_PAIRS),$(UPSTREAM)/Python/frozen_modules/$(word 1,$(subst :, ,$(p))).h)

# frozen.c #includes every generated frozen header; after a clean there are
# no .d files yet, so the dependency must be explicit (parallel-make race).
$(ARCH)/obj/Python/frozen.o: $(FROZEN_HEADERS)

# getpath.c includes "../Python/frozen_modules/getpath.h" relative to itself,
# so the headers are generated in-tree (kept out of git via info/exclude).
$(UPSTREAM)/Python/frozen_modules/%.h: $(HOST)/_freeze_module
	@mkdir -p $(dir $@)
	@for p in $(FROZEN_PAIRS); do \
		if [ "$${p%%:*}" = "$*" ]; then \
			$(HOST)/_freeze_module "$*" "$(UPSTREAM)/$${p#*:}" "$@" || exit 1; \
			break; \
		fi; \
	done

$(GEN)/deepfreeze.c: $(FROZEN_HEADERS) $(UPSTREAM)/Tools/build/deepfreeze.py
	@mkdir -p $(GEN)
	PYTHONPATH=$(UPSTREAM)/Tools/build $(HOSTPYTHON) $(UPSTREAM)/Tools/build/deepfreeze.py \
		$(foreach p,$(filter-out getpath:%,$(FROZEN_PAIRS)),\
			$(UPSTREAM)/Python/frozen_modules/$(word 1,$(subst :, ,$(p))).h:$(word 1,$(subst :, ,$(p)))) \
		-o $@

# --- stdlib install --------------------------------------------------------
install-lib: $(TASK)
	mkdir -p $(STDLIB)
	rsync -a --exclude test --exclude tests --exclude idlelib --exclude tkinter \
		--exclude turtledemo --exclude ensurepip --exclude __pycache__ \
		$(UPSTREAM)/Lib/ $(STDLIB)/
	mkdir -p $(STDLIB)/lib-dynload $(STDLIB)/site-packages
	# The sd image packer copies files only, so empty dirs vanish; the
	# getpath lib-dynload landmark needs a file to survive into the guest.
	printf 'Static build: extension modules are builtin, nothing loads here.\n' \
		> $(STDLIB)/lib-dynload/README.txt
	printf 'Site packages directory.\n' > $(STDLIB)/site-packages/README.txt
	cp $(TASK) $(TARGET_DIR)/bin/python3
	cp $(TASK) $(TARGET_DIR)/bin/python

clean:
	rm -rf $(ARCH) $(HOST)
	rm -f $(FROZEN_HEADERS)
	rm -f $(TASK) $(TARGET_DIR)/bin/python3 $(TARGET_DIR)/bin/python
	rm -rf $(TARGET_DIR)/lib/python$(VERSION)
	rm -rf $(TARGET_DIR)/apps/python