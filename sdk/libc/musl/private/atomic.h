// What musl's files take from its internal/atomic.h: a_ctz as it is there for a processor without its own, the rest for one thread.
#ifndef MUSL_PRIVATE_ATOMIC_H
#define MUSL_PRIVATE_ATOMIC_H
#include <stdint.h>
#include <stdlib.h>
static inline int a_ctz_32(uint32_t x)
{
	static const char debruijn32[32] = {
		0, 1, 23, 2, 29, 24, 19, 3, 30, 27, 25, 11, 20, 8, 4, 13,
		31, 22, 28, 18, 26, 10, 7, 12, 21, 17, 9, 6, 16, 5, 15, 14
	};
	return debruijn32[(x&-x)*0x076be629 >> 27];
}
static inline int a_ctz_l(unsigned long x) { return a_ctz_32(x); }
static inline int a_cas(volatile int *at, int was, int to) { int old = *at; if (old == was) *at = to; return old; }
static inline int a_swap(volatile int *at, int to) { int old = *at; *at = to; return old; }
static inline void a_crash(void) { abort(); }   // musl writes to address 0, which is flash here
#endif
