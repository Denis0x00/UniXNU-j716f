/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C, allocation-free Qualcomm FastRPC SMQ v2 + Reverse Listener (adsp_listener
 * / remotectl / apps_std) protocol engine for TB-J716F SLPI sensorspd bring-up.
 *
 * Wire layout verified against mainline Linux drivers/misc/fastrpc.c and
 * open-source hexagonrpcd 0.5.0. Host-testable under ASan/UBSan.
 */
#ifndef J716F_FASTRPC_CORE_H
#define J716F_FASTRPC_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- FastRPC SMQ v2 constants (drivers/misc/fastrpc.c) ---- */
#define J716F_FRPC_ALIGN                128u
#define J716F_FRPC_MAX_FDLIST           16u
#define J716F_FRPC_MAX_CRCLIST          64u
#define J716F_FRPC_MAX_ARGS             8u

#define J716F_FRPC_HANDLE_REMOTECTL     0u
#define J716F_FRPC_HANDLE_INIT          1u
#define J716F_FRPC_HANDLE_LISTENER      3u

#define J716F_FRPC_RMID_INIT_ATTACH     0u
#define J716F_FRPC_RMID_INIT_RELEASE    1u

#define J716F_FRPC_PD_ROOT              0u
#define J716F_FRPC_PD_USER              1u
#define J716F_FRPC_PD_SENSORS           2u

#define J716F_FRPC_LISTENER_INIT2       3u
#define J716F_FRPC_LISTENER_NEXT2       4u

#define J716F_FRPC_AEE_SUCCESS          0u
#define J716F_FRPC_AEE_EFAILED          1u
#define J716F_FRPC_AEE_ENOMEMORY        2u
#define J716F_FRPC_AEE_EUNSUPPORTED     5u
#define J716F_FRPC_AEE_EBADPARM         7u

/* Scalars bitmask helpers */
static inline uint32_t j716f_frpc_scalars(uint32_t method, uint32_t in_bufs, uint32_t out_bufs) {
    return ((method & 0x1Fu) << 24) | ((in_bufs & 0xFFu) << 16) | ((out_bufs & 0xFFu) << 8);
}

static inline uint32_t j716f_frpc_sc_method(uint32_t sc)  { return (sc >> 24) & 0x1Fu; }
static inline uint32_t j716f_frpc_sc_inbufs(uint32_t sc)  { return (sc >> 16) & 0xFFu; }
static inline uint32_t j716f_frpc_sc_outbufs(uint32_t sc) { return (sc >> 8)  & 0xFFu; }

/* GLINK wire structures (32 B request, 16 B response) */
typedef struct {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} J716fFrpcMsg;

typedef struct {
    uint64_t ctx;
    int32_t  retval;
    uint32_t pad;
} J716fFrpcRsp;

typedef struct {
    void    *ptr;
    uint32_t len;
} J716fFrpcArg;

typedef struct {
    uint32_t in_count;
    uint32_t out_count;
    uint32_t total_count;
    uint32_t pkt_size;
    uint32_t aligned_size;
    uint32_t arg_off[J716F_FRPC_MAX_ARGS];
    uint32_t arg_len[J716F_FRPC_MAX_ARGS];
} J716fFrpcLayout;

/* Pack a FastRPC SMQ v2 invoke request into a physically contiguous DMA buffer
 * (dma_va / dma_iova, where dma_iova already includes (sid << 32) if needed)
 * and fill the 32-byte GLINK message header out_msg.
 * Returns 0 on success, negative errno on error. */
int j716f_frpc_pack_invoke(uint8_t *dma_va, uint64_t dma_iova, uint32_t dma_cap,
                           int32_t client_id, int32_t tid, uint64_t ctx,
                           uint32_t handle, uint32_t sc,
                           const J716fFrpcArg *args,
                           J716fFrpcLayout *out_layout,
                           J716fFrpcMsg *out_msg);

/* Copy DSP-written output buffers back from dma_va into caller args[in..in+out-1]. */
void j716f_frpc_unpack_outputs(const uint8_t *dma_va, const J716fFrpcLayout *layout,
                               const J716fFrpcArg *args);

/* Parse 12/16-byte FastRPC GLINK response frame. */
int j716f_frpc_parse_rsp(const uint8_t *buf, uint32_t len, J716fFrpcRsp *out);

/* ---- Reverse listener (adsp_listener_next2) 8-byte aligned iobuffer codec ---- */
typedef struct {
    const uint8_t *ptr;
    uint32_t len;
} J716fFrpcInBuf;

typedef struct {
    uint8_t *ptr;
    uint32_t len;
} J716fFrpcOutBuf;

/* Decode packed reverse-RPC inbufs from adsp_listener_next2 into zero-copy views. */
int j716f_frpc_decode_inbufs(uint32_t n_inbufs, const uint8_t *wire, uint32_t wire_len,
                             J716fFrpcInBuf *out_bufs, uint32_t max_bufs);

/* Encode reverse-RPC outbufs into 8-byte aligned wire buffer for next2's ret_outbuf.
 * Returns encoded byte length or 0 if out_count==0 or overflow. */
uint32_t j716f_frpc_encode_outbufs(uint32_t n_outbufs, const J716fFrpcOutBuf *out_bufs,
                                   uint8_t *dst, uint32_t dst_cap);

/* ---- Reverse RPC AppsStd filesystem callback interface ---- */
typedef struct {
    uint64_t size;
    uint32_t mode;
    uint64_t ino;
} J716fFrpcStat;

typedef struct {
    void *ctx;
    int (*open_file)(void *ctx, const char *path, const char *mode);
    int (*close_file)(void *ctx, int fd);
    int (*read_file)(void *ctx, int fd, uint8_t *dst, uint32_t cap, uint32_t *out_read, int *out_eof);
    int (*write_file)(void *ctx, int fd, const uint8_t *src, uint32_t len, uint32_t *out_written);
    int (*seek_file)(void *ctx, int fd, int32_t offset, uint32_t whence);
    int (*tell_file)(void *ctx, int fd, int32_t *out_pos);
    int (*len_file)(void *ctx, int fd, uint64_t *out_len);
    int (*open_dir)(void *ctx, const char *path);
    int (*close_dir)(void *ctx, int dd);
    int (*read_dir)(void *ctx, int dd, char *out_name, uint32_t name_cap, uint32_t *out_ino, int *out_eof);
    int (*stat_path)(void *ctx, const char *path, J716fFrpcStat *out_st);
    int (*remove_path)(void *ctx, const char *path);
    int (*rename_path)(void *ctx, const char *old_path, const char *new_path);
    void (*log_call)(void *ctx, uint32_t handle, uint32_t method, uint32_t sc, const char *info, uint32_t aee_rc);
} J716fAppsStdOps;

/* Dispatch one reverse-RPC request (handle, sc, wire_inbufs) into wire_outbufs.
 * Returns AEE error code to return to DSP via next2's ret_res; sets *out_wire_len. */
uint32_t j716f_frpc_dispatch_reverse(const J716fAppsStdOps *ops,
                                     uint32_t handle, uint32_t sc,
                                     const uint8_t *in_wire, uint32_t in_wire_len,
                                     uint8_t *out_wire, uint32_t out_wire_cap,
                                     uint32_t *out_wire_len);

#ifdef __cplusplus
}
#endif

#endif /* J716F_FASTRPC_CORE_H */
