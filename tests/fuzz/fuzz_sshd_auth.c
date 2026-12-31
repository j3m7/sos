// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/ssh/sshd.c: what SOS does with what an SSH client sends before and at login. Anyone who
// can reach port 22 sends the login name and the public keys it offers; the name is shown later
// (`ssh`, `who`, Lua's sos.ssh), and the key a login was made with names the session.
//
// sshd.c is included, so its static functions run as the firmware runs them, behind stand-ins
// for pico-sshd's server and session functions, lwIP, the shell and chat (defined here) and
// for wolfSSH's header (tests/stubs/sshd). pico-sshd.h itself is the real one, so the session
// structure is the firmware's. Input: the users (a count, then a name for each), the trusted keys
// (a count, then a length, the blob, a comment and the users it is listed for, for each), then a
// list of steps:
//   - an authentication request: a type byte, the login name and a key blob, given to the
//     auth_cb that sshd_start() handed the server, as pico-sshd's user_auth_cb calls it. It
//     must accept exactly a public-key request whose name is a user's (root or one of the
//     table, compared by length) and whose key is listed for that user, byte for byte (checked
//     here with its own loops), and nothing else, and tell an unknown name from an unlisted
//     key;
//   - a login: a session in a slot gets the login name, and the key and user the application's
//     auth_verified_cb makes of them (as pico-sshd's user_auth_result_cb records them: the same
//     decision, so it must agree with the check above, but the last session is kept for root), or
//     sometimes a key and user no check made, and sshd_poll() starts its shell and registers it
//     with chat; then sshd_session() and sshd_status() show it. What reaches chat and the session
//     info must be terminated and printable;
//   - sshd_fingerprint() over a key blob: "SHA256:" and 43 characters of base64.
// Every buffer comes from the input at its exact size, so ASan sees a read past it.

// On a 64-bit host size_t is wider than uint32_t and uint64_t is a long, not the board's long
// long: warnings about sshd.c's conversions and formats here aren't the firmware's (its build
// checks them with the board's types), so they're off for sshd.c alone.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wformat"
#include "../../src/ssh/sshd.c"  // NOLINT(bugprone-suspicious-include): see above
#pragma GCC diagnostic pop

#include <stdlib.h>

#include "fuzz.h"

// --- stand-ins ------------------------------------------------------------------------------------

static sos_config_t cfg;
static ssh_server_t the_server;
static ssh_session_t sessions[SOS_SSH_MAX_SESSIONS];
static uint64_t now;

const sos_config_t *settings(void) { return &cfg; }
uint64_t time_us_64(void) { return now; }

// tests/test_sshd_keydel.c includes this file and reads these: the last line logged, the
// sessions disconnected, and whether a shell is worth keeping (detaching). The fuzz target itself
// never reads the count (clang's -Wunused-but-set-global, #1129).
static char stub_log[256];
__attribute__((unused)) static unsigned stub_disconnects;
__attribute__((unused)) static unsigned stub_server_lines;     // pico-sshd's own, through log_cb()
static bool stub_disconnected[SOS_SSH_MAX_SESSIONS];
static bool stub_worth_keeping;
// What shells were told (shell_printf) and the last name and slot chat was given.
static bool stub_piped;                 // shell_output_piped()'s answer
bool shell_output_piped(const shell_t *sh) { (void)sh; return stub_piped; }
__attribute__((unused)) static char stub_printed[4096];
__attribute__((unused)) static char stub_eprinted[1024];       // what went to stderr
__attribute__((unused)) static const char *stub_last_command = "";   // a shell's last command line
__attribute__((unused)) static char stub_chat_name[CONFIG_USER_NAME_MAX + 1];
__attribute__((unused)) static unsigned stub_chat_slot;

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(stub_log, sizeof(stub_log), fmt, ap);
    va_end(ap);
}
void log_vmsg_prefixed(int priority, const char *prefix, const char *fmt, va_list ap) {
    (void)priority; (void)prefix; (void)fmt; (void)ap;
    stub_server_lines++;
}

