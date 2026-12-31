// musl's <ctype.h> for its own files: the functions, and as macros only those that musl has as macros, as the files
// #undef just these. Programs get this library's <ctype.h>.
#ifndef MUSL_PRIVATE_CTYPE_H
#define MUSL_PRIVATE_CTYPE_H
#include "features.h"
#include <locale.h>
#define __YASLIBC_CTYPE_IMPL
#include_next <ctype.h>
#define isalpha(a) (0 ? isalpha(a) : (((unsigned)(a)|32)-'a') < 26)
#define isdigit(a) (0 ? isdigit(a) : ((unsigned)(a)-'0') < 10)
#define islower(a) (0 ? islower(a) : ((unsigned)(a)-'a') < 26)
#define isupper(a) (0 ? isupper(a) : ((unsigned)(a)-'A') < 26)
#define isprint(a) (0 ? isprint(a) : ((unsigned)(a)-0x20) < 0x5f)
#define isgraph(a) (0 ? isgraph(a) : ((unsigned)(a)-0x21) < 0x5e)
static inline int __isspace(int c) { return c == ' ' || (unsigned)c-'\t' < 5; }
#define isspace(a) __isspace(a)
#endif
