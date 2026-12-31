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
#   pimoroni_pico_plus2_w_rp2350    plus2   Pico Plus 2 W
#
# Included after pico_sdk_init(), next to features.cmake.

if (PICO_BOARD STREQUAL "pico2_w")
    set(SOS_BOARD_FAMILY pico2)
    set(SOS_BOARD_NAME "Pico 2 W")
elseif (PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    set(SOS_BOARD_FAMILY plus2)
    set(SOS_BOARD_NAME "Pico Plus 2 W")
else()
    message(FATAL_ERROR "PICO_BOARD=${PICO_BOARD}: SOS doesn't support this board. It builds for "
        "pico2_w and pimoroni_pico_plus2_w_rp2350 (cmake/board.cmake, "
        "docs/design/board-plus2w.md §3.1)")
endif()
# The carrier board under it (docs/design/build-targets.md §3): `adalogger` (the Adafruit
# Adalogger FeatherWing: SD card and PCF8523 RTC) or `none` (a bare board). The carrier decides
# whether there is a card and an RTC, and so the pins SOS reserves; the C code sees
# SOS_CARRIER_ADALOGGER and SOS_HAVE_FILES defined to 0 or 1 on every source. Every board takes
# either carrier.
set(SOS_CARRIER adalogger CACHE STRING "The carrier board: adalogger or none")
set_property(CACHE SOS_CARRIER PROPERTY STRINGS adalogger none)
if (SOS_CARRIER STREQUAL "adalogger")
    set(SOS_CARRIER_NAME "Adalogger")
elseif (SOS_CARRIER STREQUAL "none")
    set(SOS_CARRIER_NAME "no carrier")
else()
    message(FATAL_ERROR "SOS_CARRIER=${SOS_CARRIER}: SOS doesn't support this carrier. It builds "
        "for adalogger and none (cmake/board.cmake, docs/design/build-targets.md §3)")
endif()
# The card code (FILES: the card, its file system, and what needs files) follows the carrier
# (build-targets.md decision 5): a bare board has no card to keep it on.
if (SOS_CARRIER STREQUAL "adalogger")
    set(SOS_HAVE_FILES 1)
else()
    set(SOS_HAVE_FILES 0)
endif()
# Update slots (docs/design/ota.md §3): always on the Plus 2 W; on the Pico 2 W with SOS_OTA, whose
# slots of 2,016 KB hold only an image built for size (the `pico2w-ota` preset). That one isn't
# built or tested for now, and may not fit (#2058).
option(SOS_OTA "Pico 2 W: two update slots, and `update`" OFF)
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    set(SOS_SLOTS slots_16mb.h)
elseif (SOS_OTA)
    set(SOS_SLOTS slots_4mb.h)
    message(WARNING "SOS_OTA: the Pico 2 W's image with update slots isn't built or tested for now, "
        "and may not fit its slot (#2058)")
else()
    set(SOS_SLOTS "")
endif()
message(STATUS "SOS board: ${SOS_BOARD_NAME} (PICO_BOARD=${PICO_BOARD}, "
    "family ${SOS_BOARD_FAMILY}), carrier ${SOS_CARRIER}")

# sos_board_apply(<target>): the board's definitions on every source of the target.
function(sos_board_apply target)
    if (SOS_BOARD_FAMILY STREQUAL "plus2")
        target_compile_definitions(${target} PRIVATE SOS_BOARD_PLUS2=1)
    else()
        target_compile_definitions(${target} PRIVATE SOS_BOARD_PLUS2=0)
    endif()
    if (SOS_SLOTS)
        target_compile_definitions(${target} PRIVATE SOS_HAVE_SLOTS=1)
    else()
        target_compile_definitions(${target} PRIVATE SOS_HAVE_SLOTS=0)
    endif()
    if (SOS_SLOTS STREQUAL "slots_4mb.h")
        target_compile_definitions(${target} PRIVATE SOS_SLOTS_4MB=1)
    endif()
    target_compile_definitions(${target} PRIVATE "SOS_BOARD_NAME=\"${SOS_BOARD_NAME}\"")
    if (SOS_CARRIER STREQUAL "adalogger")
        target_compile_definitions(${target} PRIVATE SOS_CARRIER_ADALOGGER=1)
    else()
        target_compile_definitions(${target} PRIVATE SOS_CARRIER_ADALOGGER=0)
    endif()
    target_compile_definitions(${target} PRIVATE SOS_HAVE_FILES=${SOS_HAVE_FILES}
        "SOS_CARRIER_NAME=\"${SOS_CARRIER_NAME}\"")
endfunction()
