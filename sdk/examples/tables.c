// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Every kind of address a file can hold, for the loader: in data to strings, functions, data, .bss and
// constants; in the table of addresses to functions, data and a label. Prints "good", or "bad" and
// returns which part was wrong.

int write(int file, const void *from, unsigned bytes);

static int add(int a, int b) { return a + b; }
int sub(int a, int b) { return a - b; }
typedef int (*op_t)(int, int);

int counter = 5;
int zeroed[100];
static const int squares[8] = {0, 1, 4, 9, 16, 25, 36, 49};
const char *names[] = {"one", "two", "three"};
op_t ops[] = {add, sub};
const op_t const_ops[] = {sub, add};
int *into_bss = &zeroed[10];
int *into_data = &counter;
const int *into_constants = &squares[3];
_Alignas(64) int aligned[4] = {1, 2, 3, 4};

static int interpret(const unsigned char *p) {
    static void *const go[] = {&&increment, &&twice, &&end};
    int v = 1;
    goto *go[*p++];
increment:
    v++;
    goto *go[*p++];
twice:
    v *= 2;
    goto *go[*p++];
end:
    return v;
}

int main(int argc, char **argv) {
    static const unsigned char program[] = {0, 1, 0, 2};
    op_t f = argc > 100 ? sub : add;
    void *volatile label = &&out;
    int bad = 0;
    if (ops[0](2, 3) != 5 || ops[1](2, 3) != -1 || const_ops[0](2, 3) != -1 || f(1, 1) != 2)
        bad |= 1;
    if (names[2][1] != 'h' || names[0][0] != 'o')
        bad |= 2;
    if (into_bss != &zeroed[10] || *into_bss || *into_data != 5 || *into_constants != 9)
        bad |= 4;
    if (interpret(program) != 5)
        bad |= 8;
    if (((unsigned)aligned & 63) || aligned[3] != 4)
        bad |= 16;
    goto *label;
out:
    write(1, bad ? "bad\n" : "good\n", bad ? 4 : 5);
    return bad;
}
