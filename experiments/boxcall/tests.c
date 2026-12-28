// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// EXPERIMENT: the hostile functions, the request parser in the box, and core1_box.c's own switch.

#include "test.h"

#include <string.h>

#include "boxcall.h"
#include "core/core1_box.h"
#include "core/mpu.h"
#include "httpd/http_req.h"

#define FN __attribute__((noinline, noclone)) static uint32_t
#define A32 __attribute__((aligned(32)))
typedef uint32_t (*fn_t)(uint32_t, uint32_t, uint32_t);

static A32 uint8_t stack[2048];
static A32 uint8_t arena[4096];
static A32 uint8_t input[1024];
static A32 volatile uint32_t secret[8] = {0x5ec4e700};
volatile uint32_t ticks;
static volatile float tick_float = 1.0f;
static int failed, checks;
int quiet;

void systick_c(void) {
    ticks++;
    tick_float = tick_float * 1.0001f + 0.5f;       // an interrupt that uses floating point
    boxcall_tick(ticks * TICK_US);
}

static void check(bool ok, const char *name) {
    checks++;
    if (!ok) {
        failed++;
        say("  FAILED: %s\n", name);
    }
}

static core1_span_t span(const volatile void *p, uint32_t n) {
    return (core1_span_t){(uint32_t)(uintptr_t)p, (uint32_t)(uintptr_t)p + n};
}

static boxcall_t setup(uint32_t us) {
    boxcall_t c = {.stack = span(stack, sizeof stack), .us = us};
    core1_regions_add(&c.regions, plat_code(), CORE1_MAY_USER | CORE1_MAY_RUN);
    core1_regions_add(&c.regions, c.stack, CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&c.regions, span(arena, sizeof arena), CORE1_MAY_USER | CORE1_MAY_WRITE);
    core1_regions_add(&c.regions, span(input, sizeof input), CORE1_MAY_USER);
    return c;
}

// --- functions that behave, or not ------------------------------------------------------------------

FN f_add(uint32_t a, uint32_t b, uint32_t d) { return a + 10 * b + 100 * d; }
FN f_read(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; return *(volatile uint32_t *)a; }
FN f_write(uint32_t a, uint32_t b, uint32_t d) { (void)d; *(volatile uint32_t *)a = b; return 1; }
FN f_jump(uint32_t a, uint32_t b, uint32_t d) { return ((fn_t)a)(b, d, 0); }
FN f_loop(uint32_t a, uint32_t b, uint32_t d) { (void)a, (void)b, (void)d; for (;;) __asm volatile(""); }
FN f_deep(uint32_t a, uint32_t b, uint32_t d) {
    volatile uint32_t pad[16];
    pad[a % 16] = b;
    return f_deep(a + 1, pad[a % 16], d) + pad[0];
}
FN f_undefined(uint32_t a, uint32_t b, uint32_t d) { (void)a, (void)b, (void)d; __asm volatile("udf #7"); return 1; }
FN f_control(uint32_t a, uint32_t b, uint32_t d) {      // takes its privilege back? the masks? the limit?
    (void)b, (void)d;
    __asm volatile("msr control, %0\n isb\n cpsid i\n cpsid f\n msr psplim, %0\n msr basepri, %1\n"
                   : : "r"(0), "r"(0x10));
    uint32_t c;
    __asm volatile("mrs %0, control" : "=r"(c));
    *(volatile uint32_t *)a = c;
    return c;
}
FN f_mask_loop(uint32_t a, uint32_t b, uint32_t d) { (void)a, (void)b, (void)d; __asm volatile("cpsid i\n cpsid f"); for (;;) __asm volatile(""); }
FN f_bad_sp(uint32_t a, uint32_t b, uint32_t d) {       // then an interrupt comes
    (void)b, (void)d;
    __asm volatile("mov sp, %0\n 1: b 1b" : : "r"(a));
    return 1;
}
FN f_svc(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; register uint32_t r0 __asm("r0") = a; __asm volatile("svc #0" : "+r"(r0)); return r0; }
FN f_svc_sp(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; __asm volatile("mov sp, %0\n svc #3\n b ." : : "r"(a)); return 1; }
FN f_exc_return(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; __asm volatile("bx %0" : : "r"(a)); return 1; }
FN f_nonsecure(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; __asm volatile("bxns %0" : : "r"(a & ~1u)); return 1; }
FN f_regs(uint32_t a, uint32_t b, uint32_t d);          // what it finds in its registers
__attribute__((naked, noinline)) static uint32_t f_regs(uint32_t a, uint32_t b, uint32_t d) {
    (void)a, (void)b, (void)d;
    __asm volatile("mov r3, #20000\n"
                   "3: subs r3, #1\n bne 3b\n"     // over at least one interrupt
                   "stmia r0!, {r4-r11}\n vstmia r0, {s0-s31}\n movs r0, #1\n bx lr\n");
}
// Floating point in use, then the end it is asked for: the registers may still wait to be saved.
FN f_float(uint32_t a, uint32_t b, uint32_t d) {
    __asm volatile("vmov s0, %0\n vmov s16, %0\n vmov s31, %0" : : "r"(0x7fc0dead) : "s0", "s16", "s31");
    if (a == 1) __asm volatile("udf #1");
    if (a == 2) for (;;) __asm volatile("vadd.f32 s1, s2, s3" : : : "s1");
    if (a == 3) *(volatile uint32_t *)b = d;
    return a;
}

