# Copied into SOS from https://github.com/tjko/pico-sshd (cmake/wolfssh_pico.cmake) at commit
# 697e33c65a3a36231e91b0d2d121611110978454; pico-sshd is GPL-3.0-or-later (see THIRD_PARTY.md).
# SOS changes: src/wolfsftp.c is left out of the glob; SOS compiles it through src/ssh/sftp_wolf.c
# (with its own file functions, see config/user_settings.h). src/internal.c is SOS's patched copy
# (cmake/wolfssh_patch.cmake).

# wolfssh_pico.cmake
#


#include_directories(${WOLFSSH_ROOT})

### wolfSSH library
    file(GLOB WOLFSSH_SRC
        "${WOLFSSH_ROOT}/src/*.c"
    )
    list(REMOVE_ITEM WOLFSSH_SRC
        "${WOLFSSH_ROOT}/src/misc.c"
        "${WOLFSSH_ROOT}/src/wolfsftp.c"
        "${WOLFSSH_ROOT}/src/internal.c"
    )
    include(${CMAKE_CURRENT_LIST_DIR}/wolfssh_patch.cmake)
    sos_wolfssh_internal_patched(${WOLFSSH_ROOT})
    list(APPEND WOLFSSH_SRC ${SOS_WOLFSSH_INTERNAL_C})

    add_library(wolfssh INTERFACE)
    target_include_directories(wolfssh SYSTEM INTERFACE ${WOLFSSH_ROOT})  # third-party: no SOS warnings
    target_sources(wolfssh INTERFACE ${WOLFSSH_SRC})

    target_compile_definitions(wolfssh INTERFACE
        WOLFSSH_USER_IO
    )

    target_link_libraries(wolfssh INTERFACE
        pico_stdlib
        pico_rand
    )
### End of wolfSSH

