// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Names the RP2350 revision from the chip's revision field and the boot ROM version. See
// chipinfo.h.

#include "core/chipinfo.h"

#include <stdio.h>

const char *chipinfo_revision_name(unsigned chip_revision, unsigned rom_version) {
    if (chip_revision == 2 && rom_version == 2)
        return "A2";
    if (chip_revision == 3 && rom_version == 3)
        return "A3";
    if (chip_revision == 3 && rom_version == 4)
        return "A4";
    return NULL;
}

const char *chipinfo_package_name(unsigned package_sel) {
    return package_sel & 1 ? "QFN60" : "QFN80";
}

void chipinfo_format(char *out, size_t out_size, unsigned chip_revision, unsigned rom_version,
                     unsigned package_sel) {
    const char *name = chipinfo_revision_name(chip_revision, rom_version);
    const char *package = chipinfo_package_name(package_sel);
    if (name)
        snprintf(out, out_size, "RP2350 %s (revision %u, ROM %u), %s", name, chip_revision,
                 rom_version, package);
    else
        snprintf(out, out_size, "RP2350, unknown revision (revision %u, ROM %u), %s",
                 chip_revision, rom_version, package);
}
