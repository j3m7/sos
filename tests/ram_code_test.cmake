# Tests cmake/ram-code.cmake, with a file of symbols for the ELF and a script for nm:
#   cmake -DROOT=<repository> -DWORK=<directory for files> -P ram_code_test.cmake

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
# As nm: it shows the marks of code only when asked.
file(WRITE "${WORK}/nm" "#!/bin/sh\n[ \"$1\" = --special-syms ] && exec cat \"$2\"\nexit 1\n")
file(CHMOD "${WORK}/nm" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)

# check(<name> <symbols> <a part of the error, or "" when it passes>)
function(check name symbols want)
    file(WRITE "${WORK}/elf" "${symbols}")
    file(WRITE "${WORK}/bin" "")
    execute_process(COMMAND ${CMAKE_COMMAND} "-DNM=${WORK}/nm" "-DELF=${WORK}/elf"
                            "-DREMOVE=${WORK}/elf;${WORK}/bin" -P ${ROOT}/cmake/ram-code.cmake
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

set(main "10000000 T _start\n10000000 t $t\n10001000 T main\n")
set(edges "20000120 D __ram_code_start\n20002800 T __core1_reads_data\n")
set(slots "20000120 D irq_handler_chain_slots\n20000180 t $t\n")
set(boot2 "200001a0 d boot2_copyout\n")
set(good "${main}${edges}${slots}${boot2}200002a0 t $t\n200027fc t $t.12\n")

check("all in place" "${good}" "")
check("data and flash elsewhere" "${good}20003000 b buffer\n20003000 b $d\n20003004 b boot2_copyout_valid\n10002000 t $t\n" "")
check("code after it" "${good}20002800 t $t\n" "code at 0x20002800")
check("code before it" "${good}20000110 t $t\n" "code at 0x20000110")
check("code on core 0's stack" "${good}20080000 t $t.3\n" "code at 0x20080000")
check("Arm code" "${good}20003000 t $a\n" "code at 0x20003000")
check("boot2 in .bss" "${main}${edges}${slots}2000c3a0 b boot2_copyout\n" "boot2_copyout at 0x2000c3a0")
check("the slots in .data" "${main}${edges}${boot2}200002a0 t $t\n20002d7c D irq_handler_chain_slots\n"
      "irq_handler_chain_slots at 0x20002d7c")
check("boot2 renamed" "${main}${edges}${slots}" "has the SDK renamed it?")
check("the slots renamed" "${main}${edges}${boot2}200002a0 t $t\n" "has the SDK renamed it?")
check("no marks" "${main}${edges}${boot2}20000120 D irq_handler_chain_slots\n" "no marks of code")
check("no edge" "${main}${slots}${boot2}" "has no __ram_code_start")
check("no symbols" "" "can't be read")
