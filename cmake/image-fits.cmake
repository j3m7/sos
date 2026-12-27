# Does the image stay clear of the stores at the end of flash (#412)? Run after every build of
# sos, once the .bin is final (sealed, and sealed again by tools/seal-check.sh if it had to be):
# the .bin is what tools/flash.sh writes from the start of flash.
#
#   cmake -DBIN=<sos.bin> -DFLASH_BYTES=<n> -DLAYOUT=<src/core/flashlayout.h>
#         [-DSLOTS=<src/core/slots_*.h>] [-DRECORD=<text>] [-DLIMIT=<bytes>] [-DREMOVE=<files to delete on failure>] -P image-fits.cmake
#
# The lowest store is the highest n in the FLASHLAYOUT_SECTOR_FROM_END(n) of flashlayout.h, so
# a new store there moves the limit. Each store checks __flash_binary_end at boot and stays
# unused if the image reaches its sector: history first, then the failcount, the root secret,
# the configuration. Here that is a build failure instead, and the outputs in REMOVE are
# deleted so that the next build links again rather than leaving a too-large image to flash.
# With SLOTS, on a board with update slots, the image goes in an update slot (docs/design/ota.md
# §3), and SLOT_SIZE there is the limit if it is the smaller one.
# RECORD must then be in the image: without its update record tools/flash.sh takes it for an image
# that can't run from a slot.
# LIMIT replaces the computed limit (the tests shrink it).

foreach(v BIN FLASH_BYTES LAYOUT)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "image-fits.cmake: ${v} is not set")
    endif()
endforeach()

set(sector 4096)
file(STRINGS "${LAYOUT}" lines REGEX "FLASHLAYOUT_SECTOR_FROM_END\\([0-9]+\\)")
set(stores 0)
foreach(line IN LISTS lines)
    string(REGEX MATCHALL "FLASHLAYOUT_SECTOR_FROM_END\\(([0-9]+)\\)" uses "${line}")
    foreach(use IN LISTS uses)
        string(REGEX REPLACE ".*\\(([0-9]+)\\)" "\\1" n "${use}")
        if (n GREATER stores)
            set(stores ${n})
        endif()
    endforeach()
endforeach()
if (stores EQUAL 0)
    message(FATAL_ERROR "image-fits.cmake: no FLASHLAYOUT_SECTOR_FROM_END(n) in ${LAYOUT}")
endif()

math(EXPR flash "${FLASH_BYTES}")
if (DEFINED LIMIT)
    set(limit ${LIMIT})
    set(why "the limit given (LIMIT)")
else()
    math(EXPR limit "${flash} - ${stores} * ${sector}")
    set(why "the lowest of the ${stores} stores at the end of flash (src/core/flashlayout.h)")
    if (DEFINED SLOTS)
        file(STRINGS "${SLOTS}" line REGEX "^#define SLOT_SIZE +0x[0-9a-fA-F]+u")
        if (NOT line MATCHES "SLOT_SIZE +(0x[0-9a-fA-F]+)u")
            message(FATAL_ERROR "image-fits.cmake: no SLOT_SIZE in ${SLOTS}")
        endif()
        math(EXPR slot "${CMAKE_MATCH_1}")
        if (slot LESS limit)
            set(limit ${slot})
            set(in_slot TRUE)
        endif()
    endif()
endif()
file(SIZE "${BIN}" size)
if (DEFINED RECORD)
    file(STRINGS "${BIN}" found LIMIT_COUNT 1 REGEX "${RECORD}")
    if (NOT found)
        foreach(f IN LISTS REMOVE)
            file(REMOVE "${f}")
        endforeach()
        message(FATAL_ERROR "The image has no \"${RECORD}\" in it (src/core/slot_board.c). The outputs were deleted.")
    endif()
endif()
math(EXPR limit_hex "${limit}" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR size_kb "${size} / 1024")
math(EXPR limit_kb "${limit} / 1024")

if (size GREATER limit)
    math(EXPR over "${size} - ${limit}")
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    if (in_slot)
        message(FATAL_ERROR "The image is too large: ${size} bytes (${size_kb} KB) are ${over} "
            "more than an update slot holds (${limit_kb} KB, ${SLOTS}). Make the image "
            "smaller (a build feature off, docs/building.md). The outputs were deleted, so the "
            "next build links again.")
    endif()
    message(FATAL_ERROR "The image is too large: ${size} bytes (${size_kb} KB) reach past "
        "${limit_hex}, ${why}, by ${over} bytes. Flashed, it would overwrite those stores, and "
        "the board would boot without them (history, then the failcount, the root secret and "
        "the configuration). Make the image smaller (a build feature off, docs/building.md), or "
        "move the stores. The outputs were deleted, so the next build links again.")
endif()
math(EXPR free "${limit} - ${size}")
math(EXPR free_kb "${free} / 1024")
if (in_slot)
    message("image: ${size_kb} KB of the ${limit_kb} KB of an update slot (${free_kb} KB free)")
    return()
endif()
message("image: ${size_kb} KB of ${limit_kb} KB before the flash stores at ${limit_hex} "
        "(${free_kb} KB free)")
