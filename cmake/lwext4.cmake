# lwext4 (lib/lwext4, docs/design/ext4.md §5.1): its sources and include paths, for the host
# tests and every image with a card. lwext4 reads SOS's configuration from
# config/lwext4/generated/ext4_config.h. Its files are compiled without SOS's warning set, as
# the other copies are; SOS's own files over it (src/fs/ext4_*.c) are not.

set(LWEXT4_DIR ${CMAKE_CURRENT_LIST_DIR}/../lib/lwext4)
set(LWEXT4_SOURCES
    ${LWEXT4_DIR}/src/ext4.c
    ${LWEXT4_DIR}/src/ext4_balloc.c
    ${LWEXT4_DIR}/src/ext4_bcache.c
    ${LWEXT4_DIR}/src/ext4_bitmap.c
    ${LWEXT4_DIR}/src/ext4_block_group.c
    ${LWEXT4_DIR}/src/ext4_blockdev.c
    ${LWEXT4_DIR}/src/ext4_crc32.c
    ${LWEXT4_DIR}/src/ext4_debug.c
    ${LWEXT4_DIR}/src/ext4_dir.c
    ${LWEXT4_DIR}/src/ext4_dir_idx.c
    ${LWEXT4_DIR}/src/ext4_extent.c
    ${LWEXT4_DIR}/src/ext4_fs.c
    ${LWEXT4_DIR}/src/ext4_hash.c
    ${LWEXT4_DIR}/src/ext4_ialloc.c
    ${LWEXT4_DIR}/src/ext4_inode.c
    ${LWEXT4_DIR}/src/ext4_journal.c
    ${LWEXT4_DIR}/src/ext4_mkfs.c
    ${LWEXT4_DIR}/src/ext4_super.c
    ${LWEXT4_DIR}/src/ext4_trans.c)
# Extended attributes (ext4_xattr.c, GPL-2.0-or-later; ext4.md §12, 11): built only where
# CONFIG_XATTR_ENABLE is 1, as H3's comparison does.
set(LWEXT4_XATTR_SOURCES ${LWEXT4_DIR}/src/ext4_xattr.c)
set(LWEXT4_INCLUDES ${CMAKE_CURRENT_LIST_DIR}/../config/lwext4 ${LWEXT4_DIR}/include)
# SOS's own code over lwext4: the allocator's counting and budget, the format parameters and
# the shape check. Each place that builds them gives ext4_mem_raw_alloc() and _free().
set(SOS_EXT4_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/../src/fs/ext4_format.c
    ${CMAKE_CURRENT_LIST_DIR}/../src/fs/ext4_mem.c
    ${CMAKE_CURRENT_LIST_DIR}/../src/fs/ext4_shape.c)
