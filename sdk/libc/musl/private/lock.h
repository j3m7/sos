// In place of musl's internal/lock.h: one thread, no locks.
#ifndef MUSL_PRIVATE_LOCK_H
#define MUSL_PRIVATE_LOCK_H
#define LOCK(lock) ((void)(lock))
#define UNLOCK(lock) ((void)(lock))
#endif
