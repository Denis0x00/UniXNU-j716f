/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "J716fQ6Apr.h"
#include <string.h>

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

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_apr_hdr(uint8_t *dst, uint16_t pkt_size, uint8_t svc,
                          uint16_t src_port, uint16_t dest_port,
                          uint32_t token, uint32_t opcode) {
    put16(dst + 0, Q6_APR_SEQ_CMD_HDR);
    put16(dst + 2, pkt_size);
    dst[4] = svc;
    dst[5] = Q6_APR_DOMAIN_APPS;
    put16(dst + 6, src_port);
    dst[8] = svc;
    dst[9] = Q6_APR_DOMAIN_ADSP;
    put16(dst + 10, dest_port);
    put32(dst + 12, token);
    put32(dst + 16, opcode);
}

int j716f_apr_parse(const uint8_t *buf, size_t len, J716fAprMsg *out) {
    if (!buf || !out || len < Q6_APR_HDR_BYTES) return -1;
    const uint16_t hdr_field = get16(buf + 0);
    const uint16_t pkt_size = get16(buf + 2);
    const uint32_t hdr_bytes = (uint32_t)(((hdr_field >> 4) & 0xFu) * 4u);
    if (hdr_bytes < Q6_APR_HDR_BYTES || pkt_size < hdr_bytes || pkt_size > len) return -2;
    out->hdr_field = hdr_field;
    out->pkt_size = pkt_size;
    out->src_svc = buf[4];
    out->src_domain = buf[5];
    out->src_port = get16(buf + 6);
    out->dest_svc = buf[8];
    out->dest_domain = buf[9];
    out->dest_port = get16(buf + 10);
    out->token = get32(buf + 12);
    out->opcode = get32(buf + 16);
    out->payload = buf + hdr_bytes;
    out->payload_size = pkt_size - hdr_bytes;
    return 0;
}

int j716f_apr_decode_basic_rsp(const J716fAprMsg *msg, J716fAprBasicRsp *out) {
    if (!msg || !out || msg->opcode != Q6_APR_BASIC_RSP_RESULT || msg->payload_size < 8u) return -1;
    out->cmd_opcode = get32(msg->payload + 0);
    out->status = get32(msg->payload + 4);
    return 0;
}

int j716f_apr_decode_adm_open_rsp(const J716fAprMsg *msg, J716fAdmOpenRsp *out) {
    if (!msg || !out || msg->opcode != Q6_ADM_CMDRSP_DEVICE_OPEN_V5 || msg->payload_size < 8u) return -1;
    out->status = get32(msg->payload + 0);
    out->copp_id = get16(msg->payload + 4);
    return 0;
}

int j716f_apr_decode_asm_map_rsp(const J716fAprMsg *msg, J716fAsmMapRsp *out) {
    if (!msg || !out || msg->opcode != Q6_ASM_CMDRSP_SHARED_MEM_MAP || msg->payload_size < 4u) return -1;
    out->mem_map_handle = get32(msg->payload + 0);
    return 0;
}

int j716f_apr_decode_asm_write_done(const J716fAprMsg *msg, J716fAsmWriteDone *out) {
    if (!msg || !out || msg->opcode != Q6_ASM_DATA_EVENT_WRITE_DONE_V2 || msg->payload_size < 16u) return -1;
    out->buf_addr_lsw = get32(msg->payload + 0);
    out->buf_addr_msw = get32(msg->payload + 4);
    out->mem_map_handle = get32(msg->payload + 8);
    out->status = get32(msg->payload + 12);
    return 0;
}

int j716f_apr_decode_asm_read_done(const J716fAprMsg *msg, J716fAsmReadDone *out) {
    if (!msg || !out || msg->opcode != Q6_ASM_DATA_EVENT_READ_DONE_V2 || msg->payload_size < 24u) return -1;
    memset(out, 0, sizeof(*out));
    out->status         = get32(msg->payload + 0);
    out->buf_addr_lsw   = get32(msg->payload + 4);
    out->buf_addr_msw   = get32(msg->payload + 8);
    out->mem_map_handle = get32(msg->payload + 12);
    out->total_size     = get32(msg->payload + 16);
    out->offset         = get32(msg->payload + 20);
    if (msg->payload_size >= 40u) out->num_frames = get32(msg->payload + 36);
    if (msg->payload_size >= 44u) out->seq_id     = get32(msg->payload + 40);
    return 0;
}

