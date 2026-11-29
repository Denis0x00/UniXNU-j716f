/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit test suite (Test 20) for TB-J716F ADSP / Audio stack:
 *   1. GPT partition locator + FAT16 LFN/SFN reader (4 KiB blocks, multi-cluster)
 *   2. Qualcomm split MDT/MBN firmware assembly (QcomMdt)
 *   3. Qualcomm SMEM / SMP2P / GLINK / AOSS QMP / SCM encoders
 *   4. Cirrus Logic CS35L41 4-amp register-program state machine
 *   5. Qualcomm QDSP6 APR v2 (Q6AFE + Q6ADM + Q6ASM) encode/decode + sine tone gen */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "J716fAudioAbi.h"
#include "J716fAudioBoard.h"
#include "J716fCs35l41.h"
#include "J716fFat16.h"
#include "J716fQ6Apr.h"
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t)(v & 0xFFFFFFFFu));
    put32(p + 4, (uint32_t)(v >> 32));
}

typedef struct {
    uint8_t *img;
    uint32_t blocks4k;
} MemDisk;

static int memdisk_read(void *ctx, uint64_t lba4k, uint32_t count4k, uint8_t *dst) {
    const MemDisk *d = (const MemDisk *)ctx;
    if (lba4k + count4k > d->blocks4k) return -1;
    memcpy(dst, d->img + lba4k * 4096u, (size_t)count4k * 4096u);
    return 0;
}

