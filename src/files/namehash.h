// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A 32-bit FNV-1a hash of an up-cased exFAT name, shared by the directory tables (#1008,
// files/dirtable.h, which fold it to their 16-bit key) and sd check's repeated-name check (#999).
// Not exFAT's own NameHash (XDIR_NameHash), which spreads numbered names poorly
// (docs/design/dir-table.md §6).
//
// The caller up-cases each UTF-16 unit (FatFs's ff_wtoupper(), or sd check's up-case) and stops
// at the name's first 0 unit; each unit is hashed low byte first, then high byte. Pure C.

#ifndef SOS_NAMEHASH_H
#define SOS_NAMEHASH_H

#include <stddef.h>
#include <stdint.h>

#define NAMEHASH_INIT 2166136261u                   // FNV-1a's 32-bit offset basis

uint32_t namehash_step(uint32_t h, uint16_t upcased_unit);
uint32_t namehash(const uint16_t *upcased, size_t n);   // namehash_step() over n units

#endif
