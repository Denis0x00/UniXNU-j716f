/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "J716fFat16.h"
#include <string.h>

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static char to_lower_ascii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (to_lower_ascii(*a) != to_lower_ascii(*b)) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* Read an arbitrary byte range [byte_off, byte_off + len) inside the partition. */
static int part_read_bytes(const J716fFat16Vol *vol, uint64_t byte_off, void *dst, size_t len) {
    if (!vol || !vol->read_blocks || !dst) return J716F_FAT_ERR_ARG;
    if (len == 0) return J716F_FAT_OK;
    const uint64_t part_bytes = vol->part_blocks * 4096ULL;
    if (byte_off > part_bytes || len > part_bytes - byte_off) return J716F_FAT_ERR_RANGE;

    uint8_t blk[4096];
    uint8_t *out = (uint8_t *)dst;
    uint64_t cur = byte_off;
    size_t rem = len;
    while (rem > 0) {
        const uint64_t lba_rel = cur >> 12;
        const size_t off_in_blk = (size_t)(cur & 4095ULL);
        const size_t avail = 4096u - off_in_blk;
        const size_t take = rem < avail ? rem : avail;
        if (off_in_blk == 0 && take == 4096u) {
            /* Fast path: read full aligned 4 KiB blocks directly into dst (up to 32 blocks at a time). */
            uint32_t nblk = (uint32_t)(rem >> 12);
            if (nblk > 32u) nblk = 32u;
            if (vol->read_blocks(vol->ctx, vol->part_first_lba + lba_rel, nblk, out) != 0) {
                return J716F_FAT_ERR_IO;
            }
            const size_t done = (size_t)nblk * 4096u;
            out += done;
            cur += done;
            rem -= done;
            continue;
        }
        if (vol->read_blocks(vol->ctx, vol->part_first_lba + lba_rel, 1u, blk) != 0) {
            return J716F_FAT_ERR_IO;
        }
        memcpy(out, blk + off_in_blk, take);
        out += take;
        cur += take;
        rem -= take;
    }
    return J716F_FAT_OK;
}

int j716f_gpt_find_partition(J716fBlockReadFn read_blocks, void *ctx,
                             const char *name, J716fGptRange *out) {
    if (!read_blocks || !name || !name[0] || !out) return J716F_FAT_ERR_ARG;

    uint8_t blk[4096];
    if (read_blocks(ctx, 1ULL, 1u, blk) != 0) return J716F_FAT_ERR_IO;
    if (memcmp(blk, "EFI PART", 8) != 0) return J716F_FAT_ERR_FORMAT;

    const uint64_t entries_lba = rd64(blk + 72);
    const uint32_t num_entries = rd32(blk + 80);
    const uint32_t entry_size = rd32(blk + 84);
    if (entry_size < 128u || entry_size > 512u || (4096u % entry_size) != 0u ||
        num_entries == 0u || num_entries > 256u) {
        return J716F_FAT_ERR_FORMAT;
    }

    const uint32_t per_blk = 4096u / entry_size;
    const uint32_t total_blks = (num_entries + per_blk - 1u) / per_blk;
    for (uint32_t b = 0; b < total_blks; ++b) {
        if (read_blocks(ctx, entries_lba + b, 1u, blk) != 0) return J716F_FAT_ERR_IO;
        for (uint32_t i = 0; i < per_blk && b * per_blk + i < num_entries; ++i) {
            const uint8_t *e = blk + i * entry_size;
            /* Skip empty type GUID */
            uint8_t any = 0;
            for (unsigned g = 0; g < 16u; ++g) any |= e[g];
            if (!any) continue;
            const uint64_t first_lba = rd64(e + 32);
            const uint64_t last_lba = rd64(e + 40);
            if (last_lba < first_lba) continue;
            char ascii[37];
            unsigned pos = 0;
            for (unsigned k = 0; k < 36u; ++k) {
                uint16_t ch = rd16(e + 56u + k * 2u);
                if (ch == 0u) break;
                ascii[pos++] = (ch < 128u) ? (char)ch : '?';
            }
            ascii[pos] = '\0';
            if (ascii_ieq(ascii, name)) {
                out->first_lba = first_lba;
                out->last_lba = last_lba;
                return J716F_FAT_OK;
            }
        }
    }
    return J716F_FAT_ERR_NOT_FOUND;
}