ssh_server_t *ssh_server_new(unsigned max_sessions, size_t rxbuf_size, size_t txbuf_size) {
    (void)rxbuf_size; (void)txbuf_size;
    memset(&the_server, 0, sizeof(the_server));
    memset(sessions, 0, sizeof(sessions));
    the_server.sessions = sessions;
    the_server.max_sessions = max_sessions;
    the_server.port = 22;
    for (unsigned i = 0; i < max_sessions; i++) {
        sessions[i].server = &the_server;
        sessions[i].index = i;
    }
    the_server.banner = "pico-sshd";          // the real one's default
    return &the_server;
}
int ssh_server_add_priv_key(ssh_server_t *st, int type, const uint8_t *key, uint32_t key_len) {
    (void)st; (void)type; (void)key; (void)key_len;
    return 0;
}
bool ssh_server_start(ssh_server_t *st) { (void)st; return true; }
void ssh_server_destroy(ssh_server_t *st) { (void)st; }
void ssh_server_service(ssh_server_t *st) { (void)st; }
ssh_session_t *ssh_server_session(ssh_server_t *st, unsigned index) {
    if (index >= st->max_sessions)
        abort();
    return &st->sessions[index];
}
const char *ssh_server_connection_state_name(enum ssh_connection_state state) {
    return state == CS_CONNECT ? "connected" : "other";
}
int ssh_session_read(ssh_session_t *ss, char *buf, int length) {
    (void)ss; (void)buf; (void)length;
    return 0;
}
int ssh_session_read_now(ssh_session_t *ss, char *buf, int length) { return ssh_session_read(ss, buf, length); }
bool ssh_session_drop_to(ssh_session_t *ss, char c) { (void)ss; (void)c; return false; }
int ssh_session_write(ssh_session_t *ss, const char *buf, int length) {
    (void)ss; (void)buf;
    return length;
}
static int stub_err_written __attribute__((unused));    // bytes said as messages; test_sshd_attach.c, which has this file in it, reads it
static bool stub_err_full;
int ssh_session_write_err(ssh_session_t *ss, const char *buf, int length) {
    (void)ss; (void)buf;
    stub_err_written += length;
    return stub_err_full ? 0 : length;
}
int ssh_session_write_space(ssh_session_t *ss) { (void)ss; return 1024; }
bool ssh_session_output_backlog(ssh_session_t *ss) { (void)ss; return false; }
bool ssh_session_input_ready(const ssh_session_t *ss) { (void)ss; return false; }
bool ssh_session_input_ended(const ssh_session_t *ss) { (void)ss; return false; }
bool ssh_session_input_waiting(const ssh_session_t *ss, bool decrypted_only) {
    (void)ss;
    (void)decrypted_only;
    return false;
}
void ssh_session_send_output(ssh_session_t *ss) { (void)ss; }
err_t ssh_session_disconnect(ssh_session_t *ss) {
    stub_disconnects++;
    if (ss->index < SOS_SSH_MAX_SESSIONS)
        stub_disconnected[ss->index] = true;
    return ERR_OK;
}
err_t ssh_session_get_client_ip(const ssh_session_t *ss, ip_addr_t *ip, uint16_t *port) {
    *ip = ss->remote_ip;
    *port = 50000;
    return ERR_OK;
}
bool ssh_session_ends(const ssh_session_t *ss, uint32_t *client, uint32_t *ours) {
    *client = ss->remote_ip.addr;
    *ours = 1;
    return true;
}
char *ipaddr_ntoa_r(const ip_addr_t *addr, char *buf, int buflen) {
    uint32_t a = addr->addr;
    snprintf(buf, (size_t)buflen, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    return buf;
}

// No ASN.1 in the host wolfCrypt: the host key's fingerprint stays "(unknown)", which this
// target doesn't look at (the host key is the board's own, not input).
int wc_Ed25519PrivateKeyDecode(const byte *input, word32 *inOutIdx, ed25519_key *key, word32 inSz) {
    (void)input; (void)inOutIdx; (void)key; (void)inSz;
    return -1;
}

static void check_text(const char *s, size_t max) {
    size_t n = strnlen(s, max + 1);
    if (n > max)
        abort();
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 && s[i] != '\n')
            abort();
}

// The shells in chat, and the most there were at once: the real table has a place for each.
#define STUB_CHAT_N 16
static const shell_t *stub_chat_on[STUB_CHAT_N];
__attribute__((unused)) static unsigned stub_chat_most;