int j716f_apr_decode_afe_vote_rsp(const J716fAprMsg *msg, J716fAfeVoteRsp *out) {
    if (!msg || !out || msg->opcode != Q6_AFE_CMDRSP_LPASS_HW_VOTE || msg->payload_size < 4u) return -1;
    out->client_handle = get32(msg->payload + 0);
    return 0;
}

/* Helper: AFE_PORT_CMD_SET_PARAM_V2 inline payload (16B cmd + 12B param_data + param_bytes) */
static uint32_t build_afe_set_param_v2(uint8_t *dst, size_t cap, uint32_t token,
                                       uint16_t port_id, uint32_t module_id, uint32_t param_id,
                                       const uint8_t *param, uint16_t param_size) {
    const uint16_t payload_size = (uint16_t)(12u + param_size);
    const uint32_t total = Q6_APR_HDR_BYTES + 16u + payload_size;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_AFE, 0u, 0u, token, Q6_AFE_CMD_SET_PARAM_V2);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    /* struct afe_port_cmd_set_param_v2 (inline: addr=0, handle=0) */
    put16(p + 0, port_id);
    put16(p + 2, payload_size);
    put32(p + 4, 0u);
    put32(p + 8, 0u);
    put32(p + 12, 0u);
    /* struct afe_port_param_data_v2 */
    p += 16u;
    put32(p + 0, module_id);
    put32(p + 4, param_id);
    put16(p + 8, param_size);
    put16(p + 10, 0u);
    memcpy(p + 12u, param, param_size);
    return total;
}

/* Helper: AFE_SVC_CMD_SET_PARAM inline payload (16B svc_cmd + 12B param_data + param_bytes) */
static uint32_t build_afe_svc_set_param(uint8_t *dst, size_t cap, uint32_t token,
                                        uint32_t module_id, uint32_t param_id,
                                        const uint8_t *param, uint16_t param_size) {
    const uint32_t payload_size = 12u + (uint32_t)param_size;
    const uint32_t total = Q6_APR_HDR_BYTES + 16u + payload_size;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_AFE, 0u, 0u, token, Q6_AFE_CMD_SVC_SET_PARAM);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    /* struct afe_svc_cmd_set_param (inline: addr=0, handle=0) */
    put32(p + 0, payload_size);
    put32(p + 4, 0u);
    put32(p + 8, 0u);
    put32(p + 12, 0u);
    /* struct afe_port_param_data_v2 */
    p += 16u;
    put32(p + 0, module_id);
    put32(p + 4, param_id);
    put16(p + 8, param_size);
    put16(p + 10, 0u);
    memcpy(p + 12u, param, param_size);
    return total;
}

uint32_t j716f_q6afe_build_clock_set(uint8_t *dst, size_t cap, uint32_t token,
                                     uint16_t port_id, uint32_t clk_id, uint32_t freq_hz, uint32_t enable) {
    (void)port_id;
    /* struct afe_clk_set (20 bytes) sent via AFE_SVC_CMD_SET_PARAM (port=NULL in mainline q6afe.c) */
    uint8_t cset[20];
    put32(cset + 0, 1u); /* AFE_API_VERSION_CLOCK_SET */
    put32(cset + 4, clk_id);
    put32(cset + 8, freq_hz);
    put16(cset + 12, Q6_AFE_CLK_ATTR_COUPLE_NO);
    put16(cset + 14, Q6_AFE_CLK_ROOT_DEFAULT);
    put32(cset + 16, enable ? 1u : 0u);
    return build_afe_svc_set_param(dst, cap, token,
                                   Q6_AFE_MODULE_CLOCK_SET, Q6_AFE_PARAM_CLOCK_SET,
                                   cset, (uint16_t)sizeof(cset));
}

