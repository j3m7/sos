#ifndef _ERRNO_H
#define _ERRNO_H

/* SOS: by a function, as in musl: a program's errno stays reachable when the library is shared. */
int *__errno_location(void) __attribute__((const));
#define errno (*__errno_location())

#define EPERM 1    /* Operation not permitted */
#define ENOENT 2   /* No such file or directory */
#define ESRCH 3    /* No such process */
#define EINTR 4    /* Interrupted system call */
#define EIO 5      /* I/O error */
#define ENXIO 6    /* No such device or address */
#define E2BIG 7    /* Argument list too long */
#define ENOEXEC 8  /* Exec format error */
#define EBADF 9    /* Bad file number */
#define ECHILD 10  /* No child processes */
#define EAGAIN 11  /* Try again */
#define ENOMEM 12  /* Out of memory */
#define EACCES 13  /* Permission denied */
#define EFAULT 14  /* Bad address */
#define ENOTBLK 15 /* Block device required */
#define EBUSY 16   /* Device or resource busy */
#define EEXIST 17  /* File exists */
#define EXDEV 18   /* Cross-device link */
#define ENODEV 19  /* No such device */
#define ENOTDIR 20 /* Not a directory */
#define EISDIR 21  /* Is a directory */
#define EINVAL 22  /* Invalid argument */
#define ENFILE 23  /* File table overflow */
#define EMFILE 24  /* Too many open files */
#define ENOTTY 25  /* Not a typewriter */
#define ETXTBSY 26 /* Text file busy */
#define EFBIG 27   /* File too large */
#define ENOSPC 28  /* No space left on device */
#define ESPIPE 29  /* Illegal seek */
#define EROFS 30   /* Read-only file system */
#define EMLINK 31  /* Too many links */
#define EPIPE 32   /* Broken pipe */
#define EDOM 33    /* Math argument out of domain of func */
#define ERANGE 34  /* Math result not representable */
/* From here on the numbers are Linux's, not the historical BSD order. They have
 * to be: every program that reaches this libc was built for linux-musl, and it
 * compares errno against the values that ABI defines. ENOSYS was 37 here, which
 * is Linux's ENOLCK -- so a Zig or Rust runtime that met an unimplemented call
 * reported "Unexpected", having correctly decided that a lock error made no
 * sense where it was. Anything below 35 already agreed with Linux. */
#define EDEADLK 35      /* Resource deadlock would occur */
#define EDEADLOCK EDEADLK
#define ENAMETOOLONG 36 /* File name too long */
#define ENOLCK 37       /* No record locks available */
#define ENOSYS 38       /* Function not implemented */
#define ENOTEMPTY 39    /* Directory not empty */
#define ELOOP 40        /* Too many symbolic links encountered */
#define EWOULDBLOCK EAGAIN
#define ENOMSG 42       /* No message of desired type */
#define EIDRM 43        /* Identifier removed */
#define ENOSTR 60       /* Device not a stream */
#define ENODATA 61      /* No data available */
#define ETIME 62        /* Timer expired */
#define ENOSR 63        /* Out of streams resources */
#define ENOLINK 67      /* Link has been severed */
#define EPROTO 71       /* Protocol error */
#define EMULTIHOP 72    /* Multihop attempted */
#define EBADMSG 74      /* Not a data message */
#define EOVERFLOW 75    /* Value too large for defined data type */
#define EILSEQ 84       /* Illegal byte sequence */
#define ENOTSOCK 88     /* Socket operation on non-socket */
#define EDESTADDRREQ 89 /* Destination address required */
#define EMSGSIZE 90     /* Message too long */
#define EPROTOTYPE 91   /* Protocol wrong type for socket */
#define ENOPROTOOPT 92  /* Protocol not available */
#define EPROTONOSUPPORT 93 /* Protocol not supported */
#define ENOTSUP 95      /* Operation not supported */
#define EOPNOTSUPP ENOTSUP
#define EAFNOSUPPORT 97 /* Address family not supported by protocol */
#define EADDRINUSE 98   /* Address already in use */
#define EADDRNOTAVAIL 99 /* Cannot assign requested address */
#define ENETDOWN 100    /* Network is down */
#define ENETUNREACH 101 /* Network is unreachable */
#define ENETRESET 102   /* Network dropped connection on reset */
#define ECONNABORTED 103 /* Software caused connection abort */
#define ECONNRESET 104  /* Connection reset by peer */
#define ENOBUFS 105     /* No buffer space available */
#define EISCONN 106     /* Transport endpoint is already connected */
#define ENOTCONN 107    /* Transport endpoint is not connected */
#define ETIMEDOUT 110   /* Connection timed out */
#define ECONNREFUSED 111 /* Connection refused */
#define EHOSTDOWN 112   /* Host is down */
#define EHOSTUNREACH 113 /* No route to host */
#define EALREADY 114    /* Operation already in progress */
#define EINPROGRESS 115 /* Operation now in progress */
#define ESTALE 116      /* Stale file handle */
#define EDQUOT 122      /* Quota exceeded */
#define ENOMEDIUM 123   /* No medium found */
#define EMEDIUMTYPE 124 /* Wrong medium type */
#define ECANCELED 125   /* Operation canceled */
#define EOWNERDEAD 130  /* Owner died */
#define ENOTRECOVERABLE 131 /* State not recoverable */

/* SOS: the rest of musl's (arch/generic/bits/errno.h), which its strerror() names. */
#define ECHRNG 44
#define EL2NSYNC 45
#define EL3HLT 46
#define EL3RST 47
#define ELNRNG 48
#define EUNATCH 49
#define ENOCSI 50
#define EL2HLT 51
#define EBADE 52
#define EBADR 53
#define EXFULL 54
#define ENOANO 55
#define EBADRQC 56
#define EBADSLT 57
#define EBFONT 59
#define ENONET 64
#define ENOPKG 65
#define EREMOTE 66
#define EADV 68
#define ESRMNT 69
#define ECOMM 70
#define EDOTDOT 73
#define ENOTUNIQ 76
#define EBADFD 77
#define EREMCHG 78
#define ELIBACC 79
#define ELIBBAD 80
#define ELIBSCN 81
#define ELIBMAX 82
#define ELIBEXEC 83
#define ERESTART 85
#define ESTRPIPE 86
#define EUSERS 87
#define ESOCKTNOSUPPORT 94
#define EPFNOSUPPORT 96
#define ESHUTDOWN 108
#define ETOOMANYREFS 109
#define EUCLEAN 117
#define ENOTNAM 118
#define ENAVAIL 119
#define EISNAM 120
#define EREMOTEIO 121
#define ENOKEY 126
#define EKEYEXPIRED 127
#define EKEYREVOKED 128
#define EKEYREJECTED 129
#define ERFKILL 132
#define EHWPOISON 133

#endif
