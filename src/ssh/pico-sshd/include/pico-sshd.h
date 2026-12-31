/* pico-sshd.h
   Copyright (C) 2025 Timo Kokkonen <tjko@iki.fi>

   SPDX-License-Identifier: GPL-3.0-or-later

   This file is part of pico-sshd

   pico-sshd is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

   pico-sshd is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with pico-sshd. If not, see <https://www.gnu.org/licenses/>.
*/

#ifndef PICO_SSHD_H
#define PICO_SSHD_H 1

/* Copied into SOS from https://github.com/tjko/pico-sshd at commit
   697e33c65a3a36231e91b0d2d121611110978454 (see THIRD_PARTY.md).

   Modified for SOS (Copyright (C) 2026 Julio Martinez, GPL-3.0-or-later):
   - ssh_user_auth_entry_t removed, with the default authentication callback that used it.
   - Multiple concurrent sessions: per-connection state moved from ssh_server_t into
     ssh_session_t; the server owns an array of sessions.
   - Session API (ssh_session_read/write/disconnect/get_client_ip) replaces the stdio driver.
   - ssh_server_service(): all wolfSSH work runs in thread context.
   - CS_CLOSING state for graceful disconnect; timing statistics.
   - Refused connections get an SSH disconnect message ("too many connections").
   - A login is decided where the signature has been verified: auth_verified_cb can refuse it
     and names the user, kept in ssh_session_t.auth_user beside auth_key. It can say why it
     refused (auth_refused_why), for the log.
   - sftp_step_cb tells the application which session an SFTP step serves (wolfSSH's file calls
     carry none); sftp_admit_cb can refuse a session SFTP at its request.
   - Limits on connections that don't log in: a shorter grace time when every slot is in use,
     and a per-address penalty. */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <lwip/tcp.h>
#include <wolfssh/ssh.h>

#include "pico-sshd/ringbuffer.h"

/* A session's TCP receive window, in bytes (at most TCP_WND). An application whose TCP_WND is
   larger for other connections keeps SSH sessions, and the TCP input buffer each one allocates,
   at this size: the window is lowered when a connection is accepted and given back before it
   is closed (lwIP resets a connection closed with less than TCP_WND of window open). */
#ifndef PICO_SSHD_TCP_WND
#define PICO_SSHD_TCP_WND TCP_WND
#endif

/* A session's TCP receive window, and its rb_tcp_in, until it is known to be an SFTP session
   (at most PICO_SSHD_TCP_WND): a shell keeps this one. An SFTP session grows both to
   PICO_SSHD_TCP_WND once its subsystem request is seen (ssh_session_login_buffers()); a
   window offered can grow, never shrink. */
#ifndef PICO_SSHD_TCP_WND_INITIAL
#define PICO_SSHD_TCP_WND_INITIAL PICO_SSHD_TCP_WND
#endif
#ifdef TCP_WND		/* lwIP's options (a host test's stub may have none) */
#if PICO_SSHD_TCP_WND_INITIAL > PICO_SSHD_TCP_WND
#error "PICO_SSHD_TCP_WND_INITIAL must not exceed PICO_SSHD_TCP_WND"
#endif
#endif

/* The same for the SSH channel's window, which is also the size of wolfSSH's channel input
   buffer: every channel opens with PICO_SSHD_SSH_WND_INITIAL, an SFTP one grows to
   PICO_SSHD_SSH_WND (wolfSSH_ChannelGrowWindow(), src/ssh/patches/wolfssh-channel-grow.patch). */
#ifndef PICO_SSHD_SSH_WND
#ifdef DEFAULT_WINDOW_SZ
#define PICO_SSHD_SSH_WND DEFAULT_WINDOW_SZ
#else
#define PICO_SSHD_SSH_WND (128 * 1024)    /* wolfSSH's default (wolfssh/internal.h) */
#endif
#endif
#ifndef PICO_SSHD_SSH_WND_INITIAL
#define PICO_SSHD_SSH_WND_INITIAL PICO_SSHD_SSH_WND
#endif
#if PICO_SSHD_SSH_WND_INITIAL > PICO_SSHD_SSH_WND
#error "PICO_SSHD_SSH_WND_INITIAL must not exceed PICO_SSHD_SSH_WND"
#endif