uint32_t j716f_q6afe_build_i2s_cfg(uint8_t *dst, size_t cap, uint32_t token,
                                   uint16_t port_id, uint16_t sd_line, uint16_t mono_stereo,
                                   uint16_t ws_src, uint16_t bit_width, uint32_t sample_rate) {
    /* struct afe_param_id_i2s_cfg (20 bytes) */
    uint8_t cfg[20];
    put32(cfg + 0, 1u); /* AFE_API_VERSION_I2S_CONFIG */
    put16(cfg + 4, bit_width);
    put16(cfg + 6, sd_line);
    put16(cfg + 8, mono_stereo);
    put16(cfg + 10, ws_src);
    put32(cfg + 12, sample_rate);
    put16(cfg + 16, 0u); /* AFE_LINEAR_PCM_DATA */
    put16(cfg + 18, 0u);
    return build_afe_set_param_v2(dst, cap, token, port_id,
                                  Q6_AFE_MODULE_AUDIO_DEV_IF, Q6_AFE_PARAM_I2S_CONFIG,
                                  cfg, (uint16_t)sizeof(cfg));
}

uint32_t j716f_q6afe_build_cdc_dma_cfg(uint8_t *dst, size_t cap, uint32_t token,
                                       uint16_t port_id, uint32_t sample_rate, uint16_t bit_width,
                                       uint16_t num_channels, uint16_t active_ch_mask) {
    /* struct afe_param_id_cdc_dma_cfg (16 bytes) */
    uint8_t cfg[16];
    put32(cfg + 0, 1u); /* AFE_API_VERSION_CODEC_DMA_CONFIG */
    put32(cfg + 4, sample_rate);
    put16(cfg + 8, bit_width);
    put16(cfg + 10, 0u); /* AFE_LINEAR_PCM_DATA */
    put16(cfg + 12, num_channels);
    put16(cfg + 14, active_ch_mask ? active_ch_mask : (uint16_t)((1u << num_channels) - 1u));
    return build_afe_set_param_v2(dst, cap, token, port_id,
                                  Q6_AFE_MODULE_AUDIO_DEV_IF, Q6_AFE_PARAM_CODEC_DMA_CONFIG,
                                  cfg, (uint16_t)sizeof(cfg));
}

uint32_t j716f_q6afe_build_lpass_hw_vote(uint8_t *dst, size_t cap, uint32_t token,
                                         uint32_t hw_block_id, const char *client_name) {
    /* struct afe_cmd_remote_lpass_core_hw_vote_request (12 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 12u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_AFE, 0u, 0u, token, Q6_AFE_CMD_LPASS_HW_VOTE);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, hw_block_id);
    if (client_name) {
        for (unsigned i = 0; i < 7u && client_name[i]; ++i) p[4u + i] = (uint8_t)client_name[i];
    }
    return total;
}

uint32_t j716f_q6afe_build_lpass_hw_devote(uint8_t *dst, size_t cap, uint32_t token,
                                           uint32_t hw_block_id, uint32_t client_handle) {
    /* struct afe_cmd_remote_lpass_core_hw_devote_request (8 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 8u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_AFE, 0u, 0u, token, Q6_AFE_CMD_LPASS_HW_DEVOTE);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, hw_block_id);
    put32(p + 4, client_handle);
    return total;
}

uint32_t j716f_q6afe_build_port_cmd(uint8_t *dst, size_t cap, uint32_t token,
                                    uint32_t opcode, uint16_t port_id) {
    const uint32_t total = Q6_APR_HDR_BYTES + 4u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_AFE, 0u, 0u, token, opcode);
    put16(dst + Q6_APR_HDR_BYTES + 0, port_id);
    put16(dst + Q6_APR_HDR_BYTES + 2, 0u);
    return total;
}

uint32_t j716f_q6adm_build_open_v5_path(uint8_t *dst, size_t cap, uint32_t token,
                                        uint16_t port_id, uint16_t path, uint16_t channels,
                                        uint16_t bit_width, uint32_t sample_rate) {
    /* struct q6adm_cmd_device_open_v5 (28 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 28u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ADM, port_id, port_id,
                  token, Q6_ADM_CMD_DEVICE_OPEN_V5);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put16(p + 0, 0u); /* ADM_LEGACY_DEVICE_SESSION */
    put16(p + 2, path);
    put16(p + 4, port_id);
    put16(p + 6, 0xFFFFu); /* unused endpoint_id_2 */
    put32(p + 8, Q6_ADM_NULL_COPP_TOPOLOGY);
    put16(p + 12, channels);
    put16(p + 14, bit_width);
    put32(p + 16, sample_rate);
    if (channels == 1u) {
        p[20] = Q6_PCM_CHANNEL_FC;
    } else {
        p[20] = Q6_PCM_CHANNEL_FL;
        p[21] = Q6_PCM_CHANNEL_FR;
    }
    return total;
}

