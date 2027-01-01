#!/usr/bin/env bash
# The switch into a program and out of it, and the fault handler, on QEMU's Cortex-M33 (README.md).
#   run.sh            the tests
#   run.sh repairs    with one repair of program-end.md §4 taken out at a time: each must make them fail
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../.. && pwd)
sdk=${PICO_SDK_PATH:-$HOME/sos-deps/pico-sdk}
out=${OUT:-$(mktemp -d)}
[ -n "${OUT:-}" ] || trap 'rm -rf "$out"' EXIT

# The examples and the programs that try to get out, as files, and the list of them: by GCC always, and by our compiler
# when SOS_TCC says where it is (sdk/README.md). SOS_TCC_TWO: one that makes files in two parts (-mfdpic). The two lie
# far apart here (LOAD_APART), as nothing else would show an address taken from the wrong one. One such file is always there.
make_programs() {      # <what the names of all it makes begin with>
    local dir=$1.programs c level f name
    mkdir -p "$dir"
    for c in "$root"/sdk/examples/{hello,tables,pointers,doubles,args}.c \
             "$root"/sdk/tests/hostile/{own_stack,own_stack_low,bad_calls,bad_spans,bad_shared,false_use,stack_in_code,dirty,forged_return,deep_stack,read_sram,write_flash,write_code,write_constant,run_data,loop,flood,record_calls,record_read,record_write,record_read_low,record_write_low,gap_read,gap_write_low,gap_calls}.c; do
        name=$(basename "$c" .c)
        for level in -O0 -O2; do
            [ "$name$level" != dirty-O0 ] || continue       # over a minute here
            "$root/sdk/tools/gcc.sh" "$level" "$c" -o "$dir/$name.gcc$level"
            [ "$name$level" != tables-O2 ] || ! command -v ld.lld > /dev/null ||     # LLVM's linker: more parts, in another order
                "$root/sdk/tools/gcc.sh" "$level" -fuse-ld=lld "$c" -o "$dir/$name.lld$level"
            [ -z "${SOS_TCC:-}" ] || "$root/sdk/tools/cc.sh" "$SOS_TCC" "$level" "$c" -o "$dir/$name.tcc$level"
            [ -z "${SOS_TCC_TWO:-}" ] || "$root/sdk/tools/cc.sh" "$SOS_TCC_TWO" "$level" "$c" -o "$dir/$name.two$level"
        done
    done
    cp "$root/tests/data/native/tables-two.elf" "$dir/tables.kept"
    for name in use lib_write_code lib_write_constant lib_run_data lib_calls; do    # with shared libraries
        cp "$root/tests/data/native/libs/$name" "$dir/$name.libs"
    done
    {
        echo '.section .rodata.programs,"a"'
        for f in "$dir"/*; do
            printf '.balign 4\n0: .incbin "%s"\n1:\n2: .asciz "%s"\n.pushsection .rodata.list,"a"\n.word 2b, 0b, 1b\n.popsection\n' "$f" "$(basename "$f")"
        done
        for f in two one; do
            printf '.balign 4\n.global lib_%s\nlib_%s: .incbin "%s"\n.global lib_%s_end\nlib_%s_end:\n' $f $f "$root/tests/data/native/libs/lib$f.so.1" $f $f
        done
        echo '.section .rodata.list,"a"'
        echo '.balign 4'
        echo '.global programs_end'
        echo 'programs_end:'
    } > "$1.body"
    printf '.section .rodata.list,"a"\n.balign 4\n.global programs\nprograms:\n' | cat - "$1.body" > "$1.S"
}

build_and_run() {       # <the sources' directory> <name> <program_end, script_end, script_beside, two_programs, several_programs, one_that_stays, slots, programs or nmi0 to nmi5>
    local src=$root/src elf=$out/$2.elf more=() file=$3 native=$root/src/native
    [ ! -f "$1/run_core1.c" ] || native=$1      # without()'s
    if [ "$3" = script_end ] || [ "$3" = script_beside ]; then
        file=script_end
        more=("$1/core1_user.c" ../stub_core1_clear.c "$src/core/core1_user_plan.c" "$src/core/core1_box_frame.c" "$1/core1_turns.c" -DCORE1_USER_TICK_US=60u -DCORE1_USER_STOP_US=40u
              "-Wl,--wrap=box_doubles_out,--wrap=box_doubles_in")
        [ "$3" = script_end ] || more+=(-DBESIDE=1 -DCORE1_TURN_US=300u)
    elif [ "$3" = several_scripts ]; then
        more=("$1/core1_user.c" ../stub_core1_clear.c "$src/core/core1_user_plan.c" "$src/core/core1_box_frame.c" "$1/core1_turns.c"
              "-Wl,--wrap=box_doubles_out,--wrap=box_doubles_in" -DCORE1_TURN_US=150u)
    elif [ "$3" = two_programs ]; then
        more=("$1/core1_turns.c" "-Wl,--wrap=box_doubles,--wrap=box_doubles_out,--wrap=box_doubles_in,--wrap=fault_contain")
    elif [ "$3" = several_programs ]; then
        more=("$1/core1_turns.c" -DSEVERAL "-Wl,--wrap=box_doubles,--wrap=box_doubles_out,--wrap=box_doubles_in,--wrap=fault_contain")
        file=two_programs
    elif [ "$3" = one_that_stays ]; then
        more=("$1/core1_turns.c" -DSEVERAL -DSTAYS "-Wl,--wrap=box_doubles,--wrap=box_doubles_out,--wrap=box_doubles_in,--wrap=fault_contain")
        file=two_programs
    elif [ "$3" = slots ]; then
        more=("$1/core1_turns.c" -DSEVERAL -DSLOTS "-Wl,--wrap=box_doubles,--wrap=box_doubles_out,--wrap=box_doubles_in,--wrap=fault_contain")
        file=two_programs
    elif [[ "$3" = nmi? ]]; then
        more=("-DCASE=${3#nmi}")
        file=nmi
    elif [ "$3" = programs ]; then
        make_programs "${elf%.elf}"
        more=("${elf%.elf}.S" "$native"/{run_core1,box_check,load_fix,link_fix}.c "$src"/native/{run_call,load,load_elf}.c ../stub_core1_clear.c "$src/core/core1_box_sau.c" "$src/core/core1_box_frame.c" -DPICO_ON_DEVICE=1 -DLOAD_APART=36864u -DSOS_SHARED_LIBS=1)
    fi
    arm-none-eabi-gcc -std=gnu11 -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -mcmse -O2 -g \
        -Wall -Wextra -Werror -ffunction-sections -DPICO_RP2350=1 -DSOS_BOARD_PLUS2=1 -DSOS_BUILD_EPOCH=0 -DSOS_BOX_TEST -DSOS_HAVE_LUA=1 -DSOS_HAVE_PYTHON=1 -DSOS_HAVE_PROGRAMS_ONLY=0 \
        -Istub -I. "-I$src" "-I$sdk/src/rp2350/hardware_structs/include" "-I$sdk/src/rp2350/hardware_regs/include" \
        "-I$sdk/src/rp2_common/hardware_base/include" "-I$sdk/src/common/pico_base_headers/include" \
        -nostartfiles --specs=nano.specs --specs=nosys.specs -Wl,--gc-sections -Wl,-T,link.ld \
        machine.c "test_$file.c" "${more[@]}" "$1/core1_box.c" "$1/fault.c" "$src/core/fault_rule.c" \
        "$src/core/core1_regions.c" "$src/core/mpu.c" -o "$elf"
    # One instruction, one tick: every one of them can be interrupted, and each run is the same.
    timeout "${limit:-600}" qemu-system-arm -M mps3-an524 -display none -monitor none -serial none -icount shift=5 \
        -semihosting-config enable=on,target=native -kernel "$elf"
}

# The C library's float conversions on the Pico 2 W's state for them, with each of their allocations failing in turn.
fp_heap() {             # <the directory of lua_fp_heap.c>
    local src=$root/src elf=$out/fp_heap.elf
    arm-none-eabi-gcc -std=gnu11 -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -O2 -g -Wall -Wextra -Werror \
        -ffunction-sections -Istub -I. "-I$src" "-I$sdk/src/rp2350/hardware_structs/include" \
        "-I$sdk/src/rp2350/hardware_regs/include" "-I$sdk/src/rp2_common/hardware_base/include" \
        "-I$sdk/src/common/pico_base_headers/include" -DPICO_RP2350=1 -nostartfiles --specs=nosys.specs \
        -Wl,--gc-sections -Wl,-T,link.ld -Wl,--defsym=__exidx_start=0,--defsym=__exidx_end=0 \
        "-Wl,--wrap=_malloc_r,--wrap=_calloc_r,--wrap=_realloc_r,--wrap=_free_r" \
        machine.c test_fp_heap.c "$1/lua_fp_heap.c" "$src/lua/lua_fp_pool.c" -o "$elf" > "$elf.err" 2>&1 || { cat "$elf.err"; return 1; }
    timeout "${limit:-240}" qemu-system-arm -M mps3-an524 -display none -monitor none -serial none \
        -semihosting-config enable=on,target=native -kernel "$elf"
}

without() {             # <name> then, once or more: <file> <this> <what to put in its place>
    local dir=$out/$1
    mkdir -p "$dir"
    cp "$root"/src/core/{core1_box,fault,core1_user,core1_turns}.c "$root"/src/native/{run_core1,box_check,load_fix,link_fix}.c "$dir/"
    python3 - "$dir" "${@:2}" <<'PY'
import sys
dir, *rest = sys.argv[1:]
for name, old, new in zip(*[iter(rest)] * 3):
    path = f"{dir}/{name}"
    text = open(path).read()
    if text.count(old) != 1:
        sys.exit(f"{old!r}: {text.count(old)} times in {path}")
    open(path, "w").write(text.replace(old, new))
PY
    local status=0
    build_and_run "$dir" "$1" "$test" > "$dir/log" 2>&1 || status=$?
    if [ $status = 0 ]; then
        echo "NOT NOTICED: $1"
        return 1
    fi
    if ! grep -qE 'FAILED|qemu: fatal' "$dir/log" && [ $status != 124 ]; then      # timeout's
        echo "DIDN'T BUILD OR RUN: $1"; head -5 "$dir/log"
        return 1
    fi
    local how
    how=$(grep -m1 -E 'FAILED|qemu: fatal' "$dir/log" | cut -c1-90 || true)
    echo "noticed: $1 (${how:-it hung})"
}

jobs=()
case "${1:-}" in
'')
    bad=0
    for t in program_end script_end script_beside several_scripts two_programs several_programs one_that_stays slots programs nmi0 nmi1 nmi2 nmi3 nmi4 nmi5; do
        build_and_run "$root/src/core" $t $t > "$out/$t.log" 2>&1 & jobs+=($!)
    done
    fp_heap "$root/src/lua" > "$out/fp_heap.log" 2>&1 & jobs+=($!)
    for j in "${jobs[@]}"; do wait "$j" || bad=1; done
    [ $bad = 0 ] || echo "NOT ALL OF THEM PASSED OR BUILT:"
    cat "$out"/{program_end,script_end,script_beside,several_scripts,two_programs,several_programs,one_that_stays,slots,programs,fp_heap,nmi0,nmi1,nmi2,nmi3,nmi4,nmi5}.log
    exit $bad
    ;;
repairs)
    chosen=${2:-.}              # repairs <a pattern>: only the names that fit it
    limit=300
    # As many at a time as there are cores: one that only came too late would count as noticed.
    room() { while [ "$(jobs -rp | wc -l)" -ge "$(nproc)" ]; do wait -n || true; done; }
    w() { [[ $1 =~ $chosen ]] || return 0; room; without "$@" & jobs+=($!); }
    # First each image as it is, so that what follows says something.
    for t in program_end script_end script_beside several_scripts two_programs several_programs one_that_stays slots; do
        room
        build_and_run "$root/src/core" "whole-$t" $t > "$out/whole-$t.log" 2>&1 || { echo "FAILS AS IT IS: $t"; exit 1; } & jobs+=($!)
    done
    test=program_end
    # shellcheck disable=SC2016
    {
    # Two things see to this one, and each is enough.
    w the-waiting-call fault.c 'm33_hw->shcsr &= ~M33_SHCSR_SVCALLPENDED_BITS;' '' core1_box.c $'"beq 8f\\n"' ''
    w the-causes fault.c 'm33_hw->cfsr = cfsr;' '(void)cfsr;'
    w the-security-faults-status fault.c 'SFSR = SFSR;' ''
    w the-interrupts-floats core1_box.c ' | M33_FPCCR_CLRONRET_BITS' ''
    w the-hard-fault-status fault.c 'm33_hw->hfsr = m33_hw->hfsr;' ''
    w the-main-stack fault.c '"msr msp, r2\n"' ''
    w the-main-stacks-limit fault.c '"msr msplim, r3\n"' ''
    w the-privilege core1_box.c $'"bic r1, r1, #1\\n"\n        "msr control, r1\\n"\n        "isb\\n"\n        "ldr lr, [r2, #44]\\n"' '"ldr lr, [r2, #44]\n"'
    w the-answer core1_box.c $'"mrs r1, msp\\n"\n        "str r0, [r1]\\n"\n        "msr psplim, r3\\n"' '"msr psplim, r3\n"'
    w the-count core1_box.c 'rings = rings + 1;' ''
    w the-look-on-the-way-in core1_box.c $'"bne 7f\\n"' ''
    w the-ring-taken-back core1_box.c $'uint32_t exc_return) {\n    multicore_doorbell_clear_current_core((uint)bell);' 'uint32_t exc_return) {'
    test=script_end
    w a-services-calls core1_user.c 'if (u->serves && what != CALL_WAKE && what != CALL_ROOM)' 'if (0)'
    w a-services-end core1_user.c 'u->serves ? CORE1_USER_LEFT : CORE1_USER_FINE' 'CORE1_USER_FINE'
    w the-count-of-wakes core1_user.c 'u->stats.wakes++;' ''
    w the-mark-at-a-prompt core1_user.c $'while (!p->mark) {\n        bool leave' $'for (;;) {\n        bool leave'
    w the-mark-in-a-wait core1_user.c 'while (!p->mark && (*at' 'while ((*at'
    w the-mark-in-a-sleep core1_user.c 'while (!p->mark && !p->stop && time' 'while (!p->stop && time'
    w the-answer-waited-for core1_user.c 'wait_for(p, u->answered(u->mem), n, false);' '(void)n;'
    w the-room-waited-for core1_user.c 'wait_for(p, u->taken(u->mem), frame[0], true);' ''
    w a-look-is-no-call core1_user.c $'return CORE1_USER_CUT;\n            tick_look(p, u);\n            continue;' $'return CORE1_USER_CUT;\n            tick_look(p, u);\n            break;'
    w a-look-when-its-time-is-over core1_user.c $'            tick_look(p, u);\n            continue;' '            continue;'
    w a-stop-ends-a-sleep core1_user.c 'while (!p->mark && !p->stop && time' 'while (!p->mark && time'
    w a-stop-ends-the-wait-for-room core1_user.c ' && !(room && p->stop)' ''
    w a-stop-makes-a-tick core1_user.c 'if (now < p->look_at && stop == p->stop_seen)' 'if (now < p->look_at)'
    w the-ticks-frame core1_user.c 'memcpy((void *)(uintptr_t)u->psp, u->was, sizeof u->was);' ''
    w one-tick-at-a-time core1_user.c $'if (!u->busy)\n        tick_enter(u);' 'tick_enter(u);'
    w the-arena-cleared core1_user.c 'core1_clear(mem->arena + at, n < CLEAR_STEP ? n : CLEAR_STEP);' '(void)n;'
    test=several_scripts
    w each-ones-arena-cleared core1_user.c 'core1_clear(mem->arena + at, n < CLEAR_STEP ? n : CLEAR_STEP);' '(void)n;'
    w only-its-own-arena-cleared core1_user.c 'core1_clear(mem->arena + at, n < CLEAR_STEP ? n : CLEAR_STEP);' 'core1_clear(mem->arena + at - 32, n + 32);'
    w the-variables-kept core1_turns.c $'    if (was)\n        copy(was->kept, (const uint32_t *)(uintptr_t)was->vars.start, was->vars.end - was->vars.start);\n' '    (void)was;'
    w the-span-of-the-one-before core1_turns.c 'was->vars.start, was->vars.end - was->vars.start' 'p->vars.start, p->vars.end - p->vars.start'
    w the-span-of-the-one-that-comes core1_turns.c 'copy((uint32_t *)(uintptr_t)p->vars.start,' 'copy((uint32_t *)(uintptr_t)(was ? was : p)->vars.start,'
    w the-length-of-the-one-before core1_turns.c 'was->vars.end - was->vars.start' 'p->vars.end - p->vars.start'
    w the-length-of-the-one-that-comes core1_turns.c 'p->kept, p->vars.end - p->vars.start' 'p->kept, (was ? was : p)->vars.end - (was ? was : p)->vars.start'
    w the-variables-of-each core1_turns.c 'copy((uint32_t *)(uintptr_t)p->vars.start, p->kept, p->vars.end - p->vars.start);' ''
    w the-variables-of-one-that-is-over core1_turns.c $'    if (loaded == p)\n        loaded = NULL;\n' ''
    w the-coprocessor-kept core1_turns.c 'box_doubles_out(was->doubles_kept);' '(void)was;'
    w the-coprocessor-of-each core1_turns.c 'box_doubles_in(p->doubles_kept);' ''
    w the-coprocessor-of-one-that-is-over core1_turns.c $'    if (computes == p)\n        computes = NULL;\n' ''
    w the-coprocessor-without-variables core1_turns.c 'if (!p->doubles || computes == p)' 'if (!p->kept || computes == p)'
    test=two_programs
    w the-other-half core1_box.c $'"stmia r0, {r4-r11}\\n"\n        "mrs r1, psp\\n"\n        "str r1, [r0, #32]\\n"\n        "str lr, [r0, #36]\\n"\n        "add r1, r0, #48\\n"\n        "vstmia r1, {s16-s31}\\n"\n        "msr psplim' $'"mrs r1, psp\\n"\n        "str r1, [r0, #32]\\n"\n        "str lr, [r0, #36]\\n"\n        "add r1, r0, #48\\n"\n        "vstmia r1, {s16-s31}\\n"\n        "msr psplim'
    w the-table-of-each core1_turns.c 'if (ready != p) {' 'if (!ready) {'
    w the-count-before-the-look core1_turns.c $'uint32_t rings = box_rings();   // before the looks at what they are for\n' '' core1_turns.c 'box_go(regs, rings)' 'box_go(regs, box_rings())'
    test=several_programs
    w a-turn-after-a-time core1_turns.c 'return turn_from + (more > CORE1_LEAST_US ? more : CORE1_LEAST_US);' 'return UINT64_MAX - !more;'
    w the-least-first core1_turns.c 'p->had < works->had' '0'
    w the-longest-wait-first core1_turns.c 'p->left_at < woke->left_at' '0'
    test=one_that_stays
    w a-stop-is-news core1_turns.c $'if (p->mark)\n            return p;' $'if (p->mark || (p->idle && p->stop))\n            return p;'
    w a-stop-its-own-code-sees core1_turns.c ' || (p->stays && p->stop && !p->stop_seen)' ''
    w its-own-look core1_turns.c $'if (p->look_at < at)\n        at = p->look_at;' '(void)p;'
    w an-alarm-in-a-long-wait core1_turns.c ' || (alarm == FOR_TURN && time_us_64() >= turn_ends)' ''
    w the-doubles-of-the-place core1_turns.c 'box_doubles(p->doubles);' ''
    test=two_programs
    w a-moment-between-two core1_turns.c '!(works && turn && turn->idle)' '1'
    w the-turns-end core1_turns.c 'core1_tick_at(at, box_ring_own);' ''
    w news-for-one-that-waits core1_turns.c 'q->news ? 0 : q->until' 'q->until'
    w a-sleep-that-is-over core1_turns.c 'q->news ? 0 : q->until' 'q->news ? 0 : UINT64_MAX'
    w the-most-it-owes core1_turns.c 'p->had = q->had - 2 * CORE1_TURN_US;' '(void)0;'
    w a-moment-for-the-other core1_turns.c 'return at > turn_from + CORE1_LEAST_US ? at : turn_from + CORE1_LEAST_US;' 'return at;'
    w a-stop-for-one-that-computes core1_turns.c '|| q->mark)' '|| q->mark || q->stop)'
    w an-alarm-that-is-over core1_turns.c 'turn_ends > now && turn_ends <= at' 'turn_ends <= at'
    w the-floats-of-the-place core1_turns.c $'"vpush {s16-s31}\\n"' $'"sub sp, #64\\n"'
    w the-turn-that-goes-on core1_turns.c 'return on ? used + (time_us_64() - since) : used;' 'return on && !since ? 0 : used;'
    w the-turns-that-are-over core1_turns.c 'p->used += us;' ''
    w a-turn-counted-once core1_turns.c $'    counts = NULL;\n    __dmb();\n    changes++;' $'    __dmb();\n    changes++;'
    w the-time-before-the-start core1_turns.c 'if (p->state == CORE1_START)        //' 'if (0) //'
    w the-time-from-nothing core1_turns.c $'p->used = 0;\n' ''
    w the-table-taken-back core1_turns.c $'core1_mpu_own();\n        ready = NULL;' ''
    w a-table-that-changes core1_turns.c $'if (ready == p)                     // else it is loaded with the next turn\n        core1_mpu_box(&p->table);' '(void)p;'
    w the-limit-lifted core1_turns.c $'"msr msplim, r0\\n"' ''
    test=programs
    w the-routines-region box_check.c 'core1_regions_add(t, routine, CORE1_MAY_USER | CORE1_MAY_RUN);' '(void)routine;'
    w the-routines-region-taken-back run_core1.c 'box_regions(&p->table, &l->mem, (core1_span_t){0})' 'box_regions(&p->table, &l->mem, native_fix_at())'
    w the-mpu-told-of-the-code run_core1.c $'native_fix_at()))\n        return NATIVE_BAD_CHIP;         // never: the loader laid it out for this\n    core1_place_table(p);' $'native_fix_at()))\n        return NATIVE_BAD_CHIP;'
    w the-mpu-told-of-it run_core1.c $'one had one more\n    core1_place_table(p);' ''
    w the-code-not-for-writing box_check.c 'm->code, CORE1_MAY_USER | CORE1_MAY_RUN' 'm->code, CORE1_MAY_USER | CORE1_MAY_WRITE'
    w no-answer-into-the-code box_check.c 'return !write && there;' 'return (write || !write) && there;'
    w the-routines-answer run_core1.c $'if (bad)\n        return bad == 2' $'if (0)\n        return bad == 2'
    w the-answer-about-libraries run_core1.c 'if (bad == LINK_MISSING)' 'if (0)' run_core1.c $'if (bad)\n        return bad == LINK' $'if (0)\n        return bad == LINK'
    w the-heap-it-reports run_core1.c 'l->heap = heap;' ''
    w the-routines-r9 run_core1.c 'uint32_t r9 = f->r9;' 'uint32_t r9 = 0;'
    w a-librarys-code-not-for-writing box_check.c 'm->lib[i], CORE1_MAY_USER | CORE1_MAY_RUN' 'm->lib[i], CORE1_MAY_USER | CORE1_MAY_WRITE'
    w a-librarys-region box_check.c 'core1_regions_add(t, m->lib[i], CORE1_MAY_USER | CORE1_MAY_RUN);' '(void)i;'
    w a-missing-functions-name run_core1.c 'name + n, 1, false)' 'name + n, 1, true)'
    w a-librarys-data link_fix.c 'written ? of->elf.data_base : of->elf.base' 'of->elf.base'
    w no-23-in-two-parts load_fix.c 'e.two ? R_ARM_WITH_CODE : R_ARM_RELATIVE' 'e.two && again(kind) != R_ARM_RELATIVE ? R_ARM_WITH_CODE : R_ARM_RELATIVE'
    w the-datas-base load_fix.c 'to->v += e.data_base;' 'to->v += e.base;'
    [ -z "${SOS_TCC_TWO:-}" ] || w a-descriptors-r9 load_fix.c 'to[1].v = f->r9;' ''
    test=slots
    w the-end-on-the-loops-stack core1_turns.c $'static void __attribute__((noreturn)) first(void) {' $'static void ended(core1_place_t *p);\nstatic void __attribute__((noreturn)) first(void) {' core1_turns.c '    p->over = true;' '    ended(p);'
    w the-slot-last core1_turns.c $'    p->state = CORE1_DONE;\n' '' core1_turns.c $'    core1_wake();\n}' $'    p->state = CORE1_DONE;\n    core1_wake();\n}'
    w the-time-before-the-end core1_turns.c $'    turn_is_over(p);\n    if (p->over)\n        ended(p);' $'    if (p->over)\n        ended(p);\n    turn_is_over(p);'
    w the-last-turn-forgotten core1_turns.c $'    turn = NULL;\n    __dmb();' '    __dmb();'
    w the-fault-handlers-bounds core1_turns.c 'fault_contain(NULL, 0, false, false, false);' ''
    w the-bounds-of-the-one-that-goes-on core1_turns.c $'        fault_contain(NULL, 0, false, false, false);    // else they are another\'s, which goes on with them\n    }\n' $'    }\n    fault_contain(NULL, 0, false, false, false);\n'
    w the-table-before-the-memory core1_turns.c $'    if (ready == p) {                   // its table goes' $'    if (0) {                   // its table goes'
    w the-wake-after-the-end core1_turns.c $'    core1_wake();\n}' '}'
    }
    bad=0
    for j in "${jobs[@]}"; do wait "$j" || bad=1; done
    exit $bad
    ;;
*)
    echo "usage: run.sh [repairs]" >&2
    exit 2
    ;;
esac
