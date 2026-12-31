#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys/syscall.h"
#include <unistd.h>

#include <fcntl.h>

#include "../fmt_float.h"

/* The standard streams allocate their buffers at first use (stdio_lazy_obuf,
 * and ic() in scanf.c): most processes never touch stdin, and a program that
 * sets its own stdout buffer would have paid for this one too.
 * stderr's line buffer can be smaller — error lines are short, and it stays
 * block-buffered (see below), just with a lower line-length ceiling. */
#define STDERR_BUFSIZ 128
static FILE _stdin = {0, EOF};
static FILE _stdout = {1, EOF, .oown = STDIO_OBUF_LAZY};
/* stderr is LINE-buffered (osize = BUFSIZ), not unbuffered (osize = 1).
 * fputc() already flushes on '\n' or when the buffer fills, so diagnostics
 * still appear promptly, but a whole line is emitted in ONE block write()
 * instead of one write(fd,&c,1) syscall per character. The latter loses ~half
 * its bytes on this target (rapid single-byte writes outrun the console/FS
 * write path), which was scrambling every error message to every-other-char
 * (e.g. tcc's compile errors became unreadable). Block writes are reliable. */
static FILE _stderr = {2, EOF, .oown = STDIO_OBUF_LAZY};
FILE *stdin = &_stdin;
FILE *stdout = &_stdout;
FILE *stderr = &_stderr;

/* SOS: what fopen() and fdopen() opened and fclose() hasn't closed. */
static FILE *open_streams;

/* SOS: fd of a stream that isn't open any more: a write to it fails. -1 is a stream in memory. */
#define FD_CLOSED (-2)

/* SOS: a write failed, and its data is dropped. */
static int stdio_lost(FILE *fp) {
  fp->istat |= _FILE_ERR;
  if (!fp->lost)
    fp->lost = errno;
  return EOF;
}

/* SOS: fmemopen()'s: one buffer to read and write, isize bytes. icur is the one position, ilen the data's end. */
static int stdio_in_memory(const FILE *fp) {
  return fp->fd == -1 && fp->ibuf && fp->ibuf == fp->obuf;
}

static int stdio_parse_mode(const char *mode) {
  int flags;

  if (mode == NULL || *mode == '\0') {
    errno = EINVAL;
    return -1;
  }

  if (strchr(mode, '+'))
    flags = O_RDWR;
  else if (*mode == 'r')
    flags = O_RDONLY;
  else if (*mode == 'w' || *mode == 'a')
    flags = O_WRONLY;
  else {
    errno = EINVAL;
    return -1;
  }

  if (*mode != 'r')
    flags |= O_CREAT;
  if (*mode == 'w')
    flags |= O_TRUNC;
  if (*mode == 'a')
    flags |= O_APPEND;
  if (*mode != 'r' && strchr(mode, 'x')) /* SOS */
    flags |= O_EXCL;

  return flags;
}

static void stdio_reset_stream(FILE *fp) {
  fp->back = EOF;
  fp->ilen = 0;
  fp->olen = 0;
  fp->icur = 0;
  fp->ostat = 0;
  fp->istat = 0;
  fp->full = 0;
  fp->line = 0;
}

/* A standard stream's first write: give it its buffer. 0 leaves it unbuffered,
 * which still works, one write() per character. */
static int stdio_lazy_obuf(FILE *fp) {
  int size = fp == &_stderr ? STDERR_BUFSIZ : BUFSIZ;
  char *buf;

  if (fp->oown != STDIO_OBUF_LAZY)
    return 0;
  fp->oown = 0;
  buf = malloc(size);
  if (buf == NULL)
    return 0;
  fp->obuf = buf;
  fp->osize = size;
  fp->oown = 1;
  return 1;
}

/* Called in the parent, just before vfork. The child shares this heap and the
 * parent winds the pool back when it resumes (__malloc_vfork_restore), so a buffer
 * the child allocates gets handed out a second time. What a child most often does
 * before it execs is report that it could not: in a process that has not printed
 * an error yet, that first use of stderr would allocate. */
void __stdio_vfork_prepare(void) {
  stdio_lazy_obuf(&_stderr);
}

static int stdio_ensure_buffers(FILE *fp) {
  if (fp->ibuf == NULL) {
    fp->ibuf = malloc(BUFSIZ);
    if (fp->ibuf == NULL)
      return -1;
    fp->isize = BUFSIZ;
    fp->iown = 1;
  }

  if (fp->obuf == NULL) {
    fp->obuf = malloc(BUFSIZ);
    if (fp->obuf == NULL) {
      if (fp->iown && fp->ibuf != NULL) {
        free(fp->ibuf);
        fp->ibuf = NULL;
        fp->iown = 0;
        fp->isize = 0;
      }
      return -1;
    }
    fp->osize = BUFSIZ;
    fp->oown = 1;
  }

  return 0;
}