// Floating point in use, and a stack pointer whose basic frame fits while the room for s0-s15 lies outside:
// a late save faults in the interrupt that caused it, not in the function.
FN f_float_sp(uint32_t a, uint32_t b, uint32_t d) {
    (void)b, (void)d;
    __asm volatile("vmov s0, %0\n mov sp, %0\n 1: b 1b" : : "r"(a) : "s0");
    return 1;
}
// The GPIO coprocessor (0), a read: the SDK opens it to all code.
FN f_gpio(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; __asm volatile("mrc p0, #0, %0, c0, c8" : "=r"(a)); return a; }

typedef struct {
    const char *name;
    fn_t fn;
    uint32_t a, b, d;
    boxcall_end_t end;
    uint32_t bits;                      // of CFSR, one of them at least
    uint32_t addr;                      // what the fault must name; 0: not looked at
} case_t;

#define MEM   0xffu
#define BUS   0xff00u
#define USAGE 0xffff0000u
#define ACC   0x82u                     // DACCVIOL with its address

// Core 0's own registers over a call that was left anywhere.
static uint32_t __attribute__((noinline)) kept(const boxcall_t *c, const case_t *t, boxcall_result_t *r) {
    uint32_t before[4] = {0x3f800000, 0x40000000, 0x40400000, 0x40800000}, after[4];
    __asm volatile("vldr s16, [%0]\n vldr s17, [%0, #4]\n vldr s30, [%0, #8]\n vldr s31, [%0, #12]"
                   : : "r"(before) : "s16", "s17", "s30", "s31");
    *r = boxcall(c, t->fn, t->a, t->b, t->d);
    __asm volatile("vstr s16, [%0]\n vstr s17, [%0, #4]\n vstr s30, [%0, #8]\n vstr s31, [%0, #12]"
                   : : "r"(after) : "memory", "s16", "s17", "s30", "s31");
    return !memcmp(before, after, sizeof after);
}

