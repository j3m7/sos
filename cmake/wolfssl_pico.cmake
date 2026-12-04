# Copied into SOS from https://github.com/tjko/pico-sshd (cmake/wolfssl_pico.cmake) at commit
# 697e33c65a3a36231e91b0d2d121611110978454; pico-sshd is GPL-3.0-or-later (see THIRD_PARTY.md).
# SOS changes: SP assembly selection scoped to the wolfssl target
#   (upstream used add_compile_definitions(), defining a global 'wolfssl' macro), and
#   WOLFSSL_SP_ARM_CORTEX_M for sp_int.c's assembly, and three files patched
#   (cmake/wolfssl_patch.cmake).

# wolfssl_pico.cmake
#


#include_directories(${WOLFSSL_ROOT})

### wolfSSL/wolfCrypt library
    file(GLOB WOLFSSL_SRC
        "${WOLFSSL_ROOT}/src/*.c"
        "${WOLFSSL_ROOT}/wolfcrypt/src/*.c"
        "${WOLFSSL_ROOT}/wolfcrypt/src/port/rpi_pico/*"
    )
    list(REMOVE_ITEM WOLFSSL_SRC
        "${WOLFSSL_ROOT}/src/bio.c"
        "${WOLFSSL_ROOT}/src/conf.c"
        "${WOLFSSL_ROOT}/src/pk.c"
        "${WOLFSSL_ROOT}/src/ssl_asn1.c"
        "${WOLFSSL_ROOT}/src/ssl_bn.c"
        "${WOLFSSL_ROOT}/src/ssl_misc.c"
        "${WOLFSSL_ROOT}/src/x509.c"
        "${WOLFSSL_ROOT}/src/x509_str.c"
        "${WOLFSSL_ROOT}/wolfcrypt/src/evp.c"
        "${WOLFSSL_ROOT}/wolfcrypt/src/misc.c"
    )
    # tls13.c, internal.c and sp_cortexm.c with SOS's patches (cmake/wolfssl_patch.cmake).
    include(${CMAKE_CURRENT_LIST_DIR}/wolfssl_patch.cmake)
    sos_wolfssl_patched(${WOLFSSL_ROOT} WOLFSSL_SRC)

    add_library(wolfssl INTERFACE)
    target_include_directories(wolfssl SYSTEM INTERFACE ${WOLFSSL_ROOT})  # third-party: no SOS warnings
    target_sources(wolfssl INTERFACE ${WOLFSSL_SRC})

    target_compile_definitions(wolfssl INTERFACE
        WOLFSSL_USER_SETTINGS
    )
    if (${PICO_PLATFORM} MATCHES "^rp2350(-arm-s)?$")
        # WOLFSSL_SP_ARM_CORTEX_M_ASM picks sp_cortexm.c (the curves and RSA sizes SP has
        # code for); WOLFSSL_SP_ARM_CORTEX_M gives the generic sp_int.c its inline assembly
        # (umull/umlal) for everything else, as wolfSSL's configure does for Cortex-M.
        target_compile_definitions(wolfssl INTERFACE WOLFSSL_SP_ARM_CORTEX_M_ASM
            WOLFSSL_SP_ARM_CORTEX_M)
    elseif (${PICO_PLATFORM} STREQUAL "rp2350-riscv")
        target_compile_definitions(wolfssl INTERFACE WOLFSSL_SP_RISCV32)
    else()
        target_compile_definitions(wolfssl INTERFACE WOLFSSL_SP_ARM_THUMB_ASM)
    endif()

    target_link_libraries(wolfssl INTERFACE
        pico_stdlib
        pico_rand
    )
### End of wolfSSL/wolfCrypt library

