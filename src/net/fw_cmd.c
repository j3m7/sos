// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/fw_cmd.h"

#include <stdio.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "pico/time.h"

#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "net/fw_in.h"
#include "net/fw_live.h"
#include "net/net_change.h"

void fw_help(shell_t *sh) {
    shell_printf(sh, "fw                the filter for incoming traffic: its rules, and what it refused\n");
    shell_printf(sh, "fw test <what> from <address> [on <if>]   would it get in, and by which rule\n");
    if (shell_is_root(sh))
        shell_printf(sh, "fw allow|drop|reject|del|policy|keep|close|reset   change it (man fw)\n");
}

static void failed(shell_t *sh, const char *why) {
    net_change_failed(sh, "fw", why);
}

// Hand the rules in use to the filter.
static void use(void) {
    cyw43_arch_lwip_begin();
    fw_in_use(fw_live());
    cyw43_arch_lwip_end();
}

static bool unread;                         // closed because the saved settings can't be read

static void load(void) {
    const char *why = settings_unread(SETREC_NETWORK);
    unread = why != NULL;
    if (!fw_live_load(why ? NULL : settings_network()))
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "fw: every interface is closed: %s",
                why ? why : "the saved rules can't be used");
}

void fw_boot(void) {
    load();
    fw_in_use(fw_live());                   // without lwIP's lock: there is no network yet
}

// What the filter refused, in the log: at once, then after a minute, two, four and so on up to about an hour for
// as long as it goes on. The gaps begin at a minute again when one is over and an hour more passed without any.
// The log's history has room for some 45 lines.
#define SAY_FIRST_US    (60ull * 1000000)
#define SAY_LAST_US     (64 * SAY_FIRST_US)
#define SAY_QUIET_US    (60 * SAY_FIRST_US)
static uint64_t say_at, say_gap;

static void say_refused(uint64_t now) {
    if (now < say_at || !fw_in_any_refused())
        return;
    fw_refused_t r;
    cyw43_arch_lwip_begin();
    bool any = fw_in_refused(&r);
    cyw43_arch_lwip_end();
    if (!any)
        return;
    say_gap = !say_gap || now >= say_at + SAY_QUIET_US ? SAY_FIRST_US
              : say_gap < SAY_LAST_US ? say_gap * 2 : SAY_LAST_US;
    say_at = now + say_gap;
    char by[32], what[16], port[16] = "", many[48] = "";
    if (r.rule < 0)
        snprintf(by, sizeof(by), r.before ? "no rule let it in then" : "no rule lets it in");
    else
        snprintf(by, sizeof(by), "by rule %d%s", r.rule + 1, r.before ? " of then" : "");
    if (r.protocol == FW_TCP || r.protocol == FW_UDP)
        snprintf(port, sizeof(port), " port %u", (unsigned)r.from_port);
    if (r.protocol == FW_ICMP || *port)
        snprintf(what, sizeof(what), "%s %u", r.protocol == FW_ICMP ? "icmp" : r.protocol == FW_TCP ? "tcp" : "udp",
                 (unsigned)r.number);
    else
        snprintf(what, sizeof(what), "proto %u", (unsigned)r.protocol);
    if (r.n > 1)
        snprintf(many, sizeof(many), "%lu since the last line; the last: ", (unsigned long)r.n);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "fw: refused %s%s from %lu.%lu.%lu.%lu%s on %s, %s", many, what,
            (unsigned long)(r.from >> 24), (unsigned long)(r.from >> 16 & 255), (unsigned long)(r.from >> 8 & 255),
            (unsigned long)(r.from & 255), port, fw_interface_name(r.interface), by);
}

void fw_poll(void) {
    if (unread && !settings_unread(SETREC_NETWORK)) {       // `setup` replaced damaged settings
        load();
        use();
    }
    uint64_t now = time_us_64(), left = fw_live_left(now);
    say_refused(now);
    if (left)
        loop_due(now + left);
    if (!fw_live_over(now))
        return;
    load();                                 // nothing on trial was saved
    use();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "fw: nobody kept the change on trial: it went back");
}

