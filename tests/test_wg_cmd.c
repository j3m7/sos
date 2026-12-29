// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wg_cmd.c: who may change the tunnel, the setup questions, what `wg`
// says. The tunnel itself (net/wg.h) is stood in for; the keys are real.

#include <stdarg.h>

#include "test.h"

#include "core/health.h"
#include "core/random.h"
#include "core/settings.h"
#include "net/route_cmd.h"
#include "net/wg.h"
#include "net/wg_cmd.h"
#include "net/wg_file.h"
#include "net/wg_proto.h"

#define PEER_KEY "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="

static char out[4096];
static bool failed;
static int changes;

static void say(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
}
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    (void)sh;
    (void)fmt;
    changes++;
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed = true;
}
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    size_t n = strlen(out);
    snprintf(out + n, sizeof(out) - n, "%s", prompt);
    sh->ask.fn = answer;
    sh->ask.arg = arg;
    sh->ask.secret = secret;
}
static bool taken;
bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n) {
    (void)sh;
    (void)cmd;
    (void)fns;
    CHECK_EQ(n, 7);
    return taken;
}

static const char *held, *unavailable, *load_err, *save_err, *on_err;
const char *health_keys_ready(uint32_t gates) {
    (void)gates;
    return held;
}
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    static uint8_t n;
    (void)ctx;
    memset(o, ++n, len);
    return true;
}
const char *settings_network_may_save(void) { return unavailable; }

static settings_network_t record;           // only its policies are asked
const settings_network_t *settings_network(void) { return &record; }
static int notes;
void route_tunnel_note(shell_t *sh) {
    (void)sh;
    notes++;
}

static wg_conf_t saved;
static bool have_own;
static wg_status_t st;
static bool on;
static int starts, saves;
const char *wg_load(wg_conf_t *c) {
    memset(c, 0, sizeof(*c));
    if (!load_err)
        *c = saved;
    return load_err;
}
const char *wg_save(const wg_conf_t *c) {
    if (save_err)
        return save_err;
    uint8_t own[WG_CONF_KEY];
    bool have = saved.have_priv;
    memcpy(own, saved.priv, sizeof(own));
    CHECK(c->imported || !c->have_priv || (have && !memcmp(own, c->priv, sizeof(own))));   // saved first
    if (saved.imported && !c->imported) {
        saved = *c;
        saved.have_priv = have_own;                     // what the identity record has
        memset(saved.priv, 0x44, sizeof(saved.priv));
        saves++;
        return NULL;
    }
    saved = *c;
    saves++;
    return NULL;
}
static const char *key_err;
const char *wg_save_private(const uint8_t priv[WG_CONF_KEY]) {
    if (key_err)
        return key_err;
    if (saved.imported) {                               // beside it, in the other record
        CHECK(!have_own);
        have_own = true;
        return NULL;
    }
    CHECK(!saved.have_priv);
    saved.have_priv = true;
    memcpy(saved.priv, priv, sizeof(saved.priv));
    return NULL;
}
bool wg_has_own_key(void) { return have_own; }
void wg_forget(wg_conf_t *c) { memset(c, 0, sizeof(*c)); }
const char *wg_on(void) {
    if (!on_err)
        on = true;
    starts++;
    return on_err;
}
void wg_off(void) { on = false; }
bool wg_is_on(void) { return on; }
void wg_status(wg_status_t *s) {
    *s = st;
    s->on = on;
}

static const char *file;                                // the one there is
static bool read_out;
char *wg_file_read(shell_t *sh, const char *arg, size_t *len) {
    if (!file) {
        shell_eprintf(sh, "wg import: %s: no such file\n", arg);
        shell_job_failed(sh);
        return NULL;
    }
    CHECK(!strcmp(arg, "/wg.conf") && !read_out);
    char *t = calloc(1, WG_FILE_MAX);
    *len = strlen(file);
    memcpy(t, file, *len);
    read_out = true;
    return t;
}
void wg_file_free(char *text, size_t len) {
    CHECK_EQ(len, WG_FILE_MAX);
    read_out = false;
    free(text);
}

