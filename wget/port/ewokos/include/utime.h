/* utime.h -- EwokOS port shadow.
   The SDK has no <utime.h>; newlib's version pulls <sys/utime.h>, which
   wants time_t without including it and redefines struct utimbuf that the
   SDK <sys/time.h> already provides.  Route everything through the SDK
   header and declare the functions libc actually implements. */

#ifndef WGET_EWOKOS_UTIME_H
#define WGET_EWOKOS_UTIME_H

#include <sys/time.h>   /* struct utimbuf, time_t */

int utime(const char *path, const struct utimbuf *times);
int utimes(const char *path, const struct timeval times[2]);

#endif /* WGET_EWOKOS_UTIME_H */