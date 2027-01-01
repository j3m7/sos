/* ssh_server.c
   Copyright (C) 2025-2026 Timo Kokkonen <tjko@iki.fi>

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


/* Copied into SOS from https://github.com/tjko/pico-sshd at commit
   697e33c65a3a36231e91b0d2d121611110978454 (see THIRD_PARTY.md).

   Modified for SOS (Copyright (C) 2026 Julio Martinez, GPL-3.0-or-later):
   - Password authentication removed (sha512_crypt dependency dropped); the advertised
     methods are public key only.
   - The default authentication callback (a table of user name and key pairs) is removed:
     the application sets auth_cb, and without one every login fails.
   - Multiple concurrent sessions: per-connection state lives in ssh_session_t; lwIP and
     wolfSSH callbacks get the session as context. The stdio driver is removed in favour of
     ssh_session_read()/ssh_session_write().
   - All wolfSSH processing moved out of lwIP callbacks (interrupt context with the
     threadsafe_background arch) into ssh_server_service(), called from the main loop. The
     callbacks only buffer input and flag work; connections are torn down in thread context.
     Logins no longer wait for the 500 ms TCP poll between handshake steps.
   - ssh_server_recv() no longer drops/leaks input when the buffer is full (returns ERR_MEM so
     lwIP redelivers it).
   - Graceful disconnect: ssh_session_disconnect() enters CS_CLOSING; queued output is sent
     (dropped once SSH_DRAIN_TIMEOUT_US passes with none of it taken, or SSH_DRAIN_MAX_US after
     the disconnect, #902), then exit status 0
     and channel close once all output is acknowledged (#901), then it waits (at
     most SSH_CLOSING_TIMEOUT_US) for the client to close the TCP connection. A new connection arriving when no slot is free reclaims a closing session.
     A command's session waits for its reader instead (`wait_reader`), and keeps its slot.
   - Timing statistics for wolfSSH calls.
   - Session buffers are allocated when a connection is set up (thread context) and freed when
     it closes, so idle session slots cost no heap.
   - When every slot is busy, the client gets an SSH_MSG_DISCONNECT with reason "too many
     connections" and a readable description instead of a TCP reset; one that hasn't hung up
     2 s later is reset, not closed, so it can't leave pcbs lingering in FIN_WAIT (#1123).
   - wolfSSH sessions are created and freed only in thread context (the accept callback no
     longer allocates), and closing sessions are examined under the lwIP lock so a reclaim by
     a new connection cannot race with them.
   - Output flushing handles partial channel sends (one packet per call, bounded by the max
     packet size) instead of resending the same data.
   - Login grace timeout and TCP keepalive, so stalled or vanished clients release their slot.
   - TCP receive flow control: the window reopens as wolfSSH consumes input, and the TCP input
     buffer holds a full window.
   - I/O callbacks return WS_CBIO_ERR_WANT_READ/WRITE instead of WS_WANT_READ/WRITE; a full
     TCP send buffer was treated as a fatal socket error.
   - Output flow control instead of dropping output: ssh_session_read() holds input back while
     rb_out is more than half full, and ssh_session_write() waits (bounded) for room.
   - Channel input is drained on every pass, not only on WS_CHAN_RXD. Client EOF ends the
     session cleanly once its input is consumed; stderr-type extended data is discarded
     instead of ending the session. A client that closes the session channel ends the
     session, EOF or not, even if it keeps the TCP connection open (#1103).
   - Output is batched: ssh_session_write() only queues (sending early only when rb_out is
     full) and ssh_session_send_output() sends it once the shell has run, so a burst of small
     writes becomes a few large packets. ssh_session_write_space() reports the free room.
   - Nagle's algorithm is disabled on client connections (like TCP_NODELAY elsewhere).
   - The reply to a client refused because every slot is busy is built once at start, and the
     refusal is logged from ssh_server_service() (counted, a line per interval): the accept
     callback, in interrupt context, only queues the reply.
   - tcp_poll() intervals are given in milliseconds (SSH_POLL_TICKS), so they don't change with
     lwIP's TCP_TMR_INTERVAL.
   - Connections that don't log in can't hold the server: when every slot is in use, a new
     connection takes the place of one that has had its time to log in (SSH_LOGIN_KEEP_US;
     swap_victim(), ssh_wait_service()), and an address with SSH_PENALTY_FAILS connections
     without a login within SSH_PENALTY_WINDOW_US is refused until it has been quiet that long.
   - Connections whose segments would be under SSH_SEG_MIN bytes are refused at accept
     (segments_too_small()).
   - Before the login wolfSSH is given more input only once what it has sent is acknowledged,
     and only while all such connections together hold little enough of lwIP's heap
     (prelogin_may_go_on()); its version line is read a byte at a time, so that nothing behind
     it is taken in with it.
   - A connection that ends without a login is shut down and kept like a refused one until the
     client has closed too, and reset after the time such a one has (connection_end()).
   - The public key a login was signed with is kept in ssh_session_t (auth_key), recorded by a
     user-auth result callback (after wolfSSH has verified the signature), so the application
     can tell which of its trusted keys a session uses.
   - That callback asks the application once more (auth_verified_cb), with the request's login
     name and key, and can refuse the login: wolfSSH gives it the name with a length and no
     terminator, and the key's check on the offer (auth_cb) comes before the signature's. The
     user the application names is kept beside the key (auth_user). A key too long for
     auth_key makes the login fail, where it was once logged in with no key recorded. Without
     auth_verified_cb every login fails, as without auth_cb.
   - The login name in the auth log lines is cut and made printable, as wolfSSH's name has no
     terminator and is the client's text; a key not listed for the name is logged as that.
   - The application is told which session an SFTP step serves (sftp_step_cb, before the step
     with the session and after it with NULL): wolfSSH's file calls carry no session, and SOS
     answers them as that session's user.
   - An SFTP request wolfSSH fails without a reply ends the session instead of being retried
     forever (a stale WS_CHAN_RXD is cleared before each wolfSSH_SFTP_read()).
   - An SFTP session waiting on the client (its window, the rest of a request) or on TCP room
     isn't retried on every main-loop pass; one stuck sending isn't retried for buffered input
     either: the recv and sent callbacks (and the poll, for a stalled send) wake it.
   - A logged-in session takes no more input while over 8 KB of its output is held back by a
     full TCP connection (SSH_OUTPUT_HELD_MAX).
   - Shell output is given to wolfSSH only once nothing waits there for room in TCP: behind a
     reply or a window adjust wolfSSH reports it as sent and drops it.
   - The 500 ms poll flags a session for work only while its last send was refused with nothing
     of the session queued in TCP (send_blocked: lwIP's heap short, so no sent callback will
     come), instead of every session every time: an idle session, or a client that stopped
     reading, costs no wolfSSH call and doesn't wake the main loop (#1225).
*/

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include <wolfssl/wolfcrypt/wc_port.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssh/ssh.h>
#include <wolfssh/wolfsftp.h>
#include <wolfssh/internal.h>	/* ssh->error: see ssh_session_sftp() */

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/stackmon.h"
#include "ssh/ssh_limits.h"
#include "pico-sshd.h"
#include "pico-sshd/log.h"


#define SSH_DEFAULT_PORT 22

/* tcp_poll() intervals count lwIP's coarse TCP timer, which ticks every 2 * TCP_TMR_INTERVAL
   ms (SOS sets 50 ms in lwipopts.h, lwIP's default is 250): convert from milliseconds so the
   times don't depend on it. */
#ifndef TCP_TMR_INTERVAL
#define TCP_TMR_INTERVAL 250
#endif
#define SSH_POLL_TICKS(ms) ((ms) / (2 * TCP_TMR_INTERVAL) > 0 ? (ms) / (2 * TCP_TMR_INTERVAL) : 1)
#define SSH_CLIENT_POLL_TIME SSH_POLL_TICKS(500)

#define LOG_MAX_MSG_LEN 256
#define SSH_CLOSING_TIMEOUT_US (2 * 1000 * 1000)
/* Longest a disconnecting session may go without its remaining output moving (rb_out shrinking)
   before it is closed without the exit status (#902): a client that reads slowly gets all of its
   output, one that stopped reading is dropped this long after it last took some. */
#define SSH_DRAIN_TIMEOUT_US (10 * 1000 * 1000)
/* And the longest it may drain at all, from the disconnect, however it progresses: a peer that
   takes a few bytes every few seconds must not hold a closing session, its buffers and a slot
   for ever. What can be queued then, rb_out (8 KB), what wolfSSH holds and the session's
   TCP send buffer (PICO_SSHD_TCP_SND_BUF, 4.4 KB in SOS), is about 18 KB: this only cuts off
   a client slower than about 60 bytes/s. */
#define SSH_DRAIN_MAX_US (5 * 60 * 1000 * 1000ull)
/* All of it for a command that has ended (`ssh board cat log | less`), and for lines piped into `ssh -T`: the client
   is slow when what reads the output is, and has the status already, so closing early would cut the output with
   nobody told. The client closes its channel once it has passed all on, and that ends the wait. Until then the session holds its slot, as a login that
   does nothing does; a client that is gone is found by TCP's keepalive. */
#define SSH_EXEC_CLOSING_US (60 * 60 * 1000 * 1000ull)
/* lwIP send space required before sending exit status, EOF and channel close: wolfSSH must not
   hit would-block part way through them (wolfSSH_stream_exit cannot be resumed). tcp_sndbuf()
   room isn't enough on its own: tcp_write() copies into lwIP's heap (MEM_SIZE), which can be
   short while earlier output is unacknowledged, so the exit also waits until nothing sent is
   unacknowledged (ssh_session_tcp_acked(), #901). */
#define SSH_EXIT_MSGS_ROOM 512
#define SSH_EXIT_MSGS_QUEUE 8
/* Output flow control. The shell gets no more input while less than this share of rb_out is
   free, so a command's output always fits; a write that still finds rb_out full keeps the
   session moving for up to SSH_WRITE_WAIT_US before giving up on a client that isn't reading. */
#define SSH_OUTPUT_RESERVE_DIV 2
#define SSH_WRITE_WAIT_US (500 * 1000)
/* And all of one session's writes between two passes of ssh_server_service() together. */
#define SSH_PASS_WAIT_US (1000 * 1000)
#if defined(SOS_WATCHDOG_MS) && SOS_WATCHDOG_MS
_Static_assert(SOS_SSH_MAX_SHELLS * (SSH_PASS_WAIT_US / 1000) <= SOS_WATCHDOG_MS / 2,
	"every shell waiting in one pass takes at most half the watchdog's time");
#endif
/* A logged-in session takes no more input while wolfSSH holds more output than this, waiting for
   room in TCP (output_held()). Two channel packets: ordinary output leaves less than one behind,
   and a key exchange's packets beside it fit too, so what is typed (Ctrl-C), window adjusts and
   rekeys still get through to a client that reads slowly. */
#define SSH_OUTPUT_HELD_MAX (2 * DEFAULT_MAX_PACKET_SZ)
/* Stack a write that finds rb_out full needs to wait for room, beyond its own frame: the
   deepest paths below ssh_session_write(), from the -fstack-usage frames of a Release build
   (cd8ca3c9, 2026-12-04) summed along the call graph. Taking the client's input in
   (ssh_session_process_input(): wolfSSH_worker() and the packets it handles) takes 3096
   bytes; sending (ssh_session_flush(): a packet and its MAC, and the lwIP work send_cb runs
   as it releases the lock) 1960. Interrupts share core 0's stack and may need
   SSH_STACK_IRQ_RESERVE more at any point. A write called deeper than that doesn't wait: it
   takes what fits and drops the rest, as for a client that isn't reading. */
#define SSH_STACK_INPUT 3096
#define SSH_STACK_SEND 1960
#define SSH_STACK_IRQ_RESERVE 2048
/* A shell session's input: more wolfSSH_worker() calls in a pass while input waits, for up to
   this long (ssh_session_service()). */
#define SSH_INPUT_MORE_US 1000
/* Connections that have not logged in within this time are dropped (like sshd LoginGraceTime),
   so idle or stalled clients cannot hold every session slot. */
#define SSH_LOGIN_GRACE_US (30 * 1000 * 1000)
/* ...and after this time when every slot is in use, so a client that connects and then says
   nothing holds a slot others are waiting for only briefly. A login takes well under a second. */
#define SSH_LOGIN_GRACE_BUSY_US (5 * 1000 * 1000)
/* When every slot is in use, a new connection takes the place of one that hasn't logged in and
   is older than this (#1448): long enough for a login under way (about 0.1 s of work), so that
   the next connection doesn't end it, and short enough that keeping a slot this way takes
   reconnecting often enough for the penalty below. One that has offered a listed key may be
   waiting for its user (a passphrase, a security key): SSH_LOGIN_GRACE_BUSY_US. */
#define SSH_LOGIN_KEEP_US (2 * 1000 * 1000)
/* An address whose connections end without a login this many times within the window gets no
   new connections until it has stayed away for a whole window (every refused attempt restarts
   it). One that ends while every slot is in use counts SSH_PENALTY_FULL times: it kept others
   out. Successful logins don't count. Like OpenSSH's PerSourcePenalties. */
#define SSH_PENALTY_FAILS 30
#define SSH_PENALTY_FULL 2
#define SSH_PENALTY_WINDOW_US (60 * 1000 * 1000)
/* No connection is served in segments smaller than this, the least every IPv4 host takes. */
#define SSH_SEG_MIN 536
/* What a queued segment takes of lwIP's heap beside its buffer (config/lwipopts.h). A buffer
   is a full segment's, however little it holds (LWIP_NETIF_TX_SINGLE_PBUF). */
#define SSH_SEG_OVERHEAD 80
/* The room a connection needs before its login to go on: the reply to one message, three
   segments of TCP_MSS at most (the key exchange's). All such connections together are held to
   max_sessions times this, the share the heap's sizing gives the sessions. */
#define SSH_PRELOGIN_CONN_HEAP (3 * (TCP_MSS + SSH_SEG_OVERHEAD))
/* The priority of a connection logged in on, above those of the others: it may hold more receive
   buffers (the application's lwIP settings), and lwIP doesn't take its pcb for a new one. */
#define SSH_PRIO_LOGGED_IN (TCP_PRIO_NORMAL + 1)
/* Once a connection has left this many packet buffers here before its session takes its input,
   more stays with lwIP (ERR_MEM) until then. The first delivery is taken whole. */
#define SSH_HELD_PBUFS 2
/* TCP keepalive: probe after this much idle time, give up after COUNT unanswered probes. */
#define SSH_KEEPALIVE_IDLE_MS  60000
#define SSH_KEEPALIVE_INTVL_MS 10000
#define SSH_KEEPALIVE_COUNT    6

/* An address as text, in a buffer of the caller's (a compound literal that lives until the end
   of the enclosing block), not ip4addr_ntoa()'s one static buffer: that one is shared by
   interrupt context (accept, FIN) and thread context, so a coincident accept could swap the
   address in a log line (#522, audit F104). */
#define IP_STR(ip) ipaddr_ntoa_r((ip), (char[IPADDR_STRLEN_MAX]){0}, IPADDR_STRLEN_MAX)

#define SSH_PROTO_ID_STR "SSH-2.0-picoSSH wolfSSHv" LIBWOLFSSH_VERSION_STRING "\r\n"

#define SSH_BUSY_POLL_TIME SSH_POLL_TICKS(2000)
/* Refusals are reported in the log at most this often, counted, whatever their rate. */
#define SSH_BUSY_LOG_INTERVAL_US (10 * 1000000ull)
#define SSH_MSG_DISCONNECT_ID 1                     /* RFC 4253 section 11.1 */

/* Time a wolfSSH call and accumulate statistics in the server. */
#define SSH_TIMED(st, call) ({ \
	uint64_t _t0 = time_us_64(); \
	int _r = (call); \
	uint32_t _d = (uint32_t)(time_us_64() - _t0); \
	(st)->work_us_total += _d; \
	if (_d > (st)->work_us_max) (st)->work_us_max = _d; \
	(st)->work_calls++; \
	_r; })

static int global_log_level = LOG_ERR;

static const char *ssh_default_banner = "\r\npico-sshd\r\n\r\n";
static const char* connected_text = "Connected.\r\n";

/* Expects a variable `st` (ssh_server_t *) in scope. */
#ifndef LOG_MSG
#define LOG_MSG(...) { if (st) if (st->log_cb) st->log_cb(__VA_ARGS__); }
#endif



/* For a message about a session: logged in, from the verified key to the slot's close (that is
   not CS_CONNECT, which a logout leaves before the client closes its side). */
static int no_login(const ssh_session_t *ss)
{
	return ss->auth_key_len ? 0 : LOG_NOLOGIN;
}