static const shell_io_t io = {.name = "ssh0"};
static shell_t root = {.io = &io, .login_uid = 0, .login_user = "root"};
static shell_t alice = {.io = &io, .login_uid = 1000, .login_user = "alice"};

static const char *type(shell_t *sh, const char *a) {
    char w[64];
    char *argv[4] = {(char[]){"wg"}};
    int argc = 1;
    snprintf(w, sizeof(w), "%s", a ? a : "");
    for (char *t = strtok(w, " "); t; t = strtok(NULL, " "))
        argv[argc++] = t;
    out[0] = '\0';
    failed = false;
    wg_commands[0].runv(sh, argc, argv);
    return out;
}

// Answer the open question; NULL is Ctrl-C.
static const char *answer(const char *text) {
    char b[128];
    shell_answer_fn fn = root.ask.fn;
    CHECK(fn != NULL);
    if (!fn)
        return "";
    bool secret = root.ask.secret;
    root.ask.fn = NULL;
    out[0] = '\0';
    failed = false;
    if (text)
        snprintf(b, sizeof(b), "%s", text);
    fn(&root, text ? b : NULL, root.ask.arg);
    if (secret && text && *text)
        CHECK(!strstr(b, text));                        // wiped, right or wrong
    return out;
}

static void fresh(void) {
    memset(&saved, 0, sizeof(saved));
    memset(&st, 0, sizeof(st));
    held = unavailable = load_err = save_err = on_err = key_err = NULL;
    on = taken = false;
    starts = saves = changes = 0;
    root.ask.fn = NULL;
}

static void set_up(void) {
    type(&root, "setup");
    answer("10.99.0.2/24");
    answer(PEER_KEY);
    answer("vpn.example.org");
    answer("");                                         // no networks: no DNS servers asked
    answer("");
    answer("");
}

TEST(rights_and_usage) {
    fresh();
    CHECK(strstr(type(&alice, "setup"), "needs root") && failed);
    CHECK(strstr(type(&alice, "on"), "needs root") && failed);
    CHECK(strstr(type(&alice, "off"), "needs root") && failed);
    CHECK(strstr(type(&root, "start"), "usage:") && failed);
    CHECK(!strcmp(type(&alice, NULL), "not set up ('wg setup', root)\n"));
    CHECK(strstr(type(&alice, "key"), "no key yet") && failed);
    CHECK(strstr(type(&root, "on"), "isn't set up") && failed);
    CHECK(!on && !changes && !saves);
}

TEST(setup) {
    fresh();
    CHECK(strstr(type(&root, "setup"), "address in the tunnel (like 10.99.0.2/24): "));
    CHECK(strstr(answer(""), "prefix length"));         // nothing to keep: asked again
    CHECK(strstr(answer("10.99.0.0/24"), "address in the tunnel"));
    CHECK(!strcmp(answer(" 10.99.0.2/24 "), "Peer's public key: "));
    CHECK(strstr(answer("nonsense"), "44 characters"));
    CHECK(strstr(answer(PEER_KEY), "name or address (:port if not 51820): ") == out + 7);
    CHECK(strstr(answer("vpn.example.org:0"), "port must be"));
    CHECK(strstr(answer("vpn.example.org"), "Networks behind the peer (like"));
    CHECK(strstr(answer("10.0.0.0"), "who may come in through the tunnel: 'fw policy wg closed'"));
    CHECK(strstr(out, "Networks behind the peer (like"));       // and nothing was taken
    CHECK(strstr(answer("nonsense"), "like 10.0.0.0/8"));
    CHECK(strstr(answer(""), "[25]: "));
    CHECK(!root.ask.secret);
    CHECK(strstr(answer("x"), "0 to 3600"));
    CHECK(!strcmp(answer(""), "Preshared key (empty: none): "));
    CHECK(root.ask.secret);
    CHECK_EQ(saves, 0);
    CHECK(strstr(answer("typo"), "44 characters"));
    CHECK(root.ask.fn && root.ask.secret);              // only that one again
    const char *said = answer(PEER_KEY);
    CHECK(!failed && saves == 1 && changes == 1);
    CHECK(saved.have_priv && saved.have_peer && saved.have_psk && !saved.on);
    CHECK_EQ(saved.keepalive_s, 25);
    CHECK_EQ(saved.port, 51820);
    uint8_t pub[32];
    char text[WG_CONF_KEY_TEXT];
    CHECK(wg_public_key(saved.priv, pub));
    wg_conf_key_text(pub, text);
    CHECK(strstr(said, text) && strstr(said, "10.99.0.2/32") && strstr(said, "Then 'wg on'"));
    wg_conf_key_text(saved.priv, text);
    CHECK(!strstr(said, text));
    CHECK(!strstr(said, PEER_KEY));                     // the preshared key isn't shown back
    wg_conf_key_text(pub, text);
    CHECK(strstr(type(&alice, "key"), text) == out);
}

