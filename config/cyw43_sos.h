// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The CYW43 driver's port configuration for SOS, named by CYW43_CONFIG_FILE (CMakeLists.txt) so
// that the driver includes it in place of the SDK's cyw43_configport.h. It includes that file
// unchanged, then takes the driver's two reporting hooks (docs/design/health.md §9.9):
//
//   CYW43_FAIL_FAST_CHECK(res)  every error return, at its origin: counted by wifistat_fail()
//   CYW43_WARN(...)             every warning: counted by function and logged, never printed
//   CYW43_PRINTF(...)           everything else the driver says (CYW43_DEBUG, CYW43_INFO and
//                               direct calls such as a failed backplane write): logged at debug
//                               level, rate-limited, never printed. printf() reached the serial
//                               port while the console was locked, in its slice of each pass
//                               (#543, audit F184).
//
// Both go to src/net/wifistat.c. The driver leaves both macros to the port (cyw43_config.h
// defines them only if undefined); CMakeLists.txt checks that at configure time.

#ifndef SOS_CYW43_SOS_H
#define SOS_CYW43_SOS_H

#include <cyw43_configport.h>

#define SOS_CYW43_HOOKS 1               // wifistat.c refuses to build without this file

// Returns res unchanged; counts it (timeout, I/O or other) and keeps the function it came from.
int wifistat_fail(int res, const char *func);
// Counts the warning by the function it comes from, and logs it at most once per site every 10 s.
void wifistat_warn(const char *func, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

// Logs the driver's other output at debug level, at most a line a second (the rest counted).
void wifistat_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// The driver makes its interface lwIP's default one. Routes are SOS's (src/net/route_out.h), so there
// is none: whatever got past them would have nowhere to go.
// The board's own network gets its address, and no gateway, before it is on the air (src/net/wifi_ap.c).
#if SOS_HAVE_AP
struct netif;
void sos_cyw43_ap_added(struct netif *n);
void sos_cyw43_ap_removed(void);
#define CYW43_CB_TCPIP_INIT_EXTRA(self, itf)                        \
    do {                                                            \
        netif_set_default(NULL);                                    \
        if ((itf) == CYW43_ITF_AP)                                  \
            sos_cyw43_ap_added(&(self)->netif[CYW43_ITF_AP]);       \
    } while (0)
#define CYW43_CB_TCPIP_DEINIT_EXTRA(self, itf)                      \
    do {                                                            \
        if ((itf) == CYW43_ITF_AP)                                  \
            sos_cyw43_ap_removed();                                 \
    } while (0)
#else
#define CYW43_CB_TCPIP_INIT_EXTRA(self, itf) netif_set_default(NULL)
#endif

#define CYW43_FAIL_FAST_CHECK(res) wifistat_fail((res), __func__)
#define CYW43_PRINTF(...) wifistat_print(__VA_ARGS__)
#define CYW43_WARN(...) wifistat_warn(__func__, __LINE__, __VA_ARGS__)

#endif