int j716f_fat16_mount(J716fFat16Vol *vol, J716fBlockReadFn read_blocks, void *ctx,
                      uint64_t part_first_lba, uint64_t part_blocks) {
    if (!vol || !read_blocks || part_blocks < 2ULL) return J716F_FAT_ERR_ARG;
    memset(vol, 0, sizeof(*vol));
    vol->read_blocks = read_blocks;
    vol->ctx = ctx;
    vol->part_first_lba = part_first_lba;
    vol->part_blocks = part_blocks;

    uint8_t bpb[512];
    int rc = part_read_bytes(vol, 0ULL, bpb, sizeof(bpb));
    if (rc != J716F_FAT_OK) return rc;
    if (bpb[510] != 0x55u || bpb[511] != 0xAAu) return J716F_FAT_ERR_FORMAT;

    const uint32_t bps = rd16(bpb + 11);
    const uint32_t spc = bpb[13];
    const uint32_t rsvd = rd16(bpb + 14);
    const uint32_t nfats = bpb[16];
    const uint32_t root_ent = rd16(bpb + 17);
    const uint32_t spf = rd16(bpb + 22);
    if (bps < 512u || bps > J716F_FAT16_MAX_SECTOR_BYTES || (bps & (bps - 1u)) != 0u ||
        spc == 0u || (spc & (spc - 1u)) != 0u || nfats == 0u || root_ent == 0u || spf == 0u) {
        return J716F_FAT_ERR_FORMAT;
    }

    const uint32_t fat_off = rsvd * bps;
    const uint32_t fat_sz = spf * bps;
    const uint32_t root_off = (rsvd + nfats * spf) * bps;
    const uint32_t root_sz = root_ent * 32u;
    const uint32_t data_off = root_off + root_sz;
    const uint32_t clus_bytes = bps * spc;
    const uint64_t part_bytes = part_blocks * 4096ULL;
    if ((uint64_t)data_off >= part_bytes || clus_bytes == 0u || clus_bytes > 65536u) {
        return J716F_FAT_ERR_FORMAT;
    }

    vol->bytes_per_sector = bps;
    vol->sectors_per_cluster = spc;
    vol->cluster_bytes = clus_bytes;
    vol->fat_offset_bytes = fat_off;
    vol->fat_size_bytes = fat_sz;
    vol->root_offset_bytes = root_off;
    vol->root_size_bytes = root_sz;
    vol->data_offset_bytes = data_off;
    vol->max_clusters = fat_sz / 2u;
    return J716F_FAT_OK;
}

static int fat16_next_cluster(const J716fFat16Vol *vol, uint16_t clus, uint16_t *next) {
    if (clus < 2u || clus >= vol->max_clusters) return J716F_FAT_ERR_RANGE;
    uint8_t raw[2];
    int rc = part_read_bytes(vol, (uint64_t)vol->fat_offset_bytes + (uint64_t)clus * 2ULL, raw, 2u);
    if (rc != J716F_FAT_OK) return rc;
    *next = rd16(raw);
    return J716F_FAT_OK;
}

static void format_sfn(const uint8_t e[32], char out[16]) {
    unsigned pos = 0;
    int name_end = 7;
    while (name_end >= 0 && e[name_end] == ' ') --name_end;
    for (int i = 0; i <= name_end; ++i) out[pos++] = (char)e[i];
    int ext_end = 10;
    while (ext_end >= 8 && e[ext_end] == ' ') --ext_end;
    if (ext_end >= 8) {
        out[pos++] = '.';
        for (int i = 8; i <= ext_end; ++i) out[pos++] = (char)e[i];
    }
    out[pos] = '\0';
}

typedef struct {
    char name[128];
    uint8_t active;
} LfnAccum;