void fw_forget(void) {
    unread = false;
    fw_live_forget();
    use();
}

// --- what it shows -------------------------------------------------------------------------------

static uint32_t refusals(unsigned rule) {
    cyw43_arch_lwip_begin();
    uint32_t n = fw_in_refusals(rule);
    cyw43_arch_lwip_end();
    return n;
}

static void status(shell_t *sh) {
    const fw_set_t *s = fw_live();
    const char *why = unread ? settings_unread(SETREC_NETWORK) : NULL;
    if (why)
        shell_printf(sh, "Every interface is closed: %s\n", why);
    shell_printf(sh, "interface  policy  dropped  refused  over the limit\n");
    for (unsigned i = 0; i < FW_INTERFACES; i++) {
        cyw43_arch_lwip_begin();
        fw_in_stats_t n = fw_in_stats(i);
        cyw43_arch_lwip_end();
        shell_printf(sh, "%-9s  %-6s  %7lu  %7lu  %14lu\n", fw_interface_name(i),
                     s->open[i] ? "open" : "closed", (unsigned long)n.dropped,
                     (unsigned long)n.refused, (unsigned long)n.limited);
    }
#if SOS_HAVE_FORWARD
    cyw43_arch_lwip_begin();
    uint32_t out = fw_in_passed(FW_AP), in = fw_in_passed(FW_WIFI);
    cyw43_arch_lwip_end();
    if (out || in)
        shell_printf(sh, "let through: %lu from ap to wifi, %lu from wifi to ap\n", (unsigned long)out, (unsigned long)in);
#endif
    if (!s->rules)
        shell_printf(sh, "no rules\n");
    for (unsigned i = 0; i < s->rules; i++) {
        char text[FW_RULE_TEXT];
        fw_rule_text(&s->rule[i], text);
        shell_printf(sh, "%2u  %s", i + 1, text);
        if (s->rule[i].verdict != FW_ALLOW)
            shell_printf(sh, "  (refused %lu)", (unsigned long)refusals(i));
        shell_printf(sh, "\n");
    }
    for (unsigned i = 0; i < FW_INTERFACES; i++) {
        uint32_t n = refusals(FW_NO_RULE + i);
        if (n)
            shell_printf(sh, "on %s no rule fits  (refused %lu)\n", fw_interface_name(i), (unsigned long)n);
    }
    net_change_trial(sh);
}

// --- would it get in? ----------------------------------------------------------------------------

// One packet of what a rule is about. False: it is about many kinds.
static bool packet_of(const fw_rule_t *r, const fw_set_t *s, fw_packet_t *p) {
    *p = (fw_packet_t){.interface = r->interface == FW_ANY_INTERFACE ? FW_WIFI : r->interface,
                       .from = r->from, .to = r->to, .passes = r->passes, .to_port = r->number, .ttl = 64};
    switch ((fw_what_t)r->what) {
    case FW_SSH:
    case FW_HTTP:
        p->to_port = r->what == FW_SSH ? s->ssh_port : s->http_port;
        // fall through
    case FW_TCP_PORT:
        p->protocol = FW_TCP;
        p->tcp_flags = FW_TCP_SYN;
        return true;
    case FW_DNS:
    case FW_DHCP:
        p->to_port = r->what == FW_DNS ? FW_DNS_PORT : FW_DHCP_PORT;
        // fall through
    case FW_UDP_PORT:
        p->protocol = FW_UDP;
        return true;
    case FW_ICMP_TYPE:
        p->protocol = FW_ICMP;
        p->icmp_type = (uint8_t)r->number;
        return true;
    case FW_PROTOCOL:
        p->protocol = (uint8_t)r->number;
        return p->protocol != FW_TCP && p->protocol != FW_UDP && p->protocol != FW_ICMP;
    default:
        return false;
    }
}

