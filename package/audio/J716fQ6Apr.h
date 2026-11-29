/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm QDSP6 APR v2 audio protocol encoder/decoder for SM8250 (TB-J716F):
 *   - Q6AFE: Primary MI2S RX (0x1000) IBIT clock set, I2S SD1 stereo config, start/stop
 *   - Q6ADM: Device open v5 (NULL_COPP_TOPOLOGY), matrix map routings v5, device close
 *   - Q6ASM: Open write v3, shared memory map/unmap regions, media format update v2,
 *            session run v2, data write v2, stream close
 *   - Fixed-point stereo sine test-tone generator (440 Hz L / 554 Hz R, safe -18 dBFS)
 * Pure C, zero dynamic allocation, zero hardware dependencies; host-tested under ASan/UBSan. */
#ifndef J716F_Q6_APR_H
#define J716F_Q6_APR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* APR v2 header field constants (include/linux/soc/qcom/apr.h) */
#define Q6_APR_HDR_BYTES                   20u
#define Q6_APR_PKT_VER                     0u
#define Q6_APR_MSG_TYPE_EVENT              0u
#define Q6_APR_MSG_TYPE_CMD_RSP            1u
#define Q6_APR_MSG_TYPE_SEQ_CMD            2u
#define Q6_APR_MSG_TYPE_NSEQ_CMD           3u

#define Q6_APR_HDR_FIELD(mt, words, ver) \
    ((uint16_t)((((mt) & 0x3u) << 8) | (((words) & 0xFu) << 4) | ((ver) & 0xFu)))
#define Q6_APR_SEQ_CMD_HDR                 Q6_APR_HDR_FIELD(Q6_APR_MSG_TYPE_SEQ_CMD, 5u, Q6_APR_PKT_VER)

/* APR domains & services (dt-bindings/soc/qcom,apr.h) */
#define Q6_APR_DOMAIN_ADSP                 4u
#define Q6_APR_DOMAIN_APPS                 5u
#define Q6_APR_SVC_ADSP_CORE               3u
#define Q6_APR_SVC_AFE                     4u
#define Q6_APR_SVC_ASM                     7u
#define Q6_APR_SVC_ADM                     8u

/* APR common responses */
#define Q6_APR_RSP_ACCEPTED                0x000100BEu
#define Q6_APR_BASIC_RSP_RESULT            0x000110E8u

/* Q6AFE constants (sound/soc/qcom/qdsp6/q6afe.c & q6afe.h) */
#define Q6_AFE_PORT_PRI_MI2S_RX            0x1000u
#define Q6_AFE_PORT_TX_CODEC_DMA_TX_3      0xB037u
#define Q6_AFE_CMD_DEVICE_START            0x000100E5u
#define Q6_AFE_CMD_DEVICE_STOP             0x000100E6u
#define Q6_AFE_CMD_SET_PARAM_V2            0x000100EFu
#define Q6_AFE_CMD_SVC_SET_PARAM           0x000100F3u
#define Q6_AFE_CMD_LPASS_HW_VOTE           0x000100F4u
#define Q6_AFE_CMDRSP_LPASS_HW_VOTE        0x000100F5u
#define Q6_AFE_CMD_LPASS_HW_DEVOTE         0x000100F6u
#define Q6_AFE_MODULE_AUDIO_DEV_IF         0x0001020Cu
#define Q6_AFE_PARAM_I2S_CONFIG            0x0001020Du
#define Q6_AFE_PARAM_CODEC_DMA_CONFIG      0x000102B8u
#define Q6_AFE_MODULE_CLOCK_SET            0x0001028Fu
#define Q6_AFE_PARAM_CLOCK_SET             0x00010290u

#define Q6_AFE_CLK_ID_PRI_MI2S_IBIT        0x00000100u
#define Q6_AFE_CLK_ID_VA_CORE_MCLK         0x0000030Bu
#define Q6_AFE_CLK_ID_TX_CORE_MCLK         0x0000030Cu
#define Q6_AFE_CLK_ID_TX_CORE_NPL_MCLK     0x0000030Du
#define Q6_AFE_CLK_ID_VA_CORE_2X_MCLK      0x00000310u
#define Q6_AFE_LPASS_HW_MACRO_BLOCK        3u
#define Q6_AFE_LPASS_HW_DCODEC_BLOCK       4u
#define Q6_AFE_CLK_ATTR_COUPLE_NO          1u
#define Q6_AFE_CLK_ROOT_DEFAULT            0u
#define Q6_AFE_I2S_SD0                     1u
#define Q6_AFE_I2S_SD1                     2u
#define Q6_AFE_I2S_MONO                    0u
#define Q6_AFE_I2S_STEREO                  1u
#define Q6_AFE_I2S_WS_SRC_INTERNAL         1u

