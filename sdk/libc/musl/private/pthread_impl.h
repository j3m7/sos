// In place of musl's internal/pthread_impl.h: a program has one thread, and no lock is ever waited for.
#ifndef MUSL_PRIVATE_PTHREAD_IMPL_H
#define MUSL_PRIVATE_PTHREAD_IMPL_H
#include "features.h"
#include "atomic.h"
struct __pthread { int tid; };
static const struct __pthread the_thread = { 1 };
#define __pthread_self() (&the_thread)
#define __wake(at, n, private) ((void)0)
#endif
