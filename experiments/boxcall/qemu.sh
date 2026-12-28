#!/usr/bin/env bash
# EXPERIMENT: the boxed call and core1_box.c on QEMU's mps3-an524. SOS's sources as they are.
set -euo pipefail
cd "$(dirname "$0")"
src=../../src sdk=${PICO_SDK:-$HOME/sos-deps/pico-sdk}
elf=${ELF:-out/qemu.elf}
mkdir -p out/stub/hardware out/stub/pico
# The SDK's register headers are the core's own; what needs the chip gets a stub.
cat > out/stub/hardware/exception.h <<'H'
#pragma once
typedef void (*exception_handler_t)(void);
#define SVCALL_EXCEPTION (-5)
void exception_set_exclusive_handler(int num, exception_handler_t h);
exception_handler_t exception_get_vtable_handler(int num);
H
cat > out/stub/hardware/sync.h <<'H'
#pragma once
#include <stdint.h>
#define __not_in_flash_func(f) f
static inline void __dsb(void) { __asm volatile("dsb" : : : "memory"); }
static inline void __dmb(void) { __asm volatile("dmb" : : : "memory"); }
static inline void __isb(void) { __asm volatile("isb" : : : "memory"); }
static inline uint32_t save_and_disable_interrupts(void) { uint32_t s; __asm volatile("mrs %0, primask\n cpsid i" : "=r"(s)); return s; }
static inline void restore_interrupts(uint32_t s) { __asm volatile("msr primask, %0" : : "r"(s)); }
H
echo '#pragma once' > out/stub/pico/platform.h
printf '#pragma once\n#include <stdint.h>\n#include <stdbool.h>\n#include <stddef.h>\n#define __packed_aligned __attribute__((packed, aligned(4)))\n#define _u(x) x##u\n#define static_assert _Static_assert\n#define __force_inline inline __attribute__((always_inline))\n' > out/stub/pico.h
defs=()
[ -z "${DEFS:-}" ] || defs=("$DEFS")
arm-none-eabi-gcc -std=gnu11 -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -mcmse -O2 -g -Wall -Wextra \
    -ffunction-sections "${defs[@]}" -DCORE1_BOX_TOO -DPICO_RP2350=1 \
    -Iout/stub -I. -I$src "-I$sdk/src/rp2350/hardware_structs/include" "-I$sdk/src/rp2350/hardware_regs/include" \
    "-I$sdk/src/rp2_common/hardware_base/include" "-I$sdk/src/common/pico_base_headers/include" \
    -nostartfiles --specs=nano.specs --specs=nosys.specs -Wl,--gc-sections -Wl,-T,qemu.ld "-Wl,-Map,$elf.map" \
    qemu.c tests.c boxcall.c $src/core/core1_box.c $src/core/core1_box_frame.c $src/core/core1_regions.c \
    $src/core/mpu.c $src/httpd/http_req.c -o "$elf"
timeout "${LIMIT:-60}" qemu-system-arm -M mps3-an524 -display none -monitor none -serial none \
    -semihosting-config enable=on,target=native -kernel "$elf" "$@"
