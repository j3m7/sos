# load_fix() and link_fix() run in the box, where they can reach the native program's memory and themselves, nothing else: their objects must ask
# for no symbol, hold no address (its own neither: it is linked elsewhere) and have no data. With each
# optimisation a build may use, and the stack protector the firmware has.
#   cmake -DGCC=<arm-none-eabi-gcc> -DROOT=<repository> -DWORK=<directory for files> -P native_fix_alone.cmake
file(MAKE_DIRECTORY "${WORK}")
string(REGEX REPLACE "gcc$" "nm" nm "${GCC}")
string(REGEX REPLACE "gcc$" "size" size "${GCC}")
string(REGEX REPLACE "gcc$" "objdump" objdump "${GCC}")
foreach (source load_fix link_fix)
foreach (level -O0 -Og -Os -O2 -O3)
    set(object "${WORK}/${source}${level}.o")
    execute_process(COMMAND ${GCC} -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp ${level} -fstack-protector-strong -finstrument-functions
                            -DPICO_ON_DEVICE=1 -I${ROOT}/src
                            -c ${ROOT}/src/native/${source}.c -o ${object} COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND ${nm} --undefined-only ${object} OUTPUT_VARIABLE asks COMMAND_ERROR_IS_FATAL ANY)
    if (NOT asks STREQUAL "")
        message(SEND_ERROR "${source}() at ${level} needs what it can't reach: ${asks}")
    endif()
    execute_process(COMMAND ${objdump} -r -j native_fix ${object} OUTPUT_VARIABLE relocs
                    COMMAND_ERROR_IS_FATAL ANY)
    if (relocs MATCHES "R_ARM")
        message(SEND_ERROR "${source}() at ${level} holds an address: ${relocs}")
    endif()
    execute_process(COMMAND ${size} -A ${object} OUTPUT_VARIABLE sections COMMAND_ERROR_IS_FATAL ANY)
    if (NOT sections MATCHES "native_fix +[1-9]")
        message(SEND_ERROR "${source}() at ${level} isn't in its section: ${sections}")
    endif()
    string(REGEX REPLACE ".*native_fix +([0-9]+).*" "\\1" bytes "${sections}")
    math(EXPR over "${bytes} % 32")
    if (NOT over EQUAL 0)                   # the two share a region, which the last one ends
        message(SEND_ERROR "${source}() at ${level} ends ${over} bytes past a multiple of 32")
    endif()
    string(REGEX MATCHALL "\\.(text|data|bss|rodata)[^ ]* +[1-9][0-9]*" others "${sections}")
    if (others)
        message(SEND_ERROR "${source}() at ${level} has a part outside its section: ${others}")
    endif()
endforeach()
endforeach()
