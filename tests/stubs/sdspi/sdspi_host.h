// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The few SDK names lib/sdcard's sd_card_spi.c and sd_spi.c use, for tests/test_sd_recover.c: it
// compiles the two files whole and gives them a card at the other end of the SPI's bytes. The
// pico/ and hardware/ headers beside this one only include it.

#ifndef SOS_STUB_SDSPI_HOST_H
#define SOS_STUB_SDSPI_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct { int unused; } spi_inst_t;
typedef struct { bool held; } mutex_t;
typedef struct { uint32_t ctrl; } dma_channel_config;
enum gpio_drive_strength { GPIO_DRIVE_STRENGTH_2MA };
enum { GPIO_IN = 0, GPIO_OUT = 1 };

#define __COMPILER_BARRIER() ((void)0)
#define tight_loop_contents() ((void)0)

uint64_t time_us_64(void);
void gpio_put(uint pin, bool v);
bool gpio_get(uint pin);
uint spi_set_baudrate(spi_inst_t *spi, uint hz);
int spi_write_blocking(spi_inst_t *spi, const uint8_t *src, size_t len);
int spi_read_blocking(spi_inst_t *spi, uint8_t repeated, uint8_t *dst, size_t len);
int spi_write_read_blocking(spi_inst_t *spi, const uint8_t *src, uint8_t *dst, size_t len);

static inline bool spi_is_writable(spi_inst_t *spi) { (void)spi; return true; }
static inline void gpio_init(uint pin) { (void)pin; }
static inline void gpio_deinit(uint pin) { (void)pin; }
static inline void gpio_set_dir(uint pin, bool out) { (void)pin; (void)out; }
static inline void gpio_set_drive_strength(uint pin, enum gpio_drive_strength s) {
    (void)pin;
    (void)s;
}
static inline void mutex_init(mutex_t *m) { m->held = false; }
static inline bool mutex_is_initialized(mutex_t *m) { (void)m; return true; }
static inline void mutex_enter_blocking(mutex_t *m) { m->held = true; }
static inline void mutex_exit(mutex_t *m) { m->held = false; }
static inline bool mutex_enter_timeout_ms(mutex_t *m, uint32_t ms) {
    (void)ms;
    m->held = true;
    return true;
}
static inline uint64_t to_us_since_boot(uint64_t t) { return t; }
static inline uint64_t get_absolute_time(void) { return time_us_64(); }
static inline void sleep_ms(uint32_t ms) { (void)ms; }

#endif
