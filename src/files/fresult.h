// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOS's own results beside FatFs's FRESULT (#674), for code that keeps a FatFs result and words
// it later (files_error(), mail's fr_text()). FatFs's own values are 0 to 19.
//
// FatFs's f_write() returns FR_OK with fewer bytes written when the card is full; SOS used to turn
// that into FR_DENIED, which FatFs also gives for a read-only entry, a directory that isn't empty
// and a directory that can't take another entry, so the message had to name every cause.
// FILES_FULL says it: the card is full. Header only: FatFs-only modules (mail, stage.c) use it
// without the file commands.

#ifndef SOS_FILES_FRESULT_H
#define SOS_FILES_FRESULT_H

#include "ff.h"

#define FILES_FULL ((FRESULT)120)   // a write came up short: the card is full

#endif
