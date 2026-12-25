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
#include "ssh/sshd.h"

void fw_help(shell_t *sh) {
    shell_printf(sh, "fw                the filter for incoming traffic: its rules, and what it refused\n");
    shell_printf(sh, "fw test <what> from <address> [on <if>]   would it get in, and by which rule\n");
    if (shell_is_root(sh))
        shell_printf(sh, "fw allow|drop|reject|del|policy|keep|close|reset   change it (man fw)\n");
}

static void failed(shell_t *sh, const char *why) {
    shell_eprintf(sh, "fw: %s\n", why);
    shell_job_failed(sh);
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

void fw_poll(void) {
    if (unread && !settings_unread(SETREC_NETWORK)) {       // `setup` replaced damaged settings
        load();
        use();
    }
    uint64_t now = time_us_64(), left = fw_live_left(now);
    if (left)
        loop_due(now + left);
    if (!fw_live_poll(now))
        return;
    use();
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "fw: nobody kept the change on trial: it went back");
}

void fw_forget(void) {
    unread = false;
    fw_live_forget();
    use();
}

// --- what it shows -------------------------------------------------------------------------------

static void on_trial(shell_t *sh) {
    uint64_t left = fw_live_left(time_us_64());
    if (left)
        shell_printf(sh, "On trial: the last change goes back in %u s, unless 'fw keep' is typed in a new "
                         "session\nor on the console.\n", (unsigned)((left + 999999) / 1000000));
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
    if (!s->rules)
        shell_printf(sh, "no rules\n");
    for (unsigned i = 0; i < s->rules; i++) {
        char text[FW_RULE_TEXT];
        fw_rule_text(&s->rule[i], text);
        shell_printf(sh, "%2u  %s\n", i + 1, text);
    }
    on_trial(sh);
}

// --- would it get in? ----------------------------------------------------------------------------

// The words from argv[from] on, as one line. False: too long.
static bool join(char *out, size_t cap, int argc, char **argv, int from) {
    size_t n = 0;
    for (int i = from; i < argc; i++) {
        int k = snprintf(out + n, cap - n, "%s%s", i > from ? " " : "", argv[i]);
        if (k < 0 || (size_t)k >= cap - n)
            return false;
        n += (size_t)k;
    }
    return n;
}

// One packet of what a rule is about. False: it is about many kinds.
static bool packet_of(const fw_rule_t *r, const fw_set_t *s, fw_packet_t *p) {
    *p = (fw_packet_t){.interface = r->interface == FW_ANY_INTERFACE ? FW_WIFI : r->interface,
                       .from = r->from, .to_port = r->number};
    switch ((fw_what_t)r->what) {
    case FW_SSH:
    case FW_HTTP:
        p->to_port = r->what == FW_SSH ? s->ssh_port : s->http_port;
        // fall through
    case FW_TCP_PORT:
        p->protocol = FW_TCP;
        p->tcp_flags = FW_TCP_SYN;
        return true;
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
    const char *err = join(line + 6, sizeof(line) - 6, argc, argv, 2) ? fw_rule_parse(&r, line)
                                                                       : "say what, as in a rule";
    if (!err && r.prefix != 32)
        err = "say from which address, like 'fw test ssh from 192.168.1.9 on wifi'";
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
    } else {
        shell_printf(sh, "%s, by the policy of %s\n", say[v], fw_interface_name(p.interface));
    }
}

// --- changes -------------------------------------------------------------------------------------

// Who is asking. False after saying why not: a change needs somebody who can be locked out, or
// can't be, and who is there: a script or `watch` would do it again each time it went back.
static bool who(shell_t *sh, fw_who_t *w) {
    *w = (fw_who_t){.console = shell_is_console(sh)};
    if (shell_output_piped(sh)) {
        failed(sh, "type a change at the prompt: not in a script, a pipe or 'watch'");
        return false;
    }
    if (w->console)
        return true;
    uint32_t at;
    if (sshd_client(sh, &w->from, &at, &w->since_us)) {
        cyw43_arch_lwip_begin();
        w->interface = (uint8_t)fw_in_interface(at);
        cyw43_arch_lwip_end();
        if (w->interface < FW_INTERFACES)
            return true;
    }
    failed(sh, "only from an SSH session or on the console");
    return false;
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
    fw_who_t w;
    if (!who(sh, &w))
        return false;
    // What couldn't be kept isn't tried either.
    const char *why = how == save ? settings_network_may_save() : NULL;
    if (why) {
        failed(sh, why);
        return false;
    }
    fw_live_result_t r = fw_live_change(s, &w, time_us_64(), how, &why);
    if (r == FW_LIVE_BUSY) {
        failed(sh, "the last change is still on trial: 'fw keep' it first, or wait");
        on_trial(sh);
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
                          "'fw keep' there, or it goes back.\n", (unsigned)(FW_TRIAL_US / 1000000));
    else
        shell_eprintf(sh, "fw: %s\n", what);
    return true;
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
    if (s.rules == FW_RULES) {
        failed(sh, "no room: 16 rules at most");
        return;
    }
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
    const char *err = join(line, sizeof(line), argc, argv, 1) ? fw_rule_parse(&r, line)
                                                              : "too long for a rule";
    if (err) {
        failed(sh, err);
        return;
    }
    memmove(&s.rule[at], &s.rule[at - 1], (s.rules + 1u - at) * sizeof(r));
    s.rule[at - 1] = r;
    s.rules++;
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
        failed(sh, "usage: fw policy wifi|wg open|closed");
        return;
    }
    char what[32];
    s.open[i] = open;
    snprintf(what, sizeof(what), "%s is %s", interface, word);
    change(sh, &s, what, save);
}

static void keep(shell_t *sh) {
    fw_who_t w;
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
    if (!change(sh, &s, "back to the defaults: no rules, all open", damaged ? replace : save) ||
        !damaged)
        return;
    shell_log_change(sh, "fw: damaged network settings replaced");
    shell_eprintf(sh, "fw: the saved network settings were damaged and start anew, the tunnel's "
                      "too ('wg setup')\n");
}

// End what the rules in use wouldn't let in any more.
static void close_refused(shell_t *sh) {
    fw_who_t w;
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
        failed(sh, "usage: fw del <n> | policy wifi|wg open|closed | keep | close | reset  (man fw)");
    }
}

static const shell_word_t states[] = {{"open", NULL, 0}, {"closed", NULL, 0}, {NULL, NULL, 0}};
static const shell_word_t interfaces[] = {{"wifi", states, 0}, {"wg", states, 0}, {NULL, NULL, 0}};
static const shell_word_t whats[] = {
    {"ssh", NULL, 0}, {"http", NULL, 0}, {"ping", NULL, 0}, {"icmp", NULL, 0}, {"tcp", NULL, 0},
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
