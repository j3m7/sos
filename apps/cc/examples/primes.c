// primes [n]: the prime numbers up to n (100), by the sieve of Eratosthenes, and how long that took.
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 100, count = 0, last = 0;
    if (n < 2 || n > 1000000) {
        fprintf(stderr, "usage: primes [2 to 1000000]\n");
        return 1;
    }
    char *no = calloc((size_t)n + 1, 1);
    if (!no) {
        fprintf(stderr, "primes: out of memory\n");
        return 1;
    }
    struct timeval a, b;
    gettimeofday(&a, NULL);
    for (int i = 2; i <= n; i++) {
        if (no[i])
            continue;
        count++;
        last = i;
        for (long long k = (long long)i * i; k <= n; k += i)
            no[k] = 1;
    }
    gettimeofday(&b, NULL);
    if (n <= 1000) {
        for (int i = 2; i <= n; i++)
            if (!no[i])
                printf("%d ", i);
        printf("\n");
    }
    printf("%d primes up to %d, the last is %d, in %ld ms\n", count, n, last,
           (long)(b.tv_sec - a.tv_sec) * 1000 + (long)(b.tv_usec - a.tv_usec) / 1000);
    free(no);
    return 0;
}
