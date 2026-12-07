# FatFs (the SD library's src/ff15/source/ff.c, R0.15 w/patch1) with SOS's patch: the mount
# checks of FatFs R0.16 patch 2 (src/files/patches/fatfs-mount-checks.patch, which says what
# they are and when to drop it). The patched copy is made in the build directory when CMake
# runs; the firmware and the host tests' fatfs_host compile it in place of the library's ff.c.
# It includes ff.h and diskio.h, so FatFs's source directory must be on the include path (it is
# for both).
#
# The patch was made against the upstream file with this SHA-256; a library update that changes
# it must make the patches again (the file's lines end in CR LF). The mount checks' patch goes
# once its FatFs is R0.16 patch 2 or later; the others don't (R0.16 patch 2 still has #1083).
set(SOS_FATFS_UPSTREAM_SHA256 cd849b935e2c41f294e1f5420754a61df92a96044fd885d0346cf33c4a755ef8)
set(SOS_FATFS_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-mount-checks.patch)
# The exFAT directory size after a stretch of two or more clusters (#1083): a FatFs fix, in both
# copies.
set(SOS_FATFS_SIZE_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-dir-size.patch)
# The directory tables' hooks (#1008), all inside #if SOS_HAVE_DIRTABLE: without it the
# patched file compiles to the same code.
set(SOS_FATFS_DIRTABLE_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-dir-table.patch)
# The removal trace's hooks (SOS_FSOPS_LOG, test builds), all inside #if SOS_HAVE_FSOPS.
set(SOS_FATFS_FSOPS_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-fsops.patch)
# ffx_dir_seek(), a directory seek for Lua listings (#1036): always built, not behind an option.
set(SOS_FATFS_SEEK_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-dir-seek.patch)

include(${CMAKE_CURRENT_LIST_DIR}/patch_copy.cmake)

# Sets SOS_FATFS_FF_C (in the caller's scope) to the patched copy of
# ${root}/src/ff15/source/ff.c, and SOS_FATFS_FF_C_PLAIN to a copy with the FatFs fixes only (the
# mount checks and the directory size; the host tests' fatfs_host_plain: FatFs as it was before
# the directory tables).
function(sos_fatfs_patched root)
    sos_patch_copy(${root}/src/ff15/source/ff.c ${CMAKE_BINARY_DIR}/fatfs_patched_plain/ff.c
        ${SOS_FATFS_UPSTREAM_SHA256} cmake/fatfs_patch.cmake plain ${SOS_FATFS_PATCH}
        ${SOS_FATFS_SIZE_PATCH})
    set(SOS_FATFS_FF_C_PLAIN ${plain} PARENT_SCOPE)
    sos_patch_copy(${root}/src/ff15/source/ff.c ${CMAKE_BINARY_DIR}/fatfs_patched/ff.c
        ${SOS_FATFS_UPSTREAM_SHA256} cmake/fatfs_patch.cmake out ${SOS_FATFS_PATCH}
        ${SOS_FATFS_SIZE_PATCH} ${SOS_FATFS_DIRTABLE_PATCH} ${SOS_FATFS_FSOPS_PATCH}
        ${SOS_FATFS_SEEK_PATCH})
    file(READ ${out} patched)
    if (NOT patched MATCHES "nclst < MIN_EXFAT" OR NOT patched MATCHES "fasize >= 0x200000")
        message(FATAL_ERROR "${SOS_FATFS_PATCH} didn't add the mount checks to "
            "${root}/src/ff15/source/ff.c")
    endif()
    if (NOT patched MATCHES "SOS \\(#1083\\)")
        message(FATAL_ERROR "${SOS_FATFS_SIZE_PATCH} didn't fix the directory size in "
            "${root}/src/ff15/source/ff.c")
    endif()
    if (NOT patched MATCHES "dirtable_ff_find")
        message(FATAL_ERROR "${SOS_FATFS_DIRTABLE_PATCH} didn't add the directory tables' hooks "
            "to ${root}/src/ff15/source/ff.c")
    endif()
    if (NOT patched MATCHES "fsops_ff_remove")
        message(FATAL_ERROR "${SOS_FATFS_FSOPS_PATCH} didn't add the removal trace's hooks "
            "to ${root}/src/ff15/source/ff.c")
    endif()
    if (NOT patched MATCHES "FRESULT ffx_dir_seek")
        message(FATAL_ERROR "${SOS_FATFS_SEEK_PATCH} didn't add ffx_dir_seek() "
            "to ${root}/src/ff15/source/ff.c")
    endif()
    set(SOS_FATFS_FF_C ${out} PARENT_SCOPE)
endfunction()
