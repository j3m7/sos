#ifndef _LIBGEN_H
#define _LIBGEN_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __SOS_SHARED__
#pragma GCC visibility push(default)
#endif

char *dirname(char *);
char *basename(char *);

#ifdef __SOS_SHARED__
#pragma GCC visibility pop
#endif

#ifdef __cplusplus
}
#endif

#endif