static void ssh_server_log_msg(int priority, const char *format, ...)
{
	va_list ap;
	char *buf;
	char tstamp[32];
	size_t len;
	uint core = get_core_num();

	if ((priority & LOG_PRIMASK) > global_log_level)
		return;

	if (!(buf = heap_alloc(HEAP_NET, LOG_MAX_MSG_LEN)))
		return;

	va_start(ap, format);
	vsnprintf(buf, LOG_MAX_MSG_LEN, format, ap);
	va_end(ap);

	if ((len = strnlen(buf, LOG_MAX_MSG_LEN - 1)) > 0) {
		/* If string ends with \n, remove it. */
		if (buf[len - 1] == '\n')
			buf[len - 1] = 0;
	}


	uint64_t t = to_us_since_boot(get_absolute_time());
	snprintf(tstamp, sizeof(tstamp), "[%6llu.%06llu][%u]",
		(t / 1000000), (t % 1000000), core);
	printf("%s %s %s\n", tstamp, "pico-sshd:", buf);

	heap_release(HEAP_NET, buf);
}




ssh_server_t* ssh_server_new(unsigned max_sessions, size_t rxbuf_size, size_t txbuf_size)
{
	ssh_server_t *st;

	if (max_sessions < 1)
		return NULL;
	if (!(st = heap_zalloc(HEAP_NET, sizeof(ssh_server_t))))
		return NULL;
	if (max_sessions > SIZE_MAX / sizeof(ssh_session_t) ||
	    !(st->sessions = heap_zalloc(HEAP_NET, max_sessions * sizeof(ssh_session_t)))) {
		heap_release(HEAP_NET, st);
		return NULL;
	}

	st->max_sessions = max_sessions;
	st->log_cb = ssh_server_log_msg;
	st->auth_enabled = true;
	st->auth_cb = NULL;        /* set by the application; without one every login fails */
	st->port = SSH_DEFAULT_PORT;
	st->banner = ssh_default_banner;
	st->allow_connect_cb = NULL;
	st->max_auth_tries = 6;

	/* rb_tcp_in must hold a full TCP window: lwIP may deliver everything the window allows in
	   one pbuf chain (e.g. after reassembling out-of-order segments), and a chain that can
	   never fit would stall the connection. A connection starts with PICO_SSHD_TCP_WND_INITIAL
	   (rb_tcp_in this size); an SFTP session's grows to PICO_SSHD_TCP_WND, rb_tcp_in first
	   (ssh_session_grow_windows()). */
	st->tcp_in_size = PICO_SSHD_TCP_WND_INITIAL;
	st->rxbuf_size = rxbuf_size;
	st->txbuf_size = txbuf_size;

	/* Session buffers (tcp_in_size per connection, PICO_SSHD_TCP_WND for an SFTP session, and
	   rxbuf_size + txbuf_size more for a shell login) are allocated when a connection is set up and logs in, and freed when it
	   closes, so idle slots cost no heap. The
	   zeroed ring buffers from heap_zalloc() are valid empty buffers until then. */
	for (unsigned i = 0; i < max_sessions; i++) {
		ssh_session_t *ss = &st->sessions[i];
		ss->server = st;
		ss->index = i;
		ss->cstate = CS_NONE;
	}

	LOG_MSG(LOG_DEBUG, "ssh_server_new(%u,%u,%u): %p",
		max_sessions, rxbuf_size, txbuf_size, st);
	return st;
}


ssh_session_t *ssh_server_session(ssh_server_t *st, unsigned index)
{
	if (!st || index >= st->max_sessions)
		return NULL;
	return &st->sessions[index];
}


/* True if what tcp_write() would cut pcb's output into is under SSH_SEG_MIN: the least of the
   client's MSS and half the largest window it has offered. */
static bool segments_too_small(const struct tcp_pcb *pcb)
{
	return pcb->mss < SSH_SEG_MIN || pcb->snd_wnd_max / 2 < SSH_SEG_MIN;
}

/* What of lwIP's heap a connection that hasn't logged in is counted as holding. */
static uint32_t prelogin_conn_heap(const struct tcp_pcb *pcb)
{
	uint32_t mss = pcb->mss < TCP_MSS ? pcb->mss : TCP_MSS;
	return (uint32_t)tcp_sndqueuelen(pcb) * (mss + SSH_SEG_OVERHEAD);
}

/* The same for all of them, `but` left out: sessions before their login and the entries with
   no session. Under the lwIP lock. */
static uint32_t prelogin_heap(const ssh_server_t *st, const ssh_session_t *but)
{
	uint32_t held = 0;

	for (unsigned i = 0; i < st->max_sessions; i++) {
		const ssh_session_t *ss = &st->sessions[i];
		if (ss != but && ss->cstate == CS_ACCEPT && !ss->auth_key_len && ss->client)
			held += prelogin_conn_heap(ss->client);
	}
	for (unsigned i = 0; i < SSH_BUSY_MAX_PENDING; i++)
		if (st->busy[i].pcb)
			held += prelogin_conn_heap(st->busy[i].pcb);
	return held;
}

static uint32_t prelogin_heap_max(const ssh_server_t *st)
{
	return st->max_sessions * SSH_PRELOGIN_CONN_HEAP;
}

/* True if wolfSSH may go on with ss. Until a key is verified: only with nothing unacknowledged
   (or with just our version line out, reading the client's), and with room for a reply beside
   what the others hold. So a reply is queued whole. Under the lwIP lock. */
static bool prelogin_may_go_on(const ssh_session_t *ss)
{
	const ssh_server_t *st = ss->server;

	if (ss->cstate != CS_ACCEPT || ss->auth_key_len || !ss->client)
		return true;
	if (tcp_sndqueuelen(ss->client) > 0 &&
	    !(ss->ssh && ss->ssh->clientState == CLIENT_BEGIN && tcp_sndqueuelen(ss->client) == 1))
		return false;
	return prelogin_heap(st, ss) + SSH_PRELOGIN_CONN_HEAP <= prelogin_heap_max(st);
}

/* Reset a connection; its callbacks don't run. Under the lwIP lock. */
static void connection_abort(struct tcp_pcb *pcb)
{
	tcp_arg(pcb, NULL);
	tcp_sent(pcb, NULL);
	tcp_recv(pcb, NULL);
	tcp_err(pcb, NULL);
	tcp_poll(pcb, NULL, 0);
	tcp_abort(pcb);
}


/* --- lwIP side (interrupt context): buffer input and flag work, nothing else ------------ */

/* Input or a closed connection for the session: wake the main loop (wake-on-event.md §3.3). A
   connection that hasn't logged in gets the class whose passes are spaced (decision 5); an SFTP
   session one that isn't typing (decision 8). */
static void session_wake(const ssh_session_t *ss)
{
	uint32_t cls = WAKE_SSH_PRE;
	if (ss->cstate == CS_CONNECT)
		cls = ss->sftp ? WAKE_SSH_SFTP :
		      ss->index < WAKE_SSH_SLOTS ? WAKE_SSH_IN(ss->index) : WAKE_SSH_PRE;
	loop_wake(cls);
}

/* Output room for the session (an ACK, or the poll's retry of a refused send): its own class
   for a logged-in shell, so a job waiting for input isn't woken by every ACK of a transfer. */
static void session_wake_room(const ssh_session_t *ss)
{
	uint32_t cls = WAKE_SSH_PRE;
	if (ss->cstate == CS_CONNECT)
		cls = ss->sftp ? WAKE_SSH_SFTP :
		      ss->index < WAKE_SSH_SLOTS ? WAKE_SSH_ROOM(ss->index) : WAKE_SSH_PRE;
	loop_wake(cls);
}

static err_t ssh_server_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
	ssh_session_t *ss = (ssh_session_t*)arg;

	(void)pcb;
	(void)len;
	if (ss) {
		ss->work_pending = true;	/* send buffer space freed: retry pending output */
		ss->output_taken = true;	/* the client is reading (#902) */
		session_wake_room(ss);
	}
	return ERR_OK;
}


static err_t ssh_server_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
	ssh_session_t *ss = (ssh_session_t*)arg;
	ssh_server_t *st = ss ? ss->server : NULL;
	struct pbuf *buf;
	size_t len;

	if (!ss) {
		if (p)
			pbuf_free(p);
		return ERR_OK;
	}

	if (!p) {
		/* Connection closed by client: tear down in ssh_server_service(). */
		LOG_MSG(LOG_AUTH | no_login(ss) | LOG_NOTICE, "SSH client closed connection from %s:%u",
			IP_STR(&pcb->remote_ip), pcb->remote_port);
		ss->peer_closed = true;
		session_wake(ss);
		return ERR_OK;
	}
	if (err != ERR_OK) {
		/* Not expected (lwIP always passes ERR_OK). Returning an error would make lwIP keep
		   the pbuf, so consume it here and treat the connection as failed. */
		LOG_MSG(LOG_WARNING, "ssh_server_recv: error received: %d", err);
		pbuf_free(p);
		ss->peer_closed = true;
		session_wake(ss);
		return ERR_OK;
	}

	/* The buffers are allocated by ssh_session_setup() in thread context (this callback runs in
	   interrupt context, where the heap must not be used). Hold input that arrives before then;
	   the window isn't reopened until wolfSSH consumes data, so it can't exceed the session's
	   window (ss->tcp_wnd, PICO_SSHD_TCP_WND_INITIAL until an SFTP session grows it), which
	   rb_tcp_in holds. */
	if (!ss->rb_tcp_in.buf) {
		if (ss->rx_held &&
		    pbuf_clen(ss->rx_held) + pbuf_clen(p) > SSH_HELD_PBUFS)
			return ERR_MEM;
		ss->rx_bytes += p->tot_len;
		if (ss->rx_held)
			pbuf_cat(ss->rx_held, p);
		else
			ss->rx_held = p;
		ss->work_pending = true;
		session_wake(ss);
		return ERR_OK;
	}

	/* The window is only reopened (tcp_recved) as receive_cb() hands bytes to wolfSSH, and
	   rb_tcp_in holds at least the session's window, so the data always fits. Should it not, ERR_MEM makes
	   lwIP keep the pbuf chain and redeliver it later. */
	len = p->tot_len;
	if (len > ssh_ringbuffer_free(&ss->rb_tcp_in)) {
		ss->rx_refused++;
		ss->work_pending = true;
		return ERR_MEM;
	}
	ss->rx_bytes += len;
	for (buf = p; buf; buf = buf->next)
		ssh_ringbuffer_add(&ss->rb_tcp_in, buf->payload, buf->len, false);
	pbuf_free(p);

	ss->work_pending = true;
	session_wake(ss);
	return ERR_OK;
}


static err_t ssh_server_poll(void *arg, struct tcp_pcb *pcb)
{
	ssh_session_t *ss = (ssh_session_t*)arg;

	(void)pcb;
	/* Only a send refused with nothing of the session queued in TCP needs the retry: no ACK
	   will come for it. A send refused with data queued is restarted by the sent callback, input
	   by the recv callback, and the deadlines are checked every pass; an idle session is left
	   alone (#1225). See send_cb(). */
	if (ss && ss->send_blocked) {
		ss->work_pending = true;
		session_wake_room(ss);
	}
	return ERR_OK;
}


static void ssh_server_err(void *arg, err_t err)
{
	ssh_session_t *ss = (ssh_session_t*)arg;
	ssh_server_t *st = ss ? ss->server : NULL;

	if (!ss)
		return;

	/* lwIP has already freed the pcb. Forget it here and let ssh_server_service() free the
	   wolfSSH session, which may be in use by thread context right now. */
	ss->client = NULL;
	ss->peer_closed = true;
	session_wake(ss);

	if (err == ERR_RST) {
		LOG_MSG(LOG_ERR,"SSH client disconnected: connection reset");
	} else if (err != ERR_ABRT) {
		LOG_MSG(LOG_ERR,"ssh_server_err: client connection error: %d", err);
	}
}


static err_t close_client_connection(struct tcp_pcb *pcb, uint32_t wnd)
{
	err_t err = ERR_OK;

	tcp_arg(pcb, NULL);
	tcp_sent(pcb, NULL);
	tcp_recv(pcb, NULL);
	tcp_err(pcb, NULL);
	tcp_poll(pcb, NULL, 0);

	/* Give back the window taken at accept (wnd: what the connection has now, the initial one
	   or an SFTP session's grown one): lwIP resets a connection closed with less than TCP_WND
	   open, as it would one whose data the application never took. Data not taken still
	   leaves it short, and that still resets. */
	if (wnd < TCP_WND)
		pcb->rcv_wnd += (tcpwnd_size_t)(TCP_WND - wnd);	/* at most TCP_WND */
	if ((err = tcp_close(pcb)) != ERR_OK) {
		tcp_abort(pcb);
		err = ERR_ABRT;
	}

	return err;
}


/* --- per-address penalty (callers hold the lwIP lock or run in interrupt context) -------- */

static ssh_penalty_t *penalty_find(ssh_server_t *st, const ip_addr_t *ip)
{
	uint64_t now = time_us_64();

	for (int i = 0; i < SSH_PENALTY_SLOTS; i++) {
		ssh_penalty_t *p = &st->penalties[i];
		if (p->fails && now - p->start_us > SSH_PENALTY_WINDOW_US)
			p->fails = 0;	/* window over: forgotten */
		if (p->fails && ip_addr_cmp(&p->ip, ip))
			return p;
	}
	return NULL;
}

/* A connection from ip ended without logging in, which counts `weight` times. Returns true if
   that reached the limit. */
static bool penalty_note_failure(ssh_server_t *st, const ip_addr_t *ip, uint8_t weight)
{
	ssh_penalty_t *p = penalty_find(st, ip);

	if (!p) {
		/* A free entry, or else the one whose window started first among those not yet at
		   the limit: a blocked address keeps its entry, so rotating through more addresses
		   than there are entries can't free one (#523, audit F097). All blocked: not
		   tracked. */
		p = NULL;
		for (int i = 0; i < SSH_PENALTY_SLOTS; i++) {
			ssh_penalty_t *q = &st->penalties[i];
			if (!q->fails) {
				p = q;
				break;
			}
			if (q->fails < SSH_PENALTY_FAILS && (!p || q->start_us < p->start_us))
				p = q;
		}
		if (!p)
			return false;
		ip_addr_set(&p->ip, ip);
		p->fails = 0;
		p->start_us = time_us_64();
	}
	bool under = p->fails < SSH_PENALTY_FAILS;
	p->fails = p->fails > 255 - weight ? 255 : (uint8_t)(p->fails + weight);
	return under && p->fails >= SSH_PENALTY_FAILS;
}

/* True if new connections from ip are refused for now; an attempt restarts the window. */
static bool penalty_blocked(ssh_server_t *st, const ip_addr_t *ip)
{
	ssh_penalty_t *p = penalty_find(st, ip);

	if (!p || p->fails < SSH_PENALTY_FAILS)
		return false;
	p->start_us = time_us_64();
	return true;
}


/* Free a closed session's wolfSSH state. Not under the lwIP lock (#525, audit F122):
   wolfSSH_free() closes the session's open SFTP files, and f_close() writes the card, which
   would hold up all networking meanwhile (the lwIP worker waits for the lock). Thread context;
   called where the lock is free: after each service pass, before a slot is set up again, and
   by ssh_server_start()/ssh_server_destroy() after they release it. */
static void free_dead(ssh_session_t *ss)
{
	if (ss->ssh_dead) {
		wolfSSH_free(ss->ssh_dead);
		ss->ssh_dead = NULL;
	}
}

static void free_dead_all(ssh_server_t *st)
{
	for (unsigned i = 0; i < st->max_sessions; i++)
		free_dead(&st->sessions[i]);
}

/* True if a new connection would find no slot (find_free_session()). Under the lwIP lock. */
static bool all_slots_in_use(const ssh_server_t *st)
{
	for (unsigned i = 0; i < st->max_sessions; i++) {
		const ssh_session_t *ss = &st->sessions[i];
		if (ss->cstate == CS_NONE || ssh_session_given_up(ss))
			return false;
	}
	return true;
}

static err_t connection_end(ssh_server_t *st, struct tcp_pcb *pcb, uint32_t wnd);

static void out_err_free(ssh_session_t *ss)
{
	heap_release(HEAP_NET, ss->out_err);
	ss->out_err = NULL;
	ss->out_err_queued = 0;
}


/* Tear down a session and free its slot. Thread context only; takes the lwIP lock (recursive),
   so callers may already hold it. The wolfSSH state is only detached here (ssh_dead) and freed
   by free_dead() once the lock is free. */
