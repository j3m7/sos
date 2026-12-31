# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Is what a script's call and wait go through on core 1 in RAM (core/core1_statics.h, CORE1_FAST)? From flash each request
# took a fifth longer (docs/design/scripts-beside-programs.md §10), and nothing else shows it. Run after every link of sos
# for the Plus 2 W. It holds these four files to it, not what they call: the clock and the wake (time_us_64(), loop_wake())
# are in flash, and what a change of turns needs is too.
#   cmake -DOBJDUMP=<objdump> -DOBJECTS=<file: the objects, one a line> [-DREMOVE=<files to delete on failure>] -P core1-fast.cmake
#
# Every function of these files is in RAM but the ones named here: a start, an end, core 0's, and the script's own way to a call.
set(flash_core1_turns first ended put_on_stack core1_place_pause core1_place_table core1_place_used core1_places_leave)
set(flash_core1_user call tick_done leave core1_user_end_text core1_user_now core1_user_sleep core1_user_line core1_user_wake
    core1_user_ask core1_user_room core1_user_table core1_user_stack_peak core1_user_entry core1_user_priv core1_user_vars core1_user_var statics_of run tick_enter wait_for_line stack_of span)
set(flash_core1_box ring_entry box_leave rung box_ring_init box_ring_listen box_ring box_ring_own box_doubles box_doubles_new
    box_faults_ok box_switch_init)
set(flash_core1_box_frame)

function(fail why)
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    message(FATAL_ERROR "Core 1's runner must be in RAM: ${why}\nMark it CORE1_FAST, or name it in cmake/core1-fast.cmake "
            "when no call or wait of a script goes through it. The outputs were deleted, so the next build links again.")
endfunction()

file(STRINGS "${OBJECTS}" objects)
foreach (file core1_turns core1_user core1_box core1_box_frame)
    set(mine ${objects})
    list(FILTER mine INCLUDE REGEX "/src/core/${file}\\.c\\.o$")
    list(LENGTH mine n)
    if (NOT n EQUAL 1)
        fail("${n} objects of ${file}.c in the build")
    endif()
    execute_process(COMMAND "${OBJDUMP}" -h "${mine}" OUTPUT_VARIABLE sections RESULT_VARIABLE bad)
    if (bad OR NOT sections MATCHES " \\.time_critical\\.")
        fail("nothing of ${file}.c is in RAM")
    endif()
    string(REGEX MATCHALL " \\.text[^ ]* +[0-9a-f]+" found "${sections}")
    foreach (s ${found})
        if (s MATCHES "^ \\.text\\.?([^ ]*) +0*([0-9a-f]+)$" AND CMAKE_MATCH_2 AND NOT CMAKE_MATCH_2 STREQUAL "0")
            string(REGEX REPLACE "\\..*" "" name "${CMAKE_MATCH_1}")        # .isra, .part
            if (NOT name IN_LIST flash_${file})
                fail("${name}() of ${file}.c is in flash")
            endif()
        endif()
    endforeach()
endforeach()
