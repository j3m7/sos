# Does the code of a script's task on core 1 keep to the RAM it may have (docs/design/script-box.md
# §4)? Such a task is to run without privilege, and then reaches only the statics core 1 writes
# (.core1_statics) and the span it may read (.core1_reads with the code in RAM,
# config/ld/section_default_data.incl). Run after every link of sos for the Plus 2 W.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> -DMAP=<the linker's map> -DOBJECTS=<file: the objects, one a line>
#         [-DREMOVE=<files to delete on failure>] -P core1-reads.cmake
#
# Two things are an error, for an object of the script side:
#   - a section of its own that the linker put in RAM elsewhere (the map says where each went): a
#     static without one of the marks of src/core/core1_statics.h;
#   - a name it uses that is elsewhere in RAM: a static of core 0's that isn't CORE1_READS.
# Only what the script side's own objects name is seen. What a function they call reads is not:
# the C library's statics (its locale, its allocator's), nor a static of SOS's behind a function of
# core 0's files (core1_kind() and its `kind` were one). Only a run without privilege finds those.

foreach(v NM ELF MAP OBJECTS)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "core1-reads.cmake: ${v} is not set")
    endif()
endforeach()

function(fail why)
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    message(FATAL_ERROR "A script's task would reach outside its memory: ${why}\nMark the static "
            "(src/core/core1_statics.h) or keep the script side from naming it; "
            "docs/design/script-box.md §4. The outputs were deleted, so the next build links again.")
endfunction()

# The script side: a language's library, its folder here (whole: the few functions of core 0's in
# it are held to the same rule), the allocator, and the mailbox's core 1 half with the packing code
# both halves share.
set(side "/lua(-[0-9a-f]+)?/l[a-z]+\\.c\\.o$|/src/lua/|/src/python/|/micropython/|/tlsf|/src/time/datefmt\\.c\\.o$|/src/core/core1_wait\\.c\\.o$")
set(side "${side}|/src/script/script_(core1|codec|http_ask)\\.c\\.o$")
# Names the script side holds without reading what is there:
#   __sf         the C library's three streams: lua_fp.c stores their addresses in its own state,
#                whose conversions never use a stream;
#   _impure_ptr  Lua's luaL_loadfilex(), for standard input in place of a file: nothing calls it, so
#                the linker leaves it out, but its object still names this.
set(named_only "^(__sf|_impure_ptr)$")

execute_process(COMMAND "${NM}" "${ELF}" OUTPUT_VARIABLE symbols ERROR_VARIABLE error
                RESULT_VARIABLE status)
if (NOT status EQUAL 0 OR NOT symbols MATCHES " [Tt] main\n")
    fail("the image's symbols can't be read (${NM}: ${status} ${error})")
endif()
set(symbols "\n${symbols}")
foreach(edge reads_start reads_end statics_start statics_end)
    if (NOT symbols MATCHES "\n([0-9a-f]+) [A-Za-z] __core1_${edge}\n")
        fail("the image has no __core1_${edge}")
    endif()
    math(EXPR ${edge} "0x${CMAKE_MATCH_1}")
endforeach()

function(inside at out)                 # is the address in one of the two spans?
    if ((at GREATER_EQUAL reads_start AND at LESS reads_end) OR
        (at GREATER_EQUAL statics_start AND at LESS statics_end))
        set(${out} TRUE PARENT_SCOPE)
    else()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()

# The map's rows for what went into SRAM: " <section> 0x<address> 0x<size> <object>", the section's
# name on a line of its own when it is long. A member of a library is "<library>(<object>)".
file(READ "${MAP}" map)
string(FIND "${map}" "\nLinker script and memory map\n" from)
if (from LESS 0)
    fail("the map ${MAP} can't be read")
endif()
string(SUBSTRING "${map}" ${from} -1 map)
string(REGEX MATCHALL "\n ([^ \n]+)[ \n]+0x0*(200[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) +0x([0-9a-f]+) ([^\n]+)"
       rows "${map}")
set(bad "")
set(seen 0)
foreach(row IN LISTS rows)
    string(REGEX MATCH "^\n ([^ \n]+)[ \n]+0x0*([0-9a-f]+) +0x([0-9a-f]+) ([^\n]+)$" m "${row}")
    set(section "${CMAKE_MATCH_1}")
    set(object "${CMAKE_MATCH_4}")
    set(hex "${CMAKE_MATCH_2}")
    math(EXPR at "0x${hex}")
    math(EXPR size "0x${CMAKE_MATCH_3}")
    string(REGEX REPLACE "^.*libmicropython\\.a\\((.*)\\)$" "/micropython/\\1" file "${object}")
    if (size GREATER 0 AND "${file}" MATCHES "${side}")
        math(EXPR seen "${seen} + 1")
        inside(${at} ok)
        if (NOT ok)
            get_filename_component(name "${object}" NAME)
            string(APPEND bad "\n  ${name} has ${section} (${size} bytes) at 0x${hex}")
        endif()
    endif()
