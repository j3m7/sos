// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The registers of a core's memory protection unit. Each core has its own, and these act on the one
// that calls them. Privileged code keeps the default map wherever the table has no region.

#ifndef SOS_MPU_H
#define SOS_MPU_H

#include <stdbool.h>
#include <stdint.h>

#include "core/core1_regions.h"

void mpu_load(const core1_regions_t *t);        // this table in place of any other, and on
bool mpu_holds(const core1_regions_t *t);       // on, with this table and nothing else?

// Off for a moment, with interrupts off; then as it was.
typedef struct {
    uint32_t irqs, ctrl;
} mpu_open_t;
mpu_open_t mpu_open(void);
void mpu_close(mpu_open_t was);

#endif
