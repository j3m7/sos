# The update slots are where src/core/slot.h says, in tools/slots.json (the partition table) and in
# tools/flash.sh (what it writes and blanks, with the kept sector of updrun.h). ctest slots_agree:
#   cmake -DROOT=<checkout> -P slots_test.cmake

file(READ "${ROOT}/src/core/slot.h" header)
foreach(n SLOT_SIZE SLOT_A_OFFSET SLOT_B_OFFSET)
    if (NOT header MATCHES "#define ${n} +(0x[0-9a-fA-F]+)u")
        message(FATAL_ERROR "slots: no ${n} in slot.h")
    endif()
    math(EXPR ${n} "${CMAKE_MATCH_1}")
endforeach()

file(READ "${ROOT}/src/core/updrun.h" updrun)
if (NOT updrun MATCHES "#define UPDRUN_FIRST_OFFSET +(0x[0-9a-fA-F]+)u")
    message(FATAL_ERROR "slots: no UPDRUN_FIRST_OFFSET in updrun.h")
endif()
set(UPDRUN_FIRST_OFFSET ${CMAKE_MATCH_1})

file(READ "${ROOT}/tools/slots.json" json)
foreach(i 0 1)
    foreach(k start size)
        string(JSON v GET "${json}" partitions ${i} ${k})
        string(REGEX REPLACE "K$" "" v "${v}")
        math(EXPR ${k}${i} "${v} * 1024")
    endforeach()
    # No family: the ROM then refuses a .uf2 (docs/design/ota.md §9).
    string(JSON families LENGTH "${json}" partitions ${i} families)
    if (families)
        message(FATAL_ERROR "slots: partition ${i} accepts a .uf2")
    endif()
endforeach()
if (NOT start0 EQUAL SLOT_A_OFFSET OR NOT start1 EQUAL SLOT_B_OFFSET OR
        NOT size0 EQUAL SLOT_SIZE OR NOT size1 EQUAL SLOT_SIZE)
    message(FATAL_ERROR "slots: slots.json has ${start0}+${size0} and ${start1}+${size1}")
endif()

file(READ "${ROOT}/tools/flash.sh" sh)
math(EXPR a "${SLOT_A_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR b "0x10000000 + ${SLOT_B_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR b_end "${b} + 4096" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR kept "0x10000000 + ${UPDRUN_FIRST_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR kept_end "${kept} + 4096" OUTPUT_FORMAT HEXADECIMAL)
foreach(text "head -c \$((${a} - table))" "picotool erase -r ${b} ${b_end} "
        "picotool erase -r ${kept} ${kept_end} ")
    string(FIND "${sh}" "${text}" at)
    if (at EQUAL -1)
        message(FATAL_ERROR "slots: flash.sh doesn't have: ${text}")
    endif()
endforeach()
message("slots: slot.h, updrun.h, slots.json and flash.sh agree")
