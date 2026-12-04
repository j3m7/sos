# The SD library's SPI driver, src/sd_driver/SPI/sd_card_spi.c, with SOS's patch: a multi-block
# write that fails part way goes on, when it is retried, from where the card says it stopped
# (src/files/patches/sd-write-retry.patch, which says why and when to drop it). The patched copy
# is made in the build directory when CMake runs; the firmware compiles it in place of the
# library's, and tests/test_sd_write_retry.c runs its write functions against a card model.
#
# The patch was made against the upstream file with this SHA-256; a library update that changes
# it must make the patch again (or drop it, once a release has the change).
set(SOS_SDCARD_SPI_UPSTREAM_SHA256 c168307c2d902b403b14709c782aa5135fb273ea4e2e4d47abb5be04106422de)
set(SOS_SDCARD_SPI_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/sd-write-retry.patch)

# Sets SOS_SDCARD_SPI_C (in the caller's scope) to the patched copy of
# ${root}/src/sd_driver/SPI/sd_card_spi.c. It includes headers from beside the original
# (sd_card_spi.h, sd_spi.h): compile it with ${root}/src/sd_driver/SPI on the include path.
function(sos_sdcard_spi_patched root)
    set(in ${root}/src/sd_driver/SPI/sd_card_spi.c)
    file(SHA256 ${in} have)
    if (NOT have STREQUAL SOS_SDCARD_SPI_UPSTREAM_SHA256)
        message(FATAL_ERROR "${in} is not the one ${SOS_SDCARD_SPI_PATCH} was made for. "
            "If the library now has the change (upstream PR #118), drop the patch and "
            "cmake/sdcard_patch.cmake. Otherwise apply it by hand (patch -o /tmp/sd_card_spi.c "
            "${in} ${SOS_SDCARD_SPI_PATCH}, or an editor), regenerate it with diff -u --label "
            "src/sd_driver/SPI/sd_card_spi.c --label src/sd_driver/SPI/sd_card_spi.c, keep the "
            "comment, and record the new SHA-256 (sha256sum ${in}) in "
            "SOS_SDCARD_SPI_UPSTREAM_SHA256 in cmake/sdcard_patch.cmake.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${SOS_SDCARD_SPI_PATCH} (install patch, "
            "in Arch's base-devel)")
    endif()
    set(out_dir ${CMAKE_BINARY_DIR}/sdcard_patched)
    set(out ${out_dir}/sd_card_spi.c)
    file(MAKE_DIRECTORY ${out_dir})
    execute_process(
        COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch
                -o ${out}.tmp ${in} ${SOS_SDCARD_SPI_PATCH}
        RESULT_VARIABLE rc)
    if (NOT rc EQUAL 0)
        message(FATAL_ERROR "${SOS_SDCARD_SPI_PATCH} doesn't apply to ${in}")
    endif()
    file(READ ${out}.tmp patched)
    if (NOT patched MATCHES "Changed by SOS \\(src/files/patches/sd-write-retry.patch\\)")
        message(FATAL_ERROR "${SOS_SDCARD_SPI_PATCH} didn't change ${in}")
    endif()
    # Only a changed copy is written, so a rerun of CMake doesn't rebuild it.
    configure_file(${out}.tmp ${out} COPYONLY)
    file(REMOVE ${out}.tmp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${in} ${SOS_SDCARD_SPI_PATCH})
    set(SOS_SDCARD_SPI_C ${out} PARENT_SCOPE)
endfunction()