static void hostile(void) {
    uint32_t sec = (uint32_t)(uintptr_t)secret, ar = (uint32_t)(uintptr_t)arena;
    uint32_t in = (uint32_t)(uintptr_t)input, st = (uint32_t)(uintptr_t)stack, code = plat_code().start;
    *(uint16_t *)(arena + 64) = 0x4770;                 // bx lr, as data
    const case_t cases[] = {
        {"a plain call", f_add, 1, 2, 3, BOXCALL_OK, 0, 0},
        {"reads its input", f_read, in, 0, 0, BOXCALL_OK, 0, 0},
        {"writes its arena", f_write, ar, 7, 0, BOXCALL_OK, 0, 0},
        {"writes its input", f_write, in, 7, 0, BOXCALL_FAULT, ACC, in},
        {"reads core 0's data", f_read, sec, 0, 0, BOXCALL_FAULT, ACC, sec},
        {"writes core 0's data", f_write, sec, 0, 0, BOXCALL_FAULT, ACC, sec},
        {"writes behind its arena", f_write, ar + sizeof arena, 0, 0, BOXCALL_FAULT, MEM, 0},
        {"writes the code", f_write, code, 0, 0, BOXCALL_FAULT, ACC, code},
        {"reads address 0x40000000", f_read, 0x40000000, 0, 0, BOXCALL_FAULT, MEM, 0x40000000},
        {"runs its data", f_jump, (ar + 64) | 1, 0, 0, BOXCALL_FAULT, 1, 0},
        {"jumps to address 0xf0000001", f_jump, 0xf0000001, 0, 0, BOXCALL_FAULT, MEM | BUS, 0},
        {"turns the MPU off", f_write, 0xe000ed94, 0, 0, BOXCALL_FAULT, BUS | MEM, 0},
        {"reads the MPU", f_read, 0xe000ed94, 0, 0, BOXCALL_FAULT, BUS | MEM, 0},
        {"calls mpu_load()", f_jump, (uint32_t)(uintptr_t)mpu_load, ar, 0, BOXCALL_FAULT, BUS | MEM, 0},
        {"sets CONTROL and the masks", f_control, ar, 0, 0, BOXCALL_OK, 0, 0},
        {"an undefined instruction", f_undefined, 0, 0, 0, BOXCALL_FAULT, 1u << 16, 0},
        {"never returns", f_loop, 0, 0, 0, BOXCALL_TIMEOUT, 0, 0},
        {"never returns, interrupts 'off'", f_mask_loop, 0, 0, 0, BOXCALL_TIMEOUT, 0, 0},
        {"overflows its stack", f_deep, 0, 1, 0, BOXCALL_FAULT, 1u << 20, 0},
        {"stack pointer in core 0's data", f_bad_sp, sec + 32, 0, 0, BOXCALL_FAULT, USAGE | MEM, 0},
        {"stack pointer at its lowest byte", f_bad_sp, st, 0, 0, BOXCALL_FAULT, 1u << 20, 0},
        {"stack pointer in the code", f_bad_sp, code + 256, 0, 0, BOXCALL_FAULT, USAGE | MEM, 0},
        {"stack pointer above everything", f_bad_sp, 0xf0000000, 0, 0, BOXCALL_FAULT, MEM | BUS, 0},
        {"a call of its own", f_svc, 77, 0, 0, BOXCALL_OK, 0, 0},
        {"ends with its stack in its arena", f_svc_sp, ar + 2048, 0, 0, ar > st ? BOXCALL_BAD : BOXCALL_FAULT, 0, 0},
        {"ends with a bad stack pointer", f_svc_sp, 0xf0000000, 0, 0, BOXCALL_FAULT, MEM | BUS, 0},
        {"branches to an EXC_RETURN", f_exc_return, 0xfffffff9, 0, 0, BOXCALL_FAULT, 0, 0},
        {"goes Non-secure", f_nonsecure, 0x100, 0, 0, BOXCALL_FAULT, 0, 0},
        {"floats, then returns", f_float, 0, 0, 0, BOXCALL_OK, 0, 0},
        {"floats, then faults", f_float, 1, 0, 0, BOXCALL_FAULT, 1u << 16, 0},
        {"floats, then never returns", f_float, 2, 0, 0, BOXCALL_TIMEOUT, 0, 0},
        {"floats, then writes core 0's data", f_float, 3, sec, 0, BOXCALL_FAULT, ACC, sec},
        {"floats, its stack half outside", f_float_sp, st + sizeof stack + 72, 0, 0, BOXCALL_FAULT, MEM, 0},
        {"reads the pins by coprocessor", f_gpio, 0, 0, 0, BOXCALL_FAULT, 1u << 19, 0},
        {"still a plain call", f_add, 3, 2, 1, BOXCALL_OK, 0, 0},
    };
    boxcall_t c = setup(2000);
    check(!c.regions.failed, "the table");
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        const case_t *t = &cases[i];
        boxcall_result_t r;
        uint32_t t0 = ticks, before = failed;
        check(kept(&c, t, &r), "core 0's floating point registers");
        check(r.end == t->end, "how it ended");
        if (r.end == BOXCALL_FAULT) {
            check(!t->bits || (r.cfsr & t->bits), "the fault's cause");
            check(!t->addr || r.addr == t->addr, "the fault's address");
        }
        if (t->end == BOXCALL_TIMEOUT)
            check(ticks - t0 >= 19 && ticks - t0 < 30, "the time limit");
        uint32_t control, ipsr;
        __asm volatile("mrs %0, control\n mrs %1, ipsr" : "=r"(control), "=r"(ipsr));
        check(!(control & 3) && !ipsr, "privileged, on the main stack, in thread mode");
        check(secret[0] == 0x5ec4e700, "core 0's data");
        uint32_t was = ticks;
        for (volatile unsigned n = 0; ticks == was && n < 10000000; n++)
            ;
        check(ticks != was, "interrupts go on");
        if (!quiet || failed != (int)before)
            say("%s %-36s end %d cfsr %08lx addr %08lx pc %08lx value %lx\n", failed == (int)before ? "ok " : "BAD",
            t->name, r.end, (unsigned long)r.cfsr, (unsigned long)r.addr, (unsigned long)r.pc, (unsigned long)r.value);
    }
    boxcall_result_t r = boxcall(&c, f_control, ar, 0, 0);
    check(r.end == BOXCALL_OK && (r.value & 1), "it stays without privilege");

    memset(arena, 0xff, 160);
    __asm volatile("vmov s5, %0\n vmov s20, %0" : : "r"(0x5ec4e755) : "s5", "s20");
    uint32_t t0 = ticks;
    r = boxcall(&c, f_regs, ar, 0, 0);
    if (!quiet)
        say("registers looked at after %lu interrupts\n", (unsigned long)(ticks - t0));
    bool zero = r.end == BOXCALL_OK;
    for (unsigned i = 0; i < 160; i++)
        zero &= !arena[i];
    for (unsigned i = 0; !zero && i < 40; i++)
        if (((uint32_t *)arena)[i])
            say("  register %s%u: %08lx\n", i < 8 ? "r" : "s", i < 8 ? i + 4 : i - 8, (unsigned long)((uint32_t *)arena)[i]);
    check(zero, "nothing of core 0's in the registers");
}

