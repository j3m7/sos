// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's auth log lines (#522, audit F095/F103): server.c is included (its 64-bit host
// warnings are off, as for the sshd harness targets: the firmware build checks them) so its two static
// wolfSSH callbacks run as wolfSSH calls them. user_auth_cb() runs before the client's
// signature is checked, so it must not log a trusted key as accepted; user_auth_result_cb(),
// called with the checked outcome, logs exactly one "accepted" or "signature failed" line, asks
// the application once more (auth_verified_cb), which can refuse the login and names the user kept
// beside the key (docs/design/users.md §5.2). The login name has a length and no terminator.

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wtype-limits"
#ifdef __clang__
#pragma clang diagnostic ignored "-Wtautological-constant-out-of-range-compare"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#endif
#include "../src/ssh/pico-sshd/server.c"  // NOLINT(bugprone-suspicious-include): see above
#pragma GCC diagnostic pop

#include <stdarg.h>

#include "core/log.h"
#include "ssh/ssh_login.h"

#include "test.h"

size_t stackmon_room(void) {           // core/stackmon.h: room enough for everything
    return SIZE_MAX;
}

static char logged[2048];
static unsigned lines, no_login_lines;      // and those that carry LOG_NOLOGIN

static void log_cb(int priority, const char *fmt, ...) {
    no_login_lines += (priority & LOG_NOLOGIN) != 0;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + n, sizeof(logged) - n, fmt, ap);
    va_end(ap);
    n = strlen(logged);
    if (n < sizeof(logged) - 1)
        strcat(logged, "\n");
    lines++;
}

static const byte trusted_key[] = "trusted-key-blob";

static bool is_alice(const byte *login, word32 login_len) {
    return login_len == 5 && !memcmp(login, "alice", 5);
}

// The application as sshd.c is: the name must be a user's (here alice) and the key listed for it.
static int app_auth(void *ctx, const byte *login, word32 login_len, const byte *auth,
                    word32 auth_len, int type) {
    (void)ctx;
    if (type != WOLFSSH_USERAUTH_PUBLICKEY || !auth)
        return WOLFSSH_USERAUTH_FAILURE;
    if (!is_alice(login, login_len))
        return WOLFSSH_USERAUTH_INVALID_USER;
    return auth_len == sizeof(trusted_key) && !memcmp(auth, trusted_key, auth_len)
               ? WOLFSSH_USERAUTH_SUCCESS
               : WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
}

static ssh_server_t srv;
static unsigned verified_calls;
static bool verified_refuses;
static const char *refused_why;         // what the application says about a refusal

static bool app_verified(void *ctx, const byte *login, word32 login_len, const byte *key,
                         word32 key_len, uint16_t *user) {
    (void)ctx;
    verified_calls++;
    CHECK(srv.auth_refused_why == NULL);        // never an earlier login's
    srv.auth_refused_why = refused_why;
    if (verified_refuses || !is_alice(login, login_len) || key_len != sizeof(trusted_key) ||
        memcmp(key, trusted_key, key_len))
        return false;
    *user = 1000;
    return true;
}

static ssh_session_t sess;
static WS_UserAuthData req;

static void setup(const byte *key, word32 len) {
    memset(&srv, 0, sizeof(srv));
    memset(&sess, 0, sizeof(sess));
    memset(&req, 0, sizeof(req));
    srv.log_cb = log_cb;
    srv.auth_cb = app_auth;
    srv.auth_verified_cb = app_verified;
    verified_calls = 0;
    verified_refuses = false;
    refused_why = NULL;
    srv.auth_enabled = true;
    sess.server = &srv;
    sess.index = 0;
    sess.remote_ip.addr = 192u | 168u << 8 | 1u << 16 | 95u << 24;   // network order
    req.type = WOLFSSH_USERAUTH_PUBLICKEY;
    req.username = (const byte *)"alice";
    req.usernameSz = 5;
    req.sf.publicKey.publicKey = key;
    req.sf.publicKey.publicKeySz = len;
    req.sf.publicKey.hasSignature = 1;
    logged[0] = '\0';
    lines = no_login_lines = 0;
}

TEST(bad_signature_logs_failure_only) {
    setup(trusted_key, sizeof(trusted_key));
    CHECK_EQ(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess), WOLFSSH_USERAUTH_SUCCESS);
    CHECK_EQ(lines, 0);                         // trusted, but nothing checked yet
    CHECK(sess.key_offered);                    // more time when slots are short (#1448)
    user_auth_result_cb(WOLFSSH_USERAUTH_FAILURE, &req, &sess);
    CHECK(strstr(logged, "accepted") == NULL);
    CHECK(strstr(logged, "SSH publickey signature failed for alice (SHA256:") != NULL);
    CHECK(strstr(logged, "from 192.168.1.95 (session 1)") != NULL);
    CHECK_EQ(lines, 1);
    CHECK_EQ(no_login_lines, 1);
    CHECK_EQ(no_login(&sess), LOG_NOLOGIN);
    CHECK_EQ(sess.auth_key_len, 0);
}