static err_t ssh_close_session(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	err_t err = ERR_OK;

	cyw43_arch_lwip_begin();
	/* Never logged in: counts against its address. Not if its login went through and there was
	   no place for SFTP: a client that tries again isn't guessing. */
	bool never_logged_in = ss->cstate == CS_ACCEPT;
	bool penalized = never_logged_in && !ss->sftp_refused &&
		penalty_note_failure(st, &ss->remote_ip, all_slots_in_use(st) ? SSH_PENALTY_FULL : 1);
	ss->cstate = CS_NONE;
	ss->login[0] = 0;
	ss->auth_key_len = 0;
	ss->auth_user = SSH_AUTH_USER_NONE;
	ss->work_pending = false;
	ss->peer_closed = false;
	ss->setup_pending = false;
	ss->eof_received = false;
	ss->exit_sent = false;
	ss->output_stalled = false;
	ss->send_blocked = false;
	ss->held_back = false;
	if (ss->client) {
		if (never_logged_in)
			err = connection_end(st, ss->client, ss->tcp_wnd);
		else
			err = close_client_connection(ss->client, ss->tcp_wnd);
		ss->client = NULL;
	}
	if (ss->ssh) {
		if (ss->ssh_dead)	/* can't happen: freed before the slot was set up again */
			wolfSSH_free(ss->ssh_dead);
		ss->ssh_dead = ss->ssh;
		ss->ssh = NULL;
	}
	if (ss->rx_held) {
		pbuf_free(ss->rx_held);
		ss->rx_held = NULL;
	}
	/* Release the session buffers; the next connection in this slot allocates new ones. */
	ssh_ringbuffer_destroy(&ss->rb_tcp_in);
	ssh_ringbuffer_destroy(&ss->rb_in);
	ssh_ringbuffer_destroy(&ss->rb_out);
	out_err_free(ss);
	cyw43_arch_lwip_end();

	if (penalized) {
		char ip[IPADDR_STRLEN_MAX];
		ipaddr_ntoa_r(&ss->remote_ip, ip, sizeof(ip));
		LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH: too many connections from %s without a login; refusing it"
			" until it has been quiet for %u s", ip,
			(unsigned)(SSH_PENALTY_WINDOW_US / 1000000));
	}
	LOG_MSG(LOG_DEBUG, "ssh_close_session(%u): %d", ss->index, err);
	return err;
}


static ssh_session_t *find_free_session(ssh_server_t *st)
{
	for (unsigned i = 0; i < st->max_sessions; i++)
		if (st->sessions[i].cstate == CS_NONE)
			return &st->sessions[i];

	/* No free slot: reclaim one that is only waiting for its client to hang up. Such a session
	   has already sent its exit status and channel close (exit_sent; before that, thread context
	   is still flushing its output), and thread context only touches it under the lwIP lock
	   (ssh_session_service), so the TCP side can be closed here. Its
	   wolfSSH session is left for ssh_session_setup() to free: this runs in interrupt
	   context, where the (unlocked) heap must not be used. */
	for (unsigned i = 0; i < st->max_sessions; i++) {
		ssh_session_t *ss = &st->sessions[i];
		if (ssh_session_given_up(ss)) {
			if (ss->client) {
				close_client_connection(ss->client, ss->tcp_wnd);
				ss->client = NULL;
			}
			ss->cstate = CS_NONE;
			LOG_MSG(LOG_DEBUG, "reclaimed closing session %u", ss->index);
			return ss;
		}
	}
	return NULL;
}


/* With every slot in use: the session a new connection may take the place of (#1448), or NULL.
   Only one that hasn't logged in and has had its time to (SSH_LOGIN_KEEP_US, or
   SSH_LOGIN_GRACE_BUSY_US once it has offered a listed key): never one whose login has been
   verified (auth_key_len). The oldest, and one that offered no listed key first. Under the lwIP
   lock or in interrupt context; it only looks. */
static ssh_session_t *swap_victim(ssh_server_t *st)
{
	uint64_t now = time_us_64();
	ssh_session_t *v = NULL;

	for (unsigned i = 0; i < st->max_sessions; i++) {
		ssh_session_t *ss = &st->sessions[i];
		if (ss->cstate != CS_ACCEPT || ss->auth_key_len)
			continue;
		if (now - ss->accept_start_us <=
		    (ss->key_offered ? SSH_LOGIN_GRACE_BUSY_US : SSH_LOGIN_KEEP_US))
			continue;
		if (!v || (v->key_offered && !ss->key_offered) ||
		    (v->key_offered == ss->key_offered && ss->accept_start_us < v->accept_start_us))
			v = ss;
	}
	return v;
}


/* --- refusing connections when all slots are busy (interrupt context) ------------------ */

static void put_u32be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Build an unencrypted SSH binary packet (RFC 4253 section 6, before key exchange: no MAC,
   block size 8) carrying SSH_MSG_DISCONNECT. Returns its length, or 0 if buf is too small. */
static size_t build_disconnect_packet(uint8_t *buf, size_t size, uint32_t reason,
				const char *desc)
{
	size_t dlen = strlen(desc);
	size_t payload = 1 + 4 + 4 + dlen + 4;          /* msg, reason, description, language */
	size_t pad = 8 - ((4 + 1 + payload) % 8);
	if (pad < 4)
		pad += 8;
	size_t plen = 1 + payload + pad;                 /* padding_length byte + payload + pad */
	uint8_t *p = buf;

	if (4 + plen > size)
		return 0;
	put_u32be(p, plen); p += 4;
	*p++ = (uint8_t)pad;                              /* 4..11 */
	*p++ = SSH_MSG_DISCONNECT_ID;
	put_u32be(p, reason); p += 4;
	put_u32be(p, dlen); p += 4;
	memcpy(p, desc, dlen); p += dlen;
	put_u32be(p, 0); p += 4;                          /* language tag: empty */
	memset(p, 0, pad); p += pad;
	return (size_t)(p - buf);
}

/* A free entry for a connection with no session, or NULL. */
static busy_pcb_t *busy_find(ssh_server_t *st)
{
	for (unsigned i = 0; i < SSH_BUSY_MAX_PENDING; i++)
		if (!st->busy[i].pcb)
			return &st->busy[i];
	return NULL;
}

/* Free a refused connection's slot (its pcb closed, or freed by lwIP). */
static void busy_slot_free(busy_pcb_t *b)
{
	if (!b || !b->pcb)
		return;
	b->pcb = NULL;
	if (b->st->busy_pending)
		b->st->busy_pending--;
	loop_wake(WAKE_SSH_PRE);	/* a session may have waited for the room */
}

static err_t busy_release(busy_pcb_t *b, struct tcp_pcb *pcb)
{
	err_t res = ERR_OK;

	tcp_arg(pcb, NULL);
	tcp_sent(pcb, NULL);
	tcp_recv(pcb, NULL);
	tcp_err(pcb, NULL);
	tcp_poll(pcb, NULL, 0);
	/* A client that hangs up without having taken all it was sent is reset. */
	if (tcp_sndqueuelen(pcb) > 0 || tcp_close(pcb) != ERR_OK) {
		tcp_abort(pcb);
		res = ERR_ABRT;
	}
	busy_slot_free(b);
	return res;
}

static err_t busy_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
	(void)err;
	if (!p)		/* client hung up after reading the message */
		return busy_release((busy_pcb_t*)arg, pcb);
	/* Discard the client's version string / KEXINIT; closing while data is still arriving
	   would make lwIP send a reset, which can destroy the unread message at the client. */
	tcp_recved(pcb, p->tot_len);
	pbuf_free(p);
	return ERR_OK;
}

/* The client didn't hang up in time: reset the connection. busy_release()'s tcp_close() would
   leave the pcb in FIN_WAIT until the client closes too (TCP_FIN_WAIT_TIMEOUT, 20 s, or longer
   if it doesn't acknowledge), no longer counted in busy_pending, and lwIP doesn't reclaim those
   for a new connection: a client that keeps connecting while every slot is in use could fill
   the pcb table and shut out all TCP, SOS's own outbound connections included (#1123). A
   client that reads the message hangs up well before this. */
static err_t busy_poll(void *arg, struct tcp_pcb *pcb)
{
	tcp_arg(pcb, NULL);
	tcp_recv(pcb, NULL);
	tcp_err(pcb, NULL);
	tcp_poll(pcb, NULL, 0);
	tcp_abort(pcb);
	busy_slot_free((busy_pcb_t*)arg);
	return ERR_ABRT;
}

static void busy_err(void *arg, err_t err)
{
	(void)err;
	busy_slot_free((busy_pcb_t*)arg);	/* pcb already freed by lwIP */
}

/* Keep a connection with no session until the client hangs up (busy_recv()), or reset it
   (busy_poll()). Under the lwIP lock, or in interrupt context. */
static void busy_hold(ssh_server_t *st, busy_pcb_t *b, struct tcp_pcb *pcb)
{
	b->st = st;
	b->pcb = pcb;
	b->ended = false;
	tcp_arg(pcb, b);
	tcp_sent(pcb, NULL);
	tcp_recv(pcb, busy_recv);
	tcp_err(pcb, busy_err);
	tcp_poll(pcb, busy_poll, SSH_BUSY_POLL_TIME);
	st->busy_pending++;
}

/* A connection that never logged in ends: our side is shut down, behind whatever is queued
   (the reason, say), and it is kept like a refused one: closed once the client has closed too
   and taken everything, reset after the time a refused one has, or at once if no entry is
   free. Under the lwIP lock. */
static err_t connection_end(ssh_server_t *st, struct tcp_pcb *pcb, uint32_t wnd)
{
	busy_pcb_t *b = busy_find(st);

	if (!b || tcp_shutdown(pcb, 0, 1) != ERR_OK) {
		connection_abort(pcb);
		return ERR_ABRT;
	}
	if (wnd < TCP_WND)	/* room for what the client still sends, its FIN included */
		tcp_recved(pcb, (u16_t)(TCP_WND - wnd));
	busy_hold(st, b, pcb);
	b->ended = true;
	return ERR_OK;
}

/* The reply to a client when all sessions are in use: our version string and an SSH disconnect
   message. Built once, in thread context (ssh_server_open), into st->busy_msg. */
static void build_busy_msg(ssh_server_t *st)
{
	char desc[96];
	size_t id_len = strlen(SSH_PROTO_ID_STR);
	size_t len = 0;

	st->busy_msg_len = 0;
	snprintf(desc, sizeof(desc),
		"Too many connections: all %u SSH sessions are in use, try again later",
		st->max_sessions);
	if (id_len < sizeof(st->busy_msg))
		len = build_disconnect_packet(st->busy_msg + id_len, sizeof(st->busy_msg) - id_len,
					WOLFSSH_DISCONNECT_TOO_MANY_CONNECTIONS, desc);
	if (!len) {
		LOG_MSG(LOG_ERR, "ssh_server_open: no room for the 'sessions in use' reply");
		return;
	}
	memcpy(st->busy_msg, SSH_PROTO_ID_STR, id_len);
	st->busy_msg_len = (uint16_t)(id_len + len);
}

/* Tell the client all sessions are in use: queue the reply built by build_busy_msg(), then
   close once the client hangs up, or reset the connection if it doesn't (busy_poll()).
   Interrupt context (or the lwIP lock, ssh_wait_service()), and anyone who can reach the port
   can cause it as often as they like, so it formats and logs nothing (ssh_busy_log_service()
   reports it). Returns ERR_OK if handled; anything else makes lwIP reset the connection. */
static err_t ssh_server_reject_busy(ssh_server_t *st, struct tcp_pcb *pcb)
{
	busy_pcb_t *b;

	st->rejected_busy++;
	ip_addr_set(&st->busy_last_ip, &pcb->remote_ip);
	st->busy_last_port = pcb->remote_port;

	if (!st->busy_msg_len || segments_too_small(pcb))
		return ERR_MEM;
	/* With no entry free, one kept only for a connection that has ended makes room. */
	b = busy_find(st);
	for (unsigned i = 0; !b && i < SSH_BUSY_MAX_PENDING; i++) {
		if (st->busy[i].ended) {
			b = &st->busy[i];
			connection_abort(b->pcb);
			busy_slot_free(b);
		}
	}
	if (!b || prelogin_heap(st, NULL) + TCP_MSS + SSH_SEG_OVERHEAD > prelogin_heap_max(st))
		return ERR_MEM;

	if (tcp_write(pcb, st->busy_msg, st->busy_msg_len, TCP_WRITE_FLAG_COPY) != ERR_OK)
		return ERR_MEM;

	busy_hold(st, b, pcb);
	tcp_output(pcb);
	return ERR_OK;
}


/* A connection the server keeps, for a slot now or in a moment (connection_wait()): its TCP
   options and windows. Interrupt context, in the accept callback. */
static void connection_prepare(struct tcp_pcb *pcb)
{
	/* Notice clients that vanish without closing (e.g. dropped off Wi-Fi); an idle shell sends
	   nothing, so otherwise the slot would be held forever. */
	tcp_setprio(pcb, TCP_PRIO_NORMAL);	/* half-open no more: not reclaimed (#486) */
	ip_set_option(pcb, SOF_KEEPALIVE);
	pcb->keep_idle = SSH_KEEPALIVE_IDLE_MS;
	pcb->keep_intvl = SSH_KEEPALIVE_INTVL_MS;
	pcb->keep_cnt = SSH_KEEPALIVE_COUNT;

	/* Like TCP_NODELAY in other SSH servers. With Nagle, a packet smaller than the MSS waits
	   for the previous one to be ACKed, and clients delay ACKs (~40 ms): output written in
	   small pieces (a shell job printing a file) then crawled at ~1 KB per round trip. */
	tcp_nagle_disable(pcb);
	/* The session's window (PICO_SSHD_TCP_WND_INITIAL): nothing has been received yet (lwIP calls
	   accept before it takes any data the handshake's last ACK carries), so rb_tcp_in, which
	   is that size, holds whatever the window lets in. The SYN-ACK already went out offering
	   TCP_WND, and the edge only comes down with our next segment, so a client may send more
	   than this before then. That is harmless: an SSH client's first flight (banner, KEXINIT)
	   is ~2 KB and then waits for ours. Once rb_tcp_in exists, data that doesn't fit gets
	   ERR_MEM and lwIP redelivers it; before that, held input larger than rb_tcp_in fails
	   ssh_session_setup() and only that session is closed. */
#if PICO_SSHD_TCP_WND_INITIAL < TCP_WND
	pcb->rcv_wnd = pcb->rcv_ann_wnd = PICO_SSHD_TCP_WND_INITIAL;
	/* And the edge the window is announced up to. The SYN-ACK set it at TCP_WND, and lwIP
	   keeps an edge rather than move it back (tcp_update_rcv_ann_wnd()): the first data to
	   arrive (the client's banner comes at once) would otherwise have every ACK announce the
	   SYN-ACK's window, and the client send past what is open, which lwIP drops, for that
	   much of the connection's first bytes. */
	pcb->rcv_ann_right_edge = pcb->rcv_nxt + PICO_SSHD_TCP_WND_INITIAL;
#endif
	/* And what it may queue for sending (PICO_SSHD_TCP_SND_BUF). Nothing has been written
	   yet, so snd_buf is still TCP_SND_BUF: lwIP lowers it by each tcp_write() and raises it
	   only by data acknowledged (tcp_receive()), so it never climbs back above this. */
#if PICO_SSHD_TCP_SND_BUF < TCP_SND_BUF
	pcb->snd_buf = PICO_SSHD_TCP_SND_BUF;
#endif
}

/* Give a prepared connection its slot (free: find_free_session(), or just closed). Interrupt
   context, or thread context under the lwIP lock. */