// --- the request parser -------------------------------------------------------------------------------

FN f_parse(uint32_t req, uint32_t data, uint32_t n) {
    return http_req_feed((http_req_t *)req, (const uint8_t *)data, n);
}

// What core 0 has to know before it uses the answer: a text that starts and ends in the buffer.
static bool text_inside(const http_req_t *r, const char *s) {
    uintptr_t p = (uintptr_t)s, lo = (uintptr_t)r->buf, hi = lo + sizeof r->buf;
    return p >= lo && p < hi && memchr(s, 0, hi - p);
}

static bool answer_ok(const http_req_t *r) {
    const uint8_t *b = (const uint8_t *)r;      // a bool may hold anything: read the byte
    if (b[offsetof(http_req_t, head)] > 1 || b[offsetof(http_req_t, gzip)] > 1)
        return false;
    if (r->state == HTTP_REQ_DONE)
        return text_inside(r, r->target) && (!*(const uint8_t *)&r->host[0] || text_inside(r, r->host));
    return r->state == HTTP_REQ_MORE || (r->state == HTTP_REQ_REFUSED && r->status >= 400 && r->status < 600);
}

static uint32_t rnd = 1;
static uint32_t next(void) { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; }

static void parser(void) {
    static const char *const seeds[] = {
        "GET / HTTP/1.1\r\nHost: sos\r\n\r\n",
        "HEAD /a/b.html?x=1 HTTP/1.1\r\nHost: sos.local:80\r\nAccept-Encoding: gzip, br;q=0.5\r\nX: y\r\n\r\n",
        "GET /old HTTP/1.0\r\n\r\n",
        "POST /form HTTP/1.1\r\nHost: sos\r\nContent-Length: 3\r\n\r\nabc",
        "\r\n\r\nGET http://sos/x HTTP/1.1\r\nHost: sos\r\nAccept-Encoding: *;q=0\r\n\r\n",
    };
    static http_req_t direct;
    _Static_assert(sizeof(http_req_t) <= sizeof arena, "fits");
    http_req_t *req = (http_req_t *)arena;
    boxcall_t c = setup(5000);
    unsigned same = 0, done = 0, refused = 0, all = 0;
    for (unsigned i = 0; i < 3000; i++) {
        const char *s = seeds[i % 5];
        uint32_t n = (uint32_t)strlen(s);
        memcpy(input, s, n);
        for (unsigned m = i < 5 ? 0 : next() % 4; m; m--)
            input[next() % n] = (uint8_t)next();
        http_req_init(req);
        http_req_init(&direct);
        uint32_t piece = 1 + next() % n;
        bool ok = true;
        for (uint32_t at = 0; at < n && ok; at += piece) {
            uint32_t k = n - at < piece ? n - at : piece;
            uint32_t used = http_req_feed(&direct, input + at, k);
            boxcall_result_t r = boxcall(&c, f_parse, (uint32_t)(uintptr_t)req, (uint32_t)(uintptr_t)(input + at), k);
            ok = r.end == BOXCALL_OK && r.value == used && r.value <= k;
        }
        ok = ok && answer_ok(req) && req->state == direct.state && req->status == direct.status &&
             req->len == direct.len && !memcmp(req->buf, direct.buf, sizeof direct.buf) &&
             (req->state != HTTP_REQ_DONE || !strcmp(req->target, direct.target));
        all++, same += ok;
        done += direct.state == HTTP_REQ_DONE, refused += direct.state == HTTP_REQ_REFUSED;
    }
    check(same == all, "the parser answers the same in the box");
    if (!quiet)
        say("parser: %u of %u requests the same (%u taken, %u refused)\n", same, all, done, refused);
    // An answer made to mislead
    http_req_init(req);
    req->state = HTTP_REQ_DONE;
    req->target = (const char *)(uintptr_t)secret;
    req->host = req->buf;
    check(!answer_ok(req), "a target outside the buffer is refused");
    memset(req->buf, 'a', sizeof req->buf);
    req->target = req->buf + 5;
    check(!answer_ok(req), "a target without an end is refused");
}