TEST(setup_again_keeps_what_is_there) {
    fresh();
    set_up();
    wg_conf_t was = saved;
    was.have_psk = saved.have_psk = true;
    was.on = saved.on = on = true;
    memset(was.psk, 7, 32);
    memset(saved.psk, 7, 32);
    CHECK(strstr(type(&root, "setup"), "[10.99.0.2/24]: "));
    CHECK(strstr(answer(""), PEER_KEY));
    CHECK(strstr(answer(""), "[vpn.example.org:51820]: "));
    answer("");
    answer("");
    CHECK(strstr(answer("0"), "keep the saved one"));
    CHECK(strstr(answer(""), "starts again"));
    was.keepalive_s = 0;
    CHECK_MEM(&saved, &was, sizeof(was));               // the private key and `on` too
    CHECK_EQ(starts, 1);
    type(&root, "setup");
    for (int i = 0; i < 5; i++)
        answer("");
    answer("-");
    CHECK(!saved.have_psk);
}

TEST(networks_behind_the_peer) {
    fresh();
    record.policies = 1;
    record.policy[0][0] = FW_WG;
    type(&root, "setup");
    answer("10.5.0.2/32");
    answer(PEER_KEY);
    answer("vpn.example.org");
    CHECK(strstr(answer(""), "(/32) reaches nobody"));
    CHECK(strstr(answer("0.0.0.0/0"), "DNS servers in the tunnel, for a default route"));
    CHECK(strstr(answer("one.one"), "by its address"));
    CHECK(strstr(answer("10.64.0.1 1.1.1.1"), "[25]: "));
    answer("");
    notes = 0;
    answer("");
    CHECK_EQ(notes, 1);
    CHECK(saved.prefix == 32 && saved.allowed_count == 1 && saved.dns_count == 2);
    CHECK(strstr(type(&alice, NULL), "networks:  0.0.0.0/0\ndns:       10.64.0.1, 1.1.1.1\n"));
    type(&root, "setup");
    for (int i = 0; i < 2; i++)
        answer("");
    CHECK(strstr(answer(""), "('-': none) [0.0.0.0/0]: "));
    CHECK(strstr(answer(""), "('-': none) [10.64.0.1, 1.1.1.1]: "));
    answer("");
    answer("");
    answer("");
    CHECK(saved.allowed_count == 1 && saved.dns_count == 2);
    type(&root, "setup");
    answer("10.5.0.2/24");
    answer("");
    answer("");
    CHECK(strstr(answer("-"), "[25]: "));
    answer("");
    answer("");
    CHECK(!saved.allowed_count && !saved.dns_count);
    record.policies = 0;
}

#define FILE_KEY "ERERERERERERERERERERERERERERERERERERERERERE="    // 32 times 0x11
#define FILE_TEXT "[Interface]\nPrivateKey = " FILE_KEY "\nAddress = 10.5.0.2/32, fd00::2/128\n" \
                  "DNS = 10.5.0.1\nPostUp = reboot\n[Peer]\nPublicKey = " PEER_KEY "\n" \
                  "AllowedIPs = 0.0.0.0/0, ::/0\nEndpoint = vpn.example.org:1637\n"

