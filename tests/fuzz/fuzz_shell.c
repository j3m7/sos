// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The whole shell: a session typed at the shell of tests/test_shell_line.c, with its fake commands (jobs,
// questions, readers and writers of pipes, a pager, files). The first byte picks the session (see
// begin()); then each byte is typed, but these, which no UTF-8 has:
//   0xff n   the nth of tokens[]: commands, operators and keys
//   0xfe n   n % 16 passes of the main loop with nothing typed
//   0xfd n   time goes on, by n squared milliseconds
//   0xfc n   the nth request for memory from here on fails, once
//   0xfb n   something from outside: see outside()
//
// Checked:
//   - no memory error, with every request for memory able to fail, and none left when the session ends;
//   - what reaches a terminal is text and the shell's own sequences: whatever a command prints or is
//     typed, no other control character or broken UTF-8;
//   - the line being typed, the history and the search stay within their bounds;
//   - Ctrl-C (and a full-screen program's own key) always leads back to a prompt that runs a line;
//   - once the session is over, no file, big job or pager of it is still open.

// The test's file as it is, with its fakes. This target runs what it types itself (shell_execute() below).
int test_shell_line_main(int argc, char **argv);
#define main test_shell_line_main
#define shell_execute test_shell_execute
#include "../test_shell_line.c"
#undef shell_execute
#undef main

#include "fuzz.h"
#include "heap_fail.h"

#define MUST(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)

static const char *const tokens[] = {
    "\r", "\r", "\x03", "\x04", "\x1a", "\x12", "\x07", "\x11", "\t", "\x1b[A", "\x1b[B", "\x1b[D", "\x1b[C",
    "\x7f", "\x15", "\x17", "\x19", ("\x1b" "b"), "\x1b[1;120R",
    " ", " && ", " || ", " ; ", " &", " | ", " > ", " >> ", " # ", "'", "\"", "\\", "~", "*", "?", "$", "(", ")",
    "/f", "/good", "/gone", "/s1", "/s2", "/s3", "/s4", "%1", "%2", "%0", "%99999999999", "%", "2000", "700", "3",
    "yes", "no", "say ", "who", "job", "jobg *", "jobnow", "ask", "askend", "askjob", "askhere", "askagain", "asksecret",
    "askfresh", "askdeny", "answerjob", "fails", "wrong", "nosuch", "raw", "rawnap", "quiet", "probe", "hostile", "half",
    "split", "ctl", "big", "toolong", "gen ", "src ", "srcfail", "srcsay", "srcmsg ", "sync ", "syncbad", "chunky 900 300",
    "rd", "rdq", "rdno", "rdecho", "rdslow", "rdstuck", "rdroom", "roomjob", "nap 100", "napev", "bigj 4", "bigjlate 2 3",
    "msgjob", "msgnow", "hurryjob", "cat ", "cp ", "rm ", "tar ", "echo ", "cd /", "cd /docs", "pwdx", "sh ", "lua ",
    "bn-kit", "bn-sh", "bn-opts", "/var/bin/bn-env", "make", "clear", "time ", "sudo ", "rejoin ", "jobs", "jobs -o ",
    "fg", "fg ", "bg", "bg ", "kill ", "kill %1", "logout", "exit", "attach", "grep a", "grep -v b", "head -2",
    "tail -2", "wc", "tee /f", "tee -a /good", "more", "admincmd", "consolecmd", "needadmin", "/endless", "timectl ",
    "key del ", "$?", "$?", "$?>", "\"$?", "say $? ", " 2> ", " 2>> ", " 2>&1", " 2>/dev/null", "both", "bothjob", "bothask",
    // one behind the other: a full line of them
    "$? $? $? $? $? $? $? $? $? $? $? $? $? $? $? $? $? $? $? $? ", "$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?$?",
    "$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>$?>",
};
#define NTOKENS (sizeof(tokens) / sizeof(tokens[0]))

// --- the terminal --------------------------------------------------------------------------------

