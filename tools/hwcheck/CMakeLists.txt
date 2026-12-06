# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# hwcheck: a stand-alone hardware check for the Pimoroni Pico Plus 2 W (dev-3): chip, all 16 MB
# of flash, the 8 MB PSRAM and the RM2 Wi-Fi. Not part of SOS's build; see README.md.
#
#   tools/build-dir.sh build-hwcheck
#   cmake -S tools/hwcheck -B build-hwcheck -DPICO_SDK_PATH=<the SDK> && cmake --build build-hwcheck
#
# The image runs from RAM only (no_flash), so the flash test can erase and write every byte.

cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pimoroni_pico_plus2_w_rp2350 CACHE STRING "the board (hwcheck is for this one)")
include(${CMAKE_CURRENT_LIST_DIR}/../../pico_sdk_import.cmake)

project(hwcheck C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

add_executable(hwcheck
    hwcheck.c
    hwcheck_flash.c
    hwcheck_psram.c
    hwcheck_wifi.c
)
pico_set_binary_type(hwcheck no_flash)

target_compile_options(hwcheck PRIVATE -Wall -Wextra)
target_compile_definitions(hwcheck PRIVATE
    # The PSRAM is set up by hwcheck_psram.c, step by step with the SDK's own functions, so each
    # step can be reported; the SDK's runtime setup would do it silently before main().
    PICO_RUNTIME_SKIP_INIT_PSRAM=1
    PICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0
)
target_link_libraries(hwcheck
    pico_stdlib
    pico_unique_id
    hardware_flash
    hardware_psram
    hardware_xip_cache
    pico_cyw43_arch_none
)

pico_enable_stdio_usb(hwcheck 1)
pico_enable_stdio_uart(hwcheck 0)
pico_add_extra_outputs(hwcheck)
