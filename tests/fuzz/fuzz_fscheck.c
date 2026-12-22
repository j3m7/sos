// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd check`'s parser (src/files/fscheck.c) over a damaged volume. The input is fuzz_ext4.c's:
//   [image: u8]       bit 1: the image cut in the middle of a workload (checked with `force`)
//   then patches (ext4_bases.h)
// always over a 4 KB image, the only block size the check takes. What counts is that nothing is
// read out of bounds and that the check ends; what it finds is test_fscheck.c's subject.

#include "ext4_bases.h"
#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    setup();
    bool cut = (fuzz_byte(&data, &size) & 2) != 0;
    const base_t *b = &bases[1];
    patch(b, cut, data, size);
    ramdisk_t rd;
    ramdisk_wrap(&rd, work, b->bytes);
    char out[2048];
    ramdisk_check(&rd, cut, out, sizeof out);
    return 0;
}