static struct {
    char in[256];
    size_t in_len, in_pos;
    int columns, space;
    bool backlog, over;
    // What comes out: a character or a sequence not complete yet.
    unsigned char part[32];
    size_t part_len, want;
    char last[16384];                       // the text since the last clear, its end: a background job may say much
    size_t last_len;
} term;

static int term_read(void *ctx, char *buf, int len) {
    (void)ctx;
    size_t n = term.in_len - term.in_pos;
    n = n < (size_t)len ? n : (size_t)len;
    memcpy(buf, term.in + term.in_pos, n);
    term.in_pos += n;
    return (int)n;
}

static void see(unsigned char c) {
    if (term.part_len) {
        MUST(term.part_len < sizeof(term.part));
        term.part[term.part_len++] = c;
        if (term.part[0] == 0x1b) {
            if (term.part_len == 2 && (c == '7' || c == '8'))   // the cursor kept and put back
                term.part_len = 0;
            else if (term.part_len == 2)
                MUST(c == '[');
            else if (c >= 0x40) {               // the cursor's moves, erasing, the question where it is
                MUST(strchr("ABCDHJKn", c));
                term.part_len = 0;
            } else {
                MUST(c >= 0x20);
            }
            return;
        }
        MUST((c & 0xc0) == 0x80);
        if (term.part_len == 2)             // U+0080 to U+009F are control characters
            MUST(term.part[0] != 0xc2 || c >= 0xa0);
        if (term.part_len == term.want)
            term.part_len = 0;
        return;
    }
    if (c == 0x1b || c >= 0x80) {
        term.part[term.part_len++] = c;
        term.want = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
        MUST(c == 0x1b || (c >= 0xc2 && c <= 0xf4));
        return;
    }
    MUST(c != 0x7f && (c >= 0x20 || c == '\r' || c == '\n' || c == '\t' || c == '\b' || c == '\a'));
}

static void term_write(void *ctx, const char *buf, int len) {
    (void)ctx;
    for (int i = 0; i < len; i++) {
        see((unsigned char)buf[i]);
        if (term.last_len == sizeof(term.last) - 1) {
            term.last_len /= 2;
            memmove(term.last, term.last + sizeof(term.last) - 1 - term.last_len, term.last_len);
        }
        term.last[term.last_len++] = buf[i];
    }
    term.last[term.last_len] = '\0';
}

static void term_logout(void *ctx) {
    (void)ctx;
    term.over = true;
}

static int term_columns(void *ctx) {
    (void)ctx;
    return term.columns;
}

static int term_space(void *ctx) {
    (void)ctx;
    return term.space;
}

static bool term_backlog(void *ctx) {
    (void)ctx;
    return term.backlog;
}

static bool may_sudo(const shell_t *s) {
    (void)s;
    return true;
}

static const shell_io_t channels[] = {
    {.name = "ssh", .read = term_read, .write = term_write, .logout = term_logout, .crlf = true, .columns = term_columns,
     .write_space = term_space, .out_backlog = term_backlog, .line_waits = term_backlog, .may_sudo = may_sudo},
    {.name = "console", .read = term_read, .write = term_write, .logout = term_logout, .console = true},
    {.name = "ssh", .read = term_read, .write = term_write, .logout = term_logout, .crlf = true, .columns = no_terminal,
     .write_space = term_space},
};

// --- the commands --------------------------------------------------------------------------------

static bool small_number(const char *s) {
    return *s && strlen(s) <= 4 && s[strspn(s, "0123456789")] == '\0' && atoi(s) <= 2000;
}

