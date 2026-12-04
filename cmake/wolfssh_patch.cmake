# wolfSSH files with SOS's patches (src/ssh/patches/), made in the build directory when CMake runs.
#
# src/wolfsftp.c, the SFTP server (SOS_WOLFSFTP_C; the firmware and the host tests compile it
# through src/ssh/sftp_wolf.c, which includes that file):
#   1. wolfsftp-fatfs-setstat.patch: SETSTAT and FSETSTAT are compiled out for FatFs upstream
#      (wolfSSH 1.6.0), so every attribute change failed, and every scp upload printed "remote
#      fsetstat: Failure" (#676). It adds WOLFSSH_FATFS_SETSTAT, which brings them back for a
#      FatFs port that supplies the functions (src/ssh/sftp_wolf.c). It also lets a port add its
#      own limit to OPENDIR's handle cap (WOLFSSH_SFTP_DIRS_FULL, 0 upstream), so a directory over
#      SOS's limits is refused with the same FAILURE status as wolfSSH's own cap.
#   2. wolfsftp-readdir-bound.patch: upstream commit eba6020 (READDIR replies of at most
#      WOLFSSH_MAX_SFTP_READDIR entries), not in a release yet.
# src/internal.c (SOS_WOLFSSH_INTERNAL_C; it takes the place of upstream's in the wolfSSH sources
# of the firmware, cmake/wolfssh_pico.cmake, and of the host tests):
#   1. wolfssh-kex-key-init.patch: upstream commit 505df91 (the key exchange frees only the keys
#      it initialized), not in a release yet.
#
# Each file's patches were made against the upstream file with the SHA-256 below; a wolfSSH update
# that changes it must make them again (or drop them, once upstream has the change: each patch's
# header says which commit it carries).
set(SOS_WOLFSFTP_UPSTREAM_SHA256 354058a2daa58f6492c6d4a79e2cdd2ca37289221daca4d7a59799ea5ca395d9)
set(SOS_WOLFSSH_INTERNAL_UPSTREAM_SHA256
    81d23e67893f75022994fb4e5145e6eb70d820014ffc273283643fce9ae68649)
set(SOS_WOLFSSH_PATCHES ${CMAKE_CURRENT_LIST_DIR}/../src/ssh/patches)

# ${root}/src/${name}, checked against ${sha}, with the patches applied in order: the copy's path
# in ${out_var} (caller's scope).
function(sos_wolfssh_patch_file root name sha out_var)
    set(in ${root}/src/${name})
    set(patches ${ARGN})
    file(SHA256 ${in} have)
    if (NOT have STREQUAL sha)
        message(FATAL_ERROR "${in} is not the one ${patches} were made for. Apply them by hand "
            "(patch -o /tmp/${name} ${in} <patch>, in order, or an editor), regenerate each with "
            "diff -u --label src/${name} --label src/${name} (keeping its header), and record the "
            "new SHA-256 (sha256sum ${in}) in cmake/wolfssh_patch.cmake.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${patches} (install patch, in Arch's "
            "base-devel)")
    endif()
    set(out_dir ${CMAKE_BINARY_DIR}/wolfssh_patched)
    set(out ${out_dir}/${name})
    file(MAKE_DIRECTORY ${out_dir})
    set(from ${in})
    set(step 0)
    foreach(p IN LISTS patches)
        math(EXPR step "${step} + 1")
        execute_process(
            COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch
                    -o ${out}.${step} ${from} ${p}
            RESULT_VARIABLE rc)
        if (NOT rc EQUAL 0)
            message(FATAL_ERROR "${p} doesn't apply to ${from}")
        endif()
        if (NOT from STREQUAL in)
            file(REMOVE ${from})
        endif()
        set(from ${out}.${step})
    endforeach()
    # Only a changed copy is written, so a rerun of CMake doesn't rebuild what compiles it.
    configure_file(${from} ${out} COPYONLY)
    file(REMOVE ${from})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${in} ${patches})
    set(${out_var} ${out} PARENT_SCOPE)
endfunction()

# Sets SOS_WOLFSFTP_C (in the caller's scope) to the patched copy of ${root}/src/wolfsftp.c.
function(sos_wolfsftp_patched root)
    sos_wolfssh_patch_file(${root} wolfsftp.c ${SOS_WOLFSFTP_UPSTREAM_SHA256} out
        ${SOS_WOLFSSH_PATCHES}/wolfsftp-fatfs-setstat.patch
        ${SOS_WOLFSSH_PATCHES}/wolfsftp-readdir-bound.patch)
    set(SOS_WOLFSFTP_C ${out} PARENT_SCOPE)
endfunction()

# Sets SOS_WOLFSSH_INTERNAL_C (in the caller's scope) to the patched copy of
# ${root}/src/internal.c.
function(sos_wolfssh_internal_patched root)
    sos_wolfssh_patch_file(${root} internal.c ${SOS_WOLFSSH_INTERNAL_UPSTREAM_SHA256} out
        ${SOS_WOLFSSH_PATCHES}/wolfssh-kex-key-init.patch)
    set(SOS_WOLFSSH_INTERNAL_C ${out} PARENT_SCOPE)
endfunction()
