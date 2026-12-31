// src/files/sdcard.c as the Plus 2 W has it (an encrypted card's write buffer of 8 sectors, not 4),
// for test_sd_mount_plus2. This file alone: core/core1.c for that board needs the scripts' runner,
// and no structure the two share depends on the board.
#undef SOS_BOARD_PLUS2
#define SOS_BOARD_PLUS2 1
#include "files/sdcard.c"