endforeach()

file(STRINGS "${OBJECTS}" all)
set(objects "")
foreach(o IN LISTS all)
    if (o MATCHES "${side}")
        list(APPEND objects "${o}")
    endif()
endforeach()
if (NOT objects)
    return()                            # an image without scripts
endif()
# Lua's library is found by its folder's name: if that changes, say so instead of checking less.
if ("${objects}" MATCHES "/src/lua/" AND NOT "${objects}" MATCHES "/lua(-[0-9a-f]+)?/lvm\\.c\\.o")
    fail("Lua's own objects (lvm.c.o) aren't among the script side's: has its folder's name changed?")
endif()
if (seen EQUAL 0 AND "${objects}" MATCHES "/lua(-[0-9a-f]+)?/lvm\\.c\\.o")   # (an image without Lua may have none)
    fail("the map ${MAP} names nothing of the script side's in RAM: has its form changed?")
endif()

# What runs with privilege must not follow the script's own pointer to its memory: core 0's side of a script, the
# runner, the fault handler. So only the script side's objects may name it.
set(others "")
foreach(o IN LISTS all)
    if (o MATCHES "\\.o$" AND (NOT o MATCHES "${side}" OR o MATCHES "/core1_wait\\.c"))
        list(APPEND others "${o}")
    endif()
endforeach()
execute_process(COMMAND "${NM}" -A -u ${others} OUTPUT_VARIABLE follows ERROR_VARIABLE error RESULT_VARIABLE status)
# (An image without a language has the waits' code and no script_host.c.)
if (NOT status EQUAL 0 OR ("${all}" MATCHES "script_host\\.c\\.o" AND NOT follows MATCHES "script_host\\.c\\.o: "))
    fail("the other objects can't be read (${NM}: ${status} ${error})")
endif()
if (follows MATCHES "([^\n]*): +[Uw] script_me\n")
    fail("\n  ${CMAKE_MATCH_1} runs with privilege and uses script_me, which a script can change")
endif()

# A script reaches its own language's statics only. The C library's wrappers in lua_fp.c serve both, so nothing
# of that file may lie in Lua's part.
if (map MATCHES "\n \\.core1_statics\\.lua[^\n]*[ \n]+0x[0-9a-f]+ +0x[0-9a-f]+ [^\n]*lua_fp\\.c\\.o")
    fail("\n  lua_fp.c.o has a static in Lua's part, and Python runs its code too")
endif()

execute_process(COMMAND "${NM}" -u ${objects} OUTPUT_VARIABLE wanted RESULT_VARIABLE status)
if (NOT status EQUAL 0)
    fail("the script side's objects can't be read (${NM}: ${status})")
endif()
string(REGEX MATCHALL "\n +[Uw] [^\n]+" rows "\n${wanted}")
list(REMOVE_DUPLICATES rows)
foreach(row IN LISTS rows)
    string(REGEX REPLACE "^\n +[Uw] " "" name "${row}")
    string(REGEX REPLACE "([.+*?^$()|\\[\\]])" "\\\\\\1" quoted "${name}")
    if (name MATCHES "^__core1_")       # the linker's own marks of the spans' edges: no objects,
        continue()                      # and an end can lie one past its span
    endif()
    # The linker's --wrap: the name means __wrap_<name> where there is one. (Two tests: an `if`
    # evaluates both sides of an OR, and the second would wipe the first's match.)
    set(hex "")
    # An undefined name can only mean a global one: a local twin of the name in another file (small
    # letter) must not answer for it.
    if (symbols MATCHES "\n([0-9a-f]+) [A-Z] __wrap_${quoted}\n")
        set(hex "${CMAKE_MATCH_1}")
    elseif (symbols MATCHES "\n([0-9a-f]+) [A-Z] ${quoted}\n")
        set(hex "${CMAKE_MATCH_1}")
    endif()
    if (NOT hex STREQUAL "")
        math(EXPR at "0x${hex}")
        inside(${at} ok)
        if (at GREATER_EQUAL 0x20000000 AND at LESS 0x20082000 AND NOT ok
            AND NOT name MATCHES "${named_only}")
            string(APPEND bad "\n  ${name} at 0x${hex} is used by the script side")
        endif()
    endif()
endforeach()
if (bad)
    fail("${bad}")
endif()
