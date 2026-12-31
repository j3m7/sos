# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# sos_check_source_flags(<target>): refuses to configure when a file under src/ is in the image
# without stack canaries, or without SOS's warnings and their limit on a function's frame. Both are
# given file by file (CMakeLists.txt), so a file added with target_sources() alone has neither. A file
# named in a generator expression has neither as well, since they are set by name: refused here.
# Not checked: src/python/py_run.c, which the MicroPython library builds without both.
# Call it after the last target_sources() and set_source_files_properties().

function(sos_check_source_flags target)
    # The first seeds the guard. The others are test builds' programs for the box on core 1, most of which
    # can't read the guard there.
    set(no_canary src/core/stackguard.c
        src/native/box.c src/native/box_progs.c src/native/box_user.c src/files/unz_wrong.c)
    # Upstream's code, included or copied: not SOS's to warn about.
    set(no_warnings src/ssh/sftp_wolf.c src/lua/lstrlib_sos.c)

    get_target_property(files ${target} SOURCES)
    foreach(lib sos-ssh sos-ringbuffer)         # the copied pico-sshd
        get_target_property(more ${lib} INTERFACE_SOURCES)
        list(APPEND files ${more})
    endforeach()
    set(bad "")
    foreach(file ${files})
        if (file MATCHES "\\$<")
            string(APPEND bad "\n  ${file}: name the file itself, under if()")
            continue()
        endif()
        cmake_path(ABSOLUTE_PATH file BASE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} NORMALIZE OUTPUT_VARIABLE full)
        cmake_path(RELATIVE_PATH full BASE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} OUTPUT_VARIABLE name)
        if (NOT name MATCHES "^src/.*\\.c$")
            continue()
        endif()
        get_source_file_property(flags ${file} COMPILE_OPTIONS)
        if (SOS_STACK_PROTECTOR AND NOT name IN_LIST no_canary AND NOT "-fstack-protector-strong" IN_LIST flags)
            string(APPEND bad "\n  ${name}: no stack canaries (SOS_SSP_SOURCES)")
        endif()
        if (NOT name IN_LIST no_warnings AND NOT flags MATCHES "-Wstack-usage=")
            string(APPEND bad "\n  ${name}: no warnings (SOS_FIRMWARE_WARNINGS)")
        endif()
    endforeach()
    if (bad)
        message(FATAL_ERROR "Files of SOS's own without the flags they need. Add them to SOS_SOURCES:${bad}")
    endif()
endfunction()