static void session_take(ssh_session_t *ss, struct tcp_pcb *pcb)
{
	ssh_server_t *st = ss->server;

	LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH accepted connection from %s:%u (session %u)",
		IP_STR(&pcb->remote_ip), pcb->remote_port, ss->index + 1);

	/* The wolfSSH session is created by ssh_session_setup() in thread context: wolfSSH_new()
	   allocates, and this callback runs in interrupt context. rb_in and rb_out are reset there
	   too; rb_tcp_in is reset here because input may arrive before the thread gets to it. */
	ssh_ringbuffer_flush(&ss->rb_tcp_in);

	ss->setup_pending = true;
	ss->eof_received = false;
	ss->sftp = false;
	ss->sftp_refused = false;
	ss->exec = false;
	ss->wait_reader = false;
	ss->output_lost = false;
	ss->exit_status = 0;
	ss->busy = false;
	ss->exit_sent = false;
	ss->output_stalled = false;
	ss->client = pcb;
	ip_addr_set(&ss->remote_ip, &pcb->remote_ip);
	ss->auth_tries = 0;
	ss->key_offered = false;
	ss->login[0] = 0;
	ss->auth_key_len = 0;
	ss->auth_user = SSH_AUTH_USER_NONE;
	ss->session_id = 0;
	ss->handshake_us = 0;
	ss->ssh_wnd = 0;
	ss->tcp_wnd = PICO_SSHD_TCP_WND_INITIAL;	/* connection_prepare() set it */
	ss->rx_bytes = 0;
	ss->rx_refused = 0;
	ss->accept_start_us = time_us_64();
	ss->busy_at_accept = st->rejected_busy;
	ss->peer_closed = false;
	ss->send_blocked = false;
	ss->held_back = false;
	ss->work_pending = true;
	ss->cstate = CS_ACCEPT;
	tcp_arg(pcb, ss);
	tcp_sent(pcb, ssh_server_sent);
	tcp_recv(pcb, ssh_server_recv);
	tcp_poll(pcb, ssh_server_poll, SSH_CLIENT_POLL_TIME);
	tcp_err(pcb, ssh_server_err);
	loop_wake(WAKE_SSH_PRE);	/* its handshake starts in the next pass */
}


/* --- a connection waiting for a slot (#1448) ------------------------------------------- */

/* Every slot is in use and one of them may be given up (swap_victim()). Thread context may be
   working on that session right now, so the accept callback only parks the new connection
   (st->waiting, one at a time) and ssh_wait_service() makes the swap in the next pass. What the
   client sends meanwhile is held: at most the window connection_prepare() left open. */

static void wait_forget(ssh_server_t *st)
{
	if (st->waiting_held)
		pbuf_free(st->waiting_held);
	st->waiting_held = NULL;
	st->waiting = NULL;
}

static err_t wait_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
	ssh_server_t *st = arg;

	(void)err;
	if (!p) {	/* the client gave up */
		wait_forget(st);
		return close_client_connection(pcb, PICO_SSHD_TCP_WND_INITIAL);
	}
	if (st->waiting_held && pbuf_clen(st->waiting_held) + pbuf_clen(p) > SSH_HELD_PBUFS)
		return ERR_MEM;
	if (st->waiting_held)
		pbuf_cat(st->waiting_held, p);
	else
		st->waiting_held = p;
	return ERR_OK;
}

static void wait_err(void *arg, err_t err)
{
	(void)err;
	wait_forget(arg);	/* pcb already freed by lwIP */
}

static void connection_wait(ssh_server_t *st, struct tcp_pcb *pcb)
{
	st->waiting = pcb;
	tcp_arg(pcb, st);
	tcp_recv(pcb, wait_recv);
	tcp_err(pcb, wait_err);
	loop_wake(WAKE_SSH_PRE);
}

/* Give the waiting connection its slot: a free one, or that of a session that has had its time
   to log in. Thread context, before the sessions' service: none of them is being worked on. */
static void ssh_wait_service(ssh_server_t *st)
{
	if (!st->waiting)	/* the usual case, without the lock */
		return;
	cyw43_arch_lwip_begin();
	struct tcp_pcb *pcb = st->waiting;
	if (!pcb) {
		cyw43_arch_lwip_end();
		return;
	}
	ssh_session_t *ss = find_free_session(st);
	if (!ss && (ss = swap_victim(st))) {
		LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH connection from %s (session %u) dropped: not logged"
			" in, and another is waiting", IP_STR(&ss->remote_ip), ss->index + 1);
		st->dropped_stale++;
		/* Reset, not closed: a client that never closes its side would leave lwIP's pcb in
		   FIN_WAIT, and enough of those fill the pcb table (as #1123). */
		if (ss->client) {
			connection_abort(ss->client);
			ss->client = NULL;
		}
		ssh_close_session(ss);
	}
	struct pbuf *held = st->waiting_held;
	st->waiting = NULL;
	st->waiting_held = NULL;
	if (ss) {
		session_take(ss, pcb);
		/* As ssh_server_recv() does: into the buffer if the slot kept one (a reclaimed
		   closing session's), else held for ssh_session_setup(). */
		if (held)
			ssh_server_recv(ss, pcb, held, ERR_OK);
	} else {	/* it logged in meanwhile: refused after all */
		if (held) {
			tcp_recved(pcb, held->tot_len);
			pbuf_free(held);
		}
#if PICO_SSHD_TCP_WND_INITIAL < TCP_WND
		pcb->rcv_wnd += (tcpwnd_size_t)(TCP_WND - PICO_SSHD_TCP_WND_INITIAL);
#endif
		if (ssh_server_reject_busy(st, pcb) != ERR_OK)
			connection_abort(pcb);
	}
	cyw43_arch_lwip_end();
}


static err_t ssh_server_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
	ssh_server_t *st = (ssh_server_t*)arg;
	ssh_session_t *ss;

	if (!pcb || err != ERR_OK) {
		LOG_MSG(LOG_ERR, "ssh_server_accept: failure: %d", err);
		return ERR_VAL;
	}

	if (segments_too_small(pcb))
		return ERR_MEM;		/* lwIP resets the connection */

	if (st->allow_connect_cb) {
		if (st->allow_connect_cb(&pcb->remote_ip) <= 0) {
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_ERR, "SSH connection rejected from %s",
				IP_STR(&pcb->remote_ip));
			return ERR_MEM;
		}
	}

	if (penalty_blocked(st, &pcb->remote_ip)) {
		st->rejected_penalty++;
		return ERR_MEM;		/* lwIP resets the connection */
	}

	/* No slot, and none to be had: refused. Otherwise it gets a free one, or (one waits at a
	   time) that of a connection that has had its time to log in. */
	ss = find_free_session(st);
	if (!ss && (st->waiting || !swap_victim(st)))
		return ssh_server_reject_busy(st, pcb);

	connection_prepare(pcb);
	if (ss)
		session_take(ss, pcb);
	else
		connection_wait(st, pcb);
	return ERR_OK;
}


/* --- wolfSSH side (thread context) ----------------------------------------------------- */

/* After tcp_recved() for a session on the initial window (a shell's; SFTP grows it). lwIP sends a
   window update at once only when the window has grown by TCP_WND_UPDATE_THRESHOLD since the last
   segment out (2 segments in SOS, all of a 2-segment window); otherwise the update waits for the
   next segment out or the delayed ACK, up to 250 ms, while a client out of window waits for it
   (measured on a board: logins about 200 ms slower). So send it once a segment's worth is open,
   by lwIP's own test with that threshold (tcp_update_rcv_ann_wnd()). Under the lwIP lock. */
static void ssh_session_window_update(ssh_session_t *ss)
{
#if PICO_SSHD_TCP_WND_INITIAL < PICO_SSHD_TCP_WND
	struct tcp_pcb *pcb = ss->client;

	if (pcb && ss->tcp_wnd < PICO_SSHD_TCP_WND &&
	    (int32_t)(pcb->rcv_nxt + pcb->rcv_wnd - pcb->rcv_ann_right_edge) >= (int32_t)TCP_MSS) {
		tcp_set_flags(pcb, TF_ACK_NOW);
		tcp_output(pcb);
	}
#else
	(void)ss;
#endif
}


/* True while the server takes no more of a logged-in session's input: over SSH_OUTPUT_HELD_MAX
   of its output is held. It waits in rb_tcp_in, then in the client. An ACK makes room for the
   output, and its sent callback (or the poll, for a send that found lwIP's heap short) flags the
   session, so reading goes on without anything more from the client. */
static bool output_held(const ssh_session_t *ss)
{
	return (ss->cstate == CS_CONNECT || ss->cstate == CS_CLOSING) && ss->ssh &&
		ss->ssh->outputBuffer.length - ss->ssh->outputBuffer.idx > SSH_OUTPUT_HELD_MAX;
}

/* Input from the network that wolfSSH may take now. */
static bool tcp_input_waiting(const ssh_session_t *ss)
{
	return ssh_ringbuffer_used(&ss->rb_tcp_in) > 0 && !output_held(ss);
}

static int receive_cb(WOLFSSH* ssh, void* buf, word32 buf_len, void *ctx)
{
	ssh_session_t *ss = ctx;
	size_t size;
	int res;

	if (!ss)
		return WS_CBIO_ERR_GENERAL;

	if (output_held(ss))
		return ss->peer_closed ? WS_CBIO_ERR_CONN_CLOSE : WS_CBIO_ERR_WANT_READ;

	/* rb_tcp_in is filled by ssh_server_recv() in interrupt context. */
	cyw43_arch_lwip_begin();
	if ((size = ssh_ringbuffer_used(&ss->rb_tcp_in)) < 1) {
		cyw43_arch_lwip_end();
		return ss->peer_closed ? WS_CBIO_ERR_CONN_CLOSE : WS_CBIO_ERR_WANT_READ;
	}
	if (!prelogin_may_go_on(ss)) {
		ss->held_back = true;
		cyw43_arch_lwip_end();
		return WS_CBIO_ERR_WANT_READ;
	}
	if (size > buf_len)
		size = buf_len;
	/* wolfSSH asks for more than the version line and would keep what follows it, to work
	   through without asking again. */
	if (ss->cstate == CS_ACCEPT && ssh->clientState == CLIENT_BEGIN)
		size = 1;
	res = ssh_ringbuffer_read(&ss->rb_tcp_in, buf, size);
	if (res == 0 && ss->client) {
		tcp_recved(ss->client, (u16_t)size);	/* size <= rb_tcp_in size < 64K */
		ssh_session_window_update(ss);
	}
	cyw43_arch_lwip_end();

	return (res == 0 ? (int)size : 0);
}


static int send_cb(WOLFSSH* ssh, void* buf, word32 buf_len, void *ctx)
{
	ssh_session_t *ss = ctx;
	err_t err;

	(void)ssh;
	if (!ss)
		return WS_CBIO_ERR_GENERAL;

	if (buf_len < 1)
		return 0;

	/* Called from thread context (ssh_server_service): lwIP needs the lock. */
	cyw43_arch_lwip_begin();
	if (!ss->client) {
		cyw43_arch_lwip_end();
		return WS_CBIO_ERR_CONN_CLOSE;
	}
	if (segments_too_small(ss->client)) {	/* as at accept: neither falls later */
		ssh_server_t *st = ss->server;
		connection_abort(ss->client);
		ss->client = NULL;
		ss->peer_closed = true;
		cyw43_arch_lwip_end();
		session_wake(ss);
		LOG_MSG(LOG_AUTH | no_login(ss) | LOG_NOTICE, "SSH session %u reset: segments under %u bytes",
			ss->index + 1, (unsigned)SSH_SEG_MIN);
		return WS_CBIO_ERR_CONN_CLOSE;
	}
	/* Queue what fits; wolfSSH calls again with the rest (it handles partial sends). */
	word32 len = tcp_sndbuf(ss->client);
	if (len > buf_len)
		len = buf_len;
	err = len > 0 ? tcp_write(ss->client, buf, (u16_t)len, TCP_WRITE_FLAG_COPY) : ERR_MEM;
	/* Read by the poll callback, in interrupt context: set and cleared under the lock. Only
	   with nothing queued: then no ACK, and so no sent callback, will restart the send. */
	ss->send_blocked = err != ERR_OK && tcp_sndqueuelen(ss->client) == 0;
	if (err == ERR_OK) {
		tcp_output(ss->client);
		ss->sent += len;
	}
	cyw43_arch_lwip_end();

	/* I/O callbacks report WS_CBIO_ERR_* codes. WS_WANT_WRITE is not one: wolfSSH treated it
	   as a socket error, killing the session (and duplicating the unsent packet) whenever the
	   TCP send buffer filled. What restarts the send: the sent callback, once the client ACKs
	   what is queued (lwIP's own timers send it on, probing a zero window too). With nothing
	   queued (tcp_write() short of lwIP's heap, which other connections hold) no ACK comes, so
	   send_blocked has the poll retry it every SSH_CLIENT_POLL_TIME until a send goes through
	   (#1225). A client that stops reading thus costs no poll work. */
	return err == ERR_OK ? (int)len : WS_CBIO_ERR_WANT_WRITE;
}


static int user_auth_types_cb(WOLFSSH *ssh, void *ctx)
{
	ssh_session_t *ss = ctx;
	ssh_server_t *st = ss ? ss->server : NULL;
	int ret = 0;

	if (!ssh || !st)
		return WS_BAD_ARGUMENT;

	if (!st->auth_enabled)
		return WOLFSSH_USERAUTH_NONE;
	if (st->auth_cb)
		ret |= WOLFSSH_USERAUTH_PUBLICKEY;

	return ret;
}


/* A login name for the log. wolfSSH hands it over with a length and no terminator, and it is the
   client's text: it is cut to fit and anything but printable ASCII becomes '?'. */
#define AUTH_NAME_MAX 40
static void auth_name(char *out, size_t size, const byte *name, word32 len)
{
	size_t n = 0;

	for (; name && n < len && n + 1 < size; n++)
		out[n] = (name[n] >= 0x20 && name[n] < 0x7f) ? (char)name[n] : '?';
	out[n] = 0;
}


/* Called by wolfSSH after it has checked the signature of a public key request (user_auth_cb
   runs before that, so it can't tell a good signature from a junk one), with the outcome: the
   one place a login can be logged as accepted (#522, audit F095). Asks the application once
   more, with the verified request's name and key (auth_verified_cb): its answer can refuse the
   login (a non-zero return makes wolfSSH fail the request), and names the user, which is
   recorded with the key the login is made with, so the application can tell which of its keys
   and users a session is. A key that doesn't fit the record fails the login: it could not be
   found again, to see that it is still listed. */
static int user_auth_result_cb(byte result, WS_UserAuthData *auth_data, void *ctx)
{
	ssh_session_t *ss = ctx;
	ssh_server_t *st = ss ? ss->server : NULL;	/* LOG_MSG's */
	int ret = WS_SUCCESS;

	if (!ss || !auth_data)
		return WS_SUCCESS;
	ss->auth_key_len = 0;
	ss->auth_user = SSH_AUTH_USER_NONE;
	if (auth_data->type == WOLFSSH_USERAUTH_PUBLICKEY) {
		char hash[64] = "?";
		char ip[IPADDR_STRLEN_MAX];
		char name[AUTH_NAME_MAX];
		const char *refused = NULL;
		word32 klen = auth_data->sf.publicKey.publicKeySz;
		uint16_t user = SSH_AUTH_USER_NONE;	/* a callback that names no one logs in no one */

		auth_name(name, sizeof(name), auth_data->username, auth_data->usernameSz);
		ssh_server_get_pubkey_hash(auth_data->sf.publicKey.publicKey, klen, hash, sizeof(hash));
		ipaddr_ntoa_r(&ss->remote_ip, ip, sizeof(ip));
		if (result == WOLFSSH_USERAUTH_SUCCESS) {
			if (st)
				st->auth_refused_why = NULL;
			if (klen > sizeof(ss->auth_key))
				refused = "the key is too long to record";
			else if (!st || !st->auth_verified_cb ||
				 !st->auth_verified_cb(st->auth_cb_ctx, auth_data->username,
						auth_data->usernameSz,
						auth_data->sf.publicKey.publicKey, klen, &user))
				refused = st && st->auth_refused_why ? st->auth_refused_why :
					"no such user, or the key is not listed for that user";
		}
		if (refused) {
			/* The key last: the log cuts a long line, and the reason must be in it. */
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH publickey refused for %s"
				" from %s (session %u): %s (SHA256:%s)",
				name, ip, ss->index + 1, refused, hash);
			ret = WS_USER_AUTH_E;
		} else if (result == WOLFSSH_USERAUTH_SUCCESS) {
			LOG_MSG(LOG_AUTH | LOG_NOTICE, "SSH accepted publickey for %s"
				" (SHA256:%s) from %s (session %u)",
				name, hash, ip, ss->index + 1);
			memcpy(ss->auth_key, auth_data->sf.publicKey.publicKey, klen);
			ss->auth_key_len = (uint16_t)klen;
			ss->auth_user = user;
		} else {
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH publickey signature failed for %s"
				" (SHA256:%s) from %s (session %u)",
				name, hash, ip, ss->index + 1);
		}
	}
	return ret;
}


