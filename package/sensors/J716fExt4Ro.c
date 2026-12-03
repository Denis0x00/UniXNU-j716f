/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "J716fExt4Ro.h"

#include <string.h>

static inline uint16_t e_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t e_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static int ext4_read_blk(J716fExt4Vol *vol, uint64_t fs_blk, uint8_t *dst) {
    if (!vol || !vol->read_blocks || fs_blk >= vol->part_blocks) return -22;
    return vol->read_blocks(vol->ctx, vol->part_first_lba + fs_blk, 1u, dst);
}

int j716f_ext4_mount(J716fExt4Vol *vol, J716fExt4ReadFn read_blocks, void *ctx,
                     uint64_t part_first_lba, uint64_t part_blocks) {
    if (!vol || !read_blocks || part_blocks < 4ULL) return -22;
    memset(vol, 0, sizeof(*vol));
    vol->read_blocks = read_blocks;
    vol->ctx = ctx;
    vol->part_first_lba = part_first_lba;
    vol->part_blocks = part_blocks;

    if (ext4_read_blk(vol, 0ULL, vol->blk_a) != 0) return -5;
    const uint8_t *sb = vol->blk_a + 1024u;
    if (e_rd16(sb + 0x38u) != 0xEF53u) return -22;
    const uint32_t log_bsize = e_rd32(sb + 0x18u);
    if (log_bsize != 2u) return -95; /* 4 KiB blocks only */

    vol->inodes_count     = e_rd32(sb + 0x00u);
    vol->blocks_count     = e_rd32(sb + 0x04u);
    vol->blocks_per_group = e_rd32(sb + 0x20u);
    vol->inodes_per_group = e_rd32(sb + 0x28u);
    vol->inode_size       = e_rd16(sb + 0x58u);
    vol->desc_size        = e_rd16(sb + 0xFEu);
    if (vol->desc_size < 32u) vol->desc_size = 32u;
    if (vol->inodes_per_group == 0u || vol->inode_size < 128u || vol->inode_size > 256u) {
        return -22;
    }
    vol->mounted = 1u;
    return 0;
}

static int ext4_load_inode(J716fExt4Vol *vol, uint32_t ino, J716fExt4Node *out) {
    if (!vol || !vol->mounted || !out || ino == 0u || ino > vol->inodes_count) return -2;
    const uint32_t grp = (ino - 1u) / vol->inodes_per_group;
    const uint32_t idx = (ino - 1u) % vol->inodes_per_group;
    const uint64_t gdt_byte = (uint64_t)grp * (uint64_t)vol->desc_size;
    const uint64_t gdt_blk = 1ULL + (gdt_byte >> 12);
    const uint32_t gdt_off = (uint32_t)(gdt_byte & 4095ULL);
    if (gdt_off + vol->desc_size > 4096u) return -22;
    if (ext4_read_blk(vol, gdt_blk, vol->blk_a) != 0) return -5;

    const uint8_t *gd = vol->blk_a + gdt_off;
    uint64_t itable = e_rd32(gd + 8u);
    if (vol->desc_size >= 64u) {
        itable |= ((uint64_t)e_rd32(gd + 0x28u) << 32);
    }

    const uint64_t ino_byte = (uint64_t)idx * (uint64_t)vol->inode_size;
    const uint64_t ino_blk = itable + (ino_byte >> 12);
    const uint32_t ino_off = (uint32_t)(ino_byte & 4095ULL);
    if (ino_off + vol->inode_size > 4096u) return -22;
    if (ext4_read_blk(vol, ino_blk, vol->blk_a) != 0) return -5;

    memset(out, 0, sizeof(*out));
    out->ino = ino;
    memcpy(out->raw_inode, vol->blk_a + ino_off, vol->inode_size);
    out->mode = e_rd16(out->raw_inode + 0u);
    out->is_dir = ((out->mode & 0xF000u) == 0x4000u) ? 1u : 0u;
    const uint64_t sz_lo = e_rd32(out->raw_inode + 4u);
    const uint64_t sz_hi = out->is_dir ? 0ULL : (uint64_t)e_rd32(out->raw_inode + 0x6Cu);
    out->size = sz_lo | (sz_hi << 32);
    return 0;
}

/* Map logical 4 KiB block lblk of node -> physical fs_blk (0 = sparse/hole). */
static int ext4_map_block(J716fExt4Vol *vol, const J716fExt4Node *node,
                          uint32_t lblk, uint64_t *out_pblk) {
    *out_pblk = 0ULL;
    const uint32_t flags = e_rd32(node->raw_inode + 0x20u);
    if ((flags & 0x80000u) == 0u) {
        /* Direct block pointers (0..11) */
        if (lblk < 12u) {
            *out_pblk = e_rd32(node->raw_inode + 0x28u + lblk * 4u);
            return 0;
        }
        return -95;
    }

    const uint8_t *cur = node->raw_inode + 0x28u;
    uint32_t cur_cap = 60u;
    for (unsigned level = 0; level < 4u; ++level) {
        if (cur_cap < 12u || e_rd16(cur + 0u) != 0xF30Au) return -22;
        const uint16_t entries = e_rd16(cur + 2u);
        const uint16_t depth   = e_rd16(cur + 6u);
        if (12u + (uint32_t)entries * 12u > cur_cap) return -22;

        if (depth == 0u) {
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t *e = cur + 12u + i * 12u;
                const uint32_t ee_blk = e_rd32(e + 0u);
                const uint16_t ee_len = (uint16_t)(e_rd16(e + 4u) & 0x7FFFu);
                if (lblk >= ee_blk && lblk < ee_blk + ee_len) {
                    const uint64_t start = (uint64_t)e_rd32(e + 8u) |
                                           ((uint64_t)e_rd16(e + 6u) << 32);
                    *out_pblk = start + (uint64_t)(lblk - ee_blk);
                    return 0;
                }
            }
            return 0; /* hole */
        }

        /* Internal index node: pick last entry with ei_block <= lblk */
        int pick = -1;
        for (uint16_t i = 0; i < entries; ++i) {
            const uint8_t *e = cur + 12u + i * 12u;
            const uint32_t ei_blk = e_rd32(e + 0u);
            if (ei_blk <= lblk) pick = (int)i;
            else break;
        }
        if (pick < 0) return 0;
        const uint8_t *pe = cur + 12u + (uint32_t)pick * 12u;
        const uint64_t leaf = (uint64_t)e_rd32(pe + 4u) | ((uint64_t)e_rd16(pe + 8u) << 32);
        if (ext4_read_blk(vol, leaf, vol->blk_c) != 0) return -5;
        cur = vol->blk_c;
        cur_cap = 4096u;
    }
    return -22;
}