bool chat_register(shell_t *sh, unsigned slot, const char *name, const char *from) {
    unsigned on = 0, hole = STUB_CHAT_N;
    for (unsigned i = 0; i < STUB_CHAT_N; i++) {
        if (stub_chat_on[i] == sh)
            stub_chat_on[i] = NULL;
        if (stub_chat_on[i])
            on++;
        else if (hole == STUB_CHAT_N)
            hole = i;
    }
    if (hole == STUB_CHAT_N)
        abort();
    stub_chat_on[hole] = sh;
    if (++on > stub_chat_most)
        stub_chat_most = on;
    if (slot < 1 || slot > SOS_SSH_MAX_SESSIONS)
        abort();
    // The name is the session's user, which has the rules of a user's name.
    if (!name[0] || strlen(name) > CONFIG_USER_NAME_MAX ||
        strnlen(from, 48) >= 48)
        abort();
    snprintf(stub_chat_name, sizeof(stub_chat_name), "%s", name);
    stub_chat_slot = slot;
    return true;
}
void chat_unregister(shell_t *sh) {
    for (unsigned i = 0; i < STUB_CHAT_N; i++)
        if (stub_chat_on[i] == sh)
            stub_chat_on[i] = NULL;
}
void chat_deliver(shell_t *sh) { (void)sh; }
void shell_bind(shell_t *sh, const shell_io_t *io, void *ctx) {
    memset(sh, 0, sizeof(*sh));
    sh->io = io;
    sh->ctx = ctx;
}
void shell_set_user(shell_t *sh, uint16_t uid, const char *name) {
    sh->login_uid = uid;
    snprintf(sh->login_user, sizeof(sh->login_user), "%s", name);
}
void shell_greet(shell_t *sh) { (void)sh; }
// `ssh board <command>`: the line it was given, and whether it has ended, with which status.
__attribute__((unused)) static const char *stub_command;
static char stub_exec_line[300], stub_exec_refused[128];
static bool stub_exec_over;
static unsigned stub_exec_status;
__attribute__((unused)) static unsigned stub_given_up;
void ssh_session_give_up(ssh_session_t *ss) {
    stub_given_up += ss->wait_reader;
    ss->wait_reader = false;
}
const char *ssh_session_command(ssh_session_t *ss) { (void)ss; return stub_command; }
void shell_exec(shell_t *sh, const char *line) {
    (void)sh;
    snprintf(stub_exec_line, sizeof(stub_exec_line), "%s", line);
}
void shell_exec_refuse(shell_t *sh, const char *why) {
    (void)sh;
    snprintf(stub_exec_refused, sizeof(stub_exec_refused), "%s", why);
}
bool shell_exec_over(const shell_t *sh, unsigned *status) {
    (void)sh;
    *status = stub_exec_status;
    return stub_exec_over;
}
__attribute__((unused)) static void (*stub_shell_poll)(shell_t *sh);   // a test's: what a shell does
void shell_poll(shell_t *sh) {
    if (stub_shell_poll)
        stub_shell_poll(sh);
}
void shell_job_ready(shell_t *sh) { (void)sh; }  // the main loop's sleep (#1079): none here
bool shell_busy(const shell_t *sh) { (void)sh; return false; }
bool shell_fg_busy(const shell_t *sh) { (void)sh; return false; }
bool shell_input_ended(shell_t *sh) { (void)sh; return false; }
void shell_end_background(shell_t *sh, const char *why) { (void)sh; (void)why; }
__attribute__((unused)) static void (*stub_shell_left)(shell_t *sh);    // a test's: told of a drop
void shell_left(shell_t *sh) {
    if (stub_shell_left)
        stub_shell_left(sh);
}
bool shell_any_elevated(const shell_t *sh) { return sh->job.elevated; }
bool shell_jobs_warn(shell_t *sh, const char *who, const char *rest) {
    (void)sh; (void)who; (void)rest;
    return false;
}
__attribute__((unused)) static void (*stub_shell_end)(shell_t *sh);     // and of a shell's end
void shell_end(shell_t *sh) {
    if (stub_shell_end)
        stub_shell_end(sh);
}
void shell_forget(shell_t *sh) { (void)sh; }
void shell_rebind(shell_t *sh, const shell_io_t *io, void *ctx) {
    sh->io = io;
    sh->ctx = ctx;
}
bool shell_worth_keeping(const shell_t *sh) { (void)sh; return stub_worth_keeping; }
const char *shell_last_command(const shell_t *sh) { (void)sh; return stub_last_command; }
void shell_hide_input(shell_t *sh) { (void)sh; }
void shell_show_input(shell_t *sh) { (void)sh; }
void shell_raw_key(shell_t *sh, int key) { (void)sh; (void)key; }
void shell_attached(shell_t *sh) { (void)sh; }
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    check_text(line, sizeof(line) - 1);         // what `ssh` prints of a client's login name
    size_t used = strlen(stub_printed);
    snprintf(stub_printed + used, sizeof(stub_printed) - used, "%s", line);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {     // attach's messages: checked alike
    (void)sh;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    check_text(line, sizeof(line) - 1);
    size_t used = strlen(stub_eprinted);
    snprintf(stub_eprinted + used, sizeof(stub_eprinted) - used, "%s", line);
}
void shell_job_failed(shell_t *sh) { (void)sh; }
bool shell_require_root(shell_t *sh) {
    if (!shell_is_root(sh))
        shell_eprintf(sh, "root only\n");
    return shell_is_root(sh);
}
void shell_by(const shell_t *sh, char *out, size_t len) { snprintf(out, len, "%s", sh->login_user); }
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
// SFTP's file functions (ssh/sftp_fs.h): what the last SFTP step named, for test_sshd_keydel.c,
// which includes this file and reads them. The fuzz program itself only sets them.
__attribute__((unused)) static bool stub_sftp_serving, stub_sftp_valid;
__attribute__((unused)) static uint16_t stub_sftp_uid;
void sftp_fs_serving(uint16_t uid, bool login_valid) {
    stub_sftp_serving = true;
    stub_sftp_uid = uid;
    stub_sftp_valid = login_valid;
}
void sftp_fs_serving_end(void) { stub_sftp_serving = false; }