static int user_auth_cb(byte auth_type, WS_UserAuthData* auth_data, void *ctx)
{
	ssh_session_t *ss = ctx;
	ssh_server_t *st = ss ? ss->server : NULL;
	int ret = WOLFSSH_USERAUTH_FAILURE;

	if (!auth_data || !st)
		return ret;
	if (!st->auth_cb)
		return ret;


	if (auth_type == WOLFSSH_USERAUTH_PUBLICKEY) {
		char hash[64] = "?";	/* left as is if hashing fails (F103) */
		ret = st->auth_cb(st->auth_cb_ctx,
				auth_data->username,
				auth_data->usernameSz,
				auth_data->sf.publicKey.publicKey,
				auth_data->sf.publicKey.publicKeySz,
				auth_type);
		if (ret == WOLFSSH_USERAUTH_SUCCESS)
			ss->key_offered = true;	/* more time, when slots are short (swap_victim()) */
		ssh_server_get_pubkey_hash(auth_data->sf.publicKey.publicKey,
					auth_data->sf.publicKey.publicKeySz,
					hash, sizeof(hash));
		/* Where from, so a line in the auth log stands on its own. */
		char ip[IPADDR_STRLEN_MAX];
		ipaddr_ntoa_r(&ss->remote_ip, ip, sizeof(ip));
		/* A trusted key isn't logged here: its signature isn't checked yet, and anyone can
		   offer a public key; user_auth_result_cb() logs the outcome (F095). */
		char name[AUTH_NAME_MAX];
		auth_name(name, sizeof(name), auth_data->username, auth_data->usernameSz);
		/* Which it was goes to the log only: the client gets the same answer for both. */
		if (ret == WOLFSSH_USERAUTH_INVALID_USER) {
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_INFO, "SSH failed publickey authentication for invalid user"
				" %s (SHA256:%s) from %s", name, hash, ip);
		} else if (ret == WOLFSSH_USERAUTH_INVALID_PUBLICKEY) {
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_INFO, "SSH failed publickey authentication for user"
				" %s, key not listed for that user (SHA256:%s) from %s", name, hash, ip);
		} else if (ret != WOLFSSH_USERAUTH_SUCCESS) {
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_INFO, "SSH failed publickey authentication for user"
				" %s (SHA256:%s) from %s", name, hash, ip);
		}
	}
	else if (auth_type == WOLFSSH_USERAUTH_NONE && !st->auth_enabled) {
		char name[AUTH_NAME_MAX];
		auth_name(name, sizeof(name), auth_data->username, auth_data->usernameSz);
		ret = WOLFSSH_USERAUTH_SUCCESS;
		LOG_MSG(LOG_AUTH | LOG_NOTICE, "SSH unauthenticated connection accepted for user %s",
			name);
	}
	else {
		ret = WOLFSSH_USERAUTH_INVALID_AUTHTYPE;
	}


	/* Check for too many failed authentication attempts... */
	if (ret != WOLFSSH_USERAUTH_SUCCESS && ret != WOLFSSH_USERAUTH_INVALID_AUTHTYPE) {
		ss->auth_tries++;
		if (st->max_auth_tries > 0 && ss->auth_tries >= st->max_auth_tries) {
			char name[AUTH_NAME_MAX];
			auth_name(name, sizeof(name), auth_data->username, auth_data->usernameSz);
			LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH too many failed authentication attempts for %s",
				name);
			ret = WOLFSSH_USERAUTH_REJECTED;
		}
	}

	return ret;
}


static int channel_req_shell_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
	ssh_session_t *ss = ctx;
	ssh_server_t *st = ss ? ss->server : NULL;
	word32 id = 0;

	wolfSSH_ChannelGetId(channel, &id, WS_CHANNEL_ID_SELF);
	LOG_MSG(LOG_INFO, "SSH opening shell on channel: %u", id);

	return WS_SUCCESS;
}


static int channel_req_subsys_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
	ssh_session_t *ss = ctx;
	ssh_server_t *st = ss ? ss->server : NULL;
	const char *cmd = wolfSSH_ChannelGetSessionCommand(channel);

	/* "sftp" exactly (length too: no embedded NUL), and on the session's first channel:
	   wolfSSH_SFTP_accept() works on the head of the channel list. Only while logging in
	   (CS_ACCEPT, where wolfSSH_accept() then does the SFTP version exchange): a session that
	   already runs a shell can't turn into an SFTP one. */
	if (ss && cmd && wolfSSH_ChannelGetSessionCommandSz(channel) == 4 && !strcmp(cmd, "sftp") &&
	    channel == wolfSSH_ChannelNext(ss->ssh, NULL) && ss->cstate == CS_ACCEPT) {
		if (st->sftp_admit_cb && !st->sftp_admit_cb(st->auth_cb_ctx, ss)) {
			ss->sftp_refused = true;
			return WS_ERROR;
		}
		ss->sftp = true;
		return WS_SUCCESS;
	}
	LOG_MSG(LOG_INFO, "SSH subsystem not available: %s", cmd ? cmd : "(none)");
	return WS_ERROR;
}


static int channel_req_exec_cb(WOLFSSH_CHANNEL *channel, void *ctx)
{
	ssh_session_t *ss = ctx;

	/* The session's first channel, while logging in, as for sftp. The command isn't logged: it may
	   hold a password. `busy`: the client's EOF may come with the request, and doesn't end the
	   session before the command has run. Status 1 until the command has ended by itself. */
	if (!ss || channel != wolfSSH_ChannelNext(ss->ssh, NULL) || ss->cstate != CS_ACCEPT || ss->sftp)
		return WS_ERROR;
	ss->exec = true;
	ss->busy = true;
	ss->exit_status = 1;
	return WS_SUCCESS;
}


const char *ssh_session_command(ssh_session_t *ss)
{
	WOLFSSH_CHANNEL *ch = ss->exec ? wolfSSH_ChannelFind(ss->ssh, 0, WS_CHANNEL_ID_SELF) : NULL;
	const char *cmd = ch ? wolfSSH_ChannelGetSessionCommand(ch) : NULL;

	return cmd && strlen(cmd) == wolfSSH_ChannelGetSessionCommandSz(ch) ? cmd : NULL;
}


/* --- Which bytes of rb_out are messages (SSH's stderr data) --------------------------------

   A command without a terminal has its messages apart from its output. Both wait in rb_out, in the
   order they were written, and share its room, as they share the channel's window: neither can keep
   the other waiting behind it. out_err has a bit for each byte of rb_out, set for a message's. Only
   those are ever touched, so output costs nothing more. */

static bool out_is_err(const ssh_session_t *ss, size_t at)
{
	return ss->out_err[at / 8] >> (at % 8) & 1;
}

static void out_mark(ssh_session_t *ss, size_t at, size_t len, bool err)
{
	for (; len > 0; len--, at = at + 1 < ss->rb_out.size ? at + 1 : 0) {
		uint8_t bit = (uint8_t)(1u << (at % 8));

		if (err)
			ss->out_err[at / 8] |= bit;
		else
			ss->out_err[at / 8] &= (uint8_t)~bit;
	}
}

/* rb_out is emptied, unsent. */
static void out_drop(ssh_session_t *ss)
{
	if (ss->out_err)
		memset(ss->out_err, 0, (ss->rb_out.size + 7) / 8);
	ss->out_err_queued = 0;
	ssh_ringbuffer_flush(&ss->rb_out);
}


static int ssh_session_flush(ssh_session_t *ss)
{
	void *rbuf;
	size_t waiting;
	int wcount = 0;
	word32 channel_id = 0;

	if (ss->cstate != CS_CONNECT && ss->cstate != CS_CLOSING) {
		out_drop(ss);
		return 0;
	}

	while ((waiting = ssh_ringbuffer_used(&ss->rb_out)) > 0) {
		size_t len = ssh_ringbuffer_peek(&ss->rb_out, &rbuf, waiting);
		if (len < 1)
			break;
		size_t at = ss->rb_out.head;
		bool err = false;
		if (ss->out_err_queued > 0) {	/* one packet is of one kind */
			size_t same = 1;

			err = out_is_err(ss, at);
			while (same < len && out_is_err(ss, at + same) == err)
				same++;
			len = same;
		}
		/* What wolfSSH still holds goes out first. Were it a reply or a window adjust,
		   wolfSSH_ChannelIdSend() would report the data as taken without queueing it.
		   What restarts this is what restarts that send (send_cb()). */
		if (wolfSSH_OutputPending(ss->ssh) && wolfSSH_SendPacket(ss->ssh) != WS_SUCCESS)
			break;
		/* Sends at most one channel packet (bounded by the max packet size and the peer's
		   window) and returns how much it took, which may be less than len. */
		int res = err ? wolfSSH_ChannelIdSendExt(ss->ssh, channel_id, rbuf, len) :
			wolfSSH_ChannelIdSend(ss->ssh, channel_id, rbuf, len);
		if (res <= 0)
			break;
		if (err) {
			out_mark(ss, at, (size_t)res, false);
			ss->out_err_queued -= (size_t)res;
		}
		ssh_ringbuffer_read(&ss->rb_out, NULL, (size_t)res);
		wcount++;
	}
	if (ssh_ringbuffer_used(&ss->rb_out) == 0)
		ss->output_stalled = false;

	return wcount;
}


/* Move channel data from wolfSSH into rb_in (channel 0, the shell) or discard it (any other
   channel, and stderr-type extended data, which a shell has no use for). Reading also lets
   wolfSSH reopen the client's window. */
static void ssh_session_drain_channels(ssh_session_t *ss, word32 channel_id)
{
	uint8_t tmp[64];
	int res;

	if (channel_id != 0) {
		while (wolfSSH_ChannelIdRead(ss->ssh, channel_id, tmp, sizeof(tmp)) > 0)
			;
	}
	while (wolfSSH_ChannelIdReadExt(ss->ssh, 0, tmp, sizeof(tmp)) > 0)
		;

	for (;;) {
		size_t room = ssh_ringbuffer_free(&ss->rb_in);
		if (room < 1)
			break;	/* ssh_session_service() resumes once the shell has made room */
		res = wolfSSH_ChannelIdRead(ss->ssh, 0, tmp, room < sizeof(tmp) ? room : sizeof(tmp));
		if (res <= 0)
			break;
		ssh_ringbuffer_add(&ss->rb_in, tmp, (size_t)res, false);
	}

	/* Backstop for a missed WS_EOF status: the channel itself records the client's EOF. */
	WOLFSSH_CHANNEL *ch = wolfSSH_ChannelFind(ss->ssh, 0, WS_CHANNEL_ID_SELF);
	if (ch && wolfSSH_ChannelGetEof(ch))
		ss->eof_received = true;
}


static void ssh_session_process_input(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	int res, rc;
	word32 channel_id = 0;

	res = SSH_TIMED(st, wolfSSH_worker(ss->ssh, &channel_id));
	if (res < 0) {
		/* The return value carries once-only statuses (WS_EOF, WS_EXTDATA, WS_CHAN_RXD) even
		   when a failed output flush in the same pass left WS_WANT_WRITE in ssh->error; only a
		   generic WS_FATAL_ERROR needs the detail from wolfSSH_get_error(). */
		rc = (res == WS_FATAL_ERROR) ? wolfSSH_get_error(ss->ssh) : res;
		switch (rc) {
		case WS_CHAN_RXD:
		case WS_EXTDATA:
		case WS_WANT_READ:
		case WS_WANT_WRITE:
			break;
		case WS_REKEYING:
			LOG_MSG(LOG_INFO, "SSH connection re-keying");
			break;
		case WS_EOF:
			/* The client won't send more (e.g. `echo cmd | ssh host`). Let the shell run
			   what has arrived; ssh_session_service() then ends the session cleanly. */
			LOG_MSG(LOG_DEBUG, "SSH channel EOF from client (session %u)", ss->index + 1);
			if (channel_id == 0)
				ss->eof_received = true;
			break;
		case WS_CHANNEL_CLOSED: {
			/* wolfSSH has answered the close and removed the channel, or keeps it, marked
			   closed, while it holds data not read yet (since 1.7.0). Without the
			   session channel there is nothing more to do: no output can go out, and
			   the client may keep the TCP connection open, so end the
			   session here or it would hold its slot and shell (#1103).
			   wolfSSH_accept() only completes with the channel open, so in CS_CONNECT a
			   missing channel 0 has been closed. */
			WOLFSSH_CHANNEL *ch = wolfSSH_ChannelFind(ss->ssh, 0, WS_CHANNEL_ID_SELF);
			if (!ch || ch->closeRxd) {
				ip_addr_t ip;
				uint16_t port;
				if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK)
					LOG_MSG(LOG_AUTH | LOG_NOTICE,
						"SSH user (%s) closed the session from %s:%u (session %u)",
						ss->login[0] ? ss->login : "<unknown>", IP_STR(&ip), port,
						ss->index + 1);
				ssh_close_session(ss);
				return;
			}
			LOG_MSG(LOG_DEBUG, "Channel closed: %u", channel_id);
			return;
		}
		default:
			LOG_MSG(LOG_NOTICE, "SSH unknown error: %d", rc);
			ssh_close_session(ss);
			return;
		}
	}

	/* Always drain, not only on WS_CHAN_RXD: data left behind when rb_in was full would
	   otherwise wait for the client to send more. */
	ssh_session_drain_channels(ss, channel_id);
}


static bool ssh_session_tcp_room(ssh_session_t *ss, u16_t bytes, u16_t queue)
{
	bool ok;

	cyw43_arch_lwip_begin();
	ok = ss->client && tcp_sndbuf(ss->client) >= bytes &&
		tcp_sndqueuelen(ss->client) + queue <= TCP_SND_QUEUELEN;
	cyw43_arch_lwip_end();
	return ok;
}


/* Everything sent on the connection has been acknowledged: lwIP holds none of it. */
static bool ssh_session_tcp_acked(ssh_session_t *ss)
{
	bool ok;

	cyw43_arch_lwip_begin();
	ok = ss->client && tcp_sndqueuelen(ss->client) == 0;
	cyw43_arch_lwip_end();
	return ok;
}


/* A closing session may take `us` from now; one that waits for a command's reader, its hour from the disconnect. */
static void set_closing_deadline(ssh_session_t *ss, uint64_t us)
{
	ss->closing_deadline_us = ss->wait_reader ? ss->closing_start_us + SSH_EXEC_CLOSING_US
						  : time_us_64() + us;
}

/* What waits of a closing session's input is dropped, and the window opened again: lwIP answers a close with input
   not taken in with a reset. Under the lwIP lock. */
static void drop_tcp_input(ssh_session_t *ss)
{
	size_t n = ssh_ringbuffer_used(&ss->rb_tcp_in);

	ssh_ringbuffer_flush(&ss->rb_tcp_in);
	if (n && ss->client)
		tcp_recved(ss->client, (u16_t)n);
}

/* A closing session's input: wolfSSH handles it (window adjusts, keepalives), what was typed is discarded. False:
   the session is closed. */
static bool closing_input(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	uint8_t tmp[64];
	int res, rc;

	if (!ss->work_pending)
		return true;
	ss->work_pending = false;
	res = SSH_TIMED(st, wolfSSH_worker(ss->ssh, NULL));
	rc = (res == WS_FATAL_ERROR) ? wolfSSH_get_error(ss->ssh) : res;
	if (res < 0 && rc != WS_CHAN_RXD && rc != WS_EXTDATA && rc != WS_EOF &&
	    rc != WS_WANT_READ && rc != WS_WANT_WRITE && rc != WS_REKEYING) {
		/* WS_CHANNEL_CLOSED included: the client closed its channel, nothing left to say. Its goodbye
		   (SSH_MSG_DISCONNECT) may have come with that. */
		cyw43_arch_lwip_begin();
		drop_tcp_input(ss);
		cyw43_arch_lwip_end();
		ssh_close_session(ss);
		return false;
	}
	while (wolfSSH_ChannelIdRead(ss->ssh, 0, tmp, sizeof(tmp)) > 0)
		;
	while (wolfSSH_ChannelIdReadExt(ss->ssh, 0, tmp, sizeof(tmp)) > 0)
		;
	if (ssh_ringbuffer_used(&ss->rb_tcp_in) > 0)
		ss->work_pending = true;
	return true;
}


void ssh_session_give_up(ssh_session_t *ss)
{
	if (!ss->wait_reader)
		return;
	ss->wait_reader = false;
	if (ss->cstate == CS_CLOSING) {
		ss->closing_start_us = time_us_64();
		set_closing_deadline(ss, ss->exit_sent ? 0 : SSH_DRAIN_TIMEOUT_US);
		loop_due_now();
	}
}


/* First phase of a graceful disconnect (CS_CLOSING, exit not sent yet): keep wolfSSH running
   (window adjusts, output flushing) until everything the session produced has gone out, then
   send the exit status, EOF and channel close, once. Client input is discarded. */
