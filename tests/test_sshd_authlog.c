// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's auth log lines (#522, audit F095/F103): server.c is included (its 64-bit host
// warnings are off, as for the sshd harness targets: the firmware build checks them) so its two static
// wolfSSH callbacks run as wolfSSH calls them. user_auth_cb() runs before the client's
// signature is checked, so it must not log a trusted key as accepted; user_auth_result_cb(),
// called with the checked outcome, logs exactly one "accepted" or "signature failed" line.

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

#include "test.h"

size_t stackmon_room(void) {           // core/stackmon.h: room enough for everything
    return SIZE_MAX;
}

static char logged[2048];
static unsigned lines;

static void log_cb(int priority, const char *fmt, ...) {
    (void)priority;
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

static int app_auth(void *ctx, const byte *login, word32 login_len, const byte *auth,
                    word32 auth_len, int type) {
    (void)ctx; (void)login; (void)login_len;
    return type == WOLFSSH_USERAUTH_PUBLICKEY && auth && auth_len == sizeof(trusted_key) &&
                   !memcmp(auth, trusted_key, auth_len)
               ? WOLFSSH_USERAUTH_SUCCESS
               : WOLFSSH_USERAUTH_FAILURE;
}

static ssh_server_t srv;
static ssh_session_t sess;
static WS_UserAuthData req;

static void setup(const byte *key, word32 len) {
    memset(&srv, 0, sizeof(srv));
    memset(&sess, 0, sizeof(sess));
    memset(&req, 0, sizeof(req));
    srv.log_cb = log_cb;
    srv.auth_cb = app_auth;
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
    lines = 0;
}

TEST(bad_signature_logs_failure_only) {
    setup(trusted_key, sizeof(trusted_key));
    CHECK_EQ(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess), WOLFSSH_USERAUTH_SUCCESS);
    CHECK_EQ(lines, 0);                         // trusted, but nothing checked yet
    user_auth_result_cb(WOLFSSH_USERAUTH_FAILURE, &req, &sess);
    CHECK(strstr(logged, "accepted") == NULL);
    CHECK(strstr(logged, "SSH publickey signature failed for alice (SHA256:") != NULL);
    CHECK(strstr(logged, "from 192.168.1.95 (session 1)") != NULL);
    CHECK_EQ(lines, 1);
    CHECK_EQ(sess.auth_key_len, 0);
}

TEST(good_signature_logs_one_accepted) {
    setup(trusted_key, sizeof(trusted_key));
    user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess);
    user_auth_result_cb(WOLFSSH_USERAUTH_SUCCESS, &req, &sess);
    CHECK(strstr(logged, "SSH accepted publickey for alice (SHA256:") != NULL);
    CHECK(strstr(logged, "SHA256:?") == NULL);  // the fingerprint, not the placeholder
    CHECK_EQ(lines, 1);
    CHECK_EQ(sess.auth_key_len, sizeof(trusted_key));
}

TEST(untrusted_key_logged_at_the_offer) {
    static const byte other[] = "someone-else";
    setup(other, sizeof(other));
    CHECK(user_auth_cb(WOLFSSH_USERAUTH_PUBLICKEY, &req, &sess) != WOLFSSH_USERAUTH_SUCCESS);
    CHECK(strstr(logged, "SSH failed publickey authentication for user alice") != NULL);
    CHECK(strstr(logged, "accepted") == NULL);
    CHECK_EQ(lines, 1);
}

int main(void) {
    RUN(bad_signature_logs_failure_only);
    RUN(good_signature_logs_one_accepted);
    RUN(untrusted_key_logged_at_the_offer);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
