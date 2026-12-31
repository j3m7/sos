// In place of musl's internal/fork_impl.h: nothing forks, and the memory functions have their public names only.
#ifndef MUSL_PRIVATE_FORK_IMPL_H
#define MUSL_PRIVATE_FORK_IMPL_H
#define __libc_calloc calloc
#endif
