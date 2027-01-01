// A small shared library for the tests of SOS's loader (../README.md).
#pragma GCC visibility push(default)
extern int one_count;
extern const char *const one_names[2];
int one_add(int v);
int one_call(int (*f)(int), int v);
#pragma GCC visibility pop
