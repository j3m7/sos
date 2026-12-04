# FatFs (the SD library's src/ff15/source/ff.c, R0.15 w/patch1) with SOS's patch: the mount
# checks of FatFs R0.16 patch 2 (src/files/patches/fatfs-mount-checks.patch, which says what
# they are and when to drop it). The patched copy is made in the build directory when CMake
# runs; the firmware and the host tests' fatfs_host compile it in place of the library's ff.c.
# It includes ff.h and diskio.h, so FatFs's source directory must be on the include path (it is
# for both).
#
# The patch was made against the upstream file with this SHA-256; a library update that changes
# it must make the patch again (the file's lines end in CR LF), or drop the patch and this file
# once its FatFs is R0.16 patch 2 or later.
set(SOS_FATFS_UPSTREAM_SHA256 cd849b935e2c41f294e1f5420754a61df92a96044fd885d0346cf33c4a755ef8)
set(SOS_FATFS_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-mount-checks.patch)

include(${CMAKE_CURRENT_LIST_DIR}/patch_copy.cmake)

# Sets SOS_FATFS_FF_C (in the caller's scope) to the patched copy of
# ${root}/src/ff15/source/ff.c.
function(sos_fatfs_patched root)
    sos_patch_copy(${root}/src/ff15/source/ff.c ${CMAKE_BINARY_DIR}/fatfs_patched/ff.c
        ${SOS_FATFS_UPSTREAM_SHA256} cmake/fatfs_patch.cmake out ${SOS_FATFS_PATCH})
    file(READ ${out} patched)
    if (NOT patched MATCHES "nclst < MIN_EXFAT" OR NOT patched MATCHES "fasize >= 0x200000")
        message(FATAL_ERROR "${SOS_FATFS_PATCH} didn't add the mount checks to "
            "${root}/src/ff15/source/ff.c")
    endif()
    set(SOS_FATFS_FF_C ${out} PARENT_SCOPE)
endfunction()