TEST(good_signature_logs_one_accepted) {
    setup(trusted_key, sizeof(trusted_key));
    user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess);
    user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess);
    CHECK(strstr(logged, "SSH accepted publickey for alice (SHA256:") != NULL);
    CHECK(strstr(logged, "SHA256:?") == NULL);  // the fingerprint, not the placeholder
    CHECK_EQ(lines, 1);
    CHECK_EQ(no_login_lines, 0);
    CHECK_EQ(sess.auth_key_len, sizeof(trusted_key));
    sess.cstate = CS_CLOSING;                   // logged out, the client's side still open
    CHECK_EQ(no_login(&sess), 0);
    CHECK_EQ(sess.auth_user, 1000);             // the user is recorded beside the key
}

TEST(a_failed_signature_asks_nothing_and_records_nothing) {
    setup(trusted_key, sizeof(trusted_key));
    sess.auth_user = 7;
    user_auth_result_cb(WOLFSSH_USERAUTH_FAILURE, &req, &sess);
    CHECK_EQ(verified_calls, 0);
    CHECK_EQ(sess.auth_user, SSH_AUTH_USER_NONE);
}

TEST(the_application_can_refuse_a_verified_login) {
    setup(trusted_key, sizeof(trusted_key));
    verified_refuses = true;
    CHECK(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess) != WS_SUCCESS);
    CHECK_EQ(verified_calls, 1);
    CHECK(strstr(logged, "SSH publickey refused for alice from 192.168.1.95 (session 1): ") != NULL);
    CHECK(strstr(logged, "not listed for that user") != NULL);
    CHECK(strstr(logged, "accepted") == NULL);
    CHECK_EQ(lines, 1);
    CHECK_EQ(sess.auth_key_len, 0);             // nothing recorded: no session can start from it
    CHECK_EQ(sess.auth_user, SSH_AUTH_USER_NONE);
}

// A login refused for another reason than its name or key: one line, with that reason and not the
// usual one. The next refusal without a reason has the usual one again.
TEST(a_refusal_says_the_applications_reason) {
    setup(trusted_key, sizeof(trusted_key));
    verified_refuses = true;
    refused_why = "the last session is kept for root";
    int told = user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess);
    CHECK(strstr(logged, "SSH publickey refused for alice from 192.168.1.95 (session 1): ") != NULL);
    CHECK(strstr(logged, "(session 1): the last session is kept for root (SHA256:") != NULL);
    CHECK(strstr(logged, "no such user") == NULL);
    CHECK(strstr(logged, "not listed") == NULL);
    CHECK_EQ(lines, 1);
    CHECK_EQ(no_login_lines, 1);
    CHECK_EQ(sess.auth_key_len, 0);
    refused_why = NULL;
    logged[0] = '\0';
    CHECK_EQ(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess), told);  // wolfSSH: the same
    CHECK(strstr(logged, "no such user, or the key is not listed for that user") != NULL);
    CHECK(strstr(logged, "kept for root") == NULL);
}

// The log cuts a line at LOG_LINE_MAX, the time and "sshd: " before it included: the reason is whole
// with the longest user name, address and reason there are (ssh_login.c's), the key's hash or not.
TEST(a_refusals_reason_is_not_cut_off) {
    setup(trusted_key, sizeof(trusted_key));
    verified_refuses = true;
    refused_why = ssh_admit_why(SSH_ADMIT_NO_CRED);
    for (int a = SSH_ADMIT_OK; a <= SSH_ADMIT_NO_CRED; a++)
        CHECK(strlen(ssh_admit_why((ssh_admit_t)a)) <= strlen(refused_why));
    char name[CONFIG_USER_NAME_MAX + 1];
    memset(name, 'n', sizeof(name));
    req.username = (const byte *)name;
    req.usernameSz = CONFIG_USER_NAME_MAX;
    sess.remote_ip.addr = 0xfefefefe;           // 254.254.254.254
    CHECK(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess) != WS_SUCCESS);
    const char *why = strstr(logged, refused_why);
    CHECK(why != NULL);
    if (why)
        CHECK((size_t)(why - logged) + strlen(refused_why) + strlen("[1234567.890] sshd: ") <
              LOG_LINE_MAX);
}

