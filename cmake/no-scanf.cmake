# Is scanf in the image (#123)? Run after every link of sos. Its engine is about 7 KB of flash,
# for what a few lines of C can parse, and came in unseen twice.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> [-DREMOVE=<files to delete on failure>] -P no-scanf.cmake
#
# It looks at the linked image, not at what the link was given: a build with no carrier links the
# C library's mktime(), whose time zone code calls siscanf(), and then leaves both out as unused.
# A linker script's DEFINED() would count them.

foreach(v NM ELF)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "no-scanf.cmake: ${v} is not set")
    endif()
endforeach()

execute_process(COMMAND "${NM}" "${ELF}" OUTPUT_VARIABLE symbols ERROR_VARIABLE error
                RESULT_VARIABLE status)
if (NOT status EQUAL 0 OR NOT symbols MATCHES " [Tt] main\n")
    set(why "its symbols can't be read (${NM}: ${status} ${error})")
else()
    # newlib's engines: __ssvfscanf_r, __svfiscanf_r, the wide ones, ...
    string(REGEX MATCH " (__s+vf[a-z]*scanf_r)\n" found "${symbols}")
    if (NOT found)
        return()
    endif()
    set(why "it has ${CMAKE_MATCH_1}. Parse without scanf; the map file names its caller")
endif()
foreach(f IN LISTS REMOVE)
    file(REMOVE "${f}")
endforeach()
message(FATAL_ERROR "scanf in the image? ${why}. The outputs were deleted, so the next build "
        "links again.")