FILE *tmpfile(void) {
  printf("TODO: implement tmpfile()\n");
  return NULL;
}

FILE *fopen(const char *path, const char *mode) {
  FILE *fp;
  int flags = stdio_parse_mode(mode);

  if (flags < 0)
    return NULL;

  fp = malloc(sizeof(*fp));
  if (fp == NULL)
    return NULL;
  memset(fp, 0, sizeof(*fp));
  fp->fd = open(path, flags, 0600);
  if (fp->fd < 0) {
    free(fp);
    return NULL;
  }
  if (stdio_ensure_buffers(fp) < 0) {
    close(fp->fd);
    free(fp);
    return NULL;
  }
  stdio_reset_stream(fp);
  fp->next = open_streams;
  open_streams = fp;
  return fp;
}

FILE *fdopen(int fd, const char *mode) {
  FILE *fp;
  int flags = stdio_parse_mode(mode);

  if (flags < 0)
    return NULL;

  fp = malloc(sizeof(*fp));
  if (fp == NULL)
    return NULL;
  memset(fp, 0, sizeof(*fp));
  if (fcntl(fd, F_GETFL) < 0) {
    free(fp);
    return NULL;
  }
  fp->fd = fd;
  if (stdio_ensure_buffers(fp) < 0) {
    free(fp);
    return NULL;
  }
  stdio_reset_stream(fp);
  fp->next = open_streams;
  open_streams = fp;
  return fp;
}

FILE *freopen(const char *path, const char *mode, FILE *fp) {
  int flags;
  int fd;

  if (fp == NULL || path == NULL) {
    errno = EINVAL;
    return NULL;
  }

  flags = stdio_parse_mode(mode);
  if (flags < 0)
    return NULL;

  /* SOS: C ignores what fails with the old file, and close() always fails for
   * 0, 1 and 2, which are no files here. */
  fflush(fp);
  if (fp->fd >= 0)
    close(fp->fd);
  fp->lost = 0;

  fd = open(path, flags, 0600);
  if (fd < 0) {
    fp->fd = FD_CLOSED;
    stdio_reset_stream(fp);
    return NULL;
  }

  if (stdio_ensure_buffers(fp) < 0) {
    close(fd);
    fp->fd = FD_CLOSED;
    stdio_reset_stream(fp);
    return NULL;
  }

  fp->fd = fd;
  stdio_reset_stream(fp);
  return fp;
}

int fclose(FILE *fp) {
  /* SOS: EOF as well when this write or an earlier one failed. */
  fflush(fp);
  /* SOS: 0, 1 and 2 are no files here, and fmemopen()'s stream has none. */
  int ret = fp->fd >= -1 && fp->fd <= 2 ? 0 : close(fp->fd);
  if (fp->lost) {
    errno = fp->lost;
    ret = EOF;
  }
  for (FILE **at = &open_streams; *at; at = &(*at)->next)
    if (*at == fp) {
      *at = fp->next;
      break;
    }
  if (fp->iown)
    free(fp->ibuf);
  if (fp->oown)
    free(fp->obuf);
  /* fclose(stdout) is legal (and used by gcc-torture printf tests after
   * freopen): the standard streams are statics in this file, not heap
   * chunks — free(&_stdout) inserted .data into the allocator's free list
   * and corrupted it (HardFault on the next malloc/free walk).  Mark the
   * static stream closed instead of freeing it. */
  if (fp == stdin || fp == stdout || fp == stderr) {
    fp->fd = FD_CLOSED;
    fp->ibuf = NULL;
    fp->obuf = NULL;
    fp->iown = 0;
    fp->oown = 0;
    fp->isize = 0;
    fp->osize = 0;
    stdio_reset_stream(fp);
  } else {
    free(fp);
  }
  return ret;
}

