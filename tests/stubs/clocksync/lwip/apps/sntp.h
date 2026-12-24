// Host stand-in for lwip/apps/sntp.h (never started here): tests/test_clock_sync.c.
#pragma once
#define SNTP_OPMODE_POLL 0
static inline int sntp_enabled(void) { return 0; }
static inline void sntp_setoperatingmode(int m) { (void)m; }
static inline void sntp_setservername(int i, const char *s) { (void)i; (void)s; }
static inline void sntp_init(void) {}
static inline void sntp_stop(void) {}
void sos_sntp_set_time(unsigned int sec, unsigned int us);
void sos_sntp_get_time(unsigned int *sec, unsigned int *us);
