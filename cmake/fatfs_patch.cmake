# FatFs (the SD library's src/ff15/source/ff.c, R0.15 w/patch1) with SOS's patch: the mount
# checks of FatFs R0.16 patch 2 (src/files/patches/fatfs-mount-checks.patch, which says what
# they are and when to drop it). The patched copy is made in the build directory when CMake
# runs; the firmware and the host tests' fatfs_host compile it in place of the library's ff.c.
# It includes ff.h and diskio.h, so FatFs's source directory must be on the include path (it is
# for both).
#
# The patch was made against the upstream file with this SHA-256; a library update that changes
# it must make the patch again (or drop it, once its FatFs has the checks).
set(SOS_FATFS_UPSTREAM_SHA256 cd849b935e2c41f294e1f5420754a61df92a96044fd885d0346cf33c4a755ef8)
set(SOS_FATFS_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/fatfs-mount-checks.patch)

# Sets SOS_FATFS_FF_C (in the caller's scope) to the patched copy of
# ${root}/src/ff15/source/ff.c.
function(sos_fatfs_patched root)
    set(in ${root}/src/ff15/source/ff.c)
    file(SHA256 ${in} have)
    if (NOT have STREQUAL SOS_FATFS_UPSTREAM_SHA256)
        message(FATAL_ERROR "${in} is not the one ${SOS_FATFS_PATCH} was made for. If its FatFs "
            "is R0.16 patch 2 or later, drop the patch and cmake/fatfs_patch.cmake. Otherwise "
            "apply it by hand (patch -o /tmp/ff.c ${in} ${SOS_FATFS_PATCH}, or an editor; the "
            "file's lines end in CR LF), regenerate it with diff -u --label src/ff15/source/ff.c "
            "--label src/ff15/source/ff.c, keep the comment, and record the new SHA-256 "
            "(sha256sum ${in}) in SOS_FATFS_UPSTREAM_SHA256 in cmake/fatfs_patch.cmake.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${SOS_FATFS_PATCH} (install patch, in "
            "Arch's base-devel)")
    endif()
    set(out_dir ${CMAKE_BINARY_DIR}/fatfs_patched)
    set(out ${out_dir}/ff.c)
    file(MAKE_DIRECTORY ${out_dir})
    execute_process(
        COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch
                -o ${out}.tmp ${in} ${SOS_FATFS_PATCH}
        RESULT_VARIABLE rc)
    if (NOT rc EQUAL 0)
        message(FATAL_ERROR "${SOS_FATFS_PATCH} doesn't apply to ${in}")
    endif()
    file(READ ${out}.tmp patched)
    if (NOT patched MATCHES "nclst < MIN_EXFAT" OR NOT patched MATCHES "fasize >= 0x200000")
        message(FATAL_ERROR "${SOS_FATFS_PATCH} didn't add the mount checks to ${in}")
    endif()
    # Only a changed copy is written, so a rerun of CMake doesn't rebuild it.
    configure_file(${out}.tmp ${out} COPYONLY)
    file(REMOVE ${out}.tmp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${in} ${SOS_FATFS_PATCH})
    set(SOS_FATFS_FF_C ${out} PARENT_SCOPE)
endfunction()
