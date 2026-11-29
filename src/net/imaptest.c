// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `imaptest <host>[:port] [user]`, test builds only (SOS_TEST_COMMANDS): email phase 0
// (docs/design/email.md §7). Throw-away code: it checks, from the board, that an IMAP server
// over implicit TLS works with SOS's TLS client, and measures what the connection costs.
//
// It connects (TLS, port 993 unless given), waits for the greeting and sends CAPABILITY. With a
// user it asks for the password at a hidden prompt, then AUTHENTICATE PLAIN, LIST "" "*",
// EXAMINE INBOX and one FETCH of the newest message's ENVELOPE. Then LOGOUT, and a summary:
// handshake time, longest wolfSSL step, heap peak and the lowest free heap seen, the server's
// certificate.
//
// The password is used once, for the AUTHENTICATE line, and wiped as soon as that line is
// sent; it's never printed, logged or stored. Server text goes through termtext_filter()
// before it reaches the terminal. The reader is a sketch, not the phase 1 parser: lines,
// literals ({n}) and tagged replies are enough to drive and show the exchange.

#include "net/imaptest.h"

#if SOS_HAVE_TLS

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/time.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "shell/termtext.h"
#include "time/timeconv.h"
#include "tls/tls.h"

#define CONNECT_MS   20000u         // DNS, TCP and handshake
#define TOTAL_US     90000000u      // the whole exchange
#define LINE_SHOW    160u           // characters of a server line shown
#define LIT_SHOW     100u           // bytes of a literal shown
#define LINES_SHOW   40u            // lines shown per command
#define USER_MAX     128u
#define PASS_MAX     128u

typedef enum { ST_CONNECT, ST_GREETING, ST_RUN, ST_END } state_t;

typedef enum { C_CAPABILITY, C_AUTH, C_LIST, C_EXAMINE, C_FETCH, C_LOGOUT, C_DONE } cmd_t;

typedef struct {
    char host[256];
    uint16_t port;
    char user[USER_MAX + 1];
    char pass[PASS_MAX + 1];
    tls_conn_t *c;
    state_t st;
    cmd_t cmd;
    unsigned tag;
    uint64_t t_start, t_ready;
    size_t heap_before, heap_min;
    uint64_t bytes_in;
    // Output: the command being sent (out_off of out_len written). Wiped after sending.
    char out[2 * (USER_MAX + PASS_MAX) + 64];
    size_t out_len, out_off;
    // Input: the line being collected, or a literal being skipped.
    char line[LINE_SHOW + 1];
    size_t line_len;                // bytes kept (up to LINE_SHOW)
    size_t line_total;              // bytes of the line so far
    bool cont;                      // this line continues after a literal: not a line start
    uint32_t lit_left;              // bytes of a literal still to come
    uint32_t lit_shown;
    unsigned lines;                 // lines shown for this command
    bool auth_ok;
    char result[96];                // the last tagged reply's text
    termtext_t tt;
} imap_t;

static void put_text(shell_t *sh, imap_t *m, const char *s, size_t n) {
    char out[LINE_SHOW + 8];
    while (n) {
        size_t k = n < LINE_SHOW ? n : LINE_SHOW;
        shell_write(sh, out, termtext_filter(&m->tt, (const uint8_t *)s, k, out));
        s += k;
        n -= k;
    }
    shell_write(sh, out, termtext_flush(&m->tt, out));
}

static void wipe_secrets(imap_t *m) {
    keyprov_wipe(m->pass, sizeof(m->pass));
    keyprov_wipe(m->out, sizeof(m->out));
    m->out_len = m->out_off = 0;
}

