// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "ssh/sshd.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/cyw43_arch.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssh/ssh.h>
#if SOS_HAVE_FILES
#include <wolfssh/wolfsftp.h>
#endif

#include "pico-sshd.h"
#include "pico-sshd/log.h"

#include "chat/chat.h"
#include "core/config.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "shell/record.h"
#include "shell/termtext.h"
#if SOS_HAVE_FILES
#include "files/files.h"
#include "files/motd.h"
#include "files/sdcard.h"
#include "ssh/sftp_fs.h"
#endif
#include "ssh/detach.h"
#include "ssh/ssh_limits.h"
#include "ssh/ssh_login.h"
#include "native/native.h"
#if SOS_HAVE_LUA
#include "script/script_host.h"
#endif

#define SSH_KEY_TYPE        "ssh-ed25519"     // the host key's type

_Static_assert(SOS_SSH_MAX_SHELLS + 1 <= CHAT_MAX_PEERS, "chat: a peer for every shell");
// One size for a login's key wherever it is kept, and room for every key the configuration can
// list: a longer one would be refused at login as too long to record (ssh_login_check()).
_Static_assert(SSH_LOGIN_KEY_MAX == SSH_AUTH_KEY_MAX, "the login check knows a session's record");
_Static_assert(SSH_KEY_BLOB_MAX == SSH_AUTH_KEY_MAX, "a shell keeps the whole of its login's key");
_Static_assert(CONFIG_KEY_BLOB_MAX <= SSH_AUTH_KEY_MAX, "every key that can be listed can log in");
_Static_assert(SHELL_USER_MAX == CONFIG_USER_NAME_MAX, "a shell holds the whole of a user's name");
_Static_assert(3 + SOS_SSH_MAX_SHELLS + SOS_SSH_MAX_DETACHED <= SHELL_MAX_SHELLS,
               "shell_nth(): the console (and its password shell while a command is held, "
               "shell/console_hold.h), cron's runner (cron/cron.c) and every SSH shell, live or "
               "detached");

static ssh_server_t *server;
// Output each session's shell has produced in the current shell_poll() call. Once it reaches
// SESSION_POLL_OUTPUT_BUDGET the shell gets no more input until the next main-loop pass, so a
// burst of piped commands can't hold up the USB console and the other sessions for seconds.
#define SESSION_POLL_OUTPUT_BUDGET 2048
_Static_assert(SSHD_SHELL_OUT_BUF >= 2 * SESSION_POLL_OUTPUT_BUDGET,
               "a pass's output budget fits in the half of the buffer kept free for it");
static uint32_t session_poll_output[SOS_SSH_MAX_SESSIONS];
// The budget, not the session's output buffer, gave a job less room in this pass, once more than
// half of it was used: the room is back at the next pass (session_ready()).
static bool session_budget_cut[SOS_SSH_MAX_SESSIONS];
static bool session_line_waited[SOS_SSH_MAX_SESSIONS];     // in this pass: session_line_waits()
static char hostkey_fingerprint[64];

// --- helpers ---------------------------------------------------------------

// The user name a client gave, for display: it's the client's text and may hold escape
// sequences (it is a user's name only once a login has been accepted; it is shown for refused
// ones too). Only printable ASCII is
// kept; other bytes become '?'. out has room for strlen(in) + 1.
static void printable_name(char *out, const char *in) {
    for (; *in; in++)
        *out++ = (*in >= 0x20 && *in < 0x7f) ? *in : '?';
    *out = '\0';
}

static void put_u32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

// "SHA256:<base64 without padding>", as printed by ssh-keygen -l.
void sshd_fingerprint(const uint8_t *blob, uint32_t len, char *out, size_t out_len) {
    uint8_t digest[WC_SHA256_DIGEST_SIZE];
    uint8_t b64[64];
    word32 b64_len = sizeof(b64);

    snprintf(out, out_len, "(unknown)");
    if (wc_Sha256Hash(blob, len, digest) != 0)
        return;
    if (Base64_Encode_NoNl(digest, sizeof(digest), b64, &b64_len) != 0)
        return;
    while (b64_len > 0 && (b64[b64_len - 1] == '=' || b64[b64_len - 1] == '\0'))
        b64_len--;
    snprintf(out, out_len, "SHA256:%.*s", (int)b64_len, b64);
}

// Derive the host public key from the private DER and compute its fingerprint, so it can be
// checked over the trusted USB console before trusting the device on first connect.
static void compute_host_fingerprint(const uint8_t *der, uint32_t der_len) {
    ed25519_key key;
    word32 idx = 0;
    uint8_t pub[ED25519_PUB_KEY_SIZE];
    word32 pub_len = sizeof(pub);
    uint8_t blob[4 + sizeof(SSH_KEY_TYPE) - 1 + 4 + ED25519_PUB_KEY_SIZE];
    size_t type_len = strlen(SSH_KEY_TYPE);

    snprintf(hostkey_fingerprint, sizeof(hostkey_fingerprint), "(unknown)");
    if (wc_ed25519_init(&key) != 0)
        return;
    if (wc_Ed25519PrivateKeyDecode(der, &idx, &key, der_len) == 0 &&
        wc_ed25519_export_public(&key, pub, &pub_len) == 0) {
        put_u32be(blob, type_len);
        memcpy(blob + 4, SSH_KEY_TYPE, type_len);
        put_u32be(blob + 4 + type_len, pub_len);
        memcpy(blob + 8 + type_len, pub, pub_len);
        sshd_fingerprint(blob, 8 + type_len + pub_len, hostkey_fingerprint, sizeof(hostkey_fingerprint));
    }
    wc_ed25519_free(&key);
}

// --- pico-sshd callbacks -----------------------------------------------------

// Whether one more line may go to the auth log about a connection that isn't logged in, or a login
// refused. They have a limit (log_spare_t), so that they don't take the place of the logins and
// changes in the log's files; "accepted publickey" has none.
static log_spare_t no_login_spare;

static bool no_login_line(void) {
    unsigned left_out;
    uint32_t irq = save_and_disable_interrupts();   // log_cb() runs in interrupts too
    bool ok = log_spare_take(&no_login_spare, time_us_64(), &left_out);
    restore_interrupts(irq);
    if (!ok) {
        if (left_out)
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "sshd: many connections without a login: most "
                    "messages about them are left out from here");
        return false;
    }
    if (left_out)
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "sshd: %u messages about connections without a login "
                "were left out before this", left_out);
    return true;
}

// Server messages go to the system log. pico-sshd's levels are syslog's, like the log module's.
// Called in interrupt context too (the server's lwIP callbacks), so nothing is formatted here:
// the log drops a message above its level before formatting, formats the others once, and
// defers printing (#105). pico-sshd marks the messages about logins and connections with
// syslog's LOG_AUTH: those go to the auth log, the rest to daemon; LOG_NOLOGIN: no_login_line().
static __attribute__((format(printf, 2, 3))) void log_cb(int priority, const char *format, ...) {
    if ((priority & LOG_NOLOGIN) && !no_login_line())
        return;
    int facility = priority & LOG_AUTH ? SOS_LOG_AUTH : SOS_LOG_DAEMON;
    va_list ap;
    va_start(ap, format);
    log_vmsg_prefixed(facility | (priority & LOG_PRIMASK), "sshd: ", format, ap);
    va_end(ap);
}

// Public key only. The login name selects the user and the key must be listed for that user
// (ssh_login_check(), checked at each login, so changes apply immediately; docs/design/users.md
// §5.1). An unknown name and an unlisted key get the same answer to the client; the auth log
// says which it was (pico-sshd logs INVALID_USER and INVALID_PUBLICKEY differently). This only
// tells the client which key to sign with: wolfSSH verifies the signature itself once it returns
// success, and verified_cb() decides.
static int auth_cb(void *ctx, const byte *login, word32 login_len,
                   const byte *auth, word32 auth_len, int auth_type) {
    (void)ctx;
    if (auth_type != WOLFSSH_USERAUTH_PUBLICKEY || !auth)
        return WOLFSSH_USERAUTH_FAILURE;
    switch (ssh_login_check(settings(), login, login_len, auth, auth_len, NULL)) {
    case SSH_LOGIN_OK:
        return WOLFSSH_USERAUTH_SUCCESS;
    case SSH_LOGIN_NO_USER:
        return WOLFSSH_USERAUTH_INVALID_USER;
    default:
        return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
    }
}