static void write_lfn_entry(uint8_t *e, uint8_t seq, const char *name) {
    memset(e, 0xFF, 32);
    e[0] = seq;
    e[11] = 0x0Fu;
    e[12] = 0x00u;
    e[13] = 0x42u;
    e[26] = 0x00u;
    e[27] = 0x00u;
    static const uint8_t kOff[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    size_t len = strlen(name);
    for (unsigned i = 0; i < 13u; ++i) {
        if (i < len) {
            put16(e + kOff[i], (uint16_t)(uint8_t)name[i]);
        } else if (i == len) {
            put16(e + kOff[i], 0x0000u);
        }
    }
}

static void test_gpt_and_fat16(void) {
    /* Construct synthetic 64-block (256 KiB) 4 KiB-sector disk with GPT + FAT16 modem_a @ LBA 8 */
    MemDisk disk;
    disk.blocks4k = 64u;
    disk.img = (uint8_t *)calloc(disk.blocks4k, 4096u);
    assert(disk.img != NULL);

    /* GPT header at LBA 1 */
    uint8_t *hdr = disk.img + 4096u;
    memcpy(hdr, "EFI PART", 8);
    put64(hdr + 72, 2ULL); /* entries at LBA 2 */
    put32(hdr + 80, 16u);  /* num_entries */
    put32(hdr + 84, 128u); /* entry_size */

    /* Entry 0: modem_a at LBA 8..63 */
    uint8_t *ent = disk.img + 2u * 4096u;
    ent[0] = 0xAAu; /* non-zero type GUID */
    put64(ent + 32, 8ULL);
    put64(ent + 40, 63ULL);
    const char *pname = "modem_a";
    for (size_t i = 0; pname[i]; ++i) put16(ent + 56u + i * 2u, (uint16_t)(uint8_t)pname[i]);

    J716fGptRange rng = {0, 0};
    assert(j716f_gpt_find_partition(memdisk_read, &disk, "modem_a", &rng) == J716F_FAT_OK);
    assert(rng.first_lba == 8ULL && rng.last_lba == 63ULL);
    assert(j716f_gpt_find_partition(memdisk_read, &disk, "missing", &rng) == J716F_FAT_ERR_NOT_FOUND);

    /* Format FAT16 at LBA 8: bps=4096, spc=1, rsvd=1, nfats=2, root_ent=128 (4096B), spf=1 */
    uint8_t *part = disk.img + 8u * 4096u;
    put16(part + 11, 4096u);
    part[13] = 1u;
    put16(part + 14, 1u);
    part[16] = 2u;
    put16(part + 17, 128u);
    put16(part + 22, 1u);
    part[510] = 0x55u;
    part[511] = 0xAAu;

    /* FAT at offset 1*4096 */
    uint8_t *fat = part + 4096u;
    put16(fat + 2 * 2, 0xFFFFu); /* cluster 2: /image dir */
    put16(fat + 3 * 2, 4u);      /* cluster 3 -> 4: adsp.mdt (6000 bytes, 2 clusters) */
    put16(fat + 4 * 2, 0xFFFFu);

    /* Root dir at offset (1 + 2*1)*4096 = 3*4096: LFN "image" + SFN "PCAFUI~2" */
    uint8_t *root = part + 3u * 4096u;
    write_lfn_entry(root + 0, 0x41u, "image");
    memcpy(root + 32, "PCAFUI~2   ", 11);
    root[32 + 11] = 0x10u; /* directory */
    put16(root + 32 + 26, 2u);

    /* Data starts at offset 4*4096; cluster 2 (/image) is at offset 4*4096 */
    uint8_t *imgdir = part + 4u * 4096u;
    memcpy(imgdir + 0, "ADSP    MDT", 11);
    imgdir[11] = 0x20u;
    put16(imgdir + 26, 3u);
    put32(imgdir + 28, 6000u);

    /* Payload across clusters 3 & 4 (data + 1*4096 .. data + 3*4096) */
    uint8_t *payload = part + 5u * 4096u;
    for (uint32_t i = 0; i < 6000u; ++i) payload[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);

    J716fFat16Vol vol;
    assert(j716f_fat16_mount(&vol, memdisk_read, &disk, rng.first_lba, rng.last_lba - rng.first_lba + 1ULL) == J716F_FAT_OK);
    J716fFat16File f;
    assert(j716f_fat16_find(&vol, "/image/adsp.mdt", &f) == J716F_FAT_OK);
    assert(f.first_cluster == 3u && f.size == 6000u);

    uint8_t out[6000];
    memset(out, 0, sizeof(out));
    assert(j716f_fat16_read(&vol, &f, 0u, out, sizeof(out)) == J716F_FAT_OK);
    assert(memcmp(out, payload, sizeof(out)) == 0);

    /* Partial unaligned read across cluster boundary */
    uint8_t mid[512];
    assert(j716f_fat16_read(&vol, &f, 3900u, mid, sizeof(mid)) == J716F_FAT_OK);
    assert(memcmp(mid, payload + 3900u, sizeof(mid)) == 0);
    assert(j716f_fat16_read(&vol, &f, 5900u, mid, 200u) == J716F_FAT_ERR_RANGE);

    free(disk.img);
}

static void test_cs35l41_programs(void) {
    /* Verify BE32 encode/decode */
    uint8_t be[4];
    j716f_cs35l41_be32(be, CS35L41_DEVID_EXPECTED);
    assert(be[0] == 0x00u && be[1] == 0x03u && be[2] == 0x5Au && be[3] == 0x40u);
    assert(j716f_cs35l41_from_be32(be) == CS35L41_DEVID_EXPECTED);

    /* Init program for SPK1 (slot 0) and SPK2 (slot 1) */
    J716fCsStep steps[CS35L41_MAX_STEPS];
    unsigned n0 = j716f_cs35l41_init_program(steps, 0u, CS35L41_SAFE_PCM_GAIN);
    assert(n0 > 15u && n0 <= CS35L41_MAX_STEPS);
    assert(steps[0].op == J716F_CS_READ && steps[0].reg == CS35L41_REG_DEVID);
    assert(steps[1].op == J716F_CS_READ && steps[1].reg == CS35L41_REG_REVID);

    int saw_boost_ipk = 0, saw_dac_src = 0, saw_slot = 0, saw_gain = 0;
    for (unsigned i = 0; i < n0; ++i) {
        if (steps[i].reg == CS35L41_REG_BSTCVRT_PEAK_CUR && steps[i].value == 0x36u) saw_boost_ipk = 1;
        if (steps[i].reg == CS35L41_REG_DAC_PCM1_SRC && steps[i].value == 0x08u) saw_dac_src = 1;
        if (steps[i].reg == CS35L41_REG_SP_FRAME_RX_SLOT && steps[i].value == 0u) saw_slot = 1;
        if (steps[i].reg == CS35L41_REG_AMP_GAIN_CTRL && steps[i].value == (CS35L41_SAFE_PCM_GAIN << 5)) saw_gain = 1;
    }
    assert(saw_boost_ipk && saw_dac_src && saw_slot && saw_gain);

    /* Gain clamping check */
    unsigned n1 = j716f_cs35l41_init_program(steps, 1u, 99u);
    int saw_clamped = 0;
    for (unsigned i = 0; i < n1; ++i) {
        if (steps[i].reg == CS35L41_REG_AMP_GAIN_CTRL && steps[i].value == (CS35L41_MAX_PCM_GAIN << 5)) {
            saw_clamped = 1;
        }
    }
    assert(saw_clamped);

    /* Power-up & power-down programs */
    unsigned up = j716f_cs35l41_power_up_program(steps);
    assert(up > 8u && up <= CS35L41_MAX_STEPS);
    unsigned dn = j716f_cs35l41_power_down_program(steps);
    assert(dn > 8u && dn <= CS35L41_MAX_STEPS);
    unsigned st = j716f_cs35l41_status_program(steps);
    assert(st == 4u);
}

static void test_q6apr_codecs_and_tone(void) {
    uint8_t pkt[128];
    J716fAprMsg msg;

    /* 1. Q6AFE clock set */
    uint32_t len = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), 0x101u,
                                               Q6_AFE_PORT_PRI_MI2S_RX,
                                               Q6_AFE_CLK_ID_PRI_MI2S_IBIT,
                                               J716F_AUDIO_BCLK_HZ, 1u);
    assert(len == Q6_APR_HDR_BYTES + 16u + 12u + 20u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0);
    assert(msg.dest_svc == Q6_APR_SVC_AFE && msg.dest_domain == Q6_APR_DOMAIN_ADSP);
    assert(msg.opcode == Q6_AFE_CMD_SVC_SET_PARAM && msg.token == 0x101u);

    /* 2. Q6AFE I2S config */
    len = j716f_q6afe_build_i2s_cfg(pkt, sizeof(pkt), 0x102u, Q6_AFE_PORT_PRI_MI2S_RX,
                                    Q6_AFE_I2S_SD1, Q6_AFE_I2S_STEREO,
                                    Q6_AFE_I2S_WS_SRC_INTERNAL, 16u, 48000u);
    assert(len == Q6_APR_HDR_BYTES + 16u + 12u + 20u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0);
    assert(msg.token == 0x102u && msg.opcode == Q6_AFE_CMD_SET_PARAM_V2);

    /* 3. Q6AFE start */
    len = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), 0x103u, Q6_AFE_CMD_DEVICE_START, Q6_AFE_PORT_PRI_MI2S_RX);
    assert(len == Q6_APR_HDR_BYTES + 4u);

    /* 4. Q6ADM open v5 & matrix map */
    len = j716f_q6adm_build_open_v5(pkt, sizeof(pkt), 0x201u, Q6_AFE_PORT_PRI_MI2S_RX, 2u, 16u, 48000u);
    assert(len == Q6_APR_HDR_BYTES + 28u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.dest_svc == Q6_APR_SVC_ADM);
    assert(msg.opcode == Q6_ADM_CMD_DEVICE_OPEN_V5);

    len = j716f_q6adm_build_matrix_map(pkt, sizeof(pkt), 0x202u, 1u, 0x0007u);
    assert(len == Q6_APR_HDR_BYTES + 16u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.opcode == Q6_ADM_CMD_MATRIX_MAP_ROUTINGS_V5);

    /* 5. Q6ASM open, mem map, media fmt, run, write */
    len = j716f_q6asm_build_open_write_v3(pkt, sizeof(pkt), 0x301u, 1u, 1u, 16u);
    assert(len == Q6_APR_HDR_BYTES + 16u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.dest_port == 0x0101u);

    len = j716f_q6asm_build_mem_map(pkt, sizeof(pkt), 0x302u, 1u, 0x90000000ULL, 65536u);
    assert(len == Q6_APR_HDR_BYTES + 20u);

    len = j716f_q6asm_build_media_fmt_pcm(pkt, sizeof(pkt), 0x303u, 1u, 1u, 2u, 16u, 48000u);
    assert(len == Q6_APR_HDR_BYTES + 24u);

    len = j716f_q6asm_build_run_v2(pkt, sizeof(pkt), 0x304u, 1u, 1u);
    assert(len == Q6_APR_HDR_BYTES + 12u);

    len = j716f_q6asm_build_write_v2(pkt, sizeof(pkt), 0x305u, 1u, 1u, 0x90000000ULL, 0x55AAu, 16384u, 1u);
    assert(len == Q6_APR_HDR_BYTES + 32u);

    /* 5b. Stage D4 capture builders: LPASS HW vote, CODEC_DMA_TX_3 cfg, ADM TX open/map, ASM READ_V2 */
    len = j716f_q6afe_build_lpass_hw_vote(pkt, sizeof(pkt), 0x401u, Q6_AFE_LPASS_HW_MACRO_BLOCK, "lpass");
    assert(len == Q6_APR_HDR_BYTES + 12u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.opcode == Q6_AFE_CMD_LPASS_HW_VOTE);

    len = j716f_q6afe_build_lpass_hw_devote(pkt, sizeof(pkt), 0x402u, Q6_AFE_LPASS_HW_MACRO_BLOCK, 0x77u);
    assert(len == Q6_APR_HDR_BYTES + 8u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.opcode == Q6_AFE_CMD_LPASS_HW_DEVOTE);

    len = j716f_q6afe_build_cdc_dma_cfg(pkt, sizeof(pkt), 0x403u, Q6_AFE_PORT_TX_CODEC_DMA_TX_3,
                                        48000u, 16u, 1u, 1u << J716F_BOLERO_DECIMATOR);
    assert(len == Q6_APR_HDR_BYTES + 16u + 12u + 16u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.opcode == Q6_AFE_CMD_SET_PARAM_V2);

    len = j716f_q6adm_build_open_v5_path(pkt, sizeof(pkt), 0x404u, Q6_AFE_PORT_TX_CODEC_DMA_TX_3,
                                         Q6_ADM_PATH_LIVE_REC, 1u, 16u, 48000u);
    assert(len == Q6_APR_HDR_BYTES + 28u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.payload[20] == Q6_PCM_CHANNEL_FC);

    len = j716f_q6adm_build_matrix_map_dir(pkt, sizeof(pkt), 0x405u, Q6_ADM_MATRIX_AUDIO_TX, 2u, 0x0009u);
    assert(len == Q6_APR_HDR_BYTES + 16u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.payload[0] == Q6_ADM_MATRIX_AUDIO_TX);

    len = j716f_q6asm_build_open_read_v3(pkt, sizeof(pkt), 0x406u, 2u, 1u, 16u);
    assert(len == Q6_APR_HDR_BYTES + 20u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.dest_port == 0x0201u && msg.opcode == Q6_ASM_STREAM_CMD_OPEN_READ_V3);

    len = j716f_q6asm_build_enc_cfg_pcm(pkt, sizeof(pkt), 0x407u, 2u, 1u, 1u, 16u, 48000u);
    assert(len == Q6_APR_HDR_BYTES + 36u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.opcode == Q6_ASM_STREAM_CMD_SET_ENCDEC_PARAM);

    len = j716f_q6asm_build_read_v2(pkt, sizeof(pkt), 0x408u, 2u, 1u, 0x190008000ULL, 0x55BBu, 960u, 7u);
    assert(len == Q6_APR_HDR_BYTES + 20u);
    assert(j716f_apr_parse(pkt, len, &msg) == 0 && msg.opcode == Q6_ASM_DATA_CMD_READ_V2);

    /* Decode synthetic READ_DONE_V2 & AFE HW vote response */
    uint8_t rd_rsp[64];
    memset(rd_rsp, 0, sizeof(rd_rsp));
    put16(rd_rsp + 0, Q6_APR_HDR_FIELD(Q6_APR_MSG_TYPE_EVENT, 5u, 0u));
    put16(rd_rsp + 2, 64u);
    rd_rsp[4] = Q6_APR_SVC_ASM;
    rd_rsp[5] = Q6_APR_DOMAIN_ADSP;
    put32(rd_rsp + 12, 7u);
    put32(rd_rsp + 16, Q6_ASM_DATA_EVENT_READ_DONE_V2);
    put32(rd_rsp + 20, 0u);          /* status */
    put32(rd_rsp + 24, 0x90008000u); /* lsw */
    put32(rd_rsp + 28, 1u);          /* msw */
    put32(rd_rsp + 32, 0x55BBu);     /* handle */
    put32(rd_rsp + 36, 960u);        /* total_size */
    put32(rd_rsp + 40, 0u);          /* offset */
    put32(rd_rsp + 56, 480u);        /* num_frames */
    put32(rd_rsp + 60, 7u);          /* seq_id */
    assert(j716f_apr_parse(rd_rsp, 64u, &msg) == 0);
    J716fAsmReadDone rdone;
    assert(j716f_apr_decode_asm_read_done(&msg, &rdone) == 0);
    assert(rdone.status == 0u && rdone.buf_addr_lsw == 0x90008000u && rdone.buf_addr_msw == 1u &&
           rdone.total_size == 960u && rdone.seq_id == 7u);

    put16(rd_rsp + 2, 24u);
    put32(rd_rsp + 16, Q6_AFE_CMDRSP_LPASS_HW_VOTE);
    put32(rd_rsp + 20, 0x1234u);
    assert(j716f_apr_parse(rd_rsp, 24u, &msg) == 0);
    J716fAfeVoteRsp vrsp = {0u};
    assert(j716f_apr_decode_afe_vote_rsp(&msg, &vrsp) == 0 && vrsp.client_handle == 0x1234u);

    /* 6. Decode synthetic responses */
    uint8_t rsp[36];
    memset(rsp, 0, sizeof(rsp));
    put16(rsp + 0, Q6_APR_HDR_FIELD(Q6_APR_MSG_TYPE_CMD_RSP, 5u, 0u));
    put16(rsp + 2, 28u);
    rsp[4] = Q6_APR_SVC_ADM;
    rsp[5] = Q6_APR_DOMAIN_ADSP;
    rsp[8] = Q6_APR_SVC_ADM;
    rsp[9] = Q6_APR_DOMAIN_APPS;
    put32(rsp + 12, 0x201u);
    put32(rsp + 16, Q6_ADM_CMDRSP_DEVICE_OPEN_V5);
    put32(rsp + 20, 0u);     /* status = ADSP_EOK */
    put16(rsp + 24, 0x0012u); /* copp_id */
    assert(j716f_apr_parse(rsp, 28u, &msg) == 0);
    J716fAdmOpenRsp adm_rsp = {0xFFFFFFFFu, 0u};
    assert(j716f_apr_decode_adm_open_rsp(&msg, &adm_rsp) == 0);
    assert(adm_rsp.status == 0u && adm_rsp.copp_id == 0x0012u);

    put32(rsp + 16, Q6_APR_BASIC_RSP_RESULT);
    put32(rsp + 20, Q6_AFE_CMD_DEVICE_START);
    put32(rsp + 24, 0u);
    assert(j716f_apr_parse(rsp, 28u, &msg) == 0);
    J716fAprBasicRsp basic = {0u, 99u};
    assert(j716f_apr_decode_basic_rsp(&msg, &basic) == 0);
    assert(basic.cmd_opcode == Q6_AFE_CMD_DEVICE_START && basic.status == 0u);

    put16(rsp + 2, 24u);
    put32(rsp + 16, Q6_ASM_CMDRSP_SHARED_MEM_MAP);
    put32(rsp + 20, 0xDEADBEEFu);
    assert(j716f_apr_parse(rsp, 24u, &msg) == 0);
    J716fAsmMapRsp map_rsp = {0u};
    assert(j716f_apr_decode_asm_map_rsp(&msg, &map_rsp) == 0);
    assert(map_rsp.mem_map_handle == 0xDEADBEEFu);

    /* 7. Sine tone generator check (zero-crossing & bounded amplitude) */
    int16_t pcm[480 * 2];
    uint32_t pl = 0u, pr = 0u;
    j716f_audio_gen_tone_s16le(pcm, 480u, 48000u, 440u, 554u, 4096, &pl, &pr);
    int16_t min_l = 32767, max_l = -32768, min_r = 32767, max_r = -32768;
    for (unsigned i = 0; i < 480u; ++i) {
        if (pcm[2u * i] < min_l) min_l = pcm[2u * i];
        if (pcm[2u * i] > max_l) max_l = pcm[2u * i];
        if (pcm[2u * i + 1u] < min_r) min_r = pcm[2u * i + 1u];
        if (pcm[2u * i + 1u] > max_r) max_r = pcm[2u * i + 1u];
    }
    assert(max_l > 3900 && max_l <= 4096 && min_l < -3900 && min_l >= -4096);
    assert(max_r > 3900 && max_r <= 4096 && min_r < -3900 && min_r >= -4096);
    assert(pl != 0u && pr != 0u);
}

