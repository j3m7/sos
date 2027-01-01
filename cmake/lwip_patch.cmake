# lwIP's sources with SOS's patches (src/net/patches), each made against one exact upstream file:
#
#   src/core/init.c    lwip-init-pool-check.patch: one compile-time sanity check removed, the one
#                      that wants TCP_WND to fit in the packet pool (#789). Why it doesn't apply
#                      here, what can still fill the pool, the evidence, and when to revisit: the
#                      comment at the top of the patch. Every other lwIP sanity check stays.
#   src/core/tcp_in.c  lwip-tcp-in-window.patch: four fixes from lwIP's master branch, after
#                      the 2.2.1 release the SDK pins, and four of SOS's own (which, and when to
#                      drop the patch: its comment).
#   src/core/tcp_out.c lwip-tcp-out-space.patch: how much more data the last segment waiting to be
#                      sent takes (its comment).
#   src/core/ipv4/dhcp.c lwip-dhcp-dns.patch: a lease's DNS servers go to SOS, which owns the list.
#   src/core/ipv4/etharp.c lwip-etharp-length.patch: a length check from lwIP's master branch.
#   src/core/ipv4/ip4.c lwip-ip4-length.patch: two length checks from lwIP's master branch, and
#                      the checksums of what is passed on.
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
set(SOS_LWIP_DHCP_UPSTREAM_SHA256
    f89cf1aacbd9a04dcb47a03c81a1a231331f4edb323d2e0cf26e640ca78c3453)
set(SOS_LWIP_DHCP_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-dhcp-dns.patch)
set(SOS_LWIP_ETHARP_UPSTREAM_SHA256
    8ee2c65e26eacf265ef34798aefd39aa9678296a64154d3d049b10f32e658f5d)
set(SOS_LWIP_ETHARP_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-etharp-length.patch)
set(SOS_LWIP_IP4_UPSTREAM_SHA256
    d4973142adede3b868036d5404df9a258ed632788d98969539dc21470b748ae6)
set(SOS_LWIP_IP4_PATCH ${CMAKE_CURRENT_LIST_DIR}/../src/net/patches/lwip-ip4-length.patch)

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

# sos_lwip_patched_sources(<lwIP root> <out dir> <init var> <tcp_in var> <tcp_out var> <dhcp var>
#                          <etharp var> <ip4 var>): the patched files.
function(sos_lwip_patched_sources root out_dir init_var tcp_in_var tcp_out_var dhcp_var etharp_var
         ip4_var)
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
             "pcb->mss = agreed_mss;"
             "pcb->snd_wnd = offered_wnd;"
        GONE "window not at default value" "rcv_ann_wnd = TCP_WND;")
    sos_lwip_patch_file(${root} src/core/tcp_out.c ${SOS_LWIP_TCP_OUT_PATCH}
        ${SOS_LWIP_TCP_OUT_UPSTREAM_SHA256} ${out_dir} tcp_out
        WANT "oversize = LWIP_MIN\\(pcb->unsent_oversize, space\\);"
        GONE "mss_local is too small")
    sos_lwip_patch_file(${root} src/core/ipv4/dhcp.c ${SOS_LWIP_DHCP_PATCH}
        ${SOS_LWIP_DHCP_UPSTREAM_SHA256} ${out_dir} dhcp
        WANT "sos_dhcp_dns\\(dns_addrs, n\\);"
        GONE "dns_setserver\\(")
    sos_lwip_patch_file(${root} src/core/ipv4/etharp.c ${SOS_LWIP_ETHARP_PATCH}
        ${SOS_LWIP_ETHARP_UPSTREAM_SHA256} ${out_dir} etharp
        WANT "if \\(p->len < SIZEOF_ETHARP_HDR\\) {")
    sos_lwip_patch_file(${root} src/core/ipv4/ip4.c ${SOS_LWIP_IP4_PATCH}
        ${SOS_LWIP_IP4_UPSTREAM_SHA256} ${out_dir} ip4
        WANT "MIB2_STATS_INC\\(mib2.ipinreceives\\);\n\n  if \\(p->len < IP_HLEN\\) {"
             "p->len >= \\(iphdr_hlen \\+ UDP_HLEN\\)" "if \\(!CHECKSUM_GEN_TCP\\) {"
        GONE "CHECKSUM_GEN_TCP \\|\\|")
    set(${init_var} ${init} PARENT_SCOPE)
    set(${tcp_in_var} ${tcp_in} PARENT_SCOPE)
    set(${tcp_out_var} ${tcp_out} PARENT_SCOPE)
    set(${dhcp_var} ${dhcp} PARENT_SCOPE)
    set(${etharp_var} ${etharp} PARENT_SCOPE)
    set(${ip4_var} ${ip4} PARENT_SCOPE)
endfunction()

# The firmware: the SDK's init.c, tcp_in.c, tcp_out.c, dhcp.c, etharp.c and ip4.c out of its
# libraries, the patched copies in.
function(sos_lwip_patched)
    sos_lwip_patched_sources(${PICO_LWIP_PATH} ${CMAKE_BINARY_DIR}/lwip_patched init tcp_in
        tcp_out dhcp etharp ip4)
    foreach(entry "pico_lwip_core|src/core/init.c|${init}" "pico_lwip_core|src/core/tcp_in.c|${tcp_in}"
            "pico_lwip_core|src/core/tcp_out.c|${tcp_out}"
            "pico_lwip_core4|src/core/ipv4/dhcp.c|${dhcp}"
            "pico_lwip_core4|src/core/ipv4/etharp.c|${etharp}"
            "pico_lwip_core4|src/core/ipv4/ip4.c|${ip4}")
        string(REPLACE "|" ";" entry "${entry}")
        list(GET entry 0 target)
        list(GET entry 1 file)
        list(GET entry 2 out)
        get_target_property(srcs ${target} INTERFACE_SOURCES)
        list(FIND srcs ${PICO_LWIP_PATH}/${file} at)
        if (at LESS 0)
            message(FATAL_ERROR "${target} doesn't list ${PICO_LWIP_PATH}/${file}: the SDK "
                "changed how it builds lwIP; cmake/lwip_patch.cmake must follow")
        endif()
        list(REMOVE_AT srcs ${at})
        list(INSERT srcs ${at} ${out})
        set_property(TARGET ${target} PROPERTY INTERFACE_SOURCES ${srcs})
    endforeach()
endfunction()
