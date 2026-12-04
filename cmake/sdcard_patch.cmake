# The SD library's SPI driver, src/sd_driver/SPI/sd_card_spi.c, with SOS's patch: a multi-block
# write that fails part way goes on, when it is retried, from where the card says it stopped
# (src/files/patches/sd-write-retry.patch, which says why and when to drop it). The patched copy
# is made in the build directory when CMake runs; the firmware compiles it in place of the
# library's, and tests/test_sd_write_retry.c runs its write functions against a card model.
#
# The patch was made against the upstream file with this SHA-256; a library update that changes
# it must make the patch again, or drop the patch and this file once a release has the change
# (upstream PR #118).
set(SOS_SDCARD_SPI_UPSTREAM_SHA256 c168307c2d902b403b14709c782aa5135fb273ea4e2e4d47abb5be04106422de)
set(SOS_SDCARD_SPI_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/files/patches/sd-write-retry.patch)

include(${CMAKE_CURRENT_LIST_DIR}/patch_copy.cmake)

# Sets SOS_SDCARD_SPI_C (in the caller's scope) to the patched copy of
# ${root}/src/sd_driver/SPI/sd_card_spi.c. It includes headers from beside the original
# (sd_card_spi.h, sd_spi.h): compile it with ${root}/src/sd_driver/SPI on the include path.
function(sos_sdcard_spi_patched root)
    sos_patch_copy(${root}/src/sd_driver/SPI/sd_card_spi.c
        ${CMAKE_BINARY_DIR}/sdcard_patched/sd_card_spi.c ${SOS_SDCARD_SPI_UPSTREAM_SHA256}
        cmake/sdcard_patch.cmake out ${SOS_SDCARD_SPI_PATCH})
    file(READ ${out} patched)
    if (NOT patched MATCHES "Changed by SOS \\(src/files/patches/sd-write-retry.patch\\)")
        message(FATAL_ERROR "${SOS_SDCARD_SPI_PATCH} didn't change ${root}/src/sd_driver/SPI/"
            "sd_card_spi.c")
    endif()
    set(SOS_SDCARD_SPI_C ${out} PARENT_SCOPE)
endfunction()