/* Q6ADM constants (sound/soc/qcom/qdsp6/q6adm.c & q6adm.h) */
#define Q6_ADM_CMD_MATRIX_MAP_ROUTINGS_V5  0x00010325u
#define Q6_ADM_CMD_DEVICE_OPEN_V5          0x00010326u
#define Q6_ADM_CMD_DEVICE_CLOSE_V5         0x00010327u
#define Q6_ADM_CMDRSP_DEVICE_OPEN_V5       0x00010329u
#define Q6_ADM_PATH_PLAYBACK               1u
#define Q6_ADM_PATH_LIVE_REC               2u
#define Q6_ADM_MATRIX_AUDIO_RX             0u
#define Q6_ADM_MATRIX_AUDIO_TX             1u
#define Q6_ADM_NULL_COPP_TOPOLOGY          0x00010312u

/* Q6ASM constants (sound/soc/qcom/qdsp6/q6asm.c) */
#define Q6_ASM_STREAM_CMD_CLOSE            0x00010BCDu
#define Q6_ASM_STREAM_CMD_SET_ENCDEC_PARAM 0x00010C10u
#define Q6_ASM_NULL_POPP_TOPOLOGY          0x00010C68u
#define Q6_ASM_CMD_SHARED_MEM_MAP_REGIONS  0x00010D92u
#define Q6_ASM_CMDRSP_SHARED_MEM_MAP       0x00010D93u
#define Q6_ASM_CMD_SHARED_MEM_UNMAP        0x00010D94u
#define Q6_ASM_DATA_CMD_MEDIA_FMT_UPD_V2   0x00010D98u
#define Q6_ASM_DATA_EVENT_WRITE_DONE_V2    0x00010D99u
#define Q6_ASM_DATA_EVENT_READ_DONE_V2     0x00010D9Au
#define Q6_ASM_PARAM_ENC_CFG_BLK_V2        0x00010DA3u
#define Q6_ASM_MEDIA_FMT_PCM_V2            0x00010DA5u
#define Q6_ASM_SESSION_CMD_RUN_V2          0x00010DAAu
#define Q6_ASM_DATA_CMD_WRITE_V2           0x00010DABu
#define Q6_ASM_DATA_CMD_READ_V2            0x00010DACu
#define Q6_ASM_STREAM_CMD_OPEN_WRITE_V3    0x00010DB3u
#define Q6_ASM_STREAM_CMD_OPEN_READ_V3     0x00010DB4u
#define Q6_ASM_SHMEM8_4K_POOL              3u

/* PCM channel mapping IDs (sound/soc/qcom/qdsp6/q6dsp-common.h) */
#define Q6_PCM_CHANNEL_FL                  1u
#define Q6_PCM_CHANNEL_FR                  2u
#define Q6_PCM_CHANNEL_FC                  3u

/* Parsed incoming APR v2 packet summary */
typedef struct {
    uint16_t hdr_field;
    uint16_t pkt_size;
    uint8_t src_svc;
    uint8_t src_domain;
    uint16_t src_port;
    uint8_t dest_svc;
    uint8_t dest_domain;
    uint16_t dest_port;
    uint32_t token;
    uint32_t opcode;
    const uint8_t *payload;
    uint32_t payload_size;
} J716fAprMsg;

typedef struct {
    uint32_t cmd_opcode;
    uint32_t status;
} J716fAprBasicRsp;

typedef struct {
    uint32_t status;
    uint16_t copp_id;
} J716fAdmOpenRsp;

typedef struct {
    uint32_t mem_map_handle;
} J716fAsmMapRsp;

typedef struct {
    uint32_t buf_addr_lsw;
    uint32_t buf_addr_msw;
    uint32_t mem_map_handle;
    uint32_t status;
} J716fAsmWriteDone;

typedef struct {
    uint32_t status;
    uint32_t buf_addr_lsw;
    uint32_t buf_addr_msw;
    uint32_t mem_map_handle;
    uint32_t total_size;
    uint32_t offset;
    uint32_t num_frames;
    uint32_t seq_id;
} J716fAsmReadDone;

typedef struct {
    uint32_t client_handle;
} J716fAfeVoteRsp;

/* Parse raw GLINK message bytes into an APR v2 packet view. Returns 0 on valid packet, <0 otherwise. */
int j716f_apr_parse(const uint8_t *buf, size_t len, J716fAprMsg *out);
int j716f_apr_decode_basic_rsp(const J716fAprMsg *msg, J716fAprBasicRsp *out);
int j716f_apr_decode_adm_open_rsp(const J716fAprMsg *msg, J716fAdmOpenRsp *out);
int j716f_apr_decode_asm_map_rsp(const J716fAprMsg *msg, J716fAsmMapRsp *out);
int j716f_apr_decode_asm_write_done(const J716fAprMsg *msg, J716fAsmWriteDone *out);
int j716f_apr_decode_asm_read_done(const J716fAprMsg *msg, J716fAsmReadDone *out);
int j716f_apr_decode_afe_vote_rsp(const J716fAprMsg *msg, J716fAfeVoteRsp *out);

/* Q6AFE builders (return encoded byte count, or 0 on insufficient cap) */
uint32_t j716f_q6afe_build_clock_set(uint8_t *dst, size_t cap, uint32_t token,
                                     uint16_t port_id, uint32_t clk_id, uint32_t freq_hz, uint32_t enable);