// Who may hold which session (permissions.md §8, §11). A slot holds an ordinary user's session
// from the moment its login was verified (its key and user are recorded, in CS_ACCEPT still) until
// a new connection could have the slot: the connection is gone, or its last output is out
// (exit_sent). Root's holds none against the users, and a detached shell has no slot.
// slot_admitted[k] is the session_id session_login_ok() let through, 0 = none: what SFTP waits for.
static uint32_t slot_admitted[SOS_SSH_MAX_SESSIONS];
static uint32_t session_ids[SOS_SSH_MAX_SESSIONS];  // session_id each slot serves; 0 = none

// Root by the flag of the credential (never uid 0 written out), and whether the user has a
// credential record of their own.
static bool user_cred(uint16_t uid, bool *has_cred) {
#if SOS_HAVE_FILES
    const fs_cred_t *cred = files_cred_own(uid);
    *has_cred = cred != NULL;
    return cred && (cred->flags & FS_CRED_ROOT);
#else
    *has_cred = true;
    return shell_user_is_root(uid);
#endif
}

// May `uid` hold a session, as slot `self` (SOS_SSH_MAX_SESSIONS: none yet, a login being
// verified, whose own record is empty)?
static ssh_admit_t admit(uint16_t uid, unsigned self) {
    bool has_cred;
    bool root = user_cred(uid, &has_cred);
    bool ordinary[SOS_SSH_MAX_SESSIONS];
    for (unsigned k = 0; k < SOS_SSH_MAX_SESSIONS; k++) {
        const ssh_session_t *o = server ? ssh_server_session(server, k) : NULL;
        bool has_cred_k = true;
        bool held = o && (o->cstate == CS_ACCEPT || o->cstate == CS_CONNECT ||
                          (o->cstate == CS_CLOSING && !ssh_session_given_up(o)));
        ordinary[k] = held && o->auth_key_len && !user_cred(o->auth_user, &has_cred_k);
    }
    return ssh_login_admit_slots(ordinary, SOS_SSH_MAX_SESSIONS, self, root, has_cred);
}

// May slot `self`'s session be what it now says it is, a shell or SFTP? A shell counts once
// session_login_ok() has let it start, SFTP from its request on (sftp_admit_cb()): each is asked
// for after the ones before it are counted, so two that start in one pass can't refuse each other.
// A closing session isn't one any more, though it may hold its slot still: its shell is freed.
static ssh_admit_t admit_kind(uint16_t uid, unsigned self, bool sftp) {
    static const ssh_limits_t limits = { SOS_SSH_MAX_SESSIONS, SOS_SSH_MAX_SHELLS, SOS_SSH_MAX_SFTP };
    ssh_slot_kind_t kind[SOS_SSH_MAX_SESSIONS];
    bool ordinary[SOS_SSH_MAX_SESSIONS];
    for (unsigned k = 0; k < SOS_SSH_MAX_SESSIONS; k++) {
        const ssh_session_t *o = ssh_server_session(server, k);
        bool has_cred, live = o->cstate == CS_ACCEPT || o->cstate == CS_CONNECT;
        ordinary[k] = !user_cred(o->auth_user, &has_cred);
        kind[k] = !live ? SSH_SLOT_OTHER : o->sftp ? SSH_SLOT_SFTP
                : slot_admitted[k] && slot_admitted[k] == o->session_id ? SSH_SLOT_SHELL
                                                                      : SSH_SLOT_OTHER;
    }
    bool has_cred;
    return ssh_login_admit_kind(kind, ordinary, &limits, self, user_cred(uid, &has_cred), sftp);
}

// The decision, made again where the signature has been verified (pico-sshd's
// user_auth_result_cb()): the same check on the verified request's name and key, and the user it
// finds is recorded beside the key. Refusing here stops a login the offer let through.
static bool verified_cb(void *ctx, const byte *login, word32 login_len, const byte *key,
                        word32 key_len, uint16_t *user) {
    (void)ctx;
    ssh_login_result_t r = ssh_login_check(settings(), login, login_len, key, key_len, user);
    if (r == SSH_LOGIN_OK) {
        // The rules that need the user, here and not after the handshake: a refusal is a failed
        // login, the connection stays in CS_ACCEPT and the address penalty counts it, so a user
        // can't keep reconnecting to hold the last slot against root. `ordinary` excludes this
        // session: its key is recorded only when this returns true.
        ssh_admit_t a = admit(*user, SOS_SSH_MAX_SESSIONS);
        if (a == SSH_ADMIT_OK) {
            // "accepted connection" counted this one before anybody knew: a login gives it back, so
            // frequent logins leave the others' messages their room.
            uint32_t irq = save_and_disable_interrupts();
            if (no_login_spare.used)
                no_login_spare.used--;
            restore_interrupts(irq);
            return true;
        }
        // pico-sshd's line about the refusal says it, with the name, the key and the address.
        server->auth_refused_why = ssh_admit_why(a);
        return false;
    }
    // The offer let it through and this did not: the users or keys changed in between. pico-sshd
    // logs the refusal with the name and the key; this says which reason it was.
    if (no_login_line())
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "sshd: a verified login refused: %s", ssh_login_why(r));
    return false;
}

// A logged-in client asks for SFTP (pico-sshd's sftp_admit_cb). Refused here, its request fails and
// the client says so ("subsystem request failed").
static bool sftp_admit_cb(void *ctx, ssh_session_t *ss) {
    (void)ctx;
    ssh_admit_t r = admit_kind(ss->auth_user, ss->index, true);
    if (r == SSH_ADMIT_OK)
        return true;
    const char *user = config_user_name(settings(), ss->auth_user);
    if (no_login_line())
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "sshd: SFTP for %s refused: %s (session %u)",
                user ? user : "?", ssh_admit_why(r), ss->index + 1);
    return false;
}

#if SOS_HAVE_FILES
// Around each SFTP step (pico-sshd's sftp_step_cb): the session it serves is named to the SFTP
// file functions, which answer as that user (docs/design/users.md §7). Whether its login is still
// valid is looked up here, at the start of the step and before any file call: a session whose
// key was never recorded, or has been removed from its user since the last pass, gets none
// (sftp_fs.h), and sshd_poll() ends it. This closes the pass in which a handshake that has
// just finished serves the requests the client sent behind it, before sshd_poll() has checked
// the login (session_login_ok()).
static ssh_session_t *serving_session;      // the session being served, for sftp_changed()

// The session whose SFTP start directory is set, per slot (its session_id; 0: none yet).
static uint32_t sftp_home_set[SOS_SSH_MAX_SESSIONS];

static void sftp_step_cb(void *ctx, ssh_session_t *ss) {
    (void)ctx;
    serving_session = ss;
    if (!ss) {
        sftp_fs_serving_end();
        return;
    }
    // Only a session the limits let through, and a user with a record of their own: never
    // "nobody"'s through sftp_fs_cred(). A session session_login_ok() has admitted is known; in
    // the pass its handshake ended in, before sshd_poll() has looked at it, the same rules are
    // asked here, so the requests behind the handshake are served and not failed (#1458). Nothing
    // is recorded here: a refusal is acted on by sshd_poll(), which ends the session.
    bool ok = ssh_login_valid(settings(), ss->auth_user, ss->auth_key, ss->auth_key_len) &&
              ss->index < SOS_SSH_MAX_SESSIONS && files_cred_own(ss->auth_user) != NULL &&
              ((slot_admitted[ss->index] && slot_admitted[ss->index] == ss->session_id) ||
               (session_ids[ss->index] != ss->session_id &&
                admit(ss->auth_user, ss->index) == SSH_ADMIT_OK));
    // Once a session, before its first request is served: relative paths (`scp f alice@sos:`)
    // start in the user's home (docs/design/permissions.md §5), "/" with no card.
    if (ok && ss->ssh && sftp_home_set[ss->index] != ss->session_id) {
        char home[64];
        const char *name = config_user_name(settings(), ss->auth_user);
        files_home_dir(ss->auth_user, name, home, sizeof(home));
        wolfSSH_SFTP_SetDefaultPath(ss->ssh, home);
        // Recorded only once sshd_poll() has admitted it: a pass before that runs ahead of
        // its mount, and the home is set again on the next pass with the card mounted.
        if (slot_admitted[ss->index] == ss->session_id)
            sftp_home_set[ss->index] = ss->session_id;
    }
    sftp_fs_serving(ss->auth_user, ok);
}
#endif

