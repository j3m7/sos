# The commits this checkout pins its submodule libraries at (lib/wolfssl, lib/wolfssh, lib/lua,
# lib/zlib), for cmake/deps.cmake, which says what they are for.
#
# Included: defines sos_deps_pins(). Run as a script at every build (the sos_deps_pins target
# cmake/deps.cmake adds):
#
#   cmake -DTOP=<checkout> -DRECORD=<build dir>/sos-deps.pins -P cmake/deps_pins.cmake
#
# compares the pins with the ones CMake resolved the libraries' trees from, and the commit each
# of those trees is at with the one it was at then, in RECORD. CMake only runs again by itself
# when one of its own files changes, and a commit can move a pin and touch none, as a checkout
# in a tree named in local.cmake can: the build would go on compiling the tree of the pin
# before, or a tree CMake would refuse. When they differ the script writes what is there now to
# RECORD, which CMake depends on, and fails: the next build runs CMake first. With -DUPDATE=ON
# it writes and doesn't fail: `just build` and `just flash` run that before they build, so there
# the build that follows the move is the one that runs CMake.

set(SOS_DEPS_NAMES wolfssl wolfssh lua zlib)

# ${out}: a list of <name>=<commit>, from the index of the checkout at ${top}, so a pin staged
# with `git add lib/<name>` counts before it is committed. Empty when ${top} isn't a git
# checkout (a release's source archive) or there is no git; a library in the middle of a merge
# conflict is left out.
function(sos_deps_pins top out)
    set(pins "")
    find_program(SOS_GIT_EXE git)
    if (SOS_GIT_EXE)
        set(paths "")
        foreach(name ${SOS_DEPS_NAMES})
            list(APPEND paths lib/${name})
        endforeach()
        execute_process(COMMAND ${SOS_GIT_EXE} -C ${top} ls-files --stage -- ${paths}
            OUTPUT_VARIABLE listed RESULT_VARIABLE rc ERROR_QUIET)
        if (rc EQUAL 0)
            string(REGEX MATCHALL "160000 [0-9a-f]+ 0\tlib/[a-z0-9]+" entries "${listed}")
            foreach(entry ${entries})
                string(REGEX REPLACE "^160000 ([0-9a-f]+) 0\tlib/(.+)$" "\\2=\\1" pin "${entry}")
                list(APPEND pins ${pin})
            endforeach()
        endif()
    endif()
    set(${out} "${pins}" PARENT_SCOPE)
endfunction()

# ${out}: the commit the tree at ${dir} is checked out at; empty when ${dir} isn't a git
# checkout of its own (a plain copy inside another repository would give that one's commit).
# Without the GIT_DIR a hook or a `git rebase -x` command is given: it wins over -C.
function(sos_deps_commit dir out)
    set(${out} "" PARENT_SCOPE)
    if (NOT SOS_GIT_EXE OR NOT IS_DIRECTORY "${dir}")
        return()
    endif()
    execute_process(COMMAND ${CMAKE_COMMAND} -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
            --unset=GIT_COMMON_DIR ${SOS_GIT_EXE} -C ${dir} rev-parse --show-toplevel HEAD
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

if (CMAKE_SCRIPT_MODE_FILE AND DEFINED RECORD)
    cmake_minimum_required(VERSION 3.13)
    sos_deps_pins(${TOP} now)
    set(then "")
    if (EXISTS ${RECORD})
        file(READ ${RECORD} then)
    endif()
    # The trees CMake took (tree:<name>@<commit>=<directory>), each with its commit of now.
    foreach(entry ${then})
        if (entry MATCHES "^tree:([a-z0-9]+)@[0-9a-f]*=(.+)$")
            set(name ${CMAKE_MATCH_1})
            set(dir "${CMAKE_MATCH_2}")
            sos_deps_commit("${dir}" have)
            list(APPEND now "tree:${name}@${have}=${dir}")
        endif()
    endforeach()
    if (NOT "${now}" STREQUAL "${then}")
        file(WRITE ${RECORD} "${now}")
        if (NOT UPDATE)
            message(FATAL_ERROR "The commits this checkout pins its libraries at (lib/wolfssl, "
                "lib/wolfssh, lib/lua, lib/zlib), or the ones their trees are at, changed since "
                "CMake last ran here:\n"
                "  then: ${then}\n  now:  ${now}\n"
                "Build again: CMake runs first and checks each library's tree against its pin.")
        endif()
    endif()
endif()
