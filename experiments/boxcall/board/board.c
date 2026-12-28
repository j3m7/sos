// EXPERIMENT: the tests on the chip, from RAM, then the time a boxed call takes. A restart brings SOS back.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/exception.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"

#include "boxcall.h"
#include "core/mpu.h"
#include "httpd/http_req.h"
#include "test.h"

#define REG(a) (*(volatile uint32_t *)(a))
extern char __etext[];
void times(void);

void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}
void boxcall_fatal(const char *what, uint32_t exc, uint32_t cfsr) {
    watchdog_hw->scratch[0] = 0xb0c5fa11;
    watchdog_hw->scratch[1] = (uint32_t)(uintptr_t)what;
    watchdog_hw->scratch[2] = exc;
    watchdog_hw->scratch[3] = cfsr;
    watchdog_reboot(0, 0, 0);
    for (;;)
        ;
}
core1_span_t plat_code(void) {
    return (core1_span_t){0x20000000u, ((uint32_t)(uintptr_t)__etext + 31u) & ~31u};
}

int main(void) {
    stdio_init_all();
    watchdog_enable(8000, true);        // whatever happens, SOS comes back
    for (int i = 0; i < 80 && !stdio_usb_connected(); i++) {
        watchdog_update();
        sleep_ms(100);
    }
    sleep_ms(300);
    exception_set_exclusive_handler(SYSTICK_EXCEPTION, systick_c);
    REG(0xe000e014) = clock_get_hz(clk_sys) / 1000000 * TICK_US - 1;
    REG(0xe000e018) = 0;
    REG(0xe000e010) = 7;
    printf("chip %08lx, clock %lu MHz, code to %p\n", (unsigned long)REG(0x40000000), clock_get_hz(clk_sys) / 1000000, __etext);
    int bad = 0;
    for (int i = 0; i < 20; i++) {
        watchdog_update();
        extern int quiet;
        quiet = i > 0;
        bad += tests();
    }
    printf("20 rounds, %d failures\n", bad);
    watchdog_update();
    times();
    printf("END\n");
    stdio_flush();
    sleep_ms(500);
    watchdog_reboot(0, 0, 0);
    for (;;)
        ;
}
