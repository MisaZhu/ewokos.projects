SYS_DIR = ../../system
# Default ARCH/HW exactly like projects/make.inc so a bare `make` here works
# without a machine env (same idiom as projects/lighttpd).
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

WGET_VERSION = 1.24.5

# gnulib snapshot (port/ewokos/lib): the exact module set the one-off
# cross-configure selected (see README.md "Regenerating the port").  Base
# names match the libgnu_a objects of that build; fpurge/freading/fseeko
# carry the EwokOS FILE branches, the rest is verbatim gnulib output.
LIB_BASE = \
	access af_alg asnprintf base32 basename basename-lgpl binary-io \
	bitrotate btoc32 btowc c-ctype c-strcasecmp c-strcasestr c-strncasecmp \
	c32_apply_type_test c32_get_type_test c32isalnum c32isalpha c32isblank \
	c32iscntrl c32isdigit c32isgraph c32islower c32isprint c32ispunct \
	c32isspace c32isupper c32isxdigit c32tolower c32width calloc \
	canonicalize canonicalize-lgpl chdir-long cloexec concat-filename \
	dirname dirname-lgpl dup-safer dup-safer-flag error exitfail \
	fatal-signal fcntl fd-hook fd-safer fd-safer-flag fdopendir fflush \
	file-set filenamecat-lgpl findprog-in flock fnmatch fopen fpurge \
	freading free fseek fseeko fstatat futimens getcwd getcwd-lgpl \
	getdelim getdtablesize getgroups getline getopt getopt1 getpass \
	getprogname gettime group-member hard-locale hash hash-pjw \
	hash-triple-simple ialloc inet_ntop lc-charset-dispatch link \
	localcharset localeconv lstat malloca mbchar mbiter mbrtoc32 mbrtowc \
	mbsinit mbsrtoc32s mbsrtoc32s-state mbsrtowcs mbsrtowcs-state mbszero \
	mbtowc mbtowc-lock md2 md2-stream md4 md4-stream md5 md5-stream memchr \
	mempcpy mkdir mkostemp mkstemp mktime nanosleep nl_langinfo openat \
	openat-die openat-proc pipe-safer pipe2 pipe2-safer printf-args \
	printf-parse pselect quotearg rawmemchr readlink reallocarray regex \
	rename rmdir same-inode save-cwd secure_getenv select setlocale-lock \
	setlocale_null setlocale_null-unlocked sha1 sha1-stream sha256 \
	sha256-stream sha512 sha512-stream sig-handler snprintf sockets spawn \
	spawn-pipe spawn_faction_addchdir spawn_faction_addclose \
	spawn_faction_adddup2 spawn_faction_addopen spawn_faction_destroy \
	spawn_faction_init spawnattr_destroy spawnattr_init spawnattr_setflags \
	spawnattr_setpgroup spawnattr_setsigmask spawni spawnp stat stat-time \
	strcasecmp strchrnul strerror strerror-override strerror_r stripslash \
	strncasecmp strnlen1 strtol strtoll symlink sys_socket tempname timegm \
	timespec tmpdir u64 unistd unlink utime utimens vasnprintf vsnprintf \
	wait-process wcrtomb wctype-h wcwidth wmempcpy xalloc-die xmalloc \
	xmemdup0 xsize xstrndup

# gnulib modules whose sources live in lib/ subdirectories (unicase/unictype
# Unicode tables, scratch buffers, dynarray, thread glue).
LIB_SUBDIR_BASE = \
	glthread/lock glthread/threadlib \
	malloc/dynarray_at_failure malloc/dynarray_emplace_enlarge \
	malloc/dynarray_finalize malloc/dynarray_resize \
	malloc/dynarray_resize_clear malloc/scratch_buffer_grow \
	malloc/scratch_buffer_grow_preserve malloc/scratch_buffer_set_array_size \
	unicase/cased unicase/empty-prefix-context unicase/empty-suffix-context \
	unicase/ignorable unicase/special-casing unicase/tolower \
	unicase/u8-casemap unicase/u8-tolower \
	unictype/combiningclass unictype/ctype_alnum unictype/ctype_alpha \
	unictype/ctype_blank unictype/ctype_cntrl unictype/ctype_digit \
	unictype/ctype_graph unictype/ctype_lower unictype/ctype_print \
	unictype/ctype_punct unictype/ctype_space unictype/ctype_upper \
	unictype/ctype_xdigit unictype/pr_soft_dotted \
	uninorm/decompose-internal uninorm/u8-normalize \
	unistr/u32-chr unistr/u32-cpy unistr/u32-pcpy unistr/u32-strcat \
	unistr/u32-strlen unistr/u8-cpy unistr/u8-mbtouc-unsafe-aux \
	unistr/u8-mbtouc-unsafe unistr/u8-strlen unistr/u8-uctomb-aux \
	unistr/u8-uctomb uniwidth/width