// --- public API --------------------------------------------------------------

static void free_shell(ssh_shell_t *s, const char *reason);

_Static_assert(SOS_SSH_MAX_SESSIONS <= WAKE_SSH_SLOTS, "a wake bit for each SSH slot");

// Typing waits (wake-on-event.md §3.5): a logged-in shell session has input that its shell can
// read now and hasn't (ssh_session_input_waiting(); SFTP isn't typing). For the stepping session
// itself only decrypted input counts: its TCP buffer fills with the client's window adjusts for
// the job's own output, which would end every step. A batch job step asks through
// loop_step_more(), so it gives way to the keystroke. Not to a session whose line waits for its output:
// the shell has what it can take of its input, and the rest may wait there for long.
static bool typing_waits(uint32_t own) {
    if (!server)
        return false;
    for (unsigned i = 0; i < server->max_sessions; i++)
        if (!session_line_waited[i] &&
            ssh_session_input_waiting(ssh_server_session(server, i), own == WAKE_SSH_IN(i)))
            return true;
    return false;
}

static void session_identity(const shell_t *sh, char *out, size_t len);
#if SOS_HAVE_FILES
static void sftp_changed(const char *what, const char *path, const char *to);
#endif

bool sshd_start(const uint8_t *hostkey, uint32_t hostkey_len) {
    if (server)
        return true;
    detach_set_identity(session_identity);
#if SOS_HAVE_FILES
    sftp_fs_set_change_hook(sftp_changed);
#endif
    detach_set_free(free_shell);            // how detach.c ends a detached shell it lets go
    compute_host_fingerprint(hostkey, hostkey_len);

    if (!(server = ssh_server_new(SOS_SSH_MAX_SESSIONS, SSHD_SHELL_IN_BUF, SSHD_SHELL_OUT_BUF))) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "sshd: out of memory");
        return false;
    }
    server->auth_enabled = true;
    server->auth_cb = auth_cb;
    server->auth_verified_cb = verified_cb;
    server->auth_cb_ctx = NULL;
    server->sftp_admit_cb = sftp_admit_cb;
#if SOS_HAVE_FILES
    server->sftp_step_cb = sftp_step_cb;
#endif
    server->log_cb = log_cb;
    // None: a client prints it before it says what it wants, so scp and sftp would show it too. A
    // shell greets its user itself (session_start()).
    server->banner = NULL;
    // Every key a client offers counts as a try, including ones it only asks about, so keep
    // OpenSSH's default: with 3, an ssh-agent holding several keys fails before the right one.
    server->max_auth_tries = 6;

    if (ssh_server_add_priv_key(server, WOLFSSH_FORMAT_ASN1, hostkey, hostkey_len) != 0) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "sshd: failed to load host key");
        ssh_server_destroy(server);
        server = NULL;
        return false;
    }
    if (!ssh_server_start(server)) {
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "sshd: failed to start");
        ssh_server_destroy(server);
        server = NULL;
        return false;
    }
    loop_typing_check(LOOP_TYPING_SSH, typing_waits);
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
            "sshd: listening on port %u (up to %u sessions), host key %s %s",
            server->port, server->max_sessions, SSH_KEY_TYPE, hostkey_fingerprint);
    return true;
}

bool sshd_running(void) {
    return server != NULL;
}

const char *sshd_host_fingerprint(void) {
    return hostkey_fingerprint;
}

// --- per-session shells ---------------------------------------------------------

static int session_read(void *ctx, char *buf, int len) {
    ssh_session_t *ss = ctx;
    if (session_poll_output[ss->index] >= SESSION_POLL_OUTPUT_BUDGET)
        return 0;                   // budget used up: continue on the next pass
    int n = ssh_session_read(ss, buf, len);
    return n > 0 ? n : 0;
}

static int session_read_ahead(void *ctx, char *buf, int len) {
    int n = ssh_session_read_now(ctx, buf, len);
    return n > 0 ? n : 0;
}

static bool session_drop_to(void *ctx, char c) {
    return ssh_session_drop_to(ctx, c);
}

static void session_write(void *ctx, const char *buf, int len) {
    ssh_session_t *ss = ctx;
    session_poll_output[ss->index] += (uint32_t)len;
    ssh_session_write(ss, buf, len);
}

// Jobs (cat, cp ...) size their output by this, so a slow client slows the job instead of the
// write blocking or dropping output. Capped by what's left of this pass's fairness budget.
static int session_write_space(void *ctx) {
    ssh_session_t *ss = ctx;
    int left = SESSION_POLL_OUTPUT_BUDGET - (int)session_poll_output[ss->index];
    int space = ssh_session_write_space(ss);
    if (left < 0)
        left = 0;
    if (left < space && left < SESSION_POLL_OUTPUT_BUDGET / 2)
        session_budget_cut[ss->index] = true;
    return space < left ? space : left;
}

// After the pass's output was sent: the shell stopped at this pass's budget (a job was offered
// less room than the buffer had, or the shell's output reached the budget, so its input waits),
// and the next pass gives it room again, so it should come at once, not after the loop's sleep
// (wake-on-event.md §3.1). Only after more than half the budget went out in this pass, so it
// can't run on without progress, and a job that prints a little on every step still sleeps; not
// when the buffer itself is short, as the job then waits for the client (the backlog hold).
// A line that waited (session_line_waits()) starts at once too, when what it waited for has been sent.
static bool more_queued(ssh_session_t *ss);
static bool session_ready(ssh_session_t *ss, unsigned i) {
    if (session_line_waited[i] && !more_queued(ss))
        return true;
    bool stopped = session_budget_cut[i] || session_poll_output[i] >= SESSION_POLL_OUTPUT_BUDGET;
    return stopped && !ssh_session_output_backlog(ss) && ssh_session_write_space(ss) > 0;
}

// The session's room comes with its client's ACKs (pico-sshd's sent callback), and with the next
// pass when the budget cut it (sshd_poll()).
static uint32_t session_room_wake(void *ctx) {
    return WAKE_SSH_ROOM(((ssh_session_t *)ctx)->index);
}

// The shell steps its foreground job only once this clears (shell_io_t.out_backlog).
static bool session_out_backlog(void *ctx) {
    return ssh_session_output_backlog((ssh_session_t *)ctx);
}

// More than a line may find queued as it starts: the rest of the buffer holds the longest answer that
// is printed in one go (`help`, 7 KB). A buffer that is full with nothing going out isn't waited for.
#define LINE_QUEUED_MAX 1024
static bool more_queued(ssh_session_t *ss) {
    int room = ssh_session_write_space(ss);
    return ssh_session_output_backlog(ss) || (room > 0 && room < SSHD_SHELL_OUT_BUF - LINE_QUEUED_MAX);
}

static bool session_line_waits(void *ctx) {
    ssh_session_t *ss = ctx;
    bool waits = more_queued(ss);
    session_line_waited[ss->index] = session_line_waited[ss->index] || waits;
    return waits;
}

static uint8_t exec_logout_status(const ssh_session_t *ss);
static void session_logout(void *ctx) {
    ssh_session_t *ss = ctx;
    if (ss->exec)
        ss->exit_status = exec_logout_status(ss);
    if (!ss->pty)                       // lines piped in, with `exit` as the last
        ss->wait_reader = true;
    ssh_session_disconnect(ss);
}

// Line editing's width (shell_io_t.columns): the client's terminal from its pty-req and
// window-changes, or -1 for a session without a pty (ssh -T: no cursor editing).
static int session_columns(void *ctx) {
    const ssh_session_t *ss = ctx;
    return ss->pty ? (int)ss->term_cols : -1;
}

static int session_rows(void *ctx) {
    return ((const ssh_session_t *)ctx)->term_rows;
}

static ssh_shell_t *shell_of(const shell_t *sh);
static bool session_may_sudo(const shell_t *sh);

static const shell_io_t session_io = {
    .name = "ssh",
    .read = session_read,
    .write = session_write,
    .logout = session_logout,
    .crlf = true,               // raw channel: no stdio CRLF translation
    .console = false,           // configuration changes only on the console
    .write_space = session_write_space,
    .out_backlog = session_out_backlog,
    .line_waits = session_line_waits,
    .read_ahead = session_read_ahead,
    .drop_to = session_drop_to,
    .room_wake = session_room_wake,
    .columns = session_columns,
    .rows = session_rows,
    .identity = session_identity,
    .may_sudo = session_may_sudo,
};

