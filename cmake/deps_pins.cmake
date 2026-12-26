# The commits this checkout pins its submodule libraries at (lib/wolfssl, lib/wolfssh, lib/lua,
# lib/zlib), for cmake/deps.cmake, which says what they are for.
#
# Included: defines sos_deps_pins(). Run as a script at every build (the sos_deps_pins target
# cmake/deps.cmake adds):
#
#   cmake -DTOP=<checkout> -DRECORD=<build dir>/sos-deps.pins -P cmake/deps_pins.cmake
#
# compares the pins with the ones CMake resolved the libraries' trees from, in RECORD. CMake
# only runs again by itself when one of its own files changes, and a commit can move a pin and
# touch none: the build would go on compiling the tree of the pin before. When they differ the
# script writes the new pins to RECORD, which CMake depends on, and fails: the next build runs
# CMake first. With -DUPDATE=ON it writes them and doesn't fail: `just build` and `just flash`
# run that before they build, so there the build that follows a moved pin is the one that runs
# CMake.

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

if (CMAKE_SCRIPT_MODE_FILE AND DEFINED RECORD)
    cmake_minimum_required(VERSION 3.13)
    sos_deps_pins(${TOP} now)
    set(then "")
    if (EXISTS ${RECORD})
        file(READ ${RECORD} then)
    endif()
    if (NOT "${now}" STREQUAL "${then}")
        file(WRITE ${RECORD} "${now}")
        if (NOT UPDATE)
            message(FATAL_ERROR "The commits this checkout pins its libraries at (lib/wolfssl, "
                "lib/wolfssh, lib/lua, lib/zlib) changed since CMake last ran here:\n"
                "  then: ${then}\n  now:  ${now}\n"
                "Build again: CMake runs first and takes each library at its new pin.")
        endif()
    endif()
endif()
