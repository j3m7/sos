cmake_minimum_required(VERSION 3.13)

# Board/platform must be set before the SDK is imported.
set(PICO_BOARD pico2_w CACHE STRING "Board type")
set(PICO_PLATFORM rp2350-arm-s CACHE STRING "Target platform")

# --- Per-machine settings (optional) --------------------------------------------
# local.cmake: dependency paths and build options for this machine, read before the SDK is
# imported so that it can name the SDK too (PICO_SDK_PATH; tools/worktree.sh writes one that
# does). The firmware image holds no device configuration: a board is set up on its console
# ('setup') or with the `provision` target below.
#
# The signing key (SOS_SIGN_KEY, see "Signed builds" below) given on the command line wins over
# local.cmake: -DSOS_SIGN_KEY=<key> for this build directory, or -DSOS_SIGN_KEY=none for an
# unsigned image. local.cmake's set() would otherwise hide the command line's value, and a
# build made "with the other key" would silently be signed with the usual one.
if (DEFINED CACHE{SOS_SIGN_KEY})
    set(SOS_SIGN_KEY_FROM_COMMAND_LINE "$CACHE{SOS_SIGN_KEY}")
    set(SOS_SIGN_KEY_ON_COMMAND_LINE TRUE)
endif()
include(${CMAKE_CURRENT_SOURCE_DIR}/local.cmake OPTIONAL)
if (SOS_SIGN_KEY_ON_COMMAND_LINE)
    set(SOS_SIGN_KEY "${SOS_SIGN_KEY_FROM_COMMAND_LINE}")
endif()

# The Pico SDK is located by pico_sdk_import.cmake: PICO_SDK_PATH (local.cmake, -D or the
# environment, in that order), or PICO_SDK_FETCH_FROM_GIT=ON to download it. SOS is built and
# tested with SOS_PICO_SDK_TESTED (CI pins its commit: .github/actions/setup/action.yml): a
# download with no tag given fetches that release, not the SDK's own default (master), and
# another version builds with a warning (#501).
set(SOS_PICO_SDK_TESTED "2.3.1")
# The tag is a STRING: pico_sdk_import.cmake caches it as a FILEPATH, and CMake makes a FILEPATH
# given untyped on the command line (-DPICO_SDK_FETCH_FROM_GIT_TAG=2.3.1) into an absolute path
# (<build dir>/2.3.1), which no git tag matches. Declared first, the import's FILEPATH is a no-op.
set(PICO_SDK_FETCH_FROM_GIT_TAG "${PICO_SDK_FETCH_FROM_GIT_TAG}" CACHE STRING
    "Pico SDK tag to download with PICO_SDK_FETCH_FROM_GIT (default: SOS_PICO_SDK_TESTED)")
if ((PICO_SDK_FETCH_FROM_GIT OR "$ENV{PICO_SDK_FETCH_FROM_GIT}") AND NOT PICO_SDK_FETCH_FROM_GIT_TAG
        AND NOT DEFINED ENV{PICO_SDK_FETCH_FROM_GIT_TAG})
    set(PICO_SDK_FETCH_FROM_GIT_TAG "${SOS_PICO_SDK_TESTED}")
    message(STATUS "SOS: downloading Pico SDK ${SOS_PICO_SDK_TESTED} (PICO_SDK_FETCH_FROM_GIT_TAG)")
endif()
include(pico_sdk_import.cmake)

include(cmake/ccache.cmake)           # before project(): every target compiles through ccache
project(sos C CXX ASM)
# Release builds are -O2, not CMake's default -O3. On dev-1 -O2 measured 14 % smaller with
# nothing a user waits on any slower (fetch, tar x, rm -r, the longest pass; gunzip at most
# ~5 %). The user chose it for v0.1.0-rc.2. Set here, after project() has filled in the
# defaults, so every Release build gets it: the release preset, features.sh's *-release
# combinations and tools/release/build.sh's plus2w image, which comes from a preset of its
# own. FORCE also replaces a stale -O3 in an existing build directory,
# and overrides a -DCMAKE_C_FLAGS_RELEASE given on the command line (edit here to change it).
# MinSizeRel stays -Os.
foreach(lang C CXX)
    set(CMAKE_${lang}_FLAGS_RELEASE "-g -O2 -DNDEBUG" CACHE STRING
        "Release flags: -O2 (CMakeLists.txt says why)" FORCE)
endforeach()
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/pico-sdk-version.cmake)
sos_check_pico_sdk_version("${PICO_SDK_VERSION_STRING}" "${SOS_PICO_SDK_TESTED}")

pico_sdk_init()

# --- The target and its options (docs/design/build-targets.md) ---------------------------------
# The supported boards and carriers (§3, board-plus2w.md §3.1): any other PICO_BOARD or
# SOS_CARRIER is refused here. The carrier decides SOS_HAVE_FILES, which the options read.
include(cmake/board.cmake)
# SOS_FEATURE_<NAME> options: cmake/features.cmake lists them; `just features` builds the
# combinations worth checking.
include(cmake/features.cmake)

# --- The libraries taken as submodules: wolfSSL, wolfSSH, Lua, zlib -----------------------------
# cmake/deps.cmake sets WOLFSSL_ROOT, WOLFSSH_ROOT, LUA_ROOT and ZLIB_ROOT: the submodules under
# lib/ by default; a tree named in local.cmake (or with -D / CMakeUserPresets.json), which must
# be at the commit this checkout pins; or, with SOS_DEPS_DIR, a tree outside the checkout that
# follows the pin by itself.
include(cmake/deps.cmake)
foreach(check "WOLFSSL_ROOT;wolfssl/ssl.h" "WOLFSSH_ROOT;wolfssh/ssh.h")
    list(GET check 0 dir)
    list(GET check 1 header)
    if (NOT EXISTS "${${dir}}/${header}")
        message(FATAL_ERROR "${dir} (${${dir}}) is empty or missing. "
            "Run 'git submodule update --init', or set SOS_DEPS_DIR in local.cmake "
            "(docs/development.md, \"Dependencies outside the repository\").")
    endif()
endforeach()

# microSD driver (lib/sdcard): a copy of the part of carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico
# that SOS builds, with SOS's changes made in place (docs/design/sd-vendor.md; the copy's
# UPSTREAM and SOS-CHANGES.md). SOS's slot is on SPI (src/files/sdcard.c), so only what that
# needs is here: not the SDIO driver and its PIO program, not the library's crash handler
# (src/core/fault.c takes the fault vector itself), and not FatFs or its glue (ext4.md §17,
# step 6). The one name the rest still refers to is in src/files/sd_stubs.c.
set(SDCARD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/lib/sdcard)
add_library(no-OS-FatFS-SD-SDIO-SPI-RPi-Pico INTERFACE)
target_compile_definitions(no-OS-FatFS-SD-SDIO-SPI-RPi-Pico INTERFACE
    PICO_MAX_SHARED_IRQ_HANDLERS=8u
)
set(SDCARD_SPI_C ${SDCARD_DIR}/sd_driver/SPI/sd_card_spi.c)
set(SDCARD_SOURCES
    ${SDCARD_DIR}/sd_driver/sd_card.c
    ${SDCARD_DIR}/sd_driver/sd_timeouts.c
    ${SDCARD_DIR}/sd_driver/SPI/my_spi.c
    ${SDCARD_SPI_C}
    ${SDCARD_DIR}/sd_driver/SPI/sd_spi.c
    ${SDCARD_DIR}/src/crc.c
    ${SDCARD_DIR}/src/my_debug.c
    ${SDCARD_DIR}/src/util.c
)
target_sources(no-OS-FatFS-SD-SDIO-SPI-RPi-Pico INTERFACE ${SDCARD_SOURCES})
# SYSTEM: third-party headers, kept out of SOS's warnings (cmake/warnings.cmake).
target_include_directories(no-OS-FatFS-SD-SDIO-SPI-RPi-Pico SYSTEM INTERFACE
    ${SDCARD_DIR}/sd_driver
    ${SDCARD_DIR}/include
)
# The `sd-bus` health check counts the driver's retried errors (docs/design/health.md §9.9): its
# debug lines are compiled in for sd_card_spi.c alone, so no other library file starts printing,
# and src/files/sdstat.c's debug_message_printf() counts each by the function it comes from and
# prints nothing.
set_property(SOURCE ${SDCARD_SPI_C} APPEND PROPERTY
    COMPILE_DEFINITIONS USE_DBG_PRINTF=1)
target_link_libraries(no-OS-FatFS-SD-SDIO-SPI-RPi-Pico INTERFACE
    hardware_dma
    hardware_pio
    hardware_spi
    pico_aon_timer
    pico_stdlib
    cmsis_core
)

# Lua 5.5 (LUA_ROOT: cmake/deps.cmake, above), run on core 1 by src/lua/lua_core1.c.
if (NOT EXISTS "${LUA_ROOT}/lua.h")
    message(FATAL_ERROR "LUA_ROOT (${LUA_ROOT}) is empty or missing. "
        "Run 'git submodule update --init', or set SOS_DEPS_DIR in local.cmake "
        "(docs/development.md, \"Dependencies outside the repository\").")
endif()
# The core and the safe libraries only: no io, os or debug, and no linit.c (src/lua/lua_core1.c opens the
# libraries itself). Three files are SOS's own: lstrlib.c is a copy with a stop check in the pattern
# matcher (#483, src/lua/patches/lstrlib-tick.patch); src/lua/lua_package.c has what is used of loadlib.c;
# and src/lua/lua_bytecode.c stands in for ldump.c and lundump.c, as SOS loads text only.
include(cmake/lua-copies.cmake)
sos_check_lua_copies()
set(LUA_SOURCES)
foreach(f lapi lcode lctype ldebug ldo lfunc lgc llex lmem lobject lopcodes lparser
          lstate lstring ltable ltm lvm lzio
          lauxlib lbaselib lcorolib lmathlib ltablib lutf8lib)
    list(APPEND LUA_SOURCES ${LUA_ROOT}/${f}.c)