// The shell of each session slot, allocated (HEAP_SHELL) when the slot gets a new shell login and
// freed when that session ends, or detached (ssh/detach.h); NULL for a free slot, an SFTP
// session, a login that got no shell (out of memory), or one whose shell was taken over.
static ssh_shell_t *slot_shell[SOS_SSH_MAX_SESSIONS];
// `attach` on slot i, done once its shell's pass has returned (the command runs inside that
// shell, which attaching frees): 0 = none, n > 0 = detached shell d<n>, n < 0 = take over the
// shell of session -n.
static int attach_request[SOS_SSH_MAX_SESSIONS];
// The session of each slot that root ended (`logout <n>`), by its session_id; 0 = none. end_asked().
static uint32_t end_request[SOS_SSH_MAX_SESSIONS];

// `ssh board <command>` (docs/design/ssh-exec.md §4): what the client sends isn't read by anyone yet, and is dropped.
static int exec_read(void *ctx, char *buf, int len) {
    while (ssh_session_read(ctx, buf, len) > 0)
        ;
    return 0;
}

static int exec_columns(void *ctx) {
    (void)ctx;
    return -1;
}

static void exec_write(void *ctx, const char *buf, int len) {
    ssh_session_t *ss = ctx;
    session_poll_output[ss->index] += (uint32_t)len;
    if (ssh_session_write(ss, buf, len) < len)
        ss->output_lost = true;
}

static void exec_write_err(void *ctx, const char *buf, int len) {
    ssh_session_t *ss = ctx;
    session_poll_output[ss->index] += (uint32_t)len;
    if (ssh_session_write_err(ss, buf, len) < len)
        ss->output_lost = true;
}

// `ssh board 'false ; exit'`: the status before it, as on Linux.
static uint8_t exec_logout_status(const ssh_session_t *ss) {
    const ssh_shell_t *s = slot_shell[ss->index];
    return s && !ss->output_lost ? s->sh.job.before : SHELL_FAILED;
}

static const shell_io_t exec_io = {
    .name = "ssh",
    .read = exec_read,
    .write = exec_write,
    .write_err = exec_write_err,
    .logout = session_logout,
    .write_space = session_write_space,
    .out_backlog = session_out_backlog,
    .line_waits = session_line_waits,
    .room_wake = session_room_wake,
    .columns = exec_columns,
    .identity = session_identity,
    .may_sudo = session_may_sudo,
    .unattended = true,
    .plain = true,
};

static ssh_shell_t *shell_of(const shell_t *sh) {
    for (unsigned i = 0; i < SOS_SSH_MAX_SESSIONS; i++)
        if (slot_shell[i] && &slot_shell[i]->sh == sh)
            return slot_shell[i];
    for (unsigned n = 0; n < SOS_SSH_MAX_DETACHED; n++)
        if (detach_get(n) && &detach_get(n)->sh == sh)
            return detach_get(n);
    return NULL;
}

static bool session_may_sudo(const shell_t *sh) {
    const ssh_shell_t *s = shell_of(sh);
    return s && ssh_login_may_sudo(settings(), s->key, s->key_len);
}

static void client_address(ssh_session_t *ss, char *out, size_t len) {
    ip_addr_t ip;
    uint16_t port;
    snprintf(out, len, "?");
    if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK)
        ipaddr_ntoa_r(&ip, out, (int)len);
}

// The comment of a trusted key as typed ("laptop"), printable ASCII; "" without one or if the key is
// no longer trusted.
static void key_comment(const uint8_t *key, size_t key_len, char *out, size_t len) {
    const sos_config_t *cfg = settings();
    out[0] = '\0';
    for (unsigned k = 0; k < cfg->key_count && key_len; k++) {
        const config_key_t *c = &cfg->keys[k];
        if (c->len == key_len && !memcmp(c->blob, key, key_len)) {
            size_t n = 0;
            for (const char *p = c->comment; *p && n + 1 < len; p++)
                out[n++] = (*p >= 0x21 && *p <= 0x7e) ? *p : '_';
            out[n] = '\0';
            return;
        }
    }
}

// "(SHA256:... laptop) from 192.168.1.5": a login's key (fingerprint, then its comment if it has
// one: never its number) and the address it came from, for the record of changes (users.md §8.4).
static void login_detail(const uint8_t *key, size_t key_len, const char *address, char *out,
                         size_t len) {
    char fp[64], comment[CONFIG_KEY_COMMENT_MAX + 1], from[48];
    sshd_fingerprint(key, (uint32_t)key_len, fp, sizeof(fp));
    key_comment(key, key_len, comment, sizeof(comment));
    size_t n = 0;
    for (const char *p = address; *p && n + 1 < sizeof(from); p++)
        from[n++] = (*p >= 0x21 && *p <= 0x7e) ? *p : '_';
    from[n] = '\0';
    snprintf(out, len, "(%s%s%s) from %s", fp, comment[0] ? " " : "", comment, from);
}

// shell_io_t.identity: a shell's login.
static void session_identity(const shell_t *sh, char *out, size_t len) {
    const ssh_shell_t *s = shell_of(sh);
    out[0] = '\0';
    if (s)
        login_detail(s->key, s->key_len, s->from, out, len);
}

#if SOS_HAVE_FILES
// sftp_fs's change hook: a protected path changed by the session being served (root's: nobody
// else may). The record names the user and login as a shell's does, not the path's contents.
static void sftp_changed(const char *what, const char *path, const char *to) {
    ssh_session_t *ss = serving_session;
    if (!ss)
        return;
    const char *user = config_user_name(settings(), ss->auth_user);
    char addr[48], detail[128], by[160];
    client_address(ss, addr, sizeof(addr));
    login_detail(ss->auth_key, ss->auth_key_len, addr, detail, sizeof(detail));
    snprintf(by, sizeof(by), "%s %s", user ? user : "?", detail);
    if (to)                                 // a rename: the protected end is `path` (sftp_fs.h)
        record_change(by, "sftp: %s %s %s %s", what, path,
                      !strcmp(what, "renamed into") ? "from" : "to", to);
    else
        record_change(by, "sftp: %s %s", what, path);
}
#endif

// The label of a trusted key, as `key list` shows it: its comment ("laptop"), or "key <n>" without
// one. Empty if the key is no longer trusted. (The comment names the key, not the person: the
// user does, docs/design/users.md §4.2.)
static void key_label(const uint8_t *key, size_t key_len, char *out, size_t len) {
    const sos_config_t *cfg = settings();
    out[0] = '\0';
    for (unsigned k = 0; k < cfg->key_count && key_len; k++) {
        const config_key_t *c = &cfg->keys[k];
        if (c->len == key_len && !memcmp(c->blob, key, key_len)) {
            if (c->comment[0])
                termtext_line(out, len - 1, c->comment);
            else
                snprintf(out, len, "key %u", k + 1);
            return;
        }
    }
}

// Who a session is, for the listings and the log: its user with its slot ("alice/2" is alice on
// session 2), as messages show it. Set at each login, and again when the shell takes another slot.
// A detached shell has no slot and is the user alone ("alice"), session_dropped().
static void set_who(ssh_shell_t *s, unsigned slot) {
    snprintf(s->who, sizeof(s->who), "%s/%u", shell_login_user(&s->sh), slot + 1);
    s->sh.slot = (uint8_t)(slot + 1);       // shell_who() says the same
}

// The chat knows the user; messages add the slot.
static void session_register(ssh_shell_t *s, unsigned slot) {
    char from[64];
    snprintf(from, sizeof(from), "ssh %s", s->from);
    if (!chat_register(&s->sh, slot + 1, shell_login_user(&s->sh), from))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "chat: no room to register session %u", slot + 1);
}

// "12m", "1h05m".
static void duration(char *out, size_t len, uint64_t us) {
    uint64_t m = us / 60000000;
    if (m < 60)
        snprintf(out, len, "%um", (unsigned)m);
    else
        snprintf(out, len, "%uh%02um", (unsigned)(m / 60), (unsigned)(m % 60));
}