int j716f_ext4_read(J716fExt4Vol *vol, const J716fExt4Node *node,
                    uint64_t offset, void *dst, size_t len, size_t *out_read) {
    if (out_read) *out_read = 0u;
    if (!vol || !vol->mounted || !node || (!dst && len > 0u)) return -22;
    if (offset >= node->size || len == 0u) return 0;
    uint64_t avail = node->size - offset;
    size_t todo = (avail < (uint64_t)len) ? (size_t)avail : len;
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;

    while (done < todo) {
        const uint64_t pos = offset + done;
        const uint32_t lblk = (uint32_t)(pos >> 12);
        const uint32_t boff = (uint32_t)(pos & 4095ULL);
        const size_t take = (todo - done < 4096u - boff) ? (todo - done) : (4096u - boff);

        uint64_t pblk = 0ULL;
        const int rc = ext4_map_block(vol, node, lblk, &pblk);
        if (rc != 0) return rc;
        if (pblk == 0ULL) {
            memset(out + done, 0, take);
        } else {
            if (ext4_read_blk(vol, pblk, vol->blk_b) != 0) return -5;
            memcpy(out + done, vol->blk_b + boff, take);
        }
        done += take;
    }
    if (out_read) *out_read = done;
    return 0;
}

int j716f_ext4_readdir(J716fExt4Vol *vol, const J716fExt4Node *dir,
                       uint64_t *io_cursor, J716fExt4DirEnt *out) {
    if (!vol || !vol->mounted || !dir || !dir->is_dir || !io_cursor || !out) return -22;
    while (*io_cursor + 8ULL <= dir->size) {
        const uint32_t lblk = (uint32_t)(*io_cursor >> 12);
        const uint32_t boff = (uint32_t)(*io_cursor & 4095ULL);
        if (boff + 8u > 4096u) {
            *io_cursor = ((uint64_t)lblk + 1ULL) << 12;
            continue;
        }
        uint64_t pblk = 0ULL;
        int rc = ext4_map_block(vol, dir, lblk, &pblk);
        if (rc != 0) return rc;
        if (pblk == 0ULL) {
            *io_cursor = ((uint64_t)lblk + 1ULL) << 12;
            continue;
        }
        if (ext4_read_blk(vol, pblk, vol->blk_b) != 0) return -5;

        const uint8_t *e = vol->blk_b + boff;
        const uint32_t c_ino = e_rd32(e + 0u);
        const uint16_t rec_len = e_rd16(e + 4u);
        const uint8_t name_len = e[6];
        const uint8_t ftype = e[7];
        if (rec_len < 8u || boff + rec_len > 4096u) {
            *io_cursor = ((uint64_t)lblk + 1ULL) << 12;
            continue;
        }
        *io_cursor += rec_len;
        if (c_ino == 0u || name_len == 0u || 8u + name_len > rec_len) continue;

        memset(out, 0, sizeof(*out));
        out->ino = c_ino;
        out->file_type = ftype;
        const size_t copy = (name_len < sizeof(out->name) - 1u)
                                ? (size_t)name_len
                                : (sizeof(out->name) - 1u);
        memcpy(out->name, e + 8u, copy);
        out->name[copy] = '\0';
        return 1;
    }
    return 0;
}

int j716f_ext4_lookup(J716fExt4Vol *vol, const char *path, J716fExt4Node *out) {
    if (!vol || !vol->mounted || !path || !out) return -22;
    J716fExt4Node cur;
    int rc = ext4_load_inode(vol, 2u, &cur);
    if (rc != 0) return rc;

    const char *p = path;
    while (*p == '/') ++p;
    while (*p) {
        if (!cur.is_dir) return -20;
        char comp[96];
        size_t clen = 0u;
        while (*p && *p != '/') {
            if (clen + 1u >= sizeof(comp)) return -36;
            comp[clen++] = *p++;
        }
        comp[clen] = '\0';
        while (*p == '/') ++p;
        if (clen == 0u) continue;

        uint64_t cursor = 0ULL;
        J716fExt4DirEnt de;
        int found = 0;
        while ((rc = j716f_ext4_readdir(vol, &cur, &cursor, &de)) > 0) {
            if (strcmp(de.name, comp) == 0) {
                found = 1;
                break;
            }
        }
        if (rc < 0) return rc;
        if (!found) return -2;
        rc = ext4_load_inode(vol, de.ino, &cur);
        if (rc != 0) return rc;
    }
    *out = cur;
    return 0;
}
