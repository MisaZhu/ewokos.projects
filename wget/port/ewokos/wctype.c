/* wctype.c -- wctype()/iswctype() for EwokOS, whose libc has neither.
   gnulib's regex and fnmatch classify wide characters through property
   descriptors (POSIX [[:alpha:]] classes).  EwokOS is permanently in the
   "C" locale, so a wide character has a property exactly when its value
   fits in a byte and the corresponding <ctype.h> predicate (SDK static
   inlines) accepts it.  wctype_t is int, as declared by newlib's
   <wctype.h> which the gnulib wrapper include_next's. */

#include <wctype.h>
#include <ctype.h>
#include <string.h>

/* One bit per property; wctype() returns a single bit, iswctype() tests
   the descriptor against the character's property mask. */
enum
{
  WC_ALNUM  = 1 << 0,
  WC_ALPHA  = 1 << 1,
  WC_BLANK  = 1 << 2,
  WC_CNTRL  = 1 << 3,
  WC_DIGIT  = 1 << 4,
  WC_GRAPH  = 1 << 5,
  WC_LOWER  = 1 << 6,
  WC_PRINT  = 1 << 7,
  WC_PUNCT  = 1 << 8,
  WC_SPACE  = 1 << 9,
  WC_UPPER  = 1 << 10,
  WC_XDIGIT = 1 << 11
};

wctype_t
wctype (const char *name)
{
  static const struct { const char *name; wctype_t bit; } table[] = {
    { "alnum",  WC_ALNUM  },
    { "alpha",  WC_ALPHA  },
    { "blank",  WC_BLANK  },
    { "cntrl",  WC_CNTRL  },
    { "digit",  WC_DIGIT  },
    { "graph",  WC_GRAPH  },
    { "lower",  WC_LOWER  },
    { "print",  WC_PRINT  },
    { "punct",  WC_PUNCT  },
    { "space",  WC_SPACE  },
    { "upper",  WC_UPPER  },
    { "xdigit", WC_XDIGIT }
  };
  size_t i;

  for (i = 0; i < sizeof table / sizeof table[0]; i++)
    if (strcmp (name, table[i].name) == 0)
      return table[i].bit;
  return 0;
}

int
iswctype (wint_t wc, wctype_t desc)
{
  int c, mask;

  if (wc == WEOF || (unsigned long) wc > 0xFF)
    return 0;
  c = (int) wc;

  mask = 0;
  if (isalnum (c))  mask |= WC_ALNUM;
  if (isalpha (c))  mask |= WC_ALPHA;
  if (isblank (c))  mask |= WC_BLANK;
  if (iscntrl (c))  mask |= WC_CNTRL;
  if (isdigit (c))  mask |= WC_DIGIT;
  if (isgraph (c))  mask |= WC_GRAPH;
  if (islower (c))  mask |= WC_LOWER;
  if (isprint (c))  mask |= WC_PRINT;
  if (ispunct (c))  mask |= WC_PUNCT;
  if (isspace (c))  mask |= WC_SPACE;
  if (isupper (c))  mask |= WC_UPPER;
  if (isxdigit (c)) mask |= WC_XDIGIT;

  return (mask & desc) != 0;
}