// Free a shell: end it (a job is cancelled and closes its files), and nothing may point at it
// after. `reason`, for a detached shell, goes to the log.
static void free_shell(ssh_shell_t *s, const char *reason) {
    if (reason)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sshd: detached shell of %s ended: %s", s->who,
                reason);
    shell_end(&s->sh);
    shell_forget(&s->sh);                   // rm -r's check of other shells' cwd (#675)
    chat_unregister(&s->sh);
#if SOS_HAVE_LUA
    script_host_forget(&s->sh);                // a Lua prompt there ends
#endif
#if SOS_HAVE_NATIVE
    native_forget(&s->sh);
#endif
    heap_release(HEAP_SHELL, s);
}

// The slot's session has ended, or the slot was given to a new login: free its shell, if any.
static void session_end(unsigned i) {
    ssh_shell_t *s = slot_shell[i];
    attach_request[i] = 0;
    if (s)
        free_shell(s, NULL);            // still in its slot: what ends says whose it was
    slot_shell[i] = NULL;               // (session_identity())
}

// The slot's connection is gone: detach its shell if it has something worth keeping, else end it.
static void session_dropped(unsigned i) {
    ssh_shell_t *s = slot_shell[i];
    if (!s)
        return;
    attach_request[i] = 0;                  // in its slot until it is detached or freed: what ends
                                            // says whose it was (session_identity())
    chat_unregister(&s->sh);                // leaves the room (and its prompt) either way
    // The client's input ended (`ssh -T` with a script): a logout, not a dropped connection.
    // Background jobs end with it (docs/design/jobs.md §3.4), so a script never hangs on them.
    const ssh_session_t *ss = ssh_server_session(server, i);
    if (ss && ss->eof_received)
        shell_end_background(&s->sh, "the input ended");
    shell_left(&s->sh);                     // no root question or program waits for whoever attaches
    if (detach_wanted(s)) {
        const char *why;
        if (detach_shell(s, time_us_64(), &why)) {
            // The state only: `dmesg` is open to every key, and the command line is shown
            // only to its own user and key and the console (sshd_status(); #522, audit F109).
            log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sshd: session %u detached (%s, %s)",
                    i + 1, s->who, detach_state(s));
            slot_shell[i] = NULL;
            // It has no slot now, and its old one will be someone else's: the user alone, until
            // it is attached (session_attach() names it again).
            snprintf(s->who, sizeof(s->who), "%s", shell_login_user(&s->sh));
            s->sh.slot = 0;
            return;
        }
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sshd: session %u not detached (%s): ended",
                i + 1, why);
    }
    free_shell(s, NULL);
    slot_shell[i] = NULL;
}

// One line per detached shell of this user and key, for the login notice and `attach`.
static unsigned list_detached(shell_t *sh, const ssh_shell_t *self, const char *prefix) {
    unsigned shown = 0;
    uint64_t now = time_us_64();
    for (unsigned n = 0; n < SOS_SSH_MAX_DETACHED; n++) {
        const ssh_shell_t *d = detach_get(n);
        if (!d || !detach_login_matches(d, self->uid, self->key, self->key_len))
            continue;
        char ago[16];
        duration(ago, sizeof(ago), now - d->detached_us);
        shell_printf(sh, "%sd%u  %-36s %s ago, %s\n", prefix, n + 1, shell_last_command(&d->sh),
                     ago, detach_state(d));
        shown++;
    }
    return shown;
}

// The login a session was made with, checked once more where the session starts (shell or SFTP;
// docs/design/users.md §5.2): a key and a user were recorded, and the key is still listed for
// that user. If not, the session is ended before it gets a shell or serves a file. Then the rules
// that need the user are asked again (admit(): permissions.md §8, §11), the second check after
// verified_cb()'s, which has refused nearly every case before the channel opens.
static bool session_login_ok(unsigned i, ssh_session_t *ss) {
    slot_admitted[i] = 0;
    if (!ssh_login_valid(settings(), ss->auth_user, ss->auth_key, ss->auth_key_len)) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                "sshd: session %u has no login that is still valid (no key recorded, or it is no "
                "longer listed for its user): ended", i + 1);
        ssh_session_disconnect(ss);
        ss->busy = false;
        return false;
    }
    ssh_admit_t r = admit(ss->auth_user, i);
    if (r == SSH_ADMIT_OK && !ss->sftp)     // SFTP's kind was asked at its request
        r = admit_kind(ss->auth_user, i, false);
    if (r == SSH_ADMIT_OK) {
        slot_admitted[i] = ss->session_id;
        return true;
    }
    const char *user = config_user_name(settings(), ss->auth_user);
    if (no_login_line())
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "sshd: a login as %s refused: %s (session %u)",
                user ? user : "?", ssh_admit_why(r), i + 1);
    if (!ss->sftp) {                        // SFTP's channel carries packets, not text
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "%s\r\n", ssh_admit_tell(r));
        ssh_session_write_err(ss, msg, n);
        ssh_session_send_output(ss);
    }
    ssh_session_disconnect(ss);
    ss->busy = false;
    return false;
}

// The command of `ssh board <command>`: its line starts, or it was said why not.
static void exec_start(shell_t *sh, ssh_session_t *ss) {
    const char *line = ssh_session_command(ss);
    if (!line)
        shell_exec_refuse(sh, "a control character in the command");
    else
        shell_exec(sh, line);
}

// A new shell login on slot i: allocate its shell and start it. If there is no memory for it,
// say so and end the session.
static void session_start(unsigned i, ssh_session_t *ss) {
    if (!session_login_ok(i, ss))
        return;
    // a shell: secret (psram.md §3.3)
    ssh_shell_t *s = heap_zalloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*s));
    if (!s) {
        static const char msg[] = "out of memory: no shell for this session\r\n";
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "sshd: out of memory for session %u's shell",
                i + 1);
        ssh_session_write_err(ss, msg, (int)sizeof(msg) - 1);
        ssh_session_send_output(ss);
        ssh_session_disconnect(ss);
        return;
    }
    size_t key_len = ss->auth_key_len < sizeof(s->key) ? ss->auth_key_len : sizeof(s->key);
    memcpy(s->key, ss->auth_key, key_len);
    s->key_len = (uint16_t)key_len;
    s->uid = ss->auth_user;
    client_address(ss, s->from, sizeof(s->from));
    s->slot = (int)i;
    slot_shell[i] = s;
    // The login was valid a moment ago (session_login_ok()): its user is in the configuration.
    const char *user = config_user_name(settings(), ss->auth_user);
    s->exec = ss->exec;
    shell_bind(&s->sh, s->exec && !ss->pty ? &exec_io : &session_io, ss);
    shell_set_user(&s->sh, ss->auth_user, user ? user : "");
#if SOS_HAVE_FILES
    // The user's home, or "/" (no card, a card that isn't adopted: files_home_dir()).
    files_home_dir(shell_login_uid(&s->sh), shell_login_user(&s->sh), s->sh.cwd, sizeof(s->sh.cwd));
#endif
    set_who(s, i);
    if (s->exec) {                          // no greeting; messages from others at a terminal only
        s->sh.one_line = ss->pty;           // `ssh -t`
        if (ss->pty)
            session_register(s, i);         // first: the line may be `chat`
        exec_start(&s->sh, ss);
        return;
    }
    // "(key laptop)" with a comment, "(key 2)" without one: the label is already "key 2" then.
    char label[CONFIG_KEY_COMMENT_MAX + 16];
    key_label(s->key, s->key_len, label, sizeof(label));
    shell_greet(&s->sh);
    shell_printf(&s->sh, "logged in as %s (%s%s)\n", shell_login_user(&s->sh),
                 strncmp(label, "key ", 4) ? "key " : "", label);
#if SOS_HAVE_FILES
    if (ss->pty)                        // for people: not in the output of a piped `ssh -T`
        motd_show(&s->sh);
#endif
    shell_show_input(&s->sh);
    session_register(s, i);
    if (detach_count()) {
        shell_hide_input(&s->sh);
        if (list_detached(&s->sh, s, "detached: "))
            shell_printf(&s->sh, "attach with 'attach d<n>'\n");
        shell_show_input(&s->sh);
    }
}

