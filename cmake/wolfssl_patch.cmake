# wolfSSL files with SOS's patches (src/tls/patches/), made in the build directory when CMake runs.
# Each copy takes the place of upstream's file in the wolfSSL sources of the firmware
# (cmake/wolfssl_pico.cmake) and of the host tests (tests/CMakeLists.txt):
#   src/internal.c: wolfssl-internal-tls12-curve.patch, SOS's own: a TLS 1.2 server's ECDHE curve
#     must be one the client offered; and wolfssl-internal-key-update.patch, SOS's own: a TLS 1.3
#     KeyUpdate must be the last message of its record.
#   wolfcrypt/src/ecc.c: wolfssl-ecc-k1.patch, SOS's own: secp256k1 for signing firmware, out of the
#     reach of TLS and certificates (docs/design/signing.md §4).
#
# Each file's patches were made against the upstream file with the SHA-256 below (wolfSSL
# v5.9.6-stable); a wolfSSL update that changes it must make them again (or drop them, once
# upstream has the change: each patch's header says what it does).
set(SOS_WOLFSSL_INTERNAL_UPSTREAM_SHA256
    644669ab028b7a2444c85bf11b6d5b45c509f1fe446ceba78df026286ee2e192)
set(SOS_WOLFSSL_ECC_UPSTREAM_SHA256
    00f393b8d7f956c61462df371d2358a9b94bb3a5e5f7d2e45095b7ead66ec6d8)
set(SOS_WOLFSSL_PATCHES ${CMAKE_CURRENT_LIST_DIR}/../src/tls/patches)

include(${CMAKE_CURRENT_LIST_DIR}/patch_copy.cmake)

# Replaces, in the list named by ${src_var} (caller's scope), each patched file of ${root}
# with its patched copy.
function(sos_wolfssl_patched root src_var)
    set(src ${${src_var}})
    foreach(spec
            "src/internal.c|${SOS_WOLFSSL_INTERNAL_UPSTREAM_SHA256}|wolfssl-internal-tls12-curve.patch,wolfssl-internal-key-update.patch"
            "wolfcrypt/src/ecc.c|${SOS_WOLFSSL_ECC_UPSTREAM_SHA256}|wolfssl-ecc-k1.patch")
        string(REPLACE "|" ";" parts "${spec}")
        list(GET parts 0 rel)
        list(GET parts 1 sha)
        list(GET parts 2 names)         # one patch, or several with commas: applied in order
        string(REPLACE "," ";" names "${names}")
        set(patches "")
        foreach(name ${names})
            list(APPEND patches ${SOS_WOLFSSL_PATCHES}/${name})
        endforeach()
        list(FIND src ${root}/${rel} at)
        if (at EQUAL -1)
            message(FATAL_ERROR "${root}/${rel} isn't in the wolfSSL sources to patch")
        endif()
        sos_patch_copy(${root}/${rel} ${CMAKE_BINARY_DIR}/wolfssl_patched/${rel} ${sha}
            cmake/wolfssl_patch.cmake out ${patches})
        list(REMOVE_AT src ${at})
        list(APPEND src ${out})
    endforeach()
    set(${src_var} ${src} PARENT_SCOPE)
endfunction()
