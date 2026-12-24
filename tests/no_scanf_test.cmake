# Tests cmake/no-scanf.cmake, with a file of symbols for the ELF and `cat` for nm:
#   cmake -DROOT=<repository> -DWORK=<directory for files> -P no_scanf_test.cmake

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# check(<name> <symbols> <a part of the error, or "" when it passes> [<nm>])
function(check name symbols want)
    set(nm cat)
    if (ARGC GREATER 3)
        set(nm "${ARGV3}")
    endif()
    file(WRITE "${WORK}/elf" "${symbols}")
    file(WRITE "${WORK}/bin" "")
    execute_process(COMMAND ${CMAKE_COMMAND} "-DNM=${nm}" "-DELF=${WORK}/elf"
                            "-DREMOVE=${WORK}/elf;${WORK}/bin" -P ${ROOT}/cmake/no-scanf.cmake
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    string(REGEX REPLACE "[ \n]+" " " out "${out}")
    if (want STREQUAL "")
        if (NOT rc EQUAL 0 OR NOT EXISTS "${WORK}/elf" OR NOT EXISTS "${WORK}/bin")
            message(SEND_ERROR "${name}: refused: ${out}")
        endif()
        return()
    endif()
    string(FIND "${out}" "${want}" at)
    if (rc EQUAL 0 OR at LESS 0)
        message(SEND_ERROR "${name}: exit ${rc}, not \"${want}\": ${out}")
    endif()
    if (EXISTS "${WORK}/elf" OR EXISTS "${WORK}/bin")
        message(SEND_ERROR "${name}: an output is left")
    endif()
endfunction()

set(image "10000000 T _start\n10001000 T main\n10002000 T _svfprintf_r\n")
check("no scanf" "${image}" "")
check("names like it" "${image}10003000 T my_scanf_r\n10003010 t scanf_notes\n" "")
foreach(engine __ssvfscanf_r __svfscanf_r __ssvfiscanf_r __svfiscanf_r __ssvfwscanf_r
        __svfwscanf_r __ssvfiwscanf_r __svfiwscanf_r)
    check("${engine}" "${image}10003000 T ${engine}\n" "it has ${engine}.")
endforeach()
check("first of all" "10000000 T __ssvfscanf_r\n${image}" "it has __ssvfscanf_r.")
check("no symbols" "" "can't be read")
check("an nm that fails" "${image}" "can't be read" false)
check("no such nm" "${image}" "can't be read" "${WORK}/none")