// The test's commands, but for those that would leave the fakes' own buffers or take for ever.
static bool asked;                          // the target's own `say alive` is typed: nobody else's says it
bool shell_execute(shell_t *s, int argc, char **argv);
bool shell_execute(shell_t *s, int argc, char **argv) {
    if (strchr(argv[0], ' '))                   // 'sync -1', quoted: one word here, two to the fakes
        return false;
    if (!asked && argc > 1 && !strcmp(argv[1], "alive"))
        return false;
    static const char *const counts[] = {"gen", "src", "srcmsg", "sync", "chunky", "bigj", "bigjlate", "nap"};
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++)
        if (!strcmp(argv[0], counts[i]))
            for (int k = 1; k < argc; k++)
                if (!small_number(argv[k]))
                    return false;
    script_opts_t opts;
    int file = 1;
    if (!strcmp(argv[0], "bye") ||              // ends the session under the typing: shell_end() is run below
        (!strcmp(argv[0], "lua") && script_opts_take(argc, argv, &file, &opts)) ||
        ((!strcmp(argv[0], "cd") || !strcmp(argv[0], "chdir")) && argc == 2 && argv[1][0] != '/'))
        return false;
    n_executed = 16;                            // the test's record of them is full
    return test_shell_execute(s, argc, argv);
}

// --- the session ---------------------------------------------------------------------------------

static void pass(void) {
    if (rd_len > sizeof(rd_got) / 2)            // the readers count what they get: from the start again
        rd_len = 0;
    (void)loop_pass_begin();
    shell_poll(&sh);
    make_poll();                                // as the main loop does
    fake_now_us += 1000;
    const lineedit_t *le = &sh.le;
    MUST(le->len <= LINEEDIT_MAX && le->cursor <= le->len);
    MUST(sh.hist.len <= sizeof(sh.hist.buf) && (!sh.hist.len || !sh.hist.buf[sh.hist.len - 1]));
    MUST(sh.hist.search.q_len <= sizeof(sh.hist.search.q) && sh.hist.pos >= -1);
    MUST(!test_failures);
}

static void send(const char *s, size_t n) {
    MUST(n <= sizeof(term.in));
    memcpy(term.in, s, n);
    term.in_len = n;
    term.in_pos = 0;
    for (int i = 0; i < 4 && (!i || term.in_pos < n); i++)
        pass();
}

// Something that isn't typed.
static void outside(unsigned what) {
    switch (what % 8) {
    case 0: term.columns = what & 0x80 ? 0 : 20 + (int)(what >> 3) * 5; break;
    case 1: term.backlog = !term.backlog; break;
    case 2: term.space = term.space > 100 ? (int)(what >> 3) : 2000; break;
    case 3:                                     // another shell takes its question over
        if (sh.ask.fn && sh.ask.fn != askagain_answer)
            shell_question_cancel(&sh, sh.ask.fn, "taken over");
        break;
    case 4:                                     // a message
        shell_hide_input(&sh);
        shell_printf(&sh, "wall: hello \x1b]0;x \x1b[31m\n");
        shell_show_input(&sh);
        break;
    case 5: tee_fails((tee_fail_t)((what >> 3) % 4)); break;
    case 6: gp.refuse = !gp.refuse; break;
    default: bn_tab = !bn_tab; break;
    }
    if (!tee_full_at)
        tee_full_at = sizeof(tee_card) - 1;
}

static void begin(unsigned how) {
    static const char *const card[] = {"/a.txt", "/b.txt", "/docs/", "/docs/guide.txt", "/docs/gui/", "/12", "/-r",
                                       "/job", NULL};
    start(&io_plain);
    shell_end(&sh);
    shell_forget(&sh);
    if (!ff_files[0].path[0]) {
        ff_put("/s1", "say one\nwho | grep w\njob\n");
        ff_put("/s2", "fails\nsay after && ask ; gen 900 | wc\n");
        ff_put("/s3", "sh /s3\n");
        ff_put("/s4", "askend\nsay x > /f\nsh /s1\nraw\n");
        ff_put("/Makefile", "all: a b\na:\n\tsay made\nb:\n\tjob\n\tfails\n");
    }
    memset(&term, 0, sizeof(term));
    term.columns = 80;
    term.space = 2000;
    stub_glob_fs_set(card);
    tee_fails(TEE_OK);
    tee_full_at = sizeof(tee_card) - 1;
    tee_append = false;
    job_steps = 3;
    job_ask_step = how & 0x10 ? 2 : 0;
    job_drop_step = 0;
    job_partial = how & 0x20;
    nap_reset(4);
    here_prints = here_prompt = "Here? ";
    shell_init(&sh, &channels[how % 4 % 3], &term);
    if (how & 4)
        shell_set_user(&sh, 1000, "alice");
}

