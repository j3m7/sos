// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For the certificate suites (test_certbundle, test_certchain, test_certstore): RUN() again, with
// a check after each test that it gave back what it took (#1120). The certificate code's own
// blocks are HEAP_CERTS, so that tag is back at 0; DecodedCert and the keys stay HEAP_NET, so
// that tag is back where the test found it. Include after test.h.

#ifndef SOS_TESTS_CERT_TAGS_H
#define SOS_TESTS_CERT_TAGS_H

#include "core/heaptag.h"

#undef RUN
#define RUN(name) do {                                                                      \
        if (test_selected(#name)) {                                                         \
            size_t net_before_ = heap_tag_used(HEAP_NET);                                   \
            test_current = #name;                                                           \
            name();                                                                         \
            CHECK_EQ(heap_tag_used(HEAP_CERTS), 0);                                         \
            CHECK_EQ(heap_tag_used(HEAP_NET), net_before_);                                 \
        }                                                                                   \
    } while (0)

#endif