TEST(the_verified_check_is_made_on_the_verified_request) {
    // The offer was for alice; the request the signature was checked on is for someone else.
    setup(trusted_key, sizeof(trusted_key));
    CHECK_EQ(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess), WOLFSSH_USERAUTH_SUCCESS);
    req.username = (const byte *)"root";
    req.usernameSz = 4;
    CHECK(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess) != WS_SUCCESS);
    CHECK_EQ(sess.auth_key_len, 0);
}

TEST(no_verified_callback_fails_every_login) {
    setup(trusted_key, sizeof(trusted_key));
    srv.auth_verified_cb = NULL;
    CHECK(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess) != WS_SUCCESS);
    CHECK_EQ(sess.auth_key_len, 0);
}

TEST(a_key_too_long_for_the_record_fails_the_login) {
    byte big[SSH_AUTH_KEY_MAX + 1];
    memset(big, 0x55, sizeof(big));
    setup(big, sizeof(big));
    CHECK(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess) != WS_SUCCESS);
    CHECK_EQ(verified_calls, 0);                // never asked: it can't be recorded
    CHECK(strstr(logged, "too long to record") != NULL);
    CHECK(strstr(logged, "accepted") == NULL);
    CHECK_EQ(sess.auth_key_len, 0);
    // One that just fits is a login like any other (the application here refuses it as unknown).
    byte fits[SSH_AUTH_KEY_MAX];
    memset(fits, 0x55, sizeof(fits));
    setup(fits, sizeof(fits));
    CHECK(user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess) != WS_SUCCESS);
    CHECK_EQ(verified_calls, 1);
}

TEST(the_login_name_has_a_length_and_no_terminator) {
    // As wolfSSH gives it: a reference into the packet, followed by the next field, not a NUL.
    static const byte packet[] = {'a', 'l', 'i', 'c', 'e', 'X', 'Y', 'Z'};
    setup(trusted_key, sizeof(trusted_key));
    req.username = packet;
    req.usernameSz = 5;
    CHECK_EQ(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess), WOLFSSH_USERAUTH_SUCCESS);
    CHECK_EQ(lines, 0);
    user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess);
    CHECK(strstr(logged, "accepted publickey for alice (SHA256:") != NULL);
    CHECK(strstr(logged, "aliceX") == NULL);
    // A name that is no one's, with the key trusted: refused, and the log names it as it was
    // typed, cut and made printable; the client's answer is the one an unlisted key gets.
    static const byte hostile[] = "ali\x1b[2Jce is at it again and again, a very long name";
    setup(trusted_key, sizeof(trusted_key));
    req.username = hostile;
    req.usernameSz = sizeof(hostile) - 1;
    int r = user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess);
    CHECK_EQ(r, WOLFSSH_USERAUTH_INVALID_USER);
    CHECK(strstr(logged, "for invalid user ali?[2Jce is") != NULL);
    CHECK(strchr(logged, '\x1b') == NULL);
    CHECK(strlen(logged) < 200);
}

TEST(the_log_says_no_such_user_or_key_not_listed) {
    static const byte other[] = "someone-else";
    setup(trusted_key, sizeof(trusted_key));
    req.username = (const byte *)"carol";
    req.usernameSz = 5;
    CHECK_EQ(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess), WOLFSSH_USERAUTH_INVALID_USER);
    CHECK(strstr(logged, "for invalid user carol (SHA256:") != NULL);
    setup(other, sizeof(other));
    CHECK_EQ(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess),
             WOLFSSH_USERAUTH_INVALID_PUBLICKEY);
    CHECK(strstr(logged, "for user alice, key not listed for that user (SHA256:") != NULL);
}

TEST(untrusted_key_logged_at_the_offer) {
    static const byte other[] = "someone-else";
    setup(other, sizeof(other));
    CHECK(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess) != WOLFSSH_USERAUTH_SUCCESS);
    CHECK(!sess.key_offered);
    CHECK(strstr(logged, "SSH failed publickey authentication for user alice") != NULL);
    CHECK(strstr(logged, "accepted") == NULL);
    CHECK_EQ(lines, 1);
}

int main(void) {
    RUN(bad_signature_logs_failure_only);
    RUN(good_signature_logs_one_accepted);
    RUN(a_failed_signature_asks_nothing_and_records_nothing);
    RUN(the_application_can_refuse_a_verified_login);
    RUN(a_refusal_says_the_applications_reason);
    RUN(a_refusals_reason_is_not_cut_off);
    RUN(the_verified_check_is_made_on_the_verified_request);
    RUN(no_verified_callback_fails_every_login);
    RUN(a_key_too_long_for_the_record_fails_the_login);
    RUN(the_login_name_has_a_length_and_no_terminator);
    RUN(the_log_says_no_such_user_or_key_not_listed);
    RUN(untrusted_key_logged_at_the_offer);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