TEST(from_a_file) {
    fresh();
    file = NULL;
    CHECK(strstr(type(&alice, "import /wg.conf"), "root") && failed);
    CHECK(strstr(type(&alice, "key own"), "root") && failed);
    CHECK(strstr(type(&root, "import /wg.conf"), "no such file") && failed);
    file = FILE_TEXT;
    CHECK(strstr(type(&root, "import /wg.conf"), "'fw policy wg closed'") && failed && !saves);
    CHECK(!read_out);
    record.policies = 1;
    record.policy[0][0] = FW_WG;
    file = "[Interface]\nPrivateKey = " FILE_KEY "\nAddress = nonsense\n";
    CHECK(strstr(type(&root, "import /wg.conf"), "/wg.conf, line 3: ") && failed && !saves);
    unavailable = "no owner secret";
    CHECK(strstr(type(&root, "import /wg.conf"), "no owner secret") && failed);
    unavailable = NULL;
    file = FILE_TEXT;
    save_err = "flash";
    CHECK(strstr(type(&root, "import /wg.conf"), "nothing saved: flash") && failed);
    save_err = NULL;
    // Over a tunnel set up by hand, which is on.
    record.policies = 0;
    set_up();
    record.policies = 1;
    on = saved.on = true;
    starts = 0;
    CHECK(strstr(type(&root, "import /wg.conf"), "Saved: peer vpn.example.org:1637, address 10.5.0.2/32.\n"));
    CHECK(!failed && !read_out && starts == 1);
    CHECK(strstr(out, "IPv6") && strstr(out, "The board runs none") && strstr(out, "'rm' it"));
    CHECK(!strstr(out, FILE_KEY) && !strstr(out, "search"));
    CHECK(saved.imported && saved.on && saved.priv[0] == 0x11 && saved.allowed_count == 1);
    CHECK(strstr(type(&alice, NULL), "key:       from a file"));
    CHECK(!strstr(out, FILE_KEY));
    // And back to the board's own key.
    have_own = true;
    CHECK(strstr(type(&root, "key own"), "own key is in use") && !failed);
    CHECK(!saved.imported && saved.priv[0] == 0x44 && saved.allowed_count == 1 && starts == 2);
    int n = saves;
    type(&root, "key own");
    CHECK(!failed && saves == n && starts == 2);        // nothing changed, nothing interrupted
    type(&root, "import /wg.conf");
    have_own = false;                                   // there never was one
    n = saves;
    key_err = "flash";
    CHECK(strstr(type(&root, "key own"), "flash") && failed);
    held = "trng";
    CHECK(strstr(type(&root, "key own"), "health check") && failed);
    CHECK(saved.imported && saved.have_priv && saved.priv[0] == 0x11 && saves == n);
    key_err = held = NULL;
    type(&root, "key own");
    CHECK(!failed && !saved.imported && saved.have_priv && have_own);
    record.policies = 0;
}

TEST(setup_that_ends_early) {
    fresh();
    type(&root, "setup");
    answer("10.99.0.2/24");
    CHECK(strstr(answer(NULL), "cancelled"));
    CHECK(!root.ask.fn && !saves);
    held = "trng";
    set_up();
    CHECK(strstr(out, "health check") && failed && !saves);
    held = NULL;
    save_err = "saving failed";
    set_up();
    CHECK(strstr(out, "not saved: saving failed") && failed && !changes);
    unavailable = "no owner secret";
    CHECK(strstr(type(&root, "setup"), "no owner secret") && failed);
    CHECK(!root.ask.fn);
    unavailable = NULL;
    taken = true;
    type(&root, "setup");
    CHECK(!root.ask.fn);
}

// Not read: setup must not go on to make another private key.
TEST(settings_not_read_now_are_kept) {
    fresh();
    load_err = "can't be read now";
    CHECK(strstr(type(&root, "setup"), "can't be read now") && failed);
    CHECK(!root.ask.fn);
    load_err = NULL;
    type(&root, "setup");
    answer("10.99.0.2/24");
    answer(PEER_KEY);
    answer("192.0.2.1");
    answer("");
    answer("");
    load_err = "can't be read now";             // only at the end
    CHECK(strstr(answer(""), "not saved: can't be read now") && failed);
    CHECK(!saves);
}