int fflush(FILE *fp) {
  /* POSIX: fflush(NULL) flushes all open output streams.  Without this
   * check fp==NULL dereferenced address 0 — on this MMU-less target that
   * is the SSRAM alias of the kernel image, so fp->fd/obuf/olen read
   * kernel vector-table words and the "flush" became a wild multi-MB
   * write of the kernel image to the console (toybox xexit calls
   * fflush(0) after every builtin). exit() calls this too. */
  if (fp == NULL) {
    int r = 0;
    if (fflush(stdout))
      r = EOF;
    if (fflush(stderr))
      r = EOF;
    for (FILE *f = open_streams; f; f = f->next)
      if (fflush(f))
        r = EOF;
    return r;
  }
  if (fp->fd == -1 || fp->olen == 0)
    return 0;
  /* SOS: a short write goes on with the rest. What a failed one leaves is
   * dropped: kept, a part of it could be written twice. */
  int size = fp->olen;
  fp->olen = 0;
  for (int done = 0; done < size;) {
    int n = write(fp->fd, fp->obuf + done, size - done);
    if (n <= 0)
      return stdio_lost(fp);
    done += n;
  }
  return 0;
}

/* SOS: at the position, or the end; a NUL behind what has become longer, if there is room. */
static int memory_put(int c, FILE *fp) {
  if (fp->append)
    fp->icur = fp->ilen;
  if (fp->icur >= fp->osize) {
    if (!fp->osize) { /* only to be read: nothing is lost that fclose() should tell */
      errno = EBADF;
      fp->istat |= _FILE_ERR;
      return EOF;
    }
    errno = ENOSPC;
    return stdio_lost(fp);
  }
  fp->obuf[fp->icur++] = c;
  if (fp->icur > fp->ilen) {
    fp->ilen = fp->icur;
    if (fp->ilen < fp->isize)
      fp->obuf[fp->ilen] = '\0';
  }
  return (unsigned char)c;
}

/* SOS: returns the byte, as C says: (char)-1 isn't EOF. */
int fputc(int c, FILE *fp) {
  if (stdio_in_memory(fp))
    return memory_put(c, fp);
  if (fp->osize == 0 && !stdio_lazy_obuf(fp)) {
    // String sinks (fd -1) with no room — e.g. the vsnprintf(NULL, 0, ...)
    // length-measuring idiom — must only count (via vfprintf's return), never
    // touch a real fd.
    if (fp->fd == -1)
      return (unsigned char)c;
    if (write(fp->fd, (char *)&c, 1) != 1)
      return stdio_lost(fp);
    return (unsigned char)c;
  }
  if (fp->olen < fp->osize) {
    fp->obuf[fp->olen++] = c;
    fp->ostat++;
  }
  if ((c == '\n' && !fp->full) || fp->olen == fp->osize)
    if (fflush(fp))
      return EOF;
  return (unsigned char)c;
}

int putchar(int c) {
  return fputc(c, stdout);
}

/* SOS: a negative precision is none; with one, no more is read than it says. */
static int ostr(FILE *fp, char *s, int wid, int left, int precision) {
  // Match glibc behaviour for printf("%s", NULL) instead of dereferencing a
  // null pointer (which faults once the MPU is active rather than silently
  // reading whatever 0x0 aliases on the target).
  if (s == NULL)
    s = "(null)";
  int len = precision < 0 ? strlen(s) : strnlen(s, precision);
  int fill = wid > len ? wid - len : 0;
  if (!left)
    for (int i = 0; i < fill; i++)
      fputc(' ', fp);
  for (int i = 0; i < len; i++)
    fputc((unsigned char)s[i], fp);
  if (left)
    for (int i = 0; i < fill; i++)
      fputc(' ', fp);
  return len + fill;
}

static char *digs = "0123456789abcdef";
static char *digs_uc = "0123456789ABCDEF";

typedef union {
  double d;
  unsigned long long u;
} fmt_double_bits;

#define FMT_LEFT 0001   /* flag '-' */
#define FMT_PLUS 0002   /* flag '+' */
#define FMT_BLANK 0004  /* flag ' ' */
#define FMT_ALT 0010    /* flag '#' */
#define FMT_ZERO 0020   /* flag '0' */
#define FMT_SIGNED 0040 /* is the conversion signed? */
#define FMT_UCASE 0100  /* uppercase hex digits? */

static int fmt_emit_float(FILE *fp, const char *buf, int wid, int flags,
                          int zero_flag, char sign) {
  int fill_zero = zero_flag && !(flags & FMT_LEFT);
  int left = flags & FMT_LEFT;
  int len = strlen(buf) + (sign ? 1 : 0);
  int size = 0;

  if (!fill_zero && !left)
    while (len < wid) {
      fputc(' ', fp);
      ++size;
      ++len;
    }
  if (sign) {
    fputc(sign, fp);
    ++size;
  }
  if (fill_zero && !left)
    while (len < wid) {
      fputc('0', fp);
      ++size;
      ++len;
    }
  size += ostr(fp, (char *)buf, 0, 0, -1);
  if (left)
    while (len < wid) {
      fputc(' ', fp);
      ++size;
      ++len;
    }

  return size;
}