// Queue the next command of the script.
static void send_cmd(shell_t *sh, imap_t *m) {
    m->tag++;
    m->lines = 0;
    int n = 0;
    switch (m->cmd) {
    case C_CAPABILITY:
        n = snprintf(m->out, sizeof(m->out), "a%u CAPABILITY\r\n", m->tag);
        break;
    case C_AUTH: {
        // SASL PLAIN (RFC 4616): authzid NUL authcid NUL password, base64, sent at once
        // (SASL-IR, RFC 4959; every server in the email study's §2 offers it).
        uint8_t raw[USER_MAX + PASS_MAX + 2];
        size_t ul = strlen(m->user), pl = strlen(m->pass);
        raw[0] = 0;
        memcpy(raw + 1, m->user, ul);
        raw[1 + ul] = 0;
        memcpy(raw + 2 + ul, m->pass, pl);
        int h = snprintf(m->out, sizeof(m->out), "a%u AUTHENTICATE PLAIN ", m->tag);
        word32 b64 = (word32)(sizeof(m->out) - (size_t)h - 3);
        int rc = Base64_Encode_NoNl(raw, (word32)(2 + ul + pl), (byte *)m->out + h, &b64);
        keyprov_wipe(raw, sizeof(raw));
        keyprov_wipe(m->pass, sizeof(m->pass));
        if (rc != 0) {
            shell_printf(sh, "imaptest: can't encode the login\n");
            m->cmd = C_LOGOUT;
            send_cmd(sh, m);
            return;
        }
        memcpy(m->out + h + b64, "\r\n", 3);
        m->out_len = (size_t)h + b64 + 2;
        m->out_off = 0;
        shell_printf(sh, "C: a%u AUTHENTICATE PLAIN (login hidden)\n", m->tag);
        return;
    }
    case C_LIST:
        n = snprintf(m->out, sizeof(m->out), "a%u LIST \"\" \"*\"\r\n", m->tag);
        break;
    case C_EXAMINE:
        n = snprintf(m->out, sizeof(m->out), "a%u EXAMINE INBOX\r\n", m->tag);
        break;
    case C_FETCH:
        n = snprintf(m->out, sizeof(m->out), "a%u FETCH * (UID RFC822.SIZE ENVELOPE)\r\n",
                     m->tag);
        break;
    case C_LOGOUT:
        n = snprintf(m->out, sizeof(m->out), "a%u LOGOUT\r\n", m->tag);
        break;
    case C_DONE:
        return;
    }
    m->out_len = (size_t)n;
    m->out_off = 0;
    shell_printf(sh, "C: %.*s\n", n - 2, m->out);
}

static cmd_t next_cmd(const imap_t *m) {
    switch (m->cmd) {
    case C_CAPABILITY: return m->user[0] ? C_AUTH : C_LOGOUT;
    case C_AUTH:       return m->auth_ok ? C_LIST : C_LOGOUT;
    case C_LIST:       return C_EXAMINE;
    case C_EXAMINE:    return C_FETCH;
    case C_FETCH:      return C_LOGOUT;
    default:           return C_DONE;
    }
}

// A server line is complete (its first LINE_SHOW bytes in m->line). Returns false at the end.
static bool line_done(shell_t *sh, imap_t *m) {
    m->line[m->line_len] = 0;
    // A literal announced at the end of the line: {n} or {n+}.
    uint32_t lit = 0;
    bool has_lit = false;
    if (m->line_total == m->line_len && m->line_len >= 3 && m->line[m->line_len - 1] == '}') {
        char *open = strrchr(m->line, '{');
        if (open) {
            char *e;
            unsigned long v = strtoul(open + 1, &e, 10);
            if (e != open + 1 && (*e == '}' || (*e == '+' && e[1] == '}')) && v < 100000000ul) {
                lit = (uint32_t)v;
                has_lit = true;
            }
        }
    }
    bool start = !m->cont;
    if (m->lines < LINES_SHOW) {
        shell_write(sh, start ? "S: " : "   ", 3);
        put_text(sh, m, m->line, m->line_len);
        if (m->line_total > m->line_len)
            shell_printf(sh, " ...(+%u bytes)", (unsigned)(m->line_total - m->line_len));
        shell_write(sh, "\n", 1);
    } else if (m->lines == LINES_SHOW) {
        shell_printf(sh, "S: ... (more lines not shown)\n");
    }
    m->lines++;
    if (has_lit) {
        m->lit_left = lit;
        m->lit_shown = 0;
        m->cont = true;
        if (m->lines <= LINES_SHOW)
            shell_printf(sh, "   {literal, %u bytes: ", (unsigned)lit);
        m->line_len = m->line_total = 0;
        return true;
    }
    m->cont = false;
    if (m->st == ST_GREETING && start) {
        m->line_len = m->line_total = 0;
        if (!strncmp(m->line, "* OK", 4) || !strncmp(m->line, "* PREAUTH", 9)) {
            m->st = ST_RUN;
            m->cmd = C_CAPABILITY;
            send_cmd(sh, m);
            return true;
        }
        shell_printf(sh, "imaptest: no greeting\n");
        return false;
    }
    char tag[16];
    int tl = snprintf(tag, sizeof(tag), "a%u ", m->tag);
    if (start && !strncmp(m->line, tag, (size_t)tl)) {
        const char *rest = m->line + tl;
        bool ok = !strncmp(rest, "OK", 2);
        snprintf(m->result, sizeof(m->result), "%s", rest);
        if (m->cmd == C_AUTH)
            m->auth_ok = ok;
        if (m->cmd == C_LOGOUT) {
            m->line_len = m->line_total = 0;
            return false;
        }
        m->cmd = next_cmd(m);
        send_cmd(sh, m);
    }
    m->line_len = m->line_total = 0;
    return true;
}

