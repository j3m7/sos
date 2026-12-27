# The update slots are where src/core/slots_16mb.h and slots_4mb.h say, in the partition tables
# (tools/slots.json, slots-4mb.json) and in tools/flash.sh (what it writes and blanks). ctest slots_agree:
#   cmake -DROOT=<checkout> -P slots_test.cmake

file(READ "${ROOT}/tools/flash.sh" sh)

function(agree header table)
    file(READ "${ROOT}/src/core/${header}" text)
    foreach(n SLOT_SIZE SLOT_A_OFFSET SLOT_B_OFFSET UPDRUN_FIRST_OFFSET)
        if (NOT text MATCHES "#define ${n} +(0x[0-9a-fA-F]+)u")
            message(FATAL_ERROR "slots: no ${n} in ${header}")
        endif()
        math(EXPR ${n} "${CMAKE_MATCH_1}")
    endforeach()

    file(READ "${ROOT}/tools/${table}" json)
    foreach(i 0 1)
        foreach(k start size)
            string(JSON v GET "${json}" partitions ${i} ${k})
            string(REGEX REPLACE "K$" "" v "${v}")
            math(EXPR ${k}${i} "${v} * 1024")
        endforeach()
        # No family: the ROM then refuses a .uf2 (docs/design/ota.md §9).
        string(JSON families LENGTH "${json}" partitions ${i} families)
        if (families)
            message(FATAL_ERROR "slots: partition ${i} of ${table} accepts a .uf2")
        endif()
    endforeach()
    if (NOT start0 EQUAL SLOT_A_OFFSET OR NOT start1 EQUAL SLOT_B_OFFSET OR
            NOT size0 EQUAL SLOT_SIZE OR NOT size1 EQUAL SLOT_SIZE)
        message(FATAL_ERROR "slots: ${table} has ${start0}+${size0} and ${start1}+${size1}")
    endif()

    math(EXPR a "${SLOT_A_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
    math(EXPR b "0x10000000 + ${SLOT_B_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
    math(EXPR kept "0x10000000 + ${UPDRUN_FIRST_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
    string(FIND "${sh}" "slots='${table} ${a} ${b} ${kept}'" at)
    if (at EQUAL -1)
        message(FATAL_ERROR "slots: flash.sh doesn't have: ${table} ${a} ${b} ${kept}")
    endif()
endfunction()

agree(slots_16mb.h slots.json)
agree(slots_4mb.h slots-4mb.json)
message("slots: the headers, the partition tables and flash.sh agree")