// files_cred_own() (files/files.h): root's for root, otherwise a record of the user's own; the
// table never fills here (test_cred.c tests a full one).
const fs_cred_t *files_cred_own(uint16_t uid) {
    static fs_cred_t c;
    c = (fs_cred_t){ .uid = uid, .gid = uid,
                     .flags = shell_user_is_root(uid) ? FS_CRED_ROOT : 0 };
    return &c;
}
// files_home_dir() (files/files.h): no card here, so "/" for everyone.
void files_home_dir(uint16_t uid, const char *name, char *out, size_t cap) {
    (void)uid;
    (void)name;
    snprintf(out, cap, "/");
}
// motd_show() (files/motd.h; test_motd.c tests it).
void motd_show(shell_t *sh) { shell_printf(sh, "(motd)\n"); }
void sftp_fs_set_change_hook(sftp_fs_change_fn fn) { (void)fn; }
void script_host_forget(shell_t *sh) { (void)sh; }
void native_forget(shell_t *sh) { (void)sh; }
// Each session's shell is on the heap (HEAP_SHELL): calloc, so ASan sees leaks and overruns.
void *heap_alloc(heap_tag_t tag, size_t n) { (void)tag; return malloc(n); }
void *heap_zalloc(heap_tag_t tag, size_t n) { (void)tag; return calloc(1, n); }
void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    (void)cls;
    return heap_alloc(tag, n);
}
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    (void)cls;
    return heap_zalloc(tag, n);
}
void *heap_alloc_bulk_unreserved(heap_tag_t tag, size_t n) {
    return heap_alloc(tag, n);
}
void heap_release(heap_tag_t tag, void *p) { (void)tag; free(p); }

// --- input ----------------------------------------------------------------------------------------

// n bytes from the input in a buffer of exactly n (at least 1, so malloc never returns NULL for
// a valid length). The caller frees it.
static uint8_t *take(const uint8_t **data, size_t *size, size_t n, size_t *got) {
    if (n > *size)
        n = *size;
    uint8_t *p = malloc(n ? n : 1);
    if (!p)
        abort();
    memcpy(p, *data, n);
    *data += n;
    *size -= n;
    *got = n;
    return p;
}

// The uid of the user the name (len bytes, no terminator) is, or -1: by its length, with loops of
// its own (not ssh_login_check()'s).
static int name_uid(const uint8_t *name, size_t len) {
    if (len == 4 && !memcmp(name, "root", 4))
        return 0;
    for (unsigned i = 0; i < cfg.user_count; i++)
        if (strlen(cfg.users[i].name) == len && !memcmp(cfg.users[i].name, name, len))
            return cfg.users[i].uid;
    return -1;
}