// Take in received bytes. Returns false at the end of the exchange.
static bool take(shell_t *sh, imap_t *m, const uint8_t *p, size_t n) {
    m->bytes_in += n;
    while (n) {
        if (m->lit_left) {
            size_t k = n < m->lit_left ? n : m->lit_left;
            if (m->lines <= LINES_SHOW && m->lit_shown < LIT_SHOW) {
                size_t show = LIT_SHOW - m->lit_shown < k ? LIT_SHOW - m->lit_shown : k;
                char tmp[LIT_SHOW];
                for (size_t i = 0; i < show; i++)
                    tmp[i] = (p[i] == '\r' || p[i] == '\n') ? ' ' : (char)p[i];
                put_text(sh, m, tmp, show);
                m->lit_shown += (uint32_t)show;
            }
            m->lit_left -= (uint32_t)k;
            p += k;
            n -= k;
            if (!m->lit_left && m->lines <= LINES_SHOW)
                shell_printf(sh, "%s}\n", m->lit_shown < LIT_SHOW ? "" : " ...");
            continue;
        }
        uint8_t ch = *p++;
        n--;
        if (ch == '\n') {
            if (m->line_len && m->line[m->line_len - 1] == '\r' && m->line_total == m->line_len) {
                m->line_len--;
                m->line_total--;
            } else if (m->line_total > m->line_len) {
                m->line_total--;                    // the '\r' past what was kept
            }
            if (!line_done(sh, m))
                return false;
            continue;
        }
        if (m->line_len < LINE_SHOW)
            m->line[m->line_len++] = (char)ch;
        m->line_total++;
    }
    return true;
}

static void summary(shell_t *sh, imap_t *m) {
    uint64_t now = time_us_64();
    shell_printf(sh, "--- %s:%u: %u ms in all", m->host, m->port,
                 (unsigned)((now - m->t_start) / 1000));
    if (m->t_ready)
        shell_printf(sh, ", ready after %u ms", (unsigned)((m->t_ready - m->t_start) / 1000));
    shell_printf(sh, ", %llu bytes received\n", (unsigned long long)m->bytes_in);
    if (m->c) {
        const tls_stats_t *ts = tls_stats(m->c);
        if (ts) {
            shell_printf(sh, "--- TLS handshake %u ms, longest wolfSSL step %u ms, wolfSSL heap "
                             "peak %u KB%s\n",
                         (unsigned)(ts->handshake_us / 1000), (unsigned)(ts->longest_step_us / 1000),
                         (unsigned)((ts->heap_peak + 1023) / 1024),
                         ts->dates_unchecked ? ", certificate dates NOT checked (clock not set)" : "");
            if (ts->cert_known) {
                char until[24] = "?";
                if (ts->cert_not_after)
                    timeconv_format(ts->cert_not_after, until, sizeof(until));
                shell_printf(sh, "--- certificate: %s, from %s, valid until %s UTC\n",
                             ts->cert_subject, ts->cert_issuer, until);
            }
            if (ts->untrusted)
                shell_printf(sh, "--- no trusted root for %s: run `tls roots add %s:%u` on the "
                                 "console\n", ts->untrusted_issuer, m->host, m->port);
        }
    }
    shell_printf(sh, "--- free heap: %u KB before, lowest %u KB during\n",
                 (unsigned)(m->heap_before / 1024), (unsigned)(m->heap_min / 1024));
    if (m->user[0])
        shell_printf(sh, "--- login: %s\n", m->auth_ok ? "accepted" : "NOT accepted");
}

static bool finish(shell_t *sh, imap_t *m) {
    summary(sh, m);
    wipe_secrets(m);
    tls_close(m->c);
    heap_release(HEAP_NET, m);
    return false;
}

