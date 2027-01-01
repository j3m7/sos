# Is the Plus 2 W's hot code where the linker script puts it (docs/design/code-placement.md)? Run
# after every link of sos for that board.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> -DLIST=<default_text_excludes.incl>
#         [-DREMOVE=<files to delete on failure>] -P hot-code.cmake
#
# A line of the list that no longer matches its function (the file renamed, the function moved to
# another) drops it from its group without a word from the linker. So a listed function with a copy
# anywhere outside its group, in flash or in RAM, is an error. One that isn't in the image is only
# named: a build without Lua has none of Lua's, and the compiler may have put a function into its
# callers. So is one marked "shared" that has no copy in the group: other files have a function of
# that name, which this can't tell from it.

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
        if (NOT line MATCHES "\\.o\\(" AND NOT line MATCHES "\\(\\.(text|rodata)")
            continue()                      # a comment, an empty line, or the line for all other code
        endif()
        if (group STREQUAL "" AND line MATCHES "^\\*(libm\\.a:|aes\\.c\\.o|thumb2-aes-asm_c\\.c\\.o|libmicropython\\.a:|/src/python/py_\\*\\.c\\.o)")
            continue()                      # kept out of RAM, or Python, last: not hot, after the groups
        endif()
        if (line MATCHES "\\(\\.(text|rodata)\\.([A-Za-z0-9_]+) \\.(text|rodata)\\.([A-Za-z0-9_]+)\\.\\*\\)"
                AND CMAKE_MATCH_1 STREQUAL CMAKE_MATCH_3 AND CMAKE_MATCH_2 STREQUAL CMAKE_MATCH_4)
            set(name ${CMAKE_MATCH_2})
        elseif (line MATCHES "\\*libc_a-([a-z0-9]+)\\*\\.o\\(")
            set(name ${CMAKE_MATCH_1})
        else()
            fail("a line that isn't understood: ${line}")
        endif()
        if (group STREQUAL "")
            fail("${name} is listed outside the groups")
        endif()
        math(EXPR count "${count} + 1")
        # Every copy counts, the compiler's parts (.part.0, .isra.0) included: a stub in the group
        # with the function itself elsewhere is no use. (.cold parts stay with the cold code.)
        string(REGEX MATCHALL "[0-9a-f]+ [TtWwRrDd] ${name}(\\.[a-z_]+\\.[0-9]+)*\n" copies "${symbols}")
        set(in 0)
        set(out 0)
        foreach(copy IN LISTS copies)
            string(REGEX MATCH "^[0-9a-f]+" at "${copy}")
            math(EXPR at "0x${at}")
            if (at GREATER_EQUAL start AND at LESS end)
                math(EXPR in "${in} + 1")
            else()
                math(EXPR out "${out} + 1")
            endif()
        endforeach()
        if (out GREATER 0 AND NOT line MATCHES "/\\* shared \\*/")
            list(APPEND outside "${name} (${group})")
        elseif (in EQUAL 0)
            list(APPEND absent ${name})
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
    message("hot code: ${missing} of them aren't in this image, or shared and not in the group: ${absent}")
endif()