// Back to a prompt, whatever runs or asks: each key a program may want.
static bool come_back(void) {
    term.backlog = false;
    term.space = 2000;
    for (int i = 0; i < 100 && !term.over; i++) {
        unsigned status;
        if (sh.one_line && shell_exec_over(&sh, &status))
            return true;
        if (!sh.job.fn && !sh.ask.fn && !sh.list && !sh.root_line && !sh.ahead.len)
            return true;
        if (sh.ask.fn == askagain_answer)       // asks again whatever it hears
            return false;
        send("\x03", 1);
        send("\x11q", 2);
        fake_now_us += 11000000;
        pass();
    }
    MUST(term.over);
    return false;
}

static void session(const uint8_t *data, size_t size) {
    for (int ops = 0; size && ops < 2000 && !term.over; ops++) {
        const uint8_t c = fuzz_byte(&data, &size);
        if (c < 0xfb) {
            char typed[64];                     // what comes in one read, as a paste does
            size_t n = 0;
            for (typed[n++] = (char)c; size && *data < 0xfb && n < sizeof(typed);)
                typed[n++] = (char)fuzz_byte(&data, &size);
            send(typed, n);
            continue;
        }
        const unsigned n = fuzz_byte(&data, &size);
        switch (c) {
        case 0xff: send(tokens[n % NTOKENS], strlen(tokens[n % NTOKENS])); break;
        case 0xfe:
            for (unsigned i = 0; i < n % 16; i++)
                pass();
            break;
        case 0xfd: fake_now_us += (uint64_t)n * n * 1000; break;
        case 0xfc: heap_fail_nth(n); break;
        default: outside(n); break;
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    size_t held[HEAP_TAGS];
    for (int i = 0; i < HEAP_TAGS; i++)
        held[i] = heap_tag_used((heap_tag_t)i);
    const unsigned how = fuzz_byte(&data, &size);
    asked = false;
    begin(how);
    if (how & 8) {                              // `ssh -t board <line>`
        const uint8_t *nl = memchr(data, '\r', size);
        const size_t n = nl ? (size_t)(nl - data) : size;
        char line[SHELL_LINE_MAX + 1];
        if (n < sizeof(line) && !memchr(data, '\0', n)) {
            memcpy(line, data, n);
            line[n] = '\0';
            sh.one_line = true;
            shell_exec(&sh, line);
            data += n + !!nl;
            size -= n + !!nl;
        }
    }
    session(data, size);
    heap_fail_nth(0);
    if (come_back() && !sh.one_line) {
        send("\x03", 1);                        // what was typed of a line, or a search
        fake_now_us += 10000000;                // what follows an answer cut short at once isn't taken
        pass();
        term.last_len = 0;
        term.last[0] = '\0';
        asked = true;
        if (!term.over)
            send("say alive\r", 10);
        for (int i = 0; i < 20 && !term.over && !strstr(term.last, "<say alive>"); i++)
            pass();
        if (!term.over && !strstr(term.last, "<say alive>")) {
            fprintf(stderr, "no prompt, but: %s\n", term.last);
            abort();
        }
    }
    shell_end(&sh);
    shell_forget(&sh);
    fake_now_us += 3600000000;                  // a target of make's that was being written is dealt with
    make_poll();
    MUST(!term.part_len && !tee_open_now && !gp.on && !bigjob_running());
    for (int i = 0; i < HEAP_TAGS; i++)
        MUST(heap_tag_used((heap_tag_t)i) == held[i]);
    return 0;
}
