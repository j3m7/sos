# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The Pico SDK version check (#501): below 2.3.0 the build stops, as the SDK's headers renamed a bit there that
# src/core/resetwhy_board.c reads (POWMAN_CHIP_RESET_HAD_WATCHDOG_RESET_PSM_BITS); any version but the one SOS is
# tested with (CMakeLists.txt's SOS_PICO_SDK_TESTED, the commit CI pins) builds with a warning.
# A function of its own, so that `cmake -DFOUND=2.2.0 -DTESTED=2.3.1 -P cmake/pico-sdk-version.cmake`
# shows what a version gets without an SDK of that version.

function(sos_check_pico_sdk_version found tested)
    if (found VERSION_LESS "2.3.0")
        set(at "${PICO_SDK_PATH}")
        if (NOT at)
            set(at "<the SDK's directory>")
        endif()
        message(FATAL_ERROR "The Pico SDK in ${at} is ${found}, and SOS needs 2.3.0 or later; it is tested with ${tested}. To get that:\n"
                            "  git -C \"${at}\" fetch --tags && git -C \"${at}\" checkout ${tested} && git -C \"${at}\" submodule update --init\n"
                            "or clone it anew, and set PICO_SDK_PATH (docs/building.md, \"Setup\").")
    endif()
    if (NOT found VERSION_EQUAL tested)
        message(WARNING "SOS: Pico SDK ${found}: SOS is built and tested with ${tested} "
                        "(docs/building.md). It may build and run; if something is off, try ${tested}.")
    endif()
endfunction()

# A PICO_SDK_PATH that begins with a literal ~ (it was quoted in a shell's profile or local.cmake): to CMake a directory of
# that name. Called before the SDK is imported.
macro(sos_pico_sdk_home)
    set(sos_sdk "${PICO_SDK_PATH}")
    if (NOT sos_sdk)
        set(sos_sdk "$ENV{PICO_SDK_PATH}")
    endif()
    if (sos_sdk MATCHES "^~/")
        string(SUBSTRING "${sos_sdk}" 1 -1 sos_sdk)
        set(PICO_SDK_PATH "$ENV{HOME}${sos_sdk}" CACHE PATH "Path to the Raspberry Pi Pico SDK" FORCE)
        set(PICO_SDK_PATH "$ENV{HOME}${sos_sdk}")
    endif()
endmacro()

if (CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    sos_check_pico_sdk_version("${FOUND}" "${TESTED}")
endif()
