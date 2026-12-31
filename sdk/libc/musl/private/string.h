// musl's src/include/string.h, for its string files.
#ifndef MUSL_PRIVATE_STRING_H
#define MUSL_PRIVATE_STRING_H
// With __GNUC__ musl's copies and searches go by words, which reads up to three bytes past an end, in the same word.
// They ask for it because of may_alias. A compiler without that attribute has to leave accesses of other types where
// they are: TinyCC does.
#ifndef __GNUC__
#define __GNUC__ 4
#endif
#include "../src/include/string.h"
#endif
