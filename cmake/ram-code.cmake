# Is all the code in RAM between __ram_code_start and __core1_reads_data
# (config/ld/section_default_data.incl, docs/design/core0-mpu.md §4)? Run after every link of sos.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> [-DREMOVE=<files to delete on failure>] -P ram-code.cmake
#
# The assembler marks where code begins with a symbol $t, which nm shows with --special-syms. The
# SDK's boot2_copyout has no such mark, since it holds code only once the board runs: it is looked
# for by name. A new version of the SDK may rename or move either piece the linker script names.

foreach(v NM ELF)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "ram-code.cmake: ${v} is not set")
    endif()
endforeach()

function(fail why)
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    message(FATAL_ERROR "Code in RAM outside its place: ${why}\nSee config/ld/section_default_data.incl. "
            "The outputs were deleted, so the next build links again.")
endfunction()

execute_process(COMMAND "${NM}" --special-syms "${ELF}" OUTPUT_VARIABLE symbols ERROR_VARIABLE error
                RESULT_VARIABLE status)
if (NOT status EQUAL 0 OR NOT symbols MATCHES " [Tt] main\n")
    fail("the image's symbols can't be read (${NM}: ${status} ${error})")
endif()
set(symbols "\n${symbols}")
foreach(edge __ram_code_start __core1_reads_data)
    if (NOT symbols MATCHES "\n([0-9a-f]+) [A-Za-z] ${edge}\n")
        fail("the image has no ${edge}")
    endif()
    math(EXPR ${edge} "0x${CMAKE_MATCH_1}")
endforeach()

# SRAM, core 0's stack with it: 0x20000000 to 0x20082000.
string(REGEX MATCHALL "\n200[0-9a-f]+ [A-Za-z] (\\$[at]|boot2_copyout|irq_handler_chain_slots)[^\n]*" rows "${symbols}")
set(bad "")
set(marks 0)
set(boot2 0)
set(slots 0)
foreach(row IN LISTS rows)
    string(REGEX MATCH "^\n([0-9a-f]+) [A-Za-z] (.*)$" m "${row}")
    set(hex "${CMAKE_MATCH_1}")
    set(name "${CMAKE_MATCH_2}")
    math(EXPR at "0x${hex}")
    if (name STREQUAL "boot2_copyout")
        set(boot2 1)
    elseif (name STREQUAL "irq_handler_chain_slots")
        set(slots 1)
    elseif (NOT name MATCHES "^\\$")     # a longer name: boot2_copyout_valid
        continue()
    else()
        math(EXPR marks "${marks} + 1")
        set(name "code")
    endif()
    if (at LESS __ram_code_start OR NOT at LESS __core1_reads_data)
        string(APPEND bad "\n  ${name} at 0x${hex}")
    endif()
endforeach()
if (bad)
    fail("${bad}\nThe map file names the object.")
endif()
if (marks EQUAL 0)
    fail("nm shows no marks of code (\$t) in RAM: has its form changed?")
endif()
if (NOT boot2 OR NOT slots)
    fail("boot2_copyout or irq_handler_chain_slots isn't in the image: has the SDK renamed it?")
endif()
