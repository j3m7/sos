// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The lwIP lock for src/tls/tls.c in tests/test_tls_conn.c, which checks it is held.
#pragma once

void cyw43_arch_lwip_begin(void);
void cyw43_arch_lwip_end(void);
