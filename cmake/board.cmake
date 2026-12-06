# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The boards SOS supports (docs/design/board-plus2w.md §3.1). PICO_BOARD must be one of them: any
# other value is a configure error, not an image built on guesses about its pins. Each board
# belongs to a family, which decides the pin table (core/pins.h) and the sensor reads
# (core/sensors_board.c); the C code sees SOS_BOARD_PLUS2 defined to 0 or 1 on every source of
# the target and tests it with #if, as it does the features (build-features.md decision 4). This
# is not a feature: there is no SOS_FEATURE_PLUS2.
#
#   PICO_BOARD                      family  name (`version`)
#   pico2_w                         pico2   Pico 2 W
#   pico2                           pico2   Pico 2
#   pimoroni_pico_plus2_w_rp2350    plus2   Pico Plus 2 W
#
# Included after pico_sdk_init(), next to features.cmake.

if (PICO_BOARD STREQUAL "pico2_w")
    set(SOS_BOARD_FAMILY pico2)
    set(SOS_BOARD_NAME "Pico 2 W")
elseif (PICO_BOARD STREQUAL "pico2")
    set(SOS_BOARD_FAMILY pico2)
    set(SOS_BOARD_NAME "Pico 2")
elseif (PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    set(SOS_BOARD_FAMILY plus2)
    set(SOS_BOARD_NAME "Pico Plus 2 W")
else()
    message(FATAL_ERROR "PICO_BOARD=${PICO_BOARD}: SOS doesn't support this board. It builds for "
        "pico2_w, pico2 and pimoroni_pico_plus2_w_rp2350 (cmake/board.cmake, "
        "docs/design/board-plus2w.md §3.1)")
endif()
message(STATUS "SOS board: ${SOS_BOARD_NAME} (PICO_BOARD=${PICO_BOARD}, family ${SOS_BOARD_FAMILY})")

# sos_board_apply(<target>): the board's definitions on every source of the target.
function(sos_board_apply target)
    if (SOS_BOARD_FAMILY STREQUAL "plus2")
        target_compile_definitions(${target} PRIVATE SOS_BOARD_PLUS2=1)
    else()
        target_compile_definitions(${target} PRIVATE SOS_BOARD_PLUS2=0)
    endif()
    target_compile_definitions(${target} PRIVATE "SOS_BOARD_NAME=\"${SOS_BOARD_NAME}\"")
endfunction()