endforeach()
list(APPEND LUA_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/lua/lstrlib_sos.c)
# Lua formats floats with snprintf("%.15g"), and "%.17g" when that doesn't read back as the same
# number; the SDK's lightweight printf (which SOS's own code uses) prints doubles with ~10 digits
# and trailing zeros, so Lua uses the C library's. sos.json.encode gets a number's text from Lua
# (lua_numbertocstring), so it writes what tostring does.
# It runs on a state of the script's own (src/lua/lua_fp.h, docs/design/lua-arena.md §5.3).
set_source_files_properties(${LUA_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/lua/lua_port.h;-Dsnprintf=sos_lua_snprintf")
# lcorolib.c's resume and close go through lua_core1.c, which keeps the running thread for the
# stop check's tick (#1431, lua_port.h).
set_source_files_properties(${LUA_ROOT}/lcorolib.c PROPERTIES COMPILE_DEFINITIONS SOS_LUA_COROLIB)
# lbaselib.c's dofile and loadfile, which lua_core1.c takes away, don't bring luaL_loadfilex() (lua_port.h).
set_source_files_properties(${LUA_ROOT}/lbaselib.c PROPERTIES COMPILE_DEFINITIONS SOS_LUA_BASELIB)
# The loops of ltablib.c check for a stop (src/lua/lua_libtick.h).
set_property(SOURCE ${LUA_ROOT}/ltablib.c APPEND PROPERTY COMPILE_OPTIONS
    "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/lua/lua_libtick.h")

# zlib (lib/zlib by default; cmake/zlib.cmake): gunzip and zcat (src/files/gz.c), gzip
# (src/files/gzw.c).
include(cmake/zlib.cmake)
add_library(zlib INTERFACE)
target_sources(zlib INTERFACE ${ZLIB_SOURCES})
target_compile_definitions(zlib INTERFACE ${ZLIB_DEFINITIONS})
target_include_directories(zlib SYSTEM INTERFACE ${ZLIB_ROOT})    # third-party: no SOS warnings

include(cmake/wolfssl_pico.cmake)
include(cmake/wolfssh_pico.cmake)
# AES: wolfSSL's Thumb-2 assembly, the inline-assembly version (thumb2-aes-asm_c.c; issue #59),
# about 60% faster than the C code for encrypted SD cards. On the Plus 2 W what it does for every block
# runs from RAM, tables included (config/ld/plus2w/, docs/design/code-placement.md §2); on a Pico 2 W all of
# it stays in flash, where the XIP cache holds it. Only the files below get WOLFSSL_ARMASM: globally it would switch
# SHA-2, SHA-3, ChaCha, Poly1305 and ML-KEM to assembly too, each with its own assembly file to
# build and measure. WOLFSSL_ARMASM turns on WOLFSSL_USE_ALIGN, which changes struct Aes, so
# config/user_settings.h defines that for every file: with it on aes.c only, the first SSH login
# corrupted the heap.
set(SOS_ARMASM_DEFS "WOLFSSL_ARMASM;WOLFSSL_ARMASM_THUMB2;WOLFSSL_ARMASM_INLINE;WOLFSSL_ARMASM_NO_HW_CRYPTO;WOLFSSL_ARMASM_NO_NEON")
set(SOS_AES_ASM_SRC ${WOLFSSL_ROOT}/wolfcrypt/src/port/arm/thumb2-aes-asm_c.c)
set_source_files_properties(${WOLFSSL_ROOT}/wolfcrypt/src/aes.c ${SOS_AES_ASM_SRC} PROPERTIES
    COMPILE_DEFINITIONS "${SOS_ARMASM_DEFS}")
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    # In every build: with -Og or -Os XTS calls helpers of aes.c for each block, and those are in flash.
    set_source_files_properties(${WOLFSSL_ROOT}/wolfcrypt/src/aes.c ${SOS_AES_ASM_SRC} PROPERTIES COMPILE_OPTIONS -O2)
endif()
# X25519 and Ed25519: the Thumb-2 field arithmetic (thumb2-curve25519_c.c; #219) in place of
# fe_operations.c's C code: X25519 took 29 ms of a TLS handshake on the C code. Every file that
# picks its field code by WOLFSSL_ARMASM gets it: curve25519.c and ge_operations.c call the
# assembly, fe_operations.c then builds nothing (with the C code too, its fe_* would clash with
# the assembly's), ed25519.c to match. Curve25519 blinding (C code only) is off for every file,
# as it changes curve25519_key: see NO_CURVE25519_BLINDING in config/user_settings.h.
set(SOS_CURVE25519_ASM_SRC ${WOLFSSL_ROOT}/wolfcrypt/src/port/arm/thumb2-curve25519_c.c)
set_source_files_properties(${WOLFSSL_ROOT}/wolfcrypt/src/curve25519.c
    ${WOLFSSL_ROOT}/wolfcrypt/src/ed25519.c ${WOLFSSL_ROOT}/wolfcrypt/src/fe_operations.c
    ${WOLFSSL_ROOT}/wolfcrypt/src/ge_operations.c ${SOS_CURVE25519_ASM_SRC} PROPERTIES
    COMPILE_DEFINITIONS "${SOS_ARMASM_DEFS}")
# SHA-256's constants in SRAM (FLASH_QUALIFIER in config/user_settings.h).
set_source_files_properties(${WOLFSSL_ROOT}/wolfcrypt/src/sha256.c
    PROPERTIES COMPILE_DEFINITIONS SOS_WOLFCRYPT_TABLES_IN_RAM)

# --- SSH server (src/ssh/pico-sshd: copied from pico-sshd, see THIRD_PARTY.md) ---
# Its ring buffer is TLS's too (tls/tls.c), so it is a library of its own, which both link.
add_library(sos-ringbuffer INTERFACE)
target_include_directories(sos-ringbuffer INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src)       # core/heaptag.h
target_sources(sos-ringbuffer INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/ringbuffer.c)
add_library(sos-ssh INTERFACE)
target_sources(sos-ssh INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/server.c)
target_link_libraries(sos-ssh INTERFACE sos-ringbuffer pico_rand pico_aon_timer wolfssl wolfssh)
# These two files are built with SOS's warnings too (SOS_FIRMWARE_WARNINGS, set below, where they
# are given to SOS_SOURCES): the copied server is no longer upstream's, and it is the first code
# to see SSH traffic. -Wformat=2 checks each of the server's LOG_MSG() formats against its
# arguments, which go to the log module's vsnprintf as they are (#105).

# --- The libraries' reports counted by function (docs/design/health.md §9.9) --------------------
# Phase 6's counters count the SD card library's debug and error lines, and the CYW43 driver's
# warnings, by the name of the function they come from (src/core/countcheck_names.h). A library
# update that renames one of those functions, or adds or removes debug lines in sd_card_spi.c,
# stops the configuration here, so the list is looked at again instead of counting nothing.
if (NOT PICO_CYW43_DRIVER_PATH)
    set(PICO_CYW43_DRIVER_PATH ${PICO_SDK_PATH}/lib/cyw43-driver)
endif()
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/core/countcheck_names.h sos_count_names)
file(READ ${SDCARD_SPI_C} sos_sd_spi)
# A change to the file runs CMake again, so these checks see it (sos_patch_copy did this for the
# patched copy).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SDCARD_SPI_C})
function(sos_count_guard what names source where)
    string(REGEX MATCHALL "${what}\\(\"[a-z0-9_]+\"" found "${names}")
    if (NOT found)
        message(FATAL_ERROR "src/core/countcheck_names.h lists no ${what} entries")
    endif()
    foreach(entry ${found})
        string(REGEX REPLACE ".*\"([a-z0-9_]+)\"" "\\1" fn "${entry}")
        # A definition: the name, its parameters (no ';' or '{' among them), then the body.
        if (NOT source MATCHES "[ *]${fn}\\([^;{]*\\)[ \t\r\n]*{")
            message(FATAL_ERROR "${where} no longer defines ${fn}(), which the health counters "
                "count by name (src/core/countcheck_names.h, docs/design/health.md §9.9): review "
                "the list for this version of the library")
        endif()
    endforeach()
endfunction()
sos_count_guard(SD_FN "${sos_count_names}" "${sos_sd_spi}" "${SDCARD_SPI_C}")
string(REGEX MATCHALL "DBG_PRINTF\\(" sos_dbg_calls "${sos_sd_spi}")
list(LENGTH sos_dbg_calls sos_dbg_count)
string(REGEX MATCH "COUNTCHECK_SD_DBG_PRINTF_CALLS ([0-9]+)" _ "${sos_count_names}")
if (NOT sos_dbg_count EQUAL CMAKE_MATCH_1)
    message(FATAL_ERROR "sd_card_spi.c has ${sos_dbg_count} DBG_PRINTF( calls, not "
        "${CMAKE_MATCH_1}: the SD card library changed; review src/core/countcheck_names.h "
        "(docs/design/health.md §9.9) and update COUNTCHECK_SD_DBG_PRINTF_CALLS")
endif()
# The Wi-Fi driver's.
file(READ ${PICO_CYW43_DRIVER_PATH}/src/cyw43_ll.c sos_cyw43_ll)
file(READ ${PICO_CYW43_DRIVER_PATH}/src/cyw43_lwip.c sos_cyw43_lwip)
file(READ ${PICO_CYW43_DRIVER_PATH}/src/cyw43_config.h sos_cyw43_config)
sos_count_guard(WIFI_FN "${sos_count_names}" "${sos_cyw43_ll}${sos_cyw43_lwip}"
    "${PICO_CYW43_DRIVER_PATH}/src/cyw43_ll.c or cyw43_lwip.c")
foreach(hook CYW43_FAIL_FAST_CHECK CYW43_WARN CYW43_PRINTF)
    if (NOT sos_cyw43_config MATCHES "#ifndef ${hook}\n")
        message(FATAL_ERROR "the CYW43 driver no longer leaves ${hook} to its port "
            "(cyw43_config.h): config/cyw43_sos.h's hook wouldn't be used")
    endif()
endforeach()
# src/net/wifi.c reads two flags of the driver's join state, which the driver keeps to itself
# (KEY_WAIT_LINK and KEY_WAIT_KEYED there): a driver that changes them stops here.
file(READ ${PICO_CYW43_DRIVER_PATH}/src/cyw43_ctrl.c sos_cyw43_ctrl)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${PICO_CYW43_DRIVER_PATH}/src/cyw43_ctrl.c)
foreach(flag "WIFI_JOIN_STATE_LINK +\\(0x0400\\)" "WIFI_JOIN_STATE_KEYED +\\(0x0800\\)")
    if (NOT sos_cyw43_ctrl MATCHES "#define ${flag}")
        message(FATAL_ERROR "the CYW43 driver's join state flags changed (cyw43_ctrl.c, "
            "${flag}): review KEY_WAIT_LINK and KEY_WAIT_KEYED in src/net/wifi.c")
    endif()
endforeach()

# --- SOS firmware ------------------------------------------------------------
# One directory per subsystem; see src/README.md.
# The access point (its DHCP and DNS servers too), and forwarding between the two networks. Named one by
# one, with no $<...>: the flags below are set by file name.
set(SOS_SOURCES_AP)
if (SOS_FEATURE_AP)
    list(APPEND SOS_SOURCES_AP src/net/ap_channel.c src/net/ap_conf.c src/net/ap_dhcp.c src/net/ap_dns.c src/net/ap_refused.c src/net/dhcpd.c
        src/net/dns_local.c src/net/dnsd.c src/net/wifi_ap.c src/net/wifi_ap_cmd.c)
endif()
if (SOS_FEATURE_FORWARD)
    list(APPEND SOS_SOURCES_AP src/net/fw_pass.c src/net/dns_relay.c)
