# lwIP's src/core/init.c with SOS's patch: one compile-time sanity check removed, the one that
# wants TCP_WND to fit in the packet pool (#789). Why it doesn't apply here, what can still fill
# the pool, the evidence, and when to revisit: the comment at the top of
# src/net/patches/lwip-init-pool-check.patch. Every other lwIP sanity check stays.
#
# The patched copy is made in the build directory when CMake runs and replaces the SDK's init.c
# in pico_lwip_core's sources. The patch was made against the upstream file with this SHA-256;
# an lwIP update that changes it stops the build until the patch is made again.
set(SOS_LWIP_INIT_UPSTREAM_SHA256 e79eface962c17e082bc6d2f9bc0eef16be4cbef1deca3e8248fc7b171b0a49f)
set(SOS_LWIP_INIT_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-init-pool-check.patch)

function(sos_lwip_init_patched)
    if (NOT TARGET pico_lwip_core)
        return()                        # no lwIP in this build (NET off)
    endif()
    set(in ${PICO_LWIP_PATH}/src/core/init.c)
    file(SHA256 ${in} have)
    if (NOT have STREQUAL SOS_LWIP_INIT_UPSTREAM_SHA256)
        message(FATAL_ERROR "${in} is not the one ${SOS_LWIP_INIT_PATCH} was made for (#789). "
            "Check the reasons in the patch's comment still hold, apply it by hand (the check "
            "'TCP_WND is larger than space provided by PBUF_POOL_SIZE'), regenerate it with "
            "diff -u --label src/core/init.c --label src/core/init.c, keep the comment, and record "
            "the new SHA-256 (sha256sum ${in}) in SOS_LWIP_INIT_UPSTREAM_SHA256 in "
            "cmake/lwip_patch.cmake.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${SOS_LWIP_INIT_PATCH} (install patch, "
            "in Arch's base-devel)")
    endif()
    set(out_dir ${CMAKE_BINARY_DIR}/lwip_patched)
    set(out ${out_dir}/init.c)
    file(MAKE_DIRECTORY ${out_dir})
    execute_process(
        COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch
                -o ${out}.tmp ${in} ${SOS_LWIP_INIT_PATCH}
        RESULT_VARIABLE rc)
    if (NOT rc EQUAL 0)
        message(FATAL_ERROR "${SOS_LWIP_INIT_PATCH} doesn't apply to ${in}")
    endif()
    file(READ ${out}.tmp patched)
    if (patched MATCHES "TCP_WND is larger than space provided by PBUF_POOL_SIZE" OR
        NOT patched MATCHES "Removed by SOS")
        message(FATAL_ERROR "${SOS_LWIP_INIT_PATCH} didn't remove the pool check from ${in}")
    endif()
    # Only a changed copy is written, so a rerun of CMake doesn't rebuild init.c.
    configure_file(${out}.tmp ${out} COPYONLY)
    file(REMOVE ${out}.tmp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${in} ${SOS_LWIP_INIT_PATCH})
    # The SDK's init.c out of pico_lwip_core, the patched copy in.
    get_target_property(srcs pico_lwip_core INTERFACE_SOURCES)
    list(FIND srcs ${in} at)
    if (at LESS 0)
        message(FATAL_ERROR "pico_lwip_core doesn't list ${in}: the SDK changed how it builds "
            "lwIP; cmake/lwip_patch.cmake must follow")
    endif()
    list(REMOVE_AT srcs ${at})
    list(INSERT srcs ${at} ${out})
    set_property(TARGET pico_lwip_core PROPERTY INTERFACE_SOURCES ${srcs})
endfunction()