// How much of the stack the parser takes.
static void depth(void) {
    boxcall_t c = setup(5000);
    memset(stack, 0xa5, sizeof stack);
    http_req_t *req = (http_req_t *)arena;
    http_req_init(req);
    static const char s[] = "GET /a HTTP/1.1\r\nHost: sos\r\nAccept-Encoding: br, gzip;q=0.8\r\n\r\n";
    memcpy(input, s, sizeof s);
    boxcall(&c, f_parse, (uint32_t)(uintptr_t)req, (uint32_t)(uintptr_t)input, sizeof s - 1);
    unsigned i = 0;
    while (i < sizeof stack && stack[i] == 0xa5)
        i++;
    if (!quiet)
        say("stack: the parser and what interrupted it took %u bytes\n", (unsigned)sizeof stack - i);
}

// --- core1_box.c as it is ---------------------------------------------------------------------------

#ifdef CORE1_BOX_TOO
__attribute__((naked)) static void program(void) {      // two calls, with registers and floats of its own
    __asm volatile(
        "mov r4, #44\n mov r11, #111\n vmov s16, r4\n vmov s1, r11\n"
        "movs r0, #5\n mov r12, #9\n svc #0\n"
        "cmp r4, #44\n bne 1f\n cmp r11, #111\n bne 1f\n"
        "vmov r1, s16\n cmp r1, #44\n bne 1f\n vmov r1, s1\n cmp r1, #111\n bne 1f\n"
        "adds r0, r0, #1\n mov r12, #30\n svc #0\n b .\n"
        "1: movs r0, #0\n mov r12, #30\n svc #0\n b .\n");
}