static void test(shell_t *sh, int argc, char **argv) {
    static const char *const say[] = {[FW_DROP] = "dropped, without an answer",
                                      [FW_REJECT] = "refused, with an answer",
                                      [FW_ALLOW] = "let in"};
    char line[128] = "allow ";
    fw_rule_t r;
    fw_packet_t p;
    const char *err = net_change_words(line + 6, sizeof(line) - 6, argc, argv, 2) ? fw_rule_parse(&r, line)
                                                                       : "say what, as in a rule";
    if (!err && r.prefix != 32)
        err = "say from which address, like 'fw test ssh from 192.168.1.9 on wifi'";
    if (!err && r.passes && !SOS_HAVE_FORWARD)
        err = "this firmware passes nothing on: it is built without SOS_FEATURE_FORWARD";
    if (!err && r.passes && r.to_prefix != 32)
        err = "say to which address, like 'fw test tcp 22 from 192.168.1.9 to 192.168.7.12 on wifi'";
    if (!err && r.passes && r.interface != FW_AP && r.interface != FW_WIFI)
        err = "only between ap and wifi does anything pass through: say 'on ap' or 'on wifi'";
    if (!err && !packet_of(&r, fw_live(), &p))
        err = "say which port, ICMP type or protocol: one at a time";
    if (err) {
        failed(sh, err);
        return;
    }
    int rule;
    fw_verdict_t v = fw_judge(fw_live(), &p, &rule);
    if (rule >= 0) {
        char text[FW_RULE_TEXT];
        fw_rule_text(&fw_live()->rule[rule], text);
        shell_printf(sh, "%s, by rule %d: %s\n", say[v], rule + 1, text);
    } else if (p.passes) {
        shell_printf(sh, v == FW_ALLOW ? "let through, as all that clients of ap begin\n"
                                       : "dropped: only answers pass from wifi to ap without a rule\n");
    } else {
        shell_printf(sh, "%s, by the policy of %s\n", say[v], fw_interface_name(p.interface));
    }
}

// --- changes -------------------------------------------------------------------------------------

static bool who(shell_t *sh, net_who_t *w) {
    return net_change_who(sh, "fw", w);
}

static const char *put(settings_network_t *net, void *arg) {
    fw_live_put(arg, net);
    return NULL;
}

static const char *save(const fw_set_t *s) {
    return settings_network_change(put, (void *)(uintptr_t)s);
}

// Over a damaged record: the network's other settings start anew.
static const char *replace(const fw_set_t *s) {
    return settings_network_replace(put, (void *)(uintptr_t)s);
}

// False: it isn't in use, and why has been said.
static bool change(shell_t *sh, const fw_set_t *s, const char *what, fw_save_fn how) {
    net_who_t w;
    if (!who(sh, &w))
        return false;
    // What couldn't be kept isn't tried either.
    const char *why = how != replace ? settings_network_may_save() : NULL;
    if (why) {
        failed(sh, why);
        return false;
    }
    fw_live_result_t r = fw_live_change(s, &w, time_us_64(), how, &why);
    if (r == FW_LIVE_BUSY) {
        net_change_busy(sh, "fw");
        return false;
    }
    if (r == FW_LIVE_NOT_SAVED) {
        failed(sh, why);
        return false;
    }
    unread = false;
    use();
    shell_log_change(sh, "fw: %s%s", what, r == FW_LIVE_TRIAL ? ", on trial" : "");
    if (r == FW_LIVE_TRIAL)
        shell_eprintf(sh, "This refuses new SSH sessions like yours. In use for %u s: log in again and type\n"
                          "'fw keep' there, or it goes back.\n", (unsigned)(NET_TRIAL_US / 1000000));
    else
        shell_eprintf(sh, "fw: %s\n", what);
    return true;
}

bool fw_change(shell_t *sh, const fw_set_t *s, const char *what, fw_save_fn how) {
    return change(sh, s, what, how);
}

