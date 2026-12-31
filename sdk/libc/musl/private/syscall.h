// In place of musl's internal/syscall.h: the calls its stdio makes, on SOS (sos/sos_stdio.c). Each answers as Linux does, an error
// as its number negated.
#ifndef MUSL_PRIVATE_SYSCALL_H
#define MUSL_PRIVATE_SYSCALL_H
#include "features.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>
hidden long __sos_result(long);
hidden long __sos_SYS_read(int, void *, size_t);
hidden long __sos_SYS_readv(int, const struct iovec *, int);
hidden long __sos_SYS_writev(int, const struct iovec *, int);
hidden long __sos_SYS_close(int);
hidden long __sos_SYS_ioctl(int, int, void *);
hidden long __sos_SYS_unlink(const char *);
hidden long __sos_SYS_readlink(const char *, char *, size_t);
// No program starts another, so "close on exec" says nothing, and a file's flags can't be changed once it is open.
#define __sos_SYS_fcntl(fd, what, ...) (what == F_SETFD ? 0L : -(long)EINVAL)
#define __syscall(call, ...) __sos_##call(__VA_ARGS__)
#define syscall(call, ...) __sos_result(__sos_##call(__VA_ARGS__))
#define __syscall_ret(r) __sos_result(r)
#define sys_open(...) open(__VA_ARGS__)
// musl asks which of these there are.
#define SYS_unlink SYS_unlink
#define SYS_readlink SYS_readlink
#endif
