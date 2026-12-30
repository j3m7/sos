# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Is AES where this board has it: what GCM and XTS run for every block, and the tables, in RAM on the Plus 2 W, in flash on
# a Pico 2 W (docs/design/code-placement.md §2)? From flash it takes 11 to 12 times as long while core 1 is busy in PSRAM, and
# nothing else shows it. Run after every link of sos.
#
#   cmake -DNM=<nm> -DELF=<sos.elf> -DPLACE=ram|flash [-DREMOVE=<files to delete on failure>] -P aes-place.cmake
#
# On the Plus 2 W the rest of the two files must be in flash: a function that a new wolfSSL adds would go to RAM unseen. And
# the helpers XTS would call for each block must be inside its functions, not on their own in flash (CMakeLists.txt's -O2).

set(blocks AES_encrypt_block AES_decrypt_block AES_ECB_encrypt AES_ECB_decrypt AES_GCM_encrypt GCM_gmult_len
    wc_AesXtsEncrypt wc_AesXtsDecrypt wc_AesXtsEncryptSector wc_AesXtsDecryptSector
    L_AES_Thumb2_te_data L_AES_Thumb2_td_data L_AES_Thumb2_td4 L_GCM_gmult_len_r)
set(small L_AES_Thumb2_rcon)                # a table of 40 bytes that comes along

foreach(v NM ELF PLACE)
    if (NOT DEFINED ${v})
        message(FATAL_ERROR "aes-place.cmake: ${v} is not set")
    endif()
endforeach()

function(fail why)
    foreach(f IN LISTS REMOVE)
        file(REMOVE "${f}")
    endforeach()
    message(FATAL_ERROR "AES must run from ${PLACE} on this board: ${why}. See config/ld/plus2w/default_text_excludes.incl and "
            "docs/design/code-placement.md. The outputs were deleted, so the next build links again.")
endfunction()

execute_process(COMMAND "${NM}" "${ELF}" OUTPUT_VARIABLE symbols ERROR_VARIABLE error RESULT_VARIABLE status)
if (NOT status EQUAL 0 OR NOT symbols MATCHES " [Tt] main\n")
    fail("the image's symbols can't be read (${NM}: ${status} ${error})")
endif()
# Each line with newlines of its own: a match takes both, and `nm` lists X and X.part.0 one after the other.
string(REPLACE "\n" "\n\n" symbols "\n${symbols}")
set(bad "")
foreach(name IN LISTS blocks)
    string(REGEX MATCHALL "\n[0-9a-f]+ [A-Za-z] ${name}(\\.[a-z_]+\\.[0-9]+)*\n" copies "${symbols}")
    if (NOT copies)
        list(APPEND bad "${name} isn't in the image")
    endif()
    foreach(copy IN LISTS copies)
        if (copy MATCHES "^\n20")
            set(at ram)
        else()
            set(at flash)
        endif()
        if (NOT at STREQUAL PLACE)
            list(APPEND bad "${name} is in ${at}")
        endif()
    endforeach()
endforeach()
if (PLACE STREQUAL "ram")
    string(REGEX MATCHALL "\n[013-9][0-9a-f]+ [Tt] (AesXts[A-Za-z]*_sw|wc_Aes(En|De)crypt)(\\.[a-z_]+\\.[0-9]+)*\n" rows
           "${symbols}")
    foreach(row IN LISTS rows)
        string(REGEX REPLACE "^\n[0-9a-f]+ [A-Za-z] ([A-Za-z0-9_]+).*" "\\1" name "${row}")
        list(APPEND bad "${name}, which XTS calls for each block, is in flash")
    endforeach()
    # Labels inside a function (L_AES_..._loop_12) lie where it does.
    string(REGEX MATCHALL "\n20[0-9a-f]+ [TtRrDd] (wc_)?(L_)?(AES|Aes|GCM|GHASH|GMULT)[A-Za-z0-9_.]*" rows "${symbols}")
    foreach(row IN LISTS rows)
        string(REGEX REPLACE "^\n[0-9a-f]+ [A-Za-z] ([A-Za-z0-9_]+).*" "\\1" name "${row}")
        if (NOT name IN_LIST blocks AND NOT name IN_LIST small AND NOT name MATCHES "^L_.*_[0-9]+$")
            list(APPEND bad "${name} is in ram, and isn't named here")
        endif()
    endforeach()
endif()
if (bad)
    list(JOIN bad ", " bad)
    fail("${bad}")
endif()
list(LENGTH blocks count)
message("AES: ${count} functions and tables in ${PLACE}")
