# Does privileged code on core 1 keep off the double coprocessor (docs/design/script-box.md §5)? The
# scripts and programs, without privilege, have it to themselves, with an operation perhaps half done when an
# interrupt or one of their calls comes, and could read what was left in it: the runner, the switch, the tick, the fault handler and the pause
# for a flash write must then compute no doubles. Run after every link of sos for the Plus 2 W.
#
#   cmake -DNM=<nm> -DOBJECTS=<file: the objects, one a line> [-DREMOVE=<files to delete on failure>]
#         [-DALSO=<objects that must be among them, besides the ones every image has>]
#         -P core1-doubles.cmake
#
# What is read is each object's undefined names: the compiler makes every double operation a call
# (the floating point unit has single precision only), and the SDK answers those calls with the
# coprocessor. A whole object is held to the rule, also where only part of it runs on core 1.

foreach(v NM OBJECTS)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "core1-doubles.cmake: ${v} is not set")
    endif()
endforeach()

function(fail why)
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    message(FATAL_ERROR "Privileged code on core 1 would use doubles: ${why}\nScripts and programs have the "
            "double coprocessor to themselves (docs/design/script-box.md §5): compute it another way, or on "
            "core 0. The outputs were deleted, so the next build links again.")
endfunction()

# SOS's own, then the SDK's: the launch and the pause of core 1, the flash write that asks for it, the time, and the cache's clearing.
set(held "/src/core/(core1|core1_user|core1_user_plan|core1_places|core1_regions|core1_turns|core1_tick|core1_box|core1_box_frame|core1_box_sau|core1_clear|core1_wait|core1_mpu|memguard|meter|mpu|fault|fault_rule|loopwake)\\.c\\.o$")
set(held "${held}|/src/native/(run_core1|run_call|load|box_check)\\.c\\.o$|/pico_multicore/multicore\\.c\\.o$|/pico_flash/flash\\.c\\.o$|/hardware_timer/timer\\.c\\.o$|/hardware_xip_cache/xip_cache\\.c\\.o$")
set(needed core1.c.o core1_tick.c.o core1_mpu.c.o memguard.c.o mpu.c.o fault.c.o loopwake.c.o multicore.c.o flash.c.o timer.c.o xip_cache.c.o ${ALSO})

file(STRINGS "${OBJECTS}" objects)
set(seen "")
foreach(o IN LISTS objects)
    if (NOT o MATCHES "${held}")
        continue()
    endif()
    get_filename_component(name "${o}" NAME)
    list(APPEND seen "${name}")
    execute_process(COMMAND "${NM}" -u "${o}" OUTPUT_VARIABLE names ERROR_VARIABLE error
                    RESULT_VARIABLE status)
    if (NOT status EQUAL 0)
        fail("${o} can't be read (${NM}: ${status} ${error})")
    endif()
    # __aeabi_dadd and its kind, the conversions to and from a double, and the comparisons.
    string(REGEX MATCH " U ((__wrap_)?__aeabi_(d[a-z0-9]+|[a-z0-9]+2d|cd[a-z]+))\n" found "${names}")
    if (found)
        fail("${name} calls ${CMAKE_MATCH_1}")
    endif()
endforeach()
foreach(n IN LISTS needed)
    if (NOT n IN_LIST seen)
        fail("${n} isn't among the objects, so nothing says what it does (was it renamed?)")
    endif()
endforeach()
