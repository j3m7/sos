// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Doubles in software (the compiler's library), and floats by the processor.

int write(int file, const void *from, unsigned bytes);

int main(int argc, char **argv) {
    volatile double half = 0.5;
    volatile float third = 1.0f / 3.0f;
    int good = half + 0.25 == 0.75 && (int)(half * 10.0) == 5 && third * 3.0f > 0.99f;
    write(1, good ? "good\n" : "bad\n", good ? 5 : 4);
    return !good;
}