static void core1_box(void) {
    static box_regs_t regs;
    boxcall_t c = setup(0);
    memset(&regs, 0, sizeof regs);
    uint32_t *f = (uint32_t *)(c.stack.end - 32);
    memset(f, 0, 32);
    f[6] = (uint32_t)(uintptr_t)program & ~1u;
    f[7] = 1u << 24;
    regs.psp = (uint32_t)(uintptr_t)f;
    regs.psplim = c.stack.start;
    regs.exc_return = BOX_EXC_BASIC;
    mpu_load(&c.regions);
    // It changes these for its whole core. A boxed call must stand on what SOS leaves on core 0.
    volatile uint32_t *fpccr = (volatile uint32_t *)0xe000ef34u, *cpacr = (volatile uint32_t *)0xe000ed88u;
    uint32_t was_fpccr = *fpccr, was_cpacr = *cpacr;
    box_switch_init(false);
    box_go(&regs);
    uint32_t size = box_frame(c.stack, regs.psp, regs.exc_return);
    check(size == BOX_FRAME_FP, "its first call: a frame with floating point registers");
    uint32_t *g = (uint32_t *)(uintptr_t)regs.psp;
    check(size && g[0] == 5 && g[4] == 9, "its first call's words");
    if (size) {
        g[0] = 41;                      // the answer
        box_go(&regs);
        g = (uint32_t *)(uintptr_t)regs.psp;
        check(box_frame(c.stack, regs.psp, regs.exc_return) && g[0] == 42 && g[4] == 30,
              "its second call: it had the answer and its own registers");
    }
    *(volatile uint32_t *)0xe000ed94 = 0;               // its table would refuse core 0's write to `input` later
    __asm volatile("vmov s0, s0\n dsb\n isb");
    *fpccr = (was_fpccr | 3u << 30) & ~1u;      // late saves on, as from reset
    *cpacr = was_cpacr;
    __asm volatile("dsb\n isb");
    say("core1_box.c: two calls of a program done\n");
}
#endif

int tests(void) {
    failed = checks = 0;
#ifdef CORE1_BOX_TOO
    core1_box();
#endif
    boxcall_init();
    hostile();
    parser();
    depth();
    if (!quiet || failed)
        say("%d checks, %d failed\n", checks, failed);
    return failed;
}

#ifdef ON_BOARD
#define CYCLES (*(volatile uint32_t *)0xe0001004u)
FN f_nothing(uint32_t a, uint32_t b, uint32_t d) { (void)b, (void)d; return a; }

static void row(const char *name, uint32_t (*one)(void)) {
    uint32_t least = ~0u, most = 0, sum = 0;
    for (int i = 0; i < 1000; i++) {
        uint32_t n = one();
        least = n < least ? n : least, most = n > most ? n : most, sum += n;
    }
    say("%-34s cycles: least %lu, average %lu, most %lu\n", name, (unsigned long)least,
        (unsigned long)(sum / 1000), (unsigned long)most);
}
static boxcall_t tc;
static const char request[] =
    "GET /photos/index.html HTTP/1.1\r\nHost: sos.local\r\nUser-Agent: Mozilla/5.0 (X11; Linux x86_64)\r\n"
    "Accept: text/html,application/xhtml+xml\r\nAccept-Language: en\r\nAccept-Encoding: gzip, deflate\r\n"
    "Connection: keep-alive\r\n\r\n";
#define REQ ((http_req_t *)arena)
static uint32_t t_empty(void) { uint32_t t = CYCLES; boxcall(&tc, f_nothing, 1, 2, 3); return CYCLES - t; }
static uint32_t t_direct(void) {
    http_req_init(REQ);
    uint32_t t = CYCLES;
    http_req_feed(REQ, input, sizeof request - 1);
    return CYCLES - t;
}
static uint32_t t_boxed(void) {
    http_req_init(REQ);
    uint32_t t = CYCLES;
    boxcall(&tc, f_parse, (uint32_t)(uintptr_t)arena, (uint32_t)(uintptr_t)input, sizeof request - 1);
    return CYCLES - t;
}
static uint32_t t_mpu(void) { uint32_t t = CYCLES; mpu_load(&tc.regions); t = CYCLES - t; *(volatile uint32_t *)0xe000ed94 = 0; return t; }
static uint32_t t_check(void) { uint32_t t = CYCLES; volatile bool ok = answer_ok(REQ); (void)ok; return CYCLES - t; }
void times(void) {
    *(volatile uint32_t *)0xe000edfc |= 1u << 24;
    *(volatile uint32_t *)0xe0001000 |= 1;
    tc = setup(5000);
    memcpy(input, request, sizeof request);
    row("an empty boxed call", t_empty);
    row("  the MPU table in it", t_mpu);
    row("the parser, direct", t_direct);
    row("the parser, boxed", t_boxed);
    row("the check of its answer", t_check);
}
#endif
