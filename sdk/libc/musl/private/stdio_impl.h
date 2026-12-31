// musl's internal/stdio_impl.h, without the locks around each call: a program has one thread.
#ifndef MUSL_PRIVATE_STDIO_IMPL_H
#define MUSL_PRIVATE_STDIO_IMPL_H
#include "../src/internal/stdio_impl.h"
#undef FFINALLOCK
#undef FLOCK
#undef FUNLOCK
#define FFINALLOCK(f) ((void)0)
#define FLOCK(f) ((void)0)
#define FUNLOCK(f) ((void)0)
#define __lockfile(f) 0
#endif
