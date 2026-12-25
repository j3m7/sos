// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/httpd/httpd_host.c: the names the web server answers to.

#include <stddef.h>

#include "httpd/httpd_host.h"
#include "test.h"

TEST(answered) {
    static const char *const ok[] = {
        "", "sos", "SOS", "sos:80", "sos:", "sos.", "sos.:80", "sos.local", "Sos.Local:8080",
        "sos.local.", "192.168.1.20", "192.168.1.20:80", "10.0.0.1", "255.255.255.255",
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(*ok); i++) {
        if (!httpd_host_ok(ok[i], "sos", &httpd_conf_defaults))
            fprintf(stderr, "refused: %s\n", ok[i]);
        CHECK(httpd_host_ok(ok[i], "sos", &httpd_conf_defaults));
    }
}

TEST(refused) {
    static const char *const bad[] = {
        "evil.example", "sos.evil.example", "sos.local.evil.example", "evil-sos", "so", "soss",
        "sos.lan", "sos..", "sos.local..", ".local", ".", ":80", "sos:80x", "sos:80:80",
        "sos@evil.example", "sos/", "sos evil.example", "sos,evil.example",
        "1.2.3", "1.2.3.4.5", "1.2.3.256", "1.2.3.4x", "1.2.3.", "1..3.4", "0001.2.3.4", "1",
        "0x7f.0.0.1", "192.168.1.20.evil.example", "[::1]", "192.168.1.20.",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        if (httpd_host_ok(bad[i], "sos", &httpd_conf_defaults))
            fprintf(stderr, "answered: %s\n", bad[i]);
        CHECK(!httpd_host_ok(bad[i], "sos", &httpd_conf_defaults));
    }
    CHECK(!httpd_host_ok(".local", "", &httpd_conf_defaults));
    CHECK(!httpd_host_ok(".", "", &httpd_conf_defaults));
}

TEST(names_of_the_rules_file) {
    static httpd_conf_t c;
    unsigned line;
    static const char rules[] = "host sos.lan\nhost Board.home.arpa.\n";
    CHECK(!httpd_conf_parse(rules, sizeof(rules) - 1, &c, &line));
    static const char *const ok[] = {"sos.lan", "SOS.LAN:80", "sos.lan.", "board.home.arpa", "sos",
                                     "sos.local", "10.0.0.1", ""};
    static const char *const bad[] = {"lan", "x.sos.lan", "sos.lan.evil.example", "home.arpa",
                                      "sos.lan..", "evil.example"};
    for (size_t i = 0; i < sizeof(ok) / sizeof(*ok); i++)
        CHECK(httpd_host_ok(ok[i], "sos", &c));
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        CHECK(!httpd_host_ok(bad[i], "sos", &c));
    CHECK(httpd_host_ok("sos.lan", "", &c));
}

TEST_MAIN(
    RUN(answered);
    RUN(refused);
    RUN(names_of_the_rules_file);
)
