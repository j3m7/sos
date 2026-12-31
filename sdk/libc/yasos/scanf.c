#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <stdlib.h>

static int ic(FILE *fp) {
  if (fp->back != EOF) {
    int i = fp->back;
    fp->back = EOF;
    return i;
  }

  if (fp->ibuf == fp->obuf && fp->fd == -1) {
    if (fp->icur < fp->ilen) { /* SOS: the data's end */
      return (unsigned char)fp->ibuf[fp->icur++];
    }
    fp->istat |= _FILE_EOF;
    return EOF;
  }

  while (fp->fd >= 0 && fp->icur == fp->ilen) {
    int nr;
    /* stdin's buffer waits for its first read */
    if (fp->ibuf == NULL) {
      if ((fp->ibuf = malloc(BUFSIZ)) == NULL) {
        fp->istat |= _FILE_ERR;
        return EOF;
      }
      fp->isize = BUFSIZ;
      fp->iown = 1;
    }
    nr = read(fp->fd, fp->ibuf, fp->isize);
    if (nr <= 0) {
      fp->istat |= nr ? _FILE_ERR : _FILE_EOF;
      break;
    }
    fp->ilen = nr;
    fp->icur = 0;
  }
  if (fp->icur < fp->ilen)
    return (unsigned char)fp->ibuf[fp->icur++];
  if (fp->fd < 0)
    fp->istat |= _FILE_EOF;
  return EOF;
}

void setbuf(FILE *fp, char *buf) {
  setvbuf(fp, buf, buf ? _IOFBF : _IONBF, BUFSIZ); /* SOS */
}

int fgetc(FILE *fp) {
  return ic(fp);
}

int getchar(void) {
  return ic(stdin);
}

int ungetc(int c, FILE *fp) {
  if (c == EOF || fp->back != EOF)
    return EOF;
  fp->back = (unsigned char)c;
  /* a byte to read again means the stream is no longer at its end */
  fp->istat &= ~_FILE_EOF;
  return fp->back;
}

char *fgets(char *s, int sz, FILE *fp) {
  int i = 0;
  int c;
  if (sz <= 0) /* SOS: no room for anything */
    return NULL;
  while (i + 1 < sz && (c = ic(fp)) != EOF) {
    s[i++] = c;
    if (c == '\n')
      break;
  }
  s[i] = '\0';
  return i || sz == 1 ? s : NULL;
}

/* Chunked: drain the pushback byte and any buffered bytes, then read()
   straight into the caller's buffer when the remainder is at least one
   buffer's worth. String sources (sscanf's ibuf==obuf FILEs) and anything
   else unusual keep the ic() path. */
long fread(void *v, long sz, long n, FILE *fp) {
  char *s = v;
  long total = n * sz;
  long got = 0;
  if (total <= 0)
    return 0;
  while (got < total) {
    if (fp->back != EOF || fp->fd < 0 || fp->ibuf == NULL) {
      int c = ic(fp);
      if (c == EOF)
        break;
      s[got++] = c;
      continue;
    }
    if (fp->icur < fp->ilen) {
      long avail = fp->ilen - fp->icur;
      if (avail > total - got)
        avail = total - got;
      memcpy(s + got, fp->ibuf + fp->icur, avail);
      fp->icur += avail;
      got += avail;
      continue;
    }
    if (total - got >= (long)fp->isize) {
      long r = read(fp->fd, s + got, total - got);
      if (r <= 0) {
        fp->istat |= r ? _FILE_ERR : _FILE_EOF;
        break;
      }
      got += r;
    } else {
      int c = ic(fp);
      if (c == EOF)
        break;
      s[got++] = c;
    }
  }
  return got / sz;
}

/* Whether a read has already found the end, as C says: not a peek. The old
   peek kept the byte in a `char`, unsigned on ARM, so EOF never compared equal
   -- feof() was never true and pushed back a 0xFF for fread() to return, and
   make's "while (!feof(stdin)) fread()" copied `make -f -` input forever (a
   pipe peek would block, too). */
int feof(FILE *fp) {
  return (fp->istat & _FILE_EOF) != 0;
}

/* `getline` is `getdelim` with the delimiter spelled out -- and it lives here
 * only because it always has. The implementation that used to be here had its
 * own buffer growth, its own idea of what `*n` meant, and a heap overflow to
 * go with it; see the note on getdelim in stdio.c. */
ssize_t getline(char **lineptr, size_t *n, FILE *fp) {
  return getdelim(lineptr, n, '\n', fp);
}
