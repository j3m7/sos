// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_cmd.h"

#include <stdio.h>
#include <string.h>

#include "core/featstore.h"
#include "core/flashop.h"
#include "core/health.h"
#include "core/keyprov.h"
#include "core/random.h"
#include "net/wg.h"
#include "net/wg_proto.h"

void wg_help(shell_t *sh) {
    shell_printf(sh, "wg                the WireGuard tunnel: is it up, and what went through it\n");
    shell_printf(sh, "wg key            this board's public key, for the peer\n");
    if (shell_is_root(sh))
        shell_printf(sh, "wg setup|on|off   set the tunnel up; start it, now and at boot; stop it\n");
}

static void failed(shell_t *sh, const char *why) {
    shell_eprintf(sh, "wg: %s\n", why);
    shell_job_failed(sh);
}

// --- status --------------------------------------------------------------------------------------

static void ago(shell_t *sh, uint64_t ms) {
    unsigned long s = (unsigned long)(ms / 1000);
    if (s < 120)
        shell_printf(sh, "%lu s ago", s);
    else if (s < 7200)
        shell_printf(sh, "%lu min ago", s / 60);
    else
        shell_printf(sh, "%lu h ago", s / 3600);
}

static void state_line(shell_t *sh, const wg_status_t *s) {
    const char *say = NULL;
    switch (s->t.state) {
    case WG_IF_DOWN:
        shell_printf(sh, "waiting: %s\n", s->waiting ? s->waiting : "starting");
        return;
    case WG_IF_NO_CLOCK:
        say = "waiting for the clock to be checked ('timectl')";
        break;
    case WG_IF_NO_LINK:
        say = "waiting for the Wi-Fi network";
        break;
    case WG_IF_OVERLAP:
        say = "stopped: the Wi-Fi network has the tunnel's addresses";
        break;
    case WG_IF_IDLE:
        say = "on, no session: one starts when something is sent";
        break;
    case WG_IF_TRYING:
        say = "calling the peer";
        break;
    case WG_IF_UP:
        say = "up";
        break;
    }
    shell_printf(sh, "%s\n", say ? say : "unknown");
}

void wg_net_line(shell_t *sh) {
    wg_status_t s;
    wg_status(&s);
    if (!s.on)
        return;
    wg_conf_t c;
    shell_printf(sh, "wg:    ");
    if (!wg_load(&c) && c.prefix)
        shell_printf(sh, "%u.%u.%u.%u/%u, ", c.addr[0], c.addr[1], c.addr[2], c.addr[3], c.prefix);
    wg_forget(&c);
    state_line(sh, &s);
}

static void status(shell_t *sh) {
    wg_conf_t c;
    wg_status_t s;
    const char *err = wg_load(&c);
    bool complete = wg_conf_complete(&c);
    wg_status(&s);
    if (err) {
        failed(sh, err);
    } else if (!complete) {
        shell_printf(sh, "not set up ('wg setup', root)\n");
    } else {
        shell_printf(sh, "tunnel:    ");
        if (s.on)
            state_line(sh, &s);
        else
            shell_printf(sh, "off\n");
        shell_printf(sh, "address:   %u.%u.%u.%u/%u\n", c.addr[0], c.addr[1], c.addr[2], c.addr[3],
                     c.prefix);
        shell_printf(sh, "peer:      %s:%u", c.host, c.port);
        char ip[IP4ADDR_STRLEN_MAX];
        if (s.on && !ip4_addr_isany(&s.endpoint) &&
            strcmp(ip4addr_ntoa_r(&s.endpoint, ip, sizeof(ip)), c.host))
            shell_printf(sh, " (%s)", ip);
        shell_printf(sh, "%s\n", c.have_psk ? ", with a preshared key" : "");
    }
    wg_forget(&c);
    if (err || !complete || s.t.state == WG_IF_DOWN)
        return;
    shell_printf(sh, "from port: %u (UDP)\n", s.t.port);
    shell_printf(sh, "handshake: ");
    if (s.t.ever)
        ago(sh, s.now_ms - s.t.session_ms);
    else
        shell_printf(sh, "none yet");
    if (s.t.tries)
        shell_printf(sh, ", %lu sent since without an answer", (unsigned long)s.t.tries);
    shell_printf(sh, "\n");
    shell_printf(sh, "received:  %llu bytes, %lu packets (%lu refused, %lu lost to a full queue)\n",
                 (unsigned long long)s.t.rx_bytes, (unsigned long)s.t.rx_packets,
                 (unsigned long)s.t.rx_bad, (unsigned long)s.t.rx_full);
    shell_printf(sh, "sent:      %llu bytes, %lu packets (%lu had to wait)\n",
                 (unsigned long long)s.t.tx_bytes, (unsigned long)s.t.tx_packets,
                 (unsigned long)s.t.tx_full);
    // The peer says nothing about why it doesn't answer (docs/design/wireguard.md §3.1).
    if (s.t.bad_responses)
        shell_printf(sh, "The peer answers with another preshared key: check it on both sides.\n");
    else if (s.t.state != WG_IF_UP && s.t.tries >= 3)
        shell_printf(sh, "No answer: check the peer's address and both public keys. If this board's "
                         "clock was\never ahead, the peer refuses it until then (man wg).\n");
}