static int ofloat(FILE *fp, double value, int wid, int flags, int precision,
                  int zero_flag, int upper, char kind) {
  char buf[FMT_FLOAT_ROOM]; /* SOS: the digits are fmt_float()'s, exact */
  char sign = '\0';
  fmt_double_bits bits = {.d = value};
  unsigned long long frac_mask = (1ULL << 52) - 1;
  unsigned long long exponent = (bits.u >> 52) & 0x7ff;

  if (bits.u >> 63) {
    sign = '-';
    bits.u &= ~(1ULL << 63);
    value = bits.d;
  } else if (flags & FMT_PLUS) {
    sign = '+';
  } else if (flags & FMT_BLANK) {
    sign = ' ';
  }

  if (precision < 0)
    precision = 6;

  if (exponent == 0x7ff) {
    int is_nan = (bits.u & frac_mask) != 0;
    const char *special =
        is_nan ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");

    if (is_nan && !(flags & (FMT_PLUS | FMT_BLANK)))
      sign = '\0';

    return fmt_emit_float(fp, special, wid, flags, 0, sign); /* SOS: no zeros */
  }

  fmt_float(buf, value, precision, kind, flags & FMT_ALT, upper);

  return fmt_emit_float(fp, buf, wid, flags, zero_flag, sign);
}

/* SOS: the precision is the least number of digits, -1 none; the width is around them. */
static int oint(FILE *fp, unsigned long long n, int base, int wid, int bytes,
                int flags, int precision) {
  char buf[24]; /* 22 octal digits */
  char prefix[2];
  int len = 0; /* length of sign or base prefix */
  int d = 0;

  if (flags & FMT_SIGNED) {
    /* `signed char`, not `char`: plain char is UNSIGNED on ARM, so the cast
       zero-extended and the test was dead -- %hhd printed 128 where it owed
       -128, and reported a width one short with it. gcc.c-torture/execute/
       pr78622 is exactly this ("%hhd" of 4224). The other three widths are
       signed types under every ABI we build for. */
    if ((bytes == 4 && ((int)n < 0)) || (bytes == 8 && ((long long)n < 0)) ||
        (bytes == 2 && ((short)n < 0)) ||
        (bytes == 1 && ((signed char)n < 0))) {
      prefix[len++] = '-';
      n = -n;
    } else if (flags & (FMT_PLUS | FMT_BLANK)) {
      prefix[len++] = flags & FMT_PLUS ? '+' : ' ';
    }
  }
  if (bytes == 1)
    n &= 0x000000ff;
  if (bytes == 2)
    n &= 0x0000ffff;
  if (bytes == 4)
    n &= 0xffffffff;
  if (n && (flags & FMT_ALT) && base == 16) {
    prefix[len++] = '0';
    prefix[len++] = flags & FMT_UCASE ? 'X' : 'x';
  }
  for (; n; n /= base)
    buf[sizeof(buf) - ++d] = (flags & FMT_UCASE ? digs_uc : digs)[n % base];

  int zeros = (precision < 0 ? 1 : precision) - d;
  if (zeros < 0)
    zeros = 0;
  if ((flags & FMT_ALT) && base == 8 && !zeros)
    zeros = 1;
  int fill = wid - len - zeros - d;
  if (fill < 0)
    fill = 0;
  int size = len + zeros + d + fill;
  if (precision < 0 && (flags & (FMT_ZERO | FMT_LEFT)) == FMT_ZERO) {
    zeros += fill;
    fill = 0;
  }

  if (!(flags & FMT_LEFT))
    for (; fill; fill--)
      fputc(' ', fp);
  for (int i = 0; i < len; i++)
    fputc(prefix[i], fp);
  while (zeros--)
    fputc('0', fp);
  for (; d; d--)
    fputc(buf[sizeof(buf) - d], fp);
  while (fill--)
    fputc(' ', fp);
  return size;
}

static const char *fmt_flags = "-+ #0";

