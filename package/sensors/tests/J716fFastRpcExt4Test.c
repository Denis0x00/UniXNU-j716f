/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit tests for J716fFastRpcCore + J716fExt4Ro. */
#include "../J716fExt4Ro.h"
#include "../J716fFastRpcCore.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

typedef struct {
    int opened;
    int closed;
    uint32_t off;
    const char *content;
} MockFs;

static int mock_open(void *ctx, const char *path, const char *mode) {
    MockFs *m = (MockFs *)ctx;
    (void)mode;
    if (strcmp(path, "/vendor/etc/sensors/sns_reg_config") == 0) {
        m->opened++;
        m->off = 0u;
        return 3;
    }
    return -2;
}

static int mock_close(void *ctx, int fd) {
    MockFs *m = (MockFs *)ctx;
    if (fd == 3) { m->closed++; return 0; }
    return -9;
}

static int mock_read(void *ctx, int fd, uint8_t *dst, uint32_t cap, uint32_t *out_read, int *out_eof) {
    MockFs *m = (MockFs *)ctx;
    if (fd != 3) return -9;
    const uint32_t total = (uint32_t)strlen(m->content);
    const uint32_t rem = (m->off < total) ? (total - m->off) : 0u;
    const uint32_t take = rem < cap ? rem : cap;
    if (take) memcpy(dst, m->content + m->off, take);
    m->off += take;
    *out_read = take;
    *out_eof = (take < cap) ? 1 : 0;
    return 0;
}

static int mock_stat(void *ctx, const char *path, J716fFrpcStat *out_st) {
    MockFs *m = (MockFs *)ctx;
    if (strcmp(path, "/vendor/etc/sensors/sns_reg_config") != 0) return -2;
    out_st->size = strlen(m->content);
    out_st->mode = 0100644u;
    out_st->ino = 42u;
    return 0;
}

static void test_smq_pack_and_unpack(void) {
    uint8_t dma[8192];
    int32_t cid = 100;
    uint32_t out_val = 0;
    J716fFrpcArg args[2] = {
        { &cid, sizeof(cid) },
        { &out_val, sizeof(out_val) },
    };
    J716fFrpcLayout lay;
    J716fFrpcMsg msg;
    const uint32_t sc = j716f_frpc_scalars(J716F_FRPC_RMID_INIT_ATTACH, 1u, 1u);
    assert(j716f_frpc_pack_invoke(dma, 0x180000000ULL, sizeof(dma),
                                  0, 1, 0x10102ULL,
                                  J716F_FRPC_HANDLE_INIT, sc, args, &lay, &msg) == 0);
    assert(msg.handle == J716F_FRPC_HANDLE_INIT);
    assert(msg.addr == 0x180000000ULL);
    assert(msg.size == 4096u);
    assert(rd32(dma + lay.arg_off[0]) == 100u);

    /* Simulate DSP writing output buffer */
    wr32(dma + lay.arg_off[1], 0xCAFE1234u);
    j716f_frpc_unpack_outputs(dma, &lay, args);
    assert(out_val == 0xCAFE1234u);
}