endif()
set(SOS_SOURCES
    src/main.c
    src/core/log.c
    src/core/config.c
    src/core/decimal.c
    src/core/settings.c
    src/core/setrec.c
    src/core/setrecords.c
    src/core/settab.c
    src/core/setstore.c
    src/core/flashslot.c
    src/core/rootsecret.c
    src/core/rootflash.c
    src/core/roototp.c
    src/core/rootsource.c
    src/core/failcount.c
    src/core/failflash.c
    src/core/flashop.c
    src/core/keyprov.c
    src/core/seal.c
    src/core/pwverify.c
    src/core/sudocheck.c
    src/core/random.c
    src/core/wdog.c
    src/core/load.c
    src/core/loophold.c
    src/core/loopwake.c
    src/core/meter.c
    src/core/fault.c
    src/core/stackmon.c
    src/core/stackguard.c
    src/core/nounwind.c
    src/core/heap.c
    src/core/heaptag.c
    src/core/version_text.c
    src/core/cryptoheap.c
    src/core/glitchdet.c
    src/core/resetwhy.c
    src/core/resetwhy_board.c
    src/core/history.c
    src/core/history_board.c
    src/core/board.c
    src/core/ledpat.c
    src/core/poweroff.c
    src/core/restart.c
    src/core/pwrbtn.c
    src/core/pwrbtn_board.c
    src/core/chipinfo.c
    src/core/sensors.c
    src/core/sensors_board.c
    src/core/health.c
    src/core/health_board.c
    src/core/trng_raw.c
    src/core/rngkeys.c
    src/core/rngmaster.c
    src/core/rngmaster_board.c
    src/core/hwtest.c
    src/core/clocks.c
    src/core/clocks_board.c
    src/core/statecheck.c
    src/core/statecheck_board.c
    src/core/bgcheck.c
    src/core/bgcheck_board.c
    src/core/core1.c
    src/core/runid.c
    src/core/core1_tick.c
    src/core/core1_wait.c
    src/core/core1_regions.c
    src/core/core1_mpu.c
    src/core/mpu.c
    src/core/dmaguard.c
    src/core/memguard.c
    src/core/memguard_plan.c
    src/core/core1_stoprule.c
    src/core/fault_rule.c
    src/core/core1_mem.c
    src/core/fullcheck.c
    src/core/fullcheck_board.c
    src/core/countcheck.c
    src/core/countcheck_board.c
    src/core/memtest.c
    src/core/heapwalk.c
    src/core/selftest.c
    src/core/logger.c
    src/core/bootkey.c
    src/core/slot.c
    src/core/slot_board.c
    src/core/otplock.c
    src/core/otpread.c
    src/core/consoleonly.c
    src/core/consoleonly_board.c
    src/shell/shell.c
    src/shell/update_cmd.c
    src/shell/pin_cmd.c
    src/shell/clear_cmd.c
    src/shell/ps_cmd.c
    src/shell/info_cmds.c
    src/script/script_rights.c
    src/shell/pin_board.c
    src/shell/console_cmd.c
    src/shell/console_board.c
    src/core/pins.c
    src/shell/keys.c
    src/shell/lineedit.c
    src/shell/shell_core.c
    src/shell/rights.c
    src/shell/record.c
    src/shell/sudo.c
    src/shell/question.c
    src/shell/health_job.c
    src/shell/fileform.c
    src/shell/options.c
    src/shell/pipe.c
    src/shell/words.c
    src/script/script_opts.c              # `lua`'s -p and -m, also cron's (every build: pure C)
    src/shell/cmdcheck.c
    src/shell/complete.c
    src/shell/console_hold.c
    src/shell/holdbuf.c
    src/shell/login.c
    src/shell/termtext.c
    src/shell/charwidth.c
    src/shell/progline.c
    src/files/bigjob.c
    src/files/sha256hw.c
    src/time/rtc.c
    src/time/timeconv.c
    src/time/datefmt.c
    src/time/timetrust.c
    src/time/timesync.c
    src/time/time_cmd.c
    src/time/tzrule.c
    src/time/tzshow.c
    src/time/tzzone.c
    src/net/net_settings.c
    ${SOS_SOURCES_AP}
    src/net/wifi.c
    src/net/wifi_cmd.c
    src/net/wifistat.c
    src/net/netrand.c
    src/net/fw.c
    src/net/fw_cmd.c
    src/net/fw_in.c
    src/net/fw_live.c
    src/net/prefix.c
    src/net/net_change.c
    src/net/net_trial.c
    src/net/route.c
    src/net/route_cmd.c
    src/net/route_out.c
    src/net/rxpool.c
    src/net/net_check.c
    src/net/wifi_pick.c
    src/net/dhcp_again.c
    src/net/wifi_addrask.c
    src/net/wifi_keywait.c
    src/net/wifi_psk.c
    src/net/wifi_sec.c
    src/net/wifi_names.c
    src/net/ping.c
    src/net/resolve.c
    src/net/dns_stats.c
    src/net/dns_msg.c
    src/net/dns_servers.c
    src/net/dns_wifi.c
    src/net/ping_msg.c
    src/tls/tls.c
    src/tls/tls_errtext.c
    src/tls/tls_versions.c
    src/tls/tls_cmd.c
    src/tls/tls_admit.c
    src/tls/tls_roots.c
    src/tls/trust.c
    src/net/fetch.c
    src/net/fetchline.c
    src/net/http.c
    src/net/http_msg.c
    src/time/nts.c
    src/time/nts_ke.c
    src/time/nts_ntp.c
    src/ssh/sshd.c
    src/ssh/detach.c
    src/ssh/ssh_login.c
    src/ssh/ssh_cmd.c
    src/ssh/group_cmd.c
    src/ssh/hostkey.c
    src/ssh/hostkey_check.c
    src/ssh/sshc.c
    src/ssh/sshc_cmd.c
    src/ssh/sshc_key.c
    src/ssh/sshc_known.c
    src/ssh/sshc_run.c
    src/ssh/sshc_shell.c
    src/ssh/sshc_target.c
    src/ssh/sshc_term.c
    src/chat/chat.c
    src/edit/fshost.c
    src/edit/fsterm.c
    src/edit/pager.c
    src/edit/prompt.c
    src/edit/screen.c
    src/edit/view.c
    src/edit/watch.c
    src/edit/watch_frame.c
)
# FILES (the card, from the carrier: cmake/board.cmake): the card, its file system and what
# needs files, added when the target has one.
set(SOS_SOURCES_FILES
    src/core/logfile.c
    src/core/logfile_board.c
    src/core/logfile_fat.c
    src/shell/script.c
    src/shell/byname.c
    src/files/sd_stubs.c
    src/files/sdcard.c
    src/files/card_erase.c          # a whole card erased: sd format erase, shred
    src/files/card_job.c            # the card-job frame on core 1 (card-jobs.md §5)
    src/files/scan.c                #   sd scan's reading and judging, and its command:
    src/files/sd_scan.c
    src/files/probe.c               #   sd probe's writing, reading and judging, and its command:
    src/files/sd_probe.c
    src/files/trim.c                #   sd trim's free map and erase loop, and its command:
    src/files/sd_trim.c
    src/files/fscheck.c           #   sd check's reading and judging, and its command:
    src/files/sd_check.c
    src/files/bench.c               #   sd bench's patterns, timing and results, and its command:
    src/files/sd_bench.c
    src/files/cardhealth.c          #   sd health's dump and vendor decoders, and its command:
    src/files/vendor_read.c         #   its hold's read and the words for its outcomes
    src/files/sd_health.c
    src/fs/fs.c                     # the file layer (src/fs/README.md); its ext4 backend below
    src/fs/fs_table.c               #   the open-file table
    src/fs/fs_gets.c
    src/files/sdfail.c
    src/files/sdstat.c
    src/files/card_check.c
    src/files/files.c
    src/files/ls.c
    src/files/readahead.c
    src/files/script_fs.c
    src/files/byname_fs.c
    src/cron/cron.c
    src/cron/cron_sched.c
    src/cron/cron_board.c
    src/cron/cron_file.c
    src/files/rm.c
    src/files/rm_cwd.c
    src/files/du.c
    src/files/find.c
    src/files/cmp.c
    src/files/modes.c
    src/files/tail.c
    src/files/motd.c
    src/files/glob_fs.c
    src/files/walk.c
    src/files/stage.c
    src/files/untrusted.c
    src/files/untrusted_warn.c
    src/files/owners.c              # whose the card is, the repair, the homes (permissions.md §6)
    src/files/samepath.c
    src/files/path.c                # path resolution: only the card's commands call it (#1097)
    src/files/sums.c
    src/files/sums_parse.c
    src/files/verify.c              # with the rest of docs/design/signing.md, in every build with a card
    src/files/sign.c
    src/files/signkey.c
    src/files/imgread.c
    src/files/keyload.c
    src/core/keyfile.c
    src/core/k1key.c
    src/core/k256.c
    src/core/updimg.c
    src/core/updrules.c
    src/core/updboard.c
    src/core/updtrust.c
    src/files/sdcrypt.c
    src/files/cardkey.c
    src/files/cardid.c
    src/tls/certstore.c
    src/tls/certadd.c
    src/core/mailkey.c                          # what seals users' SSH keys and secrets
    src/ssh/sftp_fs.c
    src/ssh/sftpc.c
    src/ssh/sftpc_cmd.c
    src/ssh/sshc_files.c
    src/ssh/sshc_keybase.c
    src/edit/edit.c
    src/edit/fsedit.c
    src/man/man.c
    src/man/man_topic.c
    src/pkg/pkgcmd.c
    src/pkg/pkgarea.c
    src/pkg/pkgfile.c
    src/pkg/pkgkeys.c
    src/pkg/pkgpack.c
    src/pkg/pkgplan.c
    src/pkg/pkgrecipe.c
    src/pkg/sshsig.c
    src/pkg/opensshkey.c
    src/pkg/bcryptkdf.c
    src/pkg/pkgsign.c
    src/files/gz.c
    src/files/unz.c
    src/files/unz_apart.c
    src/files/unz_pair.c
    src/files/gzip.c
    src/files/gzw.c
    src/files/extract.c
    src/files/tar.c
    src/files/tarread.c
    src/files/tar_create.c
    src/files/tar_parse.c
    src/files/unzip.c
    src/files/zip_parse.c
    src/files/tar_write.c
    # Used only by the card code above (man install, glob, the zone and root bundles, the
    # editor); utc_libc.c is SFTP's localtime_r/mktime (the wraps below).
    src/core/repo_url.c
    src/shell/glob.c
    src/shell/globexp.c
    src/time/utc_libc.c
    src/time/tzbundle.c
    src/tls/certbundle.c
    src/tls/certchain.c
    src/tls/certcheck.c
    src/edit/editor.c
)
# Each option's own files (cmake/features.cmake), added when it is on.
set(SOS_SOURCES_LUA
    src/script/script_host.c
    src/script/script_run.c
    src/script/script_net.c           # sos.wifi.scan, sos.net.resolve, sos.ping
    src/lua/lua_core1.c
    src/lua/lua_lang.c
    src/script/script_http_ask.c
    src/script/script_codec.c
    src/lua/lua_complete.c
    src/lua/lua_date.c
    src/lua/lua_os.c
    src/lua/lua_guard.c
    src/script/script_hash.c
    src/script/script_health.c
    src/script/script_health_table.c
    src/script/script_info.c
    src/script/script_mem.c
    src/script/script_runner.c
    src/script/script_core1.c
    src/lua/lua_info.c
    src/lua/lua_input.c
    src/lua/lua_screen.c
    src/lua/lua_json.c
    src/lua/lua_la.c            # sos.la
    src/lua/lua_sandbox.c
    src/lua/lua_libtick.c
    src/lua/lua_package.c
    src/lua/lua_bytecode.c
    src/lua/lua_script.c
    src/lua/lua_stdin.c
    src/lua/lua_headers.c
    src/lua/lua_mem.c
    src/lua/lua_inttext.c
    src/lua/lua_numeral.c
    src/lua/lua_seed.c
    src/lua/lua_repl.c
)
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    list(APPEND SOS_SOURCES_LUA src/lua/lua_fp.c src/lua/lua_fp_pool.c)
else()
    list(APPEND SOS_SOURCES_LUA src/lua/lua_fp_heap.c)
endif()
# HTTPD: the web server (docs/design/httpd.md).
set(SOS_SOURCES_HTTPD
    src/httpd/http_req.c
    src/httpd/httpd.c
    src/httpd/httpd_cmd.c
    src/httpd/httpd_conf.c
    src/httpd/httpd_conn.c
    src/httpd/httpd_file.c
    src/httpd/httpd_host.c
    src/httpd/httpd_list.c
    src/httpd/httpd_page.c
    src/httpd/httpd_path.c
    src/httpd/httpd_rules.c
    src/httpd/httpd_tcp.c
)
# WIREGUARD: the tunnel (docs/design/wireguard.md).
set(SOS_SOURCES_WIREGUARD
    src/net/wg.c
    src/net/wg_cmd.c
    src/net/wg_conf.c
    src/net/wg_file.c
    src/net/wg_if.c
    src/net/wg_proto.c
)
# NATIVE: programs compiled from C (docs/design/native.md §12).
set(SOS_SOURCES_NATIVE
    src/native/box_check.c
    src/native/load.c
    src/native/load_elf.c
    src/native/load_fix.c
    src/native/link_fix.c
    src/native/run_call.c
    src/native/run_core1.c
    src/native/run_host.c
    src/native/codeload.c
    src/shell/lslib_cmd.c
    src/shell/lslib_text.c
    src/core/parts.c
    src/core/parts_board.c
    src/files/filehash.c
    src/files/rootalone.c
    src/net/progconn.c              # a program's connections (docs/design/program-net.md), and
    src/core/secrets.c              # `secret`, whose secrets it may have sent on them
    src/make/makefile.c             # `make`, which starts the compiler
    src/make/make.c
    src/make/make_fs.c
)
# Programs that run from copies of their code in flash (#2153). The Plus 2 W only, whose flash has the room. Off until a run on a
# board has shown what it brings.
option(SOS_CODE_IN_FLASH "Programs' code is copied to flash and run from there (Plus 2 W)" OFF)
if (SOS_CODE_IN_FLASH)
    if (NOT SOS_BOARD_FAMILY STREQUAL "plus2" OR NOT SOS_FEATURE_NATIVE)
        message(FATAL_ERROR "SOS_CODE_IN_FLASH needs the Plus 2 W and SOS_FEATURE_NATIVE=ON")
    endif()
    list(APPEND SOS_SOURCES_NATIVE src/core/codearea.c src/core/codeflash.c src/native/codecopy.c src/shell/codecopy_cmd.c)
