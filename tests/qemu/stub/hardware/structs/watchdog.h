#pragma once
#include "pico.h"
typedef struct { volatile uint32_t ctrl, scratch[8]; } fake_watchdog_t;
extern fake_watchdog_t fake_watchdog;
#define watchdog_hw (&fake_watchdog)
#define WATCHDOG_CTRL_ENABLE_BITS  0x40000000u
#define WATCHDOG_CTRL_TRIGGER_BITS 0x80000000u
#define WATCHDOG_CTRL_PAUSE_DBG1_BITS 0x04000000u
#define WATCHDOG_CTRL_PAUSE_DBG0_BITS 0x02000000u
#define WATCHDOG_CTRL_PAUSE_JTAG_BITS 0x01000000u