// --- the key -------------------------------------------------------------------------------------

static bool show_key(shell_t *sh, const wg_conf_t *c) {
    uint8_t pub[WG_KEY_LEN];
    char text[WG_CONF_KEY_TEXT];
    if (!wg_public_key(c->priv, pub)) {
        failed(sh, "making the public key failed (memory?)");
        return false;
    }
    wg_conf_key_text(pub, text);
    shell_printf(sh, "%s\n", text);
    return true;
}

static void key(shell_t *sh) {
    wg_conf_t c;
    const char *err = wg_load(&c);
    if (err)
        failed(sh, err);
    else if (!c.have_priv)
        failed(sh, "no key yet: 'wg setup' makes it (root)");
    else
        show_key(sh, &c);
    wg_forget(&c);
}

// --- setup: the questions ------------------------------------------------------------------------
//
// The answers wait in `form`, not on the heap: a question can be dropped without its answer ever
// coming. No key but the peer's public one is in it: the preshared key is asked last and saved at
// once. One form is enough, as a second `wg setup` is refused while a question is open.

static wg_conf_t form;
static char prompt[160];

static void got_address(shell_t *sh, char *answer, void *arg);
static void got_peer(shell_t *sh, char *answer, void *arg);
static void got_endpoint(shell_t *sh, char *answer, void *arg);
static void got_keepalive(shell_t *sh, char *answer, void *arg);
static void got_psk(shell_t *sh, char *answer, void *arg);
static const shell_answer_fn questions[] = {got_address, got_peer, got_endpoint, got_keepalive,
                                            got_psk};

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    return s;
}

static bool cancelled(shell_t *sh, const char *answer) {
    if (answer)
        return false;
    shell_eprintf(sh, "wg setup: cancelled, nothing changed\n");
    return true;
}

// Empty keeps what the prompt shows in [ ]. True: on to the next question.
static bool taken(shell_t *sh, const char *err) {
    if (err)
        shell_eprintf(sh, "%s\n", err);
    return !err;
}

static void ask_address(shell_t *sh) {
    if (form.prefix)
        snprintf(prompt, sizeof(prompt), "This board's address in the tunnel [%u.%u.%u.%u/%u]: ",
                 form.addr[0], form.addr[1], form.addr[2], form.addr[3], form.prefix);
    else
        snprintf(prompt, sizeof(prompt),
                 "This board's address in the tunnel (like 10.99.0.2/24): ");
    shell_ask(sh, prompt, false, got_address, NULL);
}

static void ask_peer(shell_t *sh) {
    char text[WG_CONF_KEY_TEXT];
    if (form.have_peer) {
        wg_conf_key_text(form.peer_pub, text);
        snprintf(prompt, sizeof(prompt), "Peer's public key [%s]: ", text);
    } else {
        snprintf(prompt, sizeof(prompt), "Peer's public key: ");
    }
    shell_ask(sh, prompt, false, got_peer, NULL);
}

static void ask_endpoint(shell_t *sh) {
    if (form.host[0])
        snprintf(prompt, sizeof(prompt), "Peer's name or address [%s:%u]: ", form.host, form.port);
    else
        snprintf(prompt, sizeof(prompt), "Peer's name or address (:port if not %u): ",
                 WG_CONF_PORT);
    shell_ask(sh, prompt, false, got_endpoint, NULL);
}

static void ask_keepalive(shell_t *sh) {
    snprintf(prompt, sizeof(prompt),
             "Keepalive in seconds, 0 for none (then only this board can start a connection) "
             "[%u]: ", form.keepalive_s);
    shell_ask(sh, prompt, false, got_keepalive, NULL);
}

static void ask_psk(shell_t *sh) {
    shell_ask(sh, form.have_psk ? "Preshared key (empty: keep the saved one, '-': none): "
                                : "Preshared key (empty: none): ", true, got_psk, NULL);
}

static void got_address(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    answer = trim(answer);
    if ((!*answer && form.prefix) || taken(sh, wg_conf_parse_address(answer, &form)))
        ask_peer(sh);
    else
        ask_address(sh);
}

static void got_peer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    answer = trim(answer);
    if (*answer || !form.have_peer) {
        if (!taken(sh, wg_conf_parse_key(answer, form.peer_pub))) {
            ask_peer(sh);
            return;
        }
        form.have_peer = true;
    }
    ask_endpoint(sh);
}

static void got_endpoint(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    answer = trim(answer);
    if ((!*answer && form.host[0]) || taken(sh, wg_conf_parse_endpoint(answer, &form)))
        ask_keepalive(sh);
    else
        ask_endpoint(sh);
}

static void got_keepalive(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    answer = trim(answer);
    if (!*answer || taken(sh, wg_conf_parse_keepalive(answer, &form)))
        ask_psk(sh);
    else
        ask_keepalive(sh);
}

