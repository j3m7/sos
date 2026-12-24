// Host stand-in for pico/time.h (the test owns the boot timer): tests/test_clock_sync.c.
#pragma once
#include <stdint.h>
uint64_t time_us_64(void);
void busy_wait_us(uint64_t us);