uint32_t j716f_q6adm_build_open_v5(uint8_t *dst, size_t cap, uint32_t token,
                                   uint16_t port_id, uint16_t channels,
                                   uint16_t bit_width, uint32_t sample_rate) {
    return j716f_q6adm_build_open_v5_path(dst, cap, token, port_id, Q6_ADM_PATH_PLAYBACK,
                                          channels, bit_width, sample_rate);
}

uint32_t j716f_q6adm_build_matrix_map_dir(uint8_t *dst, size_t cap, uint32_t token,
                                          uint32_t matrix_id, uint16_t session_id, uint16_t copp_id) {
    /* route(8B) + node(4B) + copps_list padded to 32-bit (4B) = 16 bytes */
    const uint32_t total = Q6_APR_HDR_BYTES + 16u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ADM, 0u, 0u,
                  token, Q6_ADM_CMD_MATRIX_MAP_ROUTINGS_V5);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, matrix_id);
    put32(p + 4, 1u); /* num_sessions */
    put16(p + 8, session_id);
    put16(p + 10, 1u); /* num_copps */
    put16(p + 12, copp_id);
    put16(p + 14, 0u); /* 32-bit alignment padding */
    return total;
}

uint32_t j716f_q6adm_build_matrix_map(uint8_t *dst, size_t cap, uint32_t token,
                                      uint16_t session_id, uint16_t copp_id) {
    return j716f_q6adm_build_matrix_map_dir(dst, cap, token, Q6_ADM_MATRIX_AUDIO_RX, session_id, copp_id);
}

uint32_t j716f_q6adm_build_close_v5(uint8_t *dst, size_t cap, uint32_t token,
                                    uint16_t port_id, uint16_t copp_id) {
    const uint32_t total = Q6_APR_HDR_BYTES;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ADM, port_id, copp_id,
                  token, Q6_ADM_CMD_DEVICE_CLOSE_V5);
    return total;
}

uint32_t j716f_q6asm_build_open_write_v3(uint8_t *dst, size_t cap, uint32_t token,
                                         uint8_t session_id, uint8_t stream_id, uint16_t bits) {
    /* struct asm_stream_cmd_open_write_v3 (16 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 16u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_STREAM_CMD_OPEN_WRITE_V3);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, 0u); /* mode_flags: legacy stream session */
    put16(p + 4, 0u); /* sink_endpointype: ASM_END_POINT_DEVICE_MATRIX */
    put16(p + 6, bits);
    put32(p + 8, Q6_ASM_NULL_POPP_TOPOLOGY);
    put32(p + 12, Q6_ASM_MEDIA_FMT_PCM_V2);
    return total;
}

uint32_t j716f_q6asm_build_open_read_v3(uint8_t *dst, size_t cap, uint32_t token,
                                        uint8_t session_id, uint8_t stream_id, uint16_t bits) {
    /* struct asm_stream_cmd_open_read_v3 (20 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 20u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_STREAM_CMD_OPEN_READ_V3);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, 0u); /* mode_flags: ASM_LEGACY_STREAM_SESSION << 29 */
    put32(p + 4, 0u); /* src_endpointype: ASM_END_POINT_DEVICE_MATRIX */
    put32(p + 8, Q6_ASM_NULL_POPP_TOPOLOGY);
    put32(p + 12, Q6_ASM_MEDIA_FMT_PCM_V2);
    put16(p + 16, bits);
    put16(p + 18, 0u);
    return total;
}

