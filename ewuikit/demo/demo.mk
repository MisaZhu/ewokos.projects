# Shared build rules for EWUI Kit demo applications.
#
# Usage in demo/<app>/Makefile:
#   TASK = myApp
#   EXTRA_DEPS = ...    # optional extra prerequisites
#   EXTRA_LIBS = ...    # optional extra archives placed before EWOK_LIB_X
#   include ../demo.mk
#
# Default object list is $(ARCH)/$(TASK).o; override TASK_OBJS before the
# include if an app has more than one source file.
# Installs to $(SDK_DIR)/rootfs/apps/$(TASK)/$(TASK) and copies res/ if present.
#
# All demos link libewuikit.a, which carries the extended Widget++/EWUI toolkit
# (Widget, Container, RootWidget, Style, Ewui builders and EWUI Kit). The
# system libwidget++ is deliberately not linked: the system tree keeps the
# original master widget++ untouched.

PROJS_ROOT_DIR = ../../..
include $(PROJS_ROOT_DIR)/make.inc
# make.rule clears .DEFAULT_GOAL (dep-file hijack guard); restore ours.
.DEFAULT_GOAL := all

# Same libraries as EWOK_LIB_X except -lwidget++ (provided inside libewuikit.a).
EWUI_X_LIBS = -lx++ -lx -ltinyjson -lclipboard -lewokstl

ifeq ($(strip $(TASK_OBJS)),)
TASK_OBJS = $(ARCH)/$(TASK).o
endif

APP_DIR = $(SDK_DIR)/rootfs/apps/$(TASK)

all: $(TASK)

$(TASK): $(TASK_OBJS) $(SDK_DIR)/lib/libewuikit.a $(EXTRA_DEPS) \
		$(SDK_DIR)/lib/libewoksys.a \
		$(SDK_DIR)/lib/libewokstl.a \
		$(SDK_DIR)/lib/libx++.a \
		$(SDK_DIR)/lib/libx.a \
		$(SDK_DIR)/lib/libfont.a \
		$(SDK_DIR)/lib/libgraph.a \
		$(SDK_DIR)/lib/libcxx.a
	mkdir -p $(APP_DIR)
	$(LD) -Ttext=100 $(TASK_OBJS) -o $(APP_DIR)/$(TASK) $(LDFLAGS) $(SDK_DIR)/lib/libewuikit.a $(EXTRA_LIBS) $(EWUI_X_LIBS) $(EWOK_LIB_GRAPH) $(EWOK_LIBC) -lcxx
	if [ -d res ]; then mkdir -p $(APP_DIR)/res; cp -r res/. $(APP_DIR)/res; fi

clean:
	rm -f $(TASK_OBJS)
	rm -fr $(APP_DIR)

.PHONY: all clean
