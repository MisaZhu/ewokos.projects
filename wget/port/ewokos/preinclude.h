/* preinclude.h -- force-included into every wget/gnulib translation unit
   (both the one-off autotools cross build and the standalone Makefile).

   EwokOS libc is permanently in the "C" locale (see SDK locale.h) and has
   no <wchar.h> multibyte conversion, so gnulib's mbrtowc/mbrtoc32
   replacements run in single-byte mode.  The SDK stdlib.h does not define
   MB_CUR_MAX at all; C89 says it is 1 in the "C" locale. */

#ifndef WGET_EWOKOS_PREINCLUDE_H
#define WGET_EWOKOS_PREINCLUDE_H

/* OpenSSL file-loading APIs absent from the NO_FILESYSTEM SDK wolfSSL. */
#include "wolfssl-file.h"

#ifndef MB_CUR_MAX
# define MB_CUR_MAX 1
#endif

/* EwokOS has setuid/setgid but no seteuid/setresuid family.  gnulib's
   spawni.c (posix_spawn replacement, used by wget --use-askpass) falls back
   to setresuid(-1,id,-1)/setresgid(-1,id,-1) when HAVE_SETEUID is unset.
   Map those onto setuid/setgid; the -1 "leave unchanged" case is a no-op.
   wget never requests a uid/gid change in its spawn attributes, so this
   path is compile-time glue only.  Call sites include <unistd.h> first. */
#define setresuid(r, e, s) ((e) == (uid_t)-1 ? 0 : setuid (e))
#define setresgid(r, e, s) ((e) == (gid_t)-1 ? 0 : setgid (e))

/* gnulib's wcrtomb replacement falls back to wctomb() when the libc has
   neither (EwokOS libc has no multibyte conversion at all).  In the "C"
   locale a wide character is one byte; stateless, so wctomb(NULL,..) is 0.
   The SDK stdlib.h never declares wctomb, so this cannot clash. */
#include <stddef.h>
#include <errno.h>
/* Do NOT include <wchar.h> here: the gnulib-generated wrapper demands
   config.h first.  Declare just what the inlines below need; these are
   compatible with the SDK/gnulib declarations that follow. */
extern size_t wcslen (const wchar_t *);
extern wchar_t *wcscpy (wchar_t *, const wchar_t *);

/* libc implements chmod/fchmod but the SDK sys/stat.h does not declare them
   (wget's ftp.c preserves permissions on retrieved files).  mode_t is
   unsigned int on EwokOS; spelled raw here because <sys/types.h> must not
   be pulled in before config.h either. */
extern int chmod (const char *path, unsigned int mode);
extern int fchmod (int fd, unsigned int mode);

/* EwokOS has no job control, so tcgetpgrp does not exist.  wget's log.c
   calls it only to notice an interactive shell backgrounding the process;
   without job control the process is always in the foreground.  pid_t is
   int on EwokOS; getpgrp is declared by the SDK unistd.h as pid_t(void). */
extern int getpgrp (void);
static inline int
tcgetpgrp (int fd)
{
  (void) fd;
  return getpgrp ();
}
static inline int
wctomb (char *s, wchar_t wc)
{
  if (s == NULL)
    return 0;
  if ((unsigned long) wc > 0xFF)
    {
      errno = EILSEQ;
      return -1;
    }
  *s = (char) (unsigned char) wc;
  return 1;
}

/* The SDK wchar.h carries the pure wide-string operations but not wcscat
   (gnulib's fnmatch uses it in its wide-character branch). */
static inline wchar_t *
wcscat (wchar_t *dest, const wchar_t *src)
{
  wcscpy (dest + wcslen (dest), src);
  return dest;
}

#endif /* WGET_EWOKOS_PREINCLUDE_H */