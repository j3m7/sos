#include "one.h"

int one_count = 5;                      // each program has its own
static int quiet[40];
static int *const last = &quiet[39];    // an address, put in at each start
const char *const one_names[2] = { "one", "the first" };

int one_add(int v) {
    *last += v;
    return one_count += v;
}

int one_call(int (*f)(int), int v) { return f(v) + *last; }
