// Host stand-ins for the Pico SDK names that src/files/sdcard.c,
// src/files/card_job.c, src/core/core1.c, src/fs/ext4_card.c and the SD library (lib/sdcard:
// its headers AND, here, its driver code) use. One header; each SDK header name in this
// directory includes it. 
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef unsigned int uint;
typedef uint64_t absolute_time_t;

// The simulated clock (test_sd_mount.c): it moves only when a byte is clocked on the SPI bus
// or when something sleeps.
uint64_t time_us_64(void);
void host_sleep_us(uint64_t us);
static inline absolute_time_t get_absolute_time(void) { return time_us_64(); }
static inline uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000); }
static inline uint64_t to_us_since_boot(absolute_time_t t) { return t; }
static inline void sleep_ms(uint32_t ms) { host_sleep_us((uint64_t)ms * 1000); }
static inline void sleep_us(uint64_t us) { host_sleep_us(us); }
static inline void busy_wait_us(uint64_t us) { host_sleep_us(us); }
#define __COMPILER_BARRIER() ((void)0)

// The core the test says it is on.
extern unsigned host_core;
static inline uint get_core_num(void) { return host_core; }
static inline uint32_t __get_current_exception(void) { return 0; }

// hardware/sync.h
static inline void __dmb(void) {}
static inline void __sev(void) {}
static inline void __wfe(void) {}
static inline void tight_loop_contents(void) {}
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t f) { (void)f; }
static inline void __compiler_memory_barrier(void) {}

// pico/mutex.h (one thread here: a lock is a flag)
typedef struct { int held; } mutex_t;
#define auto_init_mutex(name) static mutex_t name
static inline void mutex_init(mutex_t *m) { m->held = 0; }
static inline bool mutex_is_initialized(mutex_t *m) { (void)m; return true; }
static inline void mutex_enter_blocking(mutex_t *m) { m->held = 1; }
static inline void mutex_exit(mutex_t *m) { m->held = 0; }
static inline bool mutex_try_enter(mutex_t *m, uint32_t *owner) {
    if (owner)
        *owner = 0;
    return !m->held;
}

// hardware/gpio.h: the chip select and card detect pins are the test's.
enum gpio_drive_strength { GPIO_DRIVE_STRENGTH_2MA, GPIO_DRIVE_STRENGTH_4MA,
                           GPIO_DRIVE_STRENGTH_8MA, GPIO_DRIVE_STRENGTH_12MA };
typedef int gpio_function_t;
enum { GPIO_IN = 0, GPIO_OUT = 1 };
bool gpio_get(uint gpio);
void gpio_put(uint gpio, bool value);
static inline void gpio_init(uint gpio) { (void)gpio; }
static inline void gpio_deinit(uint gpio) { (void)gpio; }
static inline void gpio_set_dir(uint gpio, bool out) { (void)gpio; (void)out; }
static inline void gpio_pull_up(uint gpio) { (void)gpio; }
static inline void gpio_pull_down(uint gpio) { (void)gpio; }
static inline void gpio_set_drive_strength(uint gpio, enum gpio_drive_strength d) { (void)gpio; (void)d; }
gpio_function_t gpio_get_function(uint gpio);
bool gpio_is_pulled_up(uint gpio);
bool gpio_is_pulled_down(uint gpio);
void gpio_set_pulls(uint gpio, bool up, bool down);
void gpio_set_function(uint gpio, gpio_function_t fn);

// hardware/dma.h, hardware/irq.h
typedef struct { uint32_t ctrl; } dma_channel_config;
typedef void (*irq_handler_t)(void);

// hardware/spi.h: every byte goes to the card in test_sd_mount.c and takes its time on the
// bus at the baud rate set.
typedef struct { int n; } spi_inst_t;
extern spi_inst_t host_spi0;
#define spi0 (&host_spi0)
uint spi_get_baudrate(const spi_inst_t *spi);
uint spi_set_baudrate(spi_inst_t *spi, uint baudrate);
static inline bool spi_is_writable(const spi_inst_t *spi) { (void)spi; return true; }
int spi_write_read_blocking(spi_inst_t *spi, const uint8_t *src, uint8_t *dst, size_t len);
int spi_write_blocking(spi_inst_t *spi, const uint8_t *src, size_t len);
int spi_read_blocking(spi_inst_t *spi, uint8_t repeated_tx_data, uint8_t *dst, size_t len);

// hardware/clocks.h
enum { clk_peri = 6 };
static inline uint32_t clock_get_hz(int clk) { (void)clk; return 150000000u; }

// pico/rand.h (src/fs/ext4_card.c's random_fill(): a format's, not on this path)
uint32_t get_rand_32(void);
uint64_t get_rand_64(void);

// pico/flash.h, pico/multicore.h: the test's.
bool flash_safe_execute_core_init(void);
void multicore_reset_core1(void);
void multicore_launch_core1_with_stack(void (*entry)(void), uint32_t *stack_bottom,
                                       size_t stack_size_bytes);
bool multicore_lockout_ready(void);
