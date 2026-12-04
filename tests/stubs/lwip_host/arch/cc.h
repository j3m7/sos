// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's port header for host tests that build the real lwIP (tests/test_lwip_tcp_in.c), in place
// of pico-sdk's src/rp2_common/pico_lwip/include/arch/cc.h. An lwIP assert ends the test program,
// as the SDK's ends the firmware (panic()); it names the assert first.

#ifndef SOS_TEST_LWIP_HOST_CC_H
#define SOS_TEST_LWIP_HOST_CC_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef int sys_prot_t;

#define PACK_STRUCT_BEGIN
#define PACK_STRUCT_STRUCT __attribute__((__packed__))
#define PACK_STRUCT_END
#define PACK_STRUCT_FIELD(x) x

#define LWIP_PLATFORM_ASSERT(x)                                           \
    do {                                                                  \
        printf("lwIP assert: \"%s\" at %s:%d\n", (x), __FILE__, __LINE__); \
        fflush(stdout);                                                   \
        abort();                                                          \
    } while (0)
#define LWIP_PLATFORM_DIAG(x) \
    do {                      \
        printf x;             \
    } while (0)
// config/lwipopts.h points LWIP_RAND at sos_net_rand() (src/net/netrand.h), which the test
// program defines; this is only for a build without it.
#ifndef LWIP_RAND
#define LWIP_RAND() ((uint32_t)rand())
#endif

#endif
