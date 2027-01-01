/* netinet/in.h -- EwokOS port shadow.
   The SDK in_addr nests s_addr inside union s_un (BSD IN_ADDR layout) and
   does not publish the traditional convenience macro.  Portable code
   (wget src/host.c address_list_contains) names s_addr directly, so define
   it after pulling in the SDK header, exactly as classical BSD netinet/in.h
   does.  Layout is unchanged; this is a naming shim only. */

#ifndef WGET_EWOKOS_NETINET_IN_H
#define WGET_EWOKOS_NETINET_IN_H

#include_next <netinet/in.h>

#ifndef s_addr
# define s_addr s_un.s_addr
#endif

#endif /* WGET_EWOKOS_NETINET_IN_H */