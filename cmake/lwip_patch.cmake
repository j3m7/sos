# lwIP's sources with SOS's patches (src/net/patches), each made against one exact upstream file:
#
#   src/core/init.c    lwip-init-pool-check.patch: one compile-time sanity check removed, the one
#                      that wants TCP_WND to fit in the packet pool (#789). Why it doesn't apply
#                      here, what can still fill the pool, the evidence, and when to revisit: the
#                      comment at the top of the patch. Every other lwIP sanity check stays.
#   src/core/tcp_in.c  lwip-tcp-in-window.patch: four fixes from lwIP's master branch, after
#                      the 2.2.1 release the SDK pins, and two of SOS's own (which, and when to
#                      drop the patch: its comment).
#   src/core/tcp_out.c lwip-tcp-out-space.patch: how much more data the last segment waiting to be
#                      sent takes (its comment).
#
# The patched copies are made in the build directory when CMake runs and replace the SDK's files
# in pico_lwip_core's sources; tests/CMakeLists.txt makes the same copies for the host tests that
# build lwIP. A patch was made against the upstream file with the SHA-256 below: an lwIP update
# that changes the file stops the build until the patch is made again.
set(SOS_LWIP_INIT_UPSTREAM_SHA256 e79eface962c17e082bc6d2f9bc0eef16be4cbef1deca3e8248fc7b171b0a49f)
set(SOS_LWIP_INIT_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-init-pool-check.patch)
set(SOS_LWIP_TCP_IN_UPSTREAM_SHA256
    f79b20e6b123af2ed2cfc2b470fe982d0c88d1357fc5a11537bab9cd20d4b639)
set(SOS_LWIP_TCP_IN_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-tcp-in-window.patch)
set(SOS_LWIP_TCP_OUT_UPSTREAM_SHA256
    d8d8d5a54097114904f89f8c5602c937ef3b086933f2132a557698fc65d7e4af)
set(SOS_LWIP_TCP_OUT_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-tcp-out-space.patch)

# sos_lwip_patch_file(<lwIP root> <file under it> <patch> <upstream SHA-256> <out dir> <out var>
#                     [WANT <regex>...] [GONE <regex>...]): the file with the patch applied, as
# <out dir>/<its name>; its path in <out var>. The patched text must match every WANT and no GONE,
# so that a patch that applies but does the wrong thing still stops the build.
function(sos_lwip_patch_file root file patch sha out_dir out_var)
    cmake_parse_arguments(PARSE_ARGV 6 arg "" "" "WANT;GONE")
    set(in ${root}/${file})
    file(SHA256 ${in} have)
    if (NOT have STREQUAL sha)
        message(FATAL_ERROR "${in} is not the one ${patch} was made for. Check the reasons in "
            "the patch's comment still hold, apply its hunks by hand, regenerate it with "
            "diff -u --label ${file} --label ${file}, keep the comment, and record the new "
            "SHA-256 (sha256sum ${in}) in cmake/lwip_patch.cmake.")
    endif()
    find_program(SOS_PATCH_PROGRAM patch)
    if (NOT SOS_PATCH_PROGRAM)
        message(FATAL_ERROR "patch not found: it applies ${patch} (install patch, in Arch's "
            "base-devel)")
    endif()
    get_filename_component(name ${file} NAME)
    set(out ${out_dir}/${name})
    file(MAKE_DIRECTORY ${out_dir})
    execute_process(
        COMMAND ${SOS_PATCH_PROGRAM} --quiet --batch --no-backup-if-mismatch
                -o ${out}.tmp ${in} ${patch}
        RESULT_VARIABLE rc)
    if (NOT rc EQUAL 0)
        message(FATAL_ERROR "${patch} doesn't apply to ${in}")
    endif()
    file(READ ${out}.tmp patched)
    foreach(re IN LISTS arg_WANT)
        if (NOT patched MATCHES "${re}")
            message(FATAL_ERROR "${patch} applied to ${in} lacks \"${re}\"")
        endif()
    endforeach()
    foreach(re IN LISTS arg_GONE)
        if (patched MATCHES "${re}")
            message(FATAL_ERROR "${patch} applied to ${in} still has \"${re}\"")
        endif()
    endforeach()
    # Only a changed copy is written, so a rerun of CMake doesn't rebuild the file.
    configure_file(${out}.tmp ${out} COPYONLY)
    file(REMOVE ${out}.tmp)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${in} ${patch})
    set(${out_var} ${out} PARENT_SCOPE)
endfunction()

# sos_lwip_patched_sources(<lwIP root> <out dir> <init var> <tcp_in var> <tcp_out var>): the
# patched files.
function(sos_lwip_patched_sources root out_dir init_var tcp_in_var tcp_out_var)
    sos_lwip_patch_file(${root} src/core/init.c ${SOS_LWIP_INIT_PATCH}
        ${SOS_LWIP_INIT_UPSTREAM_SHA256} ${out_dir} init
        WANT "Removed by SOS"
        GONE "TCP_WND is larger than space provided by PBUF_POOL_SIZE")
    # One line from each fix (lwip-tcp-in-window.patch).
    sos_lwip_patch_file(${root} src/core/tcp_in.c ${SOS_LWIP_TCP_IN_PATCH}
        ${SOS_LWIP_TCP_IN_UPSTREAM_SHA256} ${out_dir} tcp_in
        WANT "right_wnd_edge = pcb->rcv_nxt \\+ pcb->rcv_wnd - seqno;"
             "if \\(tcplen >= pcb->rcv_wnd\\) {"
             "u32_t wnd_end = pcb->rcv_nxt \\+ pcb->rcv_wnd - 1;"
             "if \\(optidx >= tcphdr_optlen\\) {"
             "nothing left to send, so nothing to probe for"
             "pcb->mss = agreed_mss;")
    sos_lwip_patch_file(${root} src/core/tcp_out.c ${SOS_LWIP_TCP_OUT_PATCH}
        ${SOS_LWIP_TCP_OUT_UPSTREAM_SHA256} ${out_dir} tcp_out
        WANT "oversize = LWIP_MIN\\(pcb->unsent_oversize, space\\);"
        GONE "mss_local is too small")
    set(${init_var} ${init} PARENT_SCOPE)
    set(${tcp_in_var} ${tcp_in} PARENT_SCOPE)
    set(${tcp_out_var} ${tcp_out} PARENT_SCOPE)
endfunction()

# The firmware: the SDK's init.c, tcp_in.c and tcp_out.c out of pico_lwip_core, the patched copies in.
function(sos_lwip_patched)
    sos_lwip_patched_sources(${PICO_LWIP_PATH} ${CMAKE_BINARY_DIR}/lwip_patched init tcp_in
        tcp_out)
    get_target_property(srcs pico_lwip_core INTERFACE_SOURCES)
    foreach(pair "src/core/init.c|${init}" "src/core/tcp_in.c|${tcp_in}"
            "src/core/tcp_out.c|${tcp_out}")
        string(REPLACE "|" ";" pair "${pair}")
        list(GET pair 0 file)
        list(GET pair 1 out)
        list(FIND srcs ${PICO_LWIP_PATH}/${file} at)
        if (at LESS 0)
            message(FATAL_ERROR "pico_lwip_core doesn't list ${PICO_LWIP_PATH}/${file}: the SDK "
                "changed how it builds lwIP; cmake/lwip_patch.cmake must follow")
        endif()
        list(REMOVE_AT srcs ${at})
        list(INSERT srcs ${at} ${out})
    endforeach()
    set_property(TARGET pico_lwip_core PROPERTY INTERFACE_SOURCES ${srcs})
endfunction()
