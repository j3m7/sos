# wolfSSH's SFTP server, src/wolfsftp.c, with SOS's patch: SETSTAT and FSETSTAT are compiled out
# for FatFs upstream (wolfSSH 1.6.0), so every attribute change failed, and every scp upload
# printed "remote fsetstat: Failure" (#676). src/ssh/patches/wolfsftp-fatfs-setstat.patch adds
# WOLFSSH_FATFS_SETSTAT, which brings them back for a FatFs port that supplies the functions
# (src/ssh/sftp_wolf.c). It also lets a port add its own limit to OPENDIR's handle cap
# (WOLFSSH_SFTP_DIRS_FULL, 0 upstream), so a directory over SOS's limits is refused with the
# same FAILURE status as wolfSSH's own cap. The patched copy is made in the build directory when CMake runs; the
# firmware and the host tests compile it through src/ssh/sftp_wolf.c, which includes the file
# named by SOS_WOLFSFTP_C.
#
# The patch was made against the upstream file with this SHA-256; a wolfSSH update that changes
# it must make the patch again (or drop it, once upstream has the change).
set(SOS_WOLFSFTP_UPSTREAM_SHA256 354058a2daa58f6492c6d4a79e2cdd2ca37289221daca4d7a59799ea5ca395d9)
set(SOS_WOLFSFTP_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/ssh/patches/wolfsftp-fatfs-setstat.patch)

# Sets SOS_WOLFSFTP_C (in the caller's scope) to the patched copy of ${root}/src/wolfsftp.c.
function(sos_wolfsftp_patched root)
    set(in ${root}/src/wolfsftp.c)
    file(SHA256 ${in} have)
    if (NOT have STREQUAL SOS_WOLFSFTP_UPSTREAM_SHA256)
        message(FATAL_ERROR "${in} is not the one ${SOS_WOLFSFTP_PATCH} was made for (#676). "
            "Apply the patch by hand (patch -o /tmp/wolfsftp.c ${in} ${SOS_WOLFSFTP_PATCH}, or an "
            "editor), regenerate it with diff -u --label src/wolfsftp.c --label src/wolfsftp.c, "
            "and record the new SHA-256 (sha256sum ${in}) in SOS_WOLFSFTP_UPSTREAM_SHA256 in "
            "cmake/wolfsftp_patch.cmake.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${SOS_WOLFSFTP_PATCH} (install patch, "
            "in Arch's base-devel)")
    endif()
    set(out_dir ${CMAKE_BINARY_DIR}/wolfssh_patched)
    set(out ${out_dir}/wolfsftp.c)
    file(MAKE_DIRECTORY ${out_dir})
    execute_process(
        COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch
                -o ${out}.tmp ${in} ${SOS_WOLFSFTP_PATCH}
        RESULT_VARIABLE rc)
    if (NOT rc EQUAL 0)
        message(FATAL_ERROR "${SOS_WOLFSFTP_PATCH} doesn't apply to ${in}")
    endif()
    # Only a changed copy is written, so a rerun of CMake doesn't rebuild sftp_wolf.c.
    configure_file(${out}.tmp ${out} COPYONLY)
    file(REMOVE ${out}.tmp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${in} ${SOS_WOLFSFTP_PATCH})
    set(SOS_WOLFSFTP_C ${out} PARENT_SCOPE)
endfunction()