int vfprintf(FILE *fp, const char *fmt, va_list ap) {
  const char *s = fmt;
  int n = 0;
  int before = fp->istat & _FILE_ERR;
  fp->istat &= ~_FILE_ERR;
  while (*s) {
    int c = (unsigned char)*s++;
    int wid = 0;
    int bytes = sizeof(int);
    int flags = 0;
    int left;
    int zero_flag;
    int float_long = 0;
    int max_len = -1; /* SOS: the precision, -1 none */
    const char *f;
    if (c != '%') {
      fputc(c, fp);
      ++n;
      continue;
    }
    while (*s && (f = strchr(fmt_flags, *s))) { /* SOS: not the end */
      flags |= 1 << (f - fmt_flags);
      s++;
    }
    left = flags & FMT_LEFT;
    zero_flag = flags & FMT_ZERO;
    if (*s == '*') {
      wid = va_arg(ap, int);
      if (wid < 0) {
        flags |= FMT_LEFT;
        left = 1;
        wid = -wid;
      }
      s++;
    } else {
      while (isdigit(*s)) {
        wid *= 10;
        wid += *s++ - '0';
      }
    }

    if (*s == '.') {
      ++s;
      if (*s == '*') {
        max_len = va_arg(ap, int);
        s++;
      } else {
        max_len = 0;
        while (isdigit(*s)) {
          max_len *= 10;
          max_len += *s++ - '0';
        }
      }
    }

    {
      int l_count = 0;
      while (*s == 'l') {
        l_count++;
        s++;
      }
      if (l_count >= 2)
        bytes = sizeof(long long);
      else if (l_count == 1)
        bytes = sizeof(long);
    }
    while (*s == 'h') {
      bytes = bytes < sizeof(int) ? sizeof(char) : sizeof(short);
      s++;
    }
    if (*s == 'z') {
      bytes = sizeof(size_t);
      s++;
    } else if (*s == 'j') {
      bytes = sizeof(intmax_t);
      s++;
    } else if (*s == 't') {
      bytes = sizeof(ptrdiff_t);
      s++;
    }
    if (*s == 'L') {
      float_long = 1;
      s++;
    }
    switch ((c = *s++)) {
    case 'd':
    case 'i':
      flags |= FMT_SIGNED;
      if (bytes >= (int)sizeof(long long))
        n += oint(fp, va_arg(ap, long long), 10, wid, bytes, flags, max_len);
      else
        n += oint(fp, va_arg(ap, long), 10, wid, bytes, flags, max_len);
      break;
    case 'u':
      flags &= ~FMT_ALT;
      if (bytes >= (int)sizeof(long long))
        n += oint(fp, va_arg(ap, unsigned long long), 10, wid, bytes, flags,
                  max_len);
      else
        n +=
            oint(fp, va_arg(ap, unsigned long), 10, wid, bytes, flags, max_len);
      break;
    case 'o':
      if (bytes >= (int)sizeof(long long))
        n += oint(fp, va_arg(ap, unsigned long long), 8, wid, bytes, flags,
                  max_len);
      else
        n += oint(fp, va_arg(ap, unsigned long), 8, wid, bytes, flags, max_len);
      break;
    case 'p':
      flags |= FMT_ALT;
    case 'x':
      if (bytes >= (int)sizeof(long long))
        n += oint(fp, va_arg(ap, unsigned long long), 16, wid, bytes, flags,
                  max_len);
      else
        n +=
            oint(fp, va_arg(ap, unsigned long), 16, wid, bytes, flags, max_len);
      break;
    case 'X':
      flags |= FMT_UCASE;
      if (bytes >= (int)sizeof(long long))
        n += oint(fp, va_arg(ap, unsigned long long), 16, wid, bytes, flags,
                  max_len);
      else
        n +=
            oint(fp, va_arg(ap, unsigned long), 16, wid, bytes, flags, max_len);
      break;
    case 'c':
      if (left) {
        fputc(va_arg(ap, int), fp);
        ++n;
      }
      while (wid-- > 1) {
        fputc(' ', fp);
        ++n;
      }
      if (!left) {
        fputc(va_arg(ap, int), fp);
        ++n;
      }
      break;
    case 's':
      n += ostr(fp, va_arg(ap, char *), wid, left, max_len);
      break;
    case 'f':
    case 'F':
      if (float_long)
        n += ofloat(fp, (double)va_arg(ap, long double), wid, flags, max_len,
                    zero_flag, c == 'F', 'f');
      else
        n += ofloat(fp, va_arg(ap, double), wid, flags, max_len, zero_flag,
                    c == 'F', 'f');
      break;
    case 'g':
    case 'G':
      if (float_long)
        n += ofloat(fp, (double)va_arg(ap, long double), wid, flags, max_len,
                    zero_flag, c == 'G', 'g');
      else
        n += ofloat(fp, va_arg(ap, double), wid, flags, max_len, zero_flag,
                    c == 'G', 'g');
      break;
    case 'e':
    case 'E':
      if (float_long)
        n += ofloat(fp, (double)va_arg(ap, long double), wid, flags, max_len,
                    zero_flag, c == 'E', 'e');
      else
        n += ofloat(fp, va_arg(ap, double), wid, flags, max_len, zero_flag,
                    c == 'E', 'e');
      break;
    case 'a':
    case 'A':
      /* SOS: not written out, but its argument is taken. */
      (void)va_arg(ap, double);
      fputc('%', fp);
      fputc(c, fp);
      n += 2;
      break;
    case 'n':
      /* SOS: all that was to be written, in the size asked for. */
      if (bytes == 1)
        *va_arg(ap, signed char *) = n;
      else if (bytes == 2)
        *va_arg(ap, short *) = n;
      else if (bytes == 8)
        *va_arg(ap, long long *) = n;
      else
        *va_arg(ap, int *) = n;
      break;
    case '\0':
      s--;
      break;
    default: {
      fputc(c, fp);
      ++n;
    }
    }
  }
  /* SOS: a failed write shows, also when an earlier one had failed. */
  if (fp->istat & _FILE_ERR)
    n = -1;
  fp->istat |= before;
  return n;
}

