// What musl's string files ask of its own <string.h> (src/include/string.h), on top of this library's.
#ifndef MUSL_PRIVATE_STRING_H
#define MUSL_PRIVATE_STRING_H
#include <features.h>
#include_next <string.h>
hidden void *__memrchr(const void *, int, size_t);
hidden char *__stpcpy(char *, const char *);
hidden char *__stpncpy(char *, const char *, size_t);
hidden char *__strchrnul(const char *, int);
#endif
