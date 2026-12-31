// Copyright (c) 2026 Mateusz Stadnik <matgla@live.com>
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

/* The bounded and the explicit string functions: strlcpy and strlcat (POSIX
 * 2024), memset_explicit (C23) and explicit_bzero. */

#include <string.h>

/* memset that is never optimised away, for secrets about to go out of scope.
   tcc knows memset by name (its dead store passes drop one into a buffer
   that is not read again) but not this function, so a call is opaque to it;
   the empty asm keeps a compiler that sees through calls (LTO) from dropping
   the stores here. */
void *memset_explicit(void *s, int c, size_t n)
{
  memset(s, c, n);
  __asm__ __volatile__("" : : "r"(s) : "memory");
  return s;
}