// Tell a session's client why it ends, and end it: its shell has left the slot, or is about to be
// freed. A full-screen program's terminal goes back to its own screen first.
static void session_dismiss(ssh_session_t *ss, const shell_t *sh, const char *why) {
    ss->busy = false;                       // its closing waits for no shell of ours
    if (ss->exec)
        ss->exit_status = 255;              // as a lost connection
    if (sh && (!ss->exec || ss->pty)) {     // without a terminal the output is the command's alone
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "%s\r\n[%s]\r\n",
                         sh->job.key ? "\x1b[?1049l\x1b[?25h\x1b[?7h" : "", why);
        ssh_session_write(ss, msg, n);
        ssh_session_send_output(ss);
    }
    ssh_session_disconnect(ss);
}

// Carry out slot i's `attach`, now that its shell's pass has returned: the shell that ran it is
// freed and the one asked for takes the slot. What it names is checked again: a pass has gone by.
static void session_attach(unsigned i, ssh_session_t *ss) {
    int req = attach_request[i];
    attach_request[i] = 0;
    ssh_shell_t *self = slot_shell[i];
    if (self->ended)                        // root ends this session next pass: it takes none along
        return;
    ssh_shell_t *t = NULL;
    unsigned k = 0;
    if (req > 0) {
        t = detach_get((unsigned)req - 1);
    } else {
        k = (unsigned)-req - 1;
        t = k < SOS_SSH_MAX_SESSIONS && k != i ? slot_shell[k] : NULL;
        if (t && !detach_wanted(t))
            t = NULL;
    }
    if (!t || t->ended || !detach_login_matches(t, self->uid, self->key, self->key_len)) {
        shell_hide_input(&self->sh);
        shell_printf(&self->sh, "attach: it has gone in the meantime\n");
        shell_show_input(&self->sh);
        return;
    }
    char addr[48];
    client_address(ss, addr, sizeof(addr));
    if (req < 0) {                          // take over a session whose client may be gone
        char why[80];
        snprintf(why, sizeof(why), "taken over by a new login from %s", addr);
        chat_unregister(&t->sh);
        shell_left(&t->sh);                 // the key alone gives no root program
        slot_shell[k] = NULL;               // its session_id stays: no new shell starts there
        attach_request[k] = 0;
        session_dismiss(ssh_server_session(server, k), &t->sh, why);
    }
    session_end(i);                         // the shell that ran `attach`
    ss->busy = false;
    static const char erase[] = "\r\x1b[K"; // its prompt, drawn after the command
    ssh_session_write(ss, erase, (int)sizeof(erase) - 1);
    snprintf(t->from, sizeof(t->from), "%s", addr);
    slot_shell[i] = t;
    set_who(t, i);
    if (req > 0) {
        detach_attach(t, &session_io, ss, (int)i, time_us_64());
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sshd: session %u attached to d%d (%s)", i + 1,
                req, t->who);
    } else {
        t->slot = (int)i;
        shell_rebind(&t->sh, &session_io, ss);
        if (t->sh.job.key) {                    // a full-screen program redraws for this terminal
            shell_raw_key(&t->sh, KEY_ATTACHED);
        } else {
            shell_printf(&t->sh, "took over session %u\n", k + 1);
            shell_hide_input(&t->sh);
            shell_show_input(&t->sh);
        }
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sshd: session %u took over session %u (%s)",
                i + 1, k + 1, t->who);
    }
    session_register(t, i);
}

// Whether this key is still listed for this user: what a login stays valid for (a session's, a
// detached shell's). `key del`, `key del <n> <user>`, `user del` and `config reset` all end it.
static bool login_listed(uint16_t uid, const uint8_t *key, size_t len) {
    return ssh_login_valid(settings(), uid, key, len);
}

static bool may_sudo(const uint8_t *key, size_t len) {
    return ssh_login_may_sudo(settings(), key, len);
}

void sshd_stop(void) {
    if (!server)
        return;
    detach_free_all("the SSH server stopped");
    for (unsigned i = 0; i < server->max_sessions; i++) {
        session_end(i);
        session_ids[i] = 0;
        slot_admitted[i] = 0;
        end_request[i] = 0;
    }
    ssh_server_destroy(server);         // closes the connections and the listener
    server = NULL;
    loop_typing_check(LOOP_TYPING_SSH, NULL);
    hostkey_fingerprint[0] = '\0';
    log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sshd: stopped");
}

// Lets go of the shells of all sessions that are over. Before any new one starts: its place may be
// one they have left, and the tables of shells (SHELL_MAX_SHELLS, CHAT_MAX_PEERS) hold no more
// than there are places.
static void free_over_shells(void) {
    for (unsigned i = 0; i < server->max_sessions; i++) {
        const ssh_session_t *ss = ssh_server_session(server, i);
        if (ss->cstate != CS_CONNECT) {
            session_dropped(i);
            session_ids[i] = 0;
            slot_admitted[i] = 0;
        } else if (session_ids[i] != ss->session_id) {
            session_end(i);             // the slot's earlier login, if it had a shell
        }
    }
}

// Carry out root's `logout <n>`, outside every shell's step. By the session's id: the slot may be
// someone else's by now, and a connection that has dropped since takes its shell with it, which
// would be detached otherwise.
static void end_asked(void) {
    for (unsigned i = 0; i < server->max_sessions; i++) {
        uint32_t id = end_request[i];
        if (!id)
            continue;
        end_request[i] = 0;
        ssh_session_t *ss = ssh_server_session(server, i);
        const ssh_shell_t *s = slot_shell[i];
        if (ss->session_id == id && ss->cstate == CS_CONNECT)
            session_dismiss(ss, s ? &s->sh : NULL, "root ended this session");
        else if (ss->session_id == id)
            ssh_session_give_up(ss);
        if (session_ids[i] == id)
            session_end(i);
    }
}

bool sshd_end_all(const char *why) {
    if (!server)
        return false;
    for (unsigned i = 0; i < server->max_sessions; i++) {
        ssh_session_t *ss = ssh_server_session(server, i);
        const ssh_shell_t *s = slot_shell[i];
        if (ss->cstate == CS_CONNECT)
            session_dismiss(ss, s ? &s->sh : NULL, why);
        else
            ssh_session_give_up(ss);
    }
    ssh_server_service(server);
    for (unsigned i = 0; i < server->max_sessions; i++) {
        int state = ssh_server_session(server, i)->cstate;
        if (state == CS_CLOSING || state == CS_CONNECT)
            return true;
    }
    return false;
}

