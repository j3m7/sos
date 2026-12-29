#pragma once
#include "pico.h"
typedef struct { volatile uint32_t scratch[8]; } fake_watchdog_t;
extern fake_watchdog_t fake_watchdog;
#define watchdog_hw (&fake_watchdog)
