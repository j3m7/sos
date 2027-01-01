#ifndef _NL_TYPES_H
#define _NL_TYPES_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __SOS_SHARED__
#pragma GCC visibility push(default)
#endif

#define NL_SETD 1
#define NL_CAT_LOCALE 1

typedef int nl_item;
typedef void *nl_catd;

nl_catd catopen (const char *, int);
char *catgets (nl_catd, int, int, const char *);
int catclose (nl_catd);

#ifdef __SOS_SHARED__
#pragma GCC visibility pop
#endif

#ifdef __cplusplus
}
#endif

#endif
