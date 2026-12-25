// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See sshc_rig.h.

#define _GNU_SOURCE
#include "sshc_rig.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/ed25519.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h>
#include <wolfssh/keygen.h>
#include <wolfssh/wolfsftp.h>

#include "core/config.h"
#include "core/heap.h"
#include "pico/stdlib.h"
#include "tls/tls.h"

uint64_t rig_skip_us;
size_t rig_heap_free = 400 * 1024, rig_write_max;
unsigned rig_open;

uint64_t time_us_64(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000 + rig_skip_us;
}

size_t heap_free(void) {
    return rig_heap_free;
}

size_t heap_largest_free(void) {
    return rig_heap_free;
}

// wolfSSH's own SFTP isn't used by the client, nor by the server here.
int wolfSSH_SFTP_free(WOLFSSH *ssh) {
    (void)ssh;
    return WS_SUCCESS;
}

int wolfSSH_SFTP_accept(WOLFSSH *ssh) {
    (void)ssh;
    return WS_FATAL_ERROR;
}

// --- tls.h over a socket -----------------------------------------------------------------------------

struct tls_conn {
    int fd;
    tls_state_t state;
    uint64_t deadline_us;
    char error[96];
};

static int next_fd = -1;

void rig_use_fd(int fd) {
    next_fd = fd;
}

static void conn_fail(tls_conn_t *c, const char *what, int err) {
    c->state = TLS_FAILED;
    snprintf(c->error, sizeof(c->error), "%s: %s", what, strerror(err));
}

tls_conn_t *tls_open_plain(const char *host, uint16_t port, const tls_opts_t *o, uint32_t timeout_ms,
                           tls_use_t use) {
    (void)o, (void)use;
    tls_conn_t *c = calloc(1, sizeof(*c));
    c->deadline_us = time_us_64() + timeout_ms * 1000ull;
    c->state = TLS_CONNECTING;
    rig_open++;
    if (next_fd >= 0) {
        c->fd = next_fd;
        next_fd = -1;
        fcntl(c->fd, F_SETFL, O_NONBLOCK);
        return c;
    }
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int on = 1;                                         // or each small packet waits for an ACK
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, !strcmp(host, "localhost") ? "127.0.0.1" : host, &a.sin_addr);
    if (connect(c->fd, (struct sockaddr *)&a, sizeof(a)) && errno != EINPROGRESS)
        conn_fail(c, "connect", errno);
    return c;
}

tls_state_t tls_poll(tls_conn_t *c) {
    if (c->state == TLS_CONNECTING) {
        struct sockaddr_storage a;
        socklen_t len = sizeof(a);
        int err = 0;
        socklen_t elen = sizeof(err);
        if (!getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &elen) && err)
            conn_fail(c, "connect", err);
        else if (!getpeername(c->fd, (struct sockaddr *)&a, &len))
            c->state = TLS_READY;
        else if (time_us_64() >= c->deadline_us)
            conn_fail(c, "connect", ETIMEDOUT);
    }
    return c->state;
}

FILE *rig_record;
bool rig_write_stuck;
size_t rig_read_total;

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n > 0) {
        rig_read_total += (size_t)n;
        if (rig_record)
            fwrite(buf, 1, (size_t)n, rig_record);
        return (int)n;
    }
    if (n == 0)
        c->state = TLS_CLOSED;
    else if (errno == EAGAIN)
        return 0;
    else
        conn_fail(c, "read", errno);
    return -1;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    if (c->state != TLS_READY)
        return -1;
    if (rig_write_stuck)
        return 0;
    if (rig_write_max && len > rig_write_max)
        len = rig_write_max;
    static unsigned turn;
    if (rig_write_max && turn++ % 3 == 0)
        return 0;                               // now and then no room at all
    ssize_t n = send(c->fd, buf, len, MSG_NOSIGNAL);
    if (n >= 0)
        return (int)n;
    if (errno == EAGAIN)
        return 0;
    conn_fail(c, "write", errno);
    return -1;
}