void sshd_poll(void) {
    if (!server)
        return;
    ssh_server_service(server);     // all wolfSSH work happens here, not in lwIP callbacks

    end_asked();
    free_over_shells();
    for (unsigned i = 0; i < server->max_sessions; i++) {
        ssh_session_t *ss = ssh_server_session(server, i);
        if (ss->cstate != CS_CONNECT) {
            if (ss->cstate == CS_CLOSING && ss->wait_reader &&      // its key is no longer listed, as below
                !login_listed(ss->auth_user, ss->auth_key, ss->auth_key_len))
                ssh_session_give_up(ss);
            continue;
        }
        if (ss->auth_key_len && !login_listed(ss->auth_user, ss->auth_key, ss->auth_key_len)) {
            // Its key is no longer listed for its user (`key del`, `key del <n> <user>`, `user
            // del`, `config reset`): the session ends now, shell or SFTP, and the shell is freed,
            // not detached: a login that's gone has nothing to come back to, as detach_poll()
            // rules for detached ones (#497, audit F120; the user's decision). A user taken off
            // a key that stays listed for another one leaves the other's sessions alone.
            char name[CONFIG_KEY_COMMENT_MAX + 16];
            snprintf(name, sizeof(name), "%s", slot_shell[i] ? slot_shell[i]->who : "");
            if (!name[0])
                snprintf(name, sizeof(name), "%s session %u", ss->sftp ? "SFTP" : "SSH", i + 1);
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "sshd: key no longer listed for its user, ending %s (session %u)", name, i + 1);
            session_end(i);
            ssh_session_disconnect(ss);
            ss->busy = false;
            continue;
        }
        // A root line of a key that may no longer `sudo`: the session ends, as for a key that is no
        // longer listed (docs/design/sudo.md §5.3).
        if (slot_shell[i] && shell_any_elevated(&slot_shell[i]->sh) &&
            !ssh_login_may_sudo(settings(), ss->auth_key, ss->auth_key_len)) {
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "sshd: key may no longer sudo, ending %s (session %u): it runs a root command",
                    slot_shell[i]->who, i + 1);
            session_end(i);
            ssh_session_disconnect(ss);
            ss->busy = false;
            continue;
        }
        if (slot_shell[i] && slot_shell[i]->sh.sudo_until_us &&     // given back, it asks again
            !ssh_login_may_sudo(settings(), ss->auth_key, ss->auth_key_len))
            shell_sudo_forget(&slot_shell[i]->sh);
        if (ss->sftp) {                     // served by the SSH server itself (no shell)
            if (session_ids[i] != ss->session_id) {
                session_ids[i] = ss->session_id;
                if (!session_login_ok(i, ss))
                    continue;
#if SOS_HAVE_FILES
                sdcard_mount(NULL);         // SFTP works on the SD card
#endif
            }
            continue;
        }
        if (session_ids[i] != ss->session_id) {
            free_over_shells();         // a `logout` in this very pass, too
            session_ids[i] = ss->session_id;
            session_start(i, ss);
        }
        ssh_shell_t *s = slot_shell[i];
        if (ss->resized) {                  // the client's window changed size (#670)
            ss->resized = false;
            if (s)
                shell_raw_key(&s->sh, KEY_RESIZED);
        }
        if (s) {
            session_poll_output[i] = 0;
            session_budget_cut[i] = session_line_waited[i] = false;
            uint32_t taken = ss->taken;
            loop_step_own(WAKE_SSH_IN(i));  // its own wakes don't end its steps
            shell_poll(&s->sh);
            loop_step_own(0);
            if (ss->taken != taken && ssh_session_input_ready(ss))
                loop_due_now();             // room for the input waiting behind what it read
            if (attach_request[i])
                session_attach(i, ss);
            s = slot_shell[i];
        }
        if (!s) {                           // no memory for it, or taken over: being disconnected
            ss->busy = false;
            continue;
        }
        if (s->exec) {
            if (ss->cstate != CS_CONNECT) {     // `exit`: it ends with the status exec_logout() gave
                loop_due_now();
                continue;
            }
            unsigned status;
            if (shell_exec_over(&s->sh, &status)) {
                if (status == SHELL_OK && ss->output_lost)
                    status = SHELL_FAILED;      // a cut file isn't a whole one
                ss->exit_status = (uint8_t)status;
                ss->wait_reader = true;
                ss->busy = false;
                ssh_session_disconnect(ss);     // once what it wrote has gone out
                loop_due_now();
                continue;
            }
        }
        if (s->exec && !ss->pty) {
            char drop[64];
            exec_read(ss, drop, sizeof(drop));
            ssh_session_send_output(ss);
            if (session_ready(ss, i))
                loop_wake(WAKE_SSH_ROOM(i));
            continue;                           // `busy` stays: its EOF ends nothing
        }
        chat_deliver(&s->sh);               // messages from the others, as far as they fit
        // The client's input is over (`ssh -T` with a script) and a question is open: nobody will
        // answer it, so it hears the end of input (#1155). The next pass goes on from there.
        if (ssh_session_input_ended(ss) && shell_input_ended(&s->sh))
            loop_due_now();
        // A client's EOF waits for the foreground command, and for an open question to hear it.
        ss->busy = shell_fg_busy(&s->sh) || s->sh.ask.fn != NULL;
        ssh_session_send_output(ss);        // everything the shell wrote, in as few packets as fit
        if (session_ready(ss, i))           // not a job's: the session's, after its poll; the
            loop_wake(WAKE_SSH_ROOM(i));    // room is back next pass, for a job that waits for it
    }
    detach_poll(time_us_64(), login_listed, may_sudo);
}

// --- attach ------------------------------------------------------------------------------------

// Attaching ends the shell that runs `attach`, its background jobs with it (session_attach()):
// the first `attach` with jobs says so (shell_jobs_warn()), as logout does.
#define ATTACH_KEEP ", or drop the connection to detach this shell too"

void sshd_attach(shell_t *sh, const char *arg) {
    ssh_shell_t *self = shell_of(sh);
    if (!self) {
        shell_eprintf(sh, "attach: SSH sessions only\n");
        shell_job_failed(sh);
        return;
    }
    if (self->slot < 0) {
        shell_eprintf(sh, "attach: this shell is detached\n");
        shell_job_failed(sh);
        return;
    }
    if (!arg) {
        unsigned shown = list_detached(sh, self, "");
        for (unsigned k = 0; k < SOS_SSH_MAX_SESSIONS; k++) {
            const ssh_shell_t *t = slot_shell[k];
            if (!t || t == self || !detach_wanted(t) ||
                !detach_login_matches(t, self->uid, self->key, self->key_len))
                continue;
            shell_printf(sh, "%-3u %-36s on session %u from %s, %s\n", k + 1,
                         shell_last_command(&t->sh), k + 1, t->from, detach_state(t));
            shown++;
        }
        if (!shown)
            shell_eprintf(sh, "attach: no detached shells of yours\n");
        return;
    }
    if (shell_output_piped(sh)) {
        shell_eprintf(sh, "attach: it moves the whole session: not in a pipe or a script\n");
        shell_job_failed(sh);
        return;
    }
    char *end;
    if (arg[0] == 'd') {
        unsigned long n = strtoul(arg + 1, &end, 10);
        const ssh_shell_t *t = n >= 1 && n <= SOS_SSH_MAX_DETACHED && !*end && arg[1]
                                   ? detach_get((unsigned)n - 1) : NULL;
        if (!t || !detach_login_matches(t, self->uid, self->key, self->key_len)) {
            shell_eprintf(sh, "attach: no detached shell %s of yours ('attach' lists them)\n", arg);
            shell_job_failed(sh);
            return;
        }
        if (shell_jobs_warn(sh, "attach", ATTACH_KEEP))
            return;
        attach_request[self->slot] = (int)n;
        return;
    }
    unsigned long k = strtoul(arg, &end, 10);
    const ssh_shell_t *t = k >= 1 && k <= SOS_SSH_MAX_SESSIONS && !*end ? slot_shell[k - 1] : NULL;
    if (t == self) {
        shell_eprintf(sh, "attach: that is this session\n");
        shell_job_failed(sh);
    } else if (!t || !detach_login_matches(t, self->uid, self->key, self->key_len)) {
        shell_eprintf(sh, "attach: '%s' is neither d<n> nor a session of yours ('attach' lists "
                          "them)\n", arg);
        shell_job_failed(sh);
    } else if (!detach_wanted(t)) {
        shell_eprintf(sh, "attach: session %lu has nothing to keep\n", k);
        shell_job_failed(sh);
    } else if (!shell_jobs_warn(sh, "attach", ATTACH_KEEP)) {
        attach_request[self->slot] = -(int)k;
    }
}

void sshd_logout(shell_t *sh, const char *arg) {
    if (!shell_require_root(sh))
        return;
    bool kept = arg[0] == 'd';
    const char *digits = arg + kept;
    char *end = NULL;
    unsigned long n = *digits >= '1' && *digits <= '9' ? strtoul(digits, &end, 10) : 0;
    char by[LOG_LINE_MAX / 2], why[64] = "";
    ssh_shell_t *s = NULL;
    ssh_session_t *ss = NULL;
    if (!n || *end)
        snprintf(why, sizeof(why), "a session's number: <n>, or d<n> for a detached one");
    else if (kept && (n > SOS_SSH_MAX_DETACHED || !(s = detach_get((unsigned)n - 1))))
        snprintf(why, sizeof(why), "no detached session d%lu", n);
    else if (!kept && (!server || n > server->max_sessions ||
                       (ss = ssh_server_session(server, (unsigned)n - 1))->cstate == CS_NONE))
        snprintf(why, sizeof(why), "no session %lu", n);
    else if (!kept)
        s = slot_shell[n - 1];
    if (why[0]) {
        shell_eprintf(sh, "logout: %s ('ssh' lists them)\n", why);
        shell_job_failed(sh);
        return;
    }
    if (s && sh == &s->sh) {
        shell_eprintf(sh, "logout: that is this session: 'logout' alone ends it\n");
        shell_job_failed(sh);
        return;
    }
    if (ss && ss->cstate != CS_CONNECT && !(ss->cstate == CS_CLOSING && ss->wait_reader)) {
        shell_eprintf(sh, "logout: session %lu %s\n", n, ss->cstate == CS_CLOSING
                      ? "is ending already" : "hasn't logged in yet; it has 30 s at most");
        shell_job_failed(sh);
        return;
    }
    const char *user = "?", *what = "detached session d";
    if (s) {
        s->ended = true;
        user = shell_login_user(&s->sh);
    }
    if (ss) {
        end_request[n - 1] = ss->session_id;
        user = config_user_name(settings(), ss->auth_user);
        what = ss->sftp ? "SFTP session " : "session ";
    }
    shell_by(sh, by, sizeof(by));
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "sshd: %s%lu of %s ended by %s", what, n,
            user ? user : "?", by);
    shell_printf(sh, "logout: ending %s's %s%lu\n", user ? user : "?", what, n);
    loop_due_now();
}

