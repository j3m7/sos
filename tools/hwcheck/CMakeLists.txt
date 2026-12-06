# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# hwcheck: a stand-alone hardware check for the Pimoroni Pico Plus 2 W (dev-3): chip, flash,
# the 8 MB PSRAM and the RM2 Wi-Fi. Not part of SOS's build; see README.md.
#
#   tools/build-dir.sh build-hwcheck
#   cmake -S tools/hwcheck -B build-hwcheck -DPICO_SDK_PATH=<the SDK> && cmake --build build-hwcheck
#
# Two images from the same sources:
#   hwcheck       runs from RAM only (no_flash), so its flash test erases and writes all 16 MB,
#                 and leaves the flash erased;
#   hwcheck_park  lives in flash (copy_to_ram) and stays there, so the board starts it at every
#                 power-up instead of sitting in BOOTSEL; its passes write nothing to the flash
#                 unless asked, and then only above its own first 1 MB.

cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pimoroni_pico_plus2_w_rp2350 CACHE STRING "the board (hwcheck is for this one)")
include(${CMAKE_CURRENT_LIST_DIR}/../../pico_sdk_import.cmake)

project(hwcheck C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

# The park image goes through tools/flash.sh, whose guard takes only images signed with a key the
# board accepts: by default the published dev key (keys/, never for a real board).
set(HWCHECK_SIGN_KEY "${CMAKE_CURRENT_LIST_DIR}/../../keys/dev-INSECURE-1.pem" CACHE FILEPATH
    "the key that signs hwcheck_park")

function(hwcheck_image name binary_type park)
    add_executable(${name}
        hwcheck.c
        hwcheck_flash.c
        hwcheck_psram.c
        hwcheck_wifi.c
        hwcheck_led.c
    )
    pico_set_binary_type(${name} ${binary_type})
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    target_compile_definitions(${name} PRIVATE
        HWCHECK_PARK=${park}
        # The PSRAM is set up by hwcheck_psram.c, step by step with the SDK's own functions, so
        # each step can be reported; the SDK's runtime setup would do it silently before main().
        PICO_RUNTIME_SKIP_INIT_PSRAM=1
        # The flash's unique id (9Fh/4Bh): the SDK leaves flash_get_unique_id() out of a
        # no_flash image (it panics) unless asked to keep it.
        PICO_ALWAYS_INCLUDE_FLASH_ID_FUNCTIONS=1
        PICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0
    )
    target_link_libraries(${name}
        pico_stdlib
        pico_unique_id
        hardware_flash
        hardware_psram
        hardware_xip_cache
        pico_cyw43_arch_none
    )
    pico_enable_stdio_usb(${name} 1)
    pico_enable_stdio_uart(${name} 0)
    if (park)
        # Signed and hashed, before the outputs are made (the SDK insists).
        pico_sign_binary(${name} "${HWCHECK_SIGN_KEY}")
        set_target_properties(${name} PROPERTIES PICOTOOL_OTP_FILE "")   # no OTP settings file
        pico_hash_binary(${name})
    endif()
    pico_add_extra_outputs(${name})
endfunction()

hwcheck_image(hwcheck no_flash 0)
hwcheck_image(hwcheck_park copy_to_ram 1)