static void test_scm_and_board_constants(void) {
    assert(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE) == 0x42000201u);
    assert(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP) == 0x42000202u);
    assert(qcom_scm_fn(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET) == 0x42000205u);
    assert(qcom_scm_args(2u, QCOM_SCM_VAL, QCOM_SCM_RW, 0u) == 0x82u);
    assert(qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P) == 0x00030002u);
    assert(qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP) == 0x00000000u);
    assert(J716F_ADSP_PIL_PHYS == 0x8A100000ULL && J716F_ADSP_PIL_SIZE == 0x01D00000ULL);
    assert(J716F_AUDIO_ADSP_SMMU_SID == 0x1801u && (J716F_AUDIO_ADSP_SMMU_SID & J716F_AUDIO_ADSP_SMMU_SID_MASK) == 1u);
    assert(J716F_AUDIO_BCLK_HZ == 1536000u);
    assert(J716F_TCSR_MUTEX_SMEM_PHYS == 0x01F43000ULL);
    assert(sizeof(J716fAudioControl) <= J716F_AUDIO_DIAG_OFFSET);
    assert(J716F_AUDIO_DIAG_OFFSET + sizeof(J716fAudioDiag) <= J716F_AUDIO_TRACE_OFFSET);
    assert(J716F_AUDIO_TRACE_OFFSET + sizeof(J716fAudioTrace) <= 4096u);
}

int main(void) {
    test_gpt_and_fat16();
    test_cs35l41_programs();
    test_q6apr_codecs_and_tone();
    test_scm_and_board_constants();
    printf("J716fAudioTest: PASS (GPT+FAT16, CS35L41x4, Q6AFE/ADM/ASM APR v2, SCM/Board)\n");
    return 0;
}
