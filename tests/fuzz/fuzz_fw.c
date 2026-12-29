// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw.c: packets as anyone can send them, saved rules, and rules as text. The first byte
// picks which; packets get a right checksum half of the time, some of them with options.

#include "fuzz.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "net/fw.h"

static void need(bool ok) {
    if (!ok)
        abort();
}

static void packet(uint8_t how, const uint8_t *data, size_t size) {
    static const char *const text[] = {"drop ssh from 10.0.0.0/8", "reject udp", "allow ping on wg",
                                       "reject proto 47", "drop icmp 13"};
    fw_set_t s = {.open = {how & 2, how & 4}, .ssh_port = 22, .http_port = 80};
    for (unsigned i = 0; i < 5; i++)
        need(!fw_rule_parse(&s.rule[s.rules++], text[i]));
    size_t have = size < FW_HEAD ? size : FW_HEAD;
    uint8_t *b = malloc(have ? have : 1);       // its own size, so that a read past it is seen
    need(b);
    memcpy(b, data, have);
    if ((how & 8) && have >= 20) {
        uint32_t sum = 0;
        if (!(how & 32))
            b[0] = 0x45;
        b[10] = b[11] = 0;
        for (unsigned i = 0; i < 20; i += 2)
            sum += (uint32_t)(b[i] << 8 | b[i + 1]);
        while (sum >> 16)
            sum = (sum & 0xffff) + (sum >> 16);
        b[10] = (uint8_t)(~sum >> 8);
        b[11] = (uint8_t)~sum;
    }
    fw_packet_t p;
    if (fw_read(&p, how >> 7, b, have, size)) {
        need(p.len >= 20 && p.len <= size && b[0] == 0x45);
        fw_limit_t l = {0};
        int rule, judged;
        fw_verdict_t v = fw_judge(&s, &p, &judged);
        need(judged >= -1 && judged < s.rules);
        need(fw_decide(&s, &l, &p, FW_ANSWERS, true, 0, &rule) == FW_TAKE);
        fw_action_t a = fw_decide(&s, &l, &p, FW_NO_SOCKET, how & 16, 0, &rule);
        need(rule == judged);
        need(v == FW_ALLOW ? a == FW_TAKE : a != FW_TAKE);
        need(v != FW_DROP || a == FW_SILENT);
        need((how & 16) || a == FW_TAKE || a == FW_SILENT);
    }
    free(b);
}

static void same(const fw_rule_t *a, const fw_rule_t *b) {
    uint8_t x[FW_RULE_LEN], y[FW_RULE_LEN];
    fw_rule_save(a, x);
    fw_rule_save(b, y);
    need(!memcmp(x, y, sizeof(x)) && a->passes == b->passes && a->to == b->to && a->to_prefix == b->to_prefix);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t how = fuzz_byte(&data, &size);
    if (how & 1) {
        packet(how, data, size);
        return 0;
    }
    if (how & 2) {
        fw_set_t s;
        if (!fw_rules_load(&s, data, size))
            return 0;
        for (unsigned i = 0; i < s.rules; i++) {
            char text[FW_RULE_TEXT];
            uint8_t out[FW_RULE_LEN];
            fw_rule_t r;
            fw_rule_save(&s.rule[i], out);
            need(!memcmp(out, data + i * FW_RULE_LEN, FW_RULE_LEN));
            fw_rule_text(&s.rule[i], text);
            need(!fw_rule_parse(&r, text));     // what is shown can be typed
            same(&r, &s.rule[i]);
        }
        return 0;
    }
    char *text = malloc(size + 1);
    need(text);
    memcpy(text, data, size);
    text[size] = '\0';
    fw_rule_t r, again;
    if (!fw_rule_parse(&r, text)) {
        char shown[FW_RULE_TEXT];
        uint8_t out[FW_RULE_LEN];
        fw_set_t s;
        fw_rule_text(&r, shown);
        need(!fw_rule_parse(&again, shown));
        same(&r, &again);
        fw_rule_save(&r, out);
        need(fw_rules_load(&s, out, sizeof(out)));  // what can be typed can be saved
        if (r.passes) {
            uint8_t pass[FW_PASS_LEN];
            fw_pass_save(&r, pass);
            s.rules = 0;
            need(fw_pass_load(&s, pass, sizeof(pass)));
            same(&r, &s.rule[0]);
        }
    }
    free(text);
    return 0;
}