uint32_t j716f_q6afe_build_i2s_cfg(uint8_t *dst, size_t cap, uint32_t token,
                                   uint16_t port_id, uint16_t sd_line, uint16_t mono_stereo,
                                   uint16_t ws_src, uint16_t bit_width, uint32_t sample_rate);
uint32_t j716f_q6afe_build_cdc_dma_cfg(uint8_t *dst, size_t cap, uint32_t token,
                                       uint16_t port_id, uint32_t sample_rate, uint16_t bit_width,
                                       uint16_t num_channels, uint16_t active_ch_mask);
uint32_t j716f_q6afe_build_lpass_hw_vote(uint8_t *dst, size_t cap, uint32_t token,
                                         uint32_t hw_block_id, const char *client_name);
uint32_t j716f_q6afe_build_lpass_hw_devote(uint8_t *dst, size_t cap, uint32_t token,
                                           uint32_t hw_block_id, uint32_t client_handle);
uint32_t j716f_q6afe_build_port_cmd(uint8_t *dst, size_t cap, uint32_t token,
                                    uint32_t opcode, uint16_t port_id);

/* Q6ADM builders */
uint32_t j716f_q6adm_build_open_v5(uint8_t *dst, size_t cap, uint32_t token,
                                   uint16_t port_id, uint16_t channels,
                                   uint16_t bit_width, uint32_t sample_rate);
uint32_t j716f_q6adm_build_open_v5_path(uint8_t *dst, size_t cap, uint32_t token,
                                        uint16_t port_id, uint16_t path, uint16_t channels,
                                        uint16_t bit_width, uint32_t sample_rate);
uint32_t j716f_q6adm_build_matrix_map(uint8_t *dst, size_t cap, uint32_t token,
                                      uint16_t session_id, uint16_t copp_id);
uint32_t j716f_q6adm_build_matrix_map_dir(uint8_t *dst, size_t cap, uint32_t token,
                                          uint32_t matrix_id, uint16_t session_id, uint16_t copp_id);
uint32_t j716f_q6adm_build_close_v5(uint8_t *dst, size_t cap, uint32_t token,
                                    uint16_t port_id, uint16_t copp_id);

/* Q6ASM builders (session_id: 1..8, stream_id: 1) */
static inline uint16_t j716f_q6asm_port(uint8_t session_id, uint8_t stream_id) {
    return (uint16_t)(((uint16_t)session_id << 8) | (uint16_t)stream_id);
}

uint32_t j716f_q6asm_build_open_write_v3(uint8_t *dst, size_t cap, uint32_t token,
                                         uint8_t session_id, uint8_t stream_id, uint16_t bits);
uint32_t j716f_q6asm_build_open_read_v3(uint8_t *dst, size_t cap, uint32_t token,
                                        uint8_t session_id, uint8_t stream_id, uint16_t bits);
uint32_t j716f_q6asm_build_mem_map(uint8_t *dst, size_t cap, uint32_t token,
                                   uint8_t session_id, uint64_t phys_addr, uint32_t size_bytes);
uint32_t j716f_q6asm_build_mem_unmap(uint8_t *dst, size_t cap, uint32_t token,
                                     uint8_t session_id, uint32_t mem_map_handle);
uint32_t j716f_q6asm_build_media_fmt_pcm(uint8_t *dst, size_t cap, uint32_t token,
                                         uint8_t session_id, uint8_t stream_id,
                                         uint16_t channels, uint16_t bits, uint32_t sample_rate);
uint32_t j716f_q6asm_build_enc_cfg_pcm(uint8_t *dst, size_t cap, uint32_t token,
                                       uint8_t session_id, uint8_t stream_id,
                                       uint16_t channels, uint16_t bits, uint32_t sample_rate);
uint32_t j716f_q6asm_build_run_v2(uint8_t *dst, size_t cap, uint32_t token,
                                  uint8_t session_id, uint8_t stream_id);
uint32_t j716f_q6asm_build_write_v2(uint8_t *dst, size_t cap, uint32_t token,
                                    uint8_t session_id, uint8_t stream_id,
                                    uint64_t phys_addr, uint32_t mem_map_handle,
                                    uint32_t buf_bytes, uint32_t seq_id);
uint32_t j716f_q6asm_build_read_v2(uint8_t *dst, size_t cap, uint32_t token,
                                   uint8_t session_id, uint8_t stream_id,
                                   uint64_t phys_addr, uint32_t mem_map_handle,
                                   uint32_t buf_bytes, uint32_t seq_id);
uint32_t j716f_q6asm_build_close(uint8_t *dst, size_t cap, uint32_t token,
                                 uint8_t session_id, uint8_t stream_id);

/* Generate 16-bit LE stereo PCM sine tone (440 Hz Left, 554 Hz Right, peak_amp <= 8192).
 * phase_l / phase_r are 32-bit phase accumulators updated across calls for glitch-free buffers. */
void j716f_audio_gen_tone_s16le(int16_t *dst_stereo, uint32_t frames, uint32_t sample_rate,
                                uint32_t freq_l_hz, uint32_t freq_r_hz, int16_t peak_amp,
                                uint32_t *phase_l, uint32_t *phase_r);

#ifdef __cplusplus
}
#endif

#endif /* J716F_Q6_APR_H */