static void lfn_reset(LfnAccum *a) {
    a->active = 0;
    a->name[0] = '\0';
}

static void lfn_put_chunk(LfnAccum *a, const uint8_t e[32]) {
    const unsigned seq = (unsigned)(e[0] & 0x3Fu);
    if (seq == 0u || seq > 9u) {
        lfn_reset(a);
        return;
    }
    if (e[0] & 0x40u) {
        memset(a->name, 0, sizeof(a->name));
        a->active = 1u;
    }
    if (!a->active) return;
    static const uint8_t kOff[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    const unsigned base = (seq - 1u) * 13u;
    for (unsigned i = 0; i < 13u; ++i) {
        if (base + i >= sizeof(a->name) - 1u) break;
        const uint16_t u = rd16(e + kOff[i]);
        if (u == 0x0000u || u == 0xFFFFu) {
            a->name[base + i] = '\0';
            break;
        }
        a->name[base + i] = (u < 128u) ? (char)u : '?';
    }
}

static int scan_dir_chunk(const uint8_t *buf, size_t bytes, const char *target,
                          LfnAccum *lfn, int *hit, int *done, J716fFat16File *out) {
    for (size_t off = 0; off + 32u <= bytes; off += 32u) {
        const uint8_t *e = buf + off;
        if (e[0] == 0x00u) {
            *done = 1;
            return J716F_FAT_OK;
        }
        if (e[0] == 0xE5u) {
            lfn_reset(lfn);
            continue;
        }
        if (e[11] == 0x0Fu) {
            lfn_put_chunk(lfn, e);
            continue;
        }
        if (e[11] & 0x08u) { /* volume label */
            lfn_reset(lfn);
            continue;
        }
        char sfn[16];
        format_sfn(e, sfn);
        const int match = (lfn->active && ascii_ieq(lfn->name, target)) || ascii_ieq(sfn, target);
        lfn_reset(lfn);
        if (match) {
            out->first_cluster = rd16(e + 26);
            out->size = rd32(e + 28);
            out->attr = e[11];
            *hit = 1;
            *done = 1;
            return J716F_FAT_OK;
        }
    }
    return J716F_FAT_OK;
}

static int find_in_dir(const J716fFat16Vol *vol, uint16_t dir_cluster, int is_root,
                       const char *component, J716fFat16File *out) {
    uint8_t page[4096];
    LfnAccum lfn;
    lfn_reset(&lfn);
    int hit = 0, done = 0;

    if (is_root) {
        uint32_t rem = vol->root_size_bytes;
        uint64_t pos = vol->root_offset_bytes;
        while (rem > 0u && !done) {
            const uint32_t chunk = rem > sizeof(page) ? (uint32_t)sizeof(page) : rem;
            int rc = part_read_bytes(vol, pos, page, chunk);
            if (rc != J716F_FAT_OK) return rc;
            scan_dir_chunk(page, chunk, component, &lfn, &hit, &done, out);
            pos += chunk;
            rem -= chunk;
        }
        return hit ? J716F_FAT_OK : J716F_FAT_ERR_NOT_FOUND;
    }

    uint16_t clus = dir_cluster;
    for (unsigned guard = 0; guard < 1024u && clus >= 2u && clus < 0xFFF8u && !done; ++guard) {
        const uint64_t base = (uint64_t)vol->data_offset_bytes +
                              (uint64_t)(clus - 2u) * (uint64_t)vol->cluster_bytes;
        uint32_t rem = vol->cluster_bytes;
        uint64_t pos = base;
        while (rem > 0u && !done) {
            const uint32_t chunk = rem > sizeof(page) ? (uint32_t)sizeof(page) : rem;
            int rc = part_read_bytes(vol, pos, page, chunk);
            if (rc != J716F_FAT_OK) return rc;
            scan_dir_chunk(page, chunk, component, &lfn, &hit, &done, out);
            pos += chunk;
            rem -= chunk;
        }
        if (done) break;
        uint16_t next = 0;
        int rc = fat16_next_cluster(vol, clus, &next);
        if (rc != J716F_FAT_OK) return rc;
        clus = next;
    }
    return hit ? J716F_FAT_OK : J716F_FAT_ERR_NOT_FOUND;
}

int j716f_fat16_find(const J716fFat16Vol *vol, const char *path, J716fFat16File *out) {
    if (!vol || !path || !out) return J716F_FAT_ERR_ARG;
    while (*path == '/') ++path;
    if (!*path) return J716F_FAT_ERR_ARG;

    int is_root = 1;
    uint16_t dir_clus = 0;
    J716fFat16File cur;
    memset(&cur, 0, sizeof(cur));

    const char *p = path;
    while (*p) {
        char comp[J716F_FAT16_MAX_PATH];
        unsigned len = 0;
        while (*p && *p != '/') {
            if (len + 1u >= sizeof(comp)) return J716F_FAT_ERR_ARG;
            comp[len++] = *p++;
        }
        comp[len] = '\0';
        while (*p == '/') ++p;
        if (len == 0u) continue;

        int rc = find_in_dir(vol, dir_clus, is_root, comp, &cur);
        if (rc != J716F_FAT_OK) return rc;
        if (*p) {
            if ((cur.attr & 0x10u) == 0u) return J716F_FAT_ERR_NOT_FOUND;
            is_root = 0;
            dir_clus = cur.first_cluster;
        }
    }
    *out = cur;
    return J716F_FAT_OK;
}

int j716f_fat16_read(const J716fFat16Vol *vol, const J716fFat16File *file,
                     uint64_t offset, void *dst, size_t length) {
    if (!vol || !file || !dst) return J716F_FAT_ERR_ARG;
    if (length == 0u) return J716F_FAT_OK;
    if (offset > file->size || length > (uint64_t)file->size - offset) return J716F_FAT_ERR_RANGE;
    if (file->first_cluster < 2u) return J716F_FAT_ERR_FORMAT;

    uint16_t clus = file->first_cluster;
    const uint64_t skip_clusters = offset / vol->cluster_bytes;
    uint32_t clus_off = (uint32_t)(offset % vol->cluster_bytes);
    for (uint64_t i = 0; i < skip_clusters; ++i) {
        uint16_t next = 0;
        int rc = fat16_next_cluster(vol, clus, &next);
        if (rc != J716F_FAT_OK) return rc;
        if (next < 2u || next >= 0xFFF8u) return J716F_FAT_ERR_RANGE;
        clus = next;
    }

    uint8_t *out = (uint8_t *)dst;
    size_t rem = length;
    while (rem > 0u) {
        if (clus < 2u || clus >= 0xFFF8u) return J716F_FAT_ERR_RANGE;
        /* Coalesce contiguous clusters into one part_read_bytes call for speed. */
        uint16_t run_start = clus;
        uint32_t run_bytes = vol->cluster_bytes - clus_off;
        uint16_t next = 0;
        while (run_bytes < rem) {
            int rc = fat16_next_cluster(vol, clus, &next);
            if (rc != J716F_FAT_OK) return rc;
            if (next == (uint16_t)(clus + 1u) && next < 0xFFF8u && run_bytes <= 1024u * 1024u) {
                clus = next;
                run_bytes += vol->cluster_bytes;
            } else {
                break;
            }
        }
        const size_t take = rem < run_bytes ? rem : run_bytes;
        const uint64_t byte_pos = (uint64_t)vol->data_offset_bytes +
                                  (uint64_t)(run_start - 2u) * (uint64_t)vol->cluster_bytes +
                                  (uint64_t)clus_off;
        int rc = part_read_bytes(vol, byte_pos, out, take);
        if (rc != J716F_FAT_OK) return rc;
        out += take;
        rem -= take;
        clus_off = 0u;
        if (rem > 0u) {
            if (next == 0u) {
                rc = fat16_next_cluster(vol, clus, &next);
                if (rc != J716F_FAT_OK) return rc;
            }
            clus = next;
        }
    }
    return J716F_FAT_OK;
}
