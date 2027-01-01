# cmake/hot-code.cmake with a small list and symbol tables made up here: what is in its group
# passes, what is only elsewhere fails and is named, what isn't in the image is only named.
#
#   cmake -DROOT=<repository> -DWORK=<scratch directory> -P hot_code_test.cmake

set(script "${ROOT}/cmake/hot-code.cmake")
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
file(WRITE "${WORK}/list" "/* a comment */
sos_hot_lua_start = .;
    *lvm.c.o(.text.luaV_execute .text.luaV_execute.*)
    *libc_a-memcpy*.o(.text .text.*)
sos_hot_lua_end = .;
sos_hot_files_start = .;
    *fs.c.o(.text.next_entry .text.next_entry.*) /* shared */
    *tlsf.c.o(.text.tlsf_free .text.tlsf_free.*)
sos_hot_files_end = .;
*aes.c.o(.text .text.[!w]*)
*thumb2-aes-asm_c.c.o(.text .text.AES_CBC_*)
*(EXCLUDE_FILE(*libm.a: *libmicropython.a:) .text*)
*libmicropython.a:(.text .text.*)
*/src/python/py_*.c.o(.text .text.*)
*libm.a:libm_a-s_erf.o(.text .text.* .rodata .rodata.*)
")
set(groups "10000200 T sos_hot_lua_start
10000300 T sos_hot_files_start
10000300 T sos_hot_lua_end
10000400 T sos_hot_files_end
10001000 T main
")

set(failed 0)
# expect(<name> <pass|fail> <text the output has> <symbols>)
function(expect name want text symbols)
    file(WRITE "${WORK}/symbols" "${symbols}")
    file(WRITE "${WORK}/image" "")
    execute_process(COMMAND ${CMAKE_COMMAND} -DNM=cat -DELF=${WORK}/symbols -DLIST=${WORK}/list
                            -DREMOVE=${WORK}/image -P ${script}
                    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE out)
    string(REGEX REPLACE "[ \n]+" " " out "${out}")
    set(got fail)
    if (status EQUAL 0)
        set(got pass)
    endif()
    string(FIND "${out}" "${text}" at)
    set(kept FALSE)
    if (EXISTS "${WORK}/image")
        set(kept TRUE)
    endif()
    if (NOT got STREQUAL want OR at EQUAL -1 OR (want STREQUAL pass AND NOT kept)
            OR (want STREQUAL fail AND kept))
        message("FAILED: ${name}: ${got}, image kept: ${kept}: ${out}")
        set(failed 1 PARENT_SCOPE)
    endif()
endfunction()

set(lua "10000200 T luaV_execute\n")
set(copy "10000280 T memcpy\n")
set(next "10000300 t next_entry\n10000320 T tlsf_free\n")
expect("all inside" pass "4 functions listed, lua 256 bytes, files 256 bytes"
       "${groups}${lua}${copy}${next}")
expect("another file's function of that name elsewhere" pass "4 functions listed"
       "${groups}${lua}${copy}${next}10002000 t next_entry\n")
expect("a shared name with copies only elsewhere" pass "shared and not in the group: next_entry tlsf_free" "${groups}10000100 t next_entry\n${lua}${copy}")
expect("three on lines that follow each other" fail "outside its group: tlsf_free (files)"
       "${groups}${lua}${copy}10000300 T tlsf_free\n10000310 t tlsf_free.part.0\n10002000 t tlsf_free.part.1\n")
expect("a stub in the group, the function elsewhere" fail "outside its group: tlsf_free (files)"
       "${groups}${lua}${copy}10000300 T tlsf_free\n10002000 t tlsf_free.part.0\n")
expect("a cold part elsewhere" pass "4 functions listed"
       "${groups}${lua}${copy}${next}10002000 t tlsf_free.cold\n")
expect("the compiler's suffix" pass "4 functions listed"
       "${groups}${lua}${copy}10000310 t next_entry.isra.0\n10000320 T tlsf_free\n")
expect("not in the image" pass "2 of them aren't in this image, or shared and not in the group: luaV_execute memcpy"
       "${groups}${next}")
expect("elsewhere in flash" fail "outside its group: luaV_execute (lua)"
       "${groups}10002000 T luaV_execute\n${copy}${next}")
expect("the first byte after the group" fail "outside its group: memcpy (lua)"
       "${groups}${lua}10000300 T memcpy\n${next}")
expect("in the other group, with a suffix" fail "outside its group: tlsf_free (files)"
       "${groups}${lua}${copy}10000210 t tlsf_free.constprop.0\n")
expect("in RAM" fail "outside its group: memcpy (lua)" "${groups}${lua}20000300 T memcpy\n${next}")
expect("two at once" fail "luaV_execute (lua), memcpy (lua)"
       "${groups}10002000 T luaV_execute\n20000300 T memcpy\n${next}")
expect("linked without the list" fail "no sos_hot_lua_start" "10001000 T main\n${lua}${copy}${next}")
expect("no symbols" fail "can't be read" "")
file(APPEND "${WORK}/list" "sos_hot_table_start = .;
    *aes.c.o(.rodata.te_data .rodata.te_data.*)
sos_hot_table_end = .;
")
set(table "10000500 T sos_hot_table_start\n10000600 T sos_hot_table_end\n")
expect("a table of constants" pass "5 functions listed"
       "${groups}${table}${lua}${copy}${next}10000500 t te_data\n")
expect("a table elsewhere in flash" fail "outside its group: te_data (table)"
       "${groups}${table}${lua}${copy}${next}10002000 r te_data\n")
expect("a table in RAM" fail "outside its group: te_data (table)"
       "${groups}${table}${lua}${copy}${next}20002000 d te_data\n")
file(APPEND "${WORK}/list" "sos_hot_more_start = .;
	*strange.o(.text*)
")
expect("a line of another form" fail "a line that isn't understood"
       "${groups}${table}10000600 T sos_hot_more_start\n10000700 T sos_hot_more_end\n${lua}${copy}${next}")
file(REMOVE_RECURSE "${WORK}")
if (failed)
    message(FATAL_ERROR "hot-code.cmake")
endif()
