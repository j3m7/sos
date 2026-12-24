# Tests cmake/no-box.cmake, with a file of symbols for the ELF and `cat` for nm:
#   cmake -DROOT=<repository> -DWORK=<directory for files> -P no_box_test.cmake

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# check(<name> <symbols> <a part of the error, or "" when it passes>)
function(check name symbols want)
    file(WRITE "${WORK}/elf" "${symbols}")
    execute_process(COMMAND ${CMAKE_COMMAND} -DNM=cat "-DELF=${WORK}/elf" "-DREMOVE=${WORK}/elf"
                            -P ${ROOT}/cmake/no-box.cmake
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    string(REGEX REPLACE "[ \n]+" " " out "${out}")
    if (want STREQUAL "")
        if (NOT rc EQUAL 0 OR NOT EXISTS "${WORK}/elf")
            message(SEND_ERROR "${name}: refused: ${out}")
        endif()
        return()
    endif()
    string(FIND "${out}" "${want}" at)
    if (rc EQUAL 0 OR at LESS 0 OR EXISTS "${WORK}/elf")
        message(SEND_ERROR "${name}: exit ${rc}, not \"${want}\", or an output is left: ${out}")
    endif()
endfunction()

set(image "10000000 T _start\n10001000 T main\n10002000 T toolbox_command\n10002010 t box_regions\n")
check("a release" "${image}" "")
foreach(s box_p_hello box_p_rd_core0 box_progs box_command __start_box_programs)
    check("${s}" "${image}10003000 T ${s}\n" "it has ${s}.")
endforeach()
check("no symbols" "" "can't be read")

# The names it looks for are the ones in the sources.
foreach(pair "box.c|void box_command(" "box_progs.c|const box_prog_t box_progs[]"
        "box_progs.c|.global box_p_" "box_progs.h|__start_box_programs[]")
    string(REGEX MATCH "^(.*)\\|(.*)$" ignored "${pair}")
    file(READ "${ROOT}/src/native/${CMAKE_MATCH_1}" text)
    string(FIND "${text}" "${CMAKE_MATCH_2}" at)
    if (at LESS 0)
        message(SEND_ERROR "src/native/${CMAKE_MATCH_1} has no \"${CMAKE_MATCH_2}\"")
    endif()
endforeach()