void tls_close(tls_conn_t *c) {
    if (!c)
        return;
    close(c->fd);
    free(c);
    rig_open--;
}

const char *tls_error(const tls_conn_t *c) {
    return c->error[0] ? c->error : "closed";
}

// --- sshd --------------------------------------------------------------------------------------------

char rig_dir[256];
uint16_t rig_port;
static pid_t sshd_pid;

const char *rig_user(void) {
    struct passwd *p = getpwuid(getuid());
    return p ? p->pw_name : "nobody";
}

static int run(const char *cmd) {
    int r = system(cmd);
    return WIFEXITED(r) ? WEXITSTATUS(r) : -1;
}

static uint16_t free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(a);
    uint16_t port = 0;
    if (!bind(fd, (struct sockaddr *)&a, sizeof(a)) &&
        !getsockname(fd, (struct sockaddr *)&a, &len))
        port = ntohs(a.sin_port);
    close(fd);
    return port;
}

static bool answers(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    bool ok = !connect(fd, (struct sockaddr *)&a, sizeof(a));
    close(fd);
    return ok;
}

void rig_sshd_stop(void) {
    if (sshd_pid > 0) {
        kill(sshd_pid, SIGTERM);
        waitpid(sshd_pid, NULL, 0);
    }
    sshd_pid = 0;
    if (rig_dir[0]) {
        char cmd[320];
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", rig_dir);
        run(cmd);
    }
    rig_dir[0] = '\0';
}

bool rig_sshd_start(const char *extra) {
    static const char *const places[] = {"/usr/sbin/sshd", "/usr/bin/sshd"};
    static bool at_exit;
    const char *sshd = NULL;
    for (size_t i = 0; i < 2 && !sshd; i++)
        if (!access(places[i], X_OK))
            sshd = places[i];
    if (!sshd || run("command -v ssh-keygen >/dev/null 2>&1"))
        return false;
    rig_sshd_stop();
    if (!at_exit)
        atexit(rig_sshd_stop);
    at_exit = true;
    const char *tmp = getenv("TMPDIR");
    snprintf(rig_dir, sizeof(rig_dir), "%s/sshc-test-XXXXXX", tmp ? tmp : "/tmp");
    if (!mkdtemp(rig_dir)) {
        rig_dir[0] = '\0';
        return false;
    }
    char cmd[900], path[300];
    snprintf(cmd, sizeof(cmd),
             "cd '%s' && ssh-keygen -q -t ed25519 -N '' -f host_ed25519 && "
             "ssh-keygen -q -t ecdsa -b 256 -N '' -f host_ecdsa && : > authorized_keys", rig_dir);
    if (run(cmd))
        return false;
    snprintf(path, sizeof(path), "%s/sshd_config", rig_dir);
    for (int tries = 0; tries < 5; tries++) {
        rig_port = free_port();
        FILE *f = fopen(path, "w");
        fprintf(f, "Port %u\nListenAddress 127.0.0.1\nHostKey %s/host_ed25519\nHostKey %s/host_ecdsa\n"
                   "AuthorizedKeysFile %s/authorized_keys\nStrictModes no\nUsePAM no\nPidFile none\n"
                   "PasswordAuthentication no\nKbdInteractiveAuthentication no\n"
                   "PerSourcePenalties no\nSubsystem sftp internal-sftp\n%s",
                rig_port, rig_dir, rig_dir, rig_dir, extra ? extra : "");
        fclose(f);
        char log[300];
        snprintf(log, sizeof(log), "%s/sshd.log", rig_dir);
        sshd_pid = fork();
        if (!sshd_pid) {
            prctl(PR_SET_PDEATHSIG, SIGTERM);   // also when this test is killed
            signal(SIGINT, SIG_DFL);            // ignored where a test runs in the background
            execl(sshd, sshd, "-D", "-f", path, "-E", log, (char *)NULL);
            _exit(127);
        }
        for (int i = 0; i < 100; i++) {
            if (answers(rig_port))
                return true;
            if (waitpid(sshd_pid, NULL, WNOHANG))
                break;
            usleep(50000);
        }
        kill(sshd_pid, SIGKILL);
        waitpid(sshd_pid, NULL, 0);
        sshd_pid = 0;
    }
    fprintf(stderr, "sshd doesn't start: see %s\n", path);
    return false;
}

