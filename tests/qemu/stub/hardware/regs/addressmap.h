#pragma once
#include_next "hardware/regs/addressmap.h"
#ifdef CASE                             // test_nmi.c: the handler reads a frame only where memory is
#undef SRAM_BASE
#undef SRAM_END
#define SRAM_BASE 0x30000000u           // link.ld
#define SRAM_END  0x30020000u
#endif
