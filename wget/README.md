# wget — network downloader port with wolfSSL TLS

Cross-compiled port of GNU wget 1.24.5, built **statically** against the
EwokOS SDK.  HTTPS goes through wget's OpenSSL backend bound to the in-tree
wolfSSL (`system/network/libs/wolfssl`, OpenSSL compatibility layer) — no
OpenSSL anywhere.  Compression uses the SDK zlib; DNS/sockets use libsocket.

| Directory | Content |
|---|---|
| `upstream` | Upstream wget source tree (tag `v1.24.5`, zero local diff; GitHub mirror — savannah was unreachable) |
| `port/ewokos` | Curated one-off cross-configure output: `config.h`, `lib/` (gnulib module snapshot incl. the generated wrapper headers and the `fpurge`/`freading`/`fseeko` EwokOS `FILE` branches), `build_info.c` / `css_.c` (generated sources), `preinclude.h` (C-locale multibyte/`wctomb`/`wcscat`/`tcgetpgrp`/`setresuid` shims), `wctype.c` (`wctype`/`iswctype` absent from libc), `peek.c` (`MSG_PEEK` emulation, see below), `tls-groups.c` (classical TLS key-share groups, see below), `wolfssl-file.[ch]` (file-loading APIs missing from the `NO_FILESYSTEM` wolfSSL), `include/` (`utime.h`, `netinet/in.h` `s_addr` shadows), `data/` (system `wgetrc` + CA bundle), `env.sh` / `config.site` / `pkgconfig/` (regeneration environment) |

## Build

```bash
make ARCH=aarch64 HW=virt   # defaults to aarch64/virt
make clean
```

The Makefile compiles the gnulib snapshot plus upstream `src/` (minus
`gnutls.c`, `mswindows.c`, `vms.c`, `http-ntlm.c`), builds wolfssl/socket
SDK archives on demand, and links:

```
-lwolfssl -lsocket -lz $(EWOK_LIBC)
```

`--allow-multiple-definition` is required: configure judged libc's
`strncasecmp` missing, so gnulib carries its own copy (same resolution the
one-off cross link used).

`--wrap=recv --wrap=read --wrap=close` route through `port/ewokos/peek.c`:
libsocket/netd do not implement `MSG_PEEK` (recv drops the flags and always
consumes), while wget's `fd_read_hunk` peeks before draining each header
line.  The shim parks peeked bytes in a per-fd pushback buffer that
subsequent `read`/`recv` drain first; without it the HTTP status line is
swallowed ("Malformed status line") and TLS handshakes desync.

`--wrap=wolfSSL_CTX_new` routes through `port/ewokos/tls-groups.c`: the SDK
wolfSSL enables `WOLFSSL_HAVE_MLKEM`, so a default TLS 1.3 ClientHello offers
the X25519MLKEM768 hybrid share and grows to ~1.8KB (two TCP segments).
Middleboxes on the tested WAN silently drop such oversized hellos — the
handshake stalls until timeout while classical hellos to the same servers
succeed.  The shim restricts the context to classical groups (X25519,
P-256, P-384); upstream and the SDK wolfSSL config stay untouched.

Products:

- `rootfs/bin/wget`
- `rootfs/etc/wgetrc` — points `ca_certificate` at the bundled CA set
- `rootfs/etc/ssl/certs/ca-certificates.crt` — public root certificates

## Runtime

```sh
wget http://example.com/                      # plain HTTP
wget https://example.com/                     # TLS, CA-verified
wget --no-check-certificate https://host/     # self-signed (e.g. lighttpd test cert)
wget -O /tmp/out.bin URL                      # explicit output file
```

Feature set (`wget --version`): `+https +ssl/openssl +digest +opie +zlib`
(large-file, IPv6); `-iri -nls -ntlm -psl -pcre -metalink`.  NTLM is off
because the SDK wolfSSL build omits DES/MD4; IRI is off because libc has no
multibyte conversion (permanently "C" locale).  `--crl-file` is unsupported
(wolfSSL `NO_FILESYSTEM` has no CRL loading).

## Regenerating the port

The curated snapshot came from a one-off autotools cross-configure; redo it
only when bumping wget or changing the feature set:

```bash
cd upstream
git submodule update --init gnulib   # pinned SHA from upstream/.gitmodules
GNULIB_SRCDIR=$PWD/gnulib ./bootstrap --no-git --skip-po
. ../port/ewokos/env.sh
mkdir -p ../aarch64/gen/build && cd ../aarch64/gen/build
../../../upstream/configure --host=aarch64-none-elf \
    --disable-nls --disable-iri --disable-ntlm --without-libpsl \
    --disable-pcre --disable-pcre2 --without-metalink --without-libuuid \
    --with-ssl=openssl --with-zlib
make -j8
```

Host prerequisites: autoconf, automake, texinfo, autoconf-archive,
pkg-config, GNU coreutils on PATH (`env.sh` sets the Homebrew paths), gperf.
`bootstrap` needs a temporary `m4_pattern_allow` for `AX_DOLLAR`/`AX_SRB`/
`AX_SLB`/`AX_BS`/`AX_DQ` in `configure.ac` (newer autoconf-archive emits them
as shell variables); revert it afterwards.  Then refresh `port/ewokos`:
`config.h` (fix `VERSION`), `lib/` (upstream `lib/*.c/*.h` + generated
headers from `build/lib`, incl. subdirs and the gperf table), `build_info.c`,
`css_.c`; restore upstream to zero diff.  The standalone Makefile needs none
of this — it compiles the snapshot directly.