endif()
# PYTHON: MicroPython (docs/design/micropython.md). The interpreter and py_run.c are a library, below.
set(SOS_SOURCES_PYTHON
    src/python/py_core1.c
    src/python/py_lang.c
)
if (NOT SOS_FEATURE_LUA)
    list(APPEND SOS_SOURCES_NATIVE src/script/script_codec.c)
endif()
if (SOS_FEATURE_LUA OR SOS_FEATURE_NATIVE)       # the full screen of a script or a program
    list(APPEND SOS_SOURCES src/edit/taskscreen.c src/script/script_screen_view.c)
endif()
if (SOS_FEATURE_NATIVE OR SOS_FEATURE_PYTHON OR (SOS_HAVE_FILES AND SOS_FEATURE_LUA))
    list(APPEND SOS_SOURCES src/files/openfiles.c)       # a program's or a script's open files
endif()
if (SOS_HAVE_FILES)
    list(APPEND SOS_SOURCES_WIREGUARD src/net/wg_card.c)
endif()
if (SOS_HAVE_FILES)
    list(APPEND SOS_SOURCES ${SOS_SOURCES_FILES})
    if (SOS_FEATURE_LUA)
        list(APPEND SOS_SOURCES src/script/script_held.c     # a script's open file or directory
            src/lua/lua_file.c src/lua/lua_lfs.c)
    endif()
    if (SOS_FEATURE_LUA OR SOS_FEATURE_PYTHON)
        list(APPEND SOS_SOURCES src/script/script_files.c)   # the files a script keeps open
    endif()
    if (SOS_SLOTS)          # `update install`, `keep`, `back` and an installed image's trial
        list(APPEND SOS_SOURCES src/shell/update_install.c
            src/core/updwrite.c src/core/updback.c src/core/updrun.c
            src/core/updtrial.c)
    endif()
else()
    list(APPEND SOS_SOURCES src/ssh/sftp_none.c)   # the SFTP entry points pico-sshd calls
endif()
foreach(f ${SOS_FEATURES})
    if (SOS_FEATURE_${f})
        list(APPEND SOS_SOURCES ${SOS_SOURCES_${f}})
    endif()
endforeach()
# The box on core 1 (docs/design/script-box.md, docs/design/native.md): the switch into code without
# privilege and back, its checks, and the runner of a script's interpreter. Every Plus 2 W image:
# there a script runs in no other way. The Pico 2 W has no memory protection for it and none of this.
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    list(APPEND SOS_SOURCES
        src/core/core1_box.c
        src/core/core1_box_chip.c
        src/core/core1_box_frame.c
        src/core/core1_box_sau.c
        src/core/core1_clear.c
        src/core/core1_user.c
        src/core/core1_places.c
        src/core/core1_turns.c
        src/core/core1_user_plan.c)
