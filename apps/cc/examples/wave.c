// wave: a fading wave, drawn with sine and exponential function, and a small table of roots and logarithms.
#include <math.h>
#include <stdio.h>

int main(void) {
    for (int i = 0; i <= 24; i++) {
        double t = i * M_PI / 6;
        int at = 30 + (int)lround(28 * exp(-t / 6) * sin(t));
        printf("%6.2f |%*s\n", t, at, "*");
    }
    printf("\n     x     sqrt       log     2^x\n");
    for (int x = 1; x <= 10; x++)
        printf("%6d %8.4f %9.5f %7g\n", x, sqrt(x), log(x), pow(2, x));
    return 0;
}