static void ssh_session_finish(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	int res;

	if (time_us_64() > ss->closing_deadline_us) {
		LOG_MSG(LOG_NOTICE, "SSH session %u: output not drained in time, closing",
			ss->index + 1);
		ssh_close_session(ss);
		return;
	}
	if (!ss->wait_reader && time_us_64() - ss->closing_start_us > SSH_DRAIN_MAX_US) {
		LOG_MSG(LOG_NOTICE, "SSH session %u: output still draining after %u s, closing",
			ss->index + 1, (unsigned)(SSH_DRAIN_MAX_US / 1000000));
		ssh_close_session(ss);
		return;
	}

	if (!closing_input(ss))
		return;

	/* Progress, so the drain limit starts again (#902): the client acknowledged output, or
	   rb_out handed some to wolfSSH. rb_out alone isn't enough: it moves a channel packet at a
	   time, and wolfSSH then sends that on as the client's ACKs make room. */
	size_t queued = ssh_ringbuffer_used(&ss->rb_out);
	bool taken;
	ssh_session_flush(ss);
	cyw43_arch_lwip_begin();
	taken = ss->output_taken;
	ss->output_taken = false;
	cyw43_arch_lwip_end();
	if (taken || ssh_ringbuffer_used(&ss->rb_out) < queued)
		set_closing_deadline(ss, SSH_DRAIN_TIMEOUT_US);
	if (ssh_ringbuffer_used(&ss->rb_out) > 0 || wolfSSH_OutputPending(ss->ssh) ||
	    wolfSSH_RekeyPending(ss->ssh) ||
	    !ssh_session_tcp_room(ss, SSH_EXIT_MSGS_ROOM, SSH_EXIT_MSGS_QUEUE) ||
	    !ssh_session_tcp_acked(ss))
		return;	/* checked every pass; the recv or sent callback (or the poll, while a
			   send is stalled) runs the worker */

	if ((res = wolfSSH_stream_exit(ss->ssh, ss->exit_status)) != WS_SUCCESS) {
		LOG_MSG(LOG_NOTICE, "SSH session %u: sending exit status failed: %d",
			ss->index + 1, res);
		ss->wait_reader = false;	/* the client may never hear that it is over */
	}
	/* Second phase: wait for the client to close. From here interrupt context may reclaim
	   the slot, so exit_sent is set last and the session is not touched again here. */
	set_closing_deadline(ss, SSH_CLOSING_TIMEOUT_US);
	/* The exit messages are sent once. Should lwIP's heap run short part way (the room and ACK
	   checks above leave only that), any of them that didn't go out stay unsent and the
	   session closes at the timeout without them: nothing retries sends from here on, so the
	   poll has nothing to do (#1225). While a command's reader is waited for, it has: replies. */
	cyw43_arch_lwip_begin();
	if (!ss->wait_reader)
		ss->send_blocked = false;
	cyw43_arch_lwip_end();
	ss->exit_sent = true;
}


/* A wolfSSH call that is waiting: for the client's window adjust or the rest of a request
   (WS_WANT_READ, WS_WINDOW_FULL), or for room in TCP (WS_WANT_WRITE). A reply it holds or input
   it has taken in isn't a reason to retry every pass: the recv callback flags the session when
   input arrives, the sent callback when the client ACKs, and the poll every
   SSH_CLIENT_POLL_TIME while a send is stalled (send_cb(), #1225).
   Retrying would spin the main loop on a client that keeps its window shut (#296, sshd_tcp). */
static bool sftp_waiting(int res, int err)
{
	return res < 0 && (err == WS_WANT_READ || err == WS_WINDOW_FULL || err == WS_WANT_WRITE);
}

/* Stuck sending: WS_WANT_WRITE with output wolfSSH couldn't hand to TCP, and TCP has no room.
   wolfSSH reads no more input until that output has gone, so input still in rb_tcp_in isn't a
   reason to come back; the sent callback is. Checked against TCP itself because wolfSSH can
   leave a WS_WANT_WRITE in ssh->error after a short send that has since been flushed. In every
   other case buffered input may be just what the call waits for (the rest of a request, the
   client's window adjust), so it is taken on the next pass. Retrying would otherwise spin on a
   client that stops ACKing while it keeps sending (#296, sshd_tcp). */
static bool sftp_stuck_sending(ssh_session_t *ss, int res, int err)
{
	return res < 0 && err == WS_WANT_WRITE && wolfSSH_OutputPending(ss->ssh) &&
		!ssh_session_tcp_room(ss, 1, 1);
}


/* SFTP session (version exchange already done by wolfSSH_accept()): handle one request per call (reading
   and sending at most WOLFSSH_MAX_SFTP_RW bytes of file data). wolfSSH reads the channel data
   itself, so ssh_session_process_input() (the shell's path) must not run for these sessions. */
static void ssh_session_sftp(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	int res, err;

	/* Like wolfSSH's example server (which waits with select()), call into SFTP only with
	   input waiting or a reply still to send; otherwise let the worker take in what has
	   arrived, and come back when there's more. */
	if (!wolfSSH_SFTP_PendingSend(ss->ssh) && wolfSSH_ChannelIdPeek(ss->ssh, 0, NULL, 1) <= 0) {
		res = SSH_TIMED(st, wolfSSH_worker(ss->ssh, NULL));
		/* A close or an EOF is in the result, once. The error may be that of a send after
		   it, WS_WANT_WRITE while TCP is full, which is no reason to go on. */
		err = (res == WS_CHANNEL_CLOSED || res == WS_EOF) ? res : wolfSSH_get_error(ss->ssh);
		if (res < 0 && res != WS_CHAN_RXD && err != WS_WANT_READ && err != WS_WANT_WRITE &&
		    err != WS_CHAN_RXD && err != WS_REKEYING && err != WS_WINDOW_FULL) {
			if (err == WS_EOF || err == WS_CHANNEL_CLOSED) {
				ssh_session_disconnect(ss);	/* client done */
			} else {
				LOG_MSG(LOG_INFO, "SSH session %u: sftp: worker %d (error %d)",
					ss->index + 1, res, err);
				ssh_close_session(ss);
			}
			return;
		}
		if (wolfSSH_ChannelIdPeek(ss->ssh, 0, NULL, 1) <= 0) {
			/* More on the wire to decrypt, unless the worker is stuck sending (it reads
			   no more until then): the sent callback wakes it, as below. */
			if (ssh_ringbuffer_used(&ss->rb_tcp_in) > 0 && !sftp_stuck_sending(ss, res, err))
				ss->work_pending = true;
			return;
		}
	}

	/* wolfSSH_SFTP_read() resets a WS_WANT_READ/WRITE left in ssh->error, but not a
	   WS_CHAN_RXD from an earlier worker pass. A request it fails without a reply (until
	   wolfSSH 1.7.0 an unknown handle in FSTAT or READ...) then sees the stale WS_CHAN_RXD as "try again":
	   it keeps the request, and every retry fails the same way, so the session spins and
	   never ends (#296). Clear it, so that failure ends the session as it does otherwise. */
	if (ss->ssh->error == WS_CHAN_RXD)
		ss->ssh->error = WS_SUCCESS;
	res = SSH_TIMED(st, wolfSSH_SFTP_read(ss->ssh));
	err = wolfSSH_get_error(ss->ssh);
	if (res < 0 && err != WS_WANT_READ && err != WS_WANT_WRITE && err != WS_CHAN_RXD &&
	    err != WS_REKEYING && err != WS_WINDOW_FULL) {
		if (err == WS_EOF || err == WS_CHANNEL_CLOSED) {
			ssh_session_disconnect(ss);	/* client done: exit status, close */
		} else {
			LOG_MSG(LOG_INFO, "SSH session %u: sftp error %d (error %d)",
				ss->index + 1, res, err);
			ssh_close_session(ss);
		}
		return;
	}
	/* Input on the wire, unless stuck sending (sftp_stuck_sending()); a reply left to send or
	   input wolfSSH holds, unless the call is waiting (sftp_waiting()): the next pass. */
	if ((ssh_ringbuffer_used(&ss->rb_tcp_in) > 0 && !sftp_stuck_sending(ss, res, err)) ||
	    (!sftp_waiting(res, err) && (wolfSSH_SFTP_PendingSend(ss->ssh) ||
					 wolfSSH_ChannelIdPeek(ss->ssh, 0, NULL, 1) > 0)))
		ss->work_pending = true;
}


/* A pty-req and every window-change carry the client's terminal size (wolfSSH stores it with
   WOLFSSH_TERM and hands it here): the shell's line editing needs the width
   (docs/design/line-editing.md §3), and a full-screen program redraws when it changes (sshd.c
   delivers KEY_RESIZED; #670). A session that never sends a pty-req (ssh -T) isn't a terminal.
   Called from wolfSSH_worker(), in thread context: it only records the size and flags it. */
static int term_resize_cb(WOLFSSH *ssh, word32 columns, word32 rows, word32 width_px,
		word32 height_px, void *ctx)
{
	(void)ssh;
	(void)width_px;
	(void)height_px;
	ssh_session_t *ss = ctx;
	uint16_t cols = columns > 999 ? 999 : (uint16_t)columns;
	uint16_t lines = rows > 999 ? 999 : (uint16_t)rows;
	if (ss->pty && (cols != ss->term_cols || lines != ss->term_rows))
		ss->resized = true;        /* not the pty-req: nothing full-screen runs yet */
	ss->pty = true;
	ss->term_cols = cols;
	ss->term_rows = lines;
	return WS_SUCCESS;
}

/* SOS's patch to wolfSSH (src/ssh/patches/wolfssh-channel-grow.patch): no header to declare it. */
int wolfSSH_ChannelGrowWindow(WOLFSSH_CHANNEL *channel, word32 windowSz);

/* Give rb_tcp_in `size` bytes, keeping the input it holds (thread context): the new buffer is
   swapped in under the lwIP lock, so the receive callback sees the old one or the new one, each
   whole. False, with rb_tcp_in as it was, if there is no memory or the input held doesn't fit. */
static bool ssh_session_resize_tcp_in(ssh_session_t *ss, size_t size)
{
	ssh_ringbuffer_t rb = {0}, old;
	size_t used;

	if (ssh_ringbuffer_init(&rb, NULL, size)) {
		ssh_ringbuffer_destroy(&rb);
		return false;
	}
	cyw43_arch_lwip_begin();
	if ((used = ssh_ringbuffer_used(&ss->rb_tcp_in)) > size) {
		cyw43_arch_lwip_end();
		ssh_ringbuffer_destroy(&rb);
		return false;
	}
	if (used) {	/* read out linearly: the new ring then holds it from 0 */
		ssh_ringbuffer_read(&ss->rb_tcp_in, rb.buf, used);
		rb.tail = used % size;
		rb.free = size - used;
	}
	old = ss->rb_tcp_in;
	ss->rb_tcp_in = rb;
	cyw43_arch_lwip_end();
	ssh_ringbuffer_destroy(&old);
	return true;
}

/* An SFTP session's windows, once its subsystem request is seen: TCP's grows to
   PICO_SSHD_TCP_WND (rb_tcp_in first, then the window, so rb_tcp_in always holds what the window
   lets in) and the channel's to PICO_SSHD_SSH_WND. A shell keeps the initial ones: what it is
   sent, typing and pastes, never needs more, and each costs that much heap for the session's
   life. Without the memory to grow, a window stays as it was: the transfer is slower, nothing
   fails. */
static void ssh_session_grow_windows(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;

	(void)st;
#if PICO_SSHD_TCP_WND_INITIAL < PICO_SSHD_TCP_WND
	if (ss->tcp_wnd < PICO_SSHD_TCP_WND) {
		if (ss->rb_tcp_in.size >= PICO_SSHD_TCP_WND ||
		    ssh_session_resize_tcp_in(ss, PICO_SSHD_TCP_WND)) {
			cyw43_arch_lwip_begin();
			if (ss->client)	/* opens the window by the difference (at most TCP_WND) */
				tcp_recved(ss->client, (u16_t)(PICO_SSHD_TCP_WND - ss->tcp_wnd));
			ss->tcp_wnd = PICO_SSHD_TCP_WND;
			cyw43_arch_lwip_end();
		} else {
			LOG_MSG(LOG_WARNING, "SSH session %u: no memory to grow its TCP window",
				ss->index + 1);
		}
	}
#endif
#if PICO_SSHD_SSH_WND_INITIAL < PICO_SSHD_SSH_WND
	{
		WOLFSSH_CHANNEL *ch = wolfSSH_ChannelNext(ss->ssh, NULL);
		int res = ch ? wolfSSH_ChannelGrowWindow(ch, PICO_SSHD_SSH_WND) : WS_BAD_ARGUMENT;

		/* WS_WANT_WRITE: the window adjust waits in wolfSSH's output, which the session's
		   next send takes out (an SFTP reply); the client has the initial window meanwhile. */
		if (res == WS_SUCCESS || res == WS_WANT_WRITE)
			ss->ssh_wnd = PICO_SSHD_SSH_WND;
		else
			LOG_MSG(LOG_WARNING, "SSH session %u: channel window not grown (%d)",
				ss->index + 1, res);
		ss->work_pending = true;
	}
#endif
}

/* The shell's input and output buffers, at login (thread context; they're used only there),
   once the session is known to be a shell or SFTP (ss->sftp, set by channel_req_subsys_cb()
   before wolfSSH_accept() returns). An SFTP session is served by wolfSSH's SFTP code on the
   channel itself and never uses them: it gets none. A slot reclaimed from a closing session may
   still have the last session's (they are freed only in thread context, and a reclaim runs in
   interrupt context): a shell reuses them, an SFTP session frees them here and grows its windows
   (ssh_session_grow_windows()). False if out of memory. */
static bool ssh_session_login_buffers(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;

	ss->ssh_wnd = PICO_SSHD_SSH_WND_INITIAL;
	if (ss->sftp) {
		ssh_ringbuffer_destroy(&ss->rb_in);
		ssh_ringbuffer_destroy(&ss->rb_out);
		out_err_free(ss);
		ssh_session_grow_windows(ss);
		return true;
	}
	if (!ss->rb_in.buf && ssh_ringbuffer_init(&ss->rb_in, NULL, st->rxbuf_size))
		return false;
	if (!ss->rb_out.buf && ssh_ringbuffer_init(&ss->rb_out, NULL, st->txbuf_size))
		return false;
	if (!ss->exec || ss->pty) {
		out_err_free(ss);
	} else if (!ss->out_err && !(ss->out_err = heap_zalloc(HEAP_NET, (st->txbuf_size + 7) / 8))) {
		return false;
	}
	ssh_ringbuffer_flush(&ss->rb_in);
	out_drop(ss);
	return true;
}

/* Create the wolfSSH session for a newly accepted connection (deferred from ssh_server_accept,
   which runs in interrupt context). Also frees the session left behind by a reclaimed slot. */
static bool ssh_session_setup(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	WOLFSSH *ssh;

	if (ss->ssh) {
		wolfSSH_free(ss->ssh);
		ss->ssh = NULL;
	}

	/* Allocate the TCP input buffer, unless this slot was reclaimed from a closing session
	   (interrupt context can't free, so it keeps its buffers and they are reused). rb_in and
	   rb_out wait for the login (ssh_session_login_buffers()): before it, a connection costs
	   only this one, plus what wolfSSH allocates (#523, audit F098). */
	if (!ss->rb_tcp_in.buf) {
		ssh_ringbuffer_t tcp_in = {0};
		if (ssh_ringbuffer_init(&tcp_in, NULL, st->tcp_in_size)) {
			ssh_ringbuffer_destroy(&tcp_in);
			LOG_MSG(LOG_ERR, "ssh_session_setup: out of memory for session buffers");
			return false;
		}
		/* Install it and move any input held by ssh_server_recv() under the lock, so the
		   receive callback sees either no buffer or a complete one. */
		bool fits = true;
		cyw43_arch_lwip_begin();
		ss->rb_tcp_in = tcp_in;
		if (ss->rx_held) {
			fits = ss->rx_held->tot_len <= ssh_ringbuffer_free(&ss->rb_tcp_in);
			for (struct pbuf *q = ss->rx_held; fits && q; q = q->next)
				ssh_ringbuffer_add(&ss->rb_tcp_in, q->payload, q->len, false);
			pbuf_free(ss->rx_held);
			ss->rx_held = NULL;
		}
		cyw43_arch_lwip_end();
		if (!fits) {	/* only a client that sends more than PICO_SSHD_TCP_WND_INITIAL before our
				   first segment after the SYN-ACK (see connection_prepare()) */
			LOG_MSG(LOG_ERR, "ssh_session_setup: early input larger than the input buffer");
			return false;
		}
	} else if (ss->rb_tcp_in.size > st->tcp_in_size) {
		/* Reclaimed from an SFTP session, whose rb_tcp_in grew: back to the initial size (the
		   window is the initial one again, session_take()). Kept as it is if that fails:
		   larger than the window is harmless. */
		ssh_session_resize_tcp_in(ss, st->tcp_in_size);
	}
	ssh_ringbuffer_flush(&ss->rb_in);
	out_drop(ss);

	if (!(ssh = wolfSSH_new(st->ssh_ctx))) {
		LOG_MSG(LOG_ERR, "ssh_session_setup: failed to create SSH session");
		return false;
	}
	/* SFTP starts at the card's root (wolfSSH's FatFs port derived "/0:" from FatFs's cwd). */
	wolfSSH_SFTP_SetDefaultPath(ssh, "/");
	wolfSSH_SetUserAuthCtx(ssh, ss);
	wolfSSH_SetUserAuthResultCtx(ssh, ss);
	wolfSSH_SetIOReadCtx(ssh, ss);
	wolfSSH_SetIOWriteCtx(ssh, ss);
	wolfSSH_SetChannelReqCtx(ssh, ss);
	wolfSSH_SetTerminalResizeCb(ssh, term_resize_cb);
	wolfSSH_SetTerminalResizeCtx(ssh, ss);
	ss->pty = false;
	ss->term_cols = 0;
	ss->term_rows = 0;
	ss->resized = false;
	ss->ssh = ssh;
	ss->setup_pending = false;
	return true;
}


