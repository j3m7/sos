# Is `core1 box` or `core1 user` in an image that isn't a test build? Their programs try to break
# the memory protection (src/native/box_progs.c, box_user.c), and nobody but a developer may start
# them. Run after every link of sos
# without SOS_TEST_COMMANDS.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> [-DREMOVE=<files to delete on failure>] -P no-box.cmake

foreach(v NM ELF)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "no-box.cmake: ${v} is not set")
    endif()
endforeach()

execute_process(COMMAND "${NM}" "${ELF}" OUTPUT_VARIABLE symbols ERROR_VARIABLE error
                RESULT_VARIABLE status)
if (NOT status EQUAL 0 OR NOT symbols MATCHES " [Tt] main\n")
    set(why "its symbols can't be read (${NM}: ${status} ${error})")
else()
    string(REGEX MATCH " (box_p_[a-z_0-9]+|box_progs|box_command|__start_box_programs|box_u_[a-z_0-9]+|box_user_[a-z_]+)\n" found
           "${symbols}")
    if (NOT found)
        return()
    endif()
    set(why "it has ${CMAKE_MATCH_1}")
endif()
foreach(f IN LISTS REMOVE)
    file(REMOVE "${f}")
endforeach()
message(FATAL_ERROR "The test programs of `core1 box` in an image that isn't a test build? ${why}. "
        "The outputs were deleted, so the next build links again.")
