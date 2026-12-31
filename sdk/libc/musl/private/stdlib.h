// What musl's stdlib files ask of its own <stdlib.h>, on top of this library's.
#ifndef MUSL_PRIVATE_STDLIB_H
#define MUSL_PRIVATE_STDLIB_H
#include <features.h>
#include_next <stdlib.h>
hidden void __qsort_r(void *, size_t, size_t, int (*)(const void *, const void *, void *), void *);
#endif
