// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The IRC client's state (see irc_client.h).

#include "irc/irc_client.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/utf8cut.h"

// --- the log -----------------------------------------------------------------------------------------

static void log_add(irc_log_t *l, const char *text) {
    size_t n = strlen(text) + 1;
    if (n > l->cap)
        return;
    if (l->len + n > l->cap) {
        // At least a quarter goes at once, so that many short lines don't each move all the rest.
        size_t least = l->len + n - l->cap, drop = 0;
        if (least < l->cap / 4)
            least = l->cap / 4;
        while (drop < l->len && drop < least)
            drop += strlen(l->buf + drop) + 1;
        memmove(l->buf, l->buf + drop, l->len - drop);
        l->first += drop;
        l->len -= drop;
    }
    memcpy(l->buf + l->len, text, n);
    l->len += n;
}

size_t irc_log_before(const irc_log_t *l, size_t at) {
    size_t i = at - l->first;
    if (!i)
        return at;
    for (i--; i && l->buf[i - 1]; i--)
        ;
    return l->first + i;
}

// A line is made in c->line: begin() starts it with the time and the client's own words, more()
// adds the server's, made plain, as many as fit, and done() puts it in the log.
static void begin(irc_client_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void begin(irc_client_t *c, const char *fmt, ...) {
    int n = snprintf(c->line, sizeof(c->line), "%s%s", c->stamp, c->stamp[0] ? " " : "");
    int room = (int)sizeof(c->line) - n;
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(c->line + n, (size_t)room, fmt, ap);
    va_end(ap);
    if (len >= room)
        c->line[utf8_cut(c->line, sizeof(c->line) - 1, sizeof(c->line) - 2)] = '\0';
}

static void more(irc_client_t *c, const char *theirs) {
    size_t n = strlen(c->line);
    irc_plain(c->line + n, sizeof(c->line) - n, theirs);
}

static void done(irc_client_t *c) {
    log_add(&c->log, c->line);
}

void irc_client_say(irc_client_t *c, const char *text) {
    begin(c, "-!- %s", text);
    done(c);
}

// A name of the server's as it is shown.
typedef struct {
    char s[IRC_NAME_MAX];
} name_t;

static name_t name(const char *theirs) {
    name_t n;
    irc_plain_name(n.s, sizeof(n.s), theirs);
    return n;
}

// --- the conversations -----------------------------------------------------------------------------

static int find(const irc_client_t *c, const char *who) {
    for (unsigned i = 0; i < c->targets; i++)
        if (irc_same(c->target[i].name, who, !c->s.ascii))
            return (int)i;
    return -1;
}

static int add(irc_client_t *c, const char *who, unsigned most) {
    int i = find(c, who);
    if (i >= 0)
        return i;
    if (c->targets >= most || !irc_target_ok(who))
        return -1;
    irc_target_t *t = &c->target[c->targets];
    memset(t, 0, sizeof(*t));
    strcpy(t->name, who);
    t->in = !irc_is_channel(who);
    return (int)c->targets++;
}

static void show(irc_client_t *c, int i) {
    if (i < 0 || (unsigned)i >= c->targets)
        return;
    c->current = i;
    c->target[i].unread = 0;
    c->target[i].chosen = true;
}

// Closed. In the place of the current one comes the nearest the user has been to, or none.
static void drop(irc_client_t *c, int i) {
    memmove(&c->target[i], &c->target[i + 1],
            (c->targets - (unsigned)i - 1) * sizeof(c->target[0]));
    c->targets--;
    if (c->current > i) {
        c->current--;
    } else if (c->current == i) {
        c->current = -1;
        int before = i - 1, after = i;
        while (before >= 0 && !c->target[before].chosen)
            before--;
        while (after < (int)c->targets && !c->target[after].chosen)
            after++;
        show(c, after < (int)c->targets ? after : before);
    }
}

void irc_client_go(irc_client_t *c, int i) {
    c->asked[0] = '\0';
    show(c, i);
}

void irc_client_turn(irc_client_t *c, int step) {
    int n = (int)c->targets, from = c->current;
    if (from < 0)                               // none: the first one, or the last
        from = step > 0 ? -1 : 0;
    if (n)
        irc_client_go(c, (from + step + n) % n);
}

static void count_unread(irc_client_t *c, int i) {
    if (i >= 0 && i != c->current && c->target[i].unread < 999)
        c->target[i].unread++;
}

// --- what the server says --------------------------------------------------------------------------

static void on_text(irc_client_t *c, irc_msg_t *m, bool notice) {
    const char *to = m->arg[0], *rest, *text = m->arg[1];
    if (to[strspn(to, "~@%+")] == '#')          // to its operators only ("@#sos")
        to += strspn(to, "~@%+");
    bool channel = to[0] == '#' || to[0] == '&';
    name_t from = name(m->source), where = name(to);
    char ctcp[16];
    bool action = false;
    // (The line is the session's own buffer: a handler may change it.)
    if (irc_ctcp((char *)(uintptr_t)text, ctcp, sizeof(ctcp), &rest)) {
        action = !strcmp(ctcp, "ACTION");
        if (!action) {                          // a question to the program: not answered
            if (!notice) {
                name_t what = name(ctcp);
                begin(c, "-!- %s asked this client for %s: no answer goes out", from.s, what.s);
                done(c);
            }
            return;
        }
        text = rest;
    }
    if (notice) {
        begin(c, "%s%s-%s- ", channel ? where.s : "", channel ? " " : "", from.s);
    } else if (channel) {
        count_unread(c, find(c, to));
        begin(c, action ? "%s * %s " : "%s <%s> ", where.s, from.s);
    } else {
        count_unread(c, add(c, m->source, IRC_TARGETS_THEIRS));
        if (action)
            begin(c, "*%s* * %s ", from.s, from.s);
        else
            begin(c, "*%s* ", from.s);
    }
    more(c, text);
    done(c);
}

// "nick has <what>", with the reason if there is one.
static void happened(irc_client_t *c, const char *where, const char *who, const char *what,
                     const char *why) {
    name_t at = name(where), n = name(who);
    begin(c, "%s%s-!- %s %s%s", at.s, at.s[0] ? " " : "", n.s, what, *why ? ": " : "");
    more(c, why);
    done(c);
}

static void on_join(irc_client_t *c, irc_msg_t *m) {
    if (irc_session_is_me(&c->s, m->source)) {
        int i = add(c, m->arg[0], IRC_TARGETS);
        if (i >= 0) {
            c->target[i].in = true;
            // Where typed lines go changes only for what was asked for, and not under the user's
            // hands, unless what they type was for nobody yet.
            if (irc_same(c->asked, m->arg[0], !c->s.ascii)) {
                c->asked[0] = '\0';
                if (!c->typing || c->current < 0)
                    irc_client_go(c, i);
            }
        }
        c->names = 0;
    }
    happened(c, m->arg[0], m->source, "has joined", "");
}

static void left(irc_client_t *c, const char *channel) {
    int i = find(c, channel);
    if (i >= 0)
        c->target[i].in = false;
}

static void on_nick(irc_client_t *c, irc_msg_t *m) {
    const char *to = m->arg[0];
    int i = find(c, m->source);
    // A person's name follows them; a channel has none to change, and nobody becomes one.
    if (i >= 0 && !irc_is_channel(m->source) && !irc_is_channel(to) && irc_target_ok(to) &&
        find(c, to) < 0)
        strcpy(c->target[i].name, to);
    name_t was = name(m->source), is = name(m->arg[0]);
    begin(c, "-!- %s is now %s", was.s, is.s);
    done(c);
}

// The arguments from `first` on, to the end of the line.
static void more_args(irc_client_t *c, const irc_msg_t *m, unsigned first) {
    for (unsigned i = first; i < m->argc; i++) {
        more(c, " ");
        more(c, m->arg[i]);
    }
    done(c);
}

static void on_numeric(irc_client_t *c, irc_msg_t *m) {
    // An error about the channel asked for (403, 405, 471, 473 to 477, ..., and InspIRCd's 926 for
    // a forbidden one): we don't get in, and a join that comes later isn't the answer to that /join.
    if (((m->num >= 400 && m->num < 600) || m->num == 926) &&
        irc_same(c->asked, m->arg[1], !c->s.ascii))
        c->asked[0] = '\0';
    switch (m->num) {
    case 2: case 3: case 4: case 5:             // the server's version and its abilities
    case 250: case 251: case 252: case 253: case 254: case 255: case 265: case 266: // its counts
    case 333:                                   // who set the topic
    case 376:                                   // the end of the message of the day
        return;
    case 332: {
        name_t at = name(m->arg[1]);
        begin(c, "%s -!- the topic: ", at.s);
        more(c, m->arg[2]);
        done(c);
        return;
    }
    case 353: {                                 // names: the first line of them, and their number
        bool first = !c->names;
        for (const char *p = m->arg[3]; *(p += strspn(p, " ")); p += strcspn(p, " "))
            c->names++;
        if (first && c->names) {
            name_t at = name(m->arg[2]);
            begin(c, "%s -!- here: ", at.s);
            more(c, m->arg[3]);
            done(c);
        }
        return;
    }
    case 366: {
        name_t at = name(m->arg[1]);
        begin(c, "%s -!- %u %s here", at.s, c->names, c->names == 1 ? "person" : "people");
        done(c);
        c->names = 0;
        return;
    }
    default:                                    // the first argument is our nickname
        begin(c, "-!-");
        more_args(c, m, m->argc > 1 ? 1 : 0);
        return;
    }
}

static void on_message(void *ctx, irc_msg_t *m) {
    irc_client_t *c = ctx;
    if (m->num) {
        on_numeric(c, m);
    } else if (!strcmp(m->cmd, "PRIVMSG")) {
        on_text(c, m, false);
    } else if (!strcmp(m->cmd, "NOTICE")) {
        on_text(c, m, true);
    } else if (!strcmp(m->cmd, "JOIN")) {
        on_join(c, m);
    } else if (!strcmp(m->cmd, "PART")) {
        if (irc_session_is_me(&c->s, m->source))
            left(c, m->arg[0]);
        happened(c, m->arg[0], m->source, "has left", m->arg[1]);
    } else if (!strcmp(m->cmd, "KICK")) {
        if (irc_session_is_me(&c->s, m->arg[1]))
            left(c, m->arg[0]);
        name_t by = name(m->source);
        char what[IRC_NAME_MAX + 24];
        snprintf(what, sizeof(what), "was put out by %s", by.s);
        happened(c, m->arg[0], m->arg[1], what, m->arg[2]);
    } else if (!strcmp(m->cmd, "QUIT")) {
        happened(c, "", m->source, "has left IRC", m->arg[0]);
    } else if (!strcmp(m->cmd, "NICK")) {
        on_nick(c, m);
    } else if (!strcmp(m->cmd, "TOPIC")) {
        happened(c, m->arg[0], m->source, "set the topic", m->arg[1]);
    } else if (!strcmp(m->cmd, "INVITE")) {
        happened(c, "", m->source, "asks you to join", m->arg[1]);
    } else {
        name_t by = name(m->source);
        begin(c, "-!- %s: %s", by.s, m->cmd);
        more_args(c, m, 0);
    }
}

// --- what the user types ---------------------------------------------------------------------------

void irc_client_init(irc_client_t *c, char *buf, size_t cap) {
    memset(c, 0, sizeof(*c));
    c->log.buf = buf;
    c->log.cap = cap;
    c->current = -1;
}

bool irc_client_start(irc_client_t *c, const irc_io_t *io, const char *nick, const char *user,
                      const char *pass, size_t n, uint32_t now_ms) {
    return irc_session_start(&c->s, io, on_message, c, nick, user, pass, n, now_ms);
}

// Send, or say why not.
static irc_did_t sent(irc_client_t *c, irc_sent_t r) {
    switch (r) {
    case IRC_SENT:
        return IRC_DID;
    case IRC_FULL:
        irc_client_say(c, "too much is waiting to be sent: try again in a few seconds");
        return IRC_KEEP;
    case IRC_BAD:
        irc_client_say(c, "that can't be sent as one message");
        return IRC_KEEP;
    case IRC_OFFLINE:
        break;
    }
    irc_client_say(c, "not connected: nothing was sent");
    return IRC_KEEP;
}

static irc_did_t send1(irc_client_t *c, const char *cmd, const char *a, const char *b) {
    const char *args[] = {a, b};
    return sent(c, irc_session_send(&c->s, cmd, args, b ? 2 : a ? 1 : 0));
}

// A message of ours, and its line in the log.
static irc_did_t say_to(irc_client_t *c, const char *to, const char *text, bool action) {
    char whole[IRC_LINE_MAX + 1];
    int len = snprintf(whole, sizeof(whole), action ? "\x01" "ACTION %s\x01" : "%s", text);
    // Room for what the server puts in front for the others (":nick!user@host ").
    if (len < 0 || (size_t)len > IRC_LINE_MAX - 110 - IRC_NAME_MAX)
        return sent(c, IRC_BAD);
    if (send1(c, "PRIVMSG", to, whole) != IRC_DID)
        return IRC_KEEP;
    name_t me = name(c->s.nick), where = name(to);
    if (irc_is_channel(to))
        begin(c, action ? "%s * %s " : "%s <%s> ", where.s, me.s);
    else if (action)
        begin(c, "-> *%s* * %s ", where.s, me.s);
    else
        begin(c, "-> *%s* ", where.s);
    more(c, text);
    done(c);
    return IRC_DID;
}

static irc_did_t say_here(irc_client_t *c, const char *text, bool action) {
    if (c->current < 0) {
        irc_client_say(c, c->targets ? "no conversation is chosen: Ctrl-N goes to the next one"
                                     : "nobody to send it to: /join a channel, or /query somebody");
        return IRC_KEEP;
    }
    const irc_target_t *t = &c->target[c->current];
    if (!t->in) {
        irc_client_say(c, "you aren't in that channel: /join it again");
        return IRC_KEEP;
    }
    irc_did_t r = say_to(c, t->name, text, action);
    if (r == IRC_DID)
        c->asked[0] = '\0';                     // they are talking here now
    return r;
}

static irc_did_t usage(irc_client_t *c, const char *text) {
    begin(c, "-!- usage: %s", text);
    done(c);
    return IRC_DID;
}

// The first word of *p, *p moved to what follows it.
static char *word(char **p) {
    char *w = *p + strspn(*p, " ");
    char *end = w + strcspn(w, " ");
    *p = end + strspn(end, " ");
    *end = '\0';
    return w;
}

static irc_did_t do_join(irc_client_t *c, char *rest) {
    char *channel = word(&rest), *key = word(&rest);
    if (!irc_is_channel(channel))
        return usage(c, "/join #channel [key]");
    if (find(c, channel) < 0 && c->targets >= IRC_TARGETS) {
        irc_client_say(c, "too many conversations: /part one first");
        return IRC_DID;
    }
    int i = find(c, channel);
    if (i >= 0 && c->target[i].in) {            // in it already: the server wouldn't say so again
        irc_client_go(c, i);
        return IRC_DID;
    }
    irc_did_t r = send1(c, "JOIN", channel, *key ? key : NULL);
    if (r == IRC_DID)
        strcpy(c->asked, channel);
    return r;
}

// Leave a channel, or forget a conversation with somebody, or a channel we are out of.
static irc_did_t do_part(irc_client_t *c, char *rest) {
    int i = c->current;
    if (*rest) {
        char *p = rest, *who = word(&p);
        i = find(c, who);
        rest = p;
    }
    if (i < 0)
        return usage(c, "/part [#channel|nick [reason]] (in none of them)");
    if (irc_is_channel(c->target[i].name) && c->target[i].in) {
        irc_did_t r = send1(c, "PART", c->target[i].name, *rest ? rest : NULL);
        if (r != IRC_DID)
            return r;
    }
    drop(c, i);
    return IRC_DID;
}

static irc_did_t do_msg(irc_client_t *c, char *rest) {
    char *to = word(&rest);
    if (!irc_target_ok(to) || !*rest)
        return usage(c, "/msg nick text");
    return say_to(c, to, rest, false);
}

static irc_did_t do_query(irc_client_t *c, char *rest) {
    char *who = word(&rest);
    if (!irc_target_ok(who) || irc_is_channel(who))
        return usage(c, "/query nick [text]");
    int i = add(c, who, IRC_TARGETS);
    if (i < 0) {
        irc_client_say(c, "too many conversations: /part one first");
        return IRC_DID;
    }
    irc_client_go(c, i);
    return *rest ? say_to(c, who, rest, false) : IRC_DID;
}

static irc_did_t do_nick(irc_client_t *c, char *rest) {
    char *nick = word(&rest);
    if (!irc_nick_ok(nick))
        return usage(c, "/nick name (letters, digits and -[]\\`_^{|})");
    return send1(c, "NICK", nick, NULL);
}

static irc_did_t do_help(irc_client_t *c) {
    static const char *const lines[] = {
        "/join #channel [key]  /part [#channel [reason]]  /channels (or Ctrl-O)",
        "/msg nick text  /query nick [text]  /me text  /nick name  /quit [reason]",
        "Ctrl-N, Ctrl-P: the next conversation, the one before. PgUp, PgDn: scroll.",
        "A line without / goes to the conversation named at the bottom.",
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
        irc_client_say(c, lines[i]);
    return IRC_DID;
}

irc_did_t irc_client_input(irc_client_t *c, char *line, uint32_t now_ms) {
    if (!line[strspn(line, " ")])
        return IRC_DID;
    if (line[0] != '/' || line[1] == '/')
        return say_here(c, line[0] == '/' ? line + 1 : line, false);
    char *rest = line + 1, *cmd = word(&rest);
    if (!strcmp(cmd, "join") || !strcmp(cmd, "j"))
        return do_join(c, rest);
    if (!strcmp(cmd, "part"))
        return do_part(c, rest);
    if (!strcmp(cmd, "msg"))
        return do_msg(c, rest);
    if (!strcmp(cmd, "query"))
        return do_query(c, rest);
    if (!strcmp(cmd, "me"))
        return *rest ? say_here(c, rest, true) : usage(c, "/me text");
    if (!strcmp(cmd, "nick"))
        return do_nick(c, rest);
    if (!strcmp(cmd, "quit")) {
        irc_session_quit(&c->s, rest, now_ms);
        return IRC_LEAVE;
    }
    if (!strcmp(cmd, "channels"))
        return IRC_SHOW_CHANNELS;
    if (!strcmp(cmd, "help"))
        return do_help(c);
    irc_client_say(c, "no such command: /help lists them");
    return IRC_KEEP;
}
