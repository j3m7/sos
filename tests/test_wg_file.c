// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wg_file.c: the files of wg-quick and of VPN providers.

#include "test.h"

#include "net/wg_file.h"

#define K1 "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
#define K2 "ERERERERERERERERERERERERERERERERERERERERERE="
#define FACE "[Interface]\nPrivateKey = " K1 "\nAddress = 10.2.0.2/32\n"
#define PEER "[Peer]\nPublicKey = " K2 "\nEndpoint = 203.0.113.7:51821\n"

static wg_conf_t c;
static wg_file_note_t note;

static const char *parse(const char *text) {
    static char file[WG_FILE_MAX];
    memset(&c, 0, sizeof(c));
    strcpy(file, text);
    return wg_file_parse(file, strlen(file), &c, &note);
}

static bool refused(const char *text, const char *why, unsigned line) {
    static const wg_conf_t none;
    const char *err = parse(text);
    bool ok = err && strstr(err, why) && note.line == line && !memcmp(&c, &none, sizeof(c));
    if (!ok)
        printf("%s\n-> line %u: %s\n", text, note.line, err ? err : "taken");
    return ok;
}

TEST(a_providers_file) {
    CHECK(!parse("[Interface]\r\n# Key for a server\r\nPrivateKey = " K1 "\r\n"
                 "Address = 10.2.0.2/32,fd00:0::2/128\r\nDNS = 10.2.0.1, 2001:db8::1, 1.1.1.1\r\nMTU=1420\r\n\r\n"
                 "[Peer]\r\nPublicKey = " K2 "\r\nPresharedKey = " K1 "\r\n"
                 "AllowedIPs = 0.0.0.0/0, ::/0   # all\r\n"
                 "Endpoint = vpn.example.org:51821\r\nPersistentKeepalive = 15"));
    CHECK(c.imported && c.have_priv && c.have_peer && c.have_psk && !c.on);
    CHECK(c.priv[1] == 1 && c.peer_pub[0] == 0x11 && c.psk[31] == 31);
    CHECK(c.prefix == 32 && c.addr[0] == 10 && c.addr[3] == 2);
    CHECK(c.dns_count == 2 && c.dns[1][0] == 1);
    CHECK(c.allowed_count == 1 && c.allowed[0][4] == 0);
    CHECK(!strcmp(c.host, "vpn.example.org") && c.port == 51821 && c.keepalive_s == 15);
    CHECK_EQ(note.left, WG_FILE_IPV6 | WG_FILE_OTHER);
}

TEST(what_it_may_leave_out) {
    CHECK(!parse(FACE PEER));
    CHECK(!c.have_psk && !c.allowed_count && !c.dns_count && c.keepalive_s == WG_CONF_KEEPALIVE);
    CHECK_EQ(note.left, 0);
    CHECK(!parse("[interface]\nprivatekey=" K1 "\naddress=10.2.0.2\n[peer]\npublickey=" K2
                 "\nendpoint=203.0.113.7:1\npersistentkeepalive=off\n"));
    CHECK(c.prefix == 32 && c.keepalive_s == 0);
    CHECK(!parse(FACE "DNS = corp.example, 1.1.1.1, 2.2.2.2\nDNS = 3.3.3.3\nPostUp = iptables -A x = y\n" PEER));
    CHECK(c.dns_count == 2 && c.dns[1][0] == 2);
    CHECK_EQ(note.left, WG_FILE_DNS_LEFT | WG_FILE_COMMANDS);
    c.on = true;
    char again[] = FACE PEER;
    CHECK(!wg_file_parse(again, sizeof(again) - 1, &c, &note));
    CHECK(c.on);                                        // the tunnel stays on or off
}

TEST(networks) {
    CHECK(!parse(FACE PEER "AllowedIPs = 0.0.0.0/1\nAllowedIPs = 128.0.0.0/1, 10.0.0.0/8\n"));
    CHECK(c.allowed_count == 2 && c.allowed[0][4] == 0 && c.allowed[1][0] == 10);
    // The tunnel's own network is no other one.
    CHECK(!parse("[Interface]\nPrivateKey = " K1 "\nAddress = 10.99.0.2/24\n" PEER
                 "AllowedIPs = 10.99.0.0/24, 10.0.0.0/8, 10.99.0.1/32\n"));
    CHECK(c.allowed_count == 1 && c.allowed[0][0] == 10 && c.allowed[0][4] == 8 && !c.allowed[1][0]);
    CHECK(!parse("\xef\xbb\xbf[Interface]\nPrivateKey = " K1 "\nAddress = 10.99.0.2/24\n" PEER
                 "AllowedIPs = 10.99.0.0/24, 1.0.0.0/8, 2.0.0.0/8, 3.0.0.0/8, 4.0.0.0/8\n"));
    CHECK_EQ(c.allowed_count, 4);
    CHECK(refused(FACE PEER "AllowedIPs = 10.2.0.2/32 1.0.0.0/8\n", "commas", 7));
    CHECK(refused(FACE PEER "AllowedIPs = -\n", "like 10.0.0.0/8", 7));
    CHECK(refused(FACE PEER "AllowedIPs = 1.0.0.0/8, none\n", "like 10.0.0.0/8", 7));
    CHECK(refused(FACE PEER "AllowedIPs = 1.0.0.0/8,2.0.0.0/8,3.0.0.0/8,4.0.0.0/8,5.0.0.0/8\n", "4 networks", 0));
    char big[1200] = FACE PEER;
    for (int i = 0; i < 30; i++)
        strcat(big, "AllowedIPs = 11.11.11.11/32\n");
    CHECK(parse(big) && note.line > 10);
}

TEST(what_is_wrong) {
    CHECK(refused("", "no PrivateKey", 0));
    CHECK(refused(FACE, "no PublicKey", 0));
    CHECK(refused("[Interface]\nPrivateKey = " K1 "\n" PEER, "no IPv4 Address", 0));
    CHECK(refused(FACE "[Peer]\nPublicKey = " K2 "\n", "no Endpoint", 0));
    CHECK(refused("PrivateKey = " K1 "\n", "isn't a line", 1));
    CHECK(refused("[Peer]\n", "comes first", 1));
    CHECK(refused(FACE PEER PEER, "more than one peer", 7));
    CHECK(refused(FACE FACE, "only one", 4));
    CHECK(refused(FACE "PrivateKey = " K2 "\n", "twice", 4));
    CHECK(refused(FACE "Address = 10.3.0.2/32\n", "more than one IPv4", 4));
    CHECK(refused(FACE "Colour = red\n", "no such setting", 4));
    CHECK(refused(FACE PEER "MTU = 1420\n", "no such setting", 7));
    CHECK(refused(FACE "hello\n", "isn't a line", 4));
    CHECK(refused("[Interface]\nPrivateKey = short\n", "44 characters", 2));
    CHECK(refused(FACE "[Peer]\nEndpoint = [2001:db8::1]:51820\n", "IPv4", 5));
    CHECK(refused(FACE "DNS = 300.1.1.1\n", "DNS server", 4));
    char zero[] = "[Interface]\0";
    CHECK(strstr(wg_file_parse(zero, 12, &c, &note), "text file"));
}

TEST_MAIN(RUN(a_providers_file); RUN(what_it_may_leave_out); RUN(networks); RUN(what_is_wrong);)
