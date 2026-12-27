# cmake/image-fits.cmake (#412), with images of exact sizes: one at the limit passes, one byte
# more fails and deletes the outputs it is given, LIMIT replaces the limit, and a store added
# to the layout moves it. ctest image_fits:
#   cmake -DROOT=<checkout> -DWORK=<scratch dir> -P image_fits_test.cmake

set(script "${ROOT}/cmake/image-fits.cmake")
set(layout "${ROOT}/src/core/flashlayout.h")
set(flash 4194304)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
set(failed 0)

# image <file> <bytes>: a file of exactly that many bytes.
function(image file bytes)
    string(REPEAT "x" ${bytes} data)
    file(WRITE "${file}" "${data}")
endfunction()

# check <want: PASS|FAIL> <what> <args...>
function(check want what)
    execute_process(COMMAND ${CMAKE_COMMAND} ${ARGN} -P "${script}"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if ((want STREQUAL "PASS" AND NOT rc EQUAL 0) OR (want STREQUAL "FAIL" AND rc EQUAL 0))
        message("FAIL: ${what}: exit ${rc}\n${err}")
        math(EXPR n "${failed} + 1")
        set(failed ${n} PARENT_SCOPE)
    endif()
    set(last_err "${err}" PARENT_SCOPE)
endfunction()

# The layout has 7 stores today: the limit is flash - 7 sectors. Rather than repeat the count,
# read it the way the script does: a layout with one store more moves the limit a sector down.
file(READ "${layout}" text)
string(REGEX MATCHALL "FLASHLAYOUT_SECTOR_FROM_END\\(([0-9]+)\\)" all "${text}")
set(stores 0)
foreach(u IN LISTS all)
    string(REGEX REPLACE ".*\\(([0-9]+)\\)" "\\1" k "${u}")
    if (k GREATER stores)
        set(stores ${k})
    endif()
endforeach()
if (stores LESS 7)     # keys, config B and A, root secret, failcount, history, host key copy (#410)
    message(FATAL_ERROR "image_fits: only ${stores} stores read from ${layout}")
endif()
math(EXPR limit "${flash} - ${stores} * 4096")
math(EXPR over "${limit} + 1")

# sized <file> <bytes>: a file of that size without building it in memory (sparse).
function(sized file bytes)
    execute_process(COMMAND truncate -s ${bytes} "${file}" RESULT_VARIABLE rc)
    if (NOT rc EQUAL 0)
        message(FATAL_ERROR "truncate failed")
    endif()
endfunction()
sized("${WORK}/at.bin" ${limit})
sized("${WORK}/over.bin" ${over})

check(PASS "an image that ends at the lowest store"
      -DBIN=${WORK}/at.bin -DFLASH_BYTES=${flash} -DLAYOUT=${layout})
if (NOT last_err MATCHES "image: [0-9]+ KB of [0-9]+ KB before the flash stores")
    message("FAIL: no headroom line: ${last_err}")
    math(EXPR failed "${failed} + 1")
endif()

image("${WORK}/sos.elf" 10)
check(FAIL "one byte into the lowest store"
      -DBIN=${WORK}/over.bin -DFLASH_BYTES=${flash} -DLAYOUT=${layout} -DREMOVE=${WORK}/sos.elf)
if (NOT last_err MATCHES "The image is too large")
    message("FAIL: the refusal doesn't say why: ${last_err}")
    math(EXPR failed "${failed} + 1")
endif()
if (EXISTS "${WORK}/sos.elf")
    message("FAIL: the outputs weren't deleted")
    math(EXPR failed "${failed} + 1")
endif()

image("${WORK}/small.bin" 100)
check(FAIL "LIMIT shrinks the limit"
      -DBIN=${WORK}/small.bin -DFLASH_BYTES=${flash} -DLAYOUT=${layout} -DLIMIT=99)
check(PASS "the flash size as the board header writes it"
      -DBIN=${WORK}/small.bin "-DFLASH_BYTES=(4 * 1024 * 1024)" -DLAYOUT=${layout})

# A layout with a store below the lowest: the image at the old limit no longer fits.
math(EXPR more "${stores} + 1")
file(WRITE "${WORK}/layout.h" "${text}\n#define FLASHLAYOUT_NEW_OFFSET FLASHLAYOUT_SECTOR_FROM_END(${more})\n")
check(FAIL "a new store moves the limit"
      -DBIN=${WORK}/at.bin -DFLASH_BYTES=${flash} -DLAYOUT=${WORK}/layout.h)
check(FAIL "no store in the layout"
      -DBIN=${WORK}/small.bin -DFLASH_BYTES=${flash} -DLAYOUT=${WORK}/small.bin)

# Update slots (src/core/slots_16mb.h, slots_4mb.h): the limit where the build names them.
set(slots "${ROOT}/src/core/slots_16mb.h")
set(small_slots "${ROOT}/src/core/slots_4mb.h")
sized("${WORK}/slot.bin" 4194304)
sized("${WORK}/slot-over.bin" 4194305)
check(PASS "an image that fills a slot"
      -DBIN=${WORK}/slot.bin -DFLASH_BYTES=16777216 -DLAYOUT=${layout} -DSLOTS=${slots})
image("${WORK}/sos.elf" 10)
check(FAIL "one byte more than a slot" -DBIN=${WORK}/slot-over.bin -DFLASH_BYTES=16777216
      -DLAYOUT=${layout} -DSLOTS=${slots} -DREMOVE=${WORK}/sos.elf)
if (NOT last_err MATCHES "slot holds" OR EXISTS "${WORK}/sos.elf")
    message("FAIL: the slot's refusal, or its outputs: ${last_err}")
    math(EXPR failed "${failed} + 1")
endif()
sized("${WORK}/slot4.bin" 2064384)
sized("${WORK}/slot4-over.bin" 2064385)
check(PASS "an image that fills a slot of a 4 MB flash"
      -DBIN=${WORK}/slot4.bin -DFLASH_BYTES=${flash} -DLAYOUT=${layout} -DSLOTS=${small_slots})
check(FAIL "one byte more"
      -DBIN=${WORK}/slot4-over.bin -DFLASH_BYTES=${flash} -DLAYOUT=${layout} -DSLOTS=${small_slots})
check(PASS "the same without slots"
      -DBIN=${WORK}/slot4-over.bin -DFLASH_BYTES=${flash} -DLAYOUT=${layout})
image("${WORK}/sos.elf" 10)
check(FAIL "an image without its update record" -DBIN=${WORK}/small.bin -DFLASH_BYTES=${flash}
      -DLAYOUT=${layout} -DSLOTS=${small_slots} -DRECORD=SOS-UPDATE=b/ -DREMOVE=${WORK}/sos.elf)
if (EXISTS "${WORK}/sos.elf")
    message("FAIL: without a record: the outputs weren't deleted")
    math(EXPR failed "${failed} + 1")
endif()
file(WRITE "${WORK}/record.bin" "some code SOS-UPDATE=b/c/1")
check(PASS "an image with it" -DBIN=${WORK}/record.bin -DFLASH_BYTES=${flash}
      -DLAYOUT=${layout} -DSLOTS=${small_slots} -DRECORD=SOS-UPDATE=b/)
check(FAIL "no SLOT_SIZE in the file"
      -DBIN=${WORK}/small.bin -DFLASH_BYTES=16777216 -DLAYOUT=${layout} -DSLOTS=${layout})

file(REMOVE_RECURSE "${WORK}")
if (failed)
    message(FATAL_ERROR "image_fits: ${failed} failed")
endif()
message("image_fits: all passed (limit ${limit} with ${stores} stores)")
