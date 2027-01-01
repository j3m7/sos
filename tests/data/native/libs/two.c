#include "one.h"
#include "two.h"

static int calls;

int two_twice(int v) {
    calls++;
    int r = one_add(v);
    return r + one_count;
}

int (*two_adder(void))(int) { return one_add; }