void perror(const char *s) {
  const char *msg = strerror(errno);
  if (s && *s)
    fprintf(stderr, "%s: %s\n", s, msg);
  else
    fprintf(stderr, "%s\n", msg);
}

int vsnprintf(char *dst, size_t sz, const char *fmt, va_list ap) {
  FILE f = {-1, EOF};
  int ret;
  f.obuf = dst;
  // sz == 0 (and dst may be NULL) is the standard "measure length" idiom: count
  // only, write nothing. Guard against the sz - 1 underflow and the terminator
  // store into a NULL/zero-size buffer (which faults once the MPU is active).
  f.osize = sz > INT_MAX ? INT_MAX : sz ? sz - 1 : 0; /* SOS: the first */
  ret = vfprintf(&f, fmt, ap);
  if (dst != NULL && sz > 0)
    dst[f.olen] = '\0';
  return ret;
}

int vsprintf(char *dst, const char *fmt, va_list ap) {
  return vsnprintf(dst, 1 << 20, fmt, ap);
}

int printf(const char *fmt, ...) {
  va_list ap;
  int ret;
  va_start(ap, fmt);
  ret = vfprintf(stdout, fmt, ap);
  va_end(ap);
  return ret;
}

int vprintf(const char *fmt, va_list ap) {
  return vfprintf(stdout, fmt, ap);
}

int fprintf(FILE *fp, const char *fmt, ...) {
  va_list ap;
  int ret;
  va_start(ap, fmt);
  ret = vfprintf(fp, fmt, ap);
  va_end(ap);
  return ret;
}

int sprintf(char *dst, const char *fmt, ...) {
  va_list ap;
  int ret;
  va_start(ap, fmt);
  ret = vsprintf(dst, fmt, ap);
  va_end(ap);
  return ret;
}

int snprintf(char *dst, size_t sz, const char *fmt, ...) {
  va_list ap;
  int ret;
  va_start(ap, fmt);
  ret = vsnprintf(dst, sz, fmt, ap);
  va_end(ap);
  return ret;
}

int fputs(const char *s, FILE *fp) {
  if (!fp)
    return EOF;
  int n = 0;
  while (*s) {
    if (fputc((unsigned char)*s++, fp) == EOF)
      return EOF;
    n++;
  }
  return n;
}

int puts(const char *s) {
  int ret = fputs(s, stdout);
  if (ret == EOF)
    return EOF;
  if (fputc('\n', stdout) == EOF)
    return EOF;
  return ret + 1;
}

/* Chunked, and deliberately without fputc's newline flush: fwrite is the
   bulk/binary path (a compiler writing an object file emits a 0x0A byte
   every ~256 bytes, and flushing on each one made every write a syscall).
   Line-timed console output still goes through fputc/fputs. String sinks
   and unbuffered streams keep the fputc path for its counting semantics. */
