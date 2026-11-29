/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal, allocation-free, read-only GPT partition locator + FAT16 (LFN/SFN)
 * reader for loading Qualcomm split ADSP firmware (/image/adsp.mdt + .bNN)
 * directly from the retail device's UFS LUN 4 modem_a / modem_b partition.
 * Pure C, zero IOKit dependencies; host-tested under ASan/UBSan. */
#ifndef J716F_FAT16_H
#define J716F_FAT16_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define J716F_FAT16_MAX_SECTOR_BYTES 4096u
#define J716F_FAT16_MAX_PATH         64u

typedef int (*J716fBlockReadFn)(void *ctx, uint64_t lba4k, uint32_t count4k, uint8_t *dst);

typedef enum {
    J716F_FAT_OK = 0,
    J716F_FAT_ERR_ARG = -1,
    J716F_FAT_ERR_IO = -2,
    J716F_FAT_ERR_NOT_FOUND = -3,
    J716F_FAT_ERR_FORMAT = -4,
    J716F_FAT_ERR_RANGE = -5,
} J716fFatStatus;

typedef struct {
    uint64_t first_lba;
    uint64_t last_lba;
} J716fGptRange;

typedef struct {
    J716fBlockReadFn read_blocks;
    void *ctx;
    uint64_t part_first_lba; /* 4 KiB LBA of partition start */
    uint64_t part_blocks;    /* 4 KiB block count of partition */
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t cluster_bytes;
    uint32_t fat_offset_bytes;
    uint32_t fat_size_bytes;
    uint32_t root_offset_bytes;
    uint32_t root_size_bytes;
    uint32_t data_offset_bytes;
    uint32_t max_clusters;
} J716fFat16Vol;

typedef struct {
    uint16_t first_cluster;
    uint32_t size;
    uint8_t attr;
} J716fFat16File;

/* Scan a 4 KiB-sector GPT (header at LBA 1) for an ASCII partition name (e.g. "modem_a"). */
int j716f_gpt_find_partition(J716fBlockReadFn read_blocks, void *ctx,
                             const char *name, J716fGptRange *out);

/* Mount a read-only FAT16 volume starting at part_first_lba (4 KiB blocks). */
int j716f_fat16_mount(J716fFat16Vol *vol, J716fBlockReadFn read_blocks, void *ctx,
                      uint64_t part_first_lba, uint64_t part_blocks);

/* Locate a file or directory by case-insensitive path like "image/adsp.mdt" or "/image/adsp.b00". */
int j716f_fat16_find(const J716fFat16Vol *vol, const char *path, J716fFat16File *out);

/* Read length bytes starting at offset from an opened FAT16 file into dst. */
int j716f_fat16_read(const J716fFat16Vol *vol, const J716fFat16File *file,
                     uint64_t offset, void *dst, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* J716F_FAT16_H */
