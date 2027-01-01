# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Build options (docs/design/build-targets.md §4): only the large, self-contained parts of SOS
# a real target would leave out get one, SOS_FEATURE_<NAME>, a plain ON/OFF option. Where one
# needs another, the build is refused without it. The C code sees SOS_HAVE_<NAME>
# defined to 0 or 1 on every source of the target and tests it with #if (build-features.md
# decision 4), and the image says which it has (`version`, `health`, sos.features()) from
# SOS_FEATURE_LIST. Everything else (the network, chat, the pager, the editor, man, gzip and
# tar) is always built, but for what PROGRAMS_ONLY leaves out.

set(SOS_FEATURES "")

# sos_feature(<NAME> "<what it is>" <ON|OFF>): the option, with that default.
function(sos_feature name doc default)
    # A build directory configured before options were plain ON/OFF holds AUTO, which if()
    # reads as false: that becomes the default instead of turning the part off unasked. Drop
    # this after v0.2.0: by then every build directory has been reconfigured.
    if ("$CACHE{SOS_FEATURE_${name}}" STREQUAL "AUTO")
        set(SOS_FEATURE_${name} ${default} CACHE BOOL "${doc}" FORCE)
    endif()
    option(SOS_FEATURE_${name} "${doc}" ${default})
    set(SOS_FEATURES ${SOS_FEATURES} ${name} PARENT_SCOPE)
endfunction()

# HTTPD serves files from the card: on by default with one (SOS_HAVE_FILES, from the carrier in cmake/board.cmake), off
# without, and refused on there.
if (SOS_HAVE_FILES)
    set(sos_files_default ON)
else()
    set(sos_files_default OFF)
endif()
# Lua is off by default on the Plus 2 W: it is to become a program there, as Python is (below). A build directory
# configured while the default was ON keeps that.
if (PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    set(sos_lua_default OFF)
else()
    set(sos_lua_default ON)
endif()
sos_feature(LUA      "Lua scripts on core 1: lua" ${sos_lua_default})
sos_feature(HTTPD    "The web server: httpd" ${sos_files_default})
sos_feature(WIREGUARD "The WireGuard tunnel: wg" ON)
# Programs compiled from C (docs/design/native.md): on by default where they can run, on the board whose
# memory protection and PSRAM they are made for, with a card. A build directory configured while the default
# was OFF keeps that.
if (SOS_HAVE_FILES AND PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    set(sos_native_default ON)
else()
    set(sos_native_default OFF)
endif()
sos_feature(NATIVE   "Native programs on core 1: native (Plus 2 W only)" ${sos_native_default})
if (SOS_FEATURE_NATIVE AND NOT PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    message(FATAL_ERROR "SOS_FEATURE_NATIVE=ON is for the Pico Plus 2 W only (docs/design/native.md §12)")
endif()
# Python scripts (docs/design/micropython.md): in no preset yet, for the same board, and beside Lua, whose
# files hold what every script needs.
sos_feature(PYTHON   "Python scripts on core 1: python (Plus 2 W only)" OFF)
if (SOS_FEATURE_PYTHON AND NOT PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    message(FATAL_ERROR "SOS_FEATURE_PYTHON=ON is for the Pico Plus 2 W only (docs/design/micropython.md §4)")
endif()
if (SOS_FEATURE_PYTHON AND NOT SOS_FEATURE_LUA)
    message(FATAL_ERROR "SOS_FEATURE_PYTHON=ON needs SOS_FEATURE_LUA=ON (docs/design/micropython.md §4)")
endif()
# The commands that are programs on the card too (the list: ported_commands in src/shell/byname.h), left out of the
# firmware, so that their names start the programs: to try those before the built-in ones go. In no preset.
sos_feature(PROGRAMS_ONLY "tar, unzip, gzip, less, edit, man and http only as programs from the card (Plus 2 W only)" OFF)
if (SOS_FEATURE_PROGRAMS_ONLY AND NOT SOS_FEATURE_NATIVE)
    message(FATAL_ERROR "SOS_FEATURE_PROGRAMS_ONLY=ON needs SOS_FEATURE_NATIVE=ON, which starts the programs (docs/building.md)")
endif()
# The board's own Wi-Fi network (docs/design/access-point.md §10): on in the release presets (CMakePresets.json).
# In the image it does nothing until root turns it on.
sos_feature(AP       "The board's own Wi-Fi network: wifi ap" OFF)
# Packets passed on between it and the network the board has joined (docs/design/forwarding.md):
# the same.
sos_feature(FORWARD  "Forwarding between the board's own Wi-Fi network and the joined one" OFF)
if (SOS_FEATURE_FORWARD AND NOT SOS_FEATURE_AP)
    message(FATAL_ERROR "SOS_FEATURE_FORWARD=ON needs SOS_FEATURE_AP=ON (docs/design/forwarding.md §8)")
endif()
foreach(f HTTPD NATIVE PYTHON)
    if (SOS_FEATURE_${f} AND NOT SOS_HAVE_FILES)
        message(FATAL_ERROR "SOS_FEATURE_${f}=ON needs a card, and SOS_CARRIER=${SOS_CARRIER} has "
            "none: configure with -DSOS_FEATURE_${f}=OFF (docs/design/build-targets.md §4)")
    endif()
endforeach()

# Define SOS_HAVE_<NAME> on <target> and SOS_FEATURE_LIST (the features line: what's in, then
# what's out).
function(sos_features_apply target)
    set(have "")                        # not "on" and "off": if(off) is CMake's constant OFF
    set(lack "")
    foreach(f ${SOS_FEATURES})
        if (SOS_FEATURE_${f})
            target_compile_definitions(${target} PRIVATE SOS_HAVE_${f}=1)
            list(APPEND have ${f})
        else()
            target_compile_definitions(${target} PRIVATE SOS_HAVE_${f}=0)
            list(APPEND lack ${f})
        endif()
    endforeach()
    string(REPLACE ";" " " have "${have}")
    string(REPLACE ";" " " lack "${lack}")
    if (have)
        set(line "${have}")
    else()
        set(line "none")
    endif()
    if (lack)
        set(line "${line} (off: ${lack})")
    endif()
    target_compile_definitions(${target} PRIVATE "SOS_FEATURE_LIST=\"${line}\"")
    message(STATUS "SOS features: ${line}")
endfunction()
