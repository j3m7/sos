# wolfSSH files with SOS's patches (src/ssh/patches/), made in the build directory when CMake runs.
#
# src/wolfsftp.c, the SFTP server (SOS_WOLFSFTP_C; the firmware and the host tests compile it
# through src/ssh/sftp_wolf.c, which includes that file):
#   1. wolfsftp-dirs-full.patch: a port's own limit on OPENDIR's directory-handle cap
#      (WOLFSSH_SFTP_DIRS_FULL, 0 upstream), so a directory over SOS's limits is refused with the
#      same FAILURE status as wolfSSH's own cap. Until #1196 it was wolfsftp-fatfs-setstat.patch,
#      which also brought SETSTAT and FSETSTAT back under wolfSSH's FatFs port (#676); under the
#      user file system SOS builds now, upstream compiles them.
#   2. wolfsftp-permission-denied.patch: SOS's own: a port may say with which status a failed file
#      call is answered (WOLFSSH_SFTP_FAIL_STATUS), so a refusal for want of a right is
#      SSH_FX_PERMISSION_DENIED, not FAILURE or NOFILE.
#   3. wolfsftp-long-paths.patch: SOS's own, for paths of up to 511 bytes (#1427;
#      src/ssh/sftp_wolf.c sets WOLFSSH_MAX_FILENAME to 512 for wolfsftp.c alone): the client's
#      saved offsets check a name against their own field.
#   4. wolfsftp-no-memory.patch: SOS's own: a request there is no memory for ends the session, with
#      WS_MEMORY_E as the reason.
# src/internal.c (SOS_WOLFSSH_INTERNAL_C; it takes the place of upstream's in the wolfSSH sources
# of the firmware, cmake/wolfssh_pico.cmake, and of the host tests):
#   1. wolfssh-channel-grow.patch: SOS's own wolfSSH_ChannelGrowWindow(), so an SFTP channel's
#      window grows from the shells' 4 KB to 16 KB (src/ssh/pico-sshd/server.c).
#   2. wolfssh-preauth-packet.patch: SOS's own limit on a packet's size until the user is
#      authenticated (WOLFSSH_PREAUTH_MAX_PACKET_SZ, config/user_settings.h; 35,000 bytes after).
#   3. wolfssh-client.patch: SOS's own, for its client (docs/design/ssh-client.md): a password
#      callback that isn't ready yet, the largest packet a client takes
#      (WOLFSSH_CLIENT_MAX_PACKET_SZ), its terminal's type and size, and two large buffers on the
#      heap instead of the stack.
#   4. wolfssh-rekey-no-memory.patch: SOS's own: a client with no memory for a new exchange of keys
#      ends the session.
#
# Each file's patches were made against the upstream file with the SHA-256 below; a wolfSSH update
# that changes it must make them again (or drop them, once upstream has the change: each patch's
# header says which commit it carries).
set(SOS_WOLFSFTP_UPSTREAM_SHA256 9d6fa396cdd47900b75d607f401e65adcc858750bb76b41258b9ad27a03504cb)
set(SOS_WOLFSSH_INTERNAL_UPSTREAM_SHA256
    2b39df64e51ea030d325d51a47b3468869572136221649dc5200764256b46d10)
set(SOS_WOLFSSH_PATCHES ${CMAKE_CURRENT_LIST_DIR}/../src/ssh/patches)

include(${CMAKE_CURRENT_LIST_DIR}/patch_copy.cmake)

# ${root}/src/${name}, checked against ${sha}, with the patches applied in order: the copy's path
# in ${out_var} (caller's scope).
function(sos_wolfssh_patch_file root name sha out_var)
    sos_patch_copy(${root}/src/${name} ${CMAKE_BINARY_DIR}/wolfssh_patched/${name} ${sha}
        cmake/wolfssh_patch.cmake out ${ARGN})
    set(${out_var} ${out} PARENT_SCOPE)
endfunction()

# Sets SOS_WOLFSFTP_C (in the caller's scope) to the patched copy of ${root}/src/wolfsftp.c.
function(sos_wolfsftp_patched root)
    sos_wolfssh_patch_file(${root} wolfsftp.c ${SOS_WOLFSFTP_UPSTREAM_SHA256} out
        ${SOS_WOLFSSH_PATCHES}/wolfsftp-dirs-full.patch
        ${SOS_WOLFSSH_PATCHES}/wolfsftp-permission-denied.patch
        ${SOS_WOLFSSH_PATCHES}/wolfsftp-long-paths.patch
        ${SOS_WOLFSSH_PATCHES}/wolfsftp-no-memory.patch)
    set(SOS_WOLFSFTP_C ${out} PARENT_SCOPE)
endfunction()

# Sets SOS_WOLFSSH_INTERNAL_C (in the caller's scope) to the patched copy of
# ${root}/src/internal.c.
function(sos_wolfssh_internal_patched root)
    sos_wolfssh_patch_file(${root} internal.c ${SOS_WOLFSSH_INTERNAL_UPSTREAM_SHA256} out
        ${SOS_WOLFSSH_PATCHES}/wolfssh-channel-grow.patch
        ${SOS_WOLFSSH_PATCHES}/wolfssh-preauth-packet.patch
        ${SOS_WOLFSSH_PATCHES}/wolfssh-client.patch
        ${SOS_WOLFSSH_PATCHES}/wolfssh-rekey-no-memory.patch)
    set(SOS_WOLFSSH_INTERNAL_C ${out} PARENT_SCOPE)
endfunction()