// This board's private key, made once.
static const char *make_private(wg_conf_t *c) {
    if (c->have_priv)
        return NULL;
    if (health_keys_ready(HEALTH_GATE_KEYS))
        return "no key made: a health check failed (see `health`)";
    uint8_t pub[WG_KEY_LEN];
    if (!wg_make_key(random_bytes, NULL, c->priv, pub))
        return "making the key failed (random numbers)";
    c->have_priv = true;
    return NULL;
}

// The form and the preshared key, over what is saved.
static const char *save_form(wg_conf_t *c, char *psk) {
    const char *err = wg_load(c);
    if (err && !c->lost)                    // or a new private key would replace the saved one
        return err;
    if (!strcmp(psk, "-"))
        c->have_psk = false;
    else if (*psk)
        c->have_psk = !wg_conf_parse_key(psk, c->psk);      // got_psk() has checked it
    c->have_peer = true;
    memcpy(c->peer_pub, form.peer_pub, sizeof(c->peer_pub));
    memcpy(c->host, form.host, sizeof(c->host));
    c->port = form.port;
    memcpy(c->addr, form.addr, sizeof(c->addr));
    c->prefix = form.prefix;
    c->keepalive_s = form.keepalive_s;
    err = make_private(c);
    return err ? err : wg_save(c);
}

static void got_psk(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (cancelled(sh, answer))
        return;
    wg_conf_t c;
    size_t typed = strlen(answer);
    char *psk = trim(answer);
    const char *err = *psk && strcmp(psk, "-") ? wg_conf_parse_key(psk, c.psk) : NULL;
    if (err) {
        keyprov_wipe(answer, typed);
        shell_eprintf(sh, "%s\n", err);
        ask_psk(sh);
        return;
    }
    err = save_form(&c, psk);
    keyprov_wipe(answer, typed);
    if (err) {
        shell_eprintf(sh, "wg setup: not saved: %s\n", err);
        shell_job_failed(sh);
        wg_forget(&c);
        return;
    }
    shell_log_change(sh, "wg: set up, peer %s:%u", form.host, form.port);
    shell_eprintf(sh, "Saved. Give the peer this board's address, %u.%u.%u.%u/32, and its public "
                      "key:\n", c.addr[0], c.addr[1], c.addr[2], c.addr[3]);
    show_key(sh, &c);
    wg_forget(&c);
    if (wg_is_on()) {
        err = wg_on();
        if (err)
            failed(sh, err);
        else
            shell_eprintf(sh, "The tunnel starts again with these settings.\n");
    } else {
        shell_eprintf(sh, "Then 'wg on'.\n");
    }
}

static void setup(shell_t *sh) {
    if (shell_question_taken(sh, "wg setup", SHELL_QUESTIONS(questions)))
        return;
    const char *err = flashop_holding() ? FLASHOP_HELD_TEXT : featstore_unavailable();
    if (err) {
        failed(sh, err);
        return;
    }
    err = wg_load(&form);
    if (err && !form.lost) {
        failed(sh, err);
        return;
    }
    if (err)
        shell_eprintf(sh, "wg: %s\n", err);
    if (!form.port)
        form.keepalive_s = WG_CONF_KEEPALIVE;       // never set up
    keyprov_wipe(form.priv, sizeof(form.priv));
    keyprov_wipe(form.psk, sizeof(form.psk));
    ask_address(sh);
}

// --- on and off ----------------------------------------------------------------------------------

static void turn(shell_t *sh, bool on) {
    wg_conf_t c;
    const char *err = wg_load(&c);
    if (!err && on && !wg_conf_complete(&c))
        err = "it isn't set up ('wg setup')";
    if (!on)
        wg_off();                           // even if the settings can't be read or saved
    if (!err && c.on != on) {
        c.on = on;
        err = wg_save(&c);
    }
    wg_forget(&c);
    if (!err && on && !wg_is_on())
        err = wg_on();
    if (err) {
        shell_eprintf(sh, "wg: %s%s\n", on ? "" : "off now, but not at the next boot: ", err);
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "wg: turned %s", on ? "on" : "off");
    shell_eprintf(sh, "wg: %s\n", on ? "on, now and at every boot ('wg' shows how it goes)"
                                     : "off");
}

static void wg_command(shell_t *sh, int argc, char **argv) {
    const char *sub = argc > 1 ? argv[1] : NULL;
    if (!sub) {
        status(sh);
        return;
    }
    bool on = !strcmp(sub, "on");
    if (argc == 2 && !strcmp(sub, "key")) {
        key(sh);
    } else if (argc == 2 && !strcmp(sub, "setup")) {
        if (shell_require_root(sh))
            setup(sh);
    } else if (argc == 2 && (on || !strcmp(sub, "off"))) {
        if (shell_require_root(sh))
            turn(sh, on);
    } else {
        shell_eprintf(sh, "usage: wg [key | setup | on | off]  (man wg)\n");
        shell_job_failed(sh);
    }
}

static const shell_word_t wg_words[] = {
    {"key", NULL, 0}, {"setup", NULL, SHELL_ROOT}, {"on", NULL, SHELL_ROOT},
    {"off", NULL, SHELL_ROOT}, {NULL, NULL, 0},
};
const shell_cmd_t wg_commands[] = {
    {"wg", NULL, wg_command, wg_words, 0},
    {0},
};