uint32_t j716f_q6asm_build_mem_map(uint8_t *dst, size_t cap, uint32_t token,
                                   uint8_t session_id, uint64_t phys_addr, uint32_t size_bytes) {
    /* avs_cmd_shared_mem_map_regions (8B) + avs_shared_map_region_payload (12B) = 20 bytes */
    (void)session_id;
    const uint32_t total = Q6_APR_HDR_BYTES + 20u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, 0u, 0u,
                  token, Q6_ASM_CMD_SHARED_MEM_MAP_REGIONS);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put16(p + 0, Q6_ASM_SHMEM8_4K_POOL);
    put16(p + 2, 1u); /* num_regions */
    put32(p + 4, 0u); /* property_flag: physical */
    put32(p + 8, (uint32_t)(phys_addr & 0xFFFFFFFFu));
    put32(p + 12, (uint32_t)(phys_addr >> 32));
    put32(p + 16, size_bytes);
    return total;
}

uint32_t j716f_q6asm_build_mem_unmap(uint8_t *dst, size_t cap, uint32_t token,
                                     uint8_t session_id, uint32_t mem_map_handle) {
    (void)session_id;
    const uint32_t total = Q6_APR_HDR_BYTES + 4u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, 0u, 0u,
                  token, Q6_ASM_CMD_SHARED_MEM_UNMAP);
    put32(dst + Q6_APR_HDR_BYTES, mem_map_handle);
    return total;
}

uint32_t j716f_q6asm_build_media_fmt_pcm(uint8_t *dst, size_t cap, uint32_t token,
                                         uint8_t session_id, uint8_t stream_id,
                                         uint16_t channels, uint16_t bits, uint32_t sample_rate) {
    /* asm_multi_channel_pcm_fmt_blk_v2: fmt_blk_size(4) + 2+2+4+2+2 + 8 = 24 bytes */
    const uint32_t total = Q6_APR_HDR_BYTES + 24u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_DATA_CMD_MEDIA_FMT_UPD_V2);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, 20u); /* fmt_blk_size = sizeof(struct) - 4 */
    put16(p + 4, channels);
    put16(p + 6, bits);
    put32(p + 8, sample_rate);
    put16(p + 12, 1u); /* is_signed */
    put16(p + 14, 0u);
    p[16] = Q6_PCM_CHANNEL_FL;
    p[17] = (channels >= 2u) ? Q6_PCM_CHANNEL_FR : 0u;
    return total;
}

uint32_t j716f_q6asm_build_enc_cfg_pcm(uint8_t *dst, size_t cap, uint32_t token,
                                       uint8_t session_id, uint8_t stream_id,
                                       uint16_t channels, uint16_t bits, uint32_t sample_rate) {
    /* struct asm_multi_channel_pcm_enc_cfg_v2: encdec(8) + encblk(8) + pcm(20) = 36 bytes */
    const uint32_t total = Q6_APR_HDR_BYTES + 36u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_STREAM_CMD_SET_ENCDEC_PARAM);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, Q6_ASM_PARAM_ENC_CFG_BLK_V2);
    put32(p + 4, 28u); /* sizeof(encblk) + 20 */
    put32(p + 8, 0u);  /* frames_per_buf */
    put32(p + 12, 20u); /* enc_cfg_blk_size */
    put16(p + 16, channels);
    put16(p + 18, bits);
    put32(p + 20, sample_rate);
    put16(p + 24, 1u); /* is_signed */
    put16(p + 26, 0u);
    if (channels == 1u) {
        p[28] = Q6_PCM_CHANNEL_FC;
    } else {
        p[28] = Q6_PCM_CHANNEL_FL;
        p[29] = Q6_PCM_CHANNEL_FR;
    }
    return total;
}

uint32_t j716f_q6asm_build_run_v2(uint8_t *dst, size_t cap, uint32_t token,
                                  uint8_t session_id, uint8_t stream_id) {
    /* struct asm_session_cmd_run_v2 (12 bytes): flags=0 (immediate), time=0 */
    const uint32_t total = Q6_APR_HDR_BYTES + 12u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_SESSION_CMD_RUN_V2);
    return total;
}

