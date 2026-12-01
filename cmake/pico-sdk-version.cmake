# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# The Pico SDK version check (#501): below 2.1.0 the build stops; any version but the one SOS is
# tested with (CMakeLists.txt's SOS_PICO_SDK_TESTED, the commit CI pins) builds with a warning.
# A function of its own, so that `cmake -DFOUND=2.2.0 -DTESTED=2.3.1 -P cmake/pico-sdk-version.cmake`
# shows what a version gets without an SDK of that version.

function(sos_check_pico_sdk_version found tested)
    if (found VERSION_LESS "2.1.0")
        message(FATAL_ERROR "Pico SDK 2.1.0 or later required (found ${found})")
    endif()
    if (NOT found VERSION_EQUAL tested)
        message(WARNING "SOS: Pico SDK ${found}: SOS is built and tested with ${tested} "
                        "(docs/building.md). It may build and run; if something is off, try ${tested}.")
    endif()
endfunction()

if (CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    sos_check_pico_sdk_version("${FOUND}" "${TESTED}")
endif()
