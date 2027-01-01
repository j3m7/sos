// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdio.h>
#include <string.h>
#include <alloca.h>
__attribute__((noinline)) int use(char *p, int n) { memset(p, 1, n); return p[n - 1] + n; }
__attribute__((noinline)) int f(int n)
{
    int r = use(alloca(n), n);
    r += use(alloca(n + 8), n);
    return r + n;
}
int main(void)
{
    printf("%d\n", f(40));
    printf("%d\n", f(100));
    return 0;
}