// A whole number from 1 to max, or 0.
static unsigned place(const char *s, unsigned max) {
    unsigned v = 0;
    if (!*s)
        return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || (v = v * 10 + (unsigned)(*s - '0')) > max)
            return 0;
    }
    return v;
}

static void add(shell_t *sh, int argc, char **argv) {
    fw_set_t s = *fw_live();
    unsigned at = s.rules + 1u;
    if (argc > 3 && !strcmp(argv[argc - 2], "at")) {
        at = place(argv[argc - 1], s.rules + 1u);
        argc -= 2;
        if (!at) {
            failed(sh, "after 'at' comes the place of a rule, or the one after the last");
            return;
        }
    }
    char line[128], text[FW_RULE_TEXT], what[FW_RULE_TEXT + 32];
    fw_rule_t r;
    const char *err = net_change_words(line, sizeof(line), argc, argv, 1) ? fw_rule_parse(&r, line)
                                                              : "too long for a rule";
    if (err) {
        failed(sh, err);
        return;
    }
    if (r.passes && !SOS_HAVE_FORWARD) {
        failed(sh, "this firmware passes nothing on: it is built without SOS_FEATURE_FORWARD");
        return;
    }
    if (r.passes && r.interface == FW_WG) {
        failed(sh, "nothing passes from or to the tunnel: 'on ap' or 'on wifi'");
        return;
    }
    if (fw_rules_full(&s, &r)) {
        failed(sh, r.passes ? "no room: 8 rules with 'to' at most" : "no room: 16 rules at most");
        return;
    }
    at = fw_rule_put(&s, &r, at - 1) + 1;
    fw_rule_text(&r, text);
    snprintf(what, sizeof(what), "rule %u added: %s", at, text);
    change(sh, &s, what, save);
}

static void del(shell_t *sh, const char *word) {
    fw_set_t s = *fw_live();
    unsigned at = place(word, s.rules);
    if (!at) {
        failed(sh, s.rules ? "no such rule: 'fw' shows them with their numbers" : "there are no rules");
        return;
    }
    char text[FW_RULE_TEXT], what[FW_RULE_TEXT + 32];
    fw_rule_text(&s.rule[at - 1], text);
    snprintf(what, sizeof(what), "rule %u deleted: %s", at, text);
    memmove(&s.rule[at - 1], &s.rule[at], (s.rules - at) * sizeof(s.rule[0]));
    s.rules--;
    change(sh, &s, what, save);
}

static void policy(shell_t *sh, const char *interface, const char *word) {
    fw_set_t s = *fw_live();
    int i = fw_interface_number(interface);
    bool open = !strcmp(word, "open");
    if (i < 0 || (!open && strcmp(word, "closed"))) {
        failed(sh, "usage: fw policy wifi|wg|ap open|closed");
        return;
    }
    char what[32];
    s.open[i] = open;
    s.chosen[i] = true;
    snprintf(what, sizeof(what), "%s is %s", interface, word);
    change(sh, &s, what, save);
}

static void keep(shell_t *sh) {
    net_who_t w;
    if (!who(sh, &w))
        return;
    const char *err = fw_live_keep(&w, time_us_64(), save);
    if (err) {
        failed(sh, err);
        return;
    }
    shell_log_change(sh, "fw: the change on trial is kept");
    shell_eprintf(sh, "fw: kept\n");
}

// Also the way out of a damaged record: the network's settings start anew, the tunnel's too.
static void reset(shell_t *sh) {
    bool damaged = settings_record(SETREC_NETWORK, NULL) == SETREC_DAMAGED;
    fw_set_t s = fw_live_defaults();
    const char *what = "back to the defaults: no rules, wifi and wg are open, ap is closed";
    // Strangers may be behind the tunnel: what root chose for it stays (firewall.md §3.3).
    if (!damaged && !settings_unread(SETREC_NETWORK) && settings_network()->wg_allowed_count) {
        s.open[FW_WG] = fw_live()->open[FW_WG];
        s.chosen[FW_WG] = true;
        what = s.open[FW_WG] ? "no rules, wifi and wg are open, ap is closed"
                             : "no rules, wifi is open, ap is closed; wg stays closed, as it leads to other networks";
    }
    if (!change(sh, &s, what, damaged ? replace : save) || !damaged)
        return;
    shell_log_change(sh, "fw: damaged network settings replaced");
    shell_eprintf(sh, "fw: the saved network settings were damaged and start anew, the tunnel's "
                      "too ('wg setup')\n");
}