/* What a session may have queued for sending and not yet acknowledged, in bytes (at most
   TCP_SND_BUF): tcp_write() copies that much into lwIP's heap (MEM_SIZE), which all
   connections share. Set when a connection is accepted (pcb->snd_buf): lwIP takes from it
   what tcp_write() queues and gives back only what is acknowledged, so it stays the cap. */
#ifndef PICO_SSHD_TCP_SND_BUF
#define PICO_SSHD_TCP_SND_BUF TCP_SND_BUF
#endif

#ifdef __cplusplus
extern "C"
{
#endif

#define MAX_LOGIN_LENGTH 32
#define SSH_AUTH_KEY_MAX 128       /* largest client public key recorded (ECDSA P-256 is 104) */
#define SSH_AUTH_USER_NONE 0xFFFF  /* ssh_session_t.auth_user with no login: the application's
                                      users must not use it */
#define MAX_SERVER_PKEYS 3


/* Client connection state */
typedef enum ssh_connection_state {
	CS_NONE = 0,    /* slot free */
	CS_ACCEPT,      /* TCP connected, SSH handshake / authentication in progress */
	CS_CONNECT,     /* logged in */
	CS_CLOSING,     /* disconnecting: sending remaining output, then exit status and channel
	                   close (exit_sent), then waiting for the client to close */
} ssh_connection_state_t;

/* SSH Server Private Key */
typedef struct ssh_server_pkey_t {
	const uint8_t *key;
	uint32_t key_len;
	int key_type;
} ssh_server_pkey_t;

typedef struct ssh_server_t ssh_server_t;

/* Addresses whose connections keep ending without a login (see SSH_PENALTY_* in server.c). */
#define SSH_PENALTY_SLOTS 16
typedef struct ssh_penalty_t {
	ip_addr_t ip;
	uint8_t fails;                     /* connections that ended before logging in; 0 = unused */
	uint64_t start_us;                 /* start of the window they are counted in */
} ssh_penalty_t;

/* One client connection. Fields marked (irq) are also written by lwIP callbacks in interrupt
   context; everything else is only touched from thread context (ssh_server_service and the
   ssh_session_* functions). */
typedef struct ssh_session_t {
	ssh_server_t *server;              /* owning server */
	unsigned index;                    /* position in server->sessions */
	struct tcp_pcb *client;            /* lwIP connection (irq: cleared on error) */
	volatile ssh_connection_state_t cstate;
	WOLFSSH *ssh;                      /* wolfSSH session */
	WOLFSSH *ssh_dead;                 /* a closed session's, freed outside the lwIP lock */
	ssh_ringbuffer_t rb_tcp_in;        /* TCP (encrypted) input buffer (irq: filled) */
	struct pbuf *rx_held;              /* (irq) input that arrived before the buffers were
	                                      allocated; moved into rb_tcp_in by setup */
	ssh_ringbuffer_t rb_in;            /* Decrypted input buffer */
	ssh_ringbuffer_t rb_out;           /* Unencrypted output buffer */
	uint8_t *out_err;                  /* which of its bytes are messages, a bit each; NULL: the
	                                      session has one stream (a login, `ssh -t`, SFTP) */
	size_t out_err_queued;             /* how many are */
	char login[MAX_LOGIN_LENGTH + 1];  /* Logged in user */
	uint8_t auth_key[SSH_AUTH_KEY_MAX];  /* public key (SSH wire format) whose signature
	                                        logged the user in; empty if too long */
	uint16_t auth_key_len;             /* 0 = none */
	uint16_t auth_user;                /* the user the login was made as, as the application's
	                                      auth_verified_cb named it; SSH_AUTH_USER_NONE
	                                      without a login */
	uint8_t auth_tries;                /* Count of failed authentication attempts */
	volatile bool key_offered;         /* offered a key auth_cb accepts (not verified yet): more
	                                      time to log in when every slot is in use (#1448) */
	uint32_t session_id;               /* unique per login (server->logins at login time) */
	volatile bool work_pending;        /* (irq) input arrived, data acknowledged, or a poll
	                                      tick while send_blocked */
	uint32_t sent;                     /* bytes handed to TCP (send_cb): progress, for the
	                                      service's hurry (ssh_server_service()) */
	uint32_t taken;                    /* bytes the shell read (ssh_session_read()) */
	volatile bool send_blocked;        /* the last send was refused with nothing of the session
	                                      queued in TCP (lwIP's heap short): no sent callback
	                                      will come, so the poll retries it (#1225) */
	bool held_back;                    /* before the login, waiting to take more input */
	volatile bool peer_closed;         /* (irq) client closed or connection failed */
	volatile bool setup_pending;       /* (irq) accepted; wolfSSH session not created yet */
	bool eof_received;                 /* client sent channel EOF: end once input is consumed */
	bool sftp;                         /* the client asked for the sftp subsystem (no shell) */
	bool exec;                         /* the client gave a command (ssh_session_command()) */
	bool wait_reader;                  /* a command, or lines piped in, ended by themselves: closing waits until
	                                      the client has all the output (set before the disconnect) */
	bool output_lost;                  /* ... some of its output was dropped: the client didn't read */
	uint8_t exit_status;               /* what the client is told as the session ends */
	bool busy;                         /* (app) still working on input: EOF waits for it */
	uint32_t write_waited_us;          /* what this pass's writes have waited for room */
	bool output_stalled;               /* client stopped reading: writes drop until rb_out drains */
	volatile bool output_taken;        /* (irq) the client acknowledged output since the last look
	                                      (the sent callback; CS_CLOSING's drain limit, #902) */
	bool sftp_refused;                 /* logged in, and sftp_admit_cb refused it SFTP */
	volatile bool exit_sent;           /* CS_CLOSING: exit status and channel close sent (the
	                                      slot may then be reclaimed by a new connection) */
	ip_addr_t remote_ip;               /* client address (kept: `client` may be gone at close) */
	uint64_t accept_start_us;          /* when the connection was accepted */
	uint32_t busy_at_accept;           /* the server's rejected_busy then: a refusal since means
	                                      someone is waiting for this slot */
	uint64_t closing_deadline_us;      /* force close in CS_CLOSING after this time */
	uint64_t closing_start_us;         /* when CS_CLOSING began (SSH_DRAIN_MAX_US counts from it) */
	uint32_t handshake_us;             /* accept to logged-in */
	bool pty;                          /* the client asked for a pty (pty-req): a terminal */
	uint16_t term_cols;                /* its width from pty-req / window-change; 0 = unknown */
	uint16_t term_rows;                /* ... and its height */
	volatile bool resized;             /* a window-change changed the size: sshd.c tells a
	                                      running full-screen program (KEY_RESIZED) */
	/* Receive windows and input, shown by SOS's `ssh` (to measure the windows' cost). */
	uint32_t tcp_wnd;                  /* the TCP window this connection has (rb_tcp_in holds it) */
	uint32_t ssh_wnd;                  /* the SSH channel window given; 0 before the channel */
	volatile uint32_t rx_bytes;        /* (irq) bytes received from TCP */
	volatile uint32_t rx_refused;      /* (irq) receives refused with rb_tcp_in full (ERR_MEM) */
} ssh_session_t;

/* Room for the "all sessions are in use" reply: version string plus disconnect packet. */
#define SSH_BUSY_MSG_MAX 224
/* Refused ("server busy") connections: at most this many are kept open at once to deliver the
   disconnect message (beyond that they are reset), each for at most about 2 s. */
#define SSH_BUSY_MAX_PENDING 2



/* A connection with no session still open (busy_pcb_t.pcb): a refused one, or one that ended
   before its login. And its server: the lwIP callbacks' arg, so
   ssh_server_close() can find and abort it before the server is freed (#485). */
typedef struct {
	struct ssh_server_t *st;
	struct tcp_pcb *pcb;               /* NULL: slot free */
	bool ended;                        /* not a refused one: makes room for one */
} busy_pcb_t;

/* SSH Server Instance */
struct ssh_server_t {
	struct tcp_pcb *listen;            /* lwIP listening socket */
	WOLFSSH_CTX *ssh_ctx;              /* SSH server context */
	ssh_session_t *sessions;           /* session slots */
	size_t rxbuf_size, txbuf_size;     /* per-session buffer sizes (rb_in, rb_out) */
	size_t tcp_in_size;                /* rb_tcp_in's size at setup: PICO_SSHD_TCP_WND_INITIAL */
	unsigned max_sessions;             /* number of slots */

	/* Statistics */
	uint32_t logins;                   /* successful logins */
	volatile uint32_t rejected_busy;   /* (irq) connections refused because all slots were in use */
	uint8_t busy_pending;              /* connections with no session still being closed */
	busy_pcb_t busy[SSH_BUSY_MAX_PENDING];  /* (irq) those connections */
	struct tcp_pcb *volatile waiting;  /* (irq) a new connection about to take the slot of one that
	                                      hasn't logged in (#1448); NULL: none */
	struct pbuf *waiting_held;         /* (irq) what it has sent meanwhile */
	/* What a refused client is sent: our version string and an SSH disconnect message.
	   Built once by ssh_server_start(), so the accept callback (interrupt context) only
	   queues it. */
	uint8_t busy_msg[SSH_BUSY_MSG_MAX];
	uint16_t busy_msg_len;             /* 0: none (refused connections are reset) */
	/* The last refusal, for ssh_server_service() to report: logging it is left to thread
	   context, a line per interval however many there were. */
	ip_addr_t busy_last_ip;            /* (irq) */
	uint16_t busy_last_port;           /* (irq) */
	uint32_t busy_logged;              /* rejected_busy when the log last said so */
	uint64_t busy_log_next_us;         /* no line about refusals before this time */
	uint32_t rejected_penalty;         /* connections refused from a penalized address */
	uint32_t dropped_stale;            /* unauthenticated connections dropped to free a slot */
	ssh_penalty_t penalties[SSH_PENALTY_SLOTS];  /* (irq) changed only under the lwIP lock */
	uint32_t last_handshake_us;        /* accept to logged-in, for the last login */
	uint32_t work_us_max;              /* longest single wolfSSH call */
	uint64_t work_us_total;            /* sum of all wolfSSH call durations */
	uint32_t work_calls;               /* number of wolfSSH calls */

	/* Configuration options... set before calling ssh_server_start() */
	uint16_t port;             /* Listen port (default tcp/22) */
	const char *banner;        /* Login banner shown before the login (NULL: none). */
	ssh_server_pkey_t pkeys[MAX_SERVER_PKEYS];  /* server private key(s) */
	bool auth_enabled;         /* Set false to disable authentication. */
	uint8_t max_auth_tries;    /* Maximum authentication attempts allowed (MaxAuthTries) */

	/* Callback functions (optional) */
	int (*auth_cb)(void* ctx, const byte *login, word32 login_len,
		const byte *auth, word32 auth_len, int auth_type);
	void *auth_cb_ctx;
	/* Called after wolfSSH has verified a public key request's signature, with its login name
	   (login_len bytes, not terminated) and key: true lets the login through, with *user the
	   user it is for (kept in ssh_session_t.auth_user beside the key); false refuses it. This
	   is the decision; auth_cb only tells the client which keys to sign with. Without it every
	   login fails. */
	bool (*auth_verified_cb)(void *ctx, const byte *login, word32 login_len,
		const byte *key, word32 key_len, uint16_t *user);
	/* Why auth_verified_cb refused, for the log line about it only (a string that stays): the
	   callback may set it. NULL, as it is before each call: the name or the key. The client
	   isn't told. */
	const char *auth_refused_why;
	/* Called around each SFTP step (one request, in ssh_server_service()): with the session
	   before it, and with NULL after it. wolfSSH's file calls carry no session, so this is how
	   the application knows whose they are. Optional. */
	void (*sftp_step_cb)(void *ctx, ssh_session_t *ss);
	/* May this logged-in session be an SFTP one? Asked at its request for the subsystem,
	   which fails if not. NULL: yes. */
	bool (*sftp_admit_cb)(void *ctx, ssh_session_t *ss);
	void (*log_cb)(int priority, const char *format, ...)
		__attribute__((format(printf, 2, 3)));
	/* Call back to determine if incoming connection should be allowed */
	int (*allow_connect_cb)(ip_addr_t *src_ip);
};



/* Server */
ssh_server_t* ssh_server_new(unsigned max_sessions, size_t rxbuf_size, size_t txbuf_size);
bool ssh_server_start(ssh_server_t *st);
void ssh_server_destroy(ssh_server_t *st);
int ssh_server_add_priv_key(ssh_server_t *st, int type, const uint8_t *key, uint32_t key_len);
const char* ssh_server_connection_state_name(enum ssh_connection_state state);
const char *ssh_server_get_pubkey_hash(const void *pkey, uint32_t pkey_len, char *str_buf, uint32_t str_buf_len);
void ssh_server_log_level(int priority);

/* Run pending SSH protocol work (handshakes, decryption, sending) for all sessions. All wolfSSH
   calls happen here, in thread context, never in lwIP callbacks. Call regularly from the main
   loop; returns quickly when there is nothing to do. The ssh_session_* functions must be
   called from the same context. */
void ssh_server_service(ssh_server_t *st);

/* Session slot by index (0 .. max_sessions-1), or NULL. */
ssh_session_t *ssh_server_session(ssh_server_t *st, unsigned index);

/* Session I/O. Both return -1 unless the session is logged in (CS_CONNECT).
   Read returns the number of bytes copied; 0 if none are waiting, or while more than half of
   the output buffer is still queued (flow control: input is held back until output drains).
   Write returns the number of bytes queued. If the output buffer is full it waits for room
   (at most SSH_WRITE_WAIT_US, and all writes of a pass together SSH_PASS_WAIT_US, both in
   server.c, and only with stack enough left under the caller to
   handle the client's messages meanwhile); only if the client isn't reading by then, or there
   isn't the stack to wait, is the rest dropped, and later writes drop without waiting until the
   buffer has drained. */
int ssh_session_read(ssh_session_t *ss, char *buf, int length);
int ssh_session_write(ssh_session_t *ss, const char *buf, int length);
/* A message: for a command without a terminal it goes to the client's stderr, for any other session
   where the output goes. In the buffer it keeps its place among the output, and takes its room. */
int ssh_session_write_err(ssh_session_t *ss, const char *buf, int length);
/* ssh_session_read() without its output flow control: for a shell that looks for a Ctrl-C while
   output is queued, and keeps the rest for later. */
int ssh_session_read_now(ssh_session_t *ss, char *buf, int length);
/* If `c` is in the input ssh_session_read() has ready: drop everything up to and including its last one
   and return true. For a shell that looks for a Ctrl-C behind input it has no room for yet. */
bool ssh_session_drop_to(ssh_session_t *ss, char c);

/* Bytes ssh_session_write() takes now without waiting (0 if the client isn't reading). */
int ssh_session_write_space(ssh_session_t *ss);
/* More output is queued than the input side's reserve (as when ssh_session_read() holds input
   back) and it is still going out: the client is reading, not stalled or gone. Code that prints
   in steps waits for this to clear, so the buffer doesn't fill under it. */
bool ssh_session_output_backlog(ssh_session_t *ss);
/* A logged-in shell session has input its shell can read now: decrypted (rb_in), or still in
   TCP's buffer (rb_tcp_in) unless `decrypted_only`. Input ssh_session_read() holds back for
   output flow control doesn't count. Thread context; the TCP side is read without the lock, a
   hint for a batch step giving way to typing (wake-on-event.md §3.5). */
bool ssh_session_input_waiting(const ssh_session_t *ss, bool decrypted_only);
/* A logged-in shell session has input that only waits for room in rb_in: decrypted in wolfSSH,
   or still in TCP's buffer. Once its shell has read some (`taken` moved), the next pass's service
   moves it on, and nothing else wakes the loop for it. Thread context. */
bool ssh_session_input_ready(const ssh_session_t *ss);
/* The client has sent its last input (channel EOF) and the shell has read all of it. The session
   ends on the next pass's service unless `busy` is set. Thread context. */
bool ssh_session_input_ended(const ssh_session_t *ss);
/* Send what ssh_session_write() queued. Call after the session's shell has run. */
void ssh_session_send_output(ssh_session_t *ss);

/* Over, and only waiting for its client to hang up: a new connection may have its slot. */
static inline bool ssh_session_given_up(const ssh_session_t *ss)
{
	return ss->cstate == CS_CLOSING && ss->exit_sent && !ss->wait_reader;
}
/* End the wait for a command's reader (wait_reader). */
void ssh_session_give_up(ssh_session_t *ss);
/* The command of an exec session, NUL-terminated, or NULL: no exec session, its channel has gone, or a NUL in it. */
const char *ssh_session_command(ssh_session_t *ss);

/* End a session gracefully (the exit status, channel close, then wait for the client). */
err_t ssh_session_disconnect(ssh_session_t *ss);

err_t ssh_session_get_client_ip(const ssh_session_t *ss, ip_addr_t *ip, uint16_t *port);

/* Both ends of a logged-in session's connection, as numbers (10.0.0.1 is 0x0a000001). False: it
   has none now. Thread context. */
bool ssh_session_ends(const ssh_session_t *ss, uint32_t *client, uint32_t *ours);


#ifdef __cplusplus
}
#endif

#endif /* PICO_SSHD_H */