static bool step(shell_t *sh, void *arg, bool cancel) {
    imap_t *m = arg;
    if (cancel) {
        wipe_secrets(m);
        tls_close(m->c);
        heap_release(HEAP_NET, m);
        return false;
    }
    size_t f = heap_free();
    if (f < m->heap_min)
        m->heap_min = f;
    if (time_us_64() - m->t_start > TOTAL_US) {
        shell_printf(sh, "imaptest: no end after %u s\n", TOTAL_US / 1000000u);
        return finish(sh, m);
    }
    tls_state_t s = tls_poll(m->c);
    if (s == TLS_FAILED) {
        shell_printf(sh, "imaptest: %s\n", tls_error(m->c));
        return finish(sh, m);
    }
    if (s == TLS_CLOSED) {
        shell_printf(sh, "imaptest: the server closed the connection\n");
        return finish(sh, m);
    }
    if (s != TLS_READY)
        return true;
    if (m->st == ST_CONNECT) {
        m->t_ready = time_us_64();
        m->st = ST_GREETING;
    }
    // Send what is queued; the login is wiped as soon as it's out.
    while (m->out_off < m->out_len) {
        int w = tls_write(m->c, m->out + m->out_off, m->out_len - m->out_off);
        if (w < 0) {
            shell_printf(sh, "imaptest: %s\n", tls_error(m->c));
            return finish(sh, m);
        }
        if (w == 0)
            break;
        m->out_off += (size_t)w;
    }
    if (m->out_len && m->out_off == m->out_len) {
        keyprov_wipe(m->out, sizeof(m->out));
        m->out_len = m->out_off = 0;
    }
    if (shell_write_space(sh) < 1024)
        return true;                                // let the terminal catch up
    uint8_t buf[512];
    int n = tls_read(m->c, buf, sizeof(buf));
    if (n < 0) {
        shell_printf(sh, "imaptest: %s\n", tls_poll(m->c) == TLS_CLOSED
                                               ? "the server closed the connection"
                                               : tls_error(m->c));
        return finish(sh, m);
    }
    if (n > 0 && !take(sh, m, buf, (size_t)n))
        return finish(sh, m);
    return true;
}

static void start(shell_t *sh, imap_t *m) {
    m->heap_before = m->heap_min = heap_free();
    m->t_start = time_us_64();
    m->c = tls_open(m->host, m->port, NULL, CONNECT_MS, TLS_USER);
    if (!m->c) {
        shell_printf(sh, "imaptest: out of memory\n");
        wipe_secrets(m);
        heap_release(HEAP_NET, m);
        return;
    }
    shell_printf(sh, "connecting to %s:%u (TLS)\n", m->host, m->port);
    shell_run_job(sh, step, m);
}

static void on_password(shell_t *sh, char *answer, void *arg) {
    imap_t *m = arg;
    if (!answer) {
        heap_release(HEAP_NET, m);
        return;
    }
    size_t n = strlen(answer);
    if (n > PASS_MAX) {
        keyprov_wipe(answer, n);
        shell_printf(sh, "imaptest: password longer than %u characters\n", PASS_MAX);
        heap_release(HEAP_NET, m);
        return;
    }
    memcpy(m->pass, answer, n + 1);
    keyprov_wipe(answer, n);
    start(sh, m);
}

void imaptest_command(shell_t *sh, int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        shell_printf(sh, "usage: imaptest <host>[:port] [user]\n");
        return;
    }
    imap_t *m = heap_zalloc(HEAP_NET, sizeof(*m));
    if (!m) {
        shell_printf(sh, "imaptest: out of memory\n");
        return;
    }
    snprintf(m->host, sizeof(m->host), "%s", argv[1]);
    m->port = 993;
    char *colon = strrchr(m->host, ':');
    if (colon) {
        *colon = 0;
        unsigned long p = strtoul(colon + 1, NULL, 10);
        if (!p || p > 65535) {
            shell_printf(sh, "imaptest: bad port\n");
            heap_release(HEAP_NET, m);
            return;
        }
        m->port = (uint16_t)p;
    }
    if (argc == 3) {
        if (strlen(argv[2]) > USER_MAX) {
            shell_printf(sh, "imaptest: user longer than %u characters\n", USER_MAX);
            heap_release(HEAP_NET, m);
            return;
        }
        snprintf(m->user, sizeof(m->user), "%s", argv[2]);
        shell_ask(sh, "App password (used once, not stored): ", true, on_password, m);
        return;
    }
    start(sh, m);
}

#endif
