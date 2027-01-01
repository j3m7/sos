// A program with both. It ends with 0, or the number of what was wrong.
#include "../../../../sdk/start/sos.h"
#include "one.h"
#include "two.h"

static int mine = 3;
static int own(int v) { return mine += v; }

int main(int argc, char **argv) {
    (void)argc, (void)argv;
    int a = two_twice(2);               // one_count is 7
    if (a != 14 || one_count != 7)
        return 1;
    int b = one_call(own, 4);           // it calls back: 7, and the 2 that were added
    if (b != 9 || mine != 7)
        return 2;
    if (two_adder() != one_add || one_names[1][4] != 'f')
        return 3;
    write(1, "both libraries work\n", 20);
    return 0;
}