// The key is saved, the peer isn't: the next setup keeps the key.
TEST(setup_cut_between_its_two_records) {
    fresh();
    save_err = "flash";
    set_up();
    CHECK(failed && saved.have_priv && !saves);
    uint8_t priv[WG_CONF_KEY];
    memcpy(priv, saved.priv, sizeof(priv));
    save_err = NULL;
    set_up();
    CHECK(!failed && saves == 1);
    CHECK_MEM(saved.priv, priv, sizeof(priv));
    fresh();
    key_err = "flash";
    set_up();
    CHECK(strstr(out, "not saved: flash") && failed && !saves);
}

TEST(on_and_off) {
    fresh();
    set_up();
    changes = saves = 0;
    CHECK(strstr(type(&root, "on"), "at every boot") && !failed);
    CHECK(on && saved.on && saves == 1 && changes == 1);
    type(&root, "on");
    CHECK_EQ(saves, 1);                                 // no flash write for nothing
    CHECK_EQ(starts, 1);
    CHECK(!strcmp(type(&root, "off"), "wg: off\n"));
    CHECK(!on && !saved.on);
    on_err = "the Wi-Fi chip isn't working";
    CHECK(strstr(type(&root, "on"), "Wi-Fi chip") && failed);
    on_err = NULL;
    type(&root, "on");
    save_err = "flash";
    saved.on = true;
    CHECK(strstr(type(&root, "off"), "not at the next boot") && failed && !on);
}

TEST(status) {
    fresh();
    set_up();
    CHECK(!strcmp(type(&alice, NULL), "tunnel:    off\naddress:   10.99.0.2/24\n"
                                      "peer:      vpn.example.org:51820\n"));
    on = true;
    st.waiting = "for the Wi-Fi network";
    CHECK(strstr(type(&alice, NULL), "waiting: for the Wi-Fi network\n"));
    CHECK(!strstr(out, "handshake"));
    st.waiting = NULL;
    IP4_ADDR(&st.endpoint, 203, 0, 113, 7);
    st.t.state = WG_IF_TRYING;
    st.t.tries = 4;
    st.t.port = 50001;
    CHECK(strstr(type(&alice, NULL), "(203.0.113.7)\n"));
    CHECK(strstr(out, "calling the peer") && strstr(out, "none yet, 4 sent since"));
    CHECK(strstr(out, "No answer: check") && strstr(out, "from port: 50001 (UDP)\n"));
    st.t.bad_responses = 1;
    CHECK(strstr(type(&alice, NULL), "another preshared key"));
    CHECK(!strstr(out, "No answer"));
    st.t = (wg_if_stats_t){.state = WG_IF_UP, .ever = true, .session_ms = 1000, .rx_packets = 3,
                           .rx_bytes = 5000000000u};
    st.now_ms = 61000;
    CHECK(strstr(type(&alice, NULL), "tunnel:    up\n") == out);
    CHECK(strstr(out, "handshake: 60 s ago\n") && strstr(out, "5000000000 bytes, 3 packets"));
    char priv[WG_CONF_KEY_TEXT];
    wg_conf_key_text(saved.priv, priv);
    CHECK(!strstr(out, priv));
}

TEST(line_in_net) {
    fresh();
    set_up();
    out[0] = '\0';
    wg_net_line(&alice);
    CHECK(!strcmp(out, ""));                            // off: no interface
    on = true;
    st.t.state = WG_IF_UP;
    wg_net_line(&alice);
    CHECK(!strcmp(out, "wg:    10.99.0.2/24, up\n"));
    out[0] = '\0';
    st.t.state = WG_IF_DOWN;
    st.waiting = "for the Wi-Fi network";
    wg_net_line(&alice);
    CHECK(!strcmp(out, "wg:    10.99.0.2/24, waiting: for the Wi-Fi network\n"));
    out[0] = '\0';
    load_err = "the saved settings don't open";
    wg_net_line(&alice);
    CHECK(!strcmp(out, "wg:    waiting: for the Wi-Fi network\n"));
}

TEST_MAIN(RUN(rights_and_usage); RUN(setup); RUN(setup_again_keeps_what_is_there);
          RUN(networks_behind_the_peer); RUN(from_a_file); RUN(setup_that_ends_early); RUN(settings_not_read_now_are_kept);
          RUN(setup_cut_between_its_two_records);
          RUN(on_and_off); RUN(status); RUN(line_in_net);)