static void test_reverse_remotectl_and_apps_std(void) {
    MockFs m = {0, 0, 0, "version=1\n"};
    J716fAppsStdOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = &m;
    ops.open_file = mock_open;
    ops.close_file = mock_close;
    ops.read_file = mock_read;
    ops.stat_path = mock_stat;

    /* 1. remotectl_open("apps_std") */
    uint8_t in0[8];
    wr32(in0 + 0, 9u); wr32(in0 + 4, 32u);
    const char mod[] = "apps_std";
    J716fFrpcOutBuf req_bufs[2] = { {in0, 8u}, {(uint8_t *)mod, sizeof(mod)} };
    uint8_t in_wire[128], out_wire[512];
    uint32_t in_len = j716f_frpc_encode_outbufs(2u, req_bufs, in_wire, sizeof(in_wire));
    assert(in_len > 0u);

    uint32_t out_len = 0u;
    uint32_t rc = j716f_frpc_dispatch_reverse(&ops, 0u, j716f_frpc_scalars(0u, 2u, 2u),
                                              in_wire, in_len, out_wire, sizeof(out_wire), &out_len);
    assert(rc == 0u && out_len > 0u);
    J716fFrpcInBuf dec[2];
    assert(j716f_frpc_decode_inbufs(2u, out_wire, out_len, dec, 2u) == 0);
    assert(rd32(dec[0].ptr) == 1u && rd32(dec[0].ptr + 4) == 0u);

    /* 2. apps_std_fopen("/vendor/etc/sensors/sns_reg_config", "r") */
    const char path[] = "/vendor/etc/sensors/sns_reg_config";
    const char mode[] = "r";
    wr32(in0 + 0, sizeof(path)); wr32(in0 + 4, sizeof(mode));
    J716fFrpcOutBuf open_bufs[3] = { {in0, 8u}, {(uint8_t *)path, sizeof(path)}, {(uint8_t *)mode, sizeof(mode)} };
    in_len = j716f_frpc_encode_outbufs(3u, open_bufs, in_wire, sizeof(in_wire));
    rc = j716f_frpc_dispatch_reverse(&ops, 1u, j716f_frpc_scalars(0u, 3u, 1u),
                                     in_wire, in_len, out_wire, sizeof(out_wire), &out_len);
    assert(rc == 0u && m.opened == 1);
    assert(j716f_frpc_decode_inbufs(1u, out_wire, out_len, dec, 2u) == 0);
    assert(rd32(dec[0].ptr) == 3u);

    /* 3. apps_std_fread(fd=3, want=16) */
    wr32(in0 + 0, 3u); wr32(in0 + 4, 16u);
    J716fFrpcOutBuf rd_bufs[1] = { {in0, 8u} };
    in_len = j716f_frpc_encode_outbufs(1u, rd_bufs, in_wire, sizeof(in_wire));
    rc = j716f_frpc_dispatch_reverse(&ops, 1u, j716f_frpc_scalars(4u, 1u, 2u),
                                     in_wire, in_len, out_wire, sizeof(out_wire), &out_len);
    assert(rc == 0u);
    assert(j716f_frpc_decode_inbufs(2u, out_wire, out_len, dec, 2u) == 0);
    assert(rd32(dec[0].ptr) == 10u && rd32(dec[0].ptr + 4) == 1u);
    assert(memcmp(dec[1].ptr, "version=1\n", 10u) == 0);

    /* 4. apps_std_stat */
    wr32(in0 + 0, sizeof(path));
    J716fFrpcOutBuf st_bufs[2] = { {in0, 4u}, {(uint8_t *)path, sizeof(path)} };
    in_len = j716f_frpc_encode_outbufs(2u, st_bufs, in_wire, sizeof(in_wire));
    rc = j716f_frpc_dispatch_reverse(&ops, 1u, j716f_frpc_scalars(31u, 2u, 1u),
                                     in_wire, in_len, out_wire, sizeof(out_wire), &out_len);
    assert(rc == 0u);
    assert(j716f_frpc_decode_inbufs(1u, out_wire, out_len, dec, 2u) == 0);
    assert(dec[0].len == 96u);
    assert(rd32(dec[0].ptr + 40u) == 10u);

    /* 5. apps_std_fclose(3) */
    wr32(in0 + 0, 3u);
    in_len = j716f_frpc_encode_outbufs(1u, rd_bufs, in_wire, sizeof(in_wire));
    rc = j716f_frpc_dispatch_reverse(&ops, 1u, j716f_frpc_scalars(3u, 1u, 0u),
                                     in_wire, in_len, out_wire, sizeof(out_wire), &out_len);
    assert(rc == 0u && m.closed == 1);
}