static void ssh_session_service(ssh_session_t *ss)
{
	ssh_server_t *st = ss->server;
	int res, err;

	/* An empty slot has nothing to do, and the lock costs several times the rest of the pass
	   (#1261). Interrupt context fills it at any time, setting its state last and then waking the
	   loop (session_take()): one filled just now is served in the next pass, as one filled just
	   after the lock was. */
	if (ss->cstate == CS_NONE)
		return;

	/* Interrupt context may reclaim a CS_CLOSING slot whose exit has been sent for a new
	   connection at any time, so decide what to do with closed and closing sessions under the
	   lock. Past this block the session is in CS_ACCEPT, CS_CONNECT or the output-draining part
	   of CS_CLOSING, none of which interrupt context takes over. */
	cyw43_arch_lwip_begin();
	if (ss->cstate == CS_NONE) {
		cyw43_arch_lwip_end();
		return;
	}
	if (ss->peer_closed) {
		ssh_close_session(ss);
		cyw43_arch_lwip_end();
		return;
	}
	if (ss->cstate == CS_CLOSING && !ss->exit_sent) {
		/* Still sending output: not reclaimable until exit_sent, so work unlocked. */
		cyw43_arch_lwip_end();
		ssh_session_finish(ss);
		return;
	}
	if (ss->cstate == CS_CLOSING && ss->wait_reader) {
		/* The status is sent, and the client's channel close says that it has passed all on. Interrupt
		   context doesn't take this one over either: unlocked. */
		cyw43_arch_lwip_end();
		if (time_us_64() > ss->closing_deadline_us) {
			LOG_MSG(LOG_NOTICE, "SSH session %u: the command's output not taken in time, closing",
				ss->index + 1);
			ssh_close_session(ss);
		} else {
			closing_input(ss);
		}
		return;
	}
	if (ss->cstate == CS_CLOSING) {
		/* Waiting for the client to close after our channel close: discard its input and
		   give up after the timeout. */
		if (time_us_64() > ss->closing_deadline_us) {
			ssh_close_session(ss);
		} else if (ss->work_pending) {
			ss->work_pending = false;
			drop_tcp_input(ss);	/* keep the window open for the client's FIN */
		}
		cyw43_arch_lwip_end();
		return;
	}
	cyw43_arch_lwip_end();

	if (ss->cstate == CS_ACCEPT) {
		/* Once a connection has been refused for want of a slot while this one is still
		   logging in, others are waiting for it: less time to log in. Every slot merely being
		   in use isn't enough: the last free slot's own login would always get the short
		   grace, too short for a passphrase or a hardware key (#523, audit F096). */
		bool full = st->rejected_busy != ss->busy_at_accept;
		uint64_t grace = full ? SSH_LOGIN_GRACE_BUSY_US : SSH_LOGIN_GRACE_US;
		if (full && time_us_64() - ss->accept_start_us > grace)
			st->dropped_stale++;
		if (time_us_64() - ss->accept_start_us > grace) {
			ip_addr_t ip;
			uint16_t port;
			if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK)
				LOG_MSG(LOG_AUTH | no_login(ss) | LOG_NOTICE, "SSH login timed out for %s:%u (session %u)",
					IP_STR(&ip), port, ss->index + 1);
			ssh_close_session(ss);
			return;
		}
		free_dead(ss);		/* this slot's last session, if a reclaim left one */
		if (ss->setup_pending && !ssh_session_setup(ss)) {
			ssh_close_session(ss);
			return;
		}
	}

	/* After the client's EOF, end the session once the shell has consumed all input (it reads
	   rb_in after every service pass) and finished what it's doing (`busy`: a command still
	   running, or input it has read but not run yet), sending any output it produced first. */
	if (!ss->busy && ssh_session_input_ended(ss)) {
		ss->wait_reader = !ss->sftp;	/* lines piped in, with a pty (-tt) or without: `... | less` may read */
		ssh_session_disconnect(ss);
		return;
	}

	/* Input left in wolfSSH because rb_in was full: resume once the shell has made room,
	   without waiting for the client to send more (it may be out of window). */
	if (ss->cstate == CS_CONNECT && !ss->work_pending && ssh_ringbuffer_free(&ss->rb_in) > 0 &&
	    wolfSSH_ChannelIdPeek(ss->ssh, 0, NULL, 1) > 0)
		ss->work_pending = true;

	if (ss->cstate == CS_ACCEPT && ss->held_back) {
		cyw43_arch_lwip_begin();
		if (prelogin_may_go_on(ss)) {
			ss->held_back = false;
			ss->work_pending = true;
		}
		cyw43_arch_lwip_end();
	}

	if (!ss->work_pending)
		return;
	ss->work_pending = false;

	if (ss->cstate == CS_ACCEPT) {
		res = SSH_TIMED(st, wolfSSH_accept(ss->ssh));
		if (res == WS_SUCCESS || res == WS_SFTP_COMPLETE) {	/* shell, or sftp subsystem */
			LOG_MSG(LOG_DEBUG, "wolfSSH_accept(): ok");
			if (!ssh_session_login_buffers(ss)) {
				LOG_MSG(LOG_ERR, "SSH session %u: out of memory for session buffers",
					ss->index + 1);
				ssh_close_session(ss);
				return;
			}
			ss->cstate = CS_CONNECT;
			cyw43_arch_lwip_begin();
			if (ss->client)
				tcp_setprio(ss->client, SSH_PRIO_LOGGED_IN);
			cyw43_arch_lwip_end();
			ss->session_id = ++st->logins;
			ss->handshake_us = (uint32_t)(time_us_64() - ss->accept_start_us);
			st->last_handshake_us = ss->handshake_us;
			strncpy(ss->login, wolfSSH_GetUsername(ss->ssh), sizeof(ss->login) - 1);
			ss->login[sizeof(ss->login) - 1] = 0;
			if (ss->sftp) {
				/* wolfSSH_accept() returns WS_SFTP_COMPLETE once it has also done the
				   SFTP version exchange (it calls wolfSSH_SFTP_accept() itself). */
				LOG_MSG(LOG_INFO, "SSH session %u: sftp", ss->index + 1);
			} else if (!ss->exec) {	/* SFTP is a binary protocol: no greeting there, nor before a command's output */
				ssh_ringbuffer_add(&ss->rb_out, connected_text, strlen(connected_text), true);
			}
		} else {
			err = wolfSSH_get_error(ss->ssh);
			if (err == WS_WANT_READ || err == WS_WANT_WRITE)
				return;
			if (err == WS_USER_AUTH_E) {
				ip_addr_t ip;
				uint16_t port;
				if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK)
					LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_NOTICE, "SSH connection rejected from %s:%u",
						IP_STR(&ip), port);
			} else {
				LOG_MSG(LOG_INFO, "wolfSSH_accept(): failed: %d (%d)", err, res);
			}
			ssh_close_session(ss);
			return;
		}
	}
	if (ss->cstate == CS_CONNECT && ss->sftp) {
		/* wolfSSH's file calls carry no session: the application is told which one this step
		   serves, and when it is done (sftp_step_cb). This is also the pass in which a session
		   whose handshake has just finished serves what the client sent behind it. */
		if (st->sftp_step_cb)
			st->sftp_step_cb(st->auth_cb_ctx, ss);
		ssh_session_sftp(ss);
		if (st->sftp_step_cb)
			st->sftp_step_cb(st->auth_cb_ctx, NULL);
	} else if (ss->cstate == CS_CONNECT) {
		/* wolfSSH_worker() handles one packet a call, so a keystroke behind a window
		   adjust, a keepalive or a client's keystroke-timing chaff would wait a pass. Go on
		   while input waits and goes in, within SSH_INPUT_MORE_US, so it reaches rb_in in
		   the pass it came in (wake-on-event.md §3.5). */
		uint64_t t0 = time_us_64();
		for (;;) {
			size_t before = ssh_ringbuffer_used(&ss->rb_tcp_in);
			ssh_session_process_input(ss);
			if (ss->cstate != CS_CONNECT)
				break;
			ssh_session_flush(ss);
			size_t left = ssh_ringbuffer_used(&ss->rb_tcp_in);
			if (ss->cstate != CS_CONNECT || !left || left >= before ||
			    ssh_ringbuffer_free(&ss->rb_in) == 0 ||
			    time_us_64() - t0 >= SSH_INPUT_MORE_US)
				break;
		}
	}

	/* wolfSSH may process only part of the buffered input per call: come back for the rest.
	   Not while its output is held (output_held()). An SFTP session decides that itself
	   (ssh_session_sftp(), sftp_stuck_sending()): its input waits while a reply is stuck. */
	if (ss->cstate != CS_NONE && !(ss->cstate == CS_CONNECT && ss->sftp) &&
	    tcp_input_waiting(ss))
		ss->work_pending = true;
}


/* Report connections refused because all sessions were in use (counted by ssh_server_accept()
   in interrupt context): the first at once, then one line per SSH_BUSY_LOG_INTERVAL_US saying
   how many there were since and where the last came from. */
static void ssh_busy_log_service(ssh_server_t *st)
{
	char ip[IPADDR_STRLEN_MAX];
	uint64_t now = time_us_64();
	uint32_t count;
	uint16_t port;

	/* The usual case, without the lock: nothing refused since the last line (a count that
	   changes just now is seen on the next pass). */
	if (st->rejected_busy == st->busy_logged)
		return;
	if (now < st->busy_log_next_us) {
		loop_due(st->busy_log_next_us);
		return;
	}
	cyw43_arch_lwip_begin();
	count = st->rejected_busy - st->busy_logged;
	st->busy_logged = st->rejected_busy;
	ipaddr_ntoa_r(&st->busy_last_ip, ip, sizeof(ip));
	port = st->busy_last_port;
	cyw43_arch_lwip_end();
	if (!count)
		return;
	st->busy_log_next_us = now + SSH_BUSY_LOG_INTERVAL_US;
	if (count == 1) {
		LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_ERR, "SSH connection from %s:%u rejected: all %u sessions in use",
			ip, port, st->max_sessions);
	} else {
		LOG_MSG(LOG_AUTH | LOG_NOLOGIN | LOG_ERR, "%lu SSH connections rejected, the last from %s:%u: all %u"
			" sessions in use", (unsigned long)count, ip, port, st->max_sessions);
	}
}


/* What a session's service moves: its state, its buffers, what it sent. */
typedef struct {
	int cstate;
	size_t tcp_in, in, out;
	uint32_t sent;
} session_progress_t;

static session_progress_t session_progress(const ssh_session_t *ss)
{
	return (session_progress_t){
		.cstate = (int)ss->cstate,
		.tcp_in = ss->rb_tcp_in.buf ? ssh_ringbuffer_used(&ss->rb_tcp_in) : 0,
		.in = ss->rb_in.buf ? ssh_ringbuffer_used(&ss->rb_in) : 0,
		.out = ss->rb_out.buf ? ssh_ringbuffer_used(&ss->rb_out) : 0,
		.sent = ss->sent,
	};
}

/* The session's deadlines, for the loop's sleep (wake-on-event.md §2.1): the login's grace, and
   the drain's limits while closing. Its events wake the loop; these don't. */
static void session_due(const ssh_session_t *ss)
{
	if (ss->cstate == CS_ACCEPT) {
		bool full = ss->server->rejected_busy != ss->busy_at_accept;
		loop_due(ss->accept_start_us +
			 (full ? SSH_LOGIN_GRACE_BUSY_US : SSH_LOGIN_GRACE_US) + 1);
	} else if (ss->cstate == CS_CLOSING) {
		loop_due(ss->closing_deadline_us + 1);
		if (!ss->wait_reader && !ss->exit_sent)
			loop_due(ss->closing_start_us + SSH_DRAIN_MAX_US + 1);
	}
}

static bool session_moved(const session_progress_t *was, const ssh_session_t *ss)
{
	session_progress_t now = session_progress(ss);
	return now.cstate != was->cstate || now.tcp_in != was->tcp_in || now.in != was->in ||
	       now.out != was->out || now.sent != was->sent;
}

bool ssh_session_input_ended(const ssh_session_t *ss)
{
	return ss && ss->cstate == CS_CONNECT && ss->eof_received &&
	       ssh_ringbuffer_used(&ss->rb_in) == 0 &&
	       wolfSSH_ChannelIdPeek(ss->ssh, 0, NULL, 1) <= 0;
}

bool ssh_session_input_ready(const ssh_session_t *ss)
{
	return ss && ss->cstate == CS_CONNECT && !ss->sftp && ss->ssh && ss->rb_in.buf &&
	       ssh_ringbuffer_free(&ss->rb_in) > 0 &&
	       (wolfSSH_ChannelIdPeek(ss->ssh, 0, NULL, 1) > 0 ||
		tcp_input_waiting(ss));
}


void ssh_server_service(ssh_server_t *st)
{
	if (!st)
		return;
	ssh_busy_log_service(st);
	ssh_wait_service(st);
	for (unsigned i = 0; i < st->max_sessions; i++) {
		ssh_session_t *ss = &st->sessions[i];
		session_progress_t before = session_progress(ss);
		ss->write_waited_us = 0;
		ssh_session_service(ss);
		/* Work the service left for the next pass (more input to decrypt, a reply to send)
		   has no event behind it: the next pass comes at once, but only after progress in
		   this one, so work that can't move (the shell's input full, the client's window
		   shut) doesn't keep the loop awake. What unblocks it wakes the loop itself: an ACK,
		   input, or the shell reading (sshd.c, ssh_session_input_ready()). wake-on-event.md §3.3. */
		/* Before the login it is that session's own wake instead, so decision 5's gap holds a
		   client that streams packets before logging in as it holds its input. */
		if (ss->work_pending && ss->cstate != CS_NONE && session_moved(&before, ss)) {
			if (ss->cstate == CS_ACCEPT)
				loop_wake(WAKE_SSH_PRE);
			else
				loop_due_now();
		}
		/* rb_out handed output on (the client's window opened, or wolfSSH had room): room
		   the shell's job may wait for, which no ACK will report if nothing was in flight. */
		if (ss->cstate == CS_CONNECT && ss->rb_out.buf &&
		    ssh_ringbuffer_used(&ss->rb_out) < before.out)
			session_wake_room(ss);
		session_due(ss);
	}
	free_dead_all(st);
}


/* --- server lifecycle ------------------------------------------------------------------ */

