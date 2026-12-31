// What musl's string files ask of its own <string.h> (src/include/string.h), on top of this library's.
#ifndef MUSL_PRIVATE_STRING_H
#define MUSL_PRIVATE_STRING_H
#include <features.h>
#include_next <string.h>
hidden void *__memrchr(const void *, int, size_t);
hidden char *__stpcpy(char *, const char *);
hidden char *__stpncpy(char *, const char *, size_t);
hidden char *__strchrnul(const char *, int);
// With __GNUC__ musl's copies and searches go by words, which reads up to three bytes past an end, in the same word.
// They ask for it because of may_alias. A compiler without that attribute has to leave accesses of other types where
// they are: TinyCC does.
#ifndef __GNUC__
#define __GNUC__ 4
#endif
#endif
