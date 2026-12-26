# Where the libraries SOS takes as git submodules are built from: sets WOLFSSL_ROOT,
# WOLFSSH_ROOT, LUA_ROOT and ZLIB_ROOT. Included by the firmware's CMakeLists.txt and by the
# host tests' (after local.cmake, which may set any of these), so both build the same trees.
#
# The commit each library must be at is the one this checkout pins: the submodule's entry in
# git's index (cmake/deps_pins.cmake). For each library, the first of these that applies:
#
#   1. <NAME>_ROOT set in local.cmake or with -D: that tree. It must be a git checkout at the
#      pinned commit, or CMake stops here and names both commits: a tree left at an older
#      version otherwise builds without a word whenever the files SOS patches happen to be the
#      same in both. -DSOS_DEPS_UNPINNED=ON (or set() in local.cmake) builds with it as it is,
#      to try another version.
#   2. SOS_DEPS_DIR set (local.cmake; tools/worktree.sh writes it for a worktree): the tree
#      <SOS_DEPS_DIR>/<name>-<first 12 digits of the pin>, made by tools/deps.sh when it isn't
#      there yet. Every checkout and worktree that sets the same directory shares the copies,
#      and each builds the version its own branch pins: nothing to bring up to date when a pin
#      moves.
#   3. The submodule, lib/<name>. A checked-out submodule that isn't at the pin (a pull without
#      `git submodule update`) is a warning: `git status` shows it too, and an update of the
#      library is exactly that until `git add lib/<name>`.
#
# No pin is known in a tree that isn't a git checkout (a release's source archive): the
# submodule directories are used as they are, and a named tree is not checked.
#
# docs/development.md, "Dependencies outside the repository".

include_guard(DIRECTORY)
include(${CMAKE_CURRENT_LIST_DIR}/deps_pins.cmake)

get_filename_component(SOS_DEPS_TOP "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
sos_deps_pins(${SOS_DEPS_TOP} SOS_DEPS_PINS)

# ${out}: the commit the tree at ${dir} is checked out at; empty when ${dir} isn't a git
# checkout of its own (a plain copy inside another repository would give that one's commit).
function(sos_deps_commit dir out)
    set(${out} "" PARENT_SCOPE)
    if (NOT SOS_GIT_EXE OR NOT IS_DIRECTORY "${dir}")
        return()
    endif()
    execute_process(COMMAND ${SOS_GIT_EXE} -C ${dir} rev-parse --show-toplevel HEAD
        OUTPUT_VARIABLE got RESULT_VARIABLE rc ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
    if (NOT rc EQUAL 0)
        return()
    endif()
    string(REPLACE "\n" ";" got "${got}")
    list(GET got 0 top)
    list(GET got 1 commit)
    get_filename_component(top "${top}" REALPATH)
    get_filename_component(real "${dir}" REALPATH)
    if (top STREQUAL real)
        set(${out} ${commit} PARENT_SCOPE)
    endif()
endfunction()

foreach(spec "wolfssl|WOLFSSL_ROOT" "wolfssh|WOLFSSH_ROOT" "lua|LUA_ROOT" "zlib|ZLIB_ROOT")
    string(REPLACE "|" ";" spec "${spec}")
    list(GET spec 0 name)
    list(GET spec 1 var)
    set(submodule ${SOS_DEPS_TOP}/lib/${name})
    set(pin "")
    foreach(entry ${SOS_DEPS_PINS})
        if (entry MATCHES "^${name}=(.+)$")
            set(pin ${CMAKE_MATCH_1})
        endif()
    endforeach()
    string(SUBSTRING "${pin}" 0 12 pin12)

    # A build directory configured before this file has lib/<name> in its cache, from the
    # default of then: that is no one's choice of a tree.
    set(named FALSE)
    if (DEFINED ${var} AND NOT "${${var}}" STREQUAL "")
        get_filename_component(real "${${var}}" REALPATH)
        get_filename_component(real_submodule "${submodule}" REALPATH)
        if (NOT real STREQUAL real_submodule)
            set(named TRUE)
        endif()
    endif()

    if (named)
        if (pin AND NOT SOS_DEPS_UNPINNED)
            sos_deps_commit("${${var}}" have)
            string(SUBSTRING "${have}" 0 12 have12)
            if (NOT have)
                message(WARNING "${var} (${${var}}) is not a git checkout of its own, so it "
                    "can't be checked against the commit this tree pins lib/${name} at "
                    "(${pin12}).")
            elseif (NOT have STREQUAL pin)
                message(FATAL_ERROR "${var} (${${var}}) is at ${have12}, but this tree pins "
                    "lib/${name} at ${pin12}. Check that commit out there; or take ${var} out "
                    "of local.cmake and use the submodule (git submodule update --init "
                    "lib/${name}) or SOS_DEPS_DIR, which follow the pin by themselves "
                    "(docs/development.md, \"Dependencies outside the repository\"). To build "
                    "with it as it is: -DSOS_DEPS_UNPINNED=ON.")
            endif()
        endif()
    elseif (SOS_DEPS_DIR AND pin)
        execute_process(
            COMMAND ${SOS_DEPS_TOP}/tools/deps.sh copy ${SOS_DEPS_DIR} ${name} ${pin}
            OUTPUT_VARIABLE copy RESULT_VARIABLE rc OUTPUT_STRIP_TRAILING_WHITESPACE)
        if (NOT rc EQUAL 0 OR NOT IS_DIRECTORY "${copy}")
            message(FATAL_ERROR "No tree of lib/${name} at ${pin12} under SOS_DEPS_DIR "
                "(${SOS_DEPS_DIR}): tools/deps.sh says why, above.")
        endif()
        set(${var} "${copy}")
    else()
        set(${var} "${submodule}")
        if (pin)
            sos_deps_commit("${submodule}" have)
            string(SUBSTRING "${have}" 0 12 have12)
            if (have AND NOT have STREQUAL pin)
                message(WARNING "lib/${name} is checked out at ${have12}, but this tree pins "
                    "it at ${pin12}: `git submodule update lib/${name}` checks the pin out "
                    "(`git config submodule.recurse true` has git do that at every pull and "
                    "checkout); `git add lib/${name}` makes this commit the pin.")
            endif()
        endif()
    endif()
endforeach()

# The pins these trees were resolved from, compared again at every build (deps_pins.cmake).
if (SOS_DEPS_PINS AND NOT CMAKE_SCRIPT_MODE_FILE)
    set(record ${CMAKE_BINARY_DIR}/sos-deps.pins)
    set(recorded "")
    if (EXISTS ${record})
        file(READ ${record} recorded)
    endif()
    if (NOT "${recorded}" STREQUAL "${SOS_DEPS_PINS}")
        file(WRITE ${record} "${SOS_DEPS_PINS}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${record})
    if (NOT TARGET sos_deps_pins)
        add_custom_target(sos_deps_pins
            COMMAND ${CMAKE_COMMAND} -DTOP=${SOS_DEPS_TOP} -DRECORD=${record}
                    -P ${CMAKE_CURRENT_LIST_DIR}/deps_pins.cmake
            COMMENT "Checking the libraries' pinned commits"
            VERBATIM)
    endif()
endif()
