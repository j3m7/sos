// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for what src/time/nts.c uses of wolfSSL's ssl.h: the TLS exporter, which
// tests/test_nts_sync.c defines (deterministic keys from the fake TLS connection).
#pragma once

#include <stddef.h>

typedef struct WOLFSSL WOLFSSL;
#define WOLFSSL_SUCCESS 1

int wolfSSL_export_keying_material(WOLFSSL *ssl, unsigned char *out, size_t outLen,
                                   const char *label, size_t labelLen,
                                   const unsigned char *context, size_t contextLen,
                                   int use_context);