/* Minimal synthetic 16-block ext4 image test for J716fExt4Ro */
static uint8_t gFakeExt4[16 * 4096];
static int fake_ext4_rd(void *ctx, uint64_t lba, uint32_t cnt, uint8_t *dst) {
    (void)ctx;
    if (lba + cnt > 16u) return -5;
    memcpy(dst, gFakeExt4 + lba * 4096u, cnt * 4096u);
    return 0;
}

static void test_ext4_ro(void) {
    memset(gFakeExt4, 0, sizeof(gFakeExt4));
    /* Superblock at offset 1024 */
    uint8_t *sb = gFakeExt4 + 1024;
    wr32(sb + 0x00, 16u);   /* inodes_count */
    wr32(sb + 0x04, 16u);   /* blocks_count */
    wr32(sb + 0x18, 2u);    /* log_block_size = 2 (4 KiB) */
    wr32(sb + 0x20, 16u);   /* blocks_per_group */
    wr32(sb + 0x28, 16u);   /* inodes_per_group */
    sb[0x38] = 0x53; sb[0x39] = 0xEF;
    sb[0x58] = 0x00; sb[0x59] = 0x01; /* inode_size = 256 */
    /* Group desc at block 1: inode table at block 2 */
    wr32(gFakeExt4 + 4096 + 8, 2u);
    /* Inode 2 (root dir) at block 2 + 1*256 */
    uint8_t *in2 = gFakeExt4 + 2 * 4096 + 256;
    in2[0] = 0xED; in2[1] = 0x41; /* S_IFDIR | 0755 */
    wr32(in2 + 4, 4096u);
    wr32(in2 + 0x20, 0x80000u); /* extents */
    uint8_t *ex2 = in2 + 0x28;
    ex2[0] = 0x0A; ex2[1] = 0xF3; ex2[2] = 1; ex2[4] = 4; /* 1 extent, depth 0 */
    wr32(ex2 + 12, 0u); ex2[16] = 1; wr32(ex2 + 20, 4u);  /* lblk 0 -> pblk 4 */
    /* Root dir block 4: entry "hello.txt" -> ino 3 */
    uint8_t *db = gFakeExt4 + 4 * 4096;
    wr32(db + 0, 3u); db[4] = 0x00; db[5] = 0x10; db[6] = 9; db[7] = 1;
    memcpy(db + 8, "hello.txt", 9);
    /* Inode 3 (file) at block 2 + 2*256 */
    uint8_t *in3 = gFakeExt4 + 2 * 4096 + 512;
    in3[0] = 0xA4; in3[1] = 0x81; /* S_IFREG | 0644 */
    wr32(in3 + 4, 11u);
    wr32(in3 + 0x20, 0x80000u);
    uint8_t *ex3 = in3 + 0x28;
    ex3[0] = 0x0A; ex3[1] = 0xF3; ex3[2] = 1; ex3[4] = 4;
    wr32(ex3 + 12, 0u); ex3[16] = 1; wr32(ex3 + 20, 5u);
    memcpy(gFakeExt4 + 5 * 4096, "hello-ext4!", 11);

    J716fExt4Vol vol;
    assert(j716f_ext4_mount(&vol, fake_ext4_rd, NULL, 0ULL, 16ULL) == 0);
    J716fExt4Node node;
    assert(j716f_ext4_lookup(&vol, "/hello.txt", &node) == 0);
    assert(node.size == 11ULL && !node.is_dir);
    char buf[32] = {0};
    size_t got = 0;
    assert(j716f_ext4_read(&vol, &node, 0ULL, buf, sizeof(buf), &got) == 0);
    assert(got == 11u && memcmp(buf, "hello-ext4!", 11u) == 0);
}

int main(void) {
    test_smq_pack_and_unpack();
    test_reverse_remotectl_and_apps_std();
    test_ext4_ro();
    printf("J716fFastRpcExt4Test: PASS\n");
    return 0;
}
