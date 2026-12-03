/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal, allocation-free, read-only ext4 filesystem reader for TB-J716F UFS
 * LUN 0 partitions (e.g., persist @ LBA 8 and vendor @ super_6).
 *
 * Supports 4 KiB blocks, extent trees (depth 0..2), regular files, directories,
 * and linear directory iteration. Host-testable under ASan/UBSan.
 */
#ifndef J716F_EXT4_RO_H
#define J716F_EXT4_RO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*J716fExt4ReadFn)(void *ctx, uint64_t lba4k, uint32_t count4k, uint8_t *dst);

typedef struct {
    J716fExt4ReadFn read_blocks;
    void *ctx;
    uint64_t part_first_lba;
    uint64_t part_blocks;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint16_t inode_size;
    uint16_t desc_size;
    uint8_t mounted;
    /* Scratch 4 KiB buffers inside volume struct (keeps kernel stack tiny!) */
    uint8_t blk_a[4096];
    uint8_t blk_b[4096];
    uint8_t blk_c[4096];
} J716fExt4Vol;

typedef struct {
    uint32_t ino;
    uint16_t mode;
    uint64_t size;
    uint8_t is_dir;
    uint8_t raw_inode[256];
} J716fExt4Node;

typedef struct {
    char name[96];
    uint32_t ino;
    uint8_t file_type;
} J716fExt4DirEnt;

int j716f_ext4_mount(J716fExt4Vol *vol, J716fExt4ReadFn read_blocks, void *ctx,
                     uint64_t part_first_lba, uint64_t part_blocks);

int j716f_ext4_lookup(J716fExt4Vol *vol, const char *path, J716fExt4Node *out);

int j716f_ext4_read(J716fExt4Vol *vol, const J716fExt4Node *node,
                    uint64_t offset, void *dst, size_t len, size_t *out_read);

/* Enumerate directory entries starting at byte offset *io_cursor.
 * Returns 1 when an entry is produced, 0 at end of directory, <0 on error. */
int j716f_ext4_readdir(J716fExt4Vol *vol, const J716fExt4Node *dir,
                       uint64_t *io_cursor, J716fExt4DirEnt *out);

#ifdef __cplusplus
}
#endif

#endif /* J716F_EXT4_RO_H */
