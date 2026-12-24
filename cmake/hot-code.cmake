# Is the Plus 2 W's hot code where the linker script puts it (docs/design/code-placement.md)? Run
# after every link of sos for that board.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> -DLIST=<default_text_excludes.incl>
#         [-DREMOVE=<files to delete on failure>] -P hot-code.cmake
#
# A line of the list that no longer matches its function (the file renamed, the function moved to
# another) drops it from its group without a word from the linker. So each listed function must
# have a copy inside its group: one that is only elsewhere in flash, or in RAM, is an error. One
# that isn't in the image at all is only named: a build without Lua has none of Lua's, and the
# compiler may have put a function into its callers.

foreach(v NM ELF LIST)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "hot-code.cmake: ${v} is not set")
    endif()
endforeach()

function(fail why)
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    message(FATAL_ERROR "The hot code isn't in its groups: ${why}. The list is ${LIST}; what to do "
            "is in docs/design/code-placement.md. The outputs were deleted, so the next build "
            "links again.")
endfunction()

execute_process(COMMAND "${NM}" "${ELF}" OUTPUT_VARIABLE symbols ERROR_VARIABLE error
                RESULT_VARIABLE status)
if (NOT status EQUAL 0 OR NOT symbols MATCHES " [Tt] main\n")
    fail("the image's symbols can't be read (${NM}: ${status} ${error})")
endif()
set(symbols "\n${symbols}")

file(STRINGS "${LIST}" lines)
set(group "")
set(count 0)
set(absent "")
set(outside "")
set(sizes "")
foreach(line IN LISTS lines)
    if (line MATCHES "^sos_hot_([a-z]+)_start = ")
        set(group ${CMAKE_MATCH_1})
        foreach(edge start end)
            if (NOT symbols MATCHES "\n([0-9a-f]+) [A-Za-z] sos_hot_${group}_${edge}\n")
                fail("the image has no sos_hot_${group}_${edge}: it was linked without the list")
            endif()
            math(EXPR ${edge} "0x${CMAKE_MATCH_1}")
        endforeach()
        math(EXPR size "${end} - ${start}")
        string(APPEND sizes ", ${group} ${size} bytes")
    elseif (line MATCHES "^sos_hot_[a-z]+_end = ")
        set(group "")
    else()
        set(name "")
        if (line MATCHES "\\(\\.text\\.([A-Za-z0-9_]+) ")
            set(name ${CMAKE_MATCH_1})
        elseif (line MATCHES "libc_a-([a-z0-9]+)\\*")
            set(name ${CMAKE_MATCH_1})
        endif()
        if (name STREQUAL "")
            continue()
        endif()
        if (group STREQUAL "")
            fail("${name} is listed outside the groups")
        endif()
        math(EXPR count "${count} + 1")
        string(REGEX MATCHALL "\n[0-9a-f]+ [TtWw] ${name}(\\.[a-z]+\\.[0-9]+)*\n" copies "${symbols}")
        if (NOT copies)
            list(APPEND absent ${name})
            continue()
        endif()
        set(inside FALSE)
        foreach(copy IN LISTS copies)
            string(REGEX MATCH "[0-9a-f]+" at "${copy}")
            math(EXPR at "0x${at}")
            if (at GREATER_EQUAL start AND at LESS end)
                set(inside TRUE)
            endif()
        endforeach()
        if (NOT inside)
            list(APPEND outside "${name} (${group})")
        endif()
    endif()
endforeach()

if (count EQUAL 0)
    fail("no function found in the list")
endif()
if (outside)
    list(JOIN outside ", " outside)
    fail("outside its group: ${outside}")
endif()
list(LENGTH absent missing)
message("hot code: ${count} functions listed${sizes}")
if (missing)
    list(JOIN absent " " absent)
    message("hot code: ${missing} of them aren't in this image: ${absent}")
endif()