void sshd_attach_values(shell_t *sh, shell_value_fn fn, void *arg) {
    const ssh_shell_t *self = shell_of(sh);
    if (!self || self->slot < 0)
        return;
    char label[8];
    for (unsigned n = 0; n < SOS_SSH_MAX_DETACHED; n++) {
        const ssh_shell_t *d = detach_get(n);
        if (d && detach_login_matches(d, self->uid, self->key, self->key_len)) {
            snprintf(label, sizeof(label), "d%u", n + 1);
            fn(label, shell_last_command(&d->sh), arg);
        }
    }
    for (unsigned k = 0; k < SOS_SSH_MAX_SESSIONS; k++) {
        const ssh_shell_t *t = slot_shell[k];
        if (t && t != self && detach_wanted(t) &&
            detach_login_matches(t, self->uid, self->key, self->key_len)) {
            snprintf(label, sizeof(label), "%u", k + 1);
            fn(label, shell_last_command(&t->sh), arg);
        }
    }
}

void sshd_who_detached(shell_t *sh) {
    uint64_t now = time_us_64();
    for (unsigned n = 0; n < SOS_SSH_MAX_DETACHED; n++) {
        const ssh_shell_t *d = detach_get(n);
        if (!d)
            continue;
        char t[16];
        duration(t, sizeof(t), now - d->detached_us);
        shell_printf(sh, "  d%u %-24s (detached %s)\n", n + 1, d->who, t);
    }
}

unsigned sshd_detached_number(const shell_t *sh) {
    for (unsigned n = 0; n < SOS_SSH_MAX_DETACHED; n++)
        if (detach_get(n) && &detach_get(n)->sh == sh)
            return n + 1;
    return 0;
}

void sshd_status(shell_t *sh) {
    if (!server) {
        shell_printf(sh, "sshd: not running\n");
        return;
    }
    unsigned in_use = 0;
    for (unsigned i = 0; i < server->max_sessions; i++)
        if (ssh_server_session(server, i)->cstate != CS_NONE)
            in_use++;

    shell_printf(sh, "host key:  %s %s\n", SSH_KEY_TYPE, hostkey_fingerprint);
    shell_printf(sh, "sessions:  %u of %u in use, %lu refused (all busy)\n",
                 in_use, server->max_sessions, (unsigned long)server->rejected_busy);
    shell_printf(sh, "limits:    %lu refused (address penalized), %lu dropped before login (slots full)\n",
                 (unsigned long)server->rejected_penalty, (unsigned long)server->dropped_stale);
    shell_printf(sh, "logins:    %lu, last handshake %lu ms\n",
                 (unsigned long)server->logins,
                 (unsigned long)(server->last_handshake_us / 1000));
    shell_printf(sh, "ssh work:  %lu calls, %llu ms total, longest %lu ms\n",
                 (unsigned long)server->work_calls,
                 (unsigned long long)(server->work_us_total / 1000),
                 (unsigned long)(server->work_us_max / 1000));

    for (unsigned i = 0; i < server->max_sessions; i++) {
        ssh_session_t *ss = ssh_server_session(server, i);
        if (ss->cstate == CS_NONE)
            continue;
        char who[64] = "-";
        ip_addr_t ip;
        uint16_t port;
        if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK) {
            char ipstr[IPADDR_STRLEN_MAX];
            ipaddr_ntoa_r(&ip, ipstr, sizeof(ipstr));
            char login[sizeof(ss->login)];
            printable_name(login, ss->login);
            snprintf(who, sizeof(who), "%s@%s:%u", login[0] ? login : "?", ipstr, port);
        }
        uint64_t secs = (time_us_64() - ss->accept_start_us) / 1000000;
        shell_printf(sh, "  %c %u  %-36s %-10s %-5s %llum%02llus\n",
                     slot_shell[i] && sh == &slot_shell[i]->sh ? '*' : ' ', i + 1, who,
                     ssh_server_connection_state_name(ss->cstate), ss->sftp ? "sftp" : "shell",
                     secs / 60, secs % 60);
        // Its receive windows (a shell keeps the initial ones, SFTP grows them) and its input.
        shell_printf(sh, "       windows: tcp %lu, ssh %lu; in %lu bytes, %lu refused (input full)\n",
                     (unsigned long)ss->tcp_wnd, (unsigned long)ss->ssh_wnd,
                     (unsigned long)ss->rx_bytes, (unsigned long)ss->rx_refused);
    }

    // Detached shells: what they run only to the console and to the same user with the same key.
    const ssh_shell_t *self = shell_of(sh);
    uint64_t now = time_us_64();
    for (unsigned n = 0; n < SOS_SSH_MAX_DETACHED; n++) {
        const ssh_shell_t *d = detach_get(n);
        if (!d)
            continue;
        char t[16], label[CONFIG_KEY_COMMENT_MAX + 16], name[sizeof(d->who) + sizeof(label) + 4];
        duration(t, sizeof(t), now - d->detached_us);
        key_label(d->key, d->key_len, label, sizeof(label));
        snprintf(name, sizeof(name), "%s (%s)", d->who, label);     // the user, the key's label
        bool mine = shell_is_root(sh) ||
                    (self && detach_login_matches(d, self->uid, self->key, self->key_len));
        shell_printf(sh, "    d%u %-36s %-10s %-5s %s%s", n + 1, name, "detached", t,
                     detach_state(d), mine ? "  " : "");
        const char *command = mine ? shell_last_command(&d->sh) : "";
        for (char piece[64]; termtext_piece(piece, sizeof(piece), &command);)
            shell_printf(sh, "%s", piece);      // root reads others'
        shell_printf(sh, "\n");
    }
}

bool sshd_info(sshd_info_t *info) {
    *info = (sshd_info_t){0};
    if (!server)
        return false;
    for (unsigned i = 0; i < server->max_sessions; i++)
        if (ssh_server_session(server, i)->cstate != CS_NONE)
            info->sessions++;
    info->fingerprint = hostkey_fingerprint;
    info->key_type = SSH_KEY_TYPE;
    info->max_sessions = server->max_sessions;
    info->refused_busy = server->rejected_busy;
    info->refused_penalty = server->rejected_penalty;
    info->dropped_stale = server->dropped_stale;
    info->logins = server->logins;
    info->detached = detach_count();
    return true;
}

bool sshd_session(unsigned i, sshd_session_info_t *info) {
    *info = (sshd_session_info_t){0};
    if (!server || i >= server->max_sessions)
        return false;
    ssh_session_t *ss = ssh_server_session(server, i);
    if (ss->cstate == CS_NONE)
        return false;
    ip_addr_t ip;
    uint16_t port;
    if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK) {
        char ipstr[IPADDR_STRLEN_MAX];
        ipaddr_ntoa_r(&ip, ipstr, sizeof(ipstr));
        snprintf(info->address, sizeof(info->address), "%s:%u", ipstr, port);
    }
    char login[sizeof(ss->login)];
    printable_name(login, ss->login);
    snprintf(info->login, sizeof(info->login), "%s", login);
    info->state = ssh_server_connection_state_name(ss->cstate);
    info->sftp = ss->sftp;
    info->seconds = (uint32_t)((time_us_64() - ss->accept_start_us) / 1000000);
    return true;
}

bool sshd_client(const shell_t *sh, uint32_t *from, uint32_t *to, uint64_t *since_us) {
    const ssh_shell_t *s = shell_of(sh);
    if (!s || s->slot < 0 || !server)
        return false;
    const ssh_session_t *ss = ssh_server_session(server, (unsigned)s->slot);
    *since_us = ss->accept_start_us;
    return ssh_session_ends(ss, from, to);
}