static bool listed(const uint8_t *blob, size_t len, int uid) {
    for (unsigned i = 0; uid >= 0 && i < cfg.key_count; i++)
        if (cfg.keys[i].len == len && !memcmp(cfg.keys[i].blob, blob, len))
            for (unsigned j = 0; j < cfg.keys[i].uid_count; j++)
                if (cfg.keys[i].uids[j] == uid)
                    return true;
    return false;
}

// Whether a login as `uid` may have a session: root always, any other user only while it leaves
// one that no user but root holds.
static bool room_for(int uid) {
    unsigned others = 0;
    for (unsigned i = 0; i < SOS_SSH_MAX_SESSIONS; i++)
        if (sessions[i].auth_key_len && sessions[i].auth_user &&
            (sessions[i].cstate == CS_ACCEPT || sessions[i].cstate == CS_CONNECT))
            others++;
    return uid == 0 || others < SOS_SSH_MAX_SESSIONS - 1;
}

static void read_keys(const uint8_t **data, size_t *size) {
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_count = fuzz_byte(data, size) % (CONFIG_MAX_USERS + 1);
    for (unsigned i = 0; i < cfg.user_count; i++) {
        config_user_t *u = &cfg.users[i];
        u->uid = (uint16_t)(CONFIG_UID_FIRST + i);
        unsigned nlen = 1 + fuzz_byte(data, size) % CONFIG_USER_NAME_MAX;
        for (unsigned j = 0; j < nlen; j++) {                       // as config_check_username()
            static const char chars[] = "abcdefghijklmnopqrstuvwxyz0123456789_-";
            u->name[j] = chars[fuzz_byte(data, size) % (sizeof(chars) - 1)];
        }
    }
    cfg.key_count = fuzz_byte(data, size) % (CONFIG_MAX_KEYS + 1);
    for (unsigned i = 0; i < cfg.key_count; i++) {
        config_key_t *k = &cfg.keys[i];
        k->len = (uint16_t)(1 + fuzz_byte(data, size) % CONFIG_KEY_BLOB_MAX);
        for (unsigned j = 0; j < k->len; j++)
            k->blob[j] = fuzz_byte(data, size);
        unsigned clen = fuzz_byte(data, size) % (CONFIG_KEY_COMMENT_MAX + 1);
        for (unsigned j = 0; j < clen; j++)                         // the greeting shows it
            k->comment[j] = (char)(0x20 + fuzz_byte(data, size) % 0x5f);
        k->uid_count = (uint8_t)(1 + fuzz_byte(data, size) % CONFIG_KEY_USERS_MAX);
        for (unsigned j = 0; j < k->uid_count; j++) {
            unsigned pick = fuzz_byte(data, size) % (cfg.user_count + 1u);
            k->uids[j] = pick ? cfg.users[pick - 1].uid : 0;        // 0: root
        }
        // No blob twice, as a record must be (users_valid_keys(); config_key_add() merges a key
        // added again): a second copy would be one listed() finds and the server never reaches.
        for (unsigned j = 0; j < i; j++)
            if (cfg.keys[j].len == k->len && !memcmp(cfg.keys[j].blob, k->blob, k->len)) {
                memset(k, 0, sizeof(*k));
                cfg.key_count--;
                i--;
                break;
            }
    }
}

