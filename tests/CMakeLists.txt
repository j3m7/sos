# Host-side unit tests. A separate project from the firmware: built with the host compiler,
# not the Pico SDK toolchain.
#
#   just test   (Ninja, ctest -j; docs/building.md "Unit tests")

cmake_minimum_required(VERSION 3.13)
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ccache.cmake)   # before project()
project(sos_host_tests C)
enable_testing()

set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)      # for tools/tidy.sh
set(SOS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
# The mail program's protocol and message code (apps/mail/proto) is included as "proto/<file>".
include_directories(${SOS_ROOT}/apps/mail)

option(SOS_TEST_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" ON)
# The firmware's warnings (cmake/warnings.cmake); third-party libraries below turn them off (-w).
include(${SOS_ROOT}/cmake/warnings.cmake)
add_compile_options(${SOS_WARNINGS} -g)
if (SOS_TEST_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
# The libFuzzer programs (SOS_FUZZ, below) try several times as many inputs a second with -O1 as
# without. The host tests' build stays without: there each seed runs with every check in place.
if (SOS_FUZZ)
    add_compile_options(-O1)
endif()
# MemorySanitizer: reads of uninitialized memory, which ASan and UBSan don't see (#553). Clang
# only, and not with ASan. CI runs it nightly (.github/workflows/msan.yml), without the tests
# that link the system's OpenSSL (not instrumented: every byte it writes would look
# uninitialized) but don't say where it runs, as the others with it do (msan_openssl.h):
# sdcrypt, seal. Known reports to leave alone: tests/msan.supp.
option(SOS_TEST_MSAN "Build with MemorySanitizer (clang; SOS_TEST_SANITIZE=OFF)" OFF)
if (SOS_TEST_MSAN)
    if (SOS_TEST_SANITIZE)
        message(FATAL_ERROR "SOS_TEST_MSAN needs -DSOS_TEST_SANITIZE=OFF: MSan and ASan don't mix")
    endif()
    if (NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "SOS_TEST_MSAN needs clang (CC=clang)")
    endif()
    add_compile_options(-fsanitize=memory -fsanitize-memory-track-origins=2
        -fno-omit-frame-pointer -O1
        -fsanitize-ignorelist=${CMAKE_CURRENT_SOURCE_DIR}/msan.supp)
    add_link_options(-fsanitize=memory)
endif()
# Fortify: overflows that stay inside one object, such as a copy that runs past one struct
# field into the next field of the same struct. ASan doesn't see them (the bytes are valid
# memory); glibc's _FORTIFY_SOURCE=3 checks the copy against the field's size, and
# -fsanitize=bounds checks indexes into arrays with a known size. -O2, because Fortify needs
# the optimizer to know object sizes. Not with ASan: the two replace the same functions. CI runs
# it on every PR that changes C or the build (.github/workflows/ci.yml, job "fortify"); test_fortify checks it is active.
option(SOS_TEST_FORTIFY "Build with _FORTIFY_SOURCE=3 and -fsanitize=bounds (SOS_TEST_SANITIZE=OFF)" OFF)
if (SOS_TEST_FORTIFY)
    if (SOS_TEST_SANITIZE)
        message(FATAL_ERROR "SOS_TEST_FORTIFY needs -DSOS_TEST_SANITIZE=OFF: Fortify and ASan don't mix")
    endif()
    add_compile_options(-O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3
        -fsanitize=bounds -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=bounds)
endif()
# The host tests test the full build: every feature on (cmake/features.cmake,
# docs/design/build-features.md decision 4: SOS_HAVE_<NAME> is always defined).
foreach(f LUA HTTPD WIREGUARD NATIVE PYTHON AP FORWARD)
    add_compile_definitions(SOS_HAVE_${f}=1)
endforeach()
add_compile_definitions(SOS_HAVE_PROGRAMS_ONLY=0)      # this one leaves commands out
# The board family (cmake/board.cmake, core/pins.h): the Pico 2 family, except for a target that
# sets the property SOS_BOARD_PLUS2 (test_pin_cmd_plus2).
add_compile_definitions(
    $<IF:$<BOOL:$<TARGET_PROPERTY:SOS_BOARD_PLUS2>>,SOS_BOARD_PLUS2=1,SOS_BOARD_PLUS2=0>
    SOS_HAVE_SLOTS=0)
# The carrier (cmake/board.cmake): the host tests test the Adalogger's, card code included.
add_compile_definitions(SOS_CARRIER_ADALOGGER=1 SOS_HAVE_FILES=1)

# The PSRAM pool's sources (core/psheap.c over TLSF), for the suites built over a pool too
# (psram.md §7): those targets define SOS_PSHEAP_RESET, which lets a test set a fresh pool up.
set(SOS_PSHEAP_SRC ${SOS_ROOT}/src/core/psheap.c ${SOS_ROOT}/lib/tlsf/tlsf.c)
set_source_files_properties(${SOS_ROOT}/lib/tlsf/tlsf.c PROPERTIES COMPILE_OPTIONS -w)  # TLSF's own

# A suite too slow for one ctest case, as several that ctest runs side by side (test.h's names):
#   sos_split_test(<name> <executable> <part>=<test>[,<test>...] ...)
# makes <name>_<part> for each part, running only its tests, and <name> for all the others
# (--except). A test renamed or gone fails its case (test.h refuses a name no RUN() has).
function(sos_split_test name exe)
    set(all)
    foreach(p ${ARGN})
        if (NOT p MATCHES "^([a-z0-9_]+)=([a-z0-9_,]+)$")
            message(FATAL_ERROR "sos_split_test(${name}): \"${p}\" isn't <part>=<test>,...")
        endif()
        string(REPLACE "," ";" tests "${CMAKE_MATCH_2}")
        foreach(t ${tests})
            if (t IN_LIST all)
                message(FATAL_ERROR "sos_split_test(${name}): ${t} is in two parts")
            endif()
            list(APPEND all ${t})
        endforeach()
        add_test(NAME ${name}_${CMAKE_MATCH_1} COMMAND ${exe} ${tests})
    endforeach()
    add_test(NAME ${name} COMMAND ${exe} --except ${all})
    # A program that doesn't read its arguments would run every test in each part, and pass.
    add_test(NAME ${name}_takes_names COMMAND ${exe} no_such_test)
    set_tests_properties(${name}_takes_names PROPERTIES PASS_REGULAR_EXPRESSION "no test named no_such_test")
endfunction()

# The slow tests over the ext4 RAM disk: the sweeps (a workload cut after every write, or with
# every allocation failed) and the longest
# suites, 20 s to 150 s of a core each and about 70% of the suite's CPU time. They get
# the ctest label "sweep": tools/test-changed.py (pr-ready, CI on a pull request) leaves them out
# when a change touches nothing they are built from; `just test`, main and the nightly run them.
#   sos_sweep(<ctest name regex>...)      at the end of this file: the tests must exist
function(sos_sweep)
    get_property(all DIRECTORY PROPERTY TESTS)
    foreach(re ${ARGN})
        set(some ${all})
        list(FILTER some INCLUDE REGEX "${re}")
        if (NOT some)
            message(FATAL_ERROR "sos_sweep: no test matches \"${re}\"")
        endif()
        set_tests_properties(${some} PROPERTIES LABELS sweep)
    endforeach()
endfunction()

# Every TEST() in tests/*.c is RUN() by its suite: one that isn't compiles and passes unseen
# (#340). tools/lint-tests.sh, also part of `just lint`.
add_test(NAME tests_are_run COMMAND ${SOS_ROOT}/tools/lint-tests.sh ${SOS_ROOT})
# ... and lint-tests.sh itself: comments and `#if 0` don't count, indented TESTs do (#551).
add_test(NAME lint_tests_check COMMAND ${SOS_ROOT}/tools/test/lint-tests-test.sh)

# cmake/image-fits.cmake: the build's check that the image ends below the flash stores (#412).
add_test(NAME image_fits COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -DWORK=${CMAKE_CURRENT_BINARY_DIR}/image_fits -P ${CMAKE_CURRENT_SOURCE_DIR}/image_fits_test.cmake)
# cmake/no-scanf.cmake: the build's check that scanf isn't in the image (#123).
add_test(NAME no_scanf COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -DWORK=${CMAKE_CURRENT_BINARY_DIR}/no_scanf -P ${CMAKE_CURRENT_SOURCE_DIR}/no_scanf_test.cmake)
# cmake/hot-code.cmake: the Plus 2 W build's check that the hot code is in its groups.
add_test(NAME hot_code COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -DWORK=${CMAKE_CURRENT_BINARY_DIR}/hot_code -P ${CMAKE_CURRENT_SOURCE_DIR}/hot_code_test.cmake)
# cmake/ram-code.cmake: the build's check that the code in RAM is in one place.
add_test(NAME ram_code COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -DWORK=${CMAKE_CURRENT_BINARY_DIR}/ram_code -P ${CMAKE_CURRENT_SOURCE_DIR}/ram_code_test.cmake)
# cmake/aes-place.cmake: the check that AES is in RAM on the Plus 2 W and in flash on a Pico 2 W.
add_test(NAME aes_place COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -DWORK=${CMAKE_CURRENT_BINARY_DIR}/aes_place -P ${CMAKE_CURRENT_SOURCE_DIR}/aes_place_test.cmake)
# cmake/no-box.cmake: the check that `core1 box` is in test builds only.
add_test(NAME no_box COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -DWORK=${CMAKE_CURRENT_BINARY_DIR}/no_box -P ${CMAKE_CURRENT_SOURCE_DIR}/no_box_test.cmake)

# A usage line or a command's error printed with shell_printf() reaches a pipe or a `>` file;
# shell_eprintf() keeps it out (#369). tools/lint-messages.py, also part of `just lint`.
find_program(PYTHON3_EXE python3)
if (PYTHON3_EXE)
    add_test(NAME lint_messages COMMAND ${PYTHON3_EXE} ${SOS_ROOT}/tools/lint-messages.py ${SOS_ROOT})
    # tools/lint-console-only.py: a SHELL_ROOT command's page marks it console only (#542).
    add_test(NAME lint_console_only COMMAND ${PYTHON3_EXE} ${SOS_ROOT}/tools/lint-console-only.py ${SOS_ROOT})
    # tools/lint-fs-headers.py: lwext4's headers stay inside src/fs (#1198), on the tree and on
    # planted files.
    add_test(NAME lint_fs_headers COMMAND ${PYTHON3_EXE} ${SOS_ROOT}/tools/lint-fs-headers.py ${SOS_ROOT})
    add_test(NAME lint_fs_headers_check COMMAND ${SOS_ROOT}/tools/test/lint-fs-headers-test.sh)
    # tools/lint-sd-log.py: the card's core 1 code logs through sd_log() (card-jobs.md §5.4).
    add_test(NAME lint_sd_log COMMAND ${PYTHON3_EXE} ${SOS_ROOT}/tools/lint-sd-log.py ${SOS_ROOT})
    add_test(NAME lint_sd_log_check COMMAND ${SOS_ROOT}/tools/test/lint-sd-log-test.sh)
    # tools/lint-fixed-creds.py: every fixed credential outside src/fs is listed with its reason
    # (permissions.md §8, §14).
    add_test(NAME lint_fixed_creds COMMAND ${PYTHON3_EXE} ${SOS_ROOT}/tools/lint-fixed-creds.py ${SOS_ROOT})
    add_test(NAME lint_fixed_creds_check COMMAND ${SOS_ROOT}/tools/test/lint-fixed-creds-test.sh)
    # tools/gen_charwidth.py: src/shell/charwidth_table.h is what it generates, compared when this
    # python3 has the Unicode version the table was made from.
    add_test(NAME charwidth_table COMMAND ${PYTHON3_EXE} ${SOS_ROOT}/tools/gen_charwidth.py --check)
else()
    # Said, so a missing interpreter isn't a quietly shorter suite (CI fails on the warning, #551).
    message(WARNING "python3 not found: the lint_messages, lint_console_only, lint_fs_headers, lint_sd_log, lint_fixed_creds and charwidth_table tests are skipped")
endif()

# src/ssh/pico-sshd/ringbuffer.c: buffers for all SSH session I/O.
add_executable(test_ringbuffer test_ringbuffer.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c
    ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_ringbuffer PRIVATE ${SOS_ROOT}/src/ssh/pico-sshd/include ${SOS_ROOT}/src)
add_test(NAME ringbuffer COMMAND test_ringbuffer)

# src/shell/shell_core.c: shell line editing and output (commands are faked by the test),
# src/shell/clear_cmd.c, `clear`, and src/shell/script.c, `sh <file>` (over a fake card).
add_executable(test_shell_line test_shell_line.c ${SOS_ROOT}/src/shell/sudo.c ${SOS_ROOT}/src/make/make.c ${SOS_ROOT}/src/make/makefile.c stub_version.c ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/clear_cmd.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_shell_line PRIVATE ${SOS_ROOT}/src)
target_link_options(test_shell_line PRIVATE -Wl,--wrap=heap_zalloc_in)    # no memory for a job's entry
add_test(NAME shell_line COMMAND test_shell_line)
# The build that leaves the ported commands to their programs (SOS_FEATURE_PROGRAMS_ONLY): cases of its own.
add_executable(test_shell_line_programs_only test_shell_line.c ${SOS_ROOT}/src/shell/sudo.c ${SOS_ROOT}/src/make/make.c ${SOS_ROOT}/src/make/makefile.c stub_version.c ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/clear_cmd.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_shell_line_programs_only PRIVATE ${SOS_ROOT}/src)
target_link_options(test_shell_line_programs_only PRIVATE -Wl,--wrap=heap_zalloc_in)
target_compile_options(test_shell_line_programs_only PRIVATE -USOS_HAVE_PROGRAMS_ONLY -DSOS_HAVE_PROGRAMS_ONLY=1 -Wno-unused-function -Wno-unused-variable)
add_test(NAME shell_line_programs_only COMMAND test_shell_line_programs_only)
# What a build without Lua says of a script and of `lua`: one case of its own.
add_executable(test_shell_line_no_lua test_shell_line.c ${SOS_ROOT}/src/shell/sudo.c ${SOS_ROOT}/src/make/make.c ${SOS_ROOT}/src/make/makefile.c stub_version.c ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/clear_cmd.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_shell_line_no_lua PRIVATE ${SOS_ROOT}/src)
target_link_options(test_shell_line_no_lua PRIVATE -Wl,--wrap=heap_zalloc_in)    # no memory for a job's entry
target_compile_options(test_shell_line_no_lua PRIVATE -USOS_HAVE_LUA -DSOS_HAVE_LUA=0 -Wno-unused-function -Wno-unused-variable)
add_test(NAME shell_line_no_lua COMMAND test_shell_line_no_lua)
# And over a PSRAM pool (psram.md §7 phase 3, #1162): the same cases with `| more`'s capture,
# watch's, the chains' rings and the glob lists in the pool, then that they land and grow there,
# a full pool's fallback to SRAM, and a pool too small to grow them.
add_executable(test_shell_line_psram test_shell_line.c ${SOS_ROOT}/src/shell/sudo.c ${SOS_ROOT}/src/make/make.c ${SOS_ROOT}/src/make/makefile.c ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/clear_cmd.c
    ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_shell_line_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_link_options(test_shell_line_psram PRIVATE -Wl,--wrap=heap_zalloc_in)    # no memory for a job's entry
target_compile_definitions(test_shell_line_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_SHELL_PSRAM=1)
add_test(NAME shell_line_psram COMMAND test_shell_line_psram)

# src/net/tcpwnd.h: a connection's receive window held below TCP_WND and given back (#678),
# on the fake lwIP's pcb.
add_executable(test_tcpwnd test_tcpwnd.c)
target_include_directories(test_tcpwnd BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/lwip_fake
    ${SOS_ROOT}/src)
add_test(NAME tcpwnd COMMAND test_tcpwnd)

# lwIP's TCP with the patches in src/net/patches: the SDK's own lwIP, some of its
# files patched by cmake/lwip_patch.cmake as for the firmware, with config/lwipopts.h and
# a host port header (tests/stubs/lwip_host). The SDK: PICO_SDK_PATH from local.cmake or the
# environment (CI's setup action exports it to every job).
if (NOT DEFINED PICO_SDK_PATH)
    include(${SOS_ROOT}/local.cmake OPTIONAL)
endif()
if (NOT DEFINED PICO_SDK_PATH AND DEFINED ENV{PICO_SDK_PATH})
    set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
endif()
set(LWIP_HOST_ROOT ${PICO_SDK_PATH}/lib/lwip)
if (DEFINED PICO_SDK_PATH AND EXISTS ${LWIP_HOST_ROOT}/src/core/tcp_in.c)
    include(${SOS_ROOT}/cmake/lwip_patch.cmake)
    sos_lwip_patched_sources(${LWIP_HOST_ROOT} ${CMAKE_BINARY_DIR}/lwip_patched lwip_init_c
        lwip_tcp_in_c lwip_tcp_out_c lwip_dhcp_c lwip_etharp_c lwip_ip4_c)
    set(LWIP_HOST_SRC ${lwip_init_c} ${lwip_tcp_in_c} ${lwip_tcp_out_c} ${lwip_dhcp_c}
        ${lwip_etharp_c} ${lwip_ip4_c}
        ${LWIP_HOST_ROOT}/src/netif/ethernet.c)
    foreach(f def dns inet_chksum ip mem memp netif pbuf raw stats sys tcp timeouts udp)
        list(APPEND LWIP_HOST_SRC ${LWIP_HOST_ROOT}/src/core/${f}.c)
    endforeach()
    foreach(f acd autoip icmp igmp ip4_addr ip4_frag)
        list(APPEND LWIP_HOST_SRC ${LWIP_HOST_ROOT}/src/core/ipv4/${f}.c)
    endforeach()
    add_library(lwip_host STATIC ${LWIP_HOST_SRC} ${SOS_ROOT}/src/net/rxpool.c     # its hooks
        ${SOS_ROOT}/src/net/fw_in.c ${SOS_ROOT}/src/net/fw_pass.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c
        ${SOS_ROOT}/src/net/route.c ${SOS_ROOT}/src/net/route_out.c
        ${SOS_ROOT}/src/net/dns_servers.c ${SOS_ROOT}/src/net/dns_wifi.c ${SOS_ROOT}/src/net/dns_msg.c
        ${SOS_ROOT}/src/net/dns_local.c)
    target_include_directories(lwip_host PRIVATE ${SOS_ROOT}/src)
    target_include_directories(lwip_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/stubs/lwip_host
        ${SOS_ROOT}/config ${LWIP_HOST_ROOT}/src/include)
    target_compile_options(lwip_host PRIVATE -w)    # lwIP's own code, not ours to warn about
    # config/lwipopts.h's MEM_ALIGNMENT 4 is the board's (32-bit): on the host lwIP's pools hand
    # out structs with 8-byte pointers 4-aligned, which UBSan stops on, in lwIP and in the test.
    target_compile_options(lwip_host PUBLIC -fno-sanitize=alignment)
    add_executable(test_lwip_tcp_in test_lwip_tcp_in.c)
    target_include_directories(test_lwip_tcp_in PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lwip_tcp_in PRIVATE lwip_host)
    add_test(NAME lwip_tcp_in COMMAND test_lwip_tcp_in)
    # Frames that end inside a header: ARP, IPv4 and UDP.
    add_executable(test_lwip_short test_lwip_short.c)
    target_include_directories(test_lwip_short PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lwip_short PRIVATE lwip_host)
    add_test(NAME lwip_short COMMAND test_lwip_short)
    # SOF_REUSEADDR on the SSH server's listener (#903): a restart binds through TIME_WAIT.
    add_executable(test_lwip_reuse test_lwip_reuse.c)
    target_include_directories(test_lwip_reuse PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lwip_reuse PRIVATE lwip_host)
    add_test(NAME lwip_reuse COMMAND test_lwip_reuse)
    # src/net/rxpool.c, lwIP's hooks for what stays in the receive pool.
    add_executable(test_rxpool test_rxpool.c)
    target_include_directories(test_rxpool PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_rxpool PRIVATE lwip_host)
    add_test(NAME rxpool COMMAND test_rxpool)
    # src/net/dhcp_again.c, the request for an address sent again, over the same lwIP's DHCP client.
    add_executable(test_dhcp_again test_dhcp_again.c ${SOS_ROOT}/src/net/dhcp_again.c)
    target_include_directories(test_dhcp_again PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_dhcp_again PRIVATE lwip_host)
    add_test(NAME dhcp_again COMMAND test_dhcp_again)
    # src/net/fw_in.c, the filter for incoming traffic, in front of the same lwIP.
    add_executable(test_fw_in test_fw_in.c)
    target_include_directories(test_fw_in PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_fw_in PRIVATE lwip_host)
    add_test(NAME fw_in COMMAND test_fw_in)
    # The DHCP server's socket on the board's own network.
    add_executable(test_ap_dhcp test_ap_dhcp.c ${SOS_ROOT}/src/net/ap_dhcp.c ${SOS_ROOT}/src/net/dhcpd.c
        ${SOS_ROOT}/src/net/ap_dns.c ${SOS_ROOT}/src/net/dns_relay.c ${SOS_ROOT}/src/net/dnsd.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_ap_dhcp PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_ap_dhcp PRIVATE lwip_host)
    add_test(NAME ap_dhcp COMMAND test_ap_dhcp)
    # src/net/route_out.c, the routes in place of lwIP's own choice.
    add_executable(test_route_out test_route_out.c ${SOS_ROOT}/src/net/ap_conf.c)
    target_include_directories(test_route_out PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_route_out PRIVATE lwip_host)
    add_test(NAME route_out COMMAND test_route_out)
    # src/net/dns_wifi.c and dns_servers.c: lookups tied to Wi-Fi, and whose servers lwIP asks.
    add_executable(test_dns_wifi test_dns_wifi.c)
    target_include_directories(test_dns_wifi PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_dns_wifi PRIVATE lwip_host)
    add_test(NAME dns_wifi COMMAND test_dns_wifi)
    # The `fw` command over the real rules and trial.
    add_executable(test_fw_cmd test_fw_cmd.c ${SOS_ROOT}/src/net/fw_cmd.c ${SOS_ROOT}/src/net/fw_live.c
        ${SOS_ROOT}/src/net/net_change.c ${SOS_ROOT}/src/net/net_trial.c
        ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c ${SOS_ROOT}/src/shell/rights.c)
    target_include_directories(test_fw_cmd BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/wg_board
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}/stubs/lwip_host
        ${SOS_ROOT}/src ${SOS_ROOT}/config ${LWIP_HOST_ROOT}/src/include)
    add_test(NAME fw_cmd COMMAND test_fw_cmd)
    # The `route` command over the real table, and the trial it shares with `fw`.
    add_executable(test_route_cmd test_route_cmd.c ${SOS_ROOT}/src/net/route_cmd.c
        ${SOS_ROOT}/src/net/net_change.c ${SOS_ROOT}/src/net/net_trial.c ${SOS_ROOT}/src/net/route.c
        ${SOS_ROOT}/src/net/net_settings.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c ${SOS_ROOT}/src/shell/rights.c
        ${LWIP_HOST_ROOT}/src/core/def.c)
    target_include_directories(test_route_cmd BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/wg_board
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}/stubs/lwip_host
        ${SOS_ROOT}/src ${SOS_ROOT}/config ${LWIP_HOST_ROOT}/src/include)
    target_compile_definitions(test_route_cmd PRIVATE SOS_HAVE_WIREGUARD=1)
    add_test(NAME route_cmd COMMAND test_route_cmd)
else()
    message(WARNING "lwip_tcp_in test skipped: it needs the Pico SDK's lwIP (PICO_SDK_PATH)")
endif()

# src/core/version_text.c: the release tag in `git describe`, and the name `version` prints.
add_executable(test_version test_version.c ${SOS_ROOT}/src/core/version_text.c)
target_include_directories(test_version PRIVATE ${SOS_ROOT}/src)
add_test(NAME version COMMAND test_version)

# The file layer (src/fs) for host programs that build files.c's helpers or samepath.c on it
# (#1196). FS_LAYER_SRC alone gives the creds to a test that stands in for the helpers; with
# FS_MEM_SRC the layer reaches its backend in memory. Each test gives its backend to fs_init()
# where it sets its card up.
set(FS_LAYER_SRC ${SOS_ROOT}/src/fs/fs.c ${SOS_ROOT}/src/fs/fs_table.c)
# FS_MEM_SRC: the layer over its in-memory backend (src/fs/fs_mem.c), an ext4 card as the ext4
# backend shows it, with test hooks (fs_mem.h).
set(FS_MEM_SRC ${FS_LAYER_SRC} ${SOS_ROOT}/src/fs/fs_mem.c)

# src/files/files.c, ls.c and rm.c: the file commands' words (`cat 'my file'`), ls's listing, and the card side
# of tee and `>` under the real src/shell/pipe.c (when a file being written is synced), over the
# file layer's backend in memory (FS_MEM_SRC), the rest of the SD card stood in for (tests/stubs);
# and src/shell/cmdcheck.c, the command tables' rule. And chmod and chown (src/files/modes.c),
# with -R over a tree that reaches 511 bytes and one deeper than the walk goes (longtree.h, #1427).
add_executable(test_files ${SOS_ROOT}/src/core/loopwake.c test_files.c ${SOS_ROOT}/src/files/files.c
    ${SOS_ROOT}/src/files/ls.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/rm.c
    ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/files/path.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/cmdcheck.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/files/modes.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c ${SOS_ROOT}/src/shell/progline.c)
target_include_directories(test_files PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_files PRIVATE FS_MEM_ENTRIES=1024)   # 620 with 300 files and their copies
add_test(NAME files COMMAND test_files)

# src/ssh/sftp_fs.c: the SFTP server's file functions (when an upload's file is synced, #224),
# with the real src/files/files.c behind them, over the layer's backend in memory (FS_MEM_SRC).
add_executable(test_sftp_fs record_stub.c ${SOS_ROOT}/src/core/loopwake.c test_sftp_fs.c ${SOS_ROOT}/src/ssh/sftp_fs.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_sftp_fs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sftp ${SOS_ROOT}/src)
add_test(NAME sftp_fs COMMAND test_sftp_fs)

# src/files/files.c's credentials (the table behind files_cred(), docs/design/users.md §7) and the
# SFTP session being served, over the layer's backend in memory: who may change a protected path.
add_executable(test_cred record_stub.c ${SOS_ROOT}/src/core/loopwake.c test_cred.c ${SOS_ROOT}/src/ssh/sftp_fs.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_cred PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sftp ${SOS_ROOT}/src)
add_test(NAME cred COMMAND test_cred)

# src/shell/words.c: the shell's tokenizer (quotes, backslashes, operators) and the join.
# src/files/cardid.{c,h}: the card at an answer is the card asked about (#559), and named (#663).
add_executable(test_cardid test_cardid.c ${SOS_ROOT}/src/files/cardid.c)
target_include_directories(test_cardid PRIVATE ${SOS_ROOT}/src)
add_test(NAME cardid COMMAND test_cardid)

# src/files/readahead.c (#1007): the card layer's read-ahead, against a fake card: commands per
# scan, the volume's end, failed reads, and random reads and writes checked against the card.
add_executable(test_readahead test_readahead.c ${SOS_ROOT}/src/files/readahead.c)
target_include_directories(test_readahead PRIVATE ${SOS_ROOT}/src)
add_test(NAME readahead COMMAND test_readahead)

# src/files/sdfail.c: the failure kept of a card's last run of them, its texts, and which failed
# writes are logged.
add_executable(test_sdfail test_sdfail.c ${SOS_ROOT}/src/files/sdfail.c)
target_include_directories(test_sdfail PRIVATE ${SOS_ROOT}/src)
add_test(NAME sdfail COMMAND test_sdfail)

# src/files/bounce.c (docs/design/ext4.md §5.3): card sectors through an SRAM buffer, against a
# fake card: the chunks, the buffer the card is given, and a failed chunk.
add_executable(test_bounce test_bounce.c ${SOS_ROOT}/src/files/bounce.c)
target_include_directories(test_bounce PRIVATE ${SOS_ROOT}/src)
add_test(NAME bounce COMMAND test_bounce)
# src/files/card_erase.c: a whole card erased and looked at (`sd format erase`, `shred`).
add_executable(test_card_erase test_card_erase.c ${SOS_ROOT}/src/files/card_erase.c)
target_include_directories(test_card_erase PRIVATE ${SOS_ROOT}/src)
add_test(NAME card_erase COMMAND test_card_erase)

# src/files/scan.c: `sd scan`'s reading and judging (card-jobs.md §6), against a fake card: bad
# sectors named and merged, the driver's retries, slow blocks against the median, giving up after
# failed reads in a row, and the cap on listed ranges.
add_executable(test_scan test_scan.c ${SOS_ROOT}/src/files/scan.c)
target_include_directories(test_scan PRIVATE ${SOS_ROOT}/src)
add_test(NAME scan COMMAND test_scan)

# src/files/probe.c: `sd probe`'s writing, reading and judging (card-jobs.md §7), against a fake
# card that says it is bigger than it is (wrapping its writes, or dropping those past its end):
# the samples, the patterns, the real size from what came back, giving up, a stop, `full`, and the
# cap on listed ranges.
add_executable(test_probe test_probe.c ${SOS_ROOT}/src/files/probe.c)
target_include_directories(test_probe PRIVATE ${SOS_ROOT}/src)
add_test(NAME probe COMMAND test_probe)

# src/core/decimal.c: command-line decimals without the C library's floats (#512).
add_executable(test_decimal test_decimal.c ${SOS_ROOT}/src/core/decimal.c)
target_include_directories(test_decimal PRIVATE ${SOS_ROOT}/src)
add_test(NAME decimal COMMAND test_decimal)

# src/files/card_logline.h: the priority in front of a card job's log line, without sscanf (#123).
add_executable(test_card_logline test_card_logline.c)
target_include_directories(test_card_logline PRIVATE ${SOS_ROOT}/src)
add_test(NAME card_logline COMMAND test_card_logline)

# src/shell/fileform.c: `head [<n>] <file>`, `grep ... <file>`, `wc <file>` as `cat <file> | ...`
# (#715), the line's stages after them kept.
add_executable(test_fileform test_fileform.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_fileform PRIVATE ${SOS_ROOT}/src)
add_test(NAME fileform COMMAND test_fileform)

# src/shell/options.c: a command's options, as GNU's getopt() reads them.
add_executable(test_options test_options.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_options PRIVATE ${SOS_ROOT}/src)
add_test(NAME options COMMAND test_options)

add_executable(test_words test_words.c ${SOS_ROOT}/src/shell/words.c)
target_include_directories(test_words PRIVATE ${SOS_ROOT}/src)
add_test(NAME words COMMAND test_words)

# src/shell/glob.c: a pattern component against a name (* and ?, case folded, UTF-8), and the
# order of matches (docs/design/globbing.md, #970).
add_executable(test_glob test_glob.c ${SOS_ROOT}/src/shell/glob.c)
target_include_directories(test_glob PRIVATE ${SOS_ROOT}/src)
add_test(NAME glob COMMAND test_glob)

# src/shell/pipe.c: the pipeline stages (grep, head, tail, wc, tee), the line's grammar after
# the command, and the redirect.
add_executable(test_pipe test_pipe.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_pipe PRIVATE ${SOS_ROOT}/src)
add_test(NAME pipe COMMAND test_pipe)
# And over a PSRAM pool (psram.md §7 phase 3, #1162): the same cases with the rings in the pool,
# then that a ring lands and grows there, a full pool's fallback to SRAM, and a pool too small to
# grow it.
add_executable(test_pipe_psram test_pipe.c ${SOS_ROOT}/src/shell/pipe.c
    ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_pipe_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_pipe_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_PIPE_PSRAM=1)
add_test(NAME pipe_psram COMMAND test_pipe_psram)

# src/shell/byname.c: running a script by its name (docs/design/run-by-name.md): the name filter,
# the search for each caller, the first line's grammar and the refusals, against a faked card.
add_executable(test_byname test_byname.c ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c)
target_include_directories(test_byname PRIVATE ${SOS_ROOT}/src)
add_test(NAME byname COMMAND test_byname)

# src/shell/holdbuf.c: output held for a terminal that isn't there (#701).
add_executable(test_holdbuf test_holdbuf.c ${SOS_ROOT}/src/shell/holdbuf.c)
target_include_directories(test_holdbuf PRIVATE ${SOS_ROOT}/src)
add_test(NAME holdbuf COMMAND test_holdbuf)

# src/shell/login.c: the console's lock (password prompt, delays, the gate), with the real
# shell_core.c.
add_executable(test_login stub_sudo.c ${SOS_ROOT}/src/shell/rights.c test_login.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/login.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/console_hold.c ${SOS_ROOT}/src/shell/holdbuf.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_login PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_login PRIVATE SHELL_C="${SOS_ROOT}/src/shell/shell.c")
add_test(NAME login COMMAND test_login)

# src/net/wifi_pick.c: which saved Wi-Fi network to try.
# src/net/dns_stats.c: lookups counted as hits, misses and refusals, and the ring (#616).
add_executable(test_dns_stats test_dns_stats.c ${SOS_ROOT}/src/net/dns_stats.c)
target_include_directories(test_dns_stats PRIVATE ${SOS_ROOT}/src)
add_test(NAME dns_stats COMMAND test_dns_stats)

# src/net/dns_msg.c: a DNS query, and what counts as its answer.
add_executable(test_dns_msg test_dns_msg.c ${SOS_ROOT}/src/net/dns_msg.c)
target_include_directories(test_dns_msg PRIVATE ${SOS_ROOT}/src)
add_test(NAME dns_msg COMMAND test_dns_msg)

# src/net/resolve.c: lookups through lwIP's resolver, counted; a full table refused (#616).
add_executable(test_resolve test_resolve.c ${SOS_ROOT}/src/net/resolve.c ${SOS_ROOT}/src/net/dns_stats.c)
target_include_directories(test_resolve PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/resolve
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts ${SOS_ROOT}/src)
add_test(NAME resolve COMMAND test_resolve)

add_executable(test_wifi_pick test_wifi_pick.c ${SOS_ROOT}/src/net/wifi_pick.c)
target_include_directories(test_wifi_pick PRIVATE ${SOS_ROOT}/src)
add_test(NAME wifi_pick COMMAND test_wifi_pick)

# src/net/wifi_addrask.c: when the request for an address is sent again while joining.
add_executable(test_wifi_addrask test_wifi_addrask.c ${SOS_ROOT}/src/net/wifi_addrask.c)
target_include_directories(test_wifi_addrask PRIVATE ${SOS_ROOT}/src)
add_test(NAME wifi_addrask COMMAND test_wifi_addrask)

# src/net/wifi_keywait.c: the chip's wait for the first key message, by round of a join.
add_executable(test_wifi_keywait test_wifi_keywait.c ${SOS_ROOT}/src/net/wifi_keywait.c)
target_include_directories(test_wifi_keywait PRIVATE ${SOS_ROOT}/src)
add_test(NAME wifi_keywait COMMAND test_wifi_keywait)

# src/net/ap_order.h: when the board's own network starts beside a joined one.
add_executable(test_ap_order test_ap_order.c)
target_include_directories(test_ap_order PRIVATE ${SOS_ROOT}/src)
add_test(NAME ap_order COMMAND test_ap_order)

# src/net/ap_refused.c: WPA3 clients of the board's own network that were refused with an old key.
add_executable(test_ap_refused test_ap_refused.c ${SOS_ROOT}/src/net/ap_refused.c)
target_include_directories(test_ap_refused PRIVATE ${SOS_ROOT}/src)
add_test(NAME ap_refused COMMAND test_ap_refused)

# src/net/wifi_events.h: which of the chip's events the driver gets.
add_executable(test_wifi_events test_wifi_events.c)
target_include_directories(test_wifi_events PRIVATE ${SOS_ROOT}/src)
add_test(NAME wifi_events COMMAND test_wifi_events)

# src/net/wifi_sec.c: what an access point offers, and WPA2 or WPA3.
add_executable(test_wifi_sec test_wifi_sec.c ${SOS_ROOT}/src/net/wifi_sec.c)
target_include_directories(test_wifi_sec PRIVATE ${SOS_ROOT}/src)
add_test(NAME wifi_sec COMMAND test_wifi_sec)

# src/net/ap_channel.c: the channel for the board's own network, from what a scan heard.
add_executable(test_ap_channel test_ap_channel.c ${SOS_ROOT}/src/net/ap_channel.c)
target_include_directories(test_ap_channel PRIVATE ${SOS_ROOT}/src)
add_test(NAME ap_channel COMMAND test_ap_channel)

# src/net/wifi_names.c: the network names a scan saw, for Tab at an SSID question.
add_executable(test_wifi_names test_wifi_names.c ${SOS_ROOT}/src/net/wifi_names.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_wifi_names PRIVATE ${SOS_ROOT}/src)
add_test(NAME wifi_names COMMAND test_wifi_names)

# src/net/ping_msg.c: ping's arguments, echo requests and replies, and statistics.
add_executable(test_ping_msg test_ping_msg.c ${SOS_ROOT}/src/net/ping_msg.c)
target_include_directories(test_ping_msg PRIVATE ${SOS_ROOT}/src)
add_test(NAME ping_msg COMMAND test_ping_msg)

# src/core/failcount.c: the count of wrong console passwords kept in flash across reboots.
add_executable(test_failcount test_failcount.c ${SOS_ROOT}/src/core/failcount.c)
target_include_directories(test_failcount PRIVATE ${SOS_ROOT}/src)
add_test(NAME failcount COMMAND test_failcount)

# src/core/sudocheck.c: when an answer to `sudo` is checked, over the real count.
add_executable(test_sudocheck test_sudocheck.c ${SOS_ROOT}/src/core/sudocheck.c ${SOS_ROOT}/src/core/failcount.c)
target_include_directories(test_sudocheck PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME sudocheck COMMAND test_sudocheck)

# src/core/keymode.c: the console-only boot that asks for the password, a confirmation and the button.
add_executable(test_keymode test_keymode.c ${SOS_ROOT}/src/core/keymode.c)
target_include_directories(test_keymode PRIVATE ${SOS_ROOT}/src)
add_test(NAME keymode COMMAND test_keymode)

# src/core/keyburn.c: adding and revoking a boot key, against a model of OTP, with the power cut everywhere.
add_executable(test_keyburn test_keyburn.c ${SOS_ROOT}/src/core/keyburn.c ${SOS_ROOT}/src/core/bootkey.c
    ${SOS_ROOT}/src/core/statecheck.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_keyburn PRIVATE ${SOS_ROOT}/src)
add_test(NAME keyburn COMMAND test_keyburn)

# src/shell/keys.c: terminal key decoding (escape sequences to key codes).
add_executable(test_keys test_keys.c ${SOS_ROOT}/src/shell/keys.c)
target_include_directories(test_keys PRIVATE ${SOS_ROOT}/src)
add_test(NAME keys COMMAND test_keys)

# src/shell/lineedit.c: the shell's input line as an edit buffer (docs/design/line-editing.md).
add_executable(test_lineedit test_lineedit.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_lineedit PRIVATE ${SOS_ROOT}/src)
add_test(NAME lineedit COMMAND test_lineedit)
# src/shell/record.c: the tail of every logged change, who made it (docs/design/users.md §8.4).
add_executable(test_record test_record.c ${SOS_ROOT}/src/shell/record.c)
target_include_directories(test_record PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME record COMMAND test_record)
# src/shell/pin_cmd.c and src/core/pins.c: `pin` and the table of pin owners (#442).
add_executable(test_pin_cmd test_pin_cmd.c ${SOS_ROOT}/src/shell/pin_cmd.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/question.c
    ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_pin_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME pin_cmd COMMAND test_pin_cmd)

# `ps` and `kill`: the table, and what of it whom is shown (docs/design/ps-kill.md).
add_executable(test_ps_cmd test_ps_cmd.c ${SOS_ROOT}/src/shell/ps_cmd.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/script/script_opts.c
    ${SOS_ROOT}/src/shell/progmem_cmd.c ${SOS_ROOT}/src/shell/progmem_text.c ${SOS_ROOT}/src/core/sensors.c ${SOS_ROOT}/src/core/parts.c)
target_include_directories(test_ps_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_ps_cmd PRIVATE SOS_HAVE_FILES=1)
add_test(NAME ps_cmd COMMAND test_ps_cmd)
# src/shell/info_cmds.c: free, uname, date, sleep and df over made-up figures.
add_executable(test_info_cmds test_info_cmds.c ${SOS_ROOT}/src/shell/info_cmds.c ${SOS_ROOT}/src/shell/options.c
    ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/time/datefmt.c ${SOS_ROOT}/src/time/tzshow.c
    ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_info_cmds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${SOS_ROOT}/src)
target_compile_definitions(test_info_cmds PRIVATE SOS_HAVE_FILES=1 "SOS_BOARD_NAME=\"Pico 2 W\"")
add_test(NAME info_cmds COMMAND test_info_cmds)
# The same tests as the Pimoroni Pico Plus 2 W (docs/design/board-plus2w.md §3.2).
add_executable(test_pin_cmd_plus2 test_pin_cmd.c ${SOS_ROOT}/src/shell/pin_cmd.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/question.c
    ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_pin_cmd_plus2 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
set_target_properties(test_pin_cmd_plus2 PROPERTIES SOS_BOARD_PLUS2 ON)
add_test(NAME pin_cmd_plus2 COMMAND test_pin_cmd_plus2)
# src/shell/console_cmd.c: `console` and the UART console's setting (#1259).
add_executable(test_console_cmd test_console_cmd.c ${SOS_ROOT}/src/shell/console_cmd.c
    ${SOS_ROOT}/src/shell/rights.c)
target_include_directories(test_console_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME console_cmd COMMAND test_console_cmd)
add_executable(test_console_board test_console_board.c ${SOS_ROOT}/src/shell/console_board.c)
target_include_directories(test_console_board PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs/console_board ${SOS_ROOT}/src)
add_test(NAME console_board COMMAND test_console_board)
# src/shell/question.c: the takeover of an idle question is a recorded change that names the
# question's own command (docs/design/users.md §8.1, §8.4).
add_executable(test_question test_question.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/record.c)
target_include_directories(test_question PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME question COMMAND test_question)

# src/core/siphash.h: known answers
add_executable(test_siphash test_siphash.c)
target_include_directories(test_siphash PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME siphash COMMAND test_siphash)
add_executable(test_lineedit_render test_lineedit_render.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_lineedit_render PRIVATE ${SOS_ROOT}/src)
add_test(NAME lineedit_render COMMAND test_lineedit_render)

# apps/mail/proto/: IMAP responses, commands and folder names (docs/design/email.md, #374).
add_executable(test_imap test_imap.c ${SOS_ROOT}/apps/mail/proto/imap_parse.c
    ${SOS_ROOT}/apps/mail/proto/imap_cmd.c ${SOS_ROOT}/apps/mail/proto/mutf7.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_imap PRIVATE ${SOS_ROOT}/src)
add_test(NAME imap COMMAND test_imap)
# src/net/progress.h: the progress floor of HTTP bodies and IMAP answers (#532).
add_executable(test_progress test_progress.c)
target_include_directories(test_progress PRIVATE ${SOS_ROOT}/src)
add_test(NAME progress COMMAND test_progress)

add_executable(test_loophold test_loophold.c ${SOS_ROOT}/src/core/loophold.c)
target_include_directories(test_loophold PRIVATE ${SOS_ROOT}/src)
add_test(NAME loophold COMMAND test_loophold)
add_executable(test_load test_load.c ${SOS_ROOT}/src/core/load.c)
target_include_directories(test_load PRIVATE ${SOS_ROOT}/src)
add_test(NAME load COMMAND test_load)
# src/core/loopwake.c: the main loop's sleep (docs/design/wake-on-event.md §3.2).
add_executable(test_loopwake test_loopwake.c ${SOS_ROOT}/src/core/loopwake.c)
target_include_directories(test_loopwake PRIVATE ${SOS_ROOT}/src)
add_test(NAME loopwake COMMAND test_loopwake)
# src/core/meter.c: what a `time` line used (#1014).
add_executable(test_meter test_meter.c ${SOS_ROOT}/src/core/meter.c)
target_include_directories(test_meter PRIVATE ${SOS_ROOT}/src)
add_test(NAME meter COMMAND test_meter)

# src/core/core1_tick.h: when core 1's alarm fires next (docs/design/lua-arena.md §5.4).
add_executable(test_core1_tick test_core1_tick.c)
target_include_directories(test_core1_tick PRIVATE ${SOS_ROOT}/src)
add_test(NAME core1_tick COMMAND test_core1_tick)

# src/core/core1_regions.c: core 1's MPU table (docs/design/lua-arena.md §5.5).
add_executable(test_core1_regions test_core1_regions.c ${SOS_ROOT}/src/core/core1_regions.c)
target_include_directories(test_core1_regions PRIVATE ${SOS_ROOT}/src)
add_test(NAME core1_regions COMMAND test_core1_regions)

# src/core/memguard_plan.c: the MPU table for SOS's own code (docs/design/core0-mpu.md §3).
add_executable(test_memguard_plan test_memguard_plan.c ${SOS_ROOT}/src/core/memguard_plan.c
    ${SOS_ROOT}/src/core/core1_regions.c)
target_include_directories(test_memguard_plan PRIVATE ${SOS_ROOT}/src)
add_test(NAME memguard_plan COMMAND test_memguard_plan)

# src/core/core1_user_plan.c: the MPU table of a task without privilege (docs/design/script-box.md §3).
add_executable(test_core1_user_plan test_core1_user_plan.c ${SOS_ROOT}/src/core/core1_user_plan.c
    ${SOS_ROOT}/src/core/core1_regions.c ${SOS_ROOT}/src/core/core1_box_frame.c)
target_include_directories(test_core1_user_plan PRIVATE ${SOS_ROOT}/src)
add_test(NAME core1_user_plan COMMAND test_core1_user_plan)

# src/core/core1_stoprule.c: when a task that ignores a stop is cut off (lua-arena.md §5.7).
add_executable(test_core1_stoprule test_core1_stoprule.c ${SOS_ROOT}/src/core/core1_stoprule.c)
target_include_directories(test_core1_stoprule PRIVATE ${SOS_ROOT}/src)
add_test(NAME core1_stoprule COMMAND test_core1_stoprule)

# src/core/codearea.c: the copies of programs' code in flash, with the power cut at every step (#2153).
add_executable(test_codearea test_codearea.c ${SOS_ROOT}/src/core/codearea.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_codearea PRIVATE ${SOS_ROOT}/src)
add_test(NAME codearea COMMAND test_codearea)
# src/core/codeuse.c: how often programs were started, and when last (`progmem -v`).
add_executable(test_codeuse test_codeuse.c ${SOS_ROOT}/src/core/codeuse.c)
target_include_directories(test_codeuse PRIVATE ${SOS_ROOT}/src)
add_test(NAME codeuse COMMAND test_codeuse)

# src/shell/codecopy_cmd.c: what `progmem` says of the copies, and `progmem empty`.
add_executable(test_codecopy_cmd test_codecopy_cmd.c ${SOS_ROOT}/src/shell/codecopy_cmd.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/progmem_text.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/codearea.c ${SOS_ROOT}/src/core/codeuse.c ${SOS_ROOT}/src/core/sensors.c ${SOS_ROOT}/src/core/parts.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_codecopy_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_codecopy_cmd PRIVATE SOS_CODE_IN_FLASH=1)
add_test(NAME codecopy_cmd COMMAND test_codecopy_cmd)

# src/core/parts.c, which the test includes: what programs share, in every order of starts and ends
# (docs/design/shared-code.md §5). And src/shell/progmem_text.c.
add_executable(test_parts test_parts.c ${SOS_ROOT}/src/shell/progmem_text.c ${SOS_ROOT}/src/core/sensors.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_parts PRIVATE ${SOS_ROOT}/src)
add_test(NAME parts COMMAND test_parts)

# src/native/box_check.c and src/core/core1_box_frame.c: a native program's MPU table and addresses, and
# the frame a call leaves (native.md §4, §5).
add_executable(test_box_check test_box_check.c ${SOS_ROOT}/src/native/box_check.c
    ${SOS_ROOT}/src/core/core1_box_frame.c ${SOS_ROOT}/src/core/core1_regions.c)
target_include_directories(test_box_check PRIVATE ${SOS_ROOT}/src)
add_test(NAME box_check COMMAND test_box_check)

# src/files/openfiles.c: the open files of a native program or a script, and its calls on them (native.md
# §12), over the file layer's backend in memory.
add_executable(test_openfiles test_openfiles.c ${SOS_ROOT}/src/files/openfiles.c
    ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
target_include_directories(test_openfiles PRIVATE ${SOS_ROOT}/src)
add_test(NAME openfiles COMMAND test_openfiles)

# src/native/load*.c: a native program's file laid out and its addresses put in (docs/design/program-file.md).
add_executable(test_native_elf test_native_elf.c ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c)
target_include_directories(test_native_elf PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_native_elf PRIVATE NATIVE_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/native")
add_test(NAME native_elf COMMAND test_native_elf)
# The same with the two parts of a file that has two further from each other than they are in it.
add_executable(test_native_elf_apart test_native_elf.c ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c)
target_include_directories(test_native_elf_apart PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_native_elf_apart PRIVATE NATIVE_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/native" LOAD_APART=36864u)
add_test(NAME native_elf_apart COMMAND test_native_elf_apart)
find_program(ARM_GCC_EXE arm-none-eabi-gcc)
if (ARM_GCC_EXE)
    add_test(NAME native_fix_alone COMMAND ${CMAKE_COMMAND} -DGCC=${ARM_GCC_EXE} -DROOT=${SOS_ROOT}
             -DWORK=${CMAKE_CURRENT_BINARY_DIR}/native_fix_alone -P ${CMAKE_CURRENT_SOURCE_DIR}/native_fix_alone.cmake)
endif()

# src/core/core1.c as the Plus 2 W has it: how core 0 ends a task.
add_executable(test_core1_runner test_core1_runner.c ${SOS_ROOT}/src/core/runid.c ${SOS_ROOT}/src/core/core1.c ${SOS_ROOT}/src/core/core1_places.c ${SOS_ROOT}/src/core/core1_stoprule.c
    ${SOS_ROOT}/src/core/fault_rule.c)
target_include_directories(test_core1_runner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core1_runner/include ${SOS_ROOT}/src)
target_compile_options(test_core1_runner PRIVATE -USOS_BOARD_PLUS2 -DSOS_BOARD_PLUS2=1)
add_test(NAME core1_runner COMMAND test_core1_runner)

# src/native/run_call.c: a native program's calls looked at, and its arguments (native.md §12.2, §12.4).
add_executable(test_native_run test_native_run.c ${SOS_ROOT}/src/native/run_call.c ${SOS_ROOT}/src/native/box_check.c
    ${SOS_ROOT}/src/core/core1_regions.c)
target_include_directories(test_native_run PRIVATE ${SOS_ROOT}/src)
add_test(NAME native_run COMMAND test_native_run)
# src/native/run_core1.c, core 1's side whole, with the code region read-only as the MPU has it (needs Linux's mmap).
add_executable(test_core1_clear test_core1_clear.c ${SOS_ROOT}/src/core/core1_clear.c)
target_include_directories(test_core1_clear PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/clear ${SOS_ROOT}/src)
add_test(NAME core1_clear COMMAND test_core1_clear)
add_executable(test_native_core1 test_native_core1.c stub_core1_clear.c ${SOS_ROOT}/src/native/run_core1.c ${SOS_ROOT}/src/native/run_call.c
    ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c ${SOS_ROOT}/src/native/box_check.c
    ${SOS_ROOT}/src/core/core1_box_frame.c ${SOS_ROOT}/src/core/core1_box_sau.c
    ${SOS_ROOT}/src/core/core1_regions.c)
target_include_directories(test_native_core1 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/native_core1/include ${SOS_ROOT}/src)
target_compile_definitions(test_native_core1 PRIVATE NATIVE_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/native")
add_test(NAME native_core1 COMMAND test_native_core1)
# The same with shared libraries built in: a program without one goes the same way.
add_executable(test_native_core1_libs test_native_core1.c stub_core1_clear.c ${SOS_ROOT}/src/native/run_core1.c ${SOS_ROOT}/src/native/run_call.c
    ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c ${SOS_ROOT}/src/native/box_check.c
    ${SOS_ROOT}/src/core/core1_box_frame.c ${SOS_ROOT}/src/core/core1_box_sau.c
    ${SOS_ROOT}/src/core/core1_regions.c)
target_include_directories(test_native_core1_libs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/native_core1/include ${SOS_ROOT}/src)
target_compile_definitions(test_native_core1_libs PRIVATE NATIVE_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/native")
target_compile_definitions(test_native_core1_libs PRIVATE SOS_SHARED_LIBS=1)
add_test(NAME native_core1_libs COMMAND test_native_core1_libs)
# src/net/progconn.c: a program's connections (program-net.md), over a TLS that does what the test says.
add_executable(test_progconn test_progconn.c fake_tls.c ${SOS_ROOT}/src/net/progconn.c
    ${SOS_ROOT}/src/script/script_codec.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_progconn PRIVATE ${SOS_ROOT}/src)
add_test(NAME progconn COMMAND test_progconn)
# src/native/run_host.c, core 0's side whole.
set(NATIVE_HOST_SRC test_native_host.c fake_tls.c ${SOS_ROOT}/src/net/progconn.c ${SOS_ROOT}/src/script/script_codec.c
    ${SOS_ROOT}/src/native/run_host.c ${SOS_ROOT}/src/native/progrun.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/native/run_call.c
    ${SOS_ROOT}/src/native/codeload.c ${SOS_ROOT}/src/core/parts.c ${SOS_ROOT}/src/files/filehash.c ${SOS_ROOT}/src/files/rootalone.c ${SOS_ROOT}/src/files/maystart.c
    ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/files/openfiles.c ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/box_check.c ${SOS_ROOT}/src/core/core1_regions.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/edit/taskscreen.c ${SOS_ROOT}/src/script/script_screen_view.c ${SOS_ROOT}/src/edit/screen.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/progline.c ${FS_MEM_SRC})
add_executable(test_native_host ${NATIVE_HOST_SRC})
# And as a test build, which times the program's calls (`load polls`).
add_executable(test_native_host_timed ${NATIVE_HOST_SRC} ${SOS_ROOT}/src/core/polltime.c)
target_compile_definitions(test_native_host_timed PRIVATE SOS_TEST_COMMANDS=1)
# And without shared libraries, as the switch has it.
add_executable(test_native_host_one ${NATIVE_HOST_SRC})
# And with code that runs from flash (#2153): all of it once more, and what only that has.
add_executable(test_native_host_flash ${NATIVE_HOST_SRC} ${SOS_ROOT}/src/native/codecopy.c ${SOS_ROOT}/src/core/codearea.c ${SOS_ROOT}/src/core/codeuse.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
target_compile_definitions(test_native_host_flash PRIVATE SOS_SHARED_LIBS=1 SOS_CODE_IN_FLASH=1)
foreach(t native_host native_host_timed native_host_one native_host_flash)
    target_include_directories(test_${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/native_core1/include ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
    target_compile_definitions(test_${t} PRIVATE NATIVE_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/native")
    target_link_libraries(test_${t} PRIVATE wolfcrypt_host)
    target_link_options(test_${t} PRIVATE -Wl,--wrap=filehash_begin,--wrap=codeload_step)
    add_test(NAME ${t} COMMAND test_${t})
endforeach()
target_compile_definitions(test_native_host PRIVATE SOS_SHARED_LIBS=1)
target_compile_definitions(test_native_host_timed PRIVATE SOS_SHARED_LIBS=1)

# src/files/rootalone.c: is an open file root's alone, so that others may have what is in it?
add_executable(test_rootalone test_rootalone.c ${SOS_ROOT}/src/files/rootalone.c ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC} ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_rootalone PRIVATE ${SOS_ROOT}/src)
add_test(NAME rootalone COMMAND test_rootalone)
# src/files/maystart.c: who may start a native program.
add_executable(test_maystart test_maystart.c ${SOS_ROOT}/src/files/maystart.c ${SOS_ROOT}/src/files/rootalone.c ${SOS_ROOT}/src/files/path.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_maystart PRIVATE ${SOS_ROOT}/src)
add_test(NAME maystart COMMAND test_maystart)

# src/make/: `make`. Its runs over directories of this PC beside GNU make's over the same.
find_program(GNU_MAKE NAMES gmake make REQUIRED)
add_executable(test_make test_make.c ${SOS_ROOT}/src/make/make.c ${SOS_ROOT}/src/make/makefile.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_make PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_make PRIVATE _GNU_SOURCE GNU_MAKE="${GNU_MAKE}")
target_link_options(test_make PRIVATE -Wl,--wrap=mk_new,--wrap=mk_free)     # to read what a run has counted
sos_split_test(make test_make projects=projects random=random_projects patterns=random_patterns
               included=random_included refused=refused)
# ... and the card's side of it, through the file layer over its card in memory (over ext4 as its twin).
add_executable(test_make_fs test_make_fs.c ${SOS_ROOT}/src/make/make_fs.c ${SOS_ROOT}/src/files/path.c
    ${SOS_ROOT}/src/files/untrusted.c
    ${SOS_ROOT}/src/files/untrusted_warn.c
    ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
target_include_directories(test_make_fs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME make_fs COMMAND test_make_fs)

# src/core/fault_rule.[ch]: which hard faults end only core 1's task, and their text (§5.6).
add_executable(test_fault_rule test_fault_rule.c ${SOS_ROOT}/src/core/fault_rule.c)
target_include_directories(test_fault_rule PRIVATE ${SOS_ROOT}/src)
add_test(NAME fault_rule COMMAND test_fault_rule)

add_executable(test_polltime test_polltime.c ${SOS_ROOT}/src/core/polltime.c)
target_include_directories(test_polltime PRIVATE ${SOS_ROOT}/src)
add_test(NAME polltime COMMAND test_polltime)

add_executable(test_ledpat test_ledpat.c ${SOS_ROOT}/src/core/ledpat.c)
target_include_directories(test_ledpat PRIVATE ${SOS_ROOT}/src)
add_test(NAME ledpat COMMAND test_ledpat)

add_executable(test_pwrbtn test_pwrbtn.c ${SOS_ROOT}/src/core/pwrbtn.c)
target_include_directories(test_pwrbtn PRIVATE ${SOS_ROOT}/src)
add_test(NAME pwrbtn COMMAND test_pwrbtn)

add_executable(test_poweroff test_poweroff.c ${SOS_ROOT}/src/core/poweroff.c)
target_include_directories(test_poweroff PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_poweroff PRIVATE SOS_UPDATE_INSTALL=1)
add_test(NAME poweroff COMMAND test_poweroff)

add_executable(test_restart test_restart.c ${SOS_ROOT}/src/core/restart.c)
target_include_directories(test_restart PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME restart COMMAND test_restart)

add_executable(test_mail_session test_mail_session.c ${SOS_ROOT}/apps/mail/proto/session.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c
    ${SOS_ROOT}/apps/mail/proto/imap_parse.c ${SOS_ROOT}/apps/mail/proto/imap_cmd.c)
target_include_directories(test_mail_session PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_session COMMAND test_mail_session)
# apps/mail/proto/smtp_reply.c and smtp.c: SMTP replies, and a submission session against a small
# server (smtp_fake_server.c) (docs/design/email-send.md §5).
# apps/mail/proto/mime_enc.c: base64, quoted-printable and RFC 2047 encoders (email-send.md §4).
add_executable(test_mime_enc test_mime_enc.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c)
target_include_directories(test_mime_enc PRIVATE ${SOS_ROOT}/src)
add_test(NAME mime_enc COMMAND test_mime_enc)
# apps/mail/proto/draft.c: drafts as mail send reads them (docs/design/email-send.md §3).
add_executable(test_mail_draft test_mail_draft.c ${SOS_ROOT}/apps/mail/proto/draft.c)
target_include_directories(test_mail_draft PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_draft COMMAND test_mail_draft)
# apps/mail/proto/reply.c, reply_mark.c: mail reply's draft and mark (email-send.md §8).
set(MAIL_REPLY_SOURCES ${SOS_ROOT}/apps/mail/proto/reply.c ${SOS_ROOT}/apps/mail/proto/reply_mark.c
    ${SOS_ROOT}/apps/mail/proto/draft.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c
    ${SOS_ROOT}/apps/mail/proto/maildir.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c ${SOS_ROOT}/src/files/path.c)
add_executable(test_mail_reply test_mail_reply.c ${MAIL_REPLY_SOURCES})
target_include_directories(test_mail_reply PRIVATE ${SOS_ROOT}/src)
target_link_options(test_mail_reply PRIVATE -Wl,--wrap=malloc)
add_test(NAME mail_reply COMMAND test_mail_reply)
# apps/mail/proto/message.c: the message mail send builds from a draft (email-send.md §4).
add_executable(test_mail_message test_mail_message.c ${SOS_ROOT}/apps/mail/proto/message.c
    ${SOS_ROOT}/apps/mail/proto/draft.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c ${SOS_ROOT}/src/time/timeconv.c
    ${SOS_ROOT}/apps/mail/proto/header.c)
target_include_directories(test_mail_message PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_message COMMAND test_mail_message)
add_executable(test_smtp_reply test_smtp_reply.c ${SOS_ROOT}/apps/mail/proto/smtp_reply.c)
target_include_directories(test_smtp_reply PRIVATE ${SOS_ROOT}/src)
add_test(NAME smtp_reply COMMAND test_smtp_reply)
add_executable(test_smtp test_smtp.c smtp_fake_server.c ${SOS_ROOT}/apps/mail/proto/smtp.c
    ${SOS_ROOT}/apps/mail/proto/smtp_reply.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c)
target_include_directories(test_smtp PRIVATE ${SOS_ROOT}/src)
add_test(NAME smtp COMMAND test_smtp)
# apps/mail/proto/starttls.c: asking for TLS in the clear, and smtp.c after it (email.md §10).
add_executable(test_starttls test_starttls.c smtp_fake_server.c ${SOS_ROOT}/apps/mail/proto/starttls.c
    ${SOS_ROOT}/apps/mail/proto/smtp.c ${SOS_ROOT}/apps/mail/proto/smtp_reply.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c)
target_include_directories(test_starttls PRIVATE ${SOS_ROOT}/src)
add_test(NAME starttls COMMAND test_starttls)
add_executable(test_mail_maildir test_mail_maildir.c ${SOS_ROOT}/apps/mail/proto/maildir.c)
target_include_directories(test_mail_maildir PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_maildir COMMAND test_mail_maildir)
add_executable(test_mail_header test_mail_header.c ${SOS_ROOT}/apps/mail/proto/header.c
    ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_mail_header PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_header COMMAND test_mail_header)
# apps/mail/proto/summary.c, index.c: what `mail list` shows of a message and the folder's index of it
# (#961), the streaming header scan checked against mail_header_field().
set(MAIL_SUMMARY_SOURCES ${SOS_ROOT}/apps/mail/proto/summary.c ${SOS_ROOT}/apps/mail/proto/index.c
    ${SOS_ROOT}/apps/mail/proto/header.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c
    ${SOS_ROOT}/apps/mail/proto/mime_cs.c ${SOS_ROOT}/src/files/path.c)
add_executable(test_mail_index test_mail_index.c ${MAIL_SUMMARY_SOURCES})
target_include_directories(test_mail_index PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_index COMMAND test_mail_index)
# apps/mail/proto/mime_*.c: MIME decoding for reading stored mail (docs/design/email-mime.md, #374).
add_executable(test_mime_codec test_mime_codec.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c)
target_include_directories(test_mime_codec PRIVATE ${SOS_ROOT}/src)
add_test(NAME mime_codec COMMAND test_mime_codec)
add_executable(test_mime_html test_mime_html.c ${SOS_ROOT}/apps/mail/proto/mime_html.c)
target_include_directories(test_mime_html PRIVATE ${SOS_ROOT}/src)
add_test(NAME mime_html COMMAND test_mime_html)
add_executable(test_mime_hdr test_mime_hdr.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c
    ${SOS_ROOT}/apps/mail/proto/mime_cs.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_mime_hdr PRIVATE ${SOS_ROOT}/src)
add_test(NAME mime_hdr COMMAND test_mime_hdr)
add_executable(test_mime_parse test_mime_parse.c ${SOS_ROOT}/apps/mail/proto/mime_parse.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c
    ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_mime_parse PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_mime_parse PRIVATE MIME_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/mime")
add_test(NAME mime_parse COMMAND test_mime_parse)
# apps/mail/proto/mime_text.c: a stored message as text for reading (email-mime.md §7).
add_executable(test_mime_text test_mime_text.c ${SOS_ROOT}/apps/mail/proto/mime_text.c ${SOS_ROOT}/apps/mail/proto/mime_parse.c
    ${SOS_ROOT}/apps/mail/proto/mime_html.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_mime_text PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_mime_text PRIVATE MIME_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/mime")
add_test(NAME mime_text COMMAND test_mime_text)
# apps/mail/proto/limit.c: the words of the mail reader's limit (mail-reader-2.md §6).
add_executable(test_mail_limit test_mail_limit.c ${SOS_ROOT}/apps/mail/proto/limit.c)
target_include_directories(test_mail_limit PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_limit COMMAND test_mail_limit)

# src/shell/progline.c: the progress line of tar and fetch (#679, #677).
add_executable(test_progline test_progline.c ${SOS_ROOT}/src/shell/progline.c
    ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_progline PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME progline COMMAND test_progline)

# src/net/fetchline.c: fetch's status-line size, progress line and recent rate (#677).
add_executable(test_fetchline test_fetchline.c ${SOS_ROOT}/src/net/fetchline.c
    ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_fetchline PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME fetchline COMMAND test_fetchline)

# src/net/fetch.c: the temporary of a download (the request is the test's own).
add_executable(test_fetch test_fetch.c ${SOS_ROOT}/src/net/fetch.c ${SOS_ROOT}/src/net/fetchline.c
    ${SOS_ROOT}/src/net/http_msg.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/progline.c
    ${SOS_ROOT}/src/shell/charwidth.c ${FS_MEM_SRC})
target_include_directories(test_fetch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/fetch
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_fetch PRIVATE SOS_HAVE_FILES=1)
target_link_libraries(test_fetch PRIVATE wolfcrypt_host)
add_test(NAME fetch COMMAND test_fetch)

# src/shell/charwidth.c: terminal column widths (generated tables).
add_executable(test_charwidth test_charwidth.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_charwidth PRIVATE ${SOS_ROOT}/src)
add_test(NAME charwidth COMMAND test_charwidth)

# src/edit/editor.c: the full-screen editor's text, keys and screen.
add_executable(test_editor test_editor.c ${SOS_ROOT}/src/edit/editor.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_editor PRIVATE ${SOS_ROOT}/src)
add_test(NAME editor COMMAND test_editor)
# src/edit/fsterm.c: when the editor and the pager ask the terminal its size (KEY_RESIZED, #670).
# src/edit/watch_frame.c: watch's header and rows over screen.c, and its interval keys (#718).
add_executable(test_watch_frame test_watch_frame.c ${SOS_ROOT}/src/edit/watch_frame.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_watch_frame PRIVATE ${SOS_ROOT}/src)
add_test(NAME watch_frame COMMAND test_watch_frame)

add_executable(test_fsterm test_fsterm.c ${SOS_ROOT}/src/edit/fsterm.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_fsterm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME fsterm COMMAND test_fsterm)
# src/edit/fshost.c: the full-screen host, a stack of views on one raw-mode job (#963), with fake
# views over the real fsterm.c and screen.c.
add_executable(test_fshost test_fshost.c ${SOS_ROOT}/src/edit/fshost.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/edit/fsterm.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_fshost PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME fshost COMMAND test_fshost)
# src/edit/edit.c: `edit <file>` through the file layer over its card in memory (src/fs/fs_mem.c,
# FS_MEM_SRC): saving through <file>.~edit, what a leftover means, a file changed since it was
# opened, 64-bit sizes (#539), a full card, the shell's cred.
set(EDIT_CMD_WRAPS -Wl,--wrap=heap_release -Wl,--wrap=heap_zalloc_in -Wl,--wrap=fs_open -Wl,--wrap=fs_write
    -Wl,--wrap=fs_remove -Wl,--wrap=fs_rename)
add_executable(test_edit_cmd test_edit_cmd.c ${SOS_ROOT}/src/edit/edit.c ${SOS_ROOT}/src/edit/fsedit.c ${SOS_ROOT}/src/edit/fshost.c ${SOS_ROOT}/src/edit/editor.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
target_include_directories(test_edit_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_link_options(test_edit_cmd PRIVATE ${EDIT_CMD_WRAPS})
add_test(NAME edit_cmd COMMAND test_edit_cmd)
# And over a PSRAM pool, as the Plus 2 W has (psram.md §3.3, #1167): a plain file's text in the
# pool, a protected file's in SRAM however spelled, the room from the pool, a full pool's fallback.
get_target_property(edit_cmd_srcs test_edit_cmd SOURCES)
add_executable(test_edit_cmd_psram ${edit_cmd_srcs} ${SOS_PSHEAP_SRC})
target_include_directories(test_edit_cmd_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src
    ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_edit_cmd_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_EDIT_PSRAM=1)
target_link_options(test_edit_cmd_psram PRIVATE ${EDIT_CMD_WRAPS})
add_test(NAME edit_cmd_psram COMMAND test_edit_cmd_psram)
# And as a test build (SOS_TEST_COMMANDS: `mem limit edit`, psram.md phase 5): the cases above plus
# a raised limit's larger file.
add_executable(test_edit_cmd_limit ${edit_cmd_srcs} ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/core/memlimit.c)
target_include_directories(test_edit_cmd_limit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src
    ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_edit_cmd_limit PRIVATE SOS_PSHEAP_RESET=1 SOS_EDIT_PSRAM=1
    SOS_TEST_COMMANDS=1)
target_link_options(test_edit_cmd_limit PRIVATE ${EDIT_CMD_WRAPS})
add_test(NAME edit_cmd_limit COMMAND test_edit_cmd_limit)

# src/edit/fsedit.c: the editor as a view of the full-screen host (#965), opened by a program on
# text of its own: the save callback, how it ended, the caller's limit, the memory sizing, and the
# editor over another view. heap_alloc_in() and heap_zalloc_in() are wrapped to play a
# fragmented and a full heap.
add_executable(test_fsedit test_fsedit.c ${SOS_ROOT}/src/edit/fsedit.c ${SOS_ROOT}/src/edit/fshost.c ${SOS_ROOT}/src/edit/editor.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_fsedit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_link_options(test_fsedit PRIVATE -Wl,--wrap=heap_release -Wl,--wrap=heap_alloc_in
    -Wl,--wrap=heap_zalloc_in)
add_test(NAME fsedit COMMAND test_fsedit)

# src/edit/prompt.c: the bottom line of a full-screen view: text prompts, choices, messages (#964).
add_executable(test_prompt test_prompt.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_prompt PRIVATE ${SOS_ROOT}/src)
add_test(NAME prompt COMMAND test_prompt)

# src/edit/pager.c: the pager's window, keys and screen.
add_executable(test_pager test_pager.c ${SOS_ROOT}/src/edit/pager.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_pager PRIVATE ${SOS_ROOT}/src)
add_test(NAME pager COMMAND test_pager)

# src/edit/list.c: the list for full-screen programs (#966), through the terminal in termemu.h.
add_executable(test_list test_list.c ${SOS_ROOT}/src/edit/list.c ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c)
target_include_directories(test_list PRIVATE ${SOS_ROOT}/src)
add_test(NAME list COMMAND test_list)

# src/edit/view.c: `more <file>`, the pager as a view of the full-screen host: the real host and pager
# over a file on the card in memory (src/fs/fs_mem.c), the terminal in termemu.h.
add_executable(test_more test_more.c ${SOS_ROOT}/src/edit/view.c ${SOS_ROOT}/src/edit/pager.c ${SOS_ROOT}/src/edit/fshost.c
    ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/edit/screen.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
target_include_directories(test_more PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_link_options(test_more PRIVATE -Wl,--wrap=heap_zalloc_in
    -Wl,--wrap=heap_alloc_or_reclaim_in -Wl,--wrap=fs_read)
add_test(NAME more COMMAND test_more)
# And over a PSRAM pool (psram.md §5, #1162, #1167): a file's window in the pool, the view in SRAM,
# a full pool's fallback, and the pager's cases with their windows in the pool.
get_target_property(more_srcs test_more SOURCES)
add_executable(test_more_psram ${more_srcs} ${SOS_PSHEAP_SRC})
target_include_directories(test_more_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src
    ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_more_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_MORE_PSRAM=1)
target_link_options(test_more_psram PRIVATE -Wl,--wrap=heap_zalloc_in
    -Wl,--wrap=heap_alloc_or_reclaim_in -Wl,--wrap=fs_read)
add_test(NAME more_psram COMMAND test_more_psram)

# src/files/sums_parse.c: sha256sum's names, checksum lists and their lines, and which names a
# list may give.
add_executable(test_sums_parse test_sums_parse.c ${SOS_ROOT}/src/files/sums_parse.c)
target_include_directories(test_sums_parse PRIVATE ${SOS_ROOT}/src)
add_test(NAME sums_parse COMMAND test_sums_parse)

# src/files/path.c: path resolution for the file commands.
add_executable(test_path test_path.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_path PRIVATE ${SOS_ROOT}/src)
add_test(NAME path COMMAND test_path)

# src/files/partname.h: a writer's "<path>.part", a name too long for it cut on a character
# boundary (#768).
add_executable(test_partname test_partname.c)
target_include_directories(test_partname PRIVATE ${SOS_ROOT}/src)
add_test(NAME partname COMMAND test_partname)

# src/core/uptimereg.h: the uptime kept across resets, 32 bits vouched for by REG_COUNT (#898).
add_executable(test_uptimereg test_uptimereg.c)
target_include_directories(test_uptimereg PRIVATE ${SOS_ROOT}/src)
add_test(NAME uptimereg COMMAND test_uptimereg)

# src/core/utf8cut.h: UTF-8 cut to fit on a character boundary, from the start or the end (#886).
add_executable(test_utf8cut test_utf8cut.c)
target_include_directories(test_utf8cut PRIVATE ${SOS_ROOT}/src)
add_test(NAME utf8cut COMMAND test_utf8cut)

# src/lua/lua_sleep.h: sos.sleep(ms)'s deadline, any length honoured (#897).
add_executable(test_lua_sleep test_lua_sleep.c)
target_include_directories(test_lua_sleep PRIVATE ${SOS_ROOT}/src)
add_test(NAME lua_sleep COMMAND test_lua_sleep)

# src/script/script_http_ask.c: sos.http's request between the cores (docs/design/lua-arena.md §5.4).
add_executable(test_script_http_ask test_script_http_ask.c ${SOS_ROOT}/src/script/script_http_ask.c)
target_include_directories(test_script_http_ask PRIVATE ${SOS_ROOT}/src)
add_test(NAME script_http_ask COMMAND test_script_http_ask)

# src/files/bigjob.c: one archive job (fetch, gunzip, tar...) at a time across all shells.
add_executable(test_bigjob test_bigjob.c ${SOS_ROOT}/src/files/bigjob.c)
target_include_directories(test_bigjob PRIVATE ${SOS_ROOT}/src)
add_test(NAME bigjob COMMAND test_bigjob)

# src/core/config.c: checks of what is typed, key parsing, the lists.
add_executable(test_config test_config.c ${SOS_ROOT}/src/core/config.c)
target_include_directories(test_config PRIVATE ${SOS_ROOT}/src)
add_test(NAME config COMMAND test_config)

# src/core/chipinfo.c: the RP2350 revision's name, shown by `version`.
add_executable(test_chipinfo test_chipinfo.c ${SOS_ROOT}/src/core/chipinfo.c)
target_include_directories(test_chipinfo PRIVATE ${SOS_ROOT}/src)
add_test(NAME chipinfo COMMAND test_chipinfo)

# src/core/sensors.c: chip temperature and supply voltage: conversions, text, lowest and highest,
# when to log, and the scratch register form.
add_executable(test_sensors test_sensors.c ${SOS_ROOT}/src/core/sensors.c)
target_include_directories(test_sensors PRIVATE ${SOS_ROOT}/src)
add_test(NAME sensors COMMAND test_sensors)

# src/core/health.c: the health check framework (registry, results, scheduling, gates, text, the
# Lua record) and the seed checks' judging, with the log, the clock and the Lua writer stood in for.
add_executable(test_health ${SOS_ROOT}/src/core/loopwake.c test_health.c ${SOS_ROOT}/src/core/health.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/script/script_health_table.c)
target_include_directories(test_health PRIVATE ${SOS_ROOT}/src)
add_test(NAME health COMMAND test_health)
# src/shell/health_job.c: `health run` as a shell job, over the real checks' framework
add_executable(test_health_job test_health_job.c ${SOS_ROOT}/src/shell/health_job.c
    ${SOS_ROOT}/src/core/health.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/loopwake.c)
target_include_directories(test_health_job PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/httpd
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME health_job COMMAND test_health_job)

# src/core/rngmaster.c: the master DRBG's rules (#936): which source each seed comes from, the
# refusals, and the hourly reseed on a fake clock, with wolfCrypt, the TRNG and the log stood in.
add_executable(test_rngmaster test_rngmaster.c ${SOS_ROOT}/src/core/rngmaster.c)
target_include_directories(test_rngmaster PRIVATE ${SOS_ROOT}/src)
add_test(NAME rngmaster COMMAND test_rngmaster)

# src/core/rngkeys.c: the reseed before every key (health_keys_ready) and the hourly reseed's step
# in the main loop (#936), over the real health framework and master DRBG rules, with a stand-in
# trng check, TRNG, wolfCrypt and log.
add_executable(test_rngkeys ${SOS_ROOT}/src/core/loopwake.c test_rngkeys.c ${SOS_ROOT}/src/core/rngkeys.c
    ${SOS_ROOT}/src/core/rngmaster.c ${SOS_ROOT}/src/core/health.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_rngkeys PRIVATE ${SOS_ROOT}/src)
add_test(NAME rngkeys COMMAND test_rngkeys)

# src/core/hwtest.c: the boot tier's hardware checks, the pure half: the TRNG's startup tests
# (SP 800-90B repetition count and adaptive proportion) over made-up streams, and the judging of
# the trng, clocks and flash checks.
add_executable(test_hwtest test_hwtest.c ${SOS_ROOT}/src/core/hwtest.c)
target_include_directories(test_hwtest PRIVATE ${SOS_ROOT}/src)
target_link_libraries(test_hwtest PRIVATE m)
add_test(NAME hwtest COMMAND test_hwtest)

# src/core/clocks.c: `clocks`, its lines and arithmetic (docs/design/clocks.md).
add_executable(test_clocks test_clocks.c ${SOS_ROOT}/src/core/clocks.c
    ${SOS_ROOT}/src/core/decimal.c)
target_include_directories(test_clocks PRIVATE ${SOS_ROOT}/src)
add_test(NAME clocks COMMAND test_clocks)

# src/core/trng_dump.c: `health trng-dump`'s line format and accounting (#936), which
# tools/board/trng-dump.py reads back.
add_executable(test_trng_dump test_trng_dump.c ${SOS_ROOT}/src/core/trng_dump.c)
target_include_directories(test_trng_dump PRIVATE ${SOS_ROOT}/src)
add_test(NAME trng_dump COMMAND test_trng_dump)

# src/core/psramtest.c: `psram test`'s pure half (docs/design/psram.md §8): the patterns, the check
# of core 1's writer, the statistics, the figures' arithmetic and the chase ring.
add_executable(test_psramtest test_psramtest.c ${SOS_ROOT}/src/core/psramtest.c)
target_include_directories(test_psramtest PRIVATE ${SOS_ROOT}/src)
add_test(NAME psramtest COMMAND test_psramtest)

# src/core/statecheck.c: the checks of stored state, the pure half (docs/design/health.md §9.3):
# the judging of config, rootsecret, otp, failcount, hostkey and card from made-up inputs, the OTP
# row ECC against picotool's code, and the dev key hashes against keys/*.pem (with openssl).
add_executable(test_statecheck test_statecheck.c ${SOS_ROOT}/src/core/statecheck.c
               ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/core/bootkey.c)
target_include_directories(test_statecheck PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_statecheck PRIVATE SOS_KEYS_DIR="${SOS_ROOT}/keys")
add_test(NAME statecheck COMMAND test_statecheck)

# src/core/bgcheck.c: phase 4's checks, the pure half (docs/design/health.md §9.5): resets,
# rtc-drift (with the drift arithmetic in timeconv.c), heap-sum, core1 and the brownout detector.
add_executable(test_bgcheck test_bgcheck.c ${SOS_ROOT}/src/core/bgcheck.c
               ${SOS_ROOT}/src/core/resetwhy.c ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_bgcheck PRIVATE ${SOS_ROOT}/src)
add_test(NAME bgcheck COMMAND test_bgcheck)

# src/core/memtest.c: the `ram` check's march test (docs/design/health.md §9.7), over a simulated
# memory with one fault at a time (MEMTEST_HOOKS routes its reads and writes to the test).
add_executable(test_memtest test_memtest.c ${SOS_ROOT}/src/core/memtest.c)
target_include_directories(test_memtest PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_memtest PRIVATE MEMTEST_HOOKS)
add_test(NAME memtest COMMAND test_memtest)

# src/core/fullcheck.c: phase 5's checks, the pure half (docs/design/health.md §9.7): ram, image
# and sd-check judged from made-up inputs, and the walk over what the image's hash covers.
add_executable(test_fullcheck test_fullcheck.c ${SOS_ROOT}/src/core/fullcheck.c)
target_include_directories(test_fullcheck PRIVATE ${SOS_ROOT}/src)
add_test(NAME fullcheck COMMAND test_fullcheck)
add_executable(test_psramcheck test_psramcheck.c ${SOS_ROOT}/src/core/psramcheck.c)
target_include_directories(test_psramcheck PRIVATE ${SOS_ROOT}/src)
add_test(NAME psramcheck COMMAND test_psramcheck)

# src/core/countcheck.c: phase 6's checks, the pure half (docs/design/health.md §9.9): the
# windows, wifi, sd-bus and net-pools judged from made-up inputs, and the classifiers the counting
# hooks use, by the libraries' function names.
# With src/files/sdstat.c, the SD driver's debug-line hook, as an object of its own: the
# `sdstat-leaf` test checks that it references nothing but countcheck_sd_kind() (sdstat.h's rule:
# what the driver calls from inside itself counts and returns; logging there could reach the log
# files' writer, which mounts the card, from inside the driver's own error path).
add_library(sdstat_obj OBJECT ${SOS_ROOT}/src/files/sdstat.c)
target_include_directories(sdstat_obj PRIVATE ${SOS_ROOT}/src)
add_executable(test_countcheck test_countcheck.c ${SOS_ROOT}/src/core/countcheck.c
               $<TARGET_OBJECTS:sdstat_obj>)
target_include_directories(test_countcheck PRIVATE ${SOS_ROOT}/src)
add_test(NAME countcheck COMMAND test_countcheck)
add_test(NAME sdstat-leaf COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM}
         "-DOBJ=$<TARGET_OBJECTS:sdstat_obj>" -DALLOW=countcheck_sd_kind
         -P ${CMAKE_CURRENT_SOURCE_DIR}/leaf_check.cmake)

# src/core/heapwalk.c: `health heap-walk`'s walk of newlib's chunks and free lists, over arenas
# built in a buffer in newlib's layout.
add_executable(test_heapwalk test_heapwalk.c ${SOS_ROOT}/src/core/heapwalk.c)
target_include_directories(test_heapwalk PRIVATE ${SOS_ROOT}/src)
add_test(NAME heapwalk COMMAND test_heapwalk)

# src/core/resetwhy.c: the last reset's reason from the fault record, the watchdog and POWMAN
# CHIP_RESET (docs/design/health.md §9.5).
add_executable(test_resetwhy test_resetwhy.c ${SOS_ROOT}/src/core/resetwhy.c)
target_include_directories(test_resetwhy PRIVATE ${SOS_ROOT}/src)
add_test(NAME resetwhy COMMAND test_resetwhy)

# src/core/history.c: the history sector's format (reset history and the RTC drift baseline),
# over a buffer that behaves like NOR flash.
add_executable(test_history test_history.c ${SOS_ROOT}/src/core/history.c
               ${SOS_ROOT}/src/core/resetwhy.c)
target_include_directories(test_history PRIVATE ${SOS_ROOT}/src)
add_test(NAME history COMMAND test_history)

# src/core/slot.c: which update slot an image runs from, and how far it can be read there.
add_executable(test_slot test_slot.c ${SOS_ROOT}/src/core/slot.c)
target_include_directories(test_slot PRIVATE ${SOS_ROOT}/src)
add_test(NAME slot COMMAND test_slot)
add_executable(test_slot_4mb test_slot.c ${SOS_ROOT}/src/core/slot.c)     # the Pico 2 W's
target_include_directories(test_slot_4mb PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_slot_4mb PRIVATE SOS_SLOTS_4MB=1)
add_test(NAME slot_4mb COMMAND test_slot_4mb)
# src/core/updimg.c: the images `update install` takes.
add_executable(test_updimg test_updimg.c ${SOS_ROOT}/src/core/updimg.c)
target_include_directories(test_updimg PRIVATE ${SOS_ROOT}/src)
add_test(NAME updimg COMMAND test_updimg)
# src/core/updwrite.c: an image written to the idle slot, with the power cut at every point.
add_executable(test_updwrite test_updwrite.c ${SOS_ROOT}/src/core/updwrite.c
    ${SOS_ROOT}/src/core/updback.c
               ${SOS_ROOT}/src/core/updimg.c ${SOS_ROOT}/src/core/bootkey.c)
target_include_directories(test_updwrite PRIVATE ${SOS_ROOT}/src)
add_test(NAME updwrite COMMAND test_updwrite)

# src/core/updboard.c: the boards an image can be for, against the slots' and the stores' sizes.
add_executable(test_updboard test_updboard.c ${SOS_ROOT}/src/core/updboard.c)
target_include_directories(test_updboard PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_updboard PRIVATE FLASHLAYOUT_H="${SOS_ROOT}/src/core/flashlayout.h")
add_test(NAME updboard COMMAND test_updboard)

# src/core/updrules.c: which images `update install` takes.
add_executable(test_updrules test_updrules.c ${SOS_ROOT}/src/core/updrules.c
    ${SOS_ROOT}/src/core/slot.c ${SOS_ROOT}/src/core/bootkey.c)
target_include_directories(test_updrules PRIVATE ${SOS_ROOT}/src)
add_test(NAME updrules COMMAND test_updrules)

# src/core/updtrial.c: when an installed image is kept or given up, and the record of it.
add_executable(test_updtrial test_updtrial.c ${SOS_ROOT}/src/core/updtrial.c
    ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_updtrial PRIVATE ${SOS_ROOT}/src)
add_test(NAME updtrial COMMAND test_updtrial)
# src/core/updrun.c: a trial on the board, with the flash in memory and a boot ROM that goes wrong
# (tests/stubs/updrun).
add_executable(test_updrun test_updrun.c ${SOS_ROOT}/src/core/flashslot.c
    ${SOS_ROOT}/src/core/updtrial.c ${SOS_ROOT}/src/core/updimg.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_updrun BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/updrun
    ${SOS_ROOT}/src)
target_compile_definitions(test_updrun PRIVATE SOS_CODE_IN_FLASH=1)
add_test(NAME updrun COMMAND test_updrun)
add_executable(test_updrun_4mb test_updrun.c ${SOS_ROOT}/src/core/flashslot.c
    ${SOS_ROOT}/src/core/updtrial.c ${SOS_ROOT}/src/core/updimg.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_updrun_4mb BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/updrun
    ${SOS_ROOT}/src)
target_compile_definitions(test_updrun_4mb PRIVATE SOS_SLOTS_4MB=1)
add_test(NAME updrun_4mb COMMAND test_updrun_4mb)
# src/core/flashop.c: which stores it holds during a trial.
add_executable(test_flashop test_flashop.c ${SOS_ROOT}/src/core/flashop.c)
target_include_directories(test_flashop BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/updrun
    ${SOS_ROOT}/src)
add_test(NAME flashop COMMAND test_flashop)
# src/core/codeflash.c: the window in which programs run from flash, and what may be written there.
add_executable(test_codeflash test_codeflash.c ${SOS_ROOT}/src/core/codeflash.c)
target_include_directories(test_codeflash BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/updrun ${SOS_ROOT}/src)
# The chip's own number, for the check of the window's address: nothing reads through it here.
set_source_files_properties(${SOS_ROOT}/src/core/codeflash.c TARGET_DIRECTORY test_codeflash PROPERTIES COMPILE_DEFINITIONS "FAKE_XIP_BASE=0x10000000u")
add_test(NAME codeflash COMMAND test_codeflash)
add_test(NAME slots_agree COMMAND ${CMAKE_COMMAND} -DROOT=${SOS_ROOT}
         -P ${CMAKE_CURRENT_SOURCE_DIR}/slots_test.cmake)

# src/core/bootkey.c: the key an image is signed with, and its comparison with the boot keys
# in OTP (the `bootkey` command).
add_executable(test_bootkey test_bootkey.c ${SOS_ROOT}/src/core/bootkey.c)
target_include_directories(test_bootkey PRIVATE ${SOS_ROOT}/src)
add_test(NAME bootkey COMMAND test_bootkey)

# src/core/consoleonly.c: whether the board refuses unsealed records, from its marker's OTP rows.
add_executable(test_consoleonly test_consoleonly.c ${SOS_ROOT}/src/core/consoleonly.c
    ${SOS_ROOT}/src/core/bootkey.c)
target_include_directories(test_consoleonly PRIVATE ${SOS_ROOT}/src)
add_test(NAME consoleonly COMMAND test_consoleonly)

# tools/flash.sh: the guard that refuses to flash an image not signed with an accepted key.
find_program(BASH_EXE bash)
if (BASH_EXE)
    add_test(NAME flash_guard COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/flash-guard-test.sh)
    # tools/provision.sh: dev-1's slot and minimum-commit checks, dry runs only (#478).
    add_test(NAME provision_guard COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/provision-guard-test.sh)
    # tools/lint-printf.py: shell_printf()/shell_eprintf() formats short enough not to be cut (#650).
    add_test(NAME lint_printf COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/lint-printf-test.sh)
    # tools/lint-keys.sh and the pre-commit hook: no private key committed (#502).
    add_test(NAME lint_keys COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/lint-keys-test.sh)
    # tools/lint-shell.sh and the pre-commit hook: shellcheck on the scripts a commit adds or
    # changes, whatever their names, and on all of them when its settings change.
    find_program(SHELLCHECK_EXE shellcheck)
    if (SHELLCHECK_EXE)
        add_test(NAME lint_shell COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/lint-shell-test.sh)
    else()
        message(WARNING "shellcheck not found: the lint_shell test is skipped")
    endif()
    # cmake/version.cmake against a scratch repository with release tags (issue #658).
    add_test(NAME version_cmake COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/version-cmake-test.sh)
    # tools/release/gate.sh: a release is a tag on main whose CI passed (#658).
    add_test(NAME release_gate COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/release-gate-test.sh)
    # tools/release/notes.sh: the upgrade facts compare with the last release, not a candidate.
    add_test(NAME release_notes COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/release-notes-test.sh)
    # tools/release/no-image-check.py: no image in a release or a workflow artifact (THIRD_PARTY.md).
    add_test(NAME release_no_image COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/release-no-image-test.sh)
    # tools/release/source.sh: this tree and its submodules at their pins, committed files only.
    add_test(NAME release_source COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/release-source-test.sh)
    # tools/release/licenses.sh: the license bundle is written whole or not at all.
    add_test(NAME release_licenses COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/release-licenses-test.sh)
    # tools/man-bundle.sh: what each mode checks and rebuilds, and the archive's date.
    add_test(NAME man_bundle_date COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/man-bundle-test.sh)
    # cmake/deps.cmake and tools/deps.sh: each library's tree at the commit the checkout pins.
    add_test(NAME deps COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/deps-test.sh)
    # tools/build-dir.sh and `just clean-all`: a build directory's symlink to a place that isn't there. And the SDK's check.
    add_test(NAME build_setup COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/build-setup-test.sh)
    # tools/worktree.sh drop: refuses a worktree with uncommitted work unless --force (#479).
    add_test(NAME worktree_drop COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/worktree-drop-test.sh)
    # tools/clean-tmp.sh: which leftovers in a temporary directory go, and which stay.
    add_test(NAME clean_tmp COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/clean-tmp-test.sh)
    # tools/features.sh's guards: an unknown name, a symlinked lock, the lock's directory (#549).
    add_test(NAME features_names COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/features-names-test.sh)
    # tools/lint-app-versions.py: a changed app has a new number, on a small tree of its own.
    add_test(NAME lint_app_versions_check COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/lint-app-versions-test.sh)
    # tools/test-changed.py: which sweeps a change runs, on a small tree of its own.
    add_test(NAME test_changed COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/test-changed-test.sh)
    # tools/tidy-changed.sh: which sources a change checks.
    add_test(NAME tidy_changed COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/tidy-changed-test.sh)
    # tools/tidy-reads.py: which entries of the compile database are repeats.
    find_program(CLANG_SCAN_DEPS_EXE clang-scan-deps)
    if (CLANG_SCAN_DEPS_EXE)
        add_test(NAME tidy_reads COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/tidy-reads-test.sh)
    endif()
    # tools/pr-ready.sh: what it says when main has moved.
    add_test(NAME pr_ready_main COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/pr-ready-main-test.sh)
    # tools/seal-check.sh: a signed build seals again when picotool's seal wrote a bad signature.
    add_test(NAME seal_check COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/seal-check-test.sh)
    # tools/board/lock.sh: who has a test board (docs/development.md, "Boards and board slots").
    add_test(NAME board_lock COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/board-lock-test.sh)
    # tools/board/boardio.py: the slot check by exact name (#550).
    add_test(NAME board_scripts COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/board-scripts-test.sh)
    # tools/board/provision-board.py against a board in memory: what it sends, refuses and trusts.
    add_test(NAME provision_board COMMAND python3 ${SOS_ROOT}/tools/test/provision-board-test.py)
    # tools/board/beside.py against a board in memory, and the watcher scripts with each check spoiled.
    add_test(NAME board_beside COMMAND python3 ${SOS_ROOT}/tools/test/beside-test.py)
    # tools/board/bench.py: the comparison's verdicts, the test data, the guards before a run.
    add_test(NAME board_bench COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/bench-test.sh)
    # tools/link-orders.py: the orders' lines, equal places from a map, the verdicts, what stops a run.
    add_test(NAME link_orders COMMAND python3 ${SOS_ROOT}/tools/test/link-orders-test.py)
    # tools/hot-code.py: the groups' sizes against the recorded ones, what a profile says about them.
    add_test(NAME hot_code_report COMMAND python3 ${SOS_ROOT}/tools/test/hot-code-test.py)
    # tools/board/perm-soak.py: the model, the seed, the refusal classifier and the readers against
    # fake board output, and the guards before a run.
    add_test(NAME board_perm_soak COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/perm-soak-test.sh)
    # Not here on purpose: tools/test/torture-test.sh, the test of tools/board/torture.py. The load test
    # is for sizing the board's limits, not part of the standard tests: its own test is run by hand.
    # tools/board/card-bench.py: its readers on a real transcript's lines, and whole runs against a
    # fake board: the serial refusal, questions answered 'no', the clock and the mount put back.
    add_test(NAME board_card_bench COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/card-bench-test.sh)
    # Timed waits (queue order, a stopped waiter leaving): alone, not beside the heavy suites,
    # until the rare failure under full parallel load is understood (#399).
    set_tests_properties(board_lock PROPERTIES RUN_SERIAL TRUE)
else()
    message(WARNING "bash not found: the flash_guard, provision_guard, worktree_drop, seal_check, "
                    "board_lock, board_scripts and features_names tests are skipped")
endif()

# src/core/heaptag.c: heap use by feature (the `mem` command's breakdown).
add_executable(test_heaptag test_heaptag.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_heaptag PRIVATE ${SOS_ROOT}/src)
# The full build: the ext4 tag is built too (SOS_HAVE_FILES, as every test has it).
add_test(NAME heaptag COMMAND test_heaptag)
# The PSRAM pool (docs/design/psram.md §4.6): TLSF over a buffer, alone and under heaptag.c
# (SOS_PSHEAP_SRC, set at the top).
add_executable(test_psheap test_psheap.c ${SOS_PSHEAP_SRC})
target_include_directories(test_psheap PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_psheap PRIVATE SOS_PSHEAP_RESET=1)
add_test(NAME psheap COMMAND test_psheap)
add_executable(test_heaptag_psram test_heaptag_psram.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_PSHEAP_SRC})
target_include_directories(test_heaptag_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_heaptag_psram PRIVATE SOS_PSHEAP_RESET=1)
set_target_properties(test_heaptag_psram PROPERTIES SOS_BOARD_PLUS2 ON)    # fs/fs.h's FS_HEAP_FILES
add_test(NAME heaptag_psram COMMAND test_heaptag_psram)

# src/core/memhold.c's PSRAM side (`mem hold psram`, #1120), over the same pool.
add_executable(test_memhold_psram test_memhold_psram.c ${SOS_ROOT}/src/core/memhold.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_PSHEAP_SRC})
target_include_directories(test_memhold_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs/netrand)
target_compile_definitions(test_memhold_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_TEST_COMMANDS=1)
add_test(NAME memhold_psram COMMAND test_memhold_psram)

# src/core/memlimit.c: a test build's tunable memory limits (`mem limit`, #1111 phase 1c).
add_executable(test_memlimit test_memlimit.c ${SOS_ROOT}/src/core/memlimit.c)
target_include_directories(test_memlimit PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_memlimit PRIVATE SOS_TEST_COMMANDS=1)
add_test(NAME memlimit COMMAND test_memlimit)
add_executable(test_memlimit_plus2 test_memlimit.c ${SOS_ROOT}/src/core/memlimit.c)
set_target_properties(test_memlimit_plus2 PROPERTIES SOS_BOARD_PLUS2 ON)
target_include_directories(test_memlimit_plus2 PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_memlimit_plus2 PRIVATE SOS_TEST_COMMANDS=1)
add_test(NAME memlimit_plus2 COMMAND test_memlimit_plus2)

# src/core/log.c: log levels, console output with input-line redraw, RAM history.
add_executable(test_log test_log.c ${SOS_ROOT}/src/core/log.c)
target_include_directories(test_log PRIVATE ${SOS_ROOT}/src)
add_test(NAME log COMMAND test_log)

# src/core/logfile.c (with log.c): log files on the SD card.
add_executable(test_logfile test_logfile.c ${SOS_ROOT}/src/core/logfile.c
    ${SOS_ROOT}/src/core/log.c)
target_include_directories(test_logfile PRIVATE ${SOS_ROOT}/src)
add_test(NAME logfile COMMAND test_logfile)

# src/time/timeconv.c: Unix time <-> calendar and PCF8523 RTC registers.
add_executable(test_timeconv test_timeconv.c ${SOS_ROOT}/src/time/timeconv.c
               ${SOS_ROOT}/src/time/utc_libc.c)
target_include_directories(test_timeconv PRIVATE ${SOS_ROOT}/src)
add_test(NAME timeconv COMMAND test_timeconv)

# src/time/timetrust.c: trusting the clock (#488): the floor, the boot check, the relaxed retry's
# rule and `timectl set`'s value.
add_executable(test_timetrust test_timetrust.c ${SOS_ROOT}/src/time/timetrust.c
               ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_timetrust PRIVATE ${SOS_ROOT}/src)
add_test(NAME timetrust COMMAND test_timetrust)

# src/time/tzrule.c: POSIX TZ rules and local time, checked against the C library for every zone
# in tz/zones.bundle.
add_executable(test_tzrule test_tzrule.c ${SOS_ROOT}/src/time/tzrule.c
               ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_tzrule PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_tzrule PRIVATE TZ_BUNDLE="${SOS_ROOT}/tz/zones.bundle")
add_test(NAME tzrule COMMAND test_tzrule)

# src/cron/cron_sched.c: cron's schedules, due minutes, next runs, the tick across DST changes and
# clock steps, and cron.tab lines (#673).
add_executable(test_cron_sched test_cron_sched.c ${SOS_ROOT}/src/cron/cron_sched.c
               ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_cron_sched PRIVATE ${SOS_ROOT}/src)
add_test(NAME cron_sched COMMAND test_cron_sched)

# src/script/script_opts.c: `lua`'s -p and -m <size> (#1137), shared with cron's Lua tasks: the sizes
# and their suffixes, the range, the order, an option twice.
add_executable(test_script_opts test_script_opts.c ${SOS_ROOT}/src/script/script_opts.c)
target_include_directories(test_script_opts PRIVATE ${SOS_ROOT}/src)
add_test(NAME script_opts COMMAND test_script_opts)

# src/cron/cron.c: the table and its file, cron add's checks, the tick, one task at a time on a
# non-admin runner with its output in the log, the time limit, cron stop/off, the crash marker.
add_executable(test_cron stub_sudo.c test_cron.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/byname.c
    ${SOS_ROOT}/src/cron/cron.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/script/script_rights.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/cron/cron_sched.c ${SOS_ROOT}/src/time/timeconv.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c
    ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_cron PRIVATE ${SOS_ROOT}/src)
# heap_alloc() wrapped: the table loaded while small allocations fail (#889).
target_link_options(test_cron PRIVATE -Wl,--wrap=heap_alloc)
add_test(NAME cron COMMAND test_cron)
# The same with SOS_FEATURE_PROGRAMS_ONLY: a case of its own.
add_executable(test_cron_programs_only stub_sudo.c test_cron.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/byname.c
    ${SOS_ROOT}/src/cron/cron.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/script/script_rights.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/cron/cron_sched.c ${SOS_ROOT}/src/time/timeconv.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c
    ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_cron_programs_only PRIVATE ${SOS_ROOT}/src)
target_link_options(test_cron_programs_only PRIVATE -Wl,--wrap=heap_alloc)
target_compile_options(test_cron_programs_only PRIVATE -USOS_HAVE_PROGRAMS_ONLY -DSOS_HAVE_PROGRAMS_ONLY=1 -Wno-unused-function -Wno-unused-variable)
add_test(NAME cron_programs_only COMMAND test_cron_programs_only)
# And over a PSRAM pool (psram.md §7 phase 3, #1164): the same cases with the task's runner in the
# pool, then that it lands there and a full pool's fallback to SRAM.
add_executable(test_cron_psram stub_sudo.c test_cron.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/shell/byname.c
    ${SOS_ROOT}/src/cron/cron.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/script/script_rights.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/cron/cron_sched.c ${SOS_ROOT}/src/time/timeconv.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/script.c ${SOS_ROOT}/src/shell/holdbuf.c
    ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/shell/lineedit.c
    ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/shell/keys.c
    ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_cron_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_cron_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_CRON_PSRAM=1)
target_link_options(test_cron_psram PRIVATE -Wl,--wrap=heap_alloc)
add_test(NAME cron_psram COMMAND test_cron_psram)

# src/cron/cron_file.c: cron's table files through the file layer, over its card in memory
# (FS_MEM_SRC; over ext4 as its twin), and the cred they're changed with (FS_ROOT: the table
# is the console's).
add_executable(test_cron_file test_cron_file.c ${SOS_ROOT}/src/cron/cron_file.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
target_include_directories(test_cron_file PRIVATE ${SOS_ROOT}/src)
target_link_options(test_cron_file PRIVATE -Wl,--wrap=fs_open -Wl,--wrap=fs_mkdir
    -Wl,--wrap=fs_rename -Wl,--wrap=fs_remove)
add_test(NAME cron_file COMMAND test_cron_file)

# src/files/motd.c: the message shown at a login.
add_executable(test_motd test_motd.c ${SOS_ROOT}/src/files/motd.c ${SOS_ROOT}/src/files/path.c
    ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
target_include_directories(test_motd PRIVATE ${SOS_ROOT}/src)
target_link_options(test_motd PRIVATE -Wl,--wrap=fs_open)
add_test(NAME motd COMMAND test_motd)

# src/time/tzshow.c: times shown to a person in the saved zone (#672), DST changes included.
add_executable(test_tzshow test_tzshow.c ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c
               ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_tzshow PRIVATE ${SOS_ROOT}/src)
add_test(NAME tzshow COMMAND test_tzshow)

# src/time/tzbundle.c: looking zones up in tz/zones.bundle, and the names offered for a typo
add_executable(test_tzbundle test_tzbundle.c ${SOS_ROOT}/src/time/tzbundle.c
               ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_tzbundle PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_tzbundle PRIVATE TZ_BUNDLE="${SOS_ROOT}/tz/zones.bundle")
add_test(NAME tzbundle COMMAND test_tzbundle)

# src/time/nts_ke.c: NTS-KE request encoding and response parsing (RFC 8915).
add_executable(test_nts_ke test_nts_ke.c ${SOS_ROOT}/src/time/nts_ke.c)
target_include_directories(test_nts_ke PRIVATE ${SOS_ROOT}/src)
add_test(NAME nts_ke COMMAND test_nts_ke)

# src/time/nts_ntp.c: NTS-protected NTP packets (RFC 8915 section 5), with a stand-in AEAD.
add_executable(test_nts_ntp test_nts_ntp.c ${SOS_ROOT}/src/time/nts_ntp.c)
target_include_directories(test_nts_ntp PRIVATE ${SOS_ROOT}/src)
add_test(NAME nts_ntp COMMAND test_nts_ntp)

# src/time/nts.c: a sync (key exchange, then queries) against a fake TLS connection, lwIP and NTS
# server, with stand-ins for the TLS exporter and AES-SIV (tests/stubs/nts); unchecked keys (#487).
add_executable(test_nts_sync test_nts_sync.c ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/time/nts.c
               ${SOS_ROOT}/src/time/nts_ke.c ${SOS_ROOT}/src/time/nts_ntp.c
               ${SOS_ROOT}/src/time/timetrust.c ${SOS_ROOT}/src/time/timeconv.c
               ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_nts_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts
    ${SOS_ROOT}/src)
target_compile_definitions(test_nts_sync PRIVATE SOS_NTS_SERVER="nts.example")
add_test(NAME nts_sync COMMAND test_nts_sync)

# src/time/timesync.c: several syncs in a row, over the real NTS code and the history sector in RAM.
add_executable(test_clock_sync test_clock_sync.c
               ${SOS_ROOT}/src/time/timesync.c ${SOS_ROOT}/src/time/timetrust.c
               ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/time/nts.c
               ${SOS_ROOT}/src/time/nts_ke.c ${SOS_ROOT}/src/time/nts_ntp.c
               ${SOS_ROOT}/src/tls/tls_admit.c ${SOS_ROOT}/src/core/history.c
               ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_clock_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/clocksync
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts ${SOS_ROOT}/src)
target_compile_definitions(test_clock_sync PRIVATE SOS_NTS_SERVER="nts.example"
    SOS_NTP_SERVER="ntp.example" SOS_BUILD_EPOCH=1790812800LL
    gettimeofday=fake_gettimeofday settimeofday=fake_settimeofday)
add_test(NAME clock_sync COMMAND test_clock_sync)

# src/tls/certbundle.c: PEM bundles and DER certificates for /certs/roots.pem (base64 from config.c).
add_executable(test_certbundle test_certbundle.c ${SOS_ROOT}/src/tls/certbundle.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
target_include_directories(test_certbundle PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_certbundle PRIVATE CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs")
add_test(NAME certbundle COMMAND test_certbundle)

# tools/host/mkconfig.c: the provisioning file and the config image written by tools/provision.sh.
add_executable(test_mkconfig test_mkconfig.c ${SOS_ROOT}/tools/host/mkconfig.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c
    ${SOS_ROOT}/src/core/setrec.c ${SOS_ROOT}/src/core/settab.c ${SOS_ROOT}/src/core/setrecords.c
    ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/core/sensors.c
    ${SOS_ROOT}/src/time/tzbundle.c ${SOS_ROOT}/src/time/tzrule.c
    ${SOS_ROOT}/tools/host/hostsha256.c ${SOS_ROOT}/src/tls/certbundle.c ${SOS_ROOT}/src/core/heaptag.c)
file(SHA256 ${CMAKE_CURRENT_SOURCE_DIR}/data/certs/root_a.pem SOS_ROOT_A_SHA256)
target_compile_definitions(test_mkconfig PRIVATE MKCONFIG_NO_MAIN
    TZ_BUNDLE="${SOS_ROOT}/tz/zones.bundle"
    CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs" ROOT_A_SHA256="${SOS_ROOT_A_SHA256}")
target_include_directories(test_mkconfig PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/tools/host)
add_test(NAME mkconfig COMMAND test_mkconfig)

# The `user`, `key`, `group` and `id` commands (src/ssh/ssh_cmd.c, group_cmd.c) over the real
# configuration code, in a stand-in shell: forms, gates, refusals, the key lists, the groups
# (docs/design/users.md §9, groups.md §7).
add_executable(test_user_cmd test_user_cmd.c ${SOS_ROOT}/src/ssh/ssh_cmd.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/ssh/group_cmd.c
    ${SOS_ROOT}/src/shell/rights.c
    ${SOS_ROOT}/src/shell/record.c
    ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/rights.c
    ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c
    ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/core/sensors.c
    ${SOS_ROOT}/src/time/tzbundle.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_user_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_test(NAME user_cmd COMMAND test_user_cmd)

# A tripwire over the sources: every rights gate (shell_require_root(), shell_require_console(),
# the predicates and the channel reads) is counted per file, so one added or moved is classified
# on purpose (docs/design/users.md §8).
add_executable(test_gates test_gates.c)
target_include_directories(test_gates PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_gates PRIVATE SRC_DIR="${SOS_ROOT}/src" MAN_DIR="${SOS_ROOT}/man")
add_test(NAME gates COMMAND test_gates)

# The SSH login decision (src/ssh/ssh_login.c) over the real configuration code: name against key,
# and what keeps a session alive when keys and users change (docs/design/users.md §5).
add_executable(test_ssh_login test_ssh_login.c ${SOS_ROOT}/src/ssh/ssh_login.c
    ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c
    ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/core/sensors.c
    ${SOS_ROOT}/src/time/tzbundle.c ${SOS_ROOT}/src/time/tzrule.c)
target_include_directories(test_ssh_login PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_test(NAME ssh_login COMMAND test_ssh_login)

# src/shell/termtext.c: outside text made safe for the terminal (C0/C1 controls, UTF-8).
add_executable(test_termtext test_termtext.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_termtext PRIVATE ${SOS_ROOT}/src)
add_test(NAME termtext COMMAND test_termtext)

# src/tls/tls_admit.c: which new TLS connections may open (slots kept for the system, heap).
add_executable(test_tls_admit test_tls_admit.c ${SOS_ROOT}/src/tls/tls_admit.c)
target_include_directories(test_tls_admit PRIVATE ${SOS_ROOT}/src)
add_test(NAME tls_admit COMMAND test_tls_admit)

# src/net/http_msg.c: HTTPS client messages (URLs, requests, incremental response parsing).
add_executable(test_http_msg test_http_msg.c ${SOS_ROOT}/src/net/http_msg.c)
target_include_directories(test_http_msg PRIVATE ${SOS_ROOT}/src)
add_test(NAME http_msg COMMAND test_http_msg)
# http_read()'s progress floor, over a fake connection.
add_executable(test_http_floor test_http_floor.c ${SOS_ROOT}/src/net/http.c
    ${SOS_ROOT}/src/net/http_msg.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c)
target_include_directories(test_http_floor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts ${SOS_ROOT}/src)
target_link_libraries(test_http_floor PRIVATE zlib_host)    # http.c's decoder (defined below)
add_test(NAME http_floor COMMAND test_http_floor)
# A gzip answer through http_read() (docs/design/http-gzip.md), over a fake connection.
add_executable(test_http_gzip test_http_gzip.c ${SOS_ROOT}/src/net/http.c
    ${SOS_ROOT}/src/net/http_msg.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c
    ${SOS_ROOT}/src/files/gzw.c)
target_include_directories(test_http_gzip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts ${SOS_ROOT}/src)
target_compile_options(test_http_gzip PRIVATE -O2)  # a hundred answers a byte at a time, the sanitizers on
target_link_libraries(test_http_gzip PRIVATE zlib_host)
add_test(NAME http_gzip COMMAND test_http_gzip)
# The command `http`, over a fake connection.
add_executable(test_http_cmd test_http_cmd.c ${SOS_ROOT}/src/net/http.c ${SOS_ROOT}/src/net/http_msg.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c)
target_include_directories(test_http_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts ${SOS_ROOT}/src)
target_link_libraries(test_http_cmd PRIVATE zlib_host)
add_test(NAME http_cmd COMMAND test_http_cmd)
# The program http (apps/http), a module which the same suite loads, its calls served by the firmware's net/progconn.c.
add_library(http_program MODULE ${SOS_ROOT}/apps/http/host.c ${SOS_ROOT}/apps/http/conn.c ${SOS_ROOT}/src/net/http.c ${SOS_ROOT}/src/net/http_msg.c
    ${SOS_ROOT}/src/shell/termtext.c)
set_source_files_properties(${SOS_ROOT}/apps/http/host.c PROPERTIES COMPILE_DEFINITIONS "malloc=program_malloc;calloc=program_calloc;realloc=program_realloc")
target_include_directories(http_program PRIVATE ${SOS_ROOT}/apps/http ${SOS_ROOT} ${SOS_ROOT}/src)
target_compile_definitions(http_program PRIVATE SOS_PROGRAM)
target_compile_options(http_program PRIVATE -USOS_HAVE_FILES -DSOS_HAVE_FILES=0)
set_target_properties(http_program PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
target_link_options(http_program PRIVATE -Wl,-Bsymbolic)
add_executable(test_http_program test_http_cmd.c ${SOS_ROOT}/src/net/progconn.c ${SOS_ROOT}/src/script/script_codec.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_http_program PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/nts ${SOS_ROOT}/src)
target_compile_definitions(test_http_program PRIVATE SOS_HTTP_PROGRAM="$<TARGET_FILE:http_program>")
target_link_libraries(test_http_program PRIVATE ${CMAKE_DL_LIBS})
set_target_properties(test_http_program PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(test_http_program http_program)
add_test(NAME http_program COMMAND test_http_program)

# src/httpd: the web server's request head and the path it names (docs/design/httpd.md §4).
add_executable(test_http_req test_http_req.c ${SOS_ROOT}/src/httpd/http_req.c)
target_include_directories(test_http_req PRIVATE ${SOS_ROOT}/src)
add_test(NAME http_req COMMAND test_http_req)
add_executable(test_httpd_path test_httpd_path.c ${SOS_ROOT}/src/httpd/httpd_path.c)
target_include_directories(test_httpd_path PRIVATE ${SOS_ROOT}/src)
add_test(NAME httpd_path COMMAND test_httpd_path)
add_executable(test_httpd_page test_httpd_page.c ${SOS_ROOT}/src/httpd/httpd_page.c
    ${SOS_ROOT}/src/httpd/httpd_path.c)
target_include_directories(test_httpd_page PRIVATE ${SOS_ROOT}/src)
add_test(NAME httpd_page COMMAND test_httpd_page)
add_executable(test_httpd_host test_httpd_host.c ${SOS_ROOT}/src/httpd/httpd_host.c
    ${SOS_ROOT}/src/httpd/httpd_conf.c)
target_include_directories(test_httpd_host PRIVATE ${SOS_ROOT}/src)
add_test(NAME httpd_host COMMAND test_httpd_host)
add_executable(test_httpd_conf test_httpd_conf.c ${SOS_ROOT}/src/httpd/httpd_conf.c
    ${SOS_ROOT}/src/httpd/httpd_rules.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC})
target_include_directories(test_httpd_conf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME httpd_conf COMMAND test_httpd_conf)
# The command, over the real file code and rights.
add_executable(test_httpd_cmd test_httpd_cmd.c ${SOS_ROOT}/src/httpd/httpd_cmd.c
    ${SOS_ROOT}/src/httpd/httpd_file.c ${SOS_ROOT}/src/httpd/httpd_path.c
    ${SOS_ROOT}/src/httpd/httpd_conf.c ${SOS_ROOT}/src/httpd/httpd_rules.c
    ${SOS_ROOT}/src/httpd/httpd_list.c ${SOS_ROOT}/src/httpd/httpd_page.c
    ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c
    ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC})
target_include_directories(test_httpd_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME httpd_cmd COMMAND test_httpd_cmd)
# What may be served (§5), over the file layer's card in memory, and over ext4 as its twin; and one
# connection's life (§4, §6, §7) over a transport and a clock of the test's.
foreach(t httpd_file httpd_conn)
    add_executable(test_${t} test_${t}.c ${SOS_ROOT}/src/httpd/httpd_file.c
        ${SOS_ROOT}/src/httpd/httpd_conn.c ${SOS_ROOT}/src/httpd/httpd_path.c
        ${SOS_ROOT}/src/httpd/http_req.c ${SOS_ROOT}/src/httpd/httpd_host.c
        ${SOS_ROOT}/src/httpd/httpd_conf.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/httpd/httpd_list.c ${SOS_ROOT}/src/httpd/httpd_page.c
        ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c ${FS_MEM_SRC})
    target_include_directories(test_${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
    target_compile_definitions(test_${t} PRIVATE FS_MEM_ENTRIES=1100)   # a directory past the list's limit
    add_test(NAME ${t} COMMAND test_${t})
endforeach()

# src/chat/chat.c: wall, chat and who between shells (with the real shell_core.c and termtext.c).
add_executable(test_chat stub_sudo.c ${SOS_ROOT}/src/shell/rights.c test_chat.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/chat/chat.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_chat PRIVATE ${SOS_ROOT}/src)
add_test(NAME chat COMMAND test_chat)
# And over a PSRAM pool (psram.md §7 phase 3, #1164): the same cases with the ring in the pool,
# then that it lands there and a full pool's fallback to SRAM.
add_executable(test_chat_psram stub_sudo.c test_chat.c ${SOS_ROOT}/src/shell/rights.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/chat/chat.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_chat_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_chat_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_CHAT_PSRAM=1)
add_test(NAME chat_psram COMMAND test_chat_psram)

# The irc program's parts that are pure C (apps/irc; its screen and loop: apps/irc/tests/test.sh, in the emulator).
# irc_msg.c: IRC's lines and text (#949).
add_executable(test_irc_msg test_irc_msg.c ${SOS_ROOT}/apps/irc/irc_msg.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_irc_msg PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/irc)
add_test(NAME irc_msg COMMAND test_irc_msg)
# irc_conf.c: the server, the names and the settings file.
add_executable(test_irc_conf test_irc_conf.c ${SOS_ROOT}/apps/irc/irc_conf.c ${SOS_ROOT}/apps/irc/irc_msg.c
               ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_irc_conf PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/irc)
add_test(NAME irc_conf COMMAND test_irc_conf)
# irc_session.c: the login, PING, the sending rate, against a scripted server.
add_executable(test_irc_session test_irc_session.c ${SOS_ROOT}/apps/irc/irc_session.c ${SOS_ROOT}/apps/irc/irc_msg.c
    ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_irc_session PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/irc)
add_test(NAME irc_session COMMAND test_irc_session)
# irc_client.c: messages shown, typed lines sent, the conversations.
set(IRC_CLIENT_SRC ${SOS_ROOT}/apps/irc/irc_client.c ${SOS_ROOT}/apps/irc/irc_session.c ${SOS_ROOT}/apps/irc/irc_msg.c
    ${SOS_ROOT}/src/shell/termtext.c)
add_executable(test_irc_client test_irc_client.c ${IRC_CLIENT_SRC})
target_include_directories(test_irc_client PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/irc)
add_test(NAME irc_client COMMAND test_irc_client)
# irc_view.c: its screen, on a terminal emulator, over libscreen without its view.c (uihost.h).
set(IRC_VIEW_SRC ${SOS_ROOT}/apps/irc/irc_view.c ${SOS_ROOT}/sdk/view/ui.c ${SOS_ROOT}/sdk/view/line.c ${SOS_ROOT}/src/edit/screen.c
    ${SOS_ROOT}/src/edit/prompt.c ${SOS_ROOT}/src/edit/list.c ${SOS_ROOT}/src/edit/pager.c ${SOS_ROOT}/src/edit/editor.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/charwidth.c)
add_executable(test_irc_view test_irc_view.c ${IRC_VIEW_SRC} ${IRC_CLIENT_SRC})
target_include_directories(test_irc_view PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/irc ${SOS_ROOT}/sdk/view)
target_compile_definitions(test_irc_view PRIVATE LINEEDIT_MAX=1024)
add_test(NAME irc_view COMMAND test_irc_view)

# src/ssh/detach.c: detached SSH shells (docs/design/ssh-detach.md): the pool, the ring, attach
# and cleanup, with the real shell_core.c (its shell_rebind() and friends); commands are faked.
add_executable(test_ssh_detach stub_sudo.c ${SOS_ROOT}/src/shell/rights.c test_ssh_detach.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/ssh/detach.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_ssh_detach PRIVATE ${SOS_ROOT}/src)
add_test(NAME ssh_detach COMMAND test_ssh_detach)
# src/ssh/sshc_shell.c: an interactive session to another machine, in the real shell, detached and
# behind the console's lock; the connection is faked.
add_executable(test_sshc_tty stub_sudo.c ${SOS_ROOT}/src/shell/rights.c test_sshc_tty.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/ssh/detach.c
    ${SOS_ROOT}/src/ssh/sshc_shell.c ${SOS_ROOT}/src/ssh/sshc_term.c ${SOS_ROOT}/src/shell/console_hold.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_sshc_tty PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME sshc_tty COMMAND test_sshc_tty)
# And over a PSRAM pool (core/psheap.c over a buffer, psram.md §7 phase 3, #1164): the same cases
# with the ring in the pool, then that it lands there and a full pool's fallback to SRAM.
add_executable(test_ssh_detach_psram stub_sudo.c test_ssh_detach.c ${SOS_ROOT}/src/shell/rights.c stub_version.c ${SOS_ROOT}/src/core/version_text.c ${SOS_ROOT}/src/ssh/detach.c
    ${SOS_ROOT}/src/shell/shell_core.c ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/core/loopwake.c stub_glob_fs.c ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/holdbuf.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/pipe.c ${SOS_ROOT}/src/shell/words.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_PSHEAP_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_ssh_detach_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_ssh_detach_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_DETACH_PSRAM=1)
add_test(NAME ssh_detach_psram COMMAND test_ssh_detach_psram)

# src/files/sdcrypt.c: SD card encryption (header, XTS-AES sectors), with wolfCrypt built for the
# host (tests/wolfcrypt_host/user_settings.h), cross-checked against tools/host/sdcrypt.c, which
# uses OpenSSL's libcrypto. WOLFSSL_ROOT, and WOLFSSH_ROOT, LUA_ROOT and ZLIB_ROOT below: as for
# the firmware (cmake/deps.cmake: lib/wolfssl, a tree local.cmake names, or one under
# SOS_DEPS_DIR at the commit this checkout pins).
if (NOT DEFINED WOLFSSL_ROOT)
    include(${SOS_ROOT}/local.cmake OPTIONAL)
endif()
include(${SOS_ROOT}/cmake/deps.cmake)
find_package(OpenSSL COMPONENTS Crypto)
if (EXISTS ${WOLFSSL_ROOT}/wolfcrypt/src/aes.c)
    add_library(wolfcrypt_host STATIC
        ${WOLFSSL_ROOT}/wolfcrypt/src/aes.c ${WOLFSSL_ROOT}/wolfcrypt/src/memory.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/wc_port.c ${WOLFSSL_ROOT}/wolfcrypt/src/error.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/logging.c ${WOLFSSL_ROOT}/wolfcrypt/src/hmac.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/sha256.c ${WOLFSSL_ROOT}/wolfcrypt/src/hash.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/sha.c ${WOLFSSL_ROOT}/wolfcrypt/src/sha512.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/ed25519.c ${WOLFSSL_ROOT}/wolfcrypt/src/curve25519.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/ge_operations.c ${WOLFSSL_ROOT}/wolfcrypt/src/fe_operations.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/random.c ${WOLFSSL_ROOT}/wolfcrypt/src/coding.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/chacha.c ${WOLFSSL_ROOT}/wolfcrypt/src/poly1305.c
        ${WOLFSSL_ROOT}/wolfcrypt/src/chacha20_poly1305.c ${WOLFSSL_ROOT}/wolfcrypt/src/blake2s.c)
    target_compile_definitions(wolfcrypt_host PUBLIC WOLFSSL_USER_SETTINGS)
    target_include_directories(wolfcrypt_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/wolfcrypt_host
        ${WOLFSSL_ROOT})
    target_compile_options(wolfcrypt_host PRIVATE -w)     # third-party code: its warnings aren't ours

    # cmake/bundle_hashes.cmake: the SHA-256s the firmware embeds for the downloads of
    # `man install` and `timectl zone install` are man/pages.tar.gz's and tz/zones.bundle.gz's as
    # committed (#991, #994). The same header serves the install tests' builds.
    include(${SOS_ROOT}/cmake/bundle_hashes.cmake)
    sos_bundle_hashes(${SOS_ROOT} ${CMAKE_CURRENT_BINARY_DIR}/generated)
    add_executable(test_bundle_hashes test_bundle_hashes.c)
    target_include_directories(test_bundle_hashes PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_compile_definitions(test_bundle_hashes PRIVATE MAN_ARCHIVE="${SOS_ROOT}/man/pages.tar.gz"
        TZ_BUNDLE_GZ="${SOS_ROOT}/tz/zones.bundle.gz")
    target_link_libraries(test_bundle_hashes PRIVATE wolfcrypt_host)
    add_test(NAME bundle_hashes COMMAND test_bundle_hashes)

    # src/net/netrand.c: lwIP's random numbers, a ChaCha20 keystream keyed from core/random.h,
    # with stand-ins for the SDK's interrupt switch and panic() (tests/stubs/netrand).
    add_executable(test_netrand test_netrand.c ${SOS_ROOT}/src/net/netrand.c)
    target_include_directories(test_netrand BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/netrand
        ${SOS_ROOT}/src ${SOS_ROOT}/config)
    target_link_libraries(test_netrand PRIVATE wolfcrypt_host)
    add_test(NAME netrand COMMAND test_netrand)

    # src/net/wg_proto.c: the WireGuard protocol, against a responder of the tests' own
    # (wg_peer.h) and an exchange recorded with Linux (wg_linux_vector.h).
    add_executable(test_wg_proto test_wg_proto.c ${SOS_ROOT}/src/net/wg_proto.c)
    target_include_directories(test_wg_proto PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_wg_proto PRIVATE wolfcrypt_host)
    add_test(NAME wg_proto COMMAND test_wg_proto)
    # And against Linux's own, where a user may make a network namespace (else skipped).
    add_executable(wg_interop wg_interop.c ${SOS_ROOT}/src/net/wg_proto.c
        ${SOS_ROOT}/src/net/ping_msg.c)
    target_include_directories(wg_interop PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(wg_interop PRIVATE wolfcrypt_host)
    add_test(NAME wg_interop COMMAND python3 ${SOS_ROOT}/tools/test/wg-interop.py
        $<TARGET_FILE:wg_interop>)
    set_tests_properties(wg_interop PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)

    # The same file's TCP initial sequence numbers (LWIP_HOOK_TCP_ISN) in the real lwIP above.
    if (TARGET lwip_host)
        add_executable(test_lwip_isn test_lwip_isn.c ${SOS_ROOT}/src/net/netrand.c)
        target_include_directories(test_lwip_isn BEFORE PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/stubs/netrand ${SOS_ROOT}/src)
        target_link_libraries(test_lwip_isn PRIVATE lwip_host wolfcrypt_host)
        add_test(NAME lwip_isn COMMAND test_lwip_isn)
    endif()

    # src/core/keyprov.c and rootsecret.c: keys derived from the root secret (HKDF-SHA256 from
    # wolfCrypt), the provider's lock, and the root secret's flash record. Needs only wolfCrypt.
    add_executable(test_keyprov test_keyprov.c ${SOS_ROOT}/src/core/keyprov.c
        ${SOS_ROOT}/src/core/rootsecret.c)
    target_compile_definitions(test_keyprov PRIVATE KEYPROV_TEST)
    target_include_directories(test_keyprov PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_keyprov PRIVATE wolfcrypt_host)
    add_test(NAME keyprov COMMAND test_keyprov)

    # src/core/roototp.c: the root secret's OTP pages, and which source a board uses.
    add_executable(test_roototp test_roototp.c ${SOS_ROOT}/src/core/roototp.c)
    target_include_directories(test_roototp PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_roototp PRIVATE wolfcrypt_host)
    add_test(NAME roototp COMMAND test_roototp)

    # src/core/rootburn.c: writing the root secret into OTP.
    add_executable(test_rootburn test_rootburn.c ${SOS_ROOT}/src/core/rootburn.c
        ${SOS_ROOT}/src/core/roototp.c ${SOS_ROOT}/src/core/statecheck.c ${SOS_ROOT}/src/core/bootkey.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_rootburn PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_rootburn PRIVATE wolfcrypt_host)
    add_test(NAME rootburn COMMAND test_rootburn)
    # src/core/shredotp.c: destroying a root secret in OTP, with the real rootburn.c.
    add_executable(test_shredotp test_shredotp.c ${SOS_ROOT}/src/core/shredotp.c
        ${SOS_ROOT}/src/core/rootburn.c ${SOS_ROOT}/src/core/roototp.c ${SOS_ROOT}/src/core/statecheck.c
        ${SOS_ROOT}/src/core/bootkey.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_shredotp PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_shredotp PRIVATE wolfcrypt_host)
    add_test(NAME shredotp COMMAND test_shredotp)
    # src/core/shredrun.c: `shred`, all of it over one model of flash, OTP and card.
    add_executable(test_shredrun test_shredrun.c ${SOS_ROOT}/src/core/shredrun.c
        ${SOS_ROOT}/src/core/shredotp.c ${SOS_ROOT}/src/core/shredrec.c ${SOS_ROOT}/src/core/shredlock.c
        ${SOS_ROOT}/src/core/secureburn.c ${SOS_ROOT}/src/core/rootburn.c ${SOS_ROOT}/src/core/roototp.c
        ${SOS_ROOT}/src/core/keyburn.c ${SOS_ROOT}/src/core/bootkey.c ${SOS_ROOT}/src/core/consoleonly.c
        ${SOS_ROOT}/src/core/statecheck.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_shredrun PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_shredrun PRIVATE wolfcrypt_host)
    add_test(NAME shredrun COMMAND test_shredrun)
    # src/core/secureburn.c: `secure`, with the real rootburn.c and keyburn.c.
    add_executable(test_secureburn test_secureburn.c ${SOS_ROOT}/src/core/secureburn.c
        ${SOS_ROOT}/src/core/rootburn.c ${SOS_ROOT}/src/core/roototp.c ${SOS_ROOT}/src/core/keyburn.c
        ${SOS_ROOT}/src/core/bootkey.c ${SOS_ROOT}/src/core/consoleonly.c ${SOS_ROOT}/src/core/statecheck.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_secureburn PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_secureburn PRIVATE wolfcrypt_host)
    add_test(NAME secureburn COMMAND test_secureburn)

    # src/core/pwverify.c: the console password's verifier (PBKDF2-HMAC-SHA256, then keyed).
    add_executable(test_pwverify test_pwverify.c ${SOS_ROOT}/src/core/pwverify.c)
    target_include_directories(test_pwverify PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_pwverify PRIVATE wolfcrypt_host)
    add_test(NAME pwverify COMMAND test_pwverify)

    # src/net/wifi_psk.c: a WPA2 network's key from its passphrase (PBKDF2-HMAC-SHA1) against the
    # published vectors, and the check value saved with it.
    add_executable(test_wifi_psk test_wifi_psk.c ${SOS_ROOT}/src/net/wifi_psk.c
        ${SOS_ROOT}/src/core/keyprov.c ${SOS_ROOT}/src/core/config.c)
    target_include_directories(test_wifi_psk PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_wifi_psk PRIVATE wolfcrypt_host)
    add_test(NAME wifi_psk COMMAND test_wifi_psk)

    # src/script/script_hash.c: sos.hash, sos.hmac and sos.hashfile's core 0 side, against published
    # test vectors; sos.hashfile's file through the file layer over its card in memory
    # (src/fs/fs_mem.c, FS_MEM_SRC).
    add_executable(test_script_hash ${SOS_ROOT}/src/core/loopwake.c test_script_hash.c ${SOS_ROOT}/src/script/script_hash.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
    target_include_directories(test_script_hash PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_link_libraries(test_script_hash PRIVATE wolfcrypt_host)
    add_test(NAME script_hash COMMAND test_script_hash)

    # src/files/sums.c: sha1sum, sha256sum, sha512sum and -c, through the file layer over its
    # card in memory (src/fs/fs_mem.c, FS_MEM_SRC).
    add_executable(test_sums ${SOS_ROOT}/src/core/loopwake.c test_sums.c ${SOS_ROOT}/src/files/sums.c
        ${SOS_ROOT}/src/files/sums_parse.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/files/sha256hw.c fake_sha256.c
        ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/cmdcheck.c ${SOS_ROOT}/src/core/heaptag.c
        ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c ${FS_MEM_SRC})
    target_include_directories(test_sums PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
    target_link_libraries(test_sums PRIVATE wolfcrypt_host)
    add_test(NAME sums COMMAND test_sums)

    # src/files/sha256hw.c: the SHA-256 block's lock, self-check and release, over a fake
    # pico_sha256 made with wolfCrypt (tests/fake_sha256.c).
    add_executable(test_sha256hw test_sha256hw.c ${SOS_ROOT}/src/files/sha256hw.c fake_sha256.c)
    target_include_directories(test_sha256hw PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_link_libraries(test_sha256hw PRIVATE wolfcrypt_host)
    add_test(NAME sha256hw COMMAND test_sha256hw)
    add_executable(test_sha256hw_broken test_sha256hw.c ${SOS_ROOT}/src/files/sha256hw.c
        fake_sha256.c)
    target_compile_definitions(test_sha256hw_broken PRIVATE SHA256HW_BROKEN)
    target_include_directories(test_sha256hw_broken PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_link_libraries(test_sha256hw_broken PRIVATE wolfcrypt_host)
    add_test(NAME sha256hw_broken COMMAND test_sha256hw_broken)
else()
    message(WARNING "sdcrypt and keyprov tests skipped: they need wolfSSL (WOLFSSL_ROOT)")
endif()

if (TARGET wolfcrypt_host AND OpenSSL_FOUND)
    add_executable(test_sdcrypt test_sdcrypt.c ${SOS_ROOT}/src/files/sdcrypt.c
        ${SOS_ROOT}/tools/host/sdcrypt.c)
    target_compile_definitions(test_sdcrypt PRIVATE SDCRYPT_TOOL_NO_MAIN
        SDCRYPT_TOOL_PATH="$<TARGET_FILE:sdcrypt>")
    target_include_directories(test_sdcrypt PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/tools/host)
    target_link_libraries(test_sdcrypt PRIVATE wolfcrypt_host OpenSSL::Crypto)
    add_test(NAME sdcrypt COMMAND test_sdcrypt)
    add_dependencies(test_sdcrypt sdcrypt)

    # src/core/seal.c: sealing stored records (AES-256-GCM, cross-checked against OpenSSL).
    add_executable(test_seal test_seal.c ${SOS_ROOT}/src/core/seal.c)
    target_include_directories(test_seal PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_seal PRIVATE wolfcrypt_host OpenSSL::Crypto)
    add_test(NAME seal COMMAND test_seal)

    # src/core/k256.c: an image's signature, against OpenSSL's. With wolfCrypt's big numbers built
    # as for the board (32-bit digits, WOLFSSL_SMALL_STACK), but for its Cortex-M assembly.
    add_library(wolfcrypt_sp_host STATIC ${WOLFSSL_ROOT}/wolfcrypt/src/sp_int.c)
    target_compile_definitions(wolfcrypt_sp_host PUBLIC WOLFSSL_SP_MATH_ALL SP_INT_BITS=4096
        SP_WORD_SIZE=32 HAVE_ECC WC_NO_HARDEN)
    target_compile_options(wolfcrypt_sp_host PRIVATE -w)
    target_link_libraries(wolfcrypt_sp_host PUBLIC wolfcrypt_host)
    add_executable(test_k256 test_k256.c ${SOS_ROOT}/src/core/k256.c ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(test_k256 PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_k256 PRIVATE wolfcrypt_sp_host OpenSSL::Crypto)
    add_test(NAME k256 COMMAND test_k256)

    # src/core/keyfile.c: signing keys in PEM files, as OpenSSL writes them.
    add_executable(test_keyfile test_keyfile.c ${SOS_ROOT}/src/core/keyfile.c)
    target_include_directories(test_keyfile PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_keyfile PRIVATE OpenSSL::Crypto)
    add_test(NAME keyfile COMMAND test_keyfile)

    # src/core/keyadd.c: the keys and signatures pasted for `bootkey add`, against OpenSSL's.
    add_executable(test_keyadd test_keyadd.c ${SOS_ROOT}/src/core/keyadd.c ${SOS_ROOT}/src/core/k256.c
        ${SOS_ROOT}/src/core/bootkey.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c
        ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(test_keyadd PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_keyadd PRIVATE wolfcrypt_sp_host OpenSSL::Crypto)
    add_test(NAME keyadd COMMAND test_keyadd)

    # src/core/imgcheck.c: would the boot ROM start this image with secure boot on?
    add_executable(test_imgcheck test_imgcheck.c ${SOS_ROOT}/src/core/imgcheck.c ${SOS_ROOT}/src/core/k256.c
        ${SOS_ROOT}/src/core/bootkey.c ${SOS_ROOT}/src/core/fullcheck.c ${SOS_ROOT}/src/core/updimg.c
        ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(test_imgcheck PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_imgcheck PRIVATE wolfcrypt_sp_host OpenSSL::Crypto)
    add_test(NAME imgcheck COMMAND test_imgcheck)

    # src/core/setrec.c: a settings record in two copies (docs/design/settings-store.md §5).
    add_executable(test_setrec test_setrec.c ${SOS_ROOT}/src/core/setrec.c
        ${SOS_ROOT}/src/core/seal.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_setrec PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_setrec PRIVATE wolfcrypt_host)
    add_test(NAME setrec COMMAND test_setrec)
    # src/core/setstore.c: the record and its table together.
    add_executable(test_setstore test_setstore.c ${SOS_ROOT}/src/core/setstore.c
        ${SOS_ROOT}/src/core/settab.c ${SOS_ROOT}/src/core/setrecords.c ${SOS_ROOT}/src/core/setrec.c
        ${SOS_ROOT}/src/core/seal.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_setstore PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_setstore PRIVATE wolfcrypt_host)
    add_test(NAME setstore COMMAND test_setstore)

    # src/core/flashslot.c: rewriting a sector.
    add_executable(test_flashslot test_flashslot.c ${SOS_ROOT}/src/core/flashslot.c)
    target_include_directories(test_flashslot BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs/flash ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
    add_test(NAME flashslot COMMAND test_flashslot)

    # src/core/settings.c: the one way to save, over the real records, sealing and flash writing.
    add_executable(test_settings test_settings.c ${SOS_ROOT}/src/core/settings.c
        ${SOS_ROOT}/src/core/setstore.c ${SOS_ROOT}/src/core/settab.c
        ${SOS_ROOT}/src/core/setrecords.c ${SOS_ROOT}/src/core/setrec.c
        ${SOS_ROOT}/src/net/net_settings.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c
        ${SOS_ROOT}/src/core/flashslot.c ${SOS_ROOT}/src/core/seal.c ${SOS_ROOT}/src/core/keyprov.c
        ${SOS_ROOT}/src/core/pwverify.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/config.c)
    target_include_directories(test_settings BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs/flash ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_compile_definitions(test_settings PRIVATE KEYPROV_TEST)
    target_link_libraries(test_settings PRIVATE wolfcrypt_host)
    target_link_options(test_settings PRIVATE -Wl,--wrap=malloc)
    # The least a verifier may have: hundreds are made here.
    target_compile_definitions(test_settings PRIVATE SOS_CONSOLE_PW_ITERATIONS=1000)
    target_compile_options(test_settings PRIVATE -O2)
    add_test(NAME settings COMMAND test_settings)

    # src/core/mailkey.c: the keys that seal the users' ssh keys and secrets.
    add_executable(test_mailkey test_mailkey.c ${SOS_ROOT}/src/core/mailkey.c
        ${SOS_ROOT}/src/core/seal.c ${SOS_ROOT}/src/core/keyprov.c ${SOS_ROOT}/src/core/rootsecret.c
        ${SOS_ROOT}/src/files/path.c)
    target_include_directories(test_mailkey PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_mailkey PRIVATE wolfcrypt_host)
    add_test(NAME mailkey COMMAND test_mailkey)

    # `secret` (src/core/secrets.c): the users' secrets for servers, sealed as mail's passwords are.
    add_executable(test_secrets test_secrets.c ${SOS_ROOT}/src/core/secrets.c ${SOS_ROOT}/src/core/mailkey.c
        ${SOS_ROOT}/src/core/seal.c ${SOS_ROOT}/src/core/keyprov.c ${SOS_ROOT}/src/core/rootsecret.c
        ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
    target_include_directories(test_secrets PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
    target_link_libraries(test_secrets PRIVATE wolfcrypt_host)
    add_test(NAME secrets COMMAND test_secrets)

    # src/ssh/hostkey.c: the host key and its owner, with stand-ins for the settings and key
    # generation (tests/stubs).
    add_executable(test_hostkey test_hostkey.c ${SOS_ROOT}/src/ssh/hostkey.c)
    target_include_directories(test_hostkey PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs/hostkey ${SOS_ROOT}/src)
    target_link_libraries(test_hostkey PRIVATE wolfcrypt_host)
    add_test(NAME hostkey COMMAND test_hostkey)

    add_executable(sdcrypt ${SOS_ROOT}/tools/host/sdcrypt.c)
    target_link_libraries(sdcrypt PRIVATE OpenSSL::Crypto)
elseif (TARGET wolfcrypt_host)
    message(WARNING "sdcrypt and seal tests skipped: they also need OpenSSL's libcrypto")
endif()

# wolfSSL and wolfSSH with the firmware's settings (tests/wolfssh_host/user_settings.h includes
# config/user_settings.h), for the SSH fuzz targets (#296). All of wolfCrypt, as the firmware's
# glob (cmake/wolfssl_pico.cmake), and wolfSSH's sources as cmake/wolfssh_pico.cmake takes them;
# wolfsftp.c is compiled by its users through src/ssh/sftp_wolf.c, as in the firmware. Third-party
# code: built with -w, but with this build's sanitizers. WOLFSSH_ROOT: as for the firmware.
if (EXISTS ${WOLFSSL_ROOT}/wolfcrypt/src/aes.c AND EXISTS ${WOLFSSH_ROOT}/src/internal.c)
    file(GLOB WOLFSSL_HOST_SRC ${WOLFSSL_ROOT}/src/*.c ${WOLFSSL_ROOT}/wolfcrypt/src/*.c)
    foreach (f src/bio.c src/conf.c src/pk.c src/ssl_asn1.c src/ssl_bn.c src/ssl_misc.c src/x509.c
             src/x509_str.c wolfcrypt/src/evp.c wolfcrypt/src/misc.c)
        list(REMOVE_ITEM WOLFSSL_HOST_SRC ${WOLFSSL_ROOT}/${f})    # as cmake/wolfssl_pico.cmake
    endforeach()
    # Patched as the firmware's (cmake/wolfssl_patch.cmake).
    include(${SOS_ROOT}/cmake/wolfssl_patch.cmake)
    sos_wolfssl_patched(${WOLFSSL_ROOT} WOLFSSL_HOST_SRC)
    add_library(wolfssl_host STATIC ${WOLFSSL_HOST_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/wolfssh_host/seed.c)
    target_compile_definitions(wolfssl_host PUBLIC WOLFSSL_USER_SETTINGS)
    target_include_directories(wolfssl_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/wolfssh_host
        ${WOLFSSL_ROOT})
    target_compile_options(wolfssl_host PRIVATE -w)
    # The firmware does its P-256/P-384 math in sp_cortexm.c (Cortex-M assembly); the host takes
    # sp_c32.c, whose bit-count trick multiplies a signed sp_digit and overflows (UBSan, found
    # recording an ECDSA login, #316, and on every P-256 certificate check in test_certchain,
    # #315). -fwrapv makes that defined, for this host-only file alone.
    set_source_files_properties(${WOLFSSL_ROOT}/wolfcrypt/src/sp_c32.c PROPERTIES
        COMPILE_OPTIONS -fwrapv)

    file(GLOB WOLFSSH_HOST_SRC ${WOLFSSH_ROOT}/src/*.c)
    list(REMOVE_ITEM WOLFSSH_HOST_SRC ${WOLFSSH_ROOT}/src/misc.c ${WOLFSSH_ROOT}/src/wolfsftp.c
        ${WOLFSSH_ROOT}/src/internal.c)
    # internal.c patched as the firmware's (cmake/wolfssh_patch.cmake).
    include(${SOS_ROOT}/cmake/wolfssh_patch.cmake)
    sos_wolfssh_internal_patched(${WOLFSSH_ROOT})
    list(APPEND WOLFSSH_HOST_SRC ${SOS_WOLFSSH_INTERNAL_C})
    add_library(wolfssh_host STATIC ${WOLFSSH_HOST_SRC})
    target_compile_definitions(wolfssh_host PUBLIC WOLFSSH_USER_IO)
    target_include_directories(wolfssh_host SYSTEM PUBLIC ${WOLFSSH_ROOT})
    target_link_libraries(wolfssh_host PUBLIC wolfssl_host)
    if (SOS_FUZZ)          # the fuzzers steer by the paths taken inside wolfSSH too
        target_compile_options(wolfssh_host PRIVATE -fsanitize=fuzzer-no-link)
    endif()
    target_compile_options(wolfssh_host PRIVATE -w)

    # wolfSSH's SFTP server as the firmware builds it: wolfsftp.c through src/ssh/sftp_wolf.c,
    # with SOS's file functions, over the layer's backend in memory (FS_MEM_SRC). Its users add
    # these, the include directories, and the rest of a card (fs_mem set up, the shell output):
    # tests/fuzz/memcard.c.
    set(WOLFSSH_HOST_SFTP_SRC ${SOS_ROOT}/src/shell/record.c ${CMAKE_CURRENT_SOURCE_DIR}/record_stub.c ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/ssh/sftp_wolf.c ${SOS_ROOT}/src/ssh/sftp_fs.c ${SOS_ROOT}/src/time/timeconv.c
        ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/words.c
        ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
    set_source_files_properties(${SOS_ROOT}/src/ssh/sftp_wolf.c PROPERTIES COMPILE_OPTIONS -w)
    # The patched wolfsftp.c (cmake/wolfssh_patch.cmake), as the firmware's.
    sos_wolfsftp_patched(${WOLFSSH_ROOT})
    set_property(SOURCE ${SOS_ROOT}/src/ssh/sftp_wolf.c APPEND PROPERTY COMPILE_DEFINITIONS
        SOS_WOLFSFTP_C="${SOS_WOLFSFTP_C}")

    # The build itself: a wolfSSH client and server log in over memory (tests/test_wolfssh_host.c).
    # No file is read or written: the card in memory is only what files.c links against, and the
    # layer has no backend (fs_init() is never called), so it would answer FS_NOCARD.
    add_executable(test_wolfssh_host test_wolfssh_host.c ${WOLFSSH_HOST_SFTP_SRC}
        fuzz/memcard.c)
    target_include_directories(test_wolfssh_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_link_libraries(test_wolfssh_host PRIVATE wolfssh_host)
    add_test(NAME wolfssh_host COMMAND test_wolfssh_host)

    # The SSH client (docs/design/ssh-client.md): its plain parts, and its connection against
    # wolfSSH's server and OpenSSH's sshd (tests/sshc_rig.h; skipped without one).
    set(SSHC_CORE_SRC ${SOS_ROOT}/src/core/seal.c ${SOS_ROOT}/src/core/keyprov.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    set(SSHC_KEY_SRC ${SOS_ROOT}/src/ssh/sshc_target.c ${SOS_ROOT}/src/ssh/sshc_known.c
        ${SOS_ROOT}/src/ssh/sshc_key.c ${SSHC_CORE_SRC})
    set(SSHC_SRC ${SSHC_KEY_SRC} ${SOS_ROOT}/src/ssh/sshc.c ${SOS_ROOT}/src/core/heaptag.c
        ${CMAKE_CURRENT_SOURCE_DIR}/sshc_rig.c)
    add_executable(test_sshc_known test_sshc_known.c ${SSHC_KEY_SRC})
    target_include_directories(test_sshc_known PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_sshc_known PRIVATE wolfssl_host)
    add_test(NAME sshc_known COMMAND test_sshc_known)

    add_executable(test_sshc_term test_sshc_term.c ${SOS_ROOT}/src/ssh/sshc_term.c
        ${SOS_ROOT}/src/shell/termtext.c)
    target_include_directories(test_sshc_term PRIVATE ${SOS_ROOT}/src)
    add_test(NAME sshc_term COMMAND test_sshc_term)
    foreach (t sshc sshc_openssh)
        add_executable(test_${t} test_sshc.c ${SSHC_SRC})
        target_include_directories(test_${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
            ${SOS_ROOT}/src)
        target_link_libraries(test_${t} PRIVATE wolfssh_host)
        add_test(NAME ${t} COMMAND test_${t})
    endforeach()
    target_compile_definitions(test_sshc_openssh PRIVATE SSHC_OPENSSH)
    add_executable(test_sshc_cmd test_sshc_cmd.c ${SOS_ROOT}/src/ssh/sshc.c
        ${SOS_ROOT}/src/ssh/sshc_cmd.c ${SOS_ROOT}/src/ssh/sshc_run.c
        ${SOS_ROOT}/src/ssh/sshc_files.c ${SOS_ROOT}/src/ssh/sshc_keybase.c
        ${SOS_ROOT}/src/core/mailkey.c
        ${SOS_ROOT}/src/ssh/sshc_shell.c ${SOS_ROOT}/src/ssh/sshc_term.c
        ${SOS_ROOT}/src/shell/termtext.c
        ${SOS_ROOT}/src/ssh/sftpc.c ${SOS_ROOT}/src/ssh/sftpc_cmd.c ${SOS_ROOT}/src/shell/words.c
        ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/shell/charwidth.c
        ${SOS_ROOT}/src/net/fetchline.c
        ${SSHC_KEY_SRC} ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/shell/rights.c
        ${CMAKE_CURRENT_SOURCE_DIR}/sshc_rig.c ${FS_MEM_SRC})
    target_include_directories(test_sshc_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_link_libraries(test_sshc_cmd PRIVATE wolfssh_host)
    add_test(NAME sshc_cmd COMMAND test_sshc_cmd)
    set_tests_properties(sshc_openssh PROPERTIES SKIP_RETURN_CODE 77)

    # `tls roots add`'s building blocks (docs/design/tls-roots-add.md §11 phase 1):
    # src/tls/certcheck.c, certchain.c and trust.c with the firmware's wolfSSL, over the
    # certificates in tests/data/certs (tools/make-cert-fixtures.sh).
    set(SOS_CERTCHAIN_SRC ${SOS_ROOT}/src/tls/certchain.c ${SOS_ROOT}/src/tls/certcheck.c
        ${SOS_ROOT}/src/tls/certbundle.c ${SOS_ROOT}/src/core/heaptag.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/time/timeconv.c)
    add_executable(test_certchain test_certchain.c ${SOS_CERTCHAIN_SRC}
        ${SOS_ROOT}/src/tls/trust.c)
    target_include_directories(test_certchain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_compile_definitions(test_certchain PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs")
    target_link_libraries(test_certchain PRIVATE wolfssl_host)
    target_link_options(test_certchain PRIVATE -Wl,--wrap=wc_ecc_verify_hash,--wrap=wc_RsaSSL_VerifyInline)
    add_test(NAME certchain COMMAND test_certchain)
    # As a build without a card has it: the built-in roots (src/tls/tls_roots.h).
    add_executable(test_certchain_builtin test_certchain.c ${SOS_CERTCHAIN_SRC}
        ${SOS_ROOT}/src/tls/trust.c ${SOS_ROOT}/src/tls/tls_roots.c)
    target_include_directories(test_certchain_builtin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_compile_definitions(test_certchain_builtin PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs" TLS_BUILTIN_ROOTS=1)
    target_link_libraries(test_certchain_builtin PRIVATE wolfssl_host)
    target_link_options(test_certchain_builtin PRIVATE -Wl,--wrap=wc_ecc_verify_hash,--wrap=wc_RsaSSL_VerifyInline)
    add_test(NAME certchain_builtin COMMAND test_certchain_builtin)
    # And over a PSRAM pool (psram.md §7 phase 3, #1163): the same cases with the DER and the
    # bundle's base64 in the pool, then a full pool's fallback to SRAM.
    add_executable(test_certchain_psram test_certchain.c ${SOS_CERTCHAIN_SRC}
        ${SOS_ROOT}/src/tls/trust.c ${SOS_PSHEAP_SRC})
    target_include_directories(test_certchain_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
    target_compile_definitions(test_certchain_psram PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs" SOS_PSHEAP_RESET=1 SOS_CERTS_PSRAM=1)
    target_link_libraries(test_certchain_psram PRIVATE wolfssl_host)
    target_link_options(test_certchain_psram PRIVATE -Wl,--wrap=wc_ecc_verify_hash,--wrap=wc_RsaSSL_VerifyInline)
    add_test(NAME certchain_psram COMMAND test_certchain_psram)

    # src/tls/certadd.c: `tls roots add` from the chain sent to the file written, against a fake
    # server, downloads and card, with the firmware's wolfSSL checking the fixtures; and over a
    # PSRAM pool (psram.md §7 phase 3, #1163), where the job, the question, the stage and the new
    # file are bulk; without a pool as on a Pico 2 W.
    set(SOS_CERTADD_SRC ${SOS_ROOT}/src/tls/certadd.c ${SOS_ROOT}/src/tls/tls_admit.c
        ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c
        ${SOS_CERTCHAIN_SRC})
    add_executable(test_certadd test_certadd.c ${SOS_CERTADD_SRC})
    target_include_directories(test_certadd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_compile_definitions(test_certadd PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs")
    target_link_libraries(test_certadd PRIVATE wolfssl_host)
    add_test(NAME certadd COMMAND test_certadd)
    add_executable(test_certadd_psram test_certadd.c ${SOS_CERTADD_SRC} ${SOS_PSHEAP_SRC})
    target_include_directories(test_certadd_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
    target_compile_definitions(test_certadd_psram PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs" SOS_PSHEAP_RESET=1 SOS_CERTS_PSRAM=1)
    target_link_libraries(test_certadd_psram PRIVATE wolfssl_host)
    add_test(NAME certadd_psram COMMAND test_certadd_psram)

    # src/tls/certstore.c: `tls roots approve` and the approved /certs/roots.pem, with the
    # firmware's wolfSSL, over the same fixtures; only CA certificates become roots (#489). The
    # file layer reaches its card in memory (src/fs/fs_mem.c, FS_MEM_SRC).
    add_executable(test_certstore test_certstore.c ${SOS_ROOT}/src/tls/certstore.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c
        ${SOS_ROOT}/src/tls/certbundle.c ${SOS_ROOT}/src/tls/certcheck.c ${SOS_ROOT}/src/tls/trust.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c
        ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
    target_include_directories(test_certstore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_compile_definitions(test_certstore PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs")
    target_link_libraries(test_certstore PRIVATE wolfssl_host)
    add_test(NAME certstore COMMAND test_certstore)
    # And over a PSRAM pool (psram.md §7 phase 3, #1163): the same cases with the file's buffer
    # in the pool, then a full pool's fallback to SRAM.
    add_executable(test_certstore_psram test_certstore.c ${SOS_ROOT}/src/tls/certstore.c ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c
        ${SOS_ROOT}/src/tls/certbundle.c ${SOS_ROOT}/src/tls/certcheck.c ${SOS_ROOT}/src/tls/trust.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c
        ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC} ${SOS_PSHEAP_SRC})
    target_include_directories(test_certstore_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
    target_compile_definitions(test_certstore_psram PRIVATE
        CERTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/certs" SOS_PSHEAP_RESET=1 SOS_CERTS_PSRAM=1)
    target_link_libraries(test_certstore_psram PRIVATE wolfssl_host)
    add_test(NAME certstore_psram COMMAND test_certstore_psram)

    # tools/root-bundle.sh: a roots.pem for a board from a computer's trusted roots (docs/tls.md).
    # root_bundle_check loads a roots.pem as a board would (the firmware's bundle parser, root
    # check and wolfSSL build), so the test sees that what the tool calls usable a board takes.
    add_executable(root_bundle_check root_bundle_check.c ${SOS_ROOT}/src/tls/certbundle.c
        ${SOS_ROOT}/src/tls/trust.c ${SOS_ROOT}/src/core/heaptag.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c
        ${SOS_ROOT}/src/time/timeconv.c)
    target_include_directories(root_bundle_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${SOS_ROOT}/src)
    target_link_libraries(root_bundle_check PRIVATE wolfssl_host)
    if (BASH_EXE)
        add_test(NAME root_bundle COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/root-bundle-test.sh
            $<TARGET_FILE:root_bundle_check>)
        # tools/root-lookup.sh: found, not found, and trusted for another purpose only (#1100).
        add_test(NAME root_lookup COMMAND ${BASH_EXE} ${SOS_ROOT}/tools/test/root-lookup-test.sh)
    else()
        message(WARNING "bash not found: the root_bundle test is skipped")
    endif()

    # src/core/selftest.c: the crypto known-answer tests of the `crypto` and `crypto-ssh` health
    # checks, run against wolfSSL with the firmware's own settings (RSA through SP math and
    # asn.c's key decoding, as on the board), with a fault made in each test in turn to see it
    # caught.
    add_executable(test_selftest test_selftest.c ${SOS_ROOT}/src/core/selftest.c
        ${SOS_ROOT}/src/core/heaptag.c)
    target_compile_definitions(test_selftest PRIVATE SELFTEST_TEST)
    target_include_directories(test_selftest PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_selftest PRIVATE wolfssl_host)
    add_test(NAME selftest COMMAND test_selftest)

    # src/core/k1key.c: firmware signing keys, against k256.c and OpenSSL, and that TLS, encoded keys
    # and certificates don't reach the curve (docs/design/signing.md §4).
    if (OpenSSL_FOUND)
        add_executable(test_k1key test_k1key.c ${SOS_ROOT}/src/core/k1key.c ${SOS_ROOT}/src/core/k256.c
            ${SOS_ROOT}/src/core/heaptag.c)
        target_include_directories(test_k1key PRIVATE ${SOS_ROOT}/src)
        target_link_libraries(test_k1key PRIVATE wolfssl_host OpenSSL::Crypto)
        add_test(NAME k1key COMMAND test_k1key)
    endif()

    # `verify` (docs/design/signing.md §7) over the card in memory, on images made and signed here.
    if (TARGET OpenSSL::Crypto)
        set(SIGN_SRC ${SOS_ROOT}/src/files/imgread.c ${SOS_ROOT}/src/files/keyload.c
            ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/files/sha256hw.c fake_sha256.c
            ${SOS_ROOT}/src/core/keyfile.c ${SOS_ROOT}/src/core/k1key.c ${SOS_ROOT}/src/core/k256.c
            ${SOS_ROOT}/src/core/updimg.c ${SOS_ROOT}/src/core/updrules.c ${SOS_ROOT}/src/core/updboard.c
            ${SOS_ROOT}/src/core/updtrust.c ${SOS_ROOT}/src/core/bootkey.c ${SOS_ROOT}/src/core/loopwake.c
            ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/progline.c
            ${SOS_ROOT}/src/shell/charwidth.c ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c
            ${CMAKE_CURRENT_SOURCE_DIR}/stub_shell_waits.c ${FS_MEM_SRC})
        add_executable(test_verify test_verify.c ${SOS_ROOT}/src/files/verify.c ${SIGN_SRC})
        target_include_directories(test_verify PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
        target_compile_definitions(test_verify PRIVATE SOS_UPDATE_INSTALL=1)
        target_link_libraries(test_verify PRIVATE wolfssl_host OpenSSL::Crypto)
        add_test(NAME verify COMMAND test_verify)
        add_executable(test_signkey test_signkey.c ${SOS_ROOT}/src/files/signkey.c ${SIGN_SRC})
        target_include_directories(test_signkey PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
        target_link_libraries(test_signkey PRIVATE wolfssl_host OpenSSL::Crypto)
        add_test(NAME signkey COMMAND test_signkey)
        add_executable(test_sign test_sign.c ${SOS_ROOT}/src/files/sign.c ${SIGN_SRC})
        target_include_directories(test_sign PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
        target_link_libraries(test_sign PRIVATE wolfssl_host OpenSSL::Crypto)
        # The test's own k1key_sign(), which can make a wrong signature, around the real one.
        target_link_options(test_sign PRIVATE -Wl,--wrap=k1key_sign)
        add_test(NAME sign COMMAND test_sign)
        # `sign` and `verify` on real files, for tools/sign-cross.sh: no test by itself.
        add_executable(sign_host sign_host.c ${SOS_ROOT}/src/files/sign.c ${SOS_ROOT}/src/files/verify.c
            ${SIGN_SRC})
        target_include_directories(sign_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
        target_link_libraries(sign_host PRIVATE wolfssl_host OpenSSL::Crypto)
    endif()

    # The TLS handshake's per-certificate yield (#219, WOLFSSL_ASYNC_CERT_YIELD in
    # config/user_settings.h): the firmware's wolfSSL client against an OpenSSL server over
    # memory, with a fresh chain of letsencrypt.org's shape; the verdicts must not change.
    if (TARGET OpenSSL::SSL)
        add_executable(test_tls_yield test_tls_yield.c tls_yield_server.c
            ${SOS_ROOT}/src/tls/tls_errtext.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/tls/tls_versions.c)
        target_include_directories(test_tls_yield PRIVATE ${SOS_ROOT}/src)
        target_link_libraries(test_tls_yield PRIVATE wolfssl_host OpenSSL::SSL OpenSSL::Crypto)
        add_test(NAME tls_yield COMMAND test_tls_yield)
        # src/tls/tls.c itself over a made-up TCP connection: the clear part before the handshake
        # (STARTTLS, docs/design/email.md §10.2), ordinary TLS and plain connections.
        add_executable(test_tls_conn test_tls_conn.c tls_yield_server.c ${SOS_ROOT}/src/tls/tls.c
            ${SOS_ROOT}/src/core/meter.c
            ${SOS_ROOT}/src/tls/tls_errtext.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/tls/tls_versions.c
            ${SOS_ROOT}/src/tls/tls_admit.c ${SOS_ROOT}/src/time/timeconv.c
            ${SOS_ROOT}/src/time/timetrust.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c
            ${SOS_ROOT}/apps/mail/proto/starttls.c ${SOS_ROOT}/apps/mail/proto/smtp_reply.c)
        target_include_directories(test_tls_conn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/tls_conn
            ${CMAKE_CURRENT_SOURCE_DIR}/stubs/lwip_fake ${SOS_ROOT}/src ${SOS_ROOT}/src/ssh/pico-sshd/include)
        target_link_libraries(test_tls_conn PRIVATE wolfssl_host OpenSSL::SSL OpenSSL::Crypto)
        add_test(NAME tls_conn COMMAND test_tls_conn)
        # KeyUpdate requests while the client can't send.
        add_executable(test_tls_keyupdate test_tls_keyupdate.c tls_yield_server.c)
        target_link_libraries(test_tls_keyupdate PRIVATE wolfssl_host OpenSSL::SSL OpenSSL::Crypto)
        add_test(NAME tls_keyupdate COMMAND test_tls_keyupdate)
    else()
        message(WARNING "tls_yield and tls_keyupdate tests skipped: they need OpenSSL's libssl")
    endif()
else()
    message(WARNING "wolfSSH, TLS certificate, selftest and root_bundle tests skipped: they need "
                    "wolfSSL and wolfSSH (WOLFSSL_ROOT, WOLFSSH_ROOT)")
endif()

# src/python/py_run.c with the real MicroPython (lib/micropython). Not under MSan: its collector
# reads the whole C stack, what was never written included.
if (NOT SOS_TEST_MSAN)
include(${SOS_ROOT}/cmake/micropython.cmake)
sos_add_micropython(micropython_host)
# Its collector reads the C stack, so locals must be there and not on ASan's fake stack. Clang also
# refuses two things upstream does on purpose: calls through a cast function pointer, and backward
# jumps in bytecode as unsigned offsets; and it passes for GCC 4.2, for which upstream's collector
# doesn't tell ASan about its reads. And two that do no harm: memcpy() of no bytes from or to NULL
# (an empty list's items), and a float too large for an integer as its hash (any number will do).
if (SOS_TEST_SANITIZE)
    target_compile_options(micropython_host PRIVATE -fno-sanitize=nonnull-attribute,float-cast-overflow)
    if (CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(micropython_host PRIVATE
            -fsanitize-address-use-after-return=never -fno-sanitize=function,pointer-overflow -fgnuc-version=5.0)
    else()
        target_compile_options(micropython_host PRIVATE --param=asan-use-after-return=0)
    endif()
endif()
# In the fuzz build the interpreter itself is instrumented: fuzz_python steers by its paths.
if (SOS_FUZZ)
    # Optimized, or a program takes 25 ms; but for one file, whose assembly clang refuses then.
    target_compile_options(micropython_host PRIVATE -fsanitize=fuzzer-no-link -O1)
    set_property(SOURCE ${SOS_ROOT}/lib/micropython/shared/runtime/gchelper_generic.c APPEND PROPERTY COMPILE_OPTIONS -O0)
endif()
# What stands in for src/python's files that need SOS, where a test isn't about them.
set(PY_NO_SOS ${CMAKE_CURRENT_SOURCE_DIR}/py_no_sos.c)
set(PY_NO_FILES ${CMAKE_CURRENT_SOURCE_DIR}/py_no_files.c)
set(PY_NO_IO ${CMAKE_CURRENT_SOURCE_DIR}/py_no_io.c)
set(PY_NONE ${PY_NO_SOS} ${PY_NO_FILES} ${PY_NO_IO})
add_executable(test_py_run test_py_run.c)
sos_add_python_sos(test_py_run micropython_host ${PY_NONE})
target_include_directories(test_py_run PRIVATE ${SOS_ROOT}/src)
find_package(Threads REQUIRED)
target_link_libraries(test_py_run PRIVATE micropython_host m Threads::Threads)
add_test(NAME py_run COMMAND test_py_run)
# The prompt: its session in py_run.c, and py_complete.c.
add_executable(test_py_prompt test_py_prompt.c)
sos_add_python_sos(test_py_prompt micropython_host ${PY_NONE})
target_include_directories(test_py_prompt PRIVATE ${SOS_ROOT}/src)
target_link_libraries(test_py_prompt PRIVATE micropython_host m Threads::Threads)
add_test(NAME py_prompt COMMAND test_py_prompt)
# src/python/py_core1.c over it: a script as a task on core 1. (The sanitizers' frames are larger.)
add_executable(test_py_core1 test_py_core1.c ${SOS_ROOT}/src/script/script_runner.c ${SOS_ROOT}/src/python/py_core1.c)
sos_add_python_sos(test_py_core1 micropython_host ${PY_NONE})
target_include_directories(test_py_core1 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/include ${SOS_ROOT}/src)
target_compile_definitions(test_py_core1 PRIVATE PY_STACK=524288)
target_link_libraries(test_py_core1 PRIVATE micropython_host m Threads::Threads)
add_test(NAME py_core1 COMMAND test_py_core1)
# src/python/py_sos.c, `import sos`, with stand-ins for script/script_core1.h's functions.
add_executable(test_py_sos test_py_sos.c ${SOS_ROOT}/src/script/script_info.c ${SOS_ROOT}/src/script/script_codec.c
    ${SOS_ROOT}/src/net/http_msg.c)
target_include_directories(test_py_sos PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/include ${SOS_ROOT}/src)
sos_add_python_sos(test_py_sos micropython_host ${SOS_ROOT}/src/python/py_sos.c
    ${PY_NO_FILES} ${PY_NO_IO})
target_link_libraries(test_py_sos PRIVATE micropython_host m Threads::Threads)
add_test(NAME py_sos COMMAND test_py_sos)
# src/python/py_files.c, open() and `os`, over the calls core 0 serves and a card in memory.
add_executable(test_py_files test_py_files.c ${SOS_ROOT}/src/script/script_files.c ${SOS_ROOT}/src/files/openfiles.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
target_include_directories(test_py_files PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/include ${SOS_ROOT}/src)
sos_add_python_sos(test_py_files micropython_host ${SOS_ROOT}/src/python/py_files.c ${PY_NO_SOS} ${PY_NO_IO})
target_link_libraries(test_py_files PRIVATE micropython_host m Threads::Threads)
add_test(NAME py_files COMMAND test_py_files)
# src/python/py_io.c, input(), the standard streams and `time`, with stand-ins for core 0 and the clock.
add_executable(test_py_io test_py_io.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(test_py_io PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/include ${SOS_ROOT}/src)
sos_add_python_sos(test_py_io micropython_host ${SOS_ROOT}/src/python/py_io.c ${PY_NO_SOS} ${PY_NO_FILES})
target_link_libraries(test_py_io PRIVATE micropython_host m Threads::Threads)
add_test(NAME py_io COMMAND test_py_io)
endif()

# src/lua/lua_complete.c: Tab at the Lua prompt, with a real Lua state. LUA_ROOT: as for the
# firmware (cmake/deps.cmake, included above).
if (EXISTS ${LUA_ROOT}/lua.h)
    include(${SOS_ROOT}/cmake/lua-copies.cmake)
    sos_check_lua_copies()
    set(LUA_HOST_SOURCES)
    foreach(f lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes lparser
              lstate lstring ltable ltm lundump lvm lzio lauxlib lbaselib ltablib lmathlib)
        list(APPEND LUA_HOST_SOURCES ${LUA_ROOT}/${f}.c)
    endforeach()
    list(APPEND LUA_HOST_SOURCES ${SOS_ROOT}/src/lua/lstrlib_sos.c ${SOS_ROOT}/src/lua/lua_libtick.c
        ${SOS_ROOT}/src/lua/lua_package.c)
    # The loops of ltablib.c check for a stop, as in the firmware (src/lua/lua_libtick.h).
    set_source_files_properties(${LUA_ROOT}/ltablib.c PROPERTIES COMPILE_OPTIONS
        "-include;${SOS_ROOT}/src/lua/lua_libtick.h")
    add_library(lua_host STATIC ${LUA_HOST_SOURCES})
    target_include_directories(lua_host PUBLIC ${LUA_ROOT} PRIVATE ${SOS_ROOT}/src)
    target_compile_options(lua_host PRIVATE -w)     # Lua's own code, not ours to warn about
    target_link_libraries(lua_host PUBLIC m)
    add_executable(test_lua_complete test_lua_complete.c ${SOS_ROOT}/src/lua/lua_complete.c)
    target_include_directories(test_lua_complete PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_complete PRIVATE lua_host)
    add_test(NAME lua_complete COMMAND test_lua_complete)
    add_executable(test_lua_info test_lua_info.c ${SOS_ROOT}/src/lua/lua_info.c
        ${SOS_ROOT}/src/script/script_info.c)
    target_include_directories(test_lua_info PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_info PRIVATE lua_host)
    add_test(NAME lua_info COMMAND test_lua_info)
    # sos.health()'s pages (#1120): a full registry with long texts, through the real writer.
    add_executable(test_health_page ${SOS_ROOT}/src/core/loopwake.c test_health_page.c ${SOS_ROOT}/src/lua/lua_info.c
        ${SOS_ROOT}/src/script/script_info.c
        ${SOS_ROOT}/src/script/script_health_table.c ${SOS_ROOT}/src/core/health.c ${SOS_ROOT}/src/shell/termtext.c)
    target_include_directories(test_health_page PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_health_page PRIVATE lua_host)
    add_test(NAME health_page COMMAND test_health_page)
    # src/lua/lua_stdin.c: sos.stdin's read() and lines() (#336), with a real Lua state.
    add_executable(test_lua_stdin test_lua_stdin.c ${SOS_ROOT}/src/lua/lua_stdin.c)
    target_include_directories(test_lua_stdin PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_stdin PRIVATE lua_host)
    add_test(NAME lua_stdin COMMAND test_lua_stdin)
    # src/lua/lua_script.c: a script's arguments (#1135) and its directory on package.path (#1141).
    add_executable(test_lua_script test_lua_script.c ${SOS_ROOT}/src/lua/lua_script.c
        ${SOS_ROOT}/src/script/script_opts.c)
    target_include_directories(test_lua_script PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_script PRIVATE lua_host)
    add_test(NAME lua_script COMMAND test_lua_script)
    # src/lua/lua_input.c: sos.input's Lua side (#1138), with a fake question.
    add_executable(test_lua_input test_lua_input.c ${SOS_ROOT}/src/lua/lua_input.c)
    target_include_directories(test_lua_input PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_input PRIVATE lua_host)
    add_test(NAME lua_input COMMAND test_lua_input)
    # src/lua/lua_screen.c and script_screen_view.c: sos.screen's Lua side over the real rows and
    # keys of core 0's side, and the rows as the frame driver gets them.
    add_executable(test_lua_screen test_lua_screen.c ${SOS_ROOT}/src/lua/lua_screen.c
        ${SOS_ROOT}/src/script/script_screen_view.c ${SOS_ROOT}/src/edit/screen.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/shell/termtext.c
        ${SOS_ROOT}/src/shell/charwidth.c)
    target_include_directories(test_lua_screen PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_screen PRIVATE lua_host)
    add_test(NAME lua_screen COMMAND test_lua_screen)

    # src/lua/lua_mem.c: a script's allocator keeps the heap's reserve, and the start check (#710).
    add_executable(test_lua_mem test_lua_mem.c ${SOS_ROOT}/src/lua/lua_mem.c ${SOS_ROOT}/src/script/script_mem.c
        ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/core/core1_mem.c
        ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(test_lua_mem PRIVATE ${SOS_ROOT}/src)
    target_compile_definitions(test_lua_mem PRIVATE SCRIPT_IN_PIECE=0)      # as on the Pico 2 W
    target_link_libraries(test_lua_mem PRIVATE lua_host)
    add_test(NAME lua_mem COMMAND test_lua_mem)
    # The same over an arena of the script's own (the Plus 2 W, docs/design/lua-arena.md), in the
    # PSRAM pool and in SRAM.
    add_executable(test_lua_mem_arena test_lua_mem_arena.c ${SOS_ROOT}/src/lua/lua_mem.c ${SOS_ROOT}/src/script/script_mem.c
        ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/core/core1_mem.c ${SOS_ROOT}/src/native/box_check.c ${SOS_ROOT}/src/core/core1_regions.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_PSHEAP_SRC})
    target_include_directories(test_lua_mem_arena PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
    target_compile_definitions(test_lua_mem_arena PRIVATE SOS_PSHEAP_RESET=1 LUA_ARENA=1)
    target_link_libraries(test_lua_mem_arena PRIVATE lua_host)
    add_test(NAME lua_mem_arena COMMAND test_lua_mem_arena)

    # src/lua/lua_core1.c, core 1's side of a script, whole: Lua compiled as in the firmware (lua_port.h),
    # against a core 0 that answers each request on the spot (lua_core1/fake_core0.c). The seed is
    # fixed and the cache of strings, which goes by addresses, has one place, so that tables and memory
    # are the same in every run.
    set(LUA_CORE1_VM)
    foreach(f lapi lcode lctype ldebug ldo lfunc lgc llex lmem lobject lopcodes lparser
              lstate lstring ltable ltm lvm lzio lauxlib lbaselib lmathlib ltablib
              lutf8lib)
        list(APPEND LUA_CORE1_VM ${LUA_ROOT}/${f}.c)
    endforeach()
    # core/core1_statics.h with sections, as on the board: a start clears Lua's.
    set(LUA_CORE1_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/include
        ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/include)
    add_library(lua_core1_vm OBJECT ${LUA_CORE1_VM} ${SOS_ROOT}/src/lua/lstrlib_sos.c)
    target_include_directories(lua_core1_vm PRIVATE ${LUA_CORE1_INCLUDE} ${LUA_ROOT}
        ${SOS_ROOT}/src)
    target_compile_definitions(lua_core1_vm PRIVATE STRCACHE_N=1 STRCACHE_M=1)
    target_compile_options(lua_core1_vm PRIVATE -w "-Dluai_makeseed()=1u" "SHELL:-include ${SOS_ROOT}/src/lua/lua_port.h")
    # Not the source files' own properties: lua_host compiles ltablib.c too, with the same loops that
    # check for a stop (above). SOS_LUA_BASELIB means something with lua_port.h only.
    set_source_files_properties(${LUA_ROOT}/lbaselib.c PROPERTIES COMPILE_DEFINITIONS SOS_LUA_BASELIB)
    add_library(lua_core1_coro OBJECT ${LUA_ROOT}/lcorolib.c)
    target_include_directories(lua_core1_coro PRIVATE ${LUA_CORE1_INCLUDE}
        ${LUA_ROOT} ${SOS_ROOT}/src)
    target_compile_definitions(lua_core1_coro PRIVATE SOS_LUA_COROLIB STRCACHE_N=1 STRCACHE_M=1)
    target_compile_options(lua_core1_coro PRIVATE -w "SHELL:-include ${SOS_ROOT}/src/lua/lua_port.h")
    file(GLOB LUA_CORE1_SRC CONFIGURE_DEPENDS ${SOS_ROOT}/src/lua/lua_*.c)
    list(FILTER LUA_CORE1_SRC EXCLUDE REGEX "/lua_(lang|fp|fp_heap|fp_pool)\\.c$")   # core 0's; newlib's
    foreach (t test_lua_core1 test_lua_core1_statics)   # the same again as on the Pico 2 W: the mailbox in statics
        add_executable(${t} test_lua_core1.c lua_core1/fake_core0.c ${LUA_CORE1_SRC}
            $<TARGET_OBJECTS:lua_core1_vm> $<TARGET_OBJECTS:lua_core1_coro>
            ${SOS_ROOT}/src/script/script_core1.c ${SOS_ROOT}/src/script/script_runner.c ${SOS_ROOT}/src/core/core1_wait.c
            ${SOS_ROOT}/src/script/script_codec.c ${SOS_ROOT}/src/script/script_http_ask.c
            ${SOS_ROOT}/src/script/script_info.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/script/script_mem.c
            ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/time/datefmt.c
            ${SOS_ROOT}/src/core/core1_mem.c ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/lib/tlsf/tlsf.c)
        target_include_directories(${t} PRIVATE ${LUA_CORE1_INCLUDE}
            ${CMAKE_CURRENT_SOURCE_DIR} ${LUA_ROOT} ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
        target_compile_definitions(${t} PRIVATE LUA_ARENA=1 SOS_HAVE_FILES=1 SOS_HAVE_LUA=1
            SOS_HAVE_HTTPD=1 SOS_HAVE_WIREGUARD=1 SOS_FEATURE_LIST="made up"
            RECORD_FILE="${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/record.txt")
        target_link_libraries(${t} PRIVATE m)
    endforeach()
    target_compile_definitions(test_lua_core1_statics PRIVATE SCRIPT_IN_PIECE=0)
    add_test(NAME lua_core1_statics COMMAND test_lua_core1_statics)
    add_test(NAME lua_core1 COMMAND test_lua_core1)

    # src/lua/lua_repl.c, lua_guard.c: a prompt line whose own text can't be allocated says so and
    # the session goes on; an error outside any protected call ends the run instead of aborting.
    add_executable(test_lua_repl test_lua_repl.c ${SOS_ROOT}/src/lua/lua_repl.c
        ${SOS_ROOT}/src/lua/lua_guard.c)
    target_include_directories(test_lua_repl PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_repl PRIVATE lua_host)
    add_test(NAME lua_repl COMMAND test_lua_repl)

    # src/lua/lua_fp_pool.c: the memory the C library's float conversions get on core 1.
    add_executable(test_lua_fp_pool test_lua_fp_pool.c ${SOS_ROOT}/src/lua/lua_fp_pool.c)
    target_include_directories(test_lua_fp_pool PRIVATE ${SOS_ROOT}/src)
    add_test(NAME lua_fp_pool COMMAND test_lua_fp_pool)

    # src/lua/lua_inttext.c: Lua's integers come out as snprintf writes them.
    add_executable(test_lua_inttext test_lua_inttext.c ${SOS_ROOT}/src/lua/lua_inttext.c)
    target_include_directories(test_lua_inttext PRIVATE ${SOS_ROOT}/src)
    add_test(NAME lua_inttext COMMAND test_lua_inttext)

    # src/lua/lua_numeral.c: the float conversion Lua uses converts numerals up to a length only.
    add_executable(test_lua_numeral test_lua_numeral.c ${SOS_ROOT}/src/lua/lua_numeral.c)
    target_include_directories(test_lua_numeral PRIVATE ${SOS_ROOT}/src)
    add_test(NAME lua_numeral COMMAND test_lua_numeral)

    # src/lua/lstrlib_sos.c: the pattern matcher's stop check (#483).
    # src/lua/lua_la.c: sos.la gives the bits of the Lua it replaces, on tables made every way.
    add_executable(test_lua_la test_lua_la.c ${SOS_ROOT}/src/lua/lua_la.c)
    target_include_directories(test_lua_la PRIVATE ${SOS_ROOT}/src)
    target_compile_options(test_lua_la PRIVATE -ffp-contract=off)
    target_link_libraries(test_lua_la PRIVATE lua_host)
    add_test(NAME lua_la COMMAND test_lua_la)

    add_executable(test_lua_match test_lua_match.c)
    target_include_directories(test_lua_match PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_match PRIVATE lua_host)
    add_test(NAME lua_match COMMAND test_lua_match)

    # src/lua/lua_headers.c: sos.http's response headers as a table, a cut last line included (#518).
    add_executable(test_lua_headers test_lua_headers.c ${SOS_ROOT}/src/lua/lua_headers.c)
    target_include_directories(test_lua_headers PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_headers PRIVATE lua_host)
    add_test(NAME lua_headers COMMAND test_lua_headers)
    add_executable(test_lua_date test_lua_date.c ${SOS_ROOT}/src/lua/lua_date.c ${SOS_ROOT}/src/time/datefmt.c
                   ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/time/tzrule.c)
    target_include_directories(test_lua_date PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_date PRIVATE lua_host)
    add_test(NAME lua_date COMMAND test_lua_date)
    add_executable(test_script_codec test_script_codec.c ${SOS_ROOT}/src/script/script_codec.c)
    target_include_directories(test_script_codec PRIVATE ${SOS_ROOT}/src)
    add_test(NAME script_codec COMMAND test_script_codec)
    add_executable(test_lua_json test_lua_json.c ${SOS_ROOT}/src/lua/lua_json.c)
    target_include_directories(test_lua_json PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_json PRIVATE lua_host)
    add_test(NAME lua_json COMMAND test_lua_json)
    # src/lua/lua_sandbox.c: `load` text only, no string.dump (#476), with a real Lua state.
    add_executable(test_lua_sandbox test_lua_sandbox.c ${SOS_ROOT}/src/lua/lua_sandbox.c)
    target_include_directories(test_lua_sandbox PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_lua_sandbox PRIVATE lua_host)
    add_test(NAME lua_sandbox COMMAND test_lua_sandbox)
else()
    message(WARNING "LUA_ROOT (${LUA_ROOT}) has no lua.h: test_lua_complete is skipped")
endif()

# src/files/sdfault.c: `sd fault`'s count and decision (test builds only, so built here with
# SOS_TEST_COMMANDS like the firmware's test image).
add_executable(test_sdfault test_sdfault.c ${SOS_ROOT}/src/files/sdfault.c)
target_include_directories(test_sdfault PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_sdfault PRIVATE SOS_TEST_COMMANDS=1)
add_test(NAME sdfault COMMAND test_sdfault)

# The SD driver's copy (lib/sdcard; docs/design/sd-vendor.md).
set(SDCARD_DIR ${SOS_ROOT}/lib/sdcard)

# The SD library's multi-block write, as the firmware compiles it (lib/sdcard, with SOS's
# change: lib/sdcard/SOS-CHANGES.md): send_all_blocks(), pre_erase_send(), in_sd_write_blocks() and
# sd_write_blocks() are cut out of it here, each from its definition to the first line that is
# just '}', and tests/test_sd_write_retry.c runs them against a card model.
set(SDCARD_SPI_C ${SDCARD_DIR}/sd_driver/SPI/sd_card_spi.c)
file(READ ${SDCARD_SPI_C} sd_spi_src)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SDCARD_SPI_C})
set(sd_write_fns "")
foreach(fn send_all_blocks pre_erase_send in_sd_write_blocks sd_write_blocks)
    string(FIND "${sd_spi_src}" "\nstatic block_dev_err_t ${fn}(" at)
    if (at LESS 0)
        message(FATAL_ERROR "${SDCARD_SPI_C} no longer defines ${fn}(): "
            "tests/test_sd_write_retry.c must follow the library")
    endif()
    string(SUBSTRING "${sd_spi_src}" ${at} -1 rest)
    string(FIND "${rest}" "\n}\n" end)
    math(EXPR end "${end} + 3")
    string(SUBSTRING "${rest}" 0 ${end} body)
    string(APPEND sd_write_fns "${body}")
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/sd_write_fns.inc.tmp "${sd_write_fns}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/sd_write_fns.inc.tmp
    ${CMAKE_CURRENT_BINARY_DIR}/sd_write_fns.inc COPYONLY)
add_executable(test_sd_write_retry test_sd_write_retry.c)
target_include_directories(test_sd_write_retry PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
    ${SDCARD_DIR}/include)
add_test(NAME sd_write_retry COMMAND test_sd_write_retry)

# The library's sd_card_spi.c and sd_spi.c whole, over a card that sees every byte of the SPI: what
# is left after a block of a write is abandoned part way, and after a board reset inside one (#1118).
# -funsigned-char: as on ARM (sd_wait_ready() compares a plain char with 0xFF).
add_executable(test_sd_recover test_sd_recover.c ${SDCARD_SPI_C}
    ${SDCARD_DIR}/sd_driver/SPI/sd_spi.c ${SDCARD_DIR}/sd_driver/sd_timeouts.c
    ${SDCARD_DIR}/src/crc.c ${SDCARD_DIR}/src/util.c)
target_include_directories(test_sd_recover SYSTEM PRIVATE stubs/sdspi
    ${SDCARD_DIR}/sd_driver ${SDCARD_DIR}/sd_driver/SPI ${SDCARD_DIR}/include)
set_source_files_properties(${SDCARD_SPI_C} ${SDCARD_DIR}/sd_driver/SPI/sd_spi.c
    ${SDCARD_DIR}/sd_driver/sd_timeouts.c ${SDCARD_DIR}/src/crc.c ${SDCARD_DIR}/src/util.c
    PROPERTIES COMPILE_OPTIONS "-w;-funsigned-char")
target_compile_definitions(test_sd_recover PRIVATE USE_DBG_PRINTF=1)
add_test(NAME sd_recover COMMAND test_sd_recover)

# The library's read entry, sd_read_blocks(), cut out the same way (SOS's change: a multi-block
# read never takes in the card's last sector, #1293), run by tests/test_sd_read_end.c against a
# card whose read-ahead past its end spoils the stop, as dev-3's SDU1 does.
string(FIND "${sd_spi_src}" "\nstatic block_dev_err_t sd_read_blocks(" at)
if (at LESS 0)
    message(FATAL_ERROR "${SDCARD_SPI_C} no longer defines sd_read_blocks(): "
        "tests/test_sd_read_end.c must follow the library")
endif()
string(SUBSTRING "${sd_spi_src}" ${at} -1 rest)
string(FIND "${rest}" "\n}\n" end)
math(EXPR end "${end} + 3")
string(SUBSTRING "${rest}" 0 ${end} sd_read_fns)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/sd_read_fns.inc.tmp "${sd_read_fns}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/sd_read_fns.inc.tmp
    ${CMAKE_CURRENT_BINARY_DIR}/sd_read_fns.inc COPYONLY)
add_executable(test_sd_read_end test_sd_read_end.c)
target_include_directories(test_sd_read_end PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME sd_read_end COMMAND test_sd_read_end)

# The library's erase (SOS's addition for `sd trim`), cut out the same way and run by
# tests/test_sd_erase.c against a card model.
set(sd_erase_fns "")
foreach(sig "static uint32_t ssr_bits(" "static void ssr_parse(" "static bool sd_erase_info_get("
        "static uint32_t erase_timeout_ms(" "static bool erase_wait("
        "static block_dev_err_t erase_once(" "static block_dev_err_t sd_erase_blocks(")
    string(FIND "${sd_spi_src}" "\n${sig}" at)
    if (at LESS 0)
        message(FATAL_ERROR "${SDCARD_SPI_C} no longer defines '${sig}': "
            "tests/test_sd_erase.c must follow the library")
    endif()
    string(SUBSTRING "${sd_spi_src}" ${at} -1 rest)
    string(FIND "${rest}" "\n}\n" end)
    math(EXPR end "${end} + 3")
    string(SUBSTRING "${rest}" 0 ${end} body)
    string(APPEND sd_erase_fns "${body}")
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/sd_erase_fns.inc.tmp "${sd_erase_fns}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/sd_erase_fns.inc.tmp
    ${CMAKE_CURRENT_BINARY_DIR}/sd_erase_fns.inc COPYONLY)
add_executable(test_sd_erase test_sd_erase.c)
target_include_directories(test_sd_erase PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${SDCARD_DIR}/include)
add_test(NAME sd_erase COMMAND test_sd_erase)

# The library's vendor read (SOS's addition for `sd health`: CMD56 read, bit 0 set only), cut out
# the same way and run by tests/test_sd_vendor.c against a card model.
set(sd_vendor_fns "")
foreach(sig "static void sd_vendor_recover(" "static void sd_vendor_unstick("
        "static block_dev_err_t sd_read_vendor(")
    string(FIND "${sd_spi_src}" "\n${sig}" at)
    if (at LESS 0)
        message(FATAL_ERROR "${SDCARD_SPI_C} no longer defines '${sig}': "
            "tests/test_sd_vendor.c must follow the library")
    endif()
    string(SUBSTRING "${sd_spi_src}" ${at} -1 rest)
    string(FIND "${rest}" "\n}\n" end)
    math(EXPR end "${end} + 3")
    string(SUBSTRING "${rest}" 0 ${end} body)
    string(APPEND sd_vendor_fns "${body}")
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/sd_vendor_fns.inc.tmp "${sd_vendor_fns}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/sd_vendor_fns.inc.tmp
    ${CMAKE_CURRENT_BINARY_DIR}/sd_vendor_fns.inc COPYONLY)
add_executable(test_sd_vendor test_sd_vendor.c)
target_include_directories(test_sd_vendor PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
add_test(NAME sd_vendor COMMAND test_sd_vendor)

# src/files/cardhealth.c: `sd health`'s dump and vendor decoders, against synthetic blocks.
add_executable(test_cardhealth test_cardhealth.c ${SOS_ROOT}/src/files/cardhealth.c)
target_include_directories(test_cardhealth PRIVATE ${SOS_ROOT}/src)
add_test(NAME cardhealth COMMAND test_cardhealth)

# src/files/vendor_read.c: the hold's side of `sd health`'s read (states, results, the check after
# a failure, the words), against a fake card.
add_executable(test_vendor_read test_vendor_read.c ${SOS_ROOT}/src/files/vendor_read.c)
target_include_directories(test_vendor_read PRIVATE ${SOS_ROOT}/src ${SDCARD_DIR}/sd_driver)
add_test(NAME vendor_read COMMAND test_vendor_read)

# src/script/script_held.c: the file or directory a script reads, held open between requests (#517),
# through the file layer: over its card in memory (FS_MEM_SRC, room for 4096 entries; over ext4
# as its twin).
add_executable(test_script_held test_script_held.c layer_files.c ${SOS_ROOT}/src/script/script_held.c ${SOS_ROOT}/src/files/untrusted.c
    ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
target_include_directories(test_script_held PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_script_held PRIVATE FS_MEM_ENTRIES=4096)
add_test(NAME script_held COMMAND test_script_held)
# src/lua/lua_file.c: io.open with a real Lua state in 128 KB, over script_files.c and the calls it serves
# (src/files/openfiles.c) on the layer's card in memory: every mode, reads and writes mixed, files never closed,
# a full or failing card, a stop at each call, memory running out, and chance work as Lua's own io does it.
# And src/lua/lua_os.c, Lua's os, and src/lua/lua_lfs.c, lfs, over the same.
add_executable(test_lua_file test_lua_file.c ${SOS_ROOT}/src/lua/lua_file.c ${SOS_ROOT}/src/lua/lua_os.c
    ${SOS_ROOT}/src/lua/lua_lfs.c ${SOS_ROOT}/src/script/script_held.c ${SOS_ROOT}/src/files/untrusted.c ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c
    ${SOS_ROOT}/src/lua/lua_date.c ${SOS_ROOT}/src/time/datefmt.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/script/script_files.c
    ${SOS_ROOT}/src/files/openfiles.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC}
    ${LUA_ROOT}/liolib.c)                       # Lua's own, to compare with
set_source_files_properties(${LUA_ROOT}/liolib.c PROPERTIES COMPILE_OPTIONS -w)
target_compile_definitions(test_lua_file PRIVATE SOS_HAVE_FILES=1 FS_MEM_ENTRIES=1024
    LFS_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/lfs_same.lua")
target_include_directories(test_lua_file PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_core1/include ${SOS_ROOT}/src)
target_link_libraries(test_lua_file PRIVATE lua_host)
add_test(NAME lua_file COMMAND test_lua_file)


# apps/mail/proto/folder.c: folder names on the card.
add_executable(test_mail_folder test_mail_folder.c ${SOS_ROOT}/apps/mail/proto/folder.c
    ${SOS_ROOT}/apps/mail/proto/mutf7.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_mail_folder PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_folder COMMAND test_mail_folder)

# apps/mail/proto/folderlist.c: the server's folders kept on the card (mail-reader-2.md §2).
add_executable(test_mail_folderlist test_mail_folderlist.c ${SOS_ROOT}/apps/mail/proto/folderlist.c)
target_include_directories(test_mail_folderlist PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_folderlist COMMAND test_mail_folderlist)
# apps/mail/store.c and sync.c, the mail program's: over the PC's files, with every call that changes one wrapped, so that
# a sync can be cut before it or another program can come between.
add_executable(test_mail_app_sync test_mail_app_sync.c mail_fake_server.c ${SOS_ROOT}/apps/mail/store.c ${SOS_ROOT}/apps/mail/sync.c
    ${SOS_ROOT}/apps/mail/index.c ${MAIL_SUMMARY_SOURCES}
    ${SOS_ROOT}/apps/mail/proto/maildir.c ${SOS_ROOT}/apps/mail/proto/session.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c
    ${SOS_ROOT}/apps/mail/proto/imap_parse.c ${SOS_ROOT}/apps/mail/proto/imap_cmd.c)
target_include_directories(test_mail_app_sync PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/mail)
target_link_options(test_mail_app_sync PRIVATE -Wl,--wrap=malloc,--wrap=open,--wrap=close,--wrap=read,--wrap=write,--wrap=rename,--wrap=unlink,--wrap=mkdir,--wrap=opendir)
add_test(NAME mail_app_sync COMMAND test_mail_app_sync)
add_executable(test_mail_app_box test_mail_app_box.c ${SOS_ROOT}/apps/mail/box.c ${SOS_ROOT}/apps/mail/store.c
    ${SOS_ROOT}/apps/mail/index.c ${MAIL_SUMMARY_SOURCES} ${SOS_ROOT}/apps/mail/proto/maildir.c)
target_include_directories(test_mail_app_box PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/mail)
target_link_options(test_mail_app_box PRIVATE -Wl,--wrap=rename)
add_test(NAME mail_app_box COMMAND test_mail_app_box)
add_executable(test_mail_app_drafts test_mail_app_drafts.c ${SOS_ROOT}/apps/mail/drafts.c ${SOS_ROOT}/apps/mail/render.c
    ${SOS_ROOT}/apps/mail/store.c ${MAIL_REPLY_SOURCES} ${SOS_ROOT}/apps/mail/proto/header.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/apps/mail/proto/mime_text.c
    ${SOS_ROOT}/apps/mail/proto/mime_parse.c ${SOS_ROOT}/apps/mail/proto/mime_html.c)
target_include_directories(test_mail_app_drafts PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/mail)
add_test(NAME mail_app_drafts COMMAND test_mail_app_drafts)
add_executable(test_mail_app_settings test_mail_app_settings.c ${SOS_ROOT}/apps/mail/settings.c ${SOS_ROOT}/apps/mail/proto/draft.c)
target_include_directories(test_mail_app_settings PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/apps/mail)
add_test(NAME mail_app_settings COMMAND test_mail_app_settings)
# tests/mail_fake_server.c itself: what the sync's tests and fuzzer lean on.
add_executable(test_mail_fake_server test_mail_fake_server.c mail_fake_server.c)
target_include_directories(test_mail_fake_server PRIVATE ${SOS_ROOT}/src)
add_test(NAME mail_fake_server COMMAND test_mail_fake_server)
# src/files/stage.c: staged writes, one rename over the target, and the sweep that empties the
# staging directories (docs/design/fs-layout.md §4); its ext4 twin cuts the power after every
# write of a commit and of a sweep.
add_executable(test_stage test_stage.c ${SOS_ROOT}/src/files/stage.c ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
target_include_directories(test_stage PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_stage PRIVATE FS_MEM_ENTRIES=1024)   # a flooded staging directory
add_test(NAME stage COMMAND test_stage)

# src/files/owners.c: whose the card is (/sys/owners), the layout's modes, the repair at mount,
# the homes and the sweep per user (docs/design/permissions.md §5, §6), over the card in memory
# and over ext4 as its twin.
add_executable(test_owners test_owners.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/owners.c ${SOS_ROOT}/src/files/stage.c
    ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c ${SOS_ROOT}/src/files/path.c
    ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC})
target_include_directories(test_owners PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_owners PRIVATE FS_MEM_ENTRIES=256)    # the staging tree of the adopt test
target_link_options(test_owners PRIVATE -Wl,--wrap=heap_alloc_in)    # no memory for the owners file
add_test(NAME owners COMMAND test_owners)

# Started first on a first run (later runs use ctest's own timings).
set_tests_properties(tzrule PROPERTIES COST 100)

# Readers of the log files as `cat`, SFTP, a script's held file and `tail -f` take them, through
# the file layer over its card in memory (FS_MEM_SRC) and over ext4 as its twin.
add_executable(test_logreaders_cmds ${SOS_ROOT}/src/core/loopwake.c test_logreaders_cmds.c
    ${SOS_ROOT}/src/ssh/sftp_fs.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c
    ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/words.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/logfile_fat.c
    ${SOS_ROOT}/src/script/script_held.c ${SOS_ROOT}/src/files/untrusted.c ${SOS_ROOT}/src/files/tail.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_logreaders_cmds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sftp ${SOS_ROOT}/src)
add_test(NAME logreaders_cmds COMMAND test_logreaders_cmds)
# src/man/man.c's install through the file layer over its card in memory (FS_MEM_SRC, room for
# 256 entries: /sys/man's 70 old pages; over ext4 as its twin), with a scripted HTTP client: the
# firmware's commit
# only (no main fallback), the archive cap, a --from file that isn't an archive kept (#498);
# the gzipped tar checked whole before any page is written, and the download's SHA-256
if (TARGET wolfcrypt_host)
    # against the firmware's (#991). wolfCrypt hashes the download.
    add_executable(test_man_install ${SOS_ROOT}/src/core/loopwake.c test_man_install.c
        ${SOS_ROOT}/src/files/untrusted.c
        ${SOS_ROOT}/src/files/untrusted_warn.c
        ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c
        ${SOS_ROOT}/src/man/man.c ${SOS_ROOT}/src/man/man_topic.c
        ${SOS_ROOT}/src/files/stage.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/core/repo_url.c ${SOS_ROOT}/src/core/heaptag.c
        ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c
        ${SOS_ROOT}/src/files/tar_parse.c ${SOS_ROOT}/src/files/bigjob.c
        ${SOS_ROOT}/src/time/timeconv.c ${FS_MEM_SRC})
    target_compile_definitions(test_man_install PRIVATE FS_MEM_ENTRIES=256)
    target_include_directories(test_man_install PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_link_libraries(test_man_install PRIVATE zlib_host wolfcrypt_host)
    add_test(NAME man_install COMMAND test_man_install)
    # The same with SOS_FEATURE_PROGRAMS_ONLY, which keeps `man install` alone.
    add_executable(test_man_install_programs_only ${SOS_ROOT}/src/core/loopwake.c test_man_install.c
        ${SOS_ROOT}/src/files/untrusted.c
        ${SOS_ROOT}/src/files/untrusted_warn.c
        ${SOS_ROOT}/src/shell/question.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c
        ${SOS_ROOT}/src/man/man.c ${SOS_ROOT}/src/man/man_topic.c
        ${SOS_ROOT}/src/files/stage.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/core/repo_url.c ${SOS_ROOT}/src/core/heaptag.c
        ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c
        ${SOS_ROOT}/src/files/tar_parse.c ${SOS_ROOT}/src/files/bigjob.c
        ${SOS_ROOT}/src/time/timeconv.c ${FS_MEM_SRC})
    target_compile_definitions(test_man_install_programs_only PRIVATE FS_MEM_ENTRIES=256)
    target_include_directories(test_man_install_programs_only PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_link_libraries(test_man_install_programs_only PRIVATE zlib_host wolfcrypt_host)
    add_test(NAME man_install_programs_only COMMAND test_man_install_programs_only)
    target_sources(test_man_install_programs_only PRIVATE stub_shell_waits.c)
    target_compile_options(test_man_install_programs_only PRIVATE -USOS_HAVE_PROGRAMS_ONLY -DSOS_HAVE_PROGRAMS_ONLY=1 -Wno-unused-function -Wno-unused-variable)
endif()
# src/time/tzzone.c's install through the file layer over its card in memory (FS_MEM_SRC; over
# ext4 as its twin), with a scripted HTTP client (#994): the commit's tz/zones.bundle.gz
# downloaded whole, checked against the embedded SHA-256, inflated onto the card; caps, heap
# checks, damaged and hostile files, Ctrl-C, and --from plain or gzipped.
if (TARGET wolfcrypt_host)
    add_executable(test_tz_install ${SOS_ROOT}/src/core/loopwake.c test_tz_install.c
        ${SOS_ROOT}/src/files/untrusted.c
        ${SOS_ROOT}/src/files/untrusted_warn.c
        ${SOS_ROOT}/src/time/tzzone.c ${SOS_ROOT}/src/shell/rights.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/time/tzbundle.c
        ${SOS_ROOT}/src/time/tzrule.c
        ${SOS_ROOT}/src/files/stage.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/core/repo_url.c ${SOS_ROOT}/src/core/heaptag.c
        ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/fs/fs_gets.c
        ${SOS_ROOT}/src/time/timeconv.c ${FS_MEM_SRC})
    target_include_directories(test_tz_install PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src ${CMAKE_CURRENT_BINARY_DIR}/generated)
    target_compile_definitions(test_tz_install PRIVATE
        TZ_BUNDLE="${SOS_ROOT}/tz/zones.bundle" TZ_BUNDLE_GZ="${SOS_ROOT}/tz/zones.bundle.gz")
    target_link_libraries(test_tz_install PRIVATE zlib_host wolfcrypt_host)
    add_test(NAME tz_install COMMAND test_tz_install)
endif()
# src/files/rm.c and walk.c through the file layer over its card in memory (#675, #1196), and
# over ext4 as test_rm_ext4 (sos_ext4_twin below): rm -r deletes a tree while reading it,
# deeper than the walk keeps open and wider than a step; refusals delete nothing (a working
# directory however spelled, another shell's, a script's, another rm -r's tree); what can't go
# stays with its parents (an open file, a removal the card fails, a path over 511 bytes, a
# directory deeper than the walk goes: longtree.h, #1427); a card
# change, a slow client, Ctrl-C and a session ending close everything; rm deletes as its shell,
# and ':' and control characters are a name's bytes (#1426); mv and cp into a directory,
# long names, the full card.
add_executable(test_rm ${SOS_ROOT}/src/core/loopwake.c test_rm.c ${SOS_ROOT}/src/files/rm.c
    ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/ls.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c ${SOS_ROOT}/src/shell/progline.c)
target_include_directories(test_rm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_rm PRIVATE FS_MEM_ENTRIES=1024)   # 672 in one tree
add_test(NAME rm COMMAND test_rm)
# src/files/du.c on the walker (#680) through the file layer over its card in memory (FS_MEM_SRC),
# and over ext4 as its twin: per directory and -s lines, -b, arguments, an unreadable name, a
# directory bigger than a step, a slow client, Ctrl-C, a card change and the layer's refusals;
# a tree that reaches 511 bytes, and one deeper than the walk goes (longtree.h, #1427). On
# the twin alone, the space used is what the ext4 card lost making the tree (files rounded to
# blocks, directories' own blocks, an emptied directory's kept ones), but for extent-tree blocks.
add_executable(test_du ${SOS_ROOT}/src/core/loopwake.c test_du.c ${SOS_ROOT}/src/files/du.c
    ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_du PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_du PRIVATE FS_MEM_ENTRIES=1024)
add_test(NAME du COMMAND test_du)
# src/files/find.c on the walker, through the file layer over its card in memory; test_find_ext4 below.
add_executable(test_find ${SOS_ROOT}/src/core/loopwake.c test_find.c ${SOS_ROOT}/src/files/find.c
    ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_find PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_find PRIVATE FS_MEM_ENTRIES=1024)
add_test(NAME find COMMAND test_find)
# src/files/cmp.c through the file layer over its card in memory: GNU's words for what differs.
add_executable(test_cmp ${SOS_ROOT}/src/core/loopwake.c test_cmp.c ${SOS_ROOT}/src/files/cmp.c
    ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_cmp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME cmp COMMAND test_cmp)
# src/files/tail.c (#715) through the file layer over its card in memory (FS_MEM_SRC), and over
# ext4 as its twin: tail [<n>] <file> reads only the end; tail -f follows appends, starts over
# on truncation, ends when the file or the card is gone, retries a file another writer holds
# (FS_BUSY), and never holds the file between polls (the log writer's append-open works).
add_executable(test_tail ${SOS_ROOT}/src/core/loopwake.c test_tail.c ${SOS_ROOT}/src/files/tail.c
    ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_tail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME tail COMMAND test_tail)
# src/shell/globexp.c over src/files/glob_fs.c (#970) through the file layer's backend in memory
# (FS_MEM_SRC), and over ext4 as its twin (#1268): names by their bytes, dot names, directories
# only, the working directory, a file where a directory is wanted, the refusals, the shell's cred.
add_executable(test_glob_fs test_glob_fs.c ${SOS_ROOT}/src/files/glob_fs.c
    ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/glob.c ${SOS_ROOT}/src/shell/words.c
    ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_glob_fs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME glob_fs COMMAND test_glob_fs)
# src/files/script_fs.c, `sh <file>`'s card reader, through the file layer over its card in
# memory (FS_MEM_SRC; over ext4 as its twin): reads from an offset, the identity script.c
# compares (decision 23), the results its failures are worded from, the shell's cred.
add_executable(test_script_fs test_script_fs.c ${SOS_ROOT}/src/files/script_fs.c
        ${SOS_ROOT}/src/files/untrusted.c
        ${SOS_ROOT}/src/files/untrusted_warn.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/time/timeconv.c ${FS_MEM_SRC})
target_include_directories(test_script_fs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME script_fs COMMAND test_script_fs)
# src/files/byname_fs.c, the card's side of running a script by its name (docs/design/run-by-name.md),
# through the file layer over its card in memory (FS_MEM_SRC; over ext4 as its twin): each
# question as the shell's user, only a regular file counts, no card and a card that isn't adopted.
add_executable(test_byname_fs test_byname_fs.c ${SOS_ROOT}/src/files/byname_fs.c ${SOS_ROOT}/src/files/maystart.c ${SOS_ROOT}/src/files/rootalone.c
    ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC})
target_include_directories(test_byname_fs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_byname_fs PRIVATE FS_MEM_ENTRIES=1024)   # a directory of 300 names
add_test(NAME byname_fs COMMAND test_byname_fs)
# The same with SOS_FEATURE_PROGRAMS_ONLY: a case of its own.
add_executable(test_byname_fs_programs_only test_byname_fs.c ${SOS_ROOT}/src/files/byname_fs.c ${SOS_ROOT}/src/files/maystart.c ${SOS_ROOT}/src/files/rootalone.c
    ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC})
target_include_directories(test_byname_fs_programs_only PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_byname_fs_programs_only PRIVATE FS_MEM_ENTRIES=1024)
target_compile_options(test_byname_fs_programs_only PRIVATE -USOS_HAVE_PROGRAMS_ONLY -DSOS_HAVE_PROGRAMS_ONLY=1 -Wno-unused-function -Wno-unused-variable)
add_test(NAME byname_fs_programs_only COMMAND test_byname_fs_programs_only)
# The same in a build without native programs (docs/design/native.md §8).
add_executable(test_byname_fs_plain test_byname_fs.c ${SOS_ROOT}/src/files/byname_fs.c
    ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC})
target_include_directories(test_byname_fs_plain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_byname_fs_plain PRIVATE FS_MEM_ENTRIES=1024)
target_compile_options(test_byname_fs_plain PRIVATE -USOS_HAVE_NATIVE -DSOS_HAVE_NATIVE=0)
add_test(NAME byname_fs_plain COMMAND test_byname_fs_plain)
# The same in a build without Lua.
add_executable(test_byname_fs_no_lua test_byname_fs.c ${SOS_ROOT}/src/files/byname_fs.c ${SOS_ROOT}/src/files/maystart.c ${SOS_ROOT}/src/files/rootalone.c
    ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC})
target_include_directories(test_byname_fs_no_lua PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_byname_fs_no_lua PRIVATE FS_MEM_ENTRIES=1024)
target_compile_options(test_byname_fs_no_lua PRIVATE -USOS_HAVE_LUA -DSOS_HAVE_LUA=0 -Wno-unused-function -Wno-unused-variable)
add_test(NAME byname_fs_no_lua COMMAND test_byname_fs_no_lua)
# src/files/samepath.c: a directory moved into itself (#492), a file onto itself, refused by mv,
# cp and SFTP rename, through the file layer over its card in memory (FS_MEM_SRC) and over ext4
# as its twin.
add_executable(test_samepath record_stub.c ${SOS_ROOT}/src/core/loopwake.c test_samepath.c
    ${SOS_ROOT}/src/ssh/sftp_fs.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_samepath PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sftp ${SOS_ROOT}/src)
add_test(NAME samepath COMMAND test_samepath)
# src/core/logfile_fat.c under the writer (logfile.c), through the file layer over its card in
# memory (FS_MEM_SRC) and over ext4 as its twin: a refused open and a full card pause the log
# files, and they resume by themselves; the 1 MB cap (#493); a reader on the layer read on and
# ended by a rotation; logger_line()'s limit.
add_executable(test_logfile_fs test_logfile_fs.c ${SOS_ROOT}/src/core/logfile.c
    ${SOS_ROOT}/src/core/logfile_fat.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/core/logger.c
    ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
target_include_directories(test_logfile_fs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
add_test(NAME logfile_fs COMMAND test_logfile_fs)

# zlib, from the firmware's sources and list (cmake/zlib.cmake), for src/files/gz.c and gzw.c.
include(${SOS_ROOT}/cmake/zlib.cmake)
add_library(zlib_host STATIC ${ZLIB_SOURCES})
target_compile_definitions(zlib_host PUBLIC ${ZLIB_DEFINITIONS})
target_include_directories(zlib_host SYSTEM PUBLIC ${ZLIB_ROOT})
target_compile_options(zlib_host PRIVATE -w -O2)    # not ours to warn about; test_gz runs it a lot

# src/files/gz.c: gunzip's and zcat's decoder, over files made by GNU gzip (tests/data/archives,
# tools/make-archive-fixtures.sh), fed in pieces of every size.
set(SOS_ARCHIVES_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data/archives)
add_executable(test_gz test_gz.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_gz PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_gz PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}")
target_compile_options(test_gz PRIVATE -O2)         # thousands of decodes, the sanitizers still on
target_link_libraries(test_gz PRIVATE zlib_host)
add_test(NAME gz COMMAND test_gz)

# The exchange with the decoder on core 1, both sides against each other (docs/design/service-places.md §2.1).
add_executable(test_unz_pair test_unz_pair.c ${SOS_ROOT}/src/files/unz_pair.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_unz_pair PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_unz_pair PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}")
target_compile_options(test_unz_pair PRIVATE -O2)
target_link_libraries(test_unz_pair PRIVATE zlib_host)
add_test(NAME unz_pair COMMAND test_unz_pair)
# And the service as gunzip has it, as built for the Plus 2 W, with a coroutine for core 1.
add_executable(test_unz_apart test_unz_apart.c ${SOS_ROOT}/src/files/unz_wrong.c ${SOS_ROOT}/src/files/unz_apart.c ${SOS_ROOT}/src/files/unz_pair.c ${SOS_ROOT}/src/files/unz.c
    ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_unz_apart PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/core1_runner/include ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_unz_apart PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}")
target_compile_options(test_unz_apart PRIVATE -USOS_BOARD_PLUS2 -DSOS_BOARD_PLUS2=1 -DSOS_BOX_TEST=1)
target_link_libraries(test_unz_apart PRIVATE zlib_host)
add_test(NAME unz_apart COMMAND test_unz_apart)
# src/files/unz.c: what stands in front of it, against gz.c itself.
add_executable(test_unz test_unz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/gz.c
    ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_unz PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_unz PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}")
target_compile_options(test_unz PRIVATE -O2)
target_link_libraries(test_unz PRIVATE zlib_host)
add_test(NAME unz COMMAND test_unz)

# src/files/gzw.c: gzip's encoder, read back by gz.c and by GNU gunzip when the host has it.
add_executable(test_gzw test_gzw.c ${SOS_ROOT}/src/files/gzw.c ${SOS_ROOT}/src/files/gz.c
    ${SOS_ROOT}/src/core/heaptag.c)
target_include_directories(test_gzw PRIVATE ${SOS_ROOT}/src)
target_compile_options(test_gzw PRIVATE -O2)        # megabytes through deflate at every level
target_link_libraries(test_gzw PRIVATE zlib_host)
add_test(NAME gzw COMMAND test_gzw)
# The same at other deflate settings (`mem limit gzip-window` / `gzip-mem`, test builds only).
add_executable(test_gzw_limits test_gzw.c ${SOS_ROOT}/src/files/gzw.c ${SOS_ROOT}/src/files/gz.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/memlimit.c)
target_include_directories(test_gzw_limits PRIVATE ${SOS_ROOT}/src)
target_compile_options(test_gzw_limits PRIVATE -O2)
target_compile_definitions(test_gzw_limits PRIVATE SOS_TEST_COMMANDS=1)
target_link_libraries(test_gzw_limits PRIVATE zlib_host)
add_test(NAME gzw_limits COMMAND test_gzw_limits settings_from_mem_limit)
# And over a PSRAM pool (core/psheap.c over a buffer, #1111 phase 2): which of zlib's blocks go there.
add_executable(test_gzw_psram test_gzw.c ${SOS_ROOT}/src/files/gzw.c ${SOS_ROOT}/src/files/gz.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/memlimit.c ${SOS_PSHEAP_SRC})
target_include_directories(test_gzw_psram PRIVATE ${SOS_ROOT}/src ${SOS_ROOT}/lib/tlsf)
target_compile_options(test_gzw_psram PRIVATE -O2)
target_compile_definitions(test_gzw_psram PRIVATE SOS_TEST_COMMANDS=1 SOS_GZW_PSRAM=1
    SOS_PSHEAP_RESET=1)
target_link_libraries(test_gzw_psram PRIVATE zlib_host)
add_test(NAME gzw_psram COMMAND test_gzw_psram only_the_decoder_window_goes_to_the_pool
    a_full_pool_sends_it_all_to_sram)

# src/files/gzip.c: gunzip, zcat and gzip as commands, over the file layer's backend in memory
# (FS_MEM_SRC), with the real files.c, gz.c, gzw.c and bigjob.c.
add_executable(test_gzip record_stub.c ${SOS_ROOT}/src/core/loopwake.c test_gzip.c ${SOS_ROOT}/src/files/gzip.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c
    ${SOS_ROOT}/src/files/gzw.c
    ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/files/path.c
    ${SOS_ROOT}/src/shell/cmdcheck.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_gzip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_gzip PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}")
target_link_libraries(test_gzip PRIVATE zlib_host)
add_test(NAME gzip COMMAND test_gzip)
# And as the Plus 2 W builds it, over a PSRAM pool (psram.md §5): inflate's window in the pool,
# the job in SRAM (per-byte state), the start's check on SRAM's part.
get_target_property(gzip_srcs test_gzip SOURCES)
add_executable(test_gzip_psram ${gzip_srcs} ${SOS_PSHEAP_SRC})
target_include_directories(test_gzip_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src
    ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_gzip_psram PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}"
    SOS_PSHEAP_RESET=1 SOS_GZIP_PSRAM=1)
set_target_properties(test_gzip_psram PROPERTIES SOS_BOARD_PLUS2 ON)
target_link_libraries(test_gzip_psram PRIVATE zlib_host)
add_test(NAME gzip_psram COMMAND test_gzip_psram)

# src/files/tar_parse.c: tar's reader and name rules, over archives made by GNU tar, bsdtar and
# python's tarfile (tests/data/archives/tar, tools/make-archive-fixtures.sh).
add_executable(test_tar_parse test_tar_parse.c ${SOS_ROOT}/src/files/tar_parse.c
    ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_tar_parse PRIVATE ${SOS_ROOT}/src)
target_compile_definitions(test_tar_parse PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}")
add_test(NAME tar_parse COMMAND test_tar_parse)

# src/files/tar_write.c: tar cf's headers, read back by tar_parse.c and by GNU tar and bsdtar
# when the host has them (tests/tar_tools.h).
add_executable(test_tar_write test_tar_write.c ${SOS_ROOT}/src/files/tar_write.c
    ${SOS_ROOT}/src/files/tar_parse.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_tar_write PRIVATE ${SOS_ROOT}/src)
add_test(NAME tar_write COMMAND test_tar_write)

# src/files/tar.c and tarread.c: tar tf, xf, cf and czf as commands, over the file layer's backend in memory
# (FS_MEM_SRC, with room for 4200 entries; names compared ignoring case), with the real
# tar_parse.c, tar_write.c, gz.c, gzw.c, files.c and bigjob.c; archives it makes are also listed
# and extracted by GNU tar and bsdtar. The real rm.c and walk.c remove what it unpacked: the
# deepest tree, and a temporary left with the longest path.
add_executable(test_tar ${SOS_ROOT}/src/core/loopwake.c test_tar.c ${SOS_ROOT}/src/files/extract.c ${SOS_ROOT}/src/files/extract_card.c ${SOS_ROOT}/src/files/tar.c ${SOS_ROOT}/src/files/tar_create.c
    ${SOS_ROOT}/src/files/tarread.c ${SOS_ROOT}/src/files/tar_parse.c
    ${SOS_ROOT}/src/files/tar_write.c ${SOS_ROOT}/src/files/gzw.c
    ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/shell/cmdcheck.c
    ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/files/rm.c ${SOS_ROOT}/src/files/walk.c
    ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_tar PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_tar PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}" FS_MEM_ENTRIES=4200)
target_link_libraries(test_tar PRIVATE zlib_host)
add_test(NAME tar COMMAND test_tar)
# The programs tar and unzip (apps/tar), each a module that tests/tar_program.c loads: today's suites of the two commands over them,
# with the calls served by the firmware's files/openfiles.c.
set(TAR_PROGRAM_SRC ${SOS_ROOT}/apps/tar/host.c ${SOS_ROOT}/apps/tar/card.c ${SOS_ROOT}/src/files/extract.c ${SOS_ROOT}/src/files/tar_parse.c
    ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/progline.c
    ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c)
set_target_properties(zlib_host PROPERTIES POSITION_INDEPENDENT_CODE ON)
function(sos_tar_program name define)
    add_library(${name}_program MODULE ${TAR_PROGRAM_SRC} ${ARGN})
    target_include_directories(${name}_program PRIVATE ${SOS_ROOT}/apps/tar ${SOS_ROOT} ${SOS_ROOT}/src)
    target_compile_definitions(${name}_program PRIVATE SOS_PROGRAM ${define})
    set_target_properties(${name}_program PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
    target_link_options(${name}_program PRIVATE -Wl,-Bsymbolic)
    set_source_files_properties(${SOS_ROOT}/apps/tar/host.c PROPERTIES COMPILE_OPTIONS -Dget_rand_64=program_rand_64)
    target_link_libraries(${name}_program PRIVATE zlib_host)
endfunction()
sos_tar_program(tar TAR ${SOS_ROOT}/src/files/tar.c ${SOS_ROOT}/src/files/tarread.c ${SOS_ROOT}/src/files/tar_create.c
    ${SOS_ROOT}/src/files/tar_write.c ${SOS_ROOT}/src/files/gzw.c)
sos_tar_program(unzip UNZIP ${SOS_ROOT}/src/files/unzip.c ${SOS_ROOT}/src/files/zip_parse.c)

# The program gzip (apps/gzip), with tar's card and shell, and the command's suite over it.
sos_tar_program(gzip GZIP ${SOS_ROOT}/src/files/gzip.c ${SOS_ROOT}/src/files/gzw.c)
target_compile_definitions(gzip_program PRIVATE GZW_LARGE_BEST)
get_target_property(gzip_srcs test_gzip SOURCES)
list(FILTER gzip_srcs EXCLUDE REGEX "stub_shell_waits")
add_executable(test_gzip_program ${gzip_srcs} tar_program.c ${SOS_ROOT}/src/files/openfiles.c stub_rm_cwd.c)
target_include_directories(test_gzip_program PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_gzip_program PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}" SOS_TAR_PROGRAM="$<TARGET_FILE:gzip_program>")
target_link_libraries(test_gzip_program PRIVATE zlib_host ${CMAKE_DL_LIBS})
set_target_properties(test_gzip_program PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(test_gzip_program gzip_program)
set(GZIP_BUILT_IN_ONLY                  # a job's steps, or the firmware's memory
    another_file_in_the_temporarys_place_is_left_as_it_is
    connections_opening_raise_the_keep
    ctrl_c_leaves_no_part
    gunzip_deletes_only_the_file_it_read
    gunzip_leaves_another_file_in_the_temporarys_place
    gunzip_many_files_keep_the_starting_directory
    gunzip_stops_when_the_card_changes_and_deletes_nothing
    gzip_ctrl_c_and_card_full_leave_no_part
    gzip_memory_protection_and_usage
    memory_and_one_at_a_time
    zlib_heap_is_taken_at_the_start)
add_test(NAME gzip_program COMMAND test_gzip_program --except ${GZIP_BUILT_IN_ONLY})
get_target_property(TAR_TEST_SRC test_tar SOURCES)
add_executable(test_tar_program ${TAR_TEST_SRC} tar_program.c ${SOS_ROOT}/src/files/openfiles.c)
target_include_directories(test_tar_program PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_tar_program PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}" FS_MEM_ENTRIES=4200 SOS_TAR_PROGRAM="$<TARGET_FILE:tar_program>")
target_link_libraries(test_tar_program PRIVATE zlib_host ${CMAKE_DL_LIBS})
set_target_properties(test_tar_program PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(test_tar_program tar_program)
# Not of a program, which has no job steps, no log, no share of the board's heap and no say after a Ctrl-C: tests that count those,
# or that put something between two steps at a fixed one. What they are for, test_tar.c's program_... tests ask at every call.
set(TAR_BUILT_IN_ONLY
    a_card_changed_and_a_stop_while_directories_are_dated_is_the_cards_change
    a_card_changed_while_directories_are_dated_is_a_stop
    c_to_the_output_past_a_skipped_path
    c_to_the_output_stopped
    cf_draws_a_progress_line_and_says_its_rate
    cf_leaves_another_file_in_the_temporarys_place
    cf_skips
    cf_stops
    cf_stops_when_the_card_changes_and_deletes_nothing
    one_log_line_at_the_end
    stops_leave_no_part
    tf_is_paced_by_the_terminal
    usage_dirs_memory_one_at_a_time
    x_and_c_change_a_protected_path_as_the_console
    x_from_a_failed_pipe_leaves_no_part
    x_from_a_pipe_usage_and_memory
    x_over_what_is_there_as_gnu_tar
    xf_a_card_change_at_any_piece_leaves_a_whole_file
    xf_a_deep_file_whose_name_is_taken_meanwhile_is_still_moved_or_removed
    xf_a_deep_files_temporary_stays_private_until_it_is_in_place
    xf_a_file_whose_cut_temporary_would_be_itself_comes_through_the_target
    xf_asks_for_a_files_directory_once
    xf_asks_the_card_three_times_for_a_directory_at_the_end
    xf_dates_directories_when_stopped
    xf_draws_a_progress_line_on_a_terminal
    xf_finds_a_directory_it_no_longer_remembers
    xf_gives_a_directory_made_on_the_way_its_entrys_mode
    xf_looks_names_up_few_times
    xf_puts_only_the_file_it_wrote_in_place_from_the_target_directory
    xf_records_the_temporary_it_makes_in_a_protected_target
    xf_remembers_at_most_the_boards_default
    xf_remembers_paths_across_blocks
    xf_says_nothing_of_a_directory_it_may_not_look_at
    xf_sets_a_files_mode_as_it_closes_it
    xf_sets_the_mode_of_a_directory_made_before_when_the_pool_is_full
    xf_skips_a_directory_whose_identity_it_cannot_read
    xf_stopped_after_an_error_keeps_the_errors_reason
    xf_stopped_at_any_piece_leaves_a_whole_file
    xf_stopped_dates_sixteen_directories_and_leaves_the_rest_as_made
    xf_stopped_finishes_only_the_directories_it_made
    xf_stopped_finishes_the_directory_under_way_only_if_it_is_the_one_it_made
    xf_stopped_says_in_the_log_only_what_it_left
    xf_stopped_with_the_pool_full_asks_the_card_no_more_than_for_sixteen
    xf_stops_when_the_card_changes_and_deletes_nothing
    xf_takes_a_directory_made_on_the_way_without_its_identity_as_one_that_was_there
    xf_takes_deep_names_a_directory_at_a_time)
set(TAR_AT_EACH_CALL program_stopped_at_each_call_leaves_whole_files program_stopped_at_each_call_leaves_the_old_archive_or_the_new
    program_changes_nothing_on_another_card program_writes_nothing_on_another_card program_leaves_what_somebody_puts_there_meanwhile)
add_test(NAME tar_program COMMAND test_tar_program --except ${TAR_BUILT_IN_ONLY} ${TAR_AT_EACH_CALL})
foreach (each ${TAR_AT_EACH_CALL})
    add_test(NAME tar_${each} COMMAND test_tar_program ${each})
endforeach()
# tar x at other `mem limit tar` counts (test builds only, #1111 phase 1c).
add_executable(test_tar_limits ${SOS_ROOT}/src/core/loopwake.c test_tar.c ${SOS_ROOT}/src/files/extract.c ${SOS_ROOT}/src/files/extract_card.c ${SOS_ROOT}/src/files/tar.c ${SOS_ROOT}/src/files/tar_create.c
    ${SOS_ROOT}/src/files/tarread.c ${SOS_ROOT}/src/files/tar_parse.c
    ${SOS_ROOT}/src/files/tar_write.c ${SOS_ROOT}/src/files/gzw.c
    ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/shell/cmdcheck.c
    ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/files/rm.c ${SOS_ROOT}/src/files/walk.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/memlimit.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_tar_limits PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_tar_limits PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}"
    SOS_TEST_COMMANDS=1 FS_MEM_ENTRIES=4200)
target_link_libraries(test_tar_limits PRIVATE zlib_host)
add_test(NAME tar_limits COMMAND test_tar_limits xf_remembers_what_mem_limit_tar_sets)
# tar's jobs over a PSRAM pool, as the Plus 2 W builds them (psram.md §7 phase 4): the jobs hold
# file handles (FS_HEAP_FILES) and go to the pool; the start's check counts SRAM's part only. A
# Plus 2 W build: tar remembers 16,384 paths (#1171), so its card holds 16,500 entries.
add_executable(test_tar_psram ${SOS_ROOT}/src/core/loopwake.c test_tar.c ${SOS_ROOT}/src/files/extract.c ${SOS_ROOT}/src/files/extract_card.c ${SOS_ROOT}/src/files/tar.c ${SOS_ROOT}/src/files/tar_create.c
    ${SOS_ROOT}/src/files/tarread.c ${SOS_ROOT}/src/files/tar_parse.c
    ${SOS_ROOT}/src/files/tar_write.c ${SOS_ROOT}/src/files/gzw.c
    ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/shell/cmdcheck.c
    ${SOS_ROOT}/src/shell/progline.c ${SOS_ROOT}/src/shell/charwidth.c
    ${SOS_ROOT}/src/files/rm.c ${SOS_ROOT}/src/files/walk.c
    ${SOS_ROOT}/src/core/heaptag.c ${SOS_PSHEAP_SRC}
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
target_include_directories(test_tar_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src
    ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(test_tar_psram PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}"
    FS_MEM_ENTRIES=16500 SOS_PSHEAP_RESET=1 SOS_TAR_PSRAM=1)
set_target_properties(test_tar_psram PROPERTIES SOS_BOARD_PLUS2 ON)
target_link_libraries(test_tar_psram PRIVATE zlib_host)
add_test(NAME tar_psram COMMAND test_tar_psram)

# src/files/unzip.c: unzip as a command, over the file layer's backend in memory, with the real
# zip_parse.c, extract.c and gz.c; archives made by python's zipfile and bsdtar
# (tests/data/archives/zip) and by the test. UNZIP_SRC is also the fuzz target's.
set(UNZIP_SRC ${SOS_ROOT}/src/files/unzip.c ${SOS_ROOT}/src/files/zip_parse.c ${SOS_ROOT}/src/files/extract.c ${SOS_ROOT}/src/files/extract_card.c
    ${SOS_ROOT}/src/files/tar_parse.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/bigjob.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c
    ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/files/path.c
    ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/shell/cmdcheck.c ${SOS_ROOT}/src/shell/progline.c
    ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
add_executable(test_unzip test_unzip.c ${UNZIP_SRC})
target_include_directories(test_unzip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_unzip PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}" FS_MEM_ENTRIES=300)
target_link_libraries(test_unzip PRIVATE zlib_host)
add_test(NAME unzip COMMAND test_unzip)
add_executable(test_unzip_program test_unzip.c ${UNZIP_SRC} tar_program.c ${SOS_ROOT}/src/files/openfiles.c ${SOS_ROOT}/src/files/rm_cwd.c stub_rm_cwd.c)
target_include_directories(test_unzip_program PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
target_compile_definitions(test_unzip_program PRIVATE ARCHIVES_DIR="${SOS_ARCHIVES_DIR}" FS_MEM_ENTRIES=300 SOS_TAR_PROGRAM="$<TARGET_FILE:unzip_program>")
target_link_libraries(test_unzip_program PRIVATE zlib_host ${CMAKE_DL_LIBS})
set_target_properties(test_unzip_program PROPERTIES ENABLE_EXPORTS ON)
add_dependencies(test_unzip_program unzip_program)
set(UNZIP_BUILT_IN_ONLY                 # as TAR_BUILT_IN_ONLY
    a_card_changed_while_directories_are_dated_is_a_stop
    a_files_mode_comes_with_its_close
    a_stop_or_a_failure_while_replacing
    deep_names_a_directory_at_a_time
    finishes_only_the_directory_it_made
    stopped_and_short_of_room
    stopped_dates_sixteen_directories_and_leaves_the_rest_as_made
    takes_an_entry_for_a_directory_made_on_the_way_only_with_its_identity)
add_test(NAME unzip_program COMMAND test_unzip_program --except ${UNZIP_BUILT_IN_ONLY})

# src/man/man_topic.c: manual page topics, and the topic a file in /sys/man holds (Tab after `man`).
add_executable(test_man_topic test_man_topic.c ${SOS_ROOT}/src/man/man_topic.c)
target_include_directories(test_man_topic PRIVATE ${SOS_ROOT}/src)
add_test(NAME man_topic COMMAND test_man_topic)

# man/: the pages are well formed and docs/commands.md is what tools/man-bundle.sh builds from them.
add_test(NAME man-bundle COMMAND bash ${SOS_ROOT}/tools/man-bundle.sh --check)

# tz/: tz/zones.bundle names the release in tz/VERSION and every line fits, and tz/zones.bundle.gz
# inflates to it (tools/tz-bundle.sh).
add_test(NAME tz-bundle COMMAND bash ${SOS_ROOT}/tools/tz-bundle.sh --check)

# Fuzz targets (tests/fuzz/): parsers of what the network, the card, the flash and terminals
# send. Each runs here over its corpus (tests/fuzz/corpus/<name>/: seeds, and any input that
# once crashed it) with the sanitizers of this build. With clang and -DSOS_FUZZ=ON each is
# also built as a libFuzzer program, fuzz_<name> (`just fuzz <name>`). Seeds that the build makes are
# in <build>/seeds/<name>: name them in SOS_FUZZ_MADE_SEEDS before sos_fuzz().
option(SOS_FUZZ "Build the libFuzzer targets (needs clang)" OFF)
if (SOS_FUZZ AND NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "SOS_FUZZ needs clang: CC=clang cmake -S tests -B build-fuzz -DSOS_FUZZ=ON")
endif()
function(sos_fuzz name)
    set(srcs ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/fuzz_${name}.c ${ARGN})
    add_executable(replay_${name} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/replay.c ${srcs})
    target_include_directories(replay_${name} PRIVATE ${SOS_ROOT}/src)
    set(corpus ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/${name})
    if (name IN_LIST SOS_FUZZ_MADE_SEEDS)
        if (NOT IS_DIRECTORY ${corpus})
            set(corpus)
        endif()
        list(APPEND corpus ${CMAKE_CURRENT_BINARY_DIR}/seeds/${name})
        add_dependencies(replay_${name} ${name}_seed_files)
    endif()
    add_test(NAME fuzz_${name} COMMAND replay_${name} ${corpus})
    if (SOS_FUZZ)
        add_executable(fuzz_${name} ${srcs})
        target_include_directories(fuzz_${name} PRIVATE ${SOS_ROOT}/src)
        target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
        target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
        if (name IN_LIST SOS_FUZZ_MADE_SEEDS)
            add_dependencies(fuzz_${name} ${name}_seed_files)
        endif()
    endif()
endfunction()
# More for a target's two programs: sos_fuzz_use(<name> [INCLUDE <dirs>...] [LINK <libs>...]).
function(sos_fuzz_use name)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "INCLUDE;LINK")
    set(targets replay_${name})
    if (SOS_FUZZ)
        list(APPEND targets fuzz_${name})
    endif()
    foreach (t IN LISTS targets)
        if (arg_INCLUDE)
            target_include_directories(${t} BEFORE PRIVATE ${arg_INCLUDE})
        endif()
        if (arg_LINK)
            target_link_libraries(${t} PRIVATE ${arg_LINK})
        endif()
    endforeach()
endfunction()
sos_fuzz(http ${SOS_ROOT}/src/net/http_msg.c ${SOS_ROOT}/src/files/path.c)
if (TARGET wolfcrypt_sp_host)
    sos_fuzz(keyadd ${SOS_ROOT}/src/core/keyadd.c ${SOS_ROOT}/src/core/k256.c ${SOS_ROOT}/src/core/bootkey.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/core/heaptag.c)
    sos_fuzz_use(keyadd LINK wolfcrypt_sp_host)
endif()
sos_fuzz(keyfile ${SOS_ROOT}/src/core/keyfile.c)    # a signing key's PEM file
sos_fuzz(fw ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
sos_fuzz(fw_pass ${SOS_ROOT}/src/net/fw_pass.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
sos_fuzz(route ${SOS_ROOT}/src/net/route.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
sos_fuzz(http_req ${SOS_ROOT}/src/httpd/http_req.c ${SOS_ROOT}/src/httpd/httpd_path.c)
sos_fuzz(httpd_path ${SOS_ROOT}/src/httpd/httpd_path.c)
# A target fuzzed by hand only (`just fuzz <name>`): the nightly run (fuzz.yml) takes the names from
# the sos_fuzz() lines. Its corpus is replayed here like the others'.
function(sos_fuzz_by_hand)
    sos_fuzz(${ARGV})
endfunction()
sos_fuzz_by_hand(httpd_conf ${SOS_ROOT}/src/httpd/httpd_conf.c)   # root's own file, not a stranger's
sos_fuzz_by_hand(httpd_page ${SOS_ROOT}/src/httpd/httpd_page.c ${SOS_ROOT}/src/httpd/httpd_path.c)
sos_fuzz(nts_ke ${SOS_ROOT}/src/time/nts_ke.c)
sos_fuzz(nts_ntp ${SOS_ROOT}/src/time/nts_ntp.c)
sos_fuzz(certbundle ${SOS_ROOT}/src/tls/certbundle.c ${SOS_ROOT}/src/core/heaptag.c
    ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
set(SETTAB_SRC ${SOS_ROOT}/src/core/settab.c ${SOS_ROOT}/src/core/setrecords.c
    ${SOS_ROOT}/src/core/setrec.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/net/net_settings.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
sos_fuzz(settab ${SETTAB_SRC})
# The tables of the settings (docs/design/settings-store.md §6).
add_executable(test_settab test_settab.c ${SETTAB_SRC})
target_include_directories(test_settab PRIVATE ${SOS_ROOT}/src)
add_test(NAME settab COMMAND test_settab)
sos_fuzz(setrec ${SOS_ROOT}/src/core/setrec.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
sos_fuzz(ping ${SOS_ROOT}/src/net/ping_msg.c)
sos_fuzz(dns_msg ${SOS_ROOT}/src/net/dns_msg.c)
sos_fuzz(dnsd ${SOS_ROOT}/src/net/dnsd.c ${SOS_ROOT}/src/net/dhcpd.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
sos_fuzz(dhcpd ${SOS_ROOT}/src/net/dhcpd.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
# src/pkg: packages' PKG files, plans and signatures (docs/design/packages.md).
if (TARGET wolfcrypt_host)
    set(PKG_SRC ${SOS_ROOT}/src/pkg/pkgfile.c ${SOS_ROOT}/src/pkg/pkgplan.c ${SOS_ROOT}/src/pkg/sshsig.c
        ${SOS_ROOT}/src/pkg/pkgrecipe.c ${SOS_ROOT}/src/pkg/opensshkey.c ${SOS_ROOT}/src/pkg/bcryptkdf.c
        ${SOS_ROOT}/src/shell/glob.c
        ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c
        ${SOS_ROOT}/src/man/man_topic.c
        ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
    # Slow by design, and the sanitizers make it ten times slower.
    set_source_files_properties(${SOS_ROOT}/src/pkg/bcryptkdf.c PROPERTIES COMPILE_OPTIONS -O2)
    add_executable(test_pkg test_pkg.c ${PKG_SRC})
    target_include_directories(test_pkg PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_pkg PRIVATE wolfcrypt_host)
    add_test(NAME pkg COMMAND test_pkg)
    sos_fuzz(pkg ${PKG_SRC})
    # The command itself, over the file layer's backend in memory and over ext4 as its twin, with a scripted
    # HTTP client: archives made and signed by the test.
    add_executable(test_pkg_cmd test_pkg_cmd.c ${SOS_ROOT}/src/shell/termtext.c ${PKG_SRC} ${SOS_ROOT}/src/pkg/pkgcmd.c
        ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c
        ${SOS_ROOT}/src/pkg/pkgpack.c ${SOS_ROOT}/src/pkg/pkgsign.c ${SOS_ROOT}/src/files/tar_write.c ${SOS_ROOT}/src/files/gzw.c
        ${SOS_ROOT}/src/pkg/pkgarea.c ${SOS_ROOT}/src/pkg/pkgkeys.c ${SOS_ROOT}/src/files/tarread.c
        ${SOS_ROOT}/src/files/tar_parse.c ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/unz.c ${SOS_ROOT}/src/files/bigjob.c
        ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/files/stage.c ${SOS_ROOT}/src/files/files.c
        ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/files/path.c
        ${SOS_ROOT}/src/shell/cmdcheck.c ${SOS_ROOT}/src/core/loopwake.c
        ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/time/timeconv.c ${FS_MEM_SRC}
        stub_shell_waits.c stub_rm_cwd.c ${SOS_ROOT}/src/shell/options.c)
    target_include_directories(test_pkg_cmd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
    target_compile_definitions(test_pkg_cmd PRIVATE NATIVE_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/native" FS_MEM_ENTRIES=400 OPENSSHKEY_ROUNDS=1)
    target_link_libraries(test_pkg_cmd PRIVATE zlib_host wolfcrypt_host)
    set(PKG_ERRORS io_errors=an_update_with_an_io_error no_memory=an_update_short_of_memory
        no_room=an_update_with_no_room removal_errors=a_removal_with_an_error
        signing=signed_here,not_signed_and_why,a_key_stopped_anywhere,a_key_with_an_error,signing_stopped_anywhere)
    sos_split_test(pkg_cmd test_pkg_cmd ${PKG_ERRORS})
    # The apps' own packages: made by apps/pack.py, signed by ssh-keygen, installed by the command.
    add_test(NAME pkg_packed COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/pkg-packed.sh $<TARGET_FILE:test_pkg_cmd>)
    set_tests_properties(pkg_packed PROPERTIES SKIP_RETURN_CODE 77)
    sos_fuzz_use(pkg LINK wolfcrypt_host)
endif()
if (TARGET wolfcrypt_host)                          # what anyone can send to the tunnel's port
    sos_fuzz(wg ${SOS_ROOT}/src/net/wg_proto.c)
    sos_fuzz_use(wg LINK wolfcrypt_host)
endif()
sos_fuzz(bootkey ${SOS_ROOT}/src/core/bootkey.c)    # an image's metadata blocks (F205, #547)
# `update install`'s images. The seeds are made here: no file that looks like an image may be in a
# release's source archive (tools/release/no-image-check.py).
add_executable(updimg_seeds fuzz/updimg_seeds.c ${SOS_ROOT}/src/core/updimg.c)
target_include_directories(updimg_seeds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
set(updimg_made ${CMAKE_CURRENT_BINARY_DIR}/seeds/updimg)
add_custom_command(OUTPUT ${updimg_made}/seed-signed ${updimg_made}/seed-signed-one-load
        ${updimg_made}/seed-unsigned
    COMMAND ${CMAKE_COMMAND} -E make_directory ${updimg_made}
    COMMAND updimg_seeds ${updimg_made}
    DEPENDS updimg_seeds VERBATIM)
add_custom_target(updimg_seed_files DEPENDS ${updimg_made}/seed-signed)
list(APPEND SOS_FUZZ_MADE_SEEDS updimg)
sos_fuzz(updimg ${SOS_ROOT}/src/core/updimg.c ${SOS_ROOT}/src/core/bootkey.c)
sos_fuzz(terminal ${SOS_ROOT}/src/shell/keys.c ${SOS_ROOT}/src/shell/termtext.c)
if (TARGET lua_host)                                # sos.json.decode: what HTTPS servers send
    sos_fuzz(json ${SOS_ROOT}/src/lua/lua_json.c)
    target_link_libraries(replay_json PRIVATE lua_host)
    if (SOS_FUZZ)
        target_link_libraries(fuzz_json PRIVATE lua_host)
    endif()
    sos_fuzz(lua_la ${SOS_ROOT}/src/lua/lua_la.c)       # sos.la: every call a script can make
    sos_fuzz_use(lua_la LINK lua_host)
    if (TARGET wolfcrypt_host)
        # Core 0's side of a script, against a core 1 that writes anything (tests/lua_service).
        set(LUA_SERVICE_SRC ${SOS_ROOT}/src/script/script_host.c ${SOS_ROOT}/src/script/script_run.c ${SOS_ROOT}/src/script/script_held.c ${SOS_ROOT}/src/files/untrusted.c
            ${SOS_ROOT}/src/script/script_files.c ${SOS_ROOT}/src/files/openfiles.c
            ${SOS_ROOT}/src/script/script_hash.c ${SOS_ROOT}/src/script/script_http_ask.c ${SOS_ROOT}/src/lua/lua_mem.c ${SOS_ROOT}/src/script/script_mem.c
            ${SOS_ROOT}/src/lua/lua_lang.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/script/script_rights.c
            
            ${SOS_ROOT}/src/script/script_screen_view.c ${SOS_ROOT}/src/edit/taskscreen.c ${SOS_ROOT}/src/edit/screen.c ${SOS_ROOT}/src/core/core1_mem.c
            ${SOS_ROOT}/src/core/heaptag.c ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/files/path.c
            ${SOS_ROOT}/src/files/samepath.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/rights.c
            ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/charwidth.c ${SOS_ROOT}/lib/tlsf/tlsf.c
            ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/fake_core1.c
            ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/service_stubs.c
            ${CMAKE_CURRENT_SOURCE_DIR}/stub_sdcard_gen.c ${FS_MEM_SRC})
        sos_fuzz(lua_bridge ${LUA_SERVICE_SRC})
        sos_fuzz_use(lua_bridge INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/include
            ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/lib/tlsf LINK lua_host wolfcrypt_host)
        # When a request is let go of, over the same service.
        add_executable(test_script_requests test_script_requests.c ${LUA_SERVICE_SRC} ${SOS_ROOT}/src/core/psheap.c)
        target_include_directories(test_script_requests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/include
            ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/lib/tlsf ${SOS_ROOT}/src)
        target_link_libraries(test_script_requests PRIVATE lua_host wolfcrypt_host)
        add_test(NAME script_requests COMMAND test_script_requests)
        # The same with the mailbox in statics, as on the Pico 2 W.
        add_executable(test_script_requests_statics test_script_requests.c ${LUA_SERVICE_SRC} ${SOS_ROOT}/src/core/psheap.c)
        target_include_directories(test_script_requests_statics PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/include
            ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/lib/tlsf ${SOS_ROOT}/src)
        target_compile_definitions(test_script_requests_statics PRIVATE SCRIPT_IN_PIECE=0)
        target_link_libraries(test_script_requests_statics PRIVATE lua_host wolfcrypt_host)
        add_test(NAME script_requests_statics COMMAND test_script_requests_statics)
        # The boot after `sd adopt`, with the real adopt (owners.c) and gates (stage.c).
        add_executable(test_boot_adopted test_boot_adopted.c ${LUA_SERVICE_SRC} ${SOS_ROOT}/src/core/psheap.c
            ${SOS_ROOT}/src/files/owners.c ${SOS_ROOT}/src/files/stage.c)
        target_include_directories(test_boot_adopted PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lua_service/include
            ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/lib/tlsf ${SOS_ROOT}/src)
        target_link_libraries(test_boot_adopted PRIVATE lua_host wolfcrypt_host)
        add_test(NAME boot_adopted COMMAND test_boot_adopted)
        foreach (t replay_lua_bridge fuzz_lua_bridge test_script_requests test_script_requests_statics test_boot_adopted)
            if (TARGET ${t})
                target_compile_definitions(${t} PRIVATE LUA_ARENA=1 SOS_HAVE_LUA=1 SOS_HAVE_FILES=1 SOS_UPDATE_INSTALL=1 SOS_PSHEAP_RESET=1)
            endif()
        endforeach()
    endif()
endif()
if (TARGET micropython_host)                        # any script: compiler, interpreter, modules
    sos_fuzz(python)
    sos_fuzz_use(python LINK micropython_host m Threads::Threads)
    foreach(t replay_python fuzz_python)
        if (TARGET ${t})
            sos_add_python_sos(${t} micropython_host ${PY_NONE})
        endif()
    endforeach()
endif()
sos_fuzz(irc_msg ${SOS_ROOT}/apps/irc/irc_msg.c ${SOS_ROOT}/src/shell/termtext.c)
sos_fuzz(irc_conf ${SOS_ROOT}/apps/irc/irc_conf.c ${SOS_ROOT}/apps/irc/irc_msg.c ${SOS_ROOT}/src/shell/termtext.c)
sos_fuzz(irc_session ${SOS_ROOT}/apps/irc/irc_session.c ${SOS_ROOT}/apps/irc/irc_msg.c ${SOS_ROOT}/src/shell/termtext.c)
sos_fuzz(irc_client ${IRC_VIEW_SRC} ${IRC_CLIENT_SRC})
foreach(t replay_irc_client fuzz_irc_client)
    if (TARGET ${t})
        target_compile_definitions(${t} PRIVATE LINEEDIT_MAX=1024)
    endif()
endforeach()
sos_fuzz_use(irc_msg INCLUDE ${SOS_ROOT}/apps/irc)
sos_fuzz_use(irc_conf INCLUDE ${SOS_ROOT}/apps/irc)
sos_fuzz_use(irc_session INCLUDE ${SOS_ROOT}/apps/irc)
sos_fuzz_use(irc_client INCLUDE ${SOS_ROOT}/apps/irc ${SOS_ROOT}/sdk/view)
sos_fuzz(words ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/glob.c)
sos_fuzz(globexp ${SOS_ROOT}/src/shell/globexp.c ${SOS_ROOT}/src/shell/fileform.c ${SOS_ROOT}/src/shell/glob.c
    ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/shell/options.c fuzz/heap_fail.c)
sos_fuzz(complete ${SOS_ROOT}/src/shell/complete.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/shell/words.c
    ${SOS_ROOT}/src/shell/byname.c ${SOS_ROOT}/src/script/script_opts.c ${SOS_ROOT}/src/files/path.c)
# Whole sessions in the shell of test_shell_line.c, with its sources but for the heap's.
get_target_property(SHELL_LINE_SRC test_shell_line SOURCES)
list(REMOVE_ITEM SHELL_LINE_SRC test_shell_line.c ${SOS_ROOT}/src/core/heaptag.c)
sos_fuzz(shell ${SHELL_LINE_SRC} fuzz/heap_fail.c)
sos_fuzz_use(shell INCLUDE ${CMAKE_CURRENT_SOURCE_DIR} LINK -Wl,--wrap=heap_zalloc_in)
sos_fuzz(mail_folder ${SOS_ROOT}/apps/mail/proto/folder.c ${SOS_ROOT}/apps/mail/proto/mutf7.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/files/path.c)
# mail_folder_pick(): Trash and move targets from a packed LIST (#374 2d).
sos_fuzz(mail_pick ${SOS_ROOT}/apps/mail/proto/folder.c ${SOS_ROOT}/apps/mail/proto/mutf7.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/src/files/path.c)
sos_fuzz(mail_folderlist ${SOS_ROOT}/apps/mail/proto/folderlist.c ${SOS_ROOT}/apps/mail/proto/folder.c
    ${SOS_ROOT}/apps/mail/proto/mutf7.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/files/path.c)
# The mail program's: its state and requests, and its sync against the same server, over files of the PC's (tmpfs).
sos_fuzz(mail_app_state ${SOS_ROOT}/apps/mail/store.c ${SOS_ROOT}/apps/mail/proto/maildir.c)
sos_fuzz_use(mail_app_state INCLUDE ${SOS_ROOT}/apps/mail)
sos_fuzz(mail_app_sync ${CMAKE_CURRENT_SOURCE_DIR}/mail_fake_server.c ${SOS_ROOT}/apps/mail/store.c ${SOS_ROOT}/apps/mail/sync.c
    ${SOS_ROOT}/apps/mail/index.c ${MAIL_SUMMARY_SOURCES} ${SOS_ROOT}/apps/mail/proto/maildir.c ${SOS_ROOT}/apps/mail/proto/session.c
    ${SOS_ROOT}/apps/mail/proto/mime_enc.c ${SOS_ROOT}/apps/mail/proto/imap_parse.c ${SOS_ROOT}/apps/mail/proto/imap_cmd.c)
sos_fuzz_use(mail_app_sync INCLUDE ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/apps/mail)
sos_fuzz(mime_enc ${SOS_ROOT}/apps/mail/proto/mime_enc.c)
# 4b's encoders read back by 3a's decoders: encode then decode is the input.
sos_fuzz(mime_roundtrip ${SOS_ROOT}/apps/mail/proto/mime_enc.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c
    ${SOS_ROOT}/src/files/path.c)
sos_fuzz(mail_draft ${SOS_ROOT}/apps/mail/proto/draft.c ${SOS_ROOT}/apps/mail/proto/message.c
    ${SOS_ROOT}/apps/mail/proto/mime_enc.c ${SOS_ROOT}/src/time/timeconv.c)
sos_fuzz(mail_reply ${MAIL_REPLY_SOURCES})
sos_fuzz(smtp_reply ${SOS_ROOT}/apps/mail/proto/smtp_reply.c)
sos_fuzz(starttls ${SOS_ROOT}/apps/mail/proto/starttls.c ${SOS_ROOT}/apps/mail/proto/smtp_reply.c)
sos_fuzz(smtp_session ${SOS_ROOT}/apps/mail/proto/smtp.c ${SOS_ROOT}/apps/mail/proto/smtp_reply.c
    ${SOS_ROOT}/apps/mail/proto/mime_enc.c)
sos_fuzz(mail_header ${SOS_ROOT}/apps/mail/proto/header.c ${SOS_ROOT}/src/time/timeconv.c)
sos_fuzz(mail_summary ${MAIL_SUMMARY_SOURCES})
sos_fuzz(mail_index ${MAIL_SUMMARY_SOURCES})
sos_fuzz(mime_qp ${SOS_ROOT}/apps/mail/proto/mime_qp.c)
sos_fuzz(mime_b64 ${SOS_ROOT}/apps/mail/proto/mime_b64.c)
sos_fuzz(mime_cs ${SOS_ROOT}/apps/mail/proto/mime_cs.c)
sos_fuzz(mime_html ${SOS_ROOT}/apps/mail/proto/mime_html.c)
sos_fuzz(mime_hdr ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c
    ${SOS_ROOT}/src/files/path.c)
sos_fuzz(mime_parse ${SOS_ROOT}/apps/mail/proto/mime_parse.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c
    ${SOS_ROOT}/apps/mail/proto/mime_cs.c ${SOS_ROOT}/src/files/path.c)
# Whole messages through the walker and every part's decoder chain, whole vs in pieces (3a).
sos_fuzz(mime_message ${SOS_ROOT}/apps/mail/proto/mime_parse.c ${SOS_ROOT}/apps/mail/proto/mime_hdr.c ${SOS_ROOT}/src/shell/termtext.c
    ${SOS_ROOT}/apps/mail/proto/mime_qp.c ${SOS_ROOT}/apps/mail/proto/mime_b64.c ${SOS_ROOT}/apps/mail/proto/mime_cs.c
    ${SOS_ROOT}/apps/mail/proto/mime_html.c ${SOS_ROOT}/src/files/path.c)
sos_fuzz(mail_session ${SOS_ROOT}/apps/mail/proto/session.c ${SOS_ROOT}/apps/mail/proto/mime_enc.c ${SOS_ROOT}/apps/mail/proto/imap_parse.c
    ${SOS_ROOT}/apps/mail/proto/imap_cmd.c)
sos_fuzz(imap ${SOS_ROOT}/apps/mail/proto/imap_parse.c ${SOS_ROOT}/apps/mail/proto/imap_cmd.c
    ${SOS_ROOT}/apps/mail/proto/mutf7.c ${SOS_ROOT}/src/shell/termtext.c)
sos_fuzz(lineedit ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/charwidth.c)
sos_fuzz(lineedit_render ${SOS_ROOT}/src/shell/lineedit.c ${SOS_ROOT}/src/shell/charwidth.c)
sos_fuzz(tzrule ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c)
sos_fuzz(tzbundle ${SOS_ROOT}/src/time/tzbundle.c ${SOS_ROOT}/src/time/tzrule.c
    ${SOS_ROOT}/src/time/timeconv.c)
sos_fuzz(sums ${SOS_ROOT}/src/files/sums_parse.c)
sos_fuzz(gz ${SOS_ROOT}/src/files/gz.c ${SOS_ROOT}/src/files/gzw.c    # gunzip's input; gzip's
    ${SOS_ROOT}/src/core/heaptag.c)                                     # round trip
target_link_libraries(replay_gz PRIVATE zlib_host)
if (SOS_FUZZ)
    target_link_libraries(fuzz_gz PRIVATE zlib_host)
endif()
sos_fuzz(tar ${SOS_ROOT}/src/files/tar_parse.c ${SOS_ROOT}/src/files/tar_write.c  # tar's input
    ${SOS_ROOT}/src/files/path.c)
sos_fuzz(unzip ${UNZIP_SRC})                                     # the whole command
sos_fuzz_use(unzip INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}
    LINK zlib_host)
# SSH and SFTP (#296). sftp_fs: what a logged-in client asks of the card, over the layer's
# backend in memory as test_sftp_fs (FS_MEM_SRC), behind the target's own checks.
sos_fuzz(sftp_fs ${CMAKE_CURRENT_SOURCE_DIR}/record_stub.c ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/ssh/sftp_fs.c ${SOS_ROOT}/src/time/timeconv.c ${SOS_ROOT}/src/files/files.c ${SOS_ROOT}/src/files/walk.c ${SOS_ROOT}/src/shell/record.c ${SOS_ROOT}/src/files/rm_cwd.c ${SOS_ROOT}/src/files/samepath.c
    ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/shell/words.c ${SOS_ROOT}/src/core/heaptag.c
    ${FS_MEM_SRC} ${SOS_ROOT}/src/shell/options.c)
sos_fuzz_use(sftp_fs INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sftp)
# A native program's requests as a hostile program would make them (src/files/openfiles.c).
sos_fuzz(openfiles ${SOS_ROOT}/src/files/openfiles.c ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC})
sos_fuzz_use(openfiles INCLUDE ${CMAKE_CURRENT_SOURCE_DIR})

# A native program's file, and with shared libraries.
sos_fuzz(parts)                                                  # what programs share, step by step
sos_fuzz(native_elf ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c)
sos_fuzz(native_lib ${SOS_ROOT}/src/native/load.c ${SOS_ROOT}/src/native/load_elf.c ${SOS_ROOT}/src/native/load_fix.c ${SOS_ROOT}/src/native/link_fix.c)
# The shell's paths: path_resolve() and path_is_protected() against how the card reads the
# result (ext4, tests/fuzz/ext4_model.h).
sos_fuzz(path ${SOS_ROOT}/src/files/path.c)
sos_fuzz(psheap ${SOS_ROOT}/src/core/heaptag.c ${SOS_PSHEAP_SRC})    # the PSRAM pool (TLSF)
sos_fuzz_use(psheap INCLUDE ${SOS_ROOT}/lib/tlsf)
target_compile_definitions(replay_psheap PRIVATE SOS_PSHEAP_RESET=1)
if (SOS_FUZZ)
    target_compile_definitions(fuzz_psheap PRIVATE SOS_PSHEAP_RESET=1)
endif()
if (TARGET wolfcrypt_host)
    # sshd.c, included, behind stand-ins for pico-sshd's functions, lwIP and wolfSSH's
    # header (tests/stubs/sshd), with the real pico-sshd.h.
    sos_fuzz(sshd_auth ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/ssh/detach.c ${SOS_ROOT}/src/ssh/ssh_login.c
        ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c)
    sos_fuzz_use(sshd_auth INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sshd
        ${SOS_ROOT}/src/ssh/pico-sshd/include LINK wolfcrypt_host)
    # `key del` ends that key's live sessions (#497): sshd.c behind sshd_auth's stand-ins.
    add_executable(test_sshd_keydel test_sshd_keydel.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/ssh/detach.c
        ${SOS_ROOT}/src/ssh/ssh_login.c
        ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c)
    target_include_directories(test_sshd_keydel BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sshd
        ${SOS_ROOT}/src/ssh/pico-sshd/include ${CMAKE_CURRENT_SOURCE_DIR}/fuzz
        ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
    target_link_libraries(test_sshd_keydel PRIVATE wolfcrypt_host)
    add_test(NAME sshd_keydel COMMAND test_sshd_keydel)
    # The Plus 2 W's six sessions: places for shells and for SFTP (ssh/ssh_limits.h).
    add_executable(test_sshd_places test_sshd_places.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/config.c
        ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/ssh/detach.c ${SOS_ROOT}/src/ssh/ssh_login.c
        ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c)
    target_include_directories(test_sshd_places BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sshd
        ${SOS_ROOT}/src/ssh/pico-sshd/include ${CMAKE_CURRENT_SOURCE_DIR}/fuzz
        ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
    target_link_libraries(test_sshd_places PRIVATE wolfcrypt_host)
    set_target_properties(test_sshd_places PROPERTIES SOS_BOARD_PLUS2 ON)
    add_test(NAME sshd_places COMMAND test_sshd_places)
    # Who may attach to, list and see the command of a detached shell or another session: the
    # same user with the same key (docs/design/users.md §5.4), over the same stand-ins.
    add_executable(test_sshd_attach test_sshd_attach.c ${SOS_ROOT}/src/shell/termtext.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c ${SOS_ROOT}/src/ssh/detach.c
        ${SOS_ROOT}/src/ssh/ssh_login.c
        ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c)
    target_include_directories(test_sshd_attach BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/sshd
        ${SOS_ROOT}/src/ssh/pico-sshd/include ${CMAKE_CURRENT_SOURCE_DIR}/fuzz
        ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
    target_link_libraries(test_sshd_attach PRIVATE wolfcrypt_host)
    add_test(NAME sshd_attach COMMAND test_sshd_attach)
endif()

# The SFTP client's protocol, against OpenSSH's sftp-server where there is one.
add_executable(test_sftpc test_sftpc.c ${SOS_ROOT}/src/ssh/sftpc.c ${SOS_ROOT}/src/shell/termtext.c)
target_include_directories(test_sftpc PRIVATE ${SOS_ROOT}/src)
add_test(NAME sftpc COMMAND test_sftpc)
sos_fuzz(sftpc ${SOS_ROOT}/src/ssh/sftpc.c ${SOS_ROOT}/src/shell/termtext.c)

# pico-sshd's real server.c, with real wolfSSH, over a fake lwIP (tests/fuzz/fake_lwip.c) and a
# card in memory with a protected-path oracle (tests/fuzz/memcard.c), set up as sshd.c sets it
# up: tests/fuzz/sshd_harness.c (docs/design/sshd-server-fuzz.md). Three targets drive it:
# sshd_tcp, scripts of TCP events on several connections; ssh, what one client sends from the
# version line on (seeds: OpenSSH sessions, tests/fuzz/record-ssh.sh); sftp, what a logged-in
# client sends in the clear (seeds from tests/fuzz/seeds.py). wolfSSH_new() is wrapped for the
# start states, malloc and friends for the no-heap-in-callbacks check; server.c's 32-bit
# warnings (format, range, 64-to-32) mean nothing on the host.
if (TARGET wolfssh_host)
    set(SSHD_HARNESS_SRC ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/sshd_harness.c
        ${SOS_ROOT}/src/ssh/pico-sshd/server.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c
        ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/fake_lwip.c ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/memcard.c
        ${WOLFSSH_HOST_SFTP_SRC})
    set(SSHD_HARNESS_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/lwip_fake
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src/ssh/pico-sshd/include
        ${CMAKE_CURRENT_SOURCE_DIR}/wolfssh_host)
    # The client's side: what a server sends it, and its files.
    sos_fuzz(sshc ${SOS_ROOT}/src/ssh/sshc_known.c ${SOS_ROOT}/src/ssh/sshc_key.c
        ${SSHC_CORE_SRC} ${SOS_ROOT}/src/core/heaptag.c)
    sos_fuzz_use(sshc INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${CMAKE_CURRENT_SOURCE_DIR}
        LINK wolfssh_host)
    sos_fuzz(sshc_known ${SSHC_KEY_SRC})
    sos_fuzz_use(sshc_known LINK wolfssl_host)
    sos_fuzz(sshc_term ${SOS_ROOT}/src/ssh/sshc_term.c ${SOS_ROOT}/src/shell/termtext.c)
    # Its recorded sessions still replay past their logins.
    add_executable(sshc_seed_check fuzz/fuzz_sshc.c ${SOS_ROOT}/src/ssh/sshc_known.c
        ${SOS_ROOT}/src/ssh/sshc_key.c ${SSHC_CORE_SRC} ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(sshc_seed_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
    target_compile_definitions(sshc_seed_check PRIVATE SSHC_SEED_CHECK)
    target_link_libraries(sshc_seed_check PRIVATE wolfssh_host)
    add_test(NAME sshc_seeds COMMAND sshc_seed_check ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/sshc)
    set(sshd_harness_targets)
    sos_fuzz(sshd_tcp ${SSHD_HARNESS_SRC})
    sos_fuzz(ssh ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/ssh_server.c ${SSHD_HARNESS_SRC})
    sos_fuzz(sftp ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/ssh_server.c ${SSHD_HARNESS_SRC})
    foreach (t sshd_tcp ssh sftp)
        sos_fuzz_use(${t} INCLUDE ${SSHD_HARNESS_INCLUDE} LINK wolfssh_host)
        list(APPEND sshd_harness_targets replay_${t})
        if (SOS_FUZZ)
            list(APPEND sshd_harness_targets fuzz_${t})
        endif()
    endforeach()
    # The ssh and sftp seeds still get as far as their names say (tests/fuzz/ssh_replay_check.c).
    add_executable(ssh_replay_check fuzz/ssh_replay_check.c fuzz/ssh_server.c ${SSHD_HARNESS_SRC})
    add_test(NAME ssh_seeds COMMAND ssh_replay_check ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/ssh)
    add_test(NAME sftp_seeds COMMAND ssh_replay_check --logged-in
        ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/sftp)
    # The recorder of OpenSSH sessions (tests/fuzz/record-sshd.sh: scripts for sshd_tcp;
    # record-ssh.sh: --raw, the client's bytes for ssh), and the check that sshd_tcp's recorded
    # seeds (seed-rec-*) still get as far as their names say.
    add_executable(sshd_tcp_record fuzz/fuzz_sshd_tcp.c fuzz/listdir.c ${SSHD_HARNESS_SRC})
    target_compile_definitions(sshd_tcp_record PRIVATE SSHD_TCP_RECORD)
    add_test(NAME sshd_tcp_seeds COMMAND sshd_tcp_record --check
        ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/sshd_tcp)
    # The server taken down with a refused connection pending, then FIN, reset or poll (#485);
    # a refused client that doesn't hang up is reset, one that does is closed (#1123).
    # Also segment sizes, and how a connection that never logged in ends.
    add_executable(test_sshd_lifecycle test_sshd_lifecycle.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sshd_lifecycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(test_sshd_lifecycle PRIVATE
        SSH_SEEDS="${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/ssh")
    add_test(NAME sshd_lifecycle COMMAND test_sshd_lifecycle)
    # SETSTAT and FSETSTAT through the patched wolfsftp.c's dispatch, answered OK (#676).
    add_executable(test_sftp_setstat_wolfssh test_sftp_setstat_wolfssh.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sftp_setstat_wolfssh PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sftp_setstat_wolfssh COMMAND test_sftp_setstat_wolfssh)
    # And as the Plus 2 W has it (psram.md §3.3): an SFTP session's large buffers in a PSRAM pool.
    # internal.c is built again here, for its part of them (the grown channel window).
    add_executable(test_sftp_wolfssh_psram test_sftp_setstat_wolfssh.c ${SSHD_HARNESS_SRC}
        ${SOS_WOLFSSH_INTERNAL_C} ${SOS_ROOT}/src/core/cryptoheap.c ${SOS_PSHEAP_SRC})
    target_include_directories(test_sftp_wolfssh_psram PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${SOS_ROOT}/lib/tlsf)
    target_compile_definitions(test_sftp_wolfssh_psram PRIVATE SOS_PSHEAP_RESET=1 SOS_SFTP_PSRAM=1)
    set_target_properties(test_sftp_wolfssh_psram PROPERTIES SOS_BOARD_PLUS2 ON)
    set_source_files_properties(${SOS_WOLFSSH_INTERNAL_C} PROPERTIES COMPILE_OPTIONS -w)
    add_test(NAME sftp_wolfssh_psram COMMAND test_sftp_wolfssh_psram)
    # READDIR's bound per reply, set small so the card in memory can hold a larger directory
    # (the firmware's is 32, config/user_settings.h), and a failed allocation in it
    # (tests/test_sftp_readdir_wolfssh.c).
    add_executable(test_sftp_readdir_wolfssh test_sftp_readdir_wolfssh.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sftp_readdir_wolfssh PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(test_sftp_readdir_wolfssh PRIVATE WOLFSSH_MAX_SFTP_READDIR=5)
    add_test(NAME sftp_readdir_wolfssh COMMAND test_sftp_readdir_wolfssh)
    # A request there is no memory for (src/ssh/patches/wolfsftp-no-memory.patch).
    add_executable(test_sftp_no_memory test_sftp_no_memory.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sftp_no_memory PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sftp_no_memory COMMAND test_sftp_no_memory)
    # Paths of 511 bytes in every SFTP request, and 512 or more refused with a status (#1427).
    add_executable(test_sftp_long_wolfssh test_sftp_long_wolfssh.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sftp_long_wolfssh PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sftp_long_wolfssh COMMAND test_sftp_long_wolfssh)
    # The shell's buffers: a shell login gets them, an SFTP session none, even asking for a shell.
    add_executable(test_sshd_rings test_sshd_rings.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sshd_rings PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sshd_rings COMMAND test_sshd_rings)
    # A shell session's graceful disconnect: exit after everything is acknowledged (#901), the
    # drain limit counted from the last progress (#902); a channel the client closes ends the
    # session (#1103).
    add_executable(test_sshd_drain test_sshd_drain.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sshd_drain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sshd_drain COMMAND test_sshd_drain)
    # A write that finds the output ring full: how it waits depends on the stack left under it.
    add_executable(test_sshd_write_wait test_sshd_write_wait.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sshd_write_wait PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sshd_write_wait COMMAND test_sshd_write_wait)
    # A command's messages on SSH's second stream (docs/design/ssh-exec.md).
    add_executable(test_sshd_err test_sshd_err.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sshd_err PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sshd_err COMMAND test_sshd_err)
    # The poll flags a session only while a send is stalled (#1225): idle sessions get no work.
    add_executable(test_sshd_poll test_sshd_poll.c ${SSHD_HARNESS_SRC})
    target_include_directories(test_sshd_poll PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME sshd_poll COMMAND test_sshd_poll)
    # pico-sshd's auth log lines from its two wolfSSH callbacks (#522): server.c included.
    add_executable(test_sshd_authlog test_sshd_authlog.c ${SOS_ROOT}/src/ssh/pico-sshd/ringbuffer.c
        ${SOS_ROOT}/src/ssh/ssh_login.c ${SOS_ROOT}/src/core/config.c
        ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/fake_lwip.c ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/memcard.c
        ${WOLFSSH_HOST_SFTP_SRC})
    target_include_directories(test_sshd_authlog BEFORE PRIVATE ${SSHD_HARNESS_INCLUDE}
        ${SOS_ROOT}/src ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(test_sshd_authlog PRIVATE MEMCARD_NO_TIME)
    target_link_libraries(test_sshd_authlog PRIVATE wolfssh_host)
    add_test(NAME sshd_authlog COMMAND test_sshd_authlog)
    foreach (t ssh_replay_check sshd_tcp_record test_sshd_lifecycle test_sftp_setstat_wolfssh
             test_sftp_wolfssh_psram
             test_sftp_readdir_wolfssh test_sftp_long_wolfssh test_sftp_no_memory
             test_sshd_rings test_sshd_drain test_sshd_write_wait test_sshd_err test_sshd_poll)
        target_include_directories(${t} BEFORE PRIVATE ${SSHD_HARNESS_INCLUDE} ${SOS_ROOT}/src)
        target_link_libraries(${t} PRIVATE wolfssh_host)
        list(APPEND sshd_harness_targets ${t})
    endforeach()
    foreach (t IN LISTS sshd_harness_targets)
        target_compile_definitions(${t} PRIVATE FAKE_LWIP_WRAP_MALLOC MEMCARD_NO_TIME)
        target_link_options(${t} PRIVATE -Wl,--wrap=wolfSSH_new -Wl,--wrap=malloc
            -Wl,--wrap=free -Wl,--wrap=calloc -Wl,--wrap=realloc)
    endforeach()
    set(server_c_quiet -Wno-format -Wno-missing-format-attribute -Wno-format-nonliteral)
    if (CMAKE_C_COMPILER_ID MATCHES "Clang")
        list(APPEND server_c_quiet -Wno-tautological-constant-out-of-range-compare
            -Wno-shorten-64-to-32)
    else()      # gcc's names for the same (the firmware build, 32-bit, keeps them all)
        list(APPEND server_c_quiet -Wno-type-limits -Wno-conversion)
    endif()
    set_source_files_properties(${SOS_ROOT}/src/ssh/pico-sshd/server.c
        TARGET_DIRECTORY ${sshd_harness_targets} PROPERTIES COMPILE_OPTIONS "${server_c_quiet}")
endif()

if (TARGET wolfssl_host)
    # `tls roots add` (docs/design/tls-roots-add.md §11): a certificate from a server or an AIA
    # download through certcheck_info() (wolfSSL's DecodeCert, its AIA list, our copy of the
    # caIssuers URL), certcheck_link() against a fixed root, and the bytes as an old
    # /certs/roots.pem through certchain_append().
    sos_fuzz(certchain ${SOS_CERTCHAIN_SRC})
    sos_fuzz_use(certchain LINK wolfssl_host)
endif()

# Times shown to a person (src/time/tzshow.c, #672): every target built from a source that shows
# one gets the formatter and what it needs, as a library so targets already listing timeconv.c
# or tzrule.c take only what's missing.
add_library(tzshow_host STATIC ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c
            ${SOS_ROOT}/src/time/timeconv.c)
target_include_directories(tzshow_host PRIVATE ${SOS_ROOT}/src)
# The Fortify build checks itself (SOS_TEST_FORTIFY, above): an overflow into the next struct
# field stops a test program, and the tests do call glibc's checked copies (__memcpy_chk, ...).
if (SOS_TEST_FORTIFY)
    add_executable(test_fortify test_fortify.c)
    add_test(NAME fortify COMMAND test_fortify)
    add_test(NAME fortify_linked COMMAND sh -c
        "nm -D --undefined-only \"$1\" | grep -qw __memcpy_chk && nm -D --undefined-only \"$1\" | grep -qw __strcpy_chk"
        sh $<TARGET_FILE:test_tar>)
endif()
# src/fs/fs_table.c: the file layer's open-file table (docs/design/ext4.md §4.3): conflicting
# opens, the table full, readers giving way to the log, and a reset outdating every ticket.
add_executable(test_fs_table test_fs_table.c ${SOS_ROOT}/src/fs/fs_table.c)
target_include_directories(test_fs_table PRIVATE ${SOS_ROOT}/src)
add_test(NAME fs_table COMMAND test_fs_table)

# src/fs/fs.c, the file layer (docs/design/ext4.md §4), over its in-memory backend (fs_mem.c):
# every call, the write check, the open-file table through the layer, readers giving way to
# the log, stale handles, owners, and fs_gets()'s line rules.
add_executable(test_fs_layer test_fs_layer.c ${SOS_ROOT}/src/fs/fs.c ${SOS_ROOT}/src/fs/fs_mem.c
    ${SOS_ROOT}/src/fs/fs_gets.c ${SOS_ROOT}/src/fs/fs_table.c ${SOS_ROOT}/src/files/path.c)
target_include_directories(test_fs_layer PRIVATE ${SOS_ROOT}/src)
add_test(NAME fs_layer COMMAND test_fs_layer)

# lwext4 under SOS's format parameters and shape check (docs/design/ext4.md §9, phase 1), over
# an image in memory; e2fsck judges every image written, and mkfs.ext4 makes Linux's volumes for
# the shape check to refuse (both e2fsprogs). Without them the configure stops: SOS's card is
# ext4, and a machine that left these tests out would test no file system and pass.
include(${SOS_ROOT}/cmake/lwext4.cmake)
find_program(E2FSCK_EXE e2fsck)
find_program(MKFS_EXT4_EXE mkfs.ext4)
if (NOT E2FSCK_EXE OR NOT MKFS_EXT4_EXE)
    message(FATAL_ERROR "e2fsck or mkfs.ext4 not found: the host tests need the package "
        "e2fsprogs (pacman -S e2fsprogs, apt install e2fsprogs; docs/development.md). Every "
        "test over ext4 checks its images with e2fsck.")
endif()
add_library(lwext4_host STATIC ${LWEXT4_SOURCES})
target_include_directories(lwext4_host SYSTEM PUBLIC ${LWEXT4_INCLUDES})
target_compile_options(lwext4_host PRIVATE -w)
add_library(sos_ext4_host STATIC ${SOS_EXT4_SOURCES} ext4_ramdisk.c ext4_workload.c
    ${SOS_ROOT}/src/files/fscheck.c)     # ramdisk_e2fsck() holds it to e2fsck's word
target_include_directories(sos_ext4_host PUBLIC ${SOS_ROOT}/src ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sos_ext4_host PUBLIC lwext4_host)
# Every directory src/fs/fs_ext4.c remembers is compared with the card's at each use (#1331).
target_compile_definitions(sos_ext4_host PUBLIC FS_EXT4_CHECK_NAMES)
add_executable(test_ext4 test_ext4.c)
target_link_libraries(test_ext4 PRIVATE sos_ext4_host)
add_test(NAME ext4 COMMAND test_ext4)
# H1, cuts: every cut of the workload at 4 KB blocks, the size sd format makes (ext4.md §5.6),
# split into cases that ctest runs side by side (test_ext4_cuts.c). Here with a directory of
# 200 files; phase 1's run with 2,000 (about 68,000 cuts per block size, 17 minutes of one
# core each) is by hand and its result is in docs/design/ext4.md §9. 1 KB blocks were
# measured and not taken: their cuts are by hand only (--small).
add_executable(test_ext4_cuts test_ext4_cuts.c)
target_link_libraries(test_ext4_cuts PRIVATE sos_ext4_host)
set(sos_ext4_cut_cases 8)
math(EXPR sos_ext4_cut_last "${sos_ext4_cut_cases} - 1")
foreach(o RANGE ${sos_ext4_cut_last})
    add_test(NAME ext4_cuts_4k_${o}
        COMMAND test_ext4_cuts --files 200 --stride ${sos_ext4_cut_cases} --offset ${o})
endforeach()
# The file layer's tests over the lwext4 backend (src/fs/fs_ext4.c) on an ext4 RAM disk, every
# image checked with e2fsck -fn (tests/fs_layer_ext4_hooks.h); test_fs_ext4: what the shared
# tests don't reach (read-only after an error, the budget's reserve, the volume calls).
set(FS_EXT4_TEST_SOURCES ${SOS_ROOT}/src/fs/fs.c ${SOS_ROOT}/src/fs/fs_ext4.c
    ${SOS_ROOT}/src/fs/fs_gets.c ${SOS_ROOT}/src/fs/fs_table.c ${SOS_ROOT}/src/files/path.c)
add_executable(test_fs_layer_ext4 test_fs_layer.c ${FS_EXT4_TEST_SOURCES})
target_compile_definitions(test_fs_layer_ext4 PRIVATE FS_LAYER_TEST_HOOKS="fs_layer_ext4_hooks.h")
target_link_libraries(test_fs_layer_ext4 PRIVATE sos_ext4_host)
add_test(NAME fs_layer_ext4 COMMAND test_fs_layer_ext4)
# src/files/trim.c: `sd trim`'s free map and erase loop, over a card in memory holding an ext4
# volume made through the file layer (test_trim.c); e2fsck judges every image.
add_executable(test_trim test_trim.c ${SOS_ROOT}/src/files/trim.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_trim PRIVATE sos_ext4_host)
add_test(NAME trim COMMAND test_trim)
# src/files/fscheck.c: `sd check`'s reading and judging, over damaged volumes; e2fsck is the
# judge (test_fscheck.c). --random <seeds> [<from>] by hand for longer runs of the random damage.
add_executable(test_fscheck test_fscheck.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_fscheck PRIVATE sos_ext4_host)
sos_split_test(fscheck test_fscheck damaged=damaged random_0=random_places
    random_1=random_places_more)
# src/files/bench.c: `sd bench`'s patterns, histogram, verify, erase and result line, over a card
# in memory holding an ext4 volume made as test_trim.c makes it (test_bench.c).
add_executable(test_bench test_bench.c ${SOS_ROOT}/src/files/bench.c ${SOS_ROOT}/src/files/trim.c
    ${SOS_ROOT}/src/files/cardid.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_bench PRIVATE sos_ext4_host)
add_test(NAME bench COMMAND test_bench)
# What a mount and a listing check of what they read: logs and index nodes written by hand, good
# and damaged (test_ext4_checks.c).
add_executable(test_ext4_checks test_ext4_checks.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_checks PRIVATE sos_ext4_host)
add_test(NAME ext4_checks COMMAND test_ext4_checks)
# Where blocks and inodes are given out, and a format's backup superblocks (test_ext4_alloc.c).
add_executable(test_ext4_alloc test_ext4_alloc.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_alloc PRIVATE sos_ext4_host)
add_test(NAME ext4_alloc COMMAND test_ext4_alloc)
# Writes into files with holes and unwritten ranges, against a plain copy (test_ext4_joins.c).
add_executable(test_ext4_joins test_ext4_joins.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_joins PRIVATE sos_ext4_host)
add_test(NAME ext4_joins COMMAND test_ext4_joins)
# And into long files, whose extents take a tree of two levels.
add_executable(test_ext4_joins_deep test_ext4_joins.c ${FS_EXT4_TEST_SOURCES})
target_compile_definitions(test_ext4_joins_deep PRIVATE JOINS_DEEP)
target_link_libraries(test_ext4_joins_deep PRIVATE sos_ext4_host)
add_test(NAME ext4_joins_deep COMMAND test_ext4_joins_deep)
# One directory with names of every length coming and going: how a full block of its index is
# divided (test_ext4_dir_names.c). It also cuts the names' hash short.
add_executable(test_ext4_dir_names test_ext4_dir_names.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_dir_names PRIVATE sos_ext4_host)
target_link_options(test_ext4_dir_names PRIVATE -Wl,--wrap=ext2_htree_hash)
add_test(NAME ext4_dir_names COMMAND test_ext4_dir_names)
# The blocks an index of a directory leads through (test_ext4_dir_paths.c).
add_executable(test_ext4_dir_paths test_ext4_dir_paths.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_dir_paths PRIVATE sos_ext4_host)
add_test(NAME ext4_dir_paths COMMAND test_ext4_dir_paths)
# A big directory and a read, or an allocation, that fails once (test_ext4_dir_reads.c).
add_executable(test_ext4_dir_reads test_ext4_dir_reads.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_dir_reads PRIVATE sos_ext4_host)
target_link_options(test_ext4_dir_reads PRIVATE -Wl,--wrap=ext2_htree_hash)
add_test(NAME ext4_dir_reads COMMAND test_ext4_dir_reads)
# What one call does at most, and what a call that stops leaves (test_ext4_bounds.c).
add_executable(test_ext4_bounds test_ext4_bounds.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_bounds PRIVATE sos_ext4_host)
target_link_options(test_ext4_bounds PRIVATE -Wl,--wrap=ext4_trans_block_get
                    -Wl,--wrap=ext4_balloc_alloc_block)
add_test(NAME ext4_bounds COMMAND test_ext4_bounds)
# A directory that comes without an index, and gets one (test_ext4_dir_plain.c).
add_executable(test_ext4_dir_plain test_ext4_dir_plain.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_dir_plain PRIVATE sos_ext4_host)
add_test(NAME ext4_dir_plain COMMAND test_ext4_dir_plain)
add_executable(test_fs_ext4 test_fs_ext4.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_fs_ext4 PRIVATE sos_ext4_host)
# Its scattered files: the test picks the block group of each block (scatter).
target_link_options(test_fs_ext4 PRIVATE -Wl,--wrap=ext4_balloc_alloc_block -Wl,--wrap=ext2_htree_hash)
# Its slow tests in parts of about the same length, beside the sweeps of every failed allocation; the
# rest takes no longer than a part (12-2026: 25 to 45 s each, up to 2 minutes on a slow PC). A new test
# is in the rest; give a slow one to a part.
sos_split_test(fs_ext4 test_fs_ext4 failures=allocation_failures
    grouped_failures=grouped_allocation_failures small_grouped_failures=small_grouped_failures
    part_1=a_spread_file_is_removed_under_the_boards_budget,a_write_to_a_scattered_large_card_leaves_it_writable
    part_2=a_directory_whose_flags_forbid_it_is_not_removed,a_large_directory_grows_in_what_is_held_mkdir,a_scattered_write_fits_under_the_boards_budget,a_short_heap_refuses_a_call_at_its_start,a_writes_first_new_block_after_an_old_one,listing_steps_match_a_walk_by_hand
    part_3=a_mount_whose_writes_fail_lets_go,a_removal_in_the_call_needs_no_more_than_is_held,a_write_without_the_room_for_a_block_is_refused,commits_that_checkpoint_under_a_tight_budget,grouped_one_failure_in_a_nonjoining_calls_commit,scattered_blocks_are_freed_under_the_boards_budget
    part_4=a_call_needs_no_more_than_it_holds,a_write_into_a_hole,a_write_into_a_hole_whose_allocation_fails,an_index_is_made_in_what_is_held,random_calls_and_a_cut_on_a_changing_heap
    part_5=a_write_from_inside_a_block_keeps_that_part,listing_steps_match_when_hashes_collide,long_writes_fill_a_scattered_card,soak_mix_under_the_boards_budget,the_journals_walk_is_left_alone_by_the_give_back
    part_6=a_background_removal_needs_no_more_than_is_held,a_blocks_room_is_what_it_takes,a_large_directory_grows_in_what_is_held_create,a_large_scattered_directory_is_removed_under_the_boards_budget,listing_across_leaves_that_share_a_hash
    part_7=a_large_directory_grows_in_what_is_held_rename,a_move_to_the_removal_directory_needs_no_more_than_is_held,an_unmount_whose_writes_fail_lets_go,each_kind_of_call_fits_its_reserve,soak_mix_on_a_heap_that_comes_and_goes)
# Where the journal lies, kept from the mount on (test_ext4_journal_place.c).
add_executable(test_ext4_journal_place test_ext4_journal_place.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_ext4_journal_place PRIVATE sos_ext4_host)
add_test(NAME ext4_journal_place COMMAND test_ext4_journal_place)
# Writes that don't begin or end at a sector's edge: what they cost the card, and that the files
# read back (test_fs_ext4_ragged.c); and the block device's memory of the sector its buffer
# holds, against a device that fails reads and writes (test_ext4_held.c).
add_executable(test_fs_ext4_ragged test_fs_ext4_ragged.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_fs_ext4_ragged PRIVATE sos_ext4_host)
add_test(NAME fs_ext4_ragged COMMAND test_fs_ext4_ragged)
add_executable(test_ext4_held test_ext4_held.c)
target_link_libraries(test_ext4_held PRIVATE lwext4_host)
add_test(NAME ext4_held COMMAND test_ext4_held)
# Cuts through the layer with calls grouped (#1324, docs/design/ext4.md §16): staged files
# with deletes among them, appends, and files rewritten in place, cut after every
# block-device write (test_fs_ext4_cuts.c). The staged workload in each mode and at the
# Pico 2 W's block limit and the range's two ends; each a few hundred to a few thousand
# cuts, so the larger are split into cases.
add_executable(test_fs_ext4_cuts test_fs_ext4_cuts.c ${FS_EXT4_TEST_SOURCES})
target_link_libraries(test_fs_ext4_cuts PRIVATE sos_ext4_host)
add_test(NAME fs_ext4_cuts_staged COMMAND test_fs_ext4_cuts)
add_test(NAME fs_ext4_cuts_staged_8_blocks COMMAND test_fs_ext4_cuts --blocks 8)
add_test(NAME fs_ext4_cuts_staged_close COMMAND test_fs_ext4_cuts --mode close)
# With the memory of a board without PSRAM, 64 KB (the soak mix always has it), and 8 blocks to a
# group.
add_test(NAME fs_ext4_cuts_staged_small COMMAND test_fs_ext4_cuts --small --blocks 8)
add_test(NAME fs_ext4_cuts_appends_small COMMAND test_fs_ext4_cuts --appends --small --blocks 8)
add_test(NAME fs_ext4_cuts_rewrites_small COMMAND test_fs_ext4_cuts --rewrites --small --blocks 8)
add_test(NAME fs_ext4_cuts_soak_small COMMAND test_fs_ext4_cuts --soak --blocks 8)
add_test(NAME fs_ext4_cuts_staged_largest COMMAND test_fs_ext4_cuts --kb 4096 --blocks 64)
foreach(o RANGE 3)
    add_test(NAME fs_ext4_cuts_staged_off_${o}
        COMMAND test_fs_ext4_cuts --mode off --stride 4 --offset ${o})
    add_test(NAME fs_ext4_cuts_staged_smallest_${o}
        COMMAND test_fs_ext4_cuts --kb 16 --blocks 4 --stride 4 --offset ${o})
endforeach()
add_test(NAME fs_ext4_cuts_appends COMMAND test_fs_ext4_cuts --appends)
add_test(NAME fs_ext4_cuts_appends_8_blocks COMMAND test_fs_ext4_cuts --appends --blocks 8)
add_test(NAME fs_ext4_cuts_rewrites COMMAND test_fs_ext4_cuts --rewrites)
add_test(NAME fs_ext4_cuts_rewrites_close COMMAND test_fs_ext4_cuts --rewrites --mode close)
add_test(NAME fs_ext4_cuts_rewrites_smallest
    COMMAND test_fs_ext4_cuts --rewrites --kb 16 --blocks 4)
# Saves over a file that is there, with room on the card and without.
add_test(NAME fs_ext4_cuts_replaces COMMAND test_fs_ext4_cuts --replaces)
add_test(NAME fs_ext4_cuts_replaces_full COMMAND test_fs_ext4_cuts --replaces --full 160)
# A small group: 64 KB, and the 8 blocks of a Pico 2 W.
add_test(NAME fs_ext4_cuts_replaces_8_blocks COMMAND test_fs_ext4_cuts --replaces --kb 64 --blocks 8)
# The mix of calls under the 64 KB budget of a board without PSRAM, with the cache's clean and
# checkpoint-waiting blocks given back to make room: cut at every write, so also between a
# trim's write of a block to its place and the journal's superblock update.
foreach(o RANGE 3)
    add_test(NAME fs_ext4_cuts_soak_${o}
        COMMAND test_fs_ext4_cuts --soak --stride 4 --offset ${o})
endforeach()
# The differential test (#1268, decision 51): the same random calls through the layer on the
# backend in memory and on lwext4 (an ext4 RAM disk), compared call by call
# (tests/test_fs_diff.c): what holds fs_mem.c to ext4's rules. ctest runs a fixed set of
# seeds; --seeds, --from and --steps for longer runs by hand.
add_executable(test_fs_diff test_fs_diff.c ${FS_EXT4_TEST_SOURCES} ${SOS_ROOT}/src/fs/fs_mem.c)
target_include_directories(test_fs_diff PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
# FS_MEM_CHECK_INDEX: fs_mem.c's index of names is held to a scan of every entry at each lookup,
# over this test's random sequences of makes, removals and renames.
target_compile_definitions(test_fs_diff PRIVATE FS_MEM_ENTRIES=1024 FS_MEM_CHECK_INDEX=1)
target_link_libraries(test_fs_diff PRIVATE sos_ext4_host)
add_test(NAME fs_diff COMMAND test_fs_diff)
# The users alone: no root to pass every rights test (docs/design/permissions.md §3).
add_test(NAME fs_diff_users COMMAND test_fs_diff --as 1 --seeds 50)
# The fuzz targets' model of how ext4 reads a path (tests/fuzz/ext4_model.h), held against
# the ext4 backend itself: the judge of the SFTP and path targets, judged.
add_executable(test_ext4_model test_ext4_model.c ${FS_EXT4_TEST_SOURCES})
target_include_directories(test_ext4_model PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${SOS_ROOT}/src)
target_link_libraries(test_ext4_model PRIVATE sos_ext4_host)
add_test(NAME ext4_model COMMAND test_ext4_model)
# Allocation failures: every allocation of the workload failed in turn (test_ext4_nomem.c).
# A by-hand tool, not a test (decision 32, docs/design/ext4.md §12): built, not run by ctest.
add_executable(test_ext4_nomem test_ext4_nomem.c)
target_link_libraries(test_ext4_nomem PRIVATE sos_ext4_host)
# The journal under allocation failure (§5.2, patch 2): recovery and the journal's stop with
# each of their allocations failed in turn (test_ext4_journal_nomem.c).
add_executable(test_ext4_journal_nomem test_ext4_journal_nomem.c)
target_link_libraries(test_ext4_journal_nomem PRIVATE sos_ext4_host)
add_test(NAME ext4_journal_nomem COMMAND test_ext4_journal_nomem)
# H2, fuzzing: damaged images through the shape check and lwext4 (fuzz/fuzz_ext4.c). The
# libFuzzer program links its own lwext4 and SOS ext4 code, built for coverage, so that the
# fuzzer steers by the paths taken inside them.
sos_fuzz(ext4)
sos_fuzz(fscheck)                                 # `sd check`'s parser (src/files/fscheck.c)
sos_fuzz_use(fscheck INCLUDE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(replay_fscheck PRIVATE sos_ext4_host)
sos_fuzz_use(ext4 INCLUDE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(replay_ext4 PRIVATE sos_ext4_host)
if (SOS_FUZZ)
    add_library(lwext4_fuzz STATIC ${LWEXT4_SOURCES})
    target_include_directories(lwext4_fuzz SYSTEM PUBLIC ${LWEXT4_INCLUDES})
    target_compile_options(lwext4_fuzz PRIVATE -w -fsanitize=fuzzer-no-link)
    add_library(sos_ext4_fuzz STATIC ${SOS_EXT4_SOURCES} ext4_ramdisk.c
        ${SOS_ROOT}/src/files/fscheck.c)
    target_include_directories(sos_ext4_fuzz PUBLIC ${SOS_ROOT}/src ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(sos_ext4_fuzz PRIVATE -fsanitize=fuzzer-no-link)
    target_link_libraries(sos_ext4_fuzz PUBLIC lwext4_fuzz)
    target_link_libraries(fuzz_ext4 PRIVATE sos_ext4_fuzz)
    target_link_libraries(fuzz_fscheck PRIVATE sos_ext4_fuzz)
endif()

get_property(sos_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(t ${sos_test_targets})
    get_target_property(type ${t} TYPE)
    if(NOT type STREQUAL "EXECUTABLE")
        continue()
    endif()
    get_target_property(srcs ${t} SOURCES)
    foreach(s ${srcs})
        if(s MATCHES "/src/(files/files|files/ls|files/tar|tls/certstore|tls/certadd|net/http|files/sdcard|shell/shell)\\.c$")
            target_link_libraries(${t} PRIVATE tzshow_host)
            break()
        endif()
    endforeach()
endforeach()

# src/files/rm_cwd.c (linked with every files.c) asks for the other shells, scripts and the Lua
# script: none, in the programs without the shell core (stub_rm_cwd.c). Listed by name, so a
# program that links files.c without either fails to build.
foreach(t test_cred test_cmp test_find test_du test_gzip test_gzip_psram test_logreaders_cmds test_samepath
          test_sftp_fs test_sshd_authlog test_sshd_write_wait test_sshd_err
          test_tail test_tar test_tar_program test_tar_limits test_tar_psram test_unzip replay_unzip fuzz_unzip
          test_wolfssh_host replay_sftp_fs
          fuzz_sftp_fs replay_sshd_tcp fuzz_sshd_tcp ssh_replay_check replay_sftp fuzz_sftp
          replay_ssh fuzz_ssh
          sshd_tcp_record test_sftp_readdir_wolfssh test_sftp_setstat_wolfssh test_sftp_wolfssh_psram test_sshd_drain
          test_sftp_long_wolfssh test_sftp_no_memory
          test_sshd_lifecycle test_sshd_rings test_sshd_poll)
    if (TARGET ${t})
        target_sources(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stub_rm_cwd.c)
    endif()
endforeach()

# Phase 3 of wake-on-event: commands wait for room (stub_shell_waits.c); polls report their
# times and wakes to the loop (loopwake.c).
target_sources(test_cred PRIVATE stub_shell_waits.c)
target_sources(test_du PRIVATE stub_shell_waits.c)
target_sources(test_find PRIVATE stub_shell_waits.c)
target_sources(test_cmp PRIVATE stub_shell_waits.c)
target_sources(test_files PRIVATE stub_shell_waits.c)
target_sources(test_gzip PRIVATE stub_shell_waits.c)
target_sources(test_gzip_program PRIVATE stub_shell_waits.c)
target_sources(test_gzip_psram PRIVATE stub_shell_waits.c)
target_sources(test_logreaders_cmds PRIVATE stub_shell_waits.c)
target_sources(test_man_install PRIVATE stub_shell_waits.c)
target_sources(test_rm PRIVATE stub_shell_waits.c)
target_sources(test_samepath PRIVATE stub_shell_waits.c)
target_sources(test_sftp_fs PRIVATE stub_shell_waits.c)
target_sources(test_sftp_long_wolfssh PRIVATE stub_shell_waits.c)
target_sources(test_sftp_no_memory PRIVATE stub_shell_waits.c)
target_sources(test_sftp_readdir_wolfssh PRIVATE stub_shell_waits.c)
target_sources(test_sftp_setstat_wolfssh PRIVATE stub_shell_waits.c)
target_sources(test_sshd_authlog PRIVATE stub_shell_waits.c)
target_sources(test_sshd_drain PRIVATE stub_shell_waits.c)
target_sources(test_sshd_lifecycle PRIVATE stub_shell_waits.c)
target_sources(test_sshd_poll PRIVATE stub_shell_waits.c)
target_sources(test_sshd_rings PRIVATE stub_shell_waits.c)
target_sources(test_sshd_write_wait PRIVATE stub_shell_waits.c)
target_sources(test_sshd_err PRIVATE stub_shell_waits.c)
target_sources(test_sums PRIVATE stub_shell_waits.c)
target_sources(test_tail PRIVATE stub_shell_waits.c)
target_sources(test_tar_limits PRIVATE stub_shell_waits.c)
target_sources(test_tar_psram PRIVATE stub_shell_waits.c)
target_sources(test_tar PRIVATE stub_shell_waits.c)
target_sources(test_tar_program PRIVATE stub_shell_waits.c)
target_sources(test_tz_install PRIVATE stub_shell_waits.c)
target_sources(test_unzip PRIVATE stub_shell_waits.c)
target_sources(test_unzip_program PRIVATE stub_shell_waits.c)
target_sources(replay_unzip PRIVATE stub_shell_waits.c)
if (SOS_FUZZ)
    target_sources(fuzz_unzip PRIVATE stub_shell_waits.c)
endif()
target_sources(test_wolfssh_host PRIVATE stub_shell_waits.c)
target_sources(test_logfile_fs PRIVATE ${SOS_ROOT}/src/core/loopwake.c)
target_sources(test_logfile PRIVATE ${SOS_ROOT}/src/core/loopwake.c)
target_sources(test_log PRIVATE ${SOS_ROOT}/src/core/loopwake.c)
target_sources(test_memhold_psram PRIVATE ${SOS_ROOT}/src/core/loopwake.c)
target_sources(test_rngmaster PRIVATE ${SOS_ROOT}/src/core/loopwake.c)

# The decoder's callers with one that says "not yet" (docs/design/service-places.md §2): the test built
# a second time as <name>_late, with tests/unz_late.c in place of src/files/unz.c. Arguments after the
# target are the test's own.
function(sos_late_twin t)
    get_target_property(srcs ${t} SOURCES)
    list(FILTER srcs EXCLUDE REGEX "/src/files/unz\\.c$")
    add_executable(${t}_late ${srcs} ${CMAKE_CURRENT_SOURCE_DIR}/unz_late.c)
    foreach(p INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS)
        get_target_property(v ${t} ${p})
        if (v)
            set_property(TARGET ${t}_late PROPERTY ${p} ${v})
        endif()
    endforeach()
    string(REGEX REPLACE "^test_" "" name ${t})
    add_test(NAME ${name}_late COMMAND ${t}_late ${ARGN})
endfunction()
foreach(t test_gzip_psram test_tar_psram)       # as the Plus 2 W, but without a core 1
    target_sources(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stub_unz_apart.c)
endforeach()
sos_late_twin(test_unz)
target_compile_definitions(test_unz_late PRIVATE UNZ_LATE_NO_WAIT)
sos_late_twin(test_gzip)
sos_late_twin(test_tar)
sos_late_twin(test_unzip)
sos_late_twin(test_http_gzip)
target_compile_definitions(test_http_gzip_late PRIVATE UNZ_LATE_NO_WAIT)    # its callers wait
if (TARGET test_man_install)
    sos_late_twin(test_man_install)
endif()
if (TARGET test_pkg_cmd)
    # Without the sweeps over every error and every stop: they take half a minute, and are about the card.
    sos_late_twin(test_pkg_cmd --except an_update_with_an_io_error an_update_short_of_memory
        an_update_with_no_room a_removal_with_an_error thrown_away_by_the_next_run)
endif()

# The callers' tests over ext4 (#1268; docs/design/ext4.md §8, item 3): a test written over the
# file layer's backend in memory built a second time as <name>_ext4, with tests/fs_mem_ext4.c in
# place of src/fs/fs_mem.c: fs_mem.h's hooks over the lwext4 backend on an ext4 RAM disk, every
# image checked with e2fsck -fn. Made last, so that each twin has every source its test was given;
# arguments after the target are the test's own. SOS_EXT4_TWIN_TEST is defined in the twins, for
# the few checks that differ by backend in a way the test can't read from the layer (the order
# of a listing, lost+found).
# sos_ext4_twin(<test target> [NO_TEST] [<argument>...]): NO_TEST for a twin whose ctest cases
# are made after it (sos_split_test).
function(sos_ext4_twin t)
    get_target_property(srcs ${t} SOURCES)
    list(FILTER srcs EXCLUDE REGEX "/src/fs/fs_mem\\.c$")
    add_executable(${t}_ext4 ${srcs} ${CMAKE_CURRENT_SOURCE_DIR}/fs_mem_ext4.c
        ${SOS_ROOT}/src/fs/fs_ext4.c)
    foreach(p INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS)
        get_target_property(v ${t} ${p})
        if (v)
            set_property(TARGET ${t}_ext4 PROPERTY ${p} ${v})
        endif()
    endforeach()
    target_compile_definitions(${t}_ext4 PRIVATE SOS_EXT4_TWIN_TEST=1)
    target_link_libraries(${t}_ext4 PRIVATE sos_ext4_host)
    if (NOT "${ARGV1}" STREQUAL "NO_TEST")
        string(REGEX REPLACE "^test_" "" name ${t})
        add_test(NAME ${name}_ext4 COMMAND ${t}_ext4 ${ARGN})
    endif()
endfunction()
sos_ext4_twin(test_sums)
sos_ext4_twin(test_certstore)
sos_ext4_twin(test_script_hash)
sos_ext4_twin(test_edit_cmd)
sos_ext4_twin(test_gzip)
sos_ext4_twin(test_tar)
sos_ext4_twin(test_unzip)
if (TARGET test_pkg_cmd)
    sos_ext4_twin(test_pkg_cmd NO_TEST)
    sos_split_test(pkg_cmd_ext4 test_pkg_cmd_ext4 stops=stopped_anywhere_it_is_finished_or_undone
        more_stops=a_removal_stopped_anywhere,a_download_stopped,thrown_away_and_stopped
        two_stops=thrown_away_by_the_next_run,a_removal_of_two_stopped
        packing=packing_stopped_anywhere,packing_with_an_error ${PKG_ERRORS})
endif()
sos_ext4_twin(test_tar_limits xf_remembers_what_mem_limit_tar_sets)
sos_ext4_twin(test_files)
# These two run with the RAM disk's check of itself (SOS_RAMDISK_VERIFY, ext4_ramdisk.h): what
# it puts back at a reset, goes back to at a power cut and gives e2fsck to read is held to whole
# copies. test_files changes cards.
set_tests_properties(files_ext4 PROPERTIES ENVIRONMENT SOS_RAMDISK_VERIFY=1)
sos_ext4_twin(test_rm)
sos_ext4_twin(test_sftp_fs)
sos_ext4_twin(test_cred)
if (TARGET test_sftp_readdir_wolfssh)
    sos_ext4_twin(test_sftp_readdir_wolfssh)
    sos_ext4_twin(test_sftp_setstat_wolfssh)
    sos_ext4_twin(test_sftp_long_wolfssh)
endif()
sos_ext4_twin(test_glob_fs)
sos_ext4_twin(test_tail)
sos_ext4_twin(test_du)
sos_ext4_twin(test_find)
sos_ext4_twin(test_samepath)
sos_ext4_twin(test_logfile_fs)
sos_ext4_twin(test_logreaders_cmds)
sos_ext4_twin(test_cron_file)
sos_ext4_twin(test_motd)
sos_ext4_twin(test_script_fs)
sos_ext4_twin(test_make_fs)
sos_ext4_twin(test_byname_fs)
sos_ext4_twin(test_httpd_file)
sos_ext4_twin(test_httpd_conn)
# src/net/fw.c: the filter for incoming traffic (docs/design/firewall.md).
add_executable(test_fw test_fw.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
target_include_directories(test_fw PRIVATE ${SOS_ROOT}/src)
add_test(NAME fw COMMAND test_fw)
# src/net/fw_pass.c: what passes between the board's own network and the joined one.
add_executable(test_fw_pass test_fw_pass.c ${SOS_ROOT}/src/net/fw_pass.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
target_include_directories(test_fw_pass PRIVATE ${SOS_ROOT}/src)
add_test(NAME fw_pass COMMAND test_fw_pass)
# src/net/route.c: routes (docs/design/routing.md).
add_executable(test_route test_route.c ${SOS_ROOT}/src/net/route.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
target_include_directories(test_route PRIVATE ${SOS_ROOT}/src)
add_test(NAME route COMMAND test_route)
# The settings of the board's own Wi-Fi network.
add_executable(test_ap_conf test_ap_conf.c ${SOS_ROOT}/src/net/ap_conf.c ${SOS_ROOT}/src/net/route.c
    ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
target_include_directories(test_ap_conf PRIVATE ${SOS_ROOT}/src)
add_test(NAME ap_conf COMMAND test_ap_conf)
# The DHCP server of that network.
set(DHCPD_SRC ${SOS_ROOT}/src/net/dhcpd.c ${SOS_ROOT}/src/core/config.c ${SOS_ROOT}/src/core/pins.c)
add_executable(test_dhcpd test_dhcpd.c ${DHCPD_SRC})
target_include_directories(test_dhcpd PRIVATE ${SOS_ROOT}/src)
add_test(NAME dhcpd COMMAND test_dhcpd)
add_executable(test_dnsd test_dnsd.c ${SOS_ROOT}/src/net/dnsd.c ${DHCPD_SRC})
target_include_directories(test_dnsd PRIVATE ${SOS_ROOT}/src)
add_test(NAME dnsd COMMAND test_dnsd)
# src/net/fw_live.c: its rules in use, and changes on trial.
add_executable(test_fw_live test_fw_live.c ${SOS_ROOT}/src/net/fw_live.c ${SOS_ROOT}/src/net/net_trial.c ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
target_include_directories(test_fw_live PRIVATE ${SOS_ROOT}/src)
add_test(NAME fw_live COMMAND test_fw_live)

# src/net/wg_if.c: the WireGuard tunnel as an interface of the real lwIP above.
if (TARGET lwip_host AND TARGET wolfcrypt_host)
    # The test includes wg_if.c, to see that keys are gone.
    add_executable(test_wg_if test_wg_if.c
        ${SOS_ROOT}/src/net/wg_proto.c ${SOS_ROOT}/src/core/heaptag.c)
    # wolfcrypt_host's user_settings.h before the firmware's, which lwip_host's config/ brings.
    target_include_directories(test_wg_if BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/wg
        ${CMAKE_CURRENT_SOURCE_DIR}/wolfcrypt_host ${SOS_ROOT}/src)
    target_link_libraries(test_wg_if PRIVATE lwip_host wolfcrypt_host)
    add_test(NAME wg_if COMMAND test_wg_if)
    # Around it: the settings, the manager and the command, with the board stood in for.
    set(WG_CONF_SRC ${SOS_ROOT}/src/net/wg_conf.c ${SOS_ROOT}/src/net/net_settings.c ${SOS_ROOT}/src/core/keyprov.c ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
    add_executable(test_wg_conf test_wg_conf.c ${WG_CONF_SRC} ${SOS_ROOT}/src/net/fw.c
        ${SOS_ROOT}/src/net/prefix.c)
    target_include_directories(test_wg_conf PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_wg_conf PRIVATE wolfcrypt_host)
    add_test(NAME wg_conf COMMAND test_wg_conf)
    add_executable(test_wg test_wg.c ${SOS_ROOT}/src/net/wg.c ${WG_CONF_SRC}
        ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(test_wg BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/wg_board
        ${CMAKE_CURRENT_SOURCE_DIR}/wolfcrypt_host ${SOS_ROOT}/src)
    target_link_libraries(test_wg PRIVATE lwip_host wolfcrypt_host)
    add_test(NAME wg COMMAND test_wg)
    add_executable(test_wg_file test_wg_file.c ${SOS_ROOT}/src/net/wg_file.c ${WG_CONF_SRC}
        ${SOS_ROOT}/src/net/fw.c ${SOS_ROOT}/src/net/prefix.c)
    target_include_directories(test_wg_file PRIVATE ${SOS_ROOT}/src)
    target_link_libraries(test_wg_file PRIVATE wolfcrypt_host)
    add_test(NAME wg_file COMMAND test_wg_file)
    sos_fuzz(wg_file ${SOS_ROOT}/src/net/wg_file.c ${WG_CONF_SRC} ${SOS_ROOT}/src/net/fw.c
        ${SOS_ROOT}/src/net/prefix.c)
    sos_fuzz_use(wg_file LINK wolfcrypt_host)
    add_executable(test_wg_cmd test_wg_cmd.c ${SOS_ROOT}/src/net/wg_cmd.c ${SOS_ROOT}/src/net/wg_file.c
        ${SOS_ROOT}/src/net/wg_proto.c ${SOS_ROOT}/src/shell/rights.c ${WG_CONF_SRC})
    target_include_directories(test_wg_cmd BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${CMAKE_CURRENT_SOURCE_DIR}/wolfcrypt_host ${SOS_ROOT}/src)
    target_link_libraries(test_wg_cmd PRIVATE lwip_host wolfcrypt_host)
    add_test(NAME wg_cmd COMMAND test_wg_cmd)
    # TCP both ways through it and Linux's WireGuard, where a user may make a namespace.
    add_executable(wg_lwip wg_lwip.c ${SOS_ROOT}/src/net/wg_if.c ${SOS_ROOT}/src/net/wg_proto.c
        ${SOS_ROOT}/src/core/heaptag.c)
    target_include_directories(wg_lwip BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs/wg
        ${CMAKE_CURRENT_SOURCE_DIR}/wolfcrypt_host ${SOS_ROOT}/src)
    target_link_libraries(wg_lwip PRIVATE lwip_host wolfcrypt_host)
    add_test(NAME wg_lwip COMMAND python3 ${SOS_ROOT}/tools/test/wg-interop.py --tcp
        $<TARGET_FILE:wg_lwip>)
    set_tests_properties(wg_lwip PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
endif()
# The web server whole, over the real lwIP above.
if (TARGET lwip_host)
    add_executable(test_httpd_tcp test_httpd_tcp.c ${SOS_ROOT}/src/httpd/httpd.c
        ${SOS_ROOT}/src/httpd/httpd_tcp.c ${SOS_ROOT}/src/httpd/httpd_conn.c
        ${SOS_ROOT}/src/httpd/httpd_file.c ${SOS_ROOT}/src/httpd/httpd_path.c
        ${SOS_ROOT}/src/httpd/http_req.c ${SOS_ROOT}/src/httpd/httpd_host.c
        ${SOS_ROOT}/src/httpd/httpd_conf.c ${SOS_ROOT}/src/httpd/httpd_rules.c
        ${SOS_ROOT}/src/httpd/httpd_list.c ${SOS_ROOT}/src/httpd/httpd_page.c
        ${SOS_ROOT}/src/time/tzshow.c ${SOS_ROOT}/src/time/tzrule.c ${SOS_ROOT}/src/time/timeconv.c
        ${SOS_ROOT}/src/core/loopwake.c ${SOS_ROOT}/src/files/path.c ${FS_MEM_SRC}
         ${SOS_ROOT}/src/core/config.c
    ${SOS_ROOT}/src/core/pins.c)
    target_include_directories(test_httpd_tcp BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs/httpd ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${SOS_ROOT}/src)
    target_compile_definitions(test_httpd_tcp PRIVATE FS_MEM_ENTRIES=256)
    target_link_libraries(test_httpd_tcp PRIVATE lwip_host)
    add_test(NAME httpd_tcp COMMAND test_httpd_tcp)
endif()
if (TARGET test_tz_install)
    sos_ext4_twin(test_tz_install)
    sos_ext4_twin(test_man_install)
endif()
sos_ext4_twin(test_script_held)
if (TARGET test_script_requests)
    sos_ext4_twin(test_script_requests)
endif()
# The replace sweep (about 50 s) beside the rest (about 45 s).
sos_ext4_twin(test_stage NO_TEST)
sos_ext4_twin(test_owners)
sos_ext4_twin(test_openfiles)
sos_split_test(stage_ext4 test_stage_ext4 replace_cuts=replace_survives_a_cut_anywhere)

# A mount whole, from src/files/sdcard.c to the bytes on the SPI, by the time it takes with a card
# that has failed or is slow (tests/sd_mount/test_sd_mount.c). The driver as in the Release build:
# NDEBUG, and its debug lines compiled in for sdstat.c's counters. Its `<< 24` of a byte with the top
# bit set, the OCR's in every started card, is upstream's: that one check of UBSan is off.
if (TARGET wolfcrypt_host)
    set(SD_MOUNT_DRIVER ${SDCARD_SPI_C} ${SDCARD_DIR}/sd_driver/SPI/sd_spi.c
        ${SDCARD_DIR}/sd_driver/sd_card.c ${SDCARD_DIR}/sd_driver/sd_timeouts.c
        ${SDCARD_DIR}/src/crc.c)
    set_source_files_properties(${SDCARD_DIR}/sd_driver/sd_card.c PROPERTIES COMPILE_OPTIONS
        "-w;-funsigned-char")
    set(SD_MOUNT_TEST sd_mount/test_sd_mount.c sd_mount/stubs_generic.c
        ${SOS_ROOT}/src/files/sdcard_shred.c ${SOS_ROOT}/src/files/card_erase.c
        ${SOS_ROOT}/src/files/bounce.c
        ${SOS_ROOT}/src/core/loophold.c ${SOS_ROOT}/src/files/card_job.c ${SOS_ROOT}/src/core/runid.c ${SOS_ROOT}/src/core/core1.c
        ${SOS_ROOT}/src/core/meter.c ${SOS_ROOT}/src/files/sdcrypt.c ${SOS_ROOT}/src/files/cardid.c
        ${SOS_ROOT}/src/files/readahead.c ${SOS_ROOT}/src/files/sdstat.c
        ${SOS_ROOT}/src/files/sdfail.c
        ${SOS_ROOT}/src/core/countcheck.c ${SOS_ROOT}/src/fs/ext4_card.c ${SD_MOUNT_DRIVER})
    # Twice: an encrypted card's write buffer (CRYPT_SECTORS) has another size on the Plus 2 W.
    add_executable(test_sd_mount ${SD_MOUNT_TEST} ${SOS_ROOT}/src/files/sdcard.c)
    add_executable(test_sd_mount_plus2 ${SD_MOUNT_TEST} sd_mount/sdcard_plus2.c)
    foreach(t test_sd_mount test_sd_mount_plus2)
        target_include_directories(${t} PRIVATE sd_mount/stubs ${CMAKE_CURRENT_SOURCE_DIR}
            ${SOS_ROOT}/src)
        target_include_directories(${t} SYSTEM PRIVATE ${SDCARD_DIR}/include
            ${SDCARD_DIR}/sd_driver ${SDCARD_DIR}/sd_driver/SPI)
        target_link_libraries(${t} PRIVATE sos_ext4_host wolfcrypt_host)
        target_compile_definitions(${t} PRIVATE NDEBUG USE_DBG_PRINTF=1 SOS_WATCHDOG_MS=8000
            SD_ERASE_BUSY_LIMIT_MS=60000u)
        target_compile_options(${t} PRIVATE -funsigned-char -fno-sanitize=shift)
    endforeach()
    target_compile_definitions(test_sd_mount PRIVATE TEST_CRYPT_SECTORS=4)
    target_compile_definitions(test_sd_mount_plus2 PRIVATE TEST_CRYPT_SECTORS=8)
    foreach(case a_good_card_mounts_in_milliseconds
        an_encrypted_card_mounts_in_milliseconds
        no_data_at_boot
        no_data_at_the_retry_is_quiet_and_a_later_one_mounts
        an_encrypted_card_is_known_again_once_it_answers
        the_retries_of_a_failed_card_are_short
        a_short_retry_mounts_a_plain_card
        a_short_retry_mounts_an_encrypted_card
        a_short_retry_does_not_cut_a_recovery
        a_short_retry_gives_the_owners_step_the_whole_time
        a_slow_card_mounts_within_ten_minutes
        sd_mount_by_hand_has_the_whole_time
        after_an_empty_socket_a_retry_has_the_whole_time
        a_slow_card_taken_out_is_no_card
        no_data_when_put_in
        sector_0_of_a_plain_card
        sector_0_of_an_encrypted_card
        no_data_and_no_stop
        busy_for_good_after_a_read
        do_held_low_from_the_start
        no_answer_at_all
        everything_1900_ms_late
        everything_300_ms_late_mounts
        a_long_recovery_is_not_cut
        a_long_recovery_with_stalls_is_not_cut
        the_card_dies_in_the_owners_step
        a_job_on_the_volume_of_a_failed_card_is_refused_in_time
        a_raw_job_on_a_failed_card_begins_in_time
        another_card_put_in_after_a_failed_one_mounts
        a_recovery_that_meets_a_bad_block
        a_short_wait_does_not_cut_an_open_write
        a_short_wait_after_a_write_that_never_ends
        a_short_wait_on_a_card_that_sends_no_data
        a_short_wait_on_a_card_busy_for_good
        a_pass_of_reads_without_data
        a_pass_of_reads_without_data_late_in_the_pass
        a_pass_on_a_card_busy_for_good
        the_first_bad_read_of_a_pass_has_all_its_tries
        what_fails_is_not_excused the_cards_time_is_in_the_held_line a_long_command_keeps_its_time
        core_1_has_no_limit
        a_long_command_on_a_card_that_stalls
        a_card_that_says_so_is_not_waited_for
        a_card_slow_to_say_so
        a_slow_card_is_not_cut
        a_bad_place_is_logged_once
        a_refused_format_leaves_a_plain_card
        a_refused_format_leaves_an_encrypted_card
        a_format_with_erase_leaves_nothing_on_a_plain_card
        a_format_with_erase_leaves_nothing_on_an_encrypted_card
        a_format_without_erase_leaves_old_data
        a_format_is_refused_when_the_erase_did_nothing
        a_format_is_refused_when_the_erase_left_data
        a_format_with_erase_needs_an_erase_command
        a_format_says_where_the_card_stopped
        a_job_has_its_own_first_failure
        a_question_leaves_the_card_to_others
        a_question_answered_no_starts_nothing
        a_question_whose_session_ends
        a_refusal_with_card_detect
        a_question_is_for_the_card_it_was_asked_about
        a_question_is_too_old_for_the_same_card
        a_question_about_a_card_mounted_since
        sd_mount_looks_at_a_refused_card_again
        an_erase_that_never_ends_asks_for_the_power
        a_format_names_the_write_that_ended_it
        a_retry_keeps_the_first_failure
        a_card_taken_out_keeps_its_first_failure
        failed_writes_are_said_together
        a_format_stops_when_an_erase_is_refused
        a_format_stops_when_an_erase_is_late
        a_format_stops_at_a_sector_it_cannot_read
        a_format_stops_at_a_config_reset
        a_format_stops_at_a_config_reset_in_the_last_piece
        a_cancelled_format_of_a_plain_card_goes_on
        a_cancelled_format_of_an_encrypted_card_goes_on
        a_cancelled_format_with_erase_goes_on
        a_format_cancelled_as_it_ends_gives_the_card_back
        a_cancelled_format_that_fails_gives_the_card_back
        a_format_without_memory_leaves_the_card
        a_format_without_memory_leaves_a_card_unmounted_by_hand
        a_format_of_a_card_that_stops_answering_leaves_it
        a_format_of_a_card_that_stops_answering_leaves_it_unmounted_by_hand
        psram_goes_through_sram_on_a_plain_card
        psram_goes_through_sram_on_an_encrypted_card
        an_encrypted_cards_buffer_has_the_boards_size
        an_encrypted_write_of_any_length_is_one_command
        a_long_encrypted_write_is_one_command
        a_constant_goes_through_sram_on_a_plain_card
        shred_takes_a_mounted_encrypted_card
        shred_erases_a_card
        shred_full_overwrites_first
        shred_says_what_an_erase_left
        shred_waits_for_a_busy_card
        shred_without_a_card_or_an_erase)
        add_test(NAME sd_mount_${case} COMMAND test_sd_mount ${case})
        if (case MATCHES "encrypted|format|psram|refus|shred_(takes|erases)")     # with an encrypted card
            add_test(NAME sd_mount_plus2_${case} COMMAND test_sd_mount_plus2 ${case})
        endif()
    endforeach()

    # A mounted card with one bad block: the log writer over the file layer, lwext4 and the driver
    # (tests/sd_mount/test_sd_badblock.c).
    add_executable(test_sd_badblock sd_mount/test_sd_badblock.c ${SOS_ROOT}/src/core/logfile.c
        ${SOS_ROOT}/src/core/logfile_fat.c ${SOS_ROOT}/src/core/log.c ${SOS_ROOT}/src/core/loopwake.c
        ${SOS_ROOT}/src/files/path.c ${SOS_ROOT}/src/fs/fs.c ${SOS_ROOT}/src/fs/fs_table.c
        ${SOS_ROOT}/src/fs/fs_ext4.c ${SD_MOUNT_DRIVER})
    target_include_directories(test_sd_badblock PRIVATE sd_mount/stubs ${CMAKE_CURRENT_SOURCE_DIR}
        ${SOS_ROOT}/src)
    target_include_directories(test_sd_badblock SYSTEM PRIVATE ${SDCARD_DIR}/include
        ${SDCARD_DIR}/sd_driver ${SDCARD_DIR}/sd_driver/SPI)
    target_link_libraries(test_sd_badblock PRIVATE sos_ext4_host)
    target_compile_definitions(test_sd_badblock PRIVATE NDEBUG SOS_WATCHDOG_MS=8000)
    target_compile_options(test_sd_badblock PRIVATE -funsigned-char -fno-sanitize=shift)
    foreach(case no_data an_error_at_once busy_for_good)
        add_test(NAME sd_badblock_${case} COMMAND test_sd_badblock ${case})
    endforeach()
endif()

# fs_ext4_cuts_staged stays unlabelled: one power-cut sweep runs on every change. The last three
# are the longest suites over ext4 without their sweeps.
sos_sweep("^ext4_cuts_4k_" "^ext4_journal_nomem$" "^fs_ext4_cuts_staged_"
    "^fs_ext4_cuts_(appends|rewrites|replaces|soak)" "^stage_ext4_replace_cuts$"
    "^fs_ext4(_part_[0-9]+)?$" "^fs_ext4_(small_)?(grouped_)?failures$" "^stage_ext4$")

# Nothing is compiled before the libraries' pins are checked against the ones CMake resolved
# their trees from (cmake/deps.cmake).
if (TARGET sos_deps_pins)
    get_property(all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(t ${all_targets})
        if (NOT t STREQUAL "sos_deps_pins")
            add_dependencies(${t} sos_deps_pins)
        endif()
    endforeach()
endif()
