// SPDX-License-Identifier: GPL-3.0-or-later
/* 0.0f - 0.0f is +0. GCC 16 for the PC says -0 here. */
#include <stdio.h>
#include <string.h>
signed char c = 1; volatile unsigned char z;
static unsigned bits(float f) { unsigned u; memcpy(&u, &f, 4); return u; }
float a(void) { return (float)(65280 <= c) - (float)z; }
float b(void) { return 0.0f - (float)z; }
float d(float k) { return k - (float)z; }
int main(void) { printf("%08x %08x %08x\n", bits(a()), bits(b()), bits(d(0.0f))); return 0; }
