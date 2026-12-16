# wolfSSL files with SOS's patches (src/tls/patches/), made in the build directory when CMake runs.
# Each copy takes the place of upstream's file in the wolfSSL sources of the firmware
# (cmake/wolfssl_pico.cmake) and of the host tests (tests/CMakeLists.txt):
#   src/tls13.c, src/internal.c: wolfssl-tls13-keyupdate.patch, wolfssl-internal-keyupdate.patch,
#     upstream commit ee392600 (one KeyUpdate response owed while output is waiting, sent by the
#     next write), backported to v5.9.4-stable;
#   src/internal.c, after that: wolfssl-internal-tls12-curve.patch, SOS's own: a TLS 1.2 server's
#     ECDHE curve must be one the client offered;
#   wolfcrypt/src/sp_cortexm.c: wolfssl-sp-sqr-carry.patch, upstream commit eee215bc (the carry
#     of each doubled product column in sp_384_sqr_12 and sp_3072_sqr_12).
#
# Each file's patches were made against the upstream file with the SHA-256 below (wolfSSL
# v5.9.4-stable); a wolfSSL update that changes it must make them again (or drop them, once
# upstream has the change: each patch's header says which commit it carries).
set(SOS_WOLFSSL_TLS13_UPSTREAM_SHA256
    beae700214a945252efa8b846842bf472fd0d73708064f0bdb27509d92beef00)
set(SOS_WOLFSSL_INTERNAL_UPSTREAM_SHA256
    24035f3d8fdeb135fcb3854d2e4206393986ead6299418e73ee4ffce537249ac)
set(SOS_WOLFSSL_SP_CORTEXM_UPSTREAM_SHA256
    33611403eb16dc9652895723988a147bbed9d79d483321710d24193aeb3b8b3b)
set(SOS_WOLFSSL_PATCHES ${CMAKE_CURRENT_LIST_DIR}/../src/tls/patches)

include(${CMAKE_CURRENT_LIST_DIR}/patch_copy.cmake)

# Replaces, in the list named by ${src_var} (caller's scope), each patched file of ${root}
# with its patched copy.
function(sos_wolfssl_patched root src_var)
    set(src ${${src_var}})
    foreach(spec
            "src/tls13.c|${SOS_WOLFSSL_TLS13_UPSTREAM_SHA256}|wolfssl-tls13-keyupdate.patch"
            "src/internal.c|${SOS_WOLFSSL_INTERNAL_UPSTREAM_SHA256}|wolfssl-internal-keyupdate.patch,wolfssl-internal-tls12-curve.patch"
            "wolfcrypt/src/sp_cortexm.c|${SOS_WOLFSSL_SP_CORTEXM_UPSTREAM_SHA256}|wolfssl-sp-sqr-carry.patch")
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
