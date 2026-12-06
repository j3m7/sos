# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Build features (docs/design/build-features.md): one option per feature, SOS_FEATURE_<NAME>,
# AUTO by default: on, except where something it needs is off.
# Asking for a feature whose dependency is off is a configure error, never a silent drop
# (decision 2). The C code sees SOS_HAVE_<NAME> defined to 0 or 1 on every source of the target
# and tests it with #if (decision 4), and the image says which features it has (`version`,
# `health`, sos.features()) from SOS_FEATURE_LIST. The network (Wi-Fi, TLS, HTTP, NTS, SSH) is
# no feature: it is always built (docs/design/build-targets.md §4).

set(SOS_FEATURES "")

# sos_feature(<NAME> "<what it is>" [DEFAULT <ON|OFF>] [NEEDS <NAME>...])
#
# The cache holds only what the builder asked for: AUTO (the default), ON or OFF. AUTO is worked
# out again at every configure, never cached: ON, or DEFAULT, but OFF while something it needs is
# off, so a build with PAGER off goes without EDITOR and MAN unless told otherwise. Had the
# worked-out value been cached, a directory configured once with PAGER off would keep MAN off
# after PAGER came back on, without a word (the stale-cache trap of #102). An
# explicit ON with a need off is an error (sos_features_apply()). The resolved value is the
# normal variable SOS_FEATURE_<NAME>, which hides the cache entry from here on.
function(sos_feature name doc)
    cmake_parse_arguments(F "" "DEFAULT" "NEEDS" ${ARGN})
    if (NOT DEFINED F_DEFAULT)
        set(F_DEFAULT ON)
    endif()
    set(SOS_FEATURE_${name} AUTO CACHE STRING "${doc} (AUTO, ON or OFF)")
    set_property(CACHE SOS_FEATURE_${name} PROPERTY STRINGS AUTO ON OFF)
    set(asked "$CACHE{SOS_FEATURE_${name}}")
    string(TOUPPER "${asked}" asked)
    if (asked STREQUAL "AUTO")
        set(value ${F_DEFAULT})
        foreach(n ${F_NEEDS})
            if (NOT SOS_FEATURE_${n})
                set(value OFF)
            endif()
        endforeach()
    elseif (asked MATCHES "^(ON|YES|TRUE|Y|1)$")
        set(value ON)
    elseif (asked MATCHES "^(OFF|NO|FALSE|N|0)$")
        set(value OFF)
    else()
        message(FATAL_ERROR "SOS_FEATURE_${name} is '${asked}': give AUTO, ON or OFF")
    endif()
    set(SOS_FEATURE_${name} ${value} PARENT_SCOPE)
    set(SOS_FEATURE_NEEDS_${name} "${F_NEEDS}" PARENT_SCOPE)
    set(SOS_FEATURES ${SOS_FEATURES} ${name} PARENT_SCOPE)
endfunction()

sos_feature(LUA  "Lua scripts on core 1: lua")
sos_feature(CHAT    "Messages between the people logged in: who, wall, chat")
sos_feature(PAGER   "The pager: more, | more")
sos_feature(EDITOR  "The full-screen editor: edit" NEEDS PAGER)
sos_feature(MAN     "Manual pages on the card: man" NEEDS PAGER)
sos_feature(FSCK    "The card's file system checker: sd check, the sd-check health check")
sos_feature(ARCHIVE "gzip, gunzip, zcat, tar, and zlib")
sos_feature(MAIL    "Mail over IMAP: mail")
# On by default since 2026-12-06 (docs/design/dir-table.md §11 phase 5): -DSOS_FEATURE_DIRTABLE=OFF
# builds without them, and `sd dirtable off` (test builds) turns them off at run time.
sos_feature(DIRTABLE "In-RAM tables of large directories (#1008)")

# Check every rule, then define SOS_HAVE_<NAME> on <target> and SOS_FEATURE_LIST (the features
# line: what's in, then what's out).
function(sos_features_apply target)
    set(have "")                        # not "on" and "off": if(off) is CMake's constant OFF
    set(lack "")
    foreach(f ${SOS_FEATURES})
        if (SOS_FEATURE_${f})
            foreach(n ${SOS_FEATURE_NEEDS_${f}})
                if (NOT SOS_FEATURE_${n})
                    message(FATAL_ERROR "SOS_FEATURE_${f} needs SOS_FEATURE_${n}: turn it off "
                        "too (-DSOS_FEATURE_${f}=OFF), or turn SOS_FEATURE_${n} on")
                endif()
            endforeach()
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
