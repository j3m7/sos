// strcasecmp.c and strncasecmp.c also define the forms with a locale.
#ifndef MUSL_PRIVATE_STRINGS_H
#define MUSL_PRIVATE_STRINGS_H
#include <features.h>
#include <locale.h>
#include_next <strings.h>
#endif