long fwrite(void *v, long sz, long n, FILE *fp) {
  const unsigned char *s = v;
  long total = n * sz;
  long left = total;
  if (total <= 0)
    return 0;
  if (fp->fd >= 0 && fp->osize == 0)
    stdio_lazy_obuf(fp); /* SOS: without a buffer it is written straight through */
  if (fp->fd < 0) {
    while (left > 0) {
      if (fputc(*s++, fp) == EOF)
        return (total - left) / sz;
      left--;
    }
    return n;
  }
  while (left > 0) {
    long room;
    if (fp->olen == 0 && left >= (long)fp->osize) {
      /* buffer is empty and the remainder would fill it anyway: write the
         whole chunk straight through */
      long w = write(fp->fd, (char *)s, left);
      if (w <= 0) {
        stdio_lost(fp);
        break;
      }
      fp->ostat += w;
      s += w;
      left -= w;
      continue;
    }
    room = fp->osize - fp->olen;
    if (room > left)
      room = left;
    memcpy(fp->obuf + fp->olen, s, room);
    fp->olen += room;
    fp->ostat += room;
    s += room;
    left -= room;
    if (fp->olen == fp->osize && fflush(fp)) {
      left += room; /* SOS: dropped */
      break;
    }
  }
  /* SOS: the terminal's streams, and those set to it, show a line when it ends. The compiler makes fwrite() of
   * fputs(). */
  if (!left && fp->olen && !fp->full && (fp->line || fp == stdout || fp == stderr) && memchr(v, '\n', total)) {
    long kept = fp->olen;
    if (fflush(fp))
      left = kept < total ? kept : total;
  }
  return (total - left) / sz;
}

int fseek(FILE *fp, long offset, int whence) {
  if (stdio_in_memory(fp)) { /* SOS */
    long from = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? fp->icur - (fp->back != EOF) : fp->ilen;
    if ((whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) || offset < -from ||
        offset > fp->isize - from) {
      errno = EINVAL;
      return -1;
    }
    fp->icur = from + offset;
    fp->back = EOF;
    fp->istat &= ~_FILE_EOF;
    return 0;
  }
  if (fp->fd < 0) {
    errno = EBADF;
    return -1;
  }
  if (fflush(fp)) /* SOS */
    return -1;
  if (whence == SEEK_CUR) /* SOS: from where the program is, not from what was read ahead */
    offset -= fp->ilen - fp->icur + (fp->back != EOF);
  if (lseek(fp->fd, offset, whence) < 0)
    return -1;
  fp->ilen = fp->olen = 0;
  fp->icur = 0;
  fp->back = EOF;
  fp->istat &= ~_FILE_EOF;
  return 0;
}

long ftell(FILE *fp) {
  if (stdio_in_memory(fp))
    return fp->icur - (fp->back != EOF);
  if (fp->fd < 0) {
    errno = EBADF;
    return -1;
  }
  fflush(fp);
  return lseek(fp->fd, 0, SEEK_CUR) - fp->ilen + fp->icur - (fp->back != EOF);
}

void rewind(FILE *fp) {
  (void)fseek(fp, 0, SEEK_SET);
  fp->istat &= ~(_FILE_EOF | _FILE_ERR); /* SOS: not clearerr(): what was lost stays lost */
}

int fgetpos(FILE *fp, fpos_t *pos) {
  long off = ftell(fp);
  if (off < 0)
    return -1;
  *pos = off;
  return 0;
}

int fsetpos(FILE *fp, const fpos_t *pos) {
  return fseek(fp, *pos, SEEK_SET);
}

int ferror(FILE *fp) {
  return (fp->istat & _FILE_ERR) != 0;
}

int pclose(FILE *stream) {
  int ret = fclose(stream);
  if (ret < 0)
    return EOF;
  return ret;
}

FILE *popen(const char *command, const char *type) {
  return NULL;
}

int renameat2(int olddirfd, const char *oldpath, int newdirfd,
              const char *newpath, unsigned int flags) {
  const rename_context context = {
      .olddirfd = olddirfd,
      .oldpath = oldpath,
      .newdirfd = newdirfd,
      .newpath = newpath,
      .flags = flags,
  };
  return trigger_syscall(sys_renameat2, &context);
}

int renameat(int olddirfd, const char *oldpath, int newdirfd,
             const char *newpath) {
  return renameat2(olddirfd, oldpath, newdirfd, newpath, 0);
}

int rename(const char *oldpath, const char *newpath) {
  return renameat2(AT_FDCWD, oldpath, AT_FDCWD, newpath, 0);
}

FILE *fmemopen(void *buf, size_t size, const char *mode) {
  FILE *fp;
  int flags = stdio_parse_mode(mode);

  if (flags < 0)
    return NULL;

  fp = malloc(sizeof(*fp));
  if (fp == NULL)
    return NULL;
  memset(fp, 0, sizeof(*fp));
  fp->fd = -1;
  if (buf == NULL) {
    /* SOS: its own, empty */
    buf = calloc(size, 1);
    if (buf == NULL) {
      free(fp);
      return NULL;
    }
    fp->iown = 1;
  } else if (*mode == 'w' && size) {
    *(char *)buf = '\0'; /* SOS */
  }
  fp->ibuf = buf;
  fp->obuf = buf;

  fp->isize = size;

  if (flags & O_WRONLY || flags & O_RDWR) {
    fp->osize = fp->isize;
  }
  /* SOS: "r" and "r+" have all of it, "w" starts empty, "a" goes on behind the text */
  fp->ilen = *mode == 'a' ? strnlen(buf, size) : *mode == 'w' ? 0 : size;
  fp->append = *mode == 'a';
  fp->icur = fp->append ? fp->ilen : 0;
  fp->back = EOF;
  fp->oown = 0;
  return fp;
}