void rig_authorize(const uint8_t pub[SSHC_KEY_LEN]) {
    sshc_key_t k = {0};
    char line[SSHC_PUB_MAX], path[300];
    if (pub)
        memcpy(k.pub, pub, SSHC_KEY_LEN);
    sshc_key_public(&k, line);
    snprintf(path, sizeof(path), "%s/authorized_keys", rig_dir);
    FILE *f = fopen(path, "w");
    if (pub)
        fprintf(f, "%s\n", line);
    fclose(f);
}

size_t rig_host_blob(const char *name, uint8_t *out, size_t cap) {
    char path[300], line[1024] = "";
    snprintf(path, sizeof(path), "%s/%s.pub", rig_dir, name);
    FILE *f = fopen(path, "r");
    if (!f || !fgets(line, sizeof(line), f))
        abort();
    fclose(f);
    char *b64 = strchr(line, ' ') + 1;
    int n = config_base64_decode(b64, strcspn(b64, " \n"), out, cap);
    return n > 0 ? (size_t)n : 0;
}

// --- wolfSSH's server ----------------------------------------------------------------------------------

unsigned rig_passwords, rig_logins, rig_server_errors;
uint8_t rig_server_blob[SSHC_BLOB_LEN];
char rig_server_user[80];
static rig_login_t want;
static bool key_ok, server_up;
static int server_fd = -1;
static WOLFSSH_CTX *server_ctx;
static WOLFSSH *server;
bool rig_server_bad_signature;

static int server_recv(WOLFSSH *ssh, void *buf, word32 len, void *arg) {
    (void)ssh, (void)arg;
    ssize_t n = recv(server_fd, buf, len, 0);
    return n > 0 ? (int)n : n == 0 ? WS_CBIO_ERR_CONN_CLOSE
           : errno == EAGAIN ? WS_CBIO_ERR_WANT_READ : WS_CBIO_ERR_GENERAL;
}