static bool ssh_server_open(ssh_server_t *st) {
	struct tcp_pcb *pcb = NULL;
	WOLFSSH_CTX *ctx = NULL;
	int pkey_count = 0;
	err_t err;

	if (!st)
		return false;

	if (!(ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL))) {
		LOG_MSG(LOG_ERR, "ssh_server_open: failed to create SSH context");
		goto panic;
	}

	wolfSSH_CTX_SetBanner(ctx, st->banner);
	wolfSSH_CTX_SetSshProtoIdStr(ctx, SSH_PROTO_ID_STR);
	wolfSSH_SetUserAuth(ctx, user_auth_cb);
	wolfSSH_SetUserAuthResult(ctx, user_auth_result_cb);
	wolfSSH_SetUserAuthTypes(ctx, user_auth_types_cb);
	wolfSSH_SetIORecv(ctx, receive_cb);
	wolfSSH_SetIOSend(ctx, send_cb);
	wolfSSH_CTX_SetChannelReqShellCb(ctx, channel_req_shell_cb);
	wolfSSH_CTX_SetChannelReqSubsysCb(ctx, channel_req_subsys_cb);
	wolfSSH_CTX_SetChannelReqExecCb(ctx, channel_req_exec_cb);
	/* Every channel opens with the shells' window; an SFTP one grows (ssh_session_grow_windows()).
	   0 keeps wolfSSH's largest packet (DEFAULT_MAX_PACKET_SZ). */
	if (wolfSSH_CTX_SetWindowPacketSize(ctx, PICO_SSHD_SSH_WND_INITIAL, 0) != WS_SUCCESS) {
		LOG_MSG(LOG_ERR, "ssh_server_open: failed to set the channel window");
		goto panic;
	}

	for (int i = 0; i < MAX_SERVER_PKEYS && st->pkeys[i].key; i++) {
		const ssh_server_pkey_t *pk = &st->pkeys[i];

		if (wolfSSH_CTX_UsePrivateKey_buffer(ctx, pk->key, pk->key_len, pk->key_type) < 0) {
			LOG_MSG(LOG_ERR, "ssh_server_open: failed to load server private key");
			goto panic;
		}
		pkey_count++;
	}
	if (pkey_count < 1) {
		LOG_MSG(LOG_ERR, "ssh_server_open: no private keys defined");
		goto panic;
	}

	if (!(pcb = tcp_new_ip_type(IPADDR_TYPE_ANY))) {
		LOG_MSG(LOG_ERR, "ssh_server_open: failed to create pcb");
		goto panic;
	}

	/* A restart binds at once, though the last server's connections are still in TIME_WAIT
	   (SO_REUSE, config/lwipopts.h, #903). tcp_listen() still refuses a second listener. */
	ip_set_option(pcb, SOF_REUSEADDR);
	if ((err = tcp_bind(pcb, NULL, st->port)) != ERR_OK) {
		LOG_MSG(LOG_ERR, "ssh_server_open: cannot bind to port %d: %d", st->port, err);
		goto panic;
	}

	if (!(st->listen = tcp_listen_with_backlog(pcb, (u8_t)st->max_sessions))) {
		LOG_MSG(LOG_ERR, "ssh_server_open: failed to listen on port %d", st->port);
		goto panic;
	}

	/* Half-open connections inherit the listener's priority: the lowest, so an outgoing
	   connection (fetch, mail, NTS) that finds the pcb pool full takes one of them
	   (tcp_kill_prio), and a new SYN can't take anything. A session is raised to normal
	   once accepted (#486). */
	tcp_setprio(st->listen, TCP_PRIO_MIN);

	st->ssh_ctx = ctx;
	build_busy_msg(st);        /* before the first connection can be refused */
	tcp_arg(st->listen, st);
	tcp_accept(st->listen, ssh_server_accept);

	return true;

panic:
	if (pcb)
		tcp_abort(pcb);
	if (ctx)
		wolfSSH_CTX_free(ctx);

	return false;
}


static err_t ssh_server_close(ssh_server_t *st) {
	err_t err = ERR_OK;

	if (!st)
		return ERR_VAL;

	for (unsigned i = 0; i < st->max_sessions; i++)
		if (st->sessions[i].cstate != CS_NONE || st->sessions[i].ssh)
			ssh_close_session(&st->sessions[i]);

	if (st->waiting) {
		connection_abort(st->waiting);
		wait_forget(st);
	}

	/* Refused and lingering connections still delivering their message: their callbacks
	   point into st, which ssh_server_destroy() frees next (#485). Callbacks off first:
	   tcp_abort() calls the err callback. */
	for (unsigned i = 0; i < SSH_BUSY_MAX_PENDING; i++) {
		struct tcp_pcb *pcb = st->busy[i].pcb;

		if (!pcb)
			continue;
		connection_abort(pcb);
		st->busy[i].pcb = NULL;
	}
	st->busy_pending = 0;

	if (st->listen) {
		tcp_arg(st->listen, NULL);
		tcp_accept(st->listen, NULL);
		if ((err = tcp_close(st->listen)) != ERR_OK) {
			LOG_MSG(LOG_NOTICE, "ssh_server_close: failed to close listen pcb: %d",
				err);
			tcp_abort(st->listen);
			err = ERR_ABRT;
		}
		st->listen = NULL;
	}

	/* The wolfSSH context is freed by the caller, after the sessions' (free_dead_all()),
	   which use it, and outside the lock: ssh_server_free_ctx(). */
	return err;
}

/* After ssh_server_close() and the lock: the closed sessions' wolfSSH state, then the context
   they were made with. */
static void ssh_server_free_ctx(ssh_server_t *st)
{
	free_dead_all(st);
	if (st->ssh_ctx) {
		wolfSSH_CTX_free(st->ssh_ctx);
		st->ssh_ctx = NULL;
	}
}


bool ssh_server_start(ssh_server_t *st)
{
	cyw43_arch_lwip_begin();
	bool res = ssh_server_open(st);
	if (!res)
		ssh_server_close(st);
	cyw43_arch_lwip_end();
	if (!res)
		ssh_server_free_ctx(st);

	return res;
}


void ssh_server_destroy(ssh_server_t *st)
{
	if (!st)
		return;
	cyw43_arch_lwip_begin();
	ssh_server_close(st);
	cyw43_arch_lwip_end();
	ssh_server_free_ctx(st);
	for (unsigned i = 0; i < st->max_sessions; i++) {
		ssh_ringbuffer_destroy(&st->sessions[i].rb_tcp_in);
		ssh_ringbuffer_destroy(&st->sessions[i].rb_in);
		ssh_ringbuffer_destroy(&st->sessions[i].rb_out);
		out_err_free(&st->sessions[i]);
	}
	heap_release(HEAP_NET, st->sessions);
	heap_release(HEAP_NET, st);
}


int ssh_server_add_priv_key(ssh_server_t *st, int type, const uint8_t *key, uint32_t key_len)
{
	if (!st || !key || key_len < 1)
		return -1;

	for (int i = 0; i < MAX_SERVER_PKEYS; i++) {
		if (st->pkeys[i].key == NULL) {
			st->pkeys[i].key = key;
			st->pkeys[i].key_len = key_len;
			st->pkeys[i].key_type = type;
			return 0;
		}
	}

	return 1;
}


/* --- session API (thread context) ------------------------------------------------------ */

int ssh_session_write_space(ssh_session_t *ss)
{
	if (!ss || ss->cstate != CS_CONNECT || ss->output_stalled || ss->peer_closed)
		return 0;
	return (int)ssh_ringbuffer_free(&ss->rb_out);
}

bool ssh_session_input_waiting(const ssh_session_t *ss, bool decrypted_only)
{
	if (!ss || ss->cstate != CS_CONNECT || ss->sftp || !ss->rb_out.buf)
		return false;
	/* What ssh_session_read() holds back: the shell can't take it yet (output flow control). */
	if (ssh_ringbuffer_free(&ss->rb_out) < ss->rb_out.size / SSH_OUTPUT_RESERVE_DIV)
		return false;
	return ssh_ringbuffer_used(&ss->rb_in) > 0 ||
	       (!decrypted_only && tcp_input_waiting(ss));
}

bool ssh_session_output_backlog(ssh_session_t *ss)
{
	return ss && ss->cstate == CS_CONNECT && ss->rb_out.buf && !ss->output_stalled &&
	       !ss->peer_closed &&
	       ssh_ringbuffer_free(&ss->rb_out) < ss->rb_out.size / SSH_OUTPUT_RESERVE_DIV;
}

static int out_write(ssh_session_t *ss, const char *buf, int length, bool err)
{
	ssh_server_t *st = ss ? ss->server : NULL;
	int written = 0;

	if (!ss || ss->cstate != CS_CONNECT)
		return -1;
	if (!ss->rb_out.buf)
		return -1;	/* an SFTP session: no shell output (ssh_session_login_buffers()) */

	/* rb_out is only used in thread context; send_cb takes the lwIP lock itself. */
	uint64_t deadline = 0, wait_start = 0;
	uint32_t allowed = 0;		/* what this write may wait */
	size_t room = 0;		/* stack, measured once the ring is found full */
	while (written < length && ss->cstate == CS_CONNECT) {
		size_t len = ssh_ringbuffer_free(&ss->rb_out);
		if (len < 1) {
			/* Full despite the input-side flow control in ssh_session_read() (one command
			   printing more than the reserve). Keep the session moving: lwIP processes ACKs
			   in the background, and the worker handles the client's window adjusts. */
			if (ss->output_stalled || ss->peer_closed)
				break;	/* client not reading (or gone): drop without waiting */
			if (!deadline) {
				allowed = ss->write_waited_us < SSH_PASS_WAIT_US ?
					SSH_PASS_WAIT_US - ss->write_waited_us : 0;
				if (allowed > SSH_WRITE_WAIT_US)
					allowed = SSH_WRITE_WAIT_US;
				wait_start = time_us_64();
				deadline = wait_start + allowed;
				room = stackmon_room();
			}
			if (room < SSH_STACK_SEND + SSH_STACK_IRQ_RESERVE) {
				LOG_MSG(LOG_NOTICE, "SSH session %u: output dropped (written too deep to "
					"wait for room)", ss->index + 1);
				ss->output_stalled = true;
				break;
			}
			if (time_us_64() >= deadline) {
				/* Without taking input in, a window adjust from the client waits too: it
				   may be reading after all. */
				if (room < SSH_STACK_INPUT + SSH_STACK_IRQ_RESERVE) {
					LOG_MSG(LOG_NOTICE, "SSH session %u: output dropped (no room made "
						"while the client's input waited)", ss->index + 1);
				} else if (allowed < SSH_WRITE_WAIT_US) {
					LOG_MSG(LOG_NOTICE, "SSH session %u: output dropped (waited %u ms "
						"for the client already)", ss->index + 1,
						(unsigned)(SSH_PASS_WAIT_US / 1000));
				} else {
					LOG_MSG(LOG_NOTICE, "SSH session %u: client not reading, dropping "
						"output", ss->index + 1);
				}
				ss->output_stalled = true;
				break;
			}
			/* The client's input waits for the main loop when there isn't room to take it
			   in here; then only ACKs (lwIP, in the background) make room. */
			if (ss->work_pending && room >= SSH_STACK_INPUT + SSH_STACK_IRQ_RESERVE) {
				ss->work_pending = false;
				ssh_session_process_input(ss);
			} else {
				sleep_us(200);
			}
			ssh_session_flush(ss);
			continue;
		}
		if (len > (size_t)(length - written))
			len = (size_t)(length - written);
		if (err) {
			out_mark(ss, ss->rb_out.tail, len, true);
			ss->out_err_queued += len;
		}
		ssh_ringbuffer_add(&ss->rb_out, buf + written, len, false);
		written += (int)len;
	}
	if (deadline)
		ss->write_waited_us += (uint32_t)(time_us_64() - wait_start);
	/* Sent by ssh_session_send_output() after the shell has run (or above when rb_out fills):
	   one write per piece of output would cost one encrypted packet each. */
	return written;
}

int ssh_session_write(ssh_session_t *ss, const char *buf, int length)
{
	return out_write(ss, buf, length, false);
}

int ssh_session_write_err(ssh_session_t *ss, const char *buf, int length)
{
	return out_write(ss, buf, length, ss && ss->out_err);
}

void ssh_session_send_output(ssh_session_t *ss)
{
	if (ss && ss->cstate == CS_CONNECT && ssh_ringbuffer_used(&ss->rb_out) > 0)
		ssh_session_flush(ss);
}


int ssh_session_read(ssh_session_t *ss, char *buf, int length)
{
	if (!ss || ss->cstate != CS_CONNECT)
		return -1;
	/* Output flow control: hold input back while earlier output is still queued, so the
	   commands it runs have room for theirs. Unread input stays in rb_in and then in wolfSSH,
	   whose window then makes the client wait too. */
	if (ssh_ringbuffer_free(&ss->rb_out) < ss->rb_out.size / SSH_OUTPUT_RESERVE_DIV)
		return 0;
	return ssh_session_read_now(ss, buf, length);
}

bool ssh_session_drop_to(ssh_session_t *ss, char c)
{
	if (!ss || ss->cstate != CS_CONNECT)
		return false;

	/* rb_in is filled by ssh_session_process_input(), also in thread context. */
	size_t used = ssh_ringbuffer_used(&ss->rb_in), end = 0;
	for (size_t i = 0; i < used; i++)
		if (ss->rb_in.buf[(ss->rb_in.head + i) % ss->rb_in.size] == (uint8_t)c)
			end = i + 1;
	if (!end)
		return false;
	ssh_ringbuffer_read(&ss->rb_in, NULL, end);
	ss->taken += (uint32_t)end;

	return true;
}

int ssh_session_read_now(ssh_session_t *ss, char *buf, int length)
{
	size_t len;

	if (!ss || ss->cstate != CS_CONNECT)
		return -1;
	if (length < 1 || (len = ssh_ringbuffer_used(&ss->rb_in)) < 1)
		return 0;
	if (len > (size_t)length)
		len = (size_t)length;

	/* rb_in is filled by ssh_session_process_input(), also in thread context. */
	ssh_ringbuffer_read(&ss->rb_in, (uint8_t*)buf, len);
	ss->taken += (uint32_t)len;

	return (int)len;
}


err_t ssh_session_get_client_ip(const ssh_session_t *ss, ip_addr_t *ip, uint16_t *port)
{
	err_t res = ERR_CONN;

	if (!ss)
		return ERR_ARG;

	/* ss->client can be cleared by ssh_server_err() in interrupt context: check under lock. */
	cyw43_arch_lwip_begin();
	if (ss->cstate != CS_NONE && ss->client) {
		if (ip)
			ip_addr_set(ip, &ss->client->remote_ip);
		if (port)
			*port = ss->client->remote_port;
		res = ERR_OK;
	}
	cyw43_arch_lwip_end();

	return res;
}


bool ssh_session_ends(const ssh_session_t *ss, uint32_t *client, uint32_t *ours)
{
	cyw43_arch_lwip_begin();                /* as above */
	bool there = ss->cstate == CS_CONNECT && ss->client;
	if (there) {
		*client = lwip_ntohl(ip_2_ip4(&ss->client->remote_ip)->addr);
		*ours = lwip_ntohl(ip_2_ip4(&ss->client->local_ip)->addr);
	}
	cyw43_arch_lwip_end();

	return there;
}


err_t ssh_session_disconnect(ssh_session_t *ss)
{
	ssh_server_t *st = ss ? ss->server : NULL;
	ip_addr_t ip;
	uint16_t port;

	if (!ss || ss->cstate == CS_NONE || ss->cstate == CS_CLOSING)
		return ERR_OK;

	if (ssh_session_get_client_ip(ss, &ip, &port) == ERR_OK)
		LOG_MSG(LOG_AUTH | no_login(ss) | LOG_NOTICE, "SSH user (%s) disconnected from %s:%u (session %u)",
			ss->login[0] ? ss->login : "<unknown>", IP_STR(&ip), port,
			ss->index + 1);

	if (ss->cstate == CS_CONNECT && ss->ssh && !ss->peer_closed) {
		/* ssh_session_finish() (via ssh_server_service) sends what the session still has
		   queued, then exit status 0, EOF and channel close; the client answers by closing.
		   exit_sent is cleared before entering CS_CLOSING so the slot cannot be reclaimed
		   while output is still going out. */
		ss->exit_sent = false;
		ss->output_taken = false;
		ss->closing_start_us = time_us_64();
		set_closing_deadline(ss, SSH_DRAIN_TIMEOUT_US);
		ss->cstate = CS_CLOSING;
		ss->work_pending = true;
		return ERR_OK;
	}

	return ssh_close_session(ss);
}


/* --- helpers --------------------------------------------------------------------------- */

const char* ssh_server_connection_state_name(enum ssh_connection_state state)
{
	switch (state) {
	case CS_NONE:
		return "No Connection";
	case CS_ACCEPT:
		return "Accepted";
	case CS_CONNECT:
		return "Connected";
	case CS_CLOSING:
		return "Closing";
	}
	return "Unknown";
}


const char *ssh_server_get_pubkey_hash(const void *pkey, uint32_t pkey_len,
				char *str_buf, uint32_t str_buf_len)
{
	uint8_t hash[WC_SHA256_DIGEST_SIZE];
	word32 out_len = str_buf_len;

	if (!pkey || pkey_len < 1 || !str_buf || str_buf_len < 1)
		return NULL;

	if (wc_Sha256Hash(pkey, pkey_len, hash))
		return NULL;

	if (Base64_Encode_NoNl(hash, sizeof(hash), (byte*)str_buf, &out_len))
		return NULL;

	if (out_len > str_buf_len)
		out_len = str_buf_len;
	str_buf[out_len - 1] = 0;

	return str_buf;
}


void ssh_server_log_level(int priority)
{
	global_log_level = priority;
}

/* eof :-) */
