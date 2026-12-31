#ifndef MUSL_PRIVATE_LANGINFO_H
#define MUSL_PRIVATE_LANGINFO_H
#include "features.h"
#include_next <langinfo.h>
hidden char *__nl_langinfo_l(nl_item, locale_t);
#endif
