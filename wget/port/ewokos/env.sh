# env.sh -- source this to set up the one-off autotools cross-configure/build
# environment for the wget port (see README.md "Regenerating the port"):
#
#   . port/ewokos/env.sh
#   cd aarch64/gen/build && ../../../upstream/configure <opts> && make
#
# The standalone Makefile does NOT need any of this; it compiles the curated
# port/ewokos snapshot directly.

_wget_port_dir=$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)
export ewokos=$(cd "$_wget_port_dir/../../../.." && pwd)

# GNU coreutils (gnulib-tool needs GNU join) and texinfo (bootstrap makeinfo).
export PATH=/opt/homebrew/opt/coreutils/libexec/gnubin:/opt/homebrew/opt/texinfo/bin:$PATH

export CC=$ewokos/devtools/port/ewokos/cross-cc.sh
export CONFIG_SITE=$_wget_port_dir/config.site
export PKG_CONFIG_PATH=$_wget_port_dir/pkgconfig
export PKG_CONFIG_LIBDIR=$_wget_port_dir/pkgconfig
export EWOKOS_CROSS_EXTRA_CFLAGS="-D__ewokos__=1 -include $_wget_port_dir/preinclude.h -I$_wget_port_dir/include"

# The configure line that produced the curated snapshot:
#   --host=aarch64-none-elf --disable-nls --disable-iri --disable-ntlm
#   --without-libpsl --disable-pcre --disable-pcre2 --without-metalink
#   --without-libuuid --with-ssl=openssl --with-zlib