endif()
# The commit being built (src/core/version.h), shown in the shell greeting and by `version`.
# Regenerated at every build rather than at configure time, so it follows checkouts and commits.
# SOS_DESCRIBE_TAG: a release build's tag (tools/release/build.sh --describe), recorded exactly;
# the build fails if the commit doesn't carry it (cmake/version.cmake).
set(SOS_DESCRIBE_TAG "" CACHE STRING "Release tag the build must be (empty: git describe)")
set(SOS_VERSION_C ${CMAKE_CURRENT_BINARY_DIR}/generated/sos_version.c)
add_custom_target(sos_version
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${SOS_VERSION_C}
            -DTAG=${SOS_DESCRIBE_TAG}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.cmake
    BYPRODUCTS ${SOS_VERSION_C}
    COMMENT "Recording the commit hash"
)
# The SHA-256 of the archive `man install` downloads, from this commit (#991): generated/
# sos_bundle_hashes.h.
include(cmake/bundle_hashes.cmake)
sos_bundle_hashes(${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_executable(sos ${SOS_SOURCES}
    ${SOS_VERSION_C}
)
add_dependencies(sos sos_version)
if (TARGET sos_deps_pins)       # nothing compiles before the pins are checked (cmake/deps.cmake)
    add_dependencies(sos sos_deps_pins)
endif()
sos_features_apply(sos)
sos_board_apply(sos)
# wolfSSH's wolfsftp.c, patched (cmake/wolfssh_patch.cmake), with SOS file functions
# (third-party warnings). With no card, src/ssh/sftp_none.c instead (below SOS_SOURCES_FILES).
if (SOS_HAVE_FILES)
    include(cmake/wolfssh_patch.cmake)
    sos_wolfsftp_patched(${WOLFSSH_ROOT})
    target_sources(sos PRIVATE src/ssh/sftp_wolf.c)
    set_property(SOURCE src/ssh/sftp_wolf.c APPEND PROPERTY COMPILE_DEFINITIONS
        SOS_WOLFSFTP_C="${SOS_WOLFSFTP_C}")
endif()
if (SOS_FEATURE_LUA)
    target_sources(sos PRIVATE ${LUA_SOURCES})
endif()
# wolfSSL's Thumb-2 AES (see above), linked last. Where its code lands in flash matters: listed
# before the Lua sources, encrypted SD card reads ran 16% slower (841 vs 1000 KB/s), from code
# competing for the same XIP cache lines. Re-measure with `sd test` after moving it.
target_sources(sos PRIVATE ${SOS_AES_ASM_SRC} ${SOS_CURVE25519_ASM_SRC})

# Warnings for our own code only (third-party sources are compiled into this target too).
# -Wstack-usage: any one function's frame over 1.5K, or unbounded (alloca), against an 8K core 0
# stack shared with interrupt handlers (core 1 gets CORE1_STACK bytes from the heap, in
# src/core/core1.h). The largest today are ~1K: two
# 512-byte path copies (path_is_protected), a file handle (sd test).
include(cmake/warnings.cmake)
set(SOS_FIRMWARE_WARNINGS ${SOS_WARNINGS} -Wstack-usage=1536)
set_source_files_properties(${SOS_SOURCES} PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
# sos.la repeats a Lua expression's arithmetic exactly: no multiply-add fused into one rounding.
set_property(SOURCE src/lua/lua_la.c APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
# The copied pico-sshd files come in through the sos-ssh and sos-ringbuffer interface libraries,
# not SOS_SOURCES. The property is per source file, so it holds whichever features link them.
set_source_files_properties(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/server.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/ringbuffer.c
    PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
# The SDK's stdatomic.h (via wolfSSL) tests #if PICO_RP2040, which isn't defined on RP2350:
# -Wundef flags it in every file that includes it. The SDK only tests it with #if, so 0 means
# what undefined did.
if (PICO_PLATFORM MATCHES "^rp2350")
    target_compile_definitions(sos PRIVATE PICO_RP2040=0)
endif()

# The Plus 2 W's PSRAM (docs/design/psram.md §2, §4.6): the SDK sets it up at boot, its size
# detected, and again after every flash operation; core/psheap puts the pool over it, with TLSF
# (lib/tlsf, lib/tlsf/README.sos.md: its own code, without SOS's warnings). The Pico 2 W has
# none and builds none of this: heaptag.c reaches the pool through weak symbols, which are NULL
# there, so every HEAP_BULK request goes to SRAM.
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    set(SOS_PSRAM_SOURCES src/core/psheap.c src/core/psheap_board.c lib/tlsf/tlsf.c
        src/core/psramcheck.c src/core/psramcheck_board.c)     # psramcheck: health, §9
    target_sources(sos PRIVATE ${SOS_PSRAM_SOURCES})
    set_source_files_properties(src/core/psheap.c src/core/psheap_board.c src/core/psramcheck.c
        src/core/psramcheck_board.c PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
    target_include_directories(sos PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lib/tlsf)
    target_link_libraries(sos hardware_psram)
    # Ask the chip its size (its ID read) rather than trust the board header's 8 MB: a board whose
    # PSRAM doesn't answer gets no pool (§2), and every HEAP_BULK request goes to SRAM.
    target_compile_definitions(sos PRIVATE PICO_AUTO_DETECT_PSRAM_SIZE=1)
endif()

target_include_directories(sos PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src             # "subsystem/header.h"
    ${LUA_ROOT}
    ${CMAKE_CURRENT_SOURCE_DIR}/config          # lwipopts.h, user_settings.h
    ${CMAKE_CURRENT_BINARY_DIR}/generated       # sos_config.h, sos_bundle_hashes.h
)

# Core 0 stack: the two 4K scratch banks, SCRATCH_X and SCRATCH_Y (config/ld/*.incl, #787), so
# all of main RAM is heap. Measured peak is ~3.2K during an SSH login (`mem` shows it); the rest is
# headroom for TLS and future work. Interrupt handlers, including lwIP/cyw43 processing, use this
# stack. The size is the banks' and can't change: the linker script asserts it too.
set(SOS_CORE0_STACK_SIZE 0x2000 CACHE STRING
    "Core 0 stack size in bytes (the scratch banks: 0x2000)")
if (NOT SOS_CORE0_STACK_SIZE EQUAL 8192)
    message(FATAL_ERROR "SOS_CORE0_STACK_SIZE is ${SOS_CORE0_STACK_SIZE}: core 0's stack is the "
        "two scratch banks, 0x2000 bytes (config/ld/memory_ram.incl)")
endif()
# Concurrent SSH sessions. An idle shell session holds ~27 KB of heap (its buffers, wolfSSH's
# session and channel, the shell), an idle SFTP one ~36 KB, up to ~73 KB while it transfers.
# How many there are at once, by board: src/ssh/ssh_limits.h.
# A session's receive windows until it is known to be SFTP, which then grows them (TCP to
# PICO_SSHD_TCP_WND, config/lwipopts.h; SSH to DEFAULT_WINDOW_SZ, config/user_settings.h). A
# shell keeps these for its life, and each costs that much heap: the TCP one in rb_tcp_in, the
# SSH one in wolfSSH's channel buffer (src/ssh/pico-sshd/include/pico-sshd.h).
set(SOS_SSH_TCP_WND_INITIAL_SEGS 2 CACHE STRING
    "A shell session's TCP receive window, in segments (TCP_MSS)")
set(SOS_SSH_WND_INITIAL 4096 CACHE STRING "A shell session's SSH channel window, in bytes")
# From one segment to the SFTP window (8, config/lwipopts.h); from the largest packet (4 KB) to
# the SFTP window (16 KB, config/user_settings.h).
if (NOT SOS_SSH_TCP_WND_INITIAL_SEGS MATCHES "^[1-8]$")
    message(FATAL_ERROR "SOS_SSH_TCP_WND_INITIAL_SEGS must be 1 to 8, not "
        "'${SOS_SSH_TCP_WND_INITIAL_SEGS}'")
endif()
if (NOT SOS_SSH_WND_INITIAL MATCHES "^[0-9]+$" OR SOS_SSH_WND_INITIAL LESS 4096 OR
        SOS_SSH_WND_INITIAL GREATER 16384)
    message(FATAL_ERROR "SOS_SSH_WND_INITIAL must be 4096 to 16384, not '${SOS_SSH_WND_INITIAL}'")
endif()
# Hardware watchdog: the main loop must come round within this time or the chip resets.
# 0 disables it. RP2350 maximum is 16777 ms. The `ssh` command shows the longest SSH work step.
set(SOS_WATCHDOG_MS 8000 CACHE STRING "Watchdog timeout in ms (0 = off)")
set(SOS_CONSOLE_IDLE_LOCK_MIN 10 CACHE STRING
    "Minutes without a key typed after which an open console locks itself (0 = never)")
# Default NTS server (authenticated time), until one is set on the device with `timectl server`.
# Its certificate chain must end at a root the board trusts: one approved on its card, or, in a
# build without a card, one in src/tls/tls_roots.c.
set(SOS_NTS_SERVER "time.cloudflare.com" CACHE STRING "NTS-KE server host name")
# Plain SNTP server, used only on `timectl sync sntp` (unauthenticated).
set(SOS_NTP_SERVER "pool.ntp.org" CACHE STRING "SNTP server host name")
# The RTC crystal's load capacitance, pF: 7 or 12.5, the two the PCF8523 can give it (CAP_SEL).
# The PiCowbell Adalogger's 32.768 kHz crystal is a 12.5 pF part; loaded at 7 pF it runs fast.
# Written into the RTC at boot when it differs.
set(SOS_RTC_LOAD_PF "12.5" CACHE STRING "RTC crystal load capacitance in pF (7 or 12.5)")
set_property(CACHE SOS_RTC_LOAD_PF PROPERTY STRINGS 7 12.5)
if (SOS_RTC_LOAD_PF STREQUAL "12.5")
    set(SOS_RTC_LOAD_DPF 125)
elseif (SOS_RTC_LOAD_PF STREQUAL "7")
    set(SOS_RTC_LOAD_DPF 70)
else()
    message(FATAL_ERROR "SOS_RTC_LOAD_PF must be 7 or 12.5, not '${SOS_RTC_LOAD_PF}'")
endif()
# Lower bound for any accepted time. Taken at configure time; SOURCE_DATE_EPOCH overrides it for
# reproducible builds. Only the files that read it get it: on every file's command line, a new
# value at each configure would keep ccache from matching any of them (cmake/ccache.cmake).
string(TIMESTAMP SOS_BUILD_EPOCH "%s" UTC)
set_source_files_properties(src/time/timesync.c src/core/fault.c PROPERTIES
    COMPILE_DEFINITIONS SOS_BUILD_EPOCH=${SOS_BUILD_EPOCH}LL)
target_compile_definitions(sos PRIVATE
    SOS_SSH_TCP_WND_INITIAL_SEGS=${SOS_SSH_TCP_WND_INITIAL_SEGS}
    SOS_SSH_WND_INITIAL=${SOS_SSH_WND_INITIAL}
    SOS_WATCHDOG_MS=${SOS_WATCHDOG_MS}
    SOS_CONSOLE_IDLE_LOCK_MIN=${SOS_CONSOLE_IDLE_LOCK_MIN}
    SOS_NTS_SERVER="${SOS_NTS_SERVER}"
    SOS_NTP_SERVER="${SOS_NTP_SERVER}"
    SOS_RTC_LOAD_DPF=${SOS_RTC_LOAD_DPF}
    PICO_STACK_SIZE=${SOS_CORE0_STACK_SIZE}
    PICO_CORE1_STACK_SIZE=0x1000    # SDK's core1_stack: discarded at link (config/ld/, #787)
    PICO_USE_STACK_GUARDS=1         # MSPLIM: stack overflow faults instead of corrupting the heap
    PICO_PANIC_FUNCTION=sos_panic   # src/core/fault.c: record why, reset at once
    PICO_PRINTF_ALWAYS_INCLUDED=1   # else every snprintf() writes a static, on core 1 too
    PICO_MALLOC_PANIC=0             # a failed malloc returns NULL (the code handles it) instead of
                                    # the SDK default: panic, i.e. halt until the watchdog resets
)
target_compile_definitions(sos PRIVATE
    # The CYW43 driver's port configuration: the SDK's, plus its error and warning hooks
    # counted for the `wifi` health check and its warnings logged, never printed
    # (config/cyw43_sos.h).
    CYW43_CONFIG_FILE="cyw43_sos.h"
    # The clocks set at boot (core/clocks_board.c): the Wi-Fi bus's divider, and clk_peri, which
    # goes with clk_sys; the PSRAM's limit at 3.3 V instead of the SDK's 133 MHz (for 3.0 V).
    CYW43_PIO_CLOCK_DIV_DYNAMIC=1
    PICO_CLOCK_ADJUST_PERI_CLOCK_WITH_SYS_CLOCK=1
    PICO_DEFAULT_PSRAM_MAX_FREQ=109000000
    # pico_cyw43_arch's own debug output goes straight to printf in debug builds: off, so
    # nothing of the radio's reaches a locked console's port (#543; its messages are about
    # connect failures, which wifi.c logs itself).
    PICO_CYW43_ARCH_DEBUG_ENABLED=0
    # The console's output buffer (shell/console_board.c, #1259): the SDK's 64 bytes make every
    # write wait for the host.
    CFG_TUD_CDC_TX_BUFSIZE=1024
)
pico_set_linker_script_var(sos SOS_CORE0_STACK_SIZE ${SOS_CORE0_STACK_SIZE})
# How the flash is read (docs/design/clocks.md §10): as config/flash/boot2_plus2w.S sets it up, at boot and again
# after every flash write: the system clock over 2, and no command byte before a read. Off, and on a Pico 2 W:
# as the boot ROM left it, over 3 and with one.
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    option(SOS_FAST_FLASH "Plus 2 W: read the flash at the system clock over 2, in continuous read mode" ON)
endif()
if (SOS_FAST_FLASH)
    if (NOT SOS_BOARD_FAMILY STREQUAL "plus2")
        message(FATAL_ERROR "SOS_FAST_FLASH is for the Plus 2 W (this is ${SOS_BOARD_FAMILY})")
    endif()
    pico_define_boot_stage2(sos_flash_setup ${CMAKE_CURRENT_SOURCE_DIR}/config/flash/boot2_plus2w.S)
    pico_set_boot_stage2(sos sos_flash_setup)
    target_compile_definitions(sos PRIVATE PICO_EMBED_XIP_SETUP=1)
endif()
# The board keeps UTC: localtime_r() and mktime() go to src/time/utc_libc.c, so the C library's
# time zone code and the scanf it parses TZ with stay out of the image (about 10 KB). Their only
# caller is SFTP: with no card, nothing calls them.
if (SOS_HAVE_FILES)
    target_link_options(sos PRIVATE -Wl,--wrap=localtime_r -Wl,--wrap=mktime)
endif()
# The C library's allocator and errno, for the float conversions Lua makes on core 1 with a state of
# its own (src/lua/lua_fp.h); every other call goes on to the library.
if (SOS_FEATURE_LUA)
    foreach(sym _malloc_r _calloc_r _realloc_r _free_r)
        target_link_options(sos PRIVATE -Wl,--wrap=${sym})
    endforeach()
    if (SOS_BOARD_FAMILY STREQUAL "plus2")
        target_link_options(sos PRIVATE -Wl,--wrap=__errno)
    endif()
endif()
# Every flash_range_program() goes through core/flashop.c, which refuses a source outside RAM
# (a source in flash locks the chip up mid-write; #421).
target_link_options(sos PRIVATE -Wl,--wrap=flash_range_program)
# The Wi-Fi chip's events (src/net/wifi.c).
target_link_options(sos PRIVATE -Wl,--wrap=cyw43_cb_process_async_event)
# The driver's start of a network, for the board's own (src/net/wifi_ap.c).
if (SOS_FEATURE_AP)
    target_link_options(sos PRIVATE -Wl,--wrap=cyw43_ll_wifi_ap_init)
endif()
# The SDK's functions that write the vector table or a shared handler's chain, read-only from boot on:
# core/memguard.c opens them for the call (docs/design/core0-mpu.md §5).
foreach(sym irq_set_exclusive_handler irq_add_shared_handler irq_remove_handler
        exception_set_exclusive_handler)
    target_link_options(sos PRIVATE -Wl,--wrap=${sym})
endforeach()
pico_add_linker_script_override_path(sos ${CMAKE_CURRENT_SOURCE_DIR}/config/ld
    FILES memory_ram.incl sections_stack.incl section_end.incl section_extra_post_data.incl
          section_ram_vector_table.incl section_default_data.incl)
# The Plus 2 W's hot code in fixed places (docs/design/code-placement.md); checked after every link.
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    pico_add_linker_script_override_path(sos ${CMAKE_CURRENT_SOURCE_DIR}/config/ld/plus2w
        FILES default_text_excludes.incl default_rodata_excludes.incl)
endif()

target_link_libraries(sos
    pico_stdlib
    pico_flash
    pico_unique_id          # board serial, shown by `version`
    hardware_flash
    hardware_i2c
    hardware_watchdog
    hardware_adc            # chip temperature and supply voltage (core/sensors.h)
    pico_sha256             # the SHA-256 block for sha256sum and fetch (files/sha256hw.h)
    wolfssl                 # wolfCrypt: sealing, hashes, card encryption (the core's)
    pico_cyw43_arch_lwip_threadsafe_background
    pico_lwip_sntp
    sos-ssh
    sos-ringbuffer          # tls/tls.c's TCP input
)
if (SOS_HAVE_FILES)
    target_link_libraries(sos
        no-OS-FatFS-SD-SDIO-SPI-RPi-Pico
        zlib                # gzip, gunzip, zcat, tar z
    )
endif()
# lwIP's init.c and tcp_in.c with SOS's patches (src/net/patches; the reasons are in each)
include(cmake/lwip_patch.cmake)
sos_lwip_patched()
# The core 1 runner (src/core/core1.c), built whatever runs on core 1: Lua, the card jobs, `psram
# test`. Also makes malloc mutex-protected, which a task on core 1 needs.
target_link_libraries(sos pico_multicore)
if (SOS_FEATURE_PYTHON)
    include(cmake/micropython.cmake)
    sos_add_micropython(micropython)
    sos_add_python_sos(sos micropython)
    set(SOS_PYTHON_GLUE src/python/py_sos.c src/python/py_files.c src/python/py_io.c)
    list(TRANSFORM SOS_PYTHON_GLUE PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)
    foreach(f ${SOS_PYTHON_GLUE})           # the warnings first: the file's own options turn two of them off
        get_source_file_property(own ${f} COMPILE_OPTIONS)
        set_source_files_properties(${f} PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS};${own}")
    endforeach()
    # wipe_stack() clears 2 KB on purpose. These files run on a script's own stack of 32 KB.
    set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/python/py_files.c APPEND PROPERTY COMPILE_OPTIONS -Wstack-usage=2200)
    target_link_libraries(sos micropython)
endif()

pico_set_program_name(sos "SOS")
pico_set_program_description(sos "Small/Secure OS")

# Console on USB CDC, and on UART0 (GP0/GP1) once `console uart on` is saved: linked here, started by
# shell/console_board.c.
# USB stdio also provides the reset interface that lets `picotool load -f` reboot into BOOTSEL.
pico_enable_stdio_usb(sos 1)
pico_enable_stdio_uart(sos 1)

# Signed builds (issue #64). With SOS_SIGN_KEY set (local.cmake, -D, or the environment) to a
# secp256k1 private key in PEM form, picotool hashes and signs the image after linking, so
# sos.elf, sos.uf2 and `ninja flash` are the signed image. A board without secure boot runs a
# signed image like any other; a board with secure boot runs only images signed with the key
# whose hash is in its OTP memory. Without SOS_SIGN_KEY the image is unsigned, as before.
#
# Every image is hashed, signed or not (pico_hash_binary below; docs/design/health.md §9.7):
# picotool adds a HASH_VALUE to the image's block. The boot ROM checks it at every reset and
# doesn't start an image whose flash no longer matches it, and the `image` health check compares
# the running flash with it.
#
# The key is never in the repository.
#
# No OTP file is produced. The SDK would have picotool write sos.otp.json next to the image:
# the settings `picotool otp load` takes to make a board accept only this key, which are the
# key's hash, the "key valid" flag AND the bit that enables secure boot. Loading that file once
# turns secure boot on for good. A file like that doesn't belong among everyday build outputs,
# so it's switched off below; making it is part of the written procedure for securing a board.
#
# Where the key comes from, first match: the command line (-DSOS_SIGN_KEY=..., kept in this
# build directory's cache until -USOS_SIGN_KEY), local.cmake, the environment. "none" or an
# empty value means: this image is not signed, whatever the others say.
if (NOT DEFINED SOS_SIGN_KEY AND DEFINED ENV{SOS_SIGN_KEY})
    set(SOS_SIGN_KEY "$ENV{SOS_SIGN_KEY}")
endif()
if ("${SOS_SIGN_KEY}" STREQUAL "none" OR "${SOS_SIGN_KEY}" STREQUAL "NONE")
    set(SOS_SIGN_KEY "")
endif()
if (SOS_SIGN_KEY)
    if (NOT EXISTS "${SOS_SIGN_KEY}")
        message(FATAL_ERROR "SOS_SIGN_KEY (${SOS_SIGN_KEY}) doesn't exist. Unset it to build "
            "unsigned, or see docs/development.md for making a key.")
    endif()
    get_filename_component(SOS_SIGN_KEY "${SOS_SIGN_KEY}" ABSOLUTE)
    pico_sign_binary(sos "${SOS_SIGN_KEY}")
    # pico_sign_binary() asks for the OTP file; an empty name makes the SDK leave it out.
    set_target_properties(sos PROPERTIES PICOTOOL_OTP_FILE "")
    message(STATUS "SOS: the image is signed with ${SOS_SIGN_KEY}")
else()
    message(STATUS "SOS: the image is not signed (SOS_SIGN_KEY is not set)")
endif()
pico_hash_binary(sos)

# The burn image (docs/security/design.md, "Writing it"): it can write a board's root secret into OTP
# memory, with `rootsecret burn` on the console. It is flashed for that job and replaced by the
# everyday firmware afterwards.
option(SOS_BURN_IMAGE "Build the image that writes the root secret into OTP (permanent)" OFF)
if (SOS_BURN_IMAGE)
    target_sources(sos PRIVATE src/core/rootburn.c src/core/rootburn_board.c)
    set_source_files_properties(src/core/rootburn.c src/core/rootburn_board.c
        PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
    target_compile_definitions(sos PRIVATE SOS_BURN_IMAGE=1)
    message(WARNING "SOS: this is the BURN IMAGE. It can write one-time-programmable memory. "
                    "Do not leave it on a board.")
endif()

# `secure`, `bootkey add` and `revoke`, and `shred` (docs/security/keys-on-the-board.md, shred.md): what they
# write to OTP is for good, and no board has run those writes yet (#1814). Until one has, only a build that asks for
# them has them, for a board that may be lost. Everyday firmware has no code that programs OTP: this list
# and the burn image's two files are all of it.
option(SOS_PERMANENT_COMMANDS "secure, bootkey add and revoke, shred: they change a board for good" OFF)
set(SOS_PERMANENT_SOURCES
    src/core/keymode.c
    src/core/keymode_board.c
    src/core/keyops_board.c
    src/core/keyburn.c
    src/core/keyadd.c
    src/core/otpwrite.c
    src/core/imgcheck.c
    src/core/shredotp.c
    src/core/shredrec.c
    src/core/shredlock.c
    src/core/shredrun.c
    src/core/secureburn.c
    src/core/secure_board.c
    src/core/shred_board.c
    src/core/bootsel.c
    src/core/rootburn.c
    src/core/k256.c
    src/shell/shred_cmd.c)
if (SOS_HAVE_FILES)
    list(APPEND SOS_PERMANENT_SOURCES src/files/sdcard_shred.c)
endif()
if (SOS_PERMANENT_COMMANDS)
    if (SOS_BURN_IMAGE AND NOT SOS_ALL_SOURCES)       # SOS_ALL_SOURCES: tools/tidy.sh's, never flashed
        message(FATAL_ERROR "SOS_PERMANENT_COMMANDS and SOS_BURN_IMAGE: choose one, each writes the root secret in its own way")
    endif()
    target_sources(sos PRIVATE ${SOS_PERMANENT_SOURCES})
    set_source_files_properties(${SOS_PERMANENT_SOURCES} PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
    target_compile_definitions(sos PRIVATE SOS_PERMANENT_COMMANDS=1)
    message(WARNING "SOS: this image has the PERMANENT COMMANDS (secure, bootkey add and revoke, shred). "
                    "Only for a board that may be lost.")
endif()

option(SOS_OTP_BOOTDIS "Have the boot ROM ignore boot vectors after OTP is reset (core/otplock.c)" ON)
if (SOS_OTP_BOOTDIS)
    target_compile_definitions(sos PRIVATE SOS_OTP_BOOTDIS=1)
    target_link_libraries(sos hardware_powman)
endif()

# For trying the console-only behaviour (src/core/consoleonly.h) on a development board without
# writing its OTP marker: -DSOS_FORCE_CONSOLE_ONLY=ON makes this image treat every board as
# console-only. It can only add the restriction; an image without it reads the board's marker.
# The option's old name: stop only if it is ON. CMake's option() left it cached as OFF in every
# build directory configured before #102, and that must not stop a build.
if (SOS_FORCE_SEALED_ONLY)
    message(FATAL_ERROR "SOS_FORCE_SEALED_ONLY was renamed to SOS_FORCE_CONSOLE_ONLY (#91)")
endif()
option(SOS_FORCE_CONSOLE_ONLY "Treat every board as console-only (testing)" OFF)
if (SOS_FORCE_CONSOLE_ONLY)
    target_compile_definitions(sos PRIVATE SOS_FORCE_CONSOLE_ONLY=1)
    message(STATUS "SOS: this image treats every board as console-only (SOS_FORCE_CONSOLE_ONLY)")
endif()

# Programs whose code is partly in shared libraries, in /var/lib (docs/design/shared-code.md). Off until a package with the C library
# exists: without it such a program is refused, as it has always been.
option(SOS_SHARED_LIBS "Programs can use the shared libraries in /var/lib" OFF)
if (SOS_SHARED_LIBS)
    target_compile_definitions(sos PRIVATE SOS_SHARED_LIBS=1)
endif()
if (SOS_CODE_IN_FLASH)
    target_compile_definitions(sos PRIVATE SOS_CODE_IN_FLASH=1)
endif()

# Test builds on the Plus 2 W only: -DSOS_PSRAM_TEST=ON adds `psram`, the
# PSRAM design's phase 0 measurements (docs/design/psram.md §8).
option(SOS_PSRAM_TEST "TEST ONLY: add the psram measurements command (Plus 2 W)" OFF)
if (SOS_PSRAM_TEST)
    if (NOT SOS_TEST_COMMANDS)
        message(FATAL_ERROR "SOS_PSRAM_TEST needs SOS_TEST_COMMANDS=ON (test builds only)")
    endif()
    if (NOT SOS_BOARD_FAMILY STREQUAL "plus2")
        message(FATAL_ERROR "SOS_PSRAM_TEST needs a Plus 2 W board (this is ${SOS_BOARD_FAMILY})")
    endif()
endif()

# Test builds only: -DSOS_SAMPLER=ON adds `sample`, which notes by a timer where both cores are, for
# finding the hot code (docs/design/code-placement.md §3).
option(SOS_SAMPLER "TEST ONLY: add the sample command, a profile of both cores" OFF)
if (SOS_SAMPLER AND NOT SOS_TEST_COMMANDS)
    message(FATAL_ERROR "SOS_SAMPLER needs SOS_TEST_COMMANDS=ON (test builds only)")
endif()

# `update install`, `keep` and `back`, and an installed image's trial (docs/design/ota.md): on a board
# with update slots and an SD card, where an image to install comes from.
if (SOS_SLOTS AND SOS_HAVE_FILES)
    target_compile_definitions(sos PRIVATE SOS_UPDATE_INSTALL=1)     # its sources: SOS_SOURCES, above
endif()

# Test builds only (#546): -DSOS_TEST_CYW43_INIT_FAIL=ON doesn't start the Wi-Fi chip's driver,
# as if its init had failed, so the board run can see SOS boot on without the network.
option(SOS_TEST_CYW43_INIT_FAIL "TEST ONLY: the Wi-Fi chip's driver doesn't start" OFF)
if (SOS_TEST_CYW43_INIT_FAIL)
    if (NOT SOS_TEST_COMMANDS)
        message(FATAL_ERROR "SOS_TEST_CYW43_INIT_FAIL needs SOS_TEST_COMMANDS=ON (test builds only)")
    endif()
    if (CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
        message(FATAL_ERROR "SOS_TEST_CYW43_INIT_FAIL is refused in ${CMAKE_BUILD_TYPE} builds")
    endif()
    target_compile_definitions(sos PRIVATE SOS_TEST_CYW43_INIT_FAIL=1)
    message(WARNING "SOS: TEST BUILD: the Wi-Fi chip's driver isn't started (SOS_TEST_CYW43_INIT_FAIL)")
endif()
# Test builds only (#535): -DSOS_TEST_WIFI_STA_FAIL=ON skips the first station-mode bring-up,
# as a radio that failed to start would, so the board run can see wifi.c notice and recover.
option(SOS_TEST_WIFI_STA_FAIL "TEST ONLY: the first Wi-Fi bring-up fails" OFF)
if (SOS_TEST_WIFI_STA_FAIL)
    if (NOT SOS_TEST_COMMANDS)
        message(FATAL_ERROR "SOS_TEST_WIFI_STA_FAIL needs SOS_TEST_COMMANDS=ON (test builds only)")
    endif()
    if (CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
        message(FATAL_ERROR "SOS_TEST_WIFI_STA_FAIL is refused in ${CMAKE_BUILD_TYPE} builds")
    endif()
    target_compile_definitions(sos PRIVATE SOS_TEST_WIFI_STA_FAIL=1)
    message(WARNING "SOS: TEST BUILD: the first Wi-Fi bring-up is skipped (SOS_TEST_WIFI_STA_FAIL)")
endif()

# Test commands (issue #188): -DSOS_TEST_COMMANDS=ON adds `mem hold` and `mem release` on the
# console, which take heap memory and keep it so the out-of-memory paths can be made to happen
# on a board, `sd fault` (#213), which fails a card write or resets the board before one, and
# `health trng-dump` (#936), raw TRNG samples for measuring their entropy on the host,
# `mem limit` (docs/design/psram.md §7), memory limits changed in RAM for an experiment,
# `load polls`, the main loop's time per section (core/polltime.h), and `k1time`,
# what a firmware signature costs (core/k1time.c).
# Off by default; not for a board in use.
option(SOS_TEST_COMMANDS "Add console commands for testing (mem hold, mem release, mem limit, sd fault)" OFF)
if (SOS_TEST_COMMANDS)
    target_sources(sos PRIVATE src/core/memhold.c src/core/memlimit.c src/core/trng_dump.c
        src/core/polltime.c src/shell/core1_cmd.c)
    set_source_files_properties(src/core/memhold.c src/core/memlimit.c src/core/trng_dump.c
        src/core/polltime.c src/shell/core1_cmd.c
        PROPERTIES
        COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
    # `core1 box`: small unprivileged programs on core 1, and ways out of the box (docs/design/native.md
    # §9, phase 2). Only the Plus 2 W has the memory protection it needs.
    if (PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
        # And `core1 user`: the same for the box a script's interpreter runs in (script-box.md).
        set(BOX_SOURCES src/native/box.c src/native/box_progs.c src/native/box_user.c)
        if (SOS_HAVE_FILES)         # `core1 unpack`: decoders that do wrong, in gunzip's place
            list(APPEND BOX_SOURCES src/files/unz_wrong.c)
        endif()
        if (NOT SOS_FEATURE_NATIVE)
            list(APPEND BOX_SOURCES src/native/box_check.c)
        endif()
        target_sources(sos PRIVATE ${BOX_SOURCES})
        set_source_files_properties(${BOX_SOURCES} PROPERTIES COMPILE_OPTIONS
            "${SOS_FIRMWARE_WARNINGS}")
        target_compile_definitions(sos PRIVATE SOS_BOX_TEST=1)
    endif()
    if (SOS_HAVE_FILES)         # `sd fault`, and `k1time` (docs/design/signing.md §9)
        set(FILES_TEST_SOURCES src/files/sdfault.c src/core/k1time.c)
        target_sources(sos PRIVATE ${FILES_TEST_SOURCES})
        set_source_files_properties(${FILES_TEST_SOURCES} PROPERTIES COMPILE_OPTIONS
            "${SOS_FIRMWARE_WARNINGS}")
    endif()
    # `psram` (docs/design/psram.md §8, phase 0), with -DSOS_PSRAM_TEST=ON: the measurements, in
    # one block of the PSRAM pool.
    if (SOS_PSRAM_TEST)
        target_sources(sos PRIVATE src/core/psramtest.c src/core/psramtest_board.c)
        set_source_files_properties(src/core/psramtest.c src/core/psramtest_board.c PROPERTIES
            COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
        target_compile_definitions(sos PRIVATE SOS_PSRAM_TEST=1)
        message(STATUS "SOS: this image has `psram`, the PSRAM measurements (SOS_PSRAM_TEST)")
    endif()
    if (SOS_SAMPLER)
        target_sources(sos PRIVATE src/core/pcsample.c)
        set_source_files_properties(src/core/pcsample.c PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
        target_compile_definitions(sos PRIVATE SOS_SAMPLER=1)
        message(STATUS "SOS: this image has `sample`, the profile of both cores (SOS_SAMPLER)")
    endif()
    target_compile_definitions(sos PRIVATE SOS_TEST_COMMANDS=1)
    message(STATUS "SOS: this image has the test commands (SOS_TEST_COMMANDS)")
endif()

# The card's file system (docs/design/ext4.md): ext4, with lwext4's backend (fs/fs_ext4.h) under
# the file layer and over the card layer (fs/ext4_card.h), in every image with a card. The FatFs
# backend and its option, SOS_FS_FATFS, were deleted in ext4 phase 4 (§17, step 5): the last
# commit that builds a FatFs image is in §17's risks.
if (SOS_HAVE_FILES)
    include(${CMAKE_CURRENT_LIST_DIR}/cmake/lwext4.cmake)
    set(SOS_EXT4_BOARD_SOURCES ${SOS_EXT4_SOURCES} src/fs/fs_ext4.c src/fs/ext4_card.c
        src/fs/ext4_mem_board.c src/files/bounce.c)
    target_sources(sos PRIVATE ${LWEXT4_SOURCES} ${SOS_EXT4_BOARD_SOURCES})
    set_source_files_properties(${SOS_EXT4_BOARD_SOURCES} PROPERTIES
        COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
    target_include_directories(sos SYSTEM PRIVATE ${LWEXT4_INCLUDES})
    target_link_libraries(sos pico_rand)
    # lwext4's asserts reach SOS's fatal path (fs/ext4_mem_board.c).
    target_compile_definitions(sos PRIVATE CONFIG_HAVE_OWN_ASSERT=1)
endif()

# Attribution of core 0's stack peak (src/core/stackmon.h): every C file is compiled with
# -finstrument-functions, and `mem stack trace` prints the chain of calls at the deepest point an
# instrumented function reached; tools/stack-attrib.py names it. TEST ONLY: every call is slower,
# frames are a little larger and the image grows, so this build explains a peak; the figures held
# to a limit (docs/design/ext4.md §9.3) come from an image without it.
option(SOS_STACK_TRACE "TEST ONLY: record the call chain at core 0's stack peak (needs SOS_TEST_COMMANDS)" OFF)
if (SOS_STACK_TRACE)
    if (NOT SOS_TEST_COMMANDS)
        message(FATAL_ERROR "SOS_STACK_TRACE needs SOS_TEST_COMMANDS=ON (test builds only)")
    endif()
    target_compile_options(sos PRIVATE $<$<COMPILE_LANGUAGE:C>:-finstrument-functions>)
    # Not wolfSSL's Thumb-2 assembly in C files: their assembly calls the helpers in them
    # (AES_encrypt_block, the field operations) with BL and expects registers the C convention
    # lets a call change to come back as they were, which the hooks' call doesn't keep. Built
    # with the hooks, AES-GCM gave wrong results: the boot's crypto check failed and the sealed
    # configuration didn't open. Their functions are leaves with small frames; the trace shows
    # them as code without hooks.
    set_property(SOURCE ${SOS_AES_ASM_SRC} ${SOS_CURVE25519_ASM_SRC} APPEND PROPERTY
        COMPILE_OPTIONS -fno-instrument-functions)
    # Nor the SDK's files with naked functions: GCC puts the entry hook's call in a naked
    # function too, ahead of its assembly, and it overwrote the stack word core1_trampoline
    # hands on (core 1's stack limit). SOS's own (hardfault_entry) is marked
    # no_instrument_function.
    set_property(SOURCE ${PICO_SDK_PATH}/src/rp2_common/pico_multicore/multicore.c
        ${PICO_SDK_PATH}/src/rp2_common/pico_thread_local/thread_local.c APPEND PROPERTY
        COMPILE_OPTIONS -fno-instrument-functions)
    target_compile_definitions(sos PRIVATE SOS_STACK_TRACE=1)
    message(STATUS "SOS: this image records the call chain at the stack peak (SOS_STACK_TRACE)")
endif()
# GCC's frame size of every function, in a .su file beside each object: tools/stack-attrib.py
# --release reads a build without SOS_STACK_TRACE made with it, and the traced build's own (which
# always has them). The code is the same with or without it.
option(SOS_STACK_USAGE "Write each function's frame size (.su files) beside the objects" OFF)
if (SOS_STACK_USAGE OR SOS_STACK_TRACE)
    target_compile_options(sos PRIVATE $<$<COMPILE_LANGUAGE:C>:-fstack-usage>)
endif()

# TLS handshake profiling (issue #219): -DSOS_TLS_PROFILE=ON times wolfCrypt's slow operations
# during each handshake and logs, when it ends, every wolfSSL_connect() step's time and the time
# per operation (docs/development.md, "Profiling the TLS handshake"). The linker's --wrap sends
# the calls below to src/tls/tls_profile.c; it catches calls between object files only (wolfSSL's
# internal.c, tls.c and asn.c into rsa.c, ecc.c and curve25519.c, internal.c into asn.c). Off by
# default: an image without it is built exactly as before.
option(SOS_TLS_PROFILE "Log a per-operation time profile of every TLS handshake (debugging)" OFF)
if (SOS_TLS_PROFILE)
    target_sources(sos PRIVATE src/tls/tls_profile.c)
    set_source_files_properties(src/tls/tls_profile.c
        PROPERTIES COMPILE_OPTIONS "${SOS_FIRMWARE_WARNINGS}")
    target_compile_definitions(sos PRIVATE SOS_TLS_PROFILE=1)
    foreach(sym wc_curve25519_make_key wc_curve25519_shared_secret_ex
                wc_ecc_make_key_ex wc_ecc_shared_secret wc_ecc_verify_hash
                wc_RsaSSL_VerifyInline wc_RsaPSS_VerifyInline wc_RsaPSS_VerifyInline_ex
                ParseCertRelative)
        target_link_options(sos PRIVATE -Wl,--wrap=${sym})
    endforeach()
    message(STATUS "SOS: this image profiles TLS handshakes (SOS_TLS_PROFILE)")
endif()

# --- Stack canaries (issue #295; docs/security/design.md, "Stack canaries") -------------------
# -fstack-protector-strong: a function with a local array, or a local whose address is taken,
# keeps a copy of __stack_chk_guard above its locals and checks it before returning; an overrun
# that changed it calls __stack_chk_fail() (src/core/fault.c: a fault record, then a reset).
# src/core/stackguard.c seeds the guard from the TRNG in one of the SDK's runtime initialisers.
#
# Given per source file, not to the target: the SDK's INTERFACE libraries are compiled in this
# target too, and among them are crt0's runtime_init() and the initialisers that run before the
# guard is seeded. A frame there holding the old guard would fail its check when it returns. So
# the SDK's own code (runtime, hardware drivers, stdio) stays unprotected, and so does
# stackguard.c itself. Protected: SOS's sources, the copied pico-sshd, the test and burn-image
# files, and the third-party code that takes input from outside: wolfSSL and wolfSSH (TLS, SSH,
# SFTP, certificates), Lua (scripts), zlib (gzip, tar z), the SD card driver (the card), lwext4
# and SOS's code over it (the card's ext4 structures), lwIP (every packet), the CYW43 driver (the
# Wi-Fi chip's events) and TinyUSB (the USB host's requests). Also the PSRAM pool on the Plus 2 W
# (core/psheap, its check, TLSF): SOS's own code, added apart from SOS_SOURCES. None of them runs
# before main().
# The cost, measured: about 3% more code, a few bytes more stack per protected frame
# (docs/security/design.md, "Stack canaries").
#
# -DSOS_STACK_PROTECTOR=OFF builds without canaries (for comparing throughput or size); the guard
# is still seeded and __stack_chk_fail() still defined, but nothing calls it.
option(SOS_STACK_PROTECTOR "Build with stack canaries (-fstack-protector-strong)" ON)
if (SOS_STACK_PROTECTOR)
    set(SOS_SSP_SOURCES
        ${SOS_SOURCES}
        ${SOS_VERSION_C}
        src/ssh/sftp_wolf.c
        src/core/memhold.c src/core/memlimit.c                  # SOS_TEST_COMMANDS
        src/core/trng_dump.c                                    # SOS_TEST_COMMANDS
        src/core/polltime.c src/shell/core1_cmd.c               # SOS_TEST_COMMANDS
        src/files/sdfault.c src/core/k1time.c                   # SOS_TEST_COMMANDS
        src/core/psramtest.c src/core/psramtest_board.c         # SOS_PSRAM_TEST
        src/core/pcsample.c                                     # SOS_SAMPLER
        src/native/box_check.c                                  # with SOS_FEATURE_NATIVE, and in test builds
        ${SOS_PERMANENT_SOURCES}                                # SOS_PERMANENT_COMMANDS
        src/core/rootburn_board.c                               # SOS_BURN_IMAGE
        src/tls/tls_profile.c                                   # SOS_TLS_PROFILE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/server.c
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/pico-sshd/ringbuffer.c
        ${WOLFSSL_SRC} ${SOS_AES_ASM_SRC} ${SOS_CURVE25519_ASM_SRC}
        ${WOLFSSH_SRC}
        ${LUA_SOURCES}
        ${ZLIB_SOURCES}
        ${SDCARD_SOURCES}
        ${LWEXT4_SOURCES} ${SOS_EXT4_BOARD_SOURCES}              # SOS_HAVE_FILES (#1405)
        ${SOS_PSRAM_SOURCES}                                    # the Plus 2 W (#1418)
        ${SOS_PYTHON_GLUE}                                      # SOS_FEATURE_PYTHON
    )
    # lwIP, the CYW43 driver and TinyUSB come with the SDK (its lib/), as INTERFACE libraries:
    # their sources are read from the targets. Sources of a library this image doesn't build are
    # harmless here.
    foreach(lib pico_lwip_core pico_lwip_core4 pico_lwip_core6 pico_lwip_api pico_lwip_netif
                pico_lwip_sixlowpan pico_lwip_ppp pico_lwip_sntp cyw43_driver
                tinyusb_common_base tinyusb_device_base)
        if (TARGET ${lib})
            get_target_property(lib_sources ${lib} INTERFACE_SOURCES)
            if (lib_sources)
                list(APPEND SOS_SSP_SOURCES ${lib_sources})
            endif()
        endif()
    endforeach()
    list(FILTER SOS_SSP_SOURCES INCLUDE REGEX "\\.c$")      # no assembly, no generator expressions
    list(REMOVE_ITEM SOS_SSP_SOURCES src/core/stackguard.c)
    list(REMOVE_DUPLICATES SOS_SSP_SOURCES)
    set_property(SOURCE ${SOS_SSP_SOURCES} APPEND PROPERTY COMPILE_OPTIONS -fstack-protector-strong)
endif()
# Seeds the guard: never protected, whatever the target's or the toolchain's default.
set_property(SOURCE src/core/stackguard.c APPEND PROPERTY COMPILE_OPTIONS -fno-stack-protector)

include(cmake/source-flags.cmake)
sos_check_source_flags(sos)

# Every build: keep a copy of the ELF as linked, before the SDK's seal below (a hash, and a
# signature with SOS_SIGN_KEY). A signed build's tools/seal-check.sh seals it again from scratch
# (#325); a release ships it, so that a board's owner can seal an unsigned release with their own
# key (tools/release/seal.sh, #658). Sealing a sealed image appends a second block (#333).
# POST_BUILD commands run in the order they are added, so this one, added before
# pico_add_extra_outputs(), runs before the seal.
add_custom_command(TARGET sos POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:sos> ${CMAKE_CURRENT_BINARY_DIR}/sos.unsealed.elf
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/sos.unsealed.elf
    VERBATIM)

pico_add_extra_outputs(sos)   # .uf2, .hex, .bin, .dis, .map

# Signed builds: check the signature the SDK's seal wrote, and seal again from sos.unsealed.elf
# if it doesn't verify (#325: picotool 2.3.1's seal sometimes writes a bad one; tools/seal-check.sh). Added after
# pico_add_extra_outputs(), so it runs after the seal and the .bin, .hex and .uf2 made from it.
# The .uf2 is made again with the arguments the SDK's pico_add_uf2_output() gives picotool.
if (SOS_SIGN_KEY)
    get_target_property(sos_uf2_family sos PICOTOOL_UF2_FAMILY)
    if (NOT sos_uf2_family)
        set(sos_uf2_family ${PICOTOOL_DEFAULT_FAMILY})
        if (NOT sos_uf2_family)
            set(sos_uf2_family ${PICO_PLATFORM})
        endif()
    endif()
    get_target_property(sos_uf2_platform sos PICOTOOL_UF2_PLATFORM)
    if (NOT sos_uf2_platform)
        set(sos_uf2_platform ${PICOTOOL_DEFAULT_PLATFORM})
        if (NOT sos_uf2_platform)
            string(REGEX MATCH "^[^-]+" sos_uf2_platform ${PICO_PLATFORM})
        endif()
    endif()
    get_target_property(sos_uf2_extra sos PICOTOOL_EXTRA_UF2_ARGS)
    if (NOT sos_uf2_extra)
        set(sos_uf2_extra "")
    endif()
    if (PICO_RP2350_A2_SUPPORTED AND NOT "--abs-block" IN_LIST sos_uf2_extra)
        list(APPEND sos_uf2_extra "--abs-block")
    endif()
    add_custom_command(TARGET sos POST_BUILD
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tools/seal-check.sh $<TARGET_FILE:picotool>
                ${CMAKE_OBJCOPY} ${SOS_SIGN_KEY} ${CMAKE_CURRENT_BINARY_DIR} sos
                --family ${sos_uf2_family} --platform ${sos_uf2_platform} ${sos_uf2_extra}
        COMMENT "Checking the image's signature (#325)"
        COMMAND_EXPAND_LISTS
        VERBATIM)
endif()

# `ninja -C build provision` : write the board's configuration from provision.conf (or
# $SOS_PROVISION_FILE) with tools/provision.sh. `flash` leaves the saved configuration alone.
set(SOS_FLASH_BYTES 4194304)
if (EXISTS "${PICO_SDK_PATH}/src/boards/include/boards/${PICO_BOARD}.h")
    file(STRINGS "${PICO_SDK_PATH}/src/boards/include/boards/${PICO_BOARD}.h" flash_line
         REGEX "define PICO_FLASH_SIZE_BYTES \\(([0-9]+) \\* 1024 \\* 1024\\)")
    if (flash_line MATCHES "\\(([0-9]+) \\* 1024 \\* 1024\\)")
        math(EXPR SOS_FLASH_BYTES "${CMAKE_MATCH_1} * 1024 * 1024")
    endif()
endif()
# The flash size as the SDK read it from the board header, when it did (pico_board_cmake_set).
if (DEFINED PICO_FLASH_SIZE_BYTES)
    math(EXPR SOS_FLASH_BYTES "${PICO_FLASH_SIZE_BYTES}")
endif()

# The image must end below the lowest store at the end of flash (src/core/flashlayout.h, #412):
# checked on the final .bin, after the seal above, and the build fails if it doesn't, deleting
# the outputs so that nothing too large is left to flash. On a board with update slots
# (docs/design/ota.md §3) a slot is the limit. -DSOS_IMAGE_LIMIT=<bytes> sets
# another limit (to try the check).
set(SOS_IMAGE_LIMIT "" CACHE STRING "Bytes the image may use (empty: up to the flash stores)")
set(sos_image_limit_arg "")
if (SOS_IMAGE_LIMIT)
    set(sos_image_limit_arg "-DLIMIT=${SOS_IMAGE_LIMIT}")
endif()
set(sos_outputs sos.elf sos.bin sos.hex sos.uf2)
list(TRANSFORM sos_outputs PREPEND "${CMAKE_CURRENT_BINARY_DIR}/")
set(sos_slots_arg "")
if (SOS_SLOTS)
    set(sos_slots_arg "-DSLOTS=${CMAKE_CURRENT_SOURCE_DIR}/src/core/${SOS_SLOTS}"
        "-DRECORD=SOS-UPDATE=${PICO_BOARD}/${SOS_CARRIER}/")
endif()
add_custom_command(TARGET sos POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DBIN=${CMAKE_CURRENT_BINARY_DIR}/sos.bin
            -DFLASH_BYTES=${SOS_FLASH_BYTES}
            -DLAYOUT=${CMAKE_CURRENT_SOURCE_DIR}/src/core/flashlayout.h
            ${sos_slots_arg}
            "-DREMOVE=${sos_outputs}" ${sos_image_limit_arg}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/image-fits.cmake
    COMMENT "Checking the image stays clear of the flash stores (#412)"
    VERBATIM)
add_custom_command(TARGET sos POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:sos> "-DREMOVE=${sos_outputs}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/no-scanf.cmake
    COMMENT "Checking that scanf isn't in the image (#123)"
    VERBATIM)
add_custom_command(TARGET sos POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:sos> "-DREMOVE=${sos_outputs}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ram-code.cmake
    COMMENT "Checking that the code in RAM is in one place"
    VERBATIM)
set(sos_aes_place flash)
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    set(sos_aes_place ram)
endif()
add_custom_command(TARGET sos POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:sos> -DPLACE=${sos_aes_place}
            "-DREMOVE=${sos_outputs}" -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/aes-place.cmake
    COMMENT "Checking where AES is (${sos_aes_place})"
    VERBATIM)
if (SOS_BOARD_FAMILY STREQUAL "plus2")
    add_custom_command(TARGET sos POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:sos> "-DREMOVE=${sos_outputs}"
                -DLIST=${CMAKE_CURRENT_SOURCE_DIR}/config/ld/plus2w/default_text_excludes.incl
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/hot-code.cmake
        COMMENT "Checking that the hot code is in its groups"
        VERBATIM)
    # What a script's task on core 1 may reach in RAM (docs/design/script-box.md §4).
    set(script_objects "$<JOIN:$<TARGET_OBJECTS:sos>,\n>\n")
    if (SOS_FEATURE_PYTHON)             # the interpreter is a library of its own
        string(APPEND script_objects "$<JOIN:$<TARGET_OBJECTS:micropython>,\n>\n")
    endif()
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/sos-objects.txt CONTENT "${script_objects}")
    add_custom_command(TARGET sos POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:sos> -DMAP=$<TARGET_FILE:sos>.map
                -DOBJECTS=${CMAKE_CURRENT_BINARY_DIR}/sos-objects.txt "-DREMOVE=${sos_outputs}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/core1-reads.cmake
        COMMENT "Checking what a script's task reaches in RAM"
        VERBATIM)
    # ... that its calls and waits run from RAM
    add_custom_command(TARGET sos POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DOBJDUMP=${CMAKE_OBJDUMP} -DOBJECTS=${CMAKE_CURRENT_BINARY_DIR}/sos-objects.txt
                "-DREMOVE=${sos_outputs}" -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/core1-fast.cmake
        COMMENT "Checking that core 1's runner is in RAM"
        VERBATIM)
    # ... and that it has the double coprocessor to itself (script-box.md §5).
    set(no_doubles core1_user core1_user_plan core1_places core1_regions core1_box core1_turns core1_clear core1_wait meter fault_rule)
    if (SOS_FEATURE_NATIVE)
        list(APPEND no_doubles run_core1 run_call load box_check)
    endif()
    list(TRANSFORM no_doubles APPEND .c.o)
    add_custom_command(TARGET sos POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DOBJECTS=${CMAKE_CURRENT_BINARY_DIR}/sos-objects.txt
                "-DREMOVE=${sos_outputs}" "-DALSO=${no_doubles}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/core1-doubles.cmake
        COMMENT "Checking that privileged code on core 1 uses no doubles"
        VERBATIM)
endif()
if (NOT SOS_TEST_COMMANDS)
    add_custom_command(TARGET sos POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DELF=$<TARGET_FILE:sos> "-DREMOVE=${sos_outputs}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/no-box.cmake
        COMMENT "Checking that `core1 box` isn't in the image"
        VERBATIM)
endif()

add_custom_target(provision
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/provision.sh -f ${SOS_FLASH_BYTES}
    USES_TERMINAL
    COMMENT "Writing the board's configuration (tools/provision.sh)"
)
# `ninja -C build provision-check` : the same with -n: builds the record and says where it
# would go (`just provision` shows this, then asks, then runs `provision`).
add_custom_target(provision-check
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/provision.sh -n -f ${SOS_FLASH_BYTES}
    USES_TERMINAL
    COMMENT "Checking the board's configuration record (tools/provision.sh -n)"
)

# `ninja -C build flash` : reboot into BOOTSEL if needed, load, verify, run. It goes through
# tools/flash.sh, which first checks the image's signing key against this machine's list of
# accepted keys, if it has one (the flash guard; "Flashing" in docs/development.md).
# `flash-check` does the check and flashes nothing.
find_program(PICOTOOL_EXE picotool)
if (PICOTOOL_EXE)
    add_custom_target(flash
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/flash.sh ${CMAKE_CURRENT_BINARY_DIR}/sos.bin
        DEPENDS sos
        USES_TERMINAL
        COMMENT "Flashing sos via picotool (tools/flash.sh)"
    )
endif()
add_custom_target(flash-check
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/flash.sh -n ${CMAKE_CURRENT_BINARY_DIR}/sos.bin
    DEPENDS sos
    USES_TERMINAL
    COMMENT "Checking the image's signing key (tools/flash.sh -n)"
)