// A key the client offers: often a trusted one, possibly cut short or changed in one byte, so
// the matching gets near-misses as well as random keys.
static uint8_t *take_key(const uint8_t **data, size_t *size, size_t *len) {
    uint8_t how = fuzz_byte(data, size);
    if (cfg.key_count && (how & 0x80)) {
        const config_key_t *k = &cfg.keys[(how & 0x7f) % cfg.key_count];
        size_t n = k->len;
        uint8_t edit = fuzz_byte(data, size);
        if (edit & 0x80)
            n -= n ? (edit & 0x0f) % (n + 1) : 0;               // shorter
        uint8_t *p = malloc(n ? n : 1);
        if (!p)
            abort();
        memcpy(p, k->blob, n);
        if (n && (edit & 0x40))
            p[edit % n] ^= (uint8_t)(1 + (edit & 0x0f));         // one byte changed
        *len = n;
        return p;
    }
    return take(data, size, fuzz_byte(data, size) % (SSH_AUTH_KEY_MAX + 16), len);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    read_keys(&data, &size);
    static const uint8_t no_key[1];
    if (!sshd_start(no_key, sizeof(no_key)) || !server || !server->auth_cb)
        abort();
    now = 1000000000;
    uint32_t next_id = 1;

    for (unsigned steps = 0; size && steps < 32; steps++) {
        uint8_t step = fuzz_byte(&data, &size);
        size_t login_len, key_len;
        uint8_t *login = take(&data, &size, fuzz_byte(&data, &size) % 64, &login_len);
        uint8_t *key = take_key(&data, &size, &key_len);
        switch (step % 3) {
        case 0: {                       // a user authentication request
            int type = (step & 0x80) ? (step >> 3) & 0x1f : WOLFSSH_USERAUTH_PUBLICKEY;
            const byte *k = (step & 0x40) ? NULL : key;
            int r = server->auth_cb(server->auth_cb_ctx, login, (word32)login_len, k,
                                    (word32)key_len, type);
            int uid = name_uid(login, login_len);
            bool want = type == WOLFSSH_USERAUTH_PUBLICKEY && k && listed(key, key_len, uid);
            if ((r == WOLFSSH_USERAUTH_SUCCESS) != want)
                abort();
            // An unknown name and an unlisted key are told apart for the log only.
            if (type == WOLFSSH_USERAUTH_PUBLICKEY && k && !want &&
                r != (uid < 0 ? WOLFSSH_USERAUTH_INVALID_USER : WOLFSSH_USERAUTH_INVALID_PUBLICKEY))
                abort();
            break;
        }
        case 1: {                       // a login in a slot, then sshd_poll() serves it
            ssh_session_t *ss = &sessions[(step >> 2) % SOS_SSH_MAX_SESSIONS];
            ss->cstate = (step & 0x80) ? CS_ACCEPT : CS_CONNECT;
            ss->sftp = step & 0x40;
            ss->session_id = next_id++;
            ss->remote_ip.addr = (uint32_t)step * 0x01010101u;
            ss->accept_start_us = now - (uint64_t)step * 1000000;
            // pico-sshd: strncpy() of wolfSSH's user name, terminated in the last byte.
            size_t n = login_len < sizeof(ss->login) - 1 ? login_len : sizeof(ss->login) - 1;
            memset(ss->login, 0, sizeof(ss->login));
            memcpy(ss->login, login, n);
            // user_auth_result_cb: asks the application, and records the key and the user it
            // names, if it lets the login through and the key fits.
            ss->auth_key_len = 0;
            ss->auth_user = 0;
            uint16_t user = 0;
            bool fits = key_len <= sizeof(ss->auth_key);
            int uid = name_uid(login, login_len);
            bool want = fits && listed(key, key_len, uid) && room_for(uid);
            bool ok = fits && server->auth_verified_cb(server->auth_cb_ctx, login,
                                                       (word32)login_len, key, (word32)key_len,
                                                       &user);
            if (ok != want || (ok && user != uid))
                abort();
            if (ok || ((step & 0x20) && fits)) {
                // (Or, sometimes, a record that no check made: the start check ends the session.)
                memcpy(ss->auth_key, key, key_len);
                ss->auth_key_len = (uint16_t)key_len;
                ss->auth_user = ok ? user : (uint16_t)(step * 7u);
            }
            sshd_poll();
            for (unsigned i = 0; i < SOS_SSH_MAX_SESSIONS; i++) {
                sshd_session_info_t info;
                if (!sshd_session(i, &info))
                    continue;
                check_text(info.login, sizeof(info.login) - 1);
                check_text(info.address, sizeof(info.address) - 1);
            }
            sshd_info_t si;
            if (!sshd_info(&si) || si.sessions > SOS_SSH_MAX_SESSIONS)
                abort();
            shell_t sh;
            memset(&sh, 0, sizeof(sh));
            sshd_status(&sh);
            now += 1000000;
            break;
        }
        default: {                      // a key's fingerprint
            char fp[64];
            sshd_fingerprint(key, (uint32_t)key_len, fp, sizeof(fp));
            if (strncmp(fp, "SHA256:", 7) || strlen(fp) != 7 + 43)
                abort();
            for (const char *c = fp + 7; *c; c++)
                if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
                      (*c >= '0' && *c <= '9') || *c == '+' || *c == '/'))
                    abort();
            break;
        }
        }
        free(login);
        free(key);
    }
    sshd_stop();                        // each input starts from a stopped server
    return 0;
}
