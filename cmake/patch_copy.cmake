# A third-party source file with SOS's patches, made in the build directory when CMake runs
# (cmake/wolfssh_patch.cmake, cmake/wolfssl_patch.cmake say which files and why).

# ${in}, checked against ${sha}, with the patches (ARGN) applied in order, written to ${out}: its
# path in ${out_var} (caller's scope). ${sha_file} is where the SHA-256 is recorded, for the
# message when a dependency update changes ${in}.
function(sos_patch_copy in out sha sha_file out_var)
    set(patches ${ARGN})
    file(SHA256 ${in} have)
    if (NOT have STREQUAL sha)
        get_filename_component(name ${in} NAME)
        message(FATAL_ERROR "${in} is not the one ${patches} were made for. Apply them by hand "
            "(patch -o /tmp/${name} ${in} <patch>, in order, or an editor), regenerate each with "
            "diff -u --label <path> --label <path> (the path as in the patch, keeping its header), "
            "and record the new SHA-256 (sha256sum ${in}) in ${sha_file}.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${patches} (install patch, in Arch's "
            "base-devel)")
    endif()
    get_filename_component(out_dir ${out} DIRECTORY)
    file(MAKE_DIRECTORY ${out_dir})
    set(from ${in})
    set(step 0)
    foreach(p IN LISTS patches)
        math(EXPR step "${step} + 1")
        # -F0: a hunk applies only where every line of its context is as the patch has it (it
        # may sit at other line numbers). patch's default lets two context lines differ, and
        # with --quiet says nothing of it.
        execute_process(
            COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch -F0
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