/*
 * Read up to and including `delimiter`, growing the caller's buffer to fit.
 *
 * This was a stub that printed "TODO: Implement getdelim" and returned -1,
 * which is how `grep` first behaved on this device: it opened its input, asked
 * for a line, was told there wasn't one, and printed the TODO instead of the
 * match. A stub that announces itself is kinder than one that returns garbage,
 * but it is still a function that exists in the header and not in the library.
 *
 * `*n` is the size of the BUFFER, not the length of the line -- that is the
 * part of the contract worth stating, because the `getline` that used to live
 * in scanf.c got it wrong in both directions: it reported the character count
 * back in `*n`, and it assumed any buffer it was handed was at least 128 bytes
 * and wrote into it on that assumption. A caller passing a 16-byte buffer with
 * `*n = 16` -- which is exactly what the interface invites -- had its heap
 * overwritten. Everything routes through here now, so there is one place that
 * knows how big the buffer is.
 */
ssize_t getdelim(char **lineptr, size_t *n, int delimiter, FILE *stream) {
  size_t used = 0;
  int c;

  if (lineptr == NULL || n == NULL || stream == NULL) {
    errno = EINVAL;
    return -1;
  }

  if (*lineptr == NULL || *n < 2) {
    char *fresh = realloc(*lineptr, 128);
    if (fresh == NULL) {
      errno = ENOMEM;
      stream->istat |= _FILE_ERR; /* SOS: not the end of the input */
      return -1;
    }
    *lineptr = fresh;
    *n = 128;
  }

  while ((c = fgetc(stream)) != EOF) {
    /* Room for this character and the terminator, always. */
    if (used + 2 > *n) {
      size_t want = *n * 2;
      char *fresh = realloc(*lineptr, want);
      if (fresh == NULL) {
        errno = ENOMEM;
        stream->istat |= _FILE_ERR;
        return -1;
      }
      *lineptr = fresh;
      *n = want;
    }
    (*lineptr)[used++] = (char)c;
    if (c == delimiter) {
      break;
    }
  }

  /* End of input with nothing read is the only -1 that is not an error, and
   * the caller tells the two apart with ferror() rather than by the return. */
  if (used == 0) {
    return -1;
  }
  (*lineptr)[used] = '\0';
  return (ssize_t)used;
}

void clearerr(FILE *fp) {
  fp->istat &= ~(_FILE_EOF | _FILE_ERR);
  fp->lost = 0; /* SOS */
}

int setvbuf(FILE *fp, char *buf, int mode, size_t size) {
  int own = 0;

  if (fp->fd < 0 || (mode != _IOFBF && mode != _IOLBF && mode != _IONBF))
    return -1;
  /* SOS: the mode counts, a failed allocation is said, the old buffer is freed */
  if (mode == _IONBF) {
    buf = NULL;
    size = 0;
  } else if (buf == NULL) {
    if (!size)
      size = BUFSIZ;
    buf = malloc(size);
    if (buf == NULL)
      return -1;
    own = 1;
  }
  fflush(fp);
  if (fp->oown == 1)
    free(fp->obuf);
  fp->obuf = buf;
  fp->oown = own;
  fp->osize = size;
  fp->olen = 0;
  fp->full = mode == _IOFBF;
  fp->line = mode == _IOLBF;
  return 0;
}
int vdprintf(int fildes, const char *format, va_list ap) {
  if (fildes < 0) { /* SOS: below 0 a stream is one in memory */
    errno = EBADF;
    return -1;
  }
  char buf[BUFSIZ];
  FILE f = {fildes, EOF, NULL, buf, 0, sizeof(buf)};
  int ret = vfprintf(&f, format, ap);
  fflush(&f);
  return f.istat & _FILE_ERR ? -1 : ret; /* SOS: a write failed, this one or one on the way */
}

int dprintf(int fildes, const char *format, ...) {
  va_list ap;
  int ret;
  va_start(ap, format);
  ret = vdprintf(fildes, format, ap);
  va_end(ap);
  return ret;
}

int fileno(FILE *fp) {
  if (fp == NULL || fp->fd < 0) { /* SOS: no file */
    errno = EBADF;
    return -1;
  }
  return fp->fd;
}
