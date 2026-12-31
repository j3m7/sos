// In place of musl's internal/libc.h: what its files ask about the process.
#ifndef MUSL_PRIVATE_LIBC_H
#define MUSL_PRIVATE_LIBC_H
#include "features.h"
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
static const struct { char threaded; } libc = { 0 };
#endif