// End what the rules in use wouldn't let in any more.
static void close_refused(shell_t *sh) {
    net_who_t w;
    if (!who(sh, &w))
        return;
    if (fw_live_left(time_us_64())) {
        failed(sh, "a change is on trial: 'fw keep' it first");
        return;
    }
    if (!fw_live_lets_in(fw_live(), &w)) {
        failed(sh, "this would end your own session: do it on the console");
        return;
    }
    cyw43_arch_lwip_begin();
    unsigned n = fw_in_close();
    cyw43_arch_lwip_end();
    shell_log_change(sh, "fw: %u connections closed", n);
    shell_eprintf(sh, "fw: %u connection%s closed\n", n, n == 1 ? "" : "s");
}

static void fw_command(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : "";
    fw_poll();                              // a trial that is over is over for what follows
    if (argc == 1) {
        status(sh);
        return;
    }
    if (!strcmp(sub, "test")) {
        test(sh, argc, argv);
        return;
    }
    bool rule = !strcmp(sub, "allow") || !strcmp(sub, "drop") || !strcmp(sub, "reject");
    if (!rule && strcmp(sub, "del") && strcmp(sub, "policy") && strcmp(sub, "keep") &&
        strcmp(sub, "close") && strcmp(sub, "reset")) {
        failed(sh, "usage: fw [test | allow | drop | reject | del | policy | keep | close | reset]"
                   "  (man fw)");
        return;
    }
    if (!shell_require_root(sh))
        return;
    if (rule) {
        add(sh, argc, argv);
    } else if (argc == 3 && !strcmp(sub, "del")) {
        del(sh, argv[2]);
    } else if (argc == 4 && !strcmp(sub, "policy")) {
        policy(sh, argv[2], argv[3]);
    } else if (argc == 2 && !strcmp(sub, "keep")) {
        keep(sh);
    } else if (argc == 2 && !strcmp(sub, "close")) {
        close_refused(sh);
    } else if (argc == 2 && !strcmp(sub, "reset")) {
        reset(sh);
    } else {
        failed(sh, "usage: fw del <n> | policy wifi|wg|ap open|closed | keep | close | reset  (man fw)");
    }
}

static const shell_word_t states[] = {{"open", NULL, 0}, {"closed", NULL, 0}, {NULL, NULL, 0}};
static const shell_word_t interfaces[] = {{"wifi", states, 0}, {"wg", states, 0}, {"ap", states, 0},
                                           {NULL, NULL, 0}};
static const shell_word_t whats[] = {
    {"ssh", NULL, 0}, {"http", NULL, 0}, {"dns", NULL, 0}, {"dhcp", NULL, 0}, {"ping", NULL, 0}, {"icmp", NULL, 0}, {"tcp", NULL, 0},
    {"udp", NULL, 0}, {"proto", NULL, 0}, {"any", NULL, 0}, {NULL, NULL, 0},
};
static const shell_word_t fw_words[] = {
    {"test", whats, 0}, {"allow", whats, SHELL_ROOT}, {"drop", whats, SHELL_ROOT},
    {"reject", whats, SHELL_ROOT}, {"del", NULL, SHELL_ROOT}, {"policy", interfaces, SHELL_ROOT},
    {"keep", NULL, SHELL_ROOT}, {"close", NULL, SHELL_ROOT}, {"reset", NULL, SHELL_ROOT},
    {NULL, NULL, 0},
};
const shell_cmd_t fw_commands[] = {
    {"fw", NULL, fw_command, fw_words, 0},
    {0},
};