# wget proper: upstream src/ minus the platform/TLS backends this port does
# not use (gnutls.c, mswindows.c, vms.c, http-ntlm.c -- NTLM needs DES/MD4,
# which the SDK wolfSSL build omits).  build_info.c and css_.c are curated
# generated sources in port/ewokos; version.c is regenerated below.
SRC_BASE = \
	connect convert cookies css-url exits ftp ftp-basic ftp-ls ftp-opie \
	hash host hsts html-parse html-url http init log main netrc openssl \
	progress ptimer recur res retr spider url utils warc

LIB_OBJS = $(addprefix $(ARCH)/lib/,$(addsuffix .o,$(LIB_BASE) $(LIB_SUBDIR_BASE)))
SRC_OBJS = $(addprefix $(ARCH)/src/,$(addsuffix .o,$(SRC_BASE)))
PORT_OBJS = $(ARCH)/port/build_info.o $(ARCH)/port/css_.o \
	$(ARCH)/port/wolfssl-file.o $(ARCH)/port/wctype.o \
	$(ARCH)/port/peek.o $(ARCH)/port/tls-groups.o $(GEN)/version.o
OBJS = $(LIB_OBJS) $(SRC_OBJS) $(PORT_OBJS)

# -std=gnu23: the gnulib snapshot assumes C23 (bool/true/false keywords, no
# <stdbool.h> includes); this matches the dialect the one-off configure
# recorded.  The include order is load-bearing: the gnulib wrapper headers
# in $(PORT)/lib must shadow the SDK/newlib ones and include_next back into
# them.  No -ffreestanding: the devtools <inttypes.h> shim relies on newlib's
# hosted <stdint.h> (sys/_intsup.h) for the __INT64 length-modifier macros,
# which GCC's freestanding stdint.h does not provide.
CFLAGS += -std=gnu23 \
	-DHAVE_CONFIG_H -DSYSTEM_WGETRC='"/etc/wgetrc"' \
	-DLOCALEDIR='"/usr/share/locale"' \
	-DWOLFSSL_USER_SETTINGS -DHAVE_LIBSSL -DNDEBUG \
	-include ../../devtools/port/ewokos/ewokos-compat.h \
	-include $(PORT)/preinclude.h \
	-I$(PORT) -I$(PORT)/lib -I$(PORT)/include -I$(UPSTREAM)/src \
	-I../../devtools/port/ewokos/include \
	-I$(BUILD_DIR)/include/wolfssl -I$(BUILD_DIR)/include \
	-Wno-unused-parameter -Wno-sign-compare

LDFLAGS = -L $(BUILD_DIR)/lib

TASK = $(TARGET_DIR)/bin/wget

all: $(TASK) install-data

# SDK prerequisites: wolfssl/socket come from the system network libs (build
# them on demand like projects/lighttpd does); libz/libewoksys are staged by
# the regular system build before projs runs.
$(BUILD_DIR)/lib/libwolfssl.a $(BUILD_DIR)/lib/libsocket.a:
	$(MAKE) -C $(SYS_DIR)/network/libs ARCH="$(ARCH)" HW="$(HW)" wolfssl

$(TASK): $(OBJS) $(BUILD_DIR)/lib/libwolfssl.a $(BUILD_DIR)/lib/libsocket.a \
		$(BUILD_DIR)/lib/libz.a $(BUILD_DIR)/lib/libewoksys.a
	$(LD) -Ttext=100 --allow-multiple-definition \
	    --wrap=recv --wrap=read --wrap=close \
	    --wrap=wolfSSL_CTX_new $(OBJS) -o $(TASK) \
		$(LDFLAGS) -lwolfssl -lsocket -lz $(EWOK_LIBC)

$(ARCH)/lib/%.o: $(PORT)/lib/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(ARCH)/src/%.o: $(UPSTREAM)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# Port shims see the gnulib wrapper headers too; those insist on config.h
# being included first (the gnulib .c files do that themselves).
$(ARCH)/port/%.o: $(PORT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -include $(PORT)/config.h -c -o $@ $<

# version.c: upstream generates it from the recorded compiler/linker command
# lines; here it is a fixed banner for the port build.
$(GEN)/version.c: Makefile
	@mkdir -p $(GEN)
	@echo '/* version.c -- generated by the EwokOS port Makefile */' > $@
	@echo '#include "version.h"' >> $@
	@echo 'const char *version_string = "$(WGET_VERSION)";' >> $@
	@echo 'const char *compilation_string = "aarch64-none-elf-gcc (EwokOS port)";' >> $@
	@echo 'const char *link_string = "aarch64-none-elf-ld (EwokOS port)";' >> $@

$(GEN)/version.o: $(GEN)/version.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# Runtime data: system wgetrc pointing at the bundled CA set, and the CA
# bundle itself (public root certificates, copied from the host trust store).
install-data:
	mkdir -p $(TARGET_DIR)/etc/ssl/certs
	cp $(PORT)/data/wgetrc $(TARGET_DIR)/etc/wgetrc
	cp $(PORT)/data/ca-certificates.crt $(TARGET_DIR)/etc/ssl/certs/ca-certificates.crt

clean:
	rm -rf $(ARCH)
	rm -f $(TASK) $(TARGET_DIR)/etc/wgetrc \
		$(TARGET_DIR)/etc/ssl/certs/ca-certificates.crt

.PHONY: all clean install-data