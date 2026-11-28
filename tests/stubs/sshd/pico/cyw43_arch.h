// Host stand-in for the Pico SDK's cyw43_arch.h: src/ssh/sshd.c uses only time_us_64() through
// it. For tests/fuzz/fuzz_sshd_auth.c only.
#pragma once

#include <stdint.h>

uint64_t time_us_64(void);