static int server_send(WOLFSSH *ssh, void *buf, word32 len, void *arg) {
    (void)ssh, (void)arg;
    uint8_t *p = buf;
    // The reply with the host's key, in the clear; the signature is its last field.
    if (rig_server_bad_signature && len > 200 && p[5] == 31) {
        uint32_t size = (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        p[4 + size - p[4] - 1] ^= 1;
        rig_server_bad_signature = false;
    }
    ssize_t n = send(server_fd, buf, len, MSG_NOSIGNAL);
    return n > 0 ? (int)n : errno == EAGAIN ? WS_CBIO_ERR_WANT_WRITE : WS_CBIO_ERR_GENERAL;
}

static int server_auth(byte type, WS_UserAuthData *d, void *arg) {
    (void)arg;
    snprintf(rig_server_user, sizeof(rig_server_user), "%.*s", (int)d->usernameSz, d->username);
    if (type == WOLFSSH_USERAUTH_PASSWORD && want.password && (!want.both || key_ok)) {
        rig_passwords++;
        if (d->sf.password.passwordSz != strlen(want.password) ||
            memcmp(d->sf.password.password, want.password, d->sf.password.passwordSz))
            return WOLFSSH_USERAUTH_INVALID_PASSWORD;
        rig_logins++;
        return WOLFSSH_USERAUTH_SUCCESS;
    }
    if (type == WOLFSSH_USERAUTH_PUBLICKEY && want.key) {
        if (d->sf.publicKey.publicKeySz != SSHC_BLOB_LEN ||
            memcmp(d->sf.publicKey.publicKey, want.key, SSHC_BLOB_LEN))
            return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
        key_ok = true;
        if (want.both)
            return WOLFSSH_USERAUTH_PARTIAL_SUCCESS;
        rig_logins++;
        return WOLFSSH_USERAUTH_SUCCESS;
    }
    return WOLFSSH_USERAUTH_FAILURE;
}

static int server_auth_types(WOLFSSH *ssh, void *arg) {
    (void)ssh, (void)arg;
    if (want.both)
        return key_ok ? WOLFSSH_USERAUTH_PASSWORD : WOLFSSH_USERAUTH_PUBLICKEY;
    return (want.password ? WOLFSSH_USERAUTH_PASSWORD : 0) |
           (want.key ? WOLFSSH_USERAUTH_PUBLICKEY : 0);
}

WOLFSSH *rig_server(void) { return server; }

void rig_server_close_channel(void) {
    SendChannelClose(server, server->channelList->peerChannel);
}

void rig_server_exit(uint32_t status) {
    SendChannelExit(server, server->channelList->peerChannel, (int)status);
}

void rig_server_new_key(void) {
    uint8_t der[128];
    int n = wolfSSH_MakeEd25519Key(der, sizeof(der), WOLFSSH_ED25519KEY);
    wolfSSH_CTX_UsePrivateKey_buffer(server_ctx, der, (word32)n, WOLFSSH_FORMAT_ASN1);
}

void rig_server_start(const rig_login_t *l) {
    static uint8_t der[128];
    static int der_len;
    rig_server_stop();
    if (!der_len) {
        wolfSSH_Init();
        der_len = wolfSSH_MakeEd25519Key(der, sizeof(der), WOLFSSH_ED25519KEY);
        ed25519_key k;
        word32 i = 0, n = SSHC_KEY_LEN;
        uint8_t pub[SSHC_KEY_LEN];
        wc_ed25519_init(&k);
        wc_Ed25519PrivateKeyDecode(der, &i, &k, (word32)der_len);
        wc_ed25519_export_public(&k, pub, &n);
        wc_ed25519_free(&k);
        sshc_key_blob(pub, rig_server_blob);
    }
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds))
        abort();
    server_fd = fds[0];
    rig_use_fd(fds[1]);
    want = *l;
    key_ok = server_up = false;
    rig_passwords = rig_logins = 0;
    rig_server_user[0] = '\0';
    server_ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL);
    wolfSSH_CTX_UsePrivateKey_buffer(server_ctx, der, (word32)der_len, WOLFSSH_FORMAT_ASN1);
    wolfSSH_SetUserAuth(server_ctx, server_auth);
    wolfSSH_SetUserAuthTypes(server_ctx, server_auth_types);
    wolfSSH_SetIORecv(server_ctx, server_recv);
    wolfSSH_SetIOSend(server_ctx, server_send);
    server = wolfSSH_new(server_ctx);
}

void rig_server_step(void) {
    if (server_up && rig_server_errors) {
        uint8_t e[3000];
        memset(e, 'e', sizeof(e));
        wolfSSH_extended_data_send(server, e, rig_server_errors);
        rig_server_errors = 0;
    }
    if (!server || server_up)
        return;
    int ret = wolfSSH_accept(server), e = wolfSSH_get_error(server);
    if (ret == WS_SUCCESS || !e)                // (0: its SFTP server is on)
        server_up = true;
    else {
        if (e != WS_WANT_READ && e != WS_WANT_WRITE && server_fd >= 0) {
            close(server_fd);
            server_fd = -1;
            rig_server_stop();
        }
    }
}

void rig_server_stop(void) {
    if (server)
        wolfSSH_free(server);
    if (server_ctx)
        wolfSSH_CTX_free(server_ctx);
    if (server_fd >= 0)
        close(server_fd);
    server = NULL;
    server_ctx = NULL;
    server_fd = -1;
    server_up = false;
}
