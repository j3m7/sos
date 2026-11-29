# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Compile through ccache when it's installed (docs/building.md, "Compiler cache"). Included
# before project() by the firmware's and the host tests' CMakeLists.txt, so it covers the
# firmware, `just features`, the host tests and the fuzz builds.
#
# The cache is ccache's own (~/.cache/ccache unless CCACHE_DIR says otherwise) and shared by
# every build directory and worktree:
#   base_dir=<repository>  paths inside the repository are hashed relative to the build
#                          directory, so the same file compiled in two worktrees is one entry
#   hash_dir=false         the build directory itself isn't hashed (it is only in debug info)
#   PWD=<build directory>  as CMake named it: when build/ is a symlink off a shared folder
#                          (tools/build-dir.sh), ccache would otherwise measure from the real
#                          directory and every worktree would miss (../../../../slop/sos/...).
#                          Ninja runs every compile there; ccache uses PWD only when it is the
#                          same directory as the real one, and keeps ../src only if it resolves
#                          to the same file from there (tools/build-dir.sh links src/ etc. back).
# A hit gives the same object code and replays the compiler's warnings, so the warning checks
# (`just features`, cmake/warnings.cmake) see them on every build.
#
# Not depend_mode: it skips the preprocessor on a miss (a clean build/ that misses everything:
# 56 s against 82 s, sources on a shared folder), but then a hit needs the same command line, and
# `just features` passes different SOS_HAVE_* flags in each combination: from an empty cache it
# took 948 s against 761 s here (875 s without ccache). Measured 2026-11-28, docs/building.md.
#
# -DSOS_CCACHE=OFF builds without it; a CMAKE_<LANG>_COMPILER_LAUNCHER given on the command
# line is left alone. ccache 4.8 or later is needed (settings passed on its command line).

option(SOS_CCACHE "Compile through ccache when it is installed" ON)

if (SOS_CCACHE AND NOT CMAKE_C_COMPILER_LAUNCHER)
    find_program(SOS_CCACHE_PROGRAM ccache)
    if (SOS_CCACHE_PROGRAM)
        execute_process(COMMAND ${SOS_CCACHE_PROGRAM} --version
                        OUTPUT_VARIABLE sos_ccache_out ERROR_QUIET)
        string(REGEX MATCH "version ([0-9]+\\.[0-9]+)" _ "${sos_ccache_out}")
        if (CMAKE_MATCH_1 AND CMAKE_MATCH_1 VERSION_GREATER_EQUAL 4.8)
            get_filename_component(sos_ccache_base ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
            set(sos_ccache env PWD=${CMAKE_BINARY_DIR}
                ${SOS_CCACHE_PROGRAM} base_dir=${sos_ccache_base} hash_dir=false)
            foreach(lang C CXX ASM)
                set(CMAKE_${lang}_COMPILER_LAUNCHER ${sos_ccache})
            endforeach()
            message(STATUS "Compiler cache: ccache ${CMAKE_MATCH_1} (-DSOS_CCACHE=OFF to build without)")
        else()
            message(STATUS "Compiler cache: off (ccache ${CMAKE_MATCH_1} found; 4.8 or later needed)")
        endif()
    endif()
endif()