uint32_t j716f_q6asm_build_write_v2(uint8_t *dst, size_t cap, uint32_t token,
                                    uint8_t session_id, uint8_t stream_id,
                                    uint64_t phys_addr, uint32_t mem_map_handle,
                                    uint32_t buf_bytes, uint32_t seq_id) {
    /* struct asm_data_cmd_write_v2 (32 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 32u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_DATA_CMD_WRITE_V2);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, (uint32_t)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (uint32_t)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, buf_bytes);
    put32(p + 16, seq_id);
    put32(p + 20, 0u); /* timestamp_lsw */
    put32(p + 24, 0u); /* timestamp_msw */
    put32(p + 28, 0u); /* flags: no timestamp */
    return total;
}

uint32_t j716f_q6asm_build_read_v2(uint8_t *dst, size_t cap, uint32_t token,
                                   uint8_t session_id, uint8_t stream_id,
                                   uint64_t phys_addr, uint32_t mem_map_handle,
                                   uint32_t buf_bytes, uint32_t seq_id) {
    /* struct asm_data_cmd_read_v2 (20 bytes) */
    const uint32_t total = Q6_APR_HDR_BYTES + 20u;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_DATA_CMD_READ_V2);
    uint8_t *p = dst + Q6_APR_HDR_BYTES;
    put32(p + 0, (uint32_t)(phys_addr & 0xFFFFFFFFu));
    put32(p + 4, (uint32_t)(phys_addr >> 32));
    put32(p + 8, mem_map_handle);
    put32(p + 12, buf_bytes);
    put32(p + 16, seq_id);
    return total;
}

uint32_t j716f_q6asm_build_close(uint8_t *dst, size_t cap, uint32_t token,
                                 uint8_t session_id, uint8_t stream_id) {
    const uint32_t total = Q6_APR_HDR_BYTES;
    if (!dst || cap < total) return 0u;
    memset(dst, 0, total);
    const uint16_t port = j716f_q6asm_port(session_id, stream_id);
    write_apr_hdr(dst, (uint16_t)total, Q6_APR_SVC_ASM, port, port,
                  token, Q6_ASM_STREAM_CMD_CLOSE);
    return total;
}

/* 64-entry quarter-wave sine lookup table scaled to 32767 (0..pi/2). */
static const int16_t kQuarterSin[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767,
};

static int16_t fast_sin_q15(uint32_t phase) {
    /* Top 8 bits index 0..255 across [0, 2*pi). */
    const uint32_t idx = (phase >> 24) & 0xFFu;
    const uint32_t quad = idx >> 6;
    const uint32_t off = idx & 0x3Fu;
    int32_t v = 0;
    if (quad == 0u)      v =  kQuarterSin[off];
    else if (quad == 1u) v =  kQuarterSin[64u - off];
    else if (quad == 2u) v = -kQuarterSin[off];
    else                 v = -kQuarterSin[64u - off];
    return (int16_t)v;
}

void j716f_audio_gen_tone_s16le(int16_t *dst_stereo, uint32_t frames, uint32_t sample_rate,
                                uint32_t freq_l_hz, uint32_t freq_r_hz, int16_t peak_amp,
                                uint32_t *phase_l, uint32_t *phase_r) {
    if (!dst_stereo || frames == 0u || sample_rate == 0u) return;
    if (peak_amp < 0) peak_amp = 0;
    if (peak_amp > 16384) peak_amp = 16384;
    const uint32_t step_l = (uint32_t)(((uint64_t)freq_l_hz << 32) / sample_rate);
    const uint32_t step_r = (uint32_t)(((uint64_t)freq_r_hz << 32) / sample_rate);
    uint32_t pl = phase_l ? *phase_l : 0u;
    uint32_t pr = phase_r ? *phase_r : 0u;
    for (uint32_t i = 0; i < frames; ++i) {
        const int32_t sl = ((int32_t)fast_sin_q15(pl) * (int32_t)peak_amp) >> 15;
        const int32_t sr = ((int32_t)fast_sin_q15(pr) * (int32_t)peak_amp) >> 15;
        dst_stereo[2u * i + 0u] = (int16_t)sl;
        dst_stereo[2u * i + 1u] = (int16_t)sr;
        pl += step_l;
        pr += step_r;
    }
    if (phase_l) *phase_l = pl;
    if (phase_r) *phase_r = pr;
}
