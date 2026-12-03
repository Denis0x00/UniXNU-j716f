/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C FastRPC SMQ v2 + Reverse Listener (remotectl + apps_std) implementation. */
#include "J716fFastRpcCore.h"

#include <string.h>

static inline uint32_t fr_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t fr_rd64(const uint8_t *p) {
    return (uint64_t)fr_rd32(p) | ((uint64_t)fr_rd32(p + 4) << 32);
}

static inline void fr_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void fr_wr64(uint8_t *p, uint64_t v) {
    fr_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    fr_wr32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

/* =========================== SMQ v2 invoke packer =========================== */

int j716f_frpc_pack_invoke(uint8_t *dma_va, uint64_t dma_iova, uint32_t dma_cap,
                           int32_t client_id, int32_t tid, uint64_t ctx,
                           uint32_t handle, uint32_t sc,
                           const J716fFrpcArg *args,
                           J716fFrpcLayout *out_layout,
                           J716fFrpcMsg *out_msg) {
    if (!dma_va || !out_layout || !out_msg) return -22;
    const uint32_t in_cnt = j716f_frpc_sc_inbufs(sc);
    const uint32_t out_cnt = j716f_frpc_sc_outbufs(sc);
    const uint32_t n = in_cnt + out_cnt;
    if (n > J716F_FRPC_MAX_ARGS || (n > 0u && !args)) return -22;

    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->in_count = in_cnt;
    out_layout->out_count = out_cnt;
    out_layout->total_count = n;

    /* Metadata layout from drivers/misc/fastrpc.c:
     *   rpra[n] (16 B each) + list[n] (8 B each) + pages[n] (16 B each)
     *   + fdlist[16] (128 B) + crclist[64] (256 B) + poll_addr (4 B)
     */
    const uint32_t rpra_off  = 0u;
    const uint32_t list_off  = rpra_off + n * 16u;
    const uint32_t pages_off = list_off + n * 8u;
    const uint32_t metalen   = pages_off + n * 16u + J716F_FRPC_MAX_FDLIST * 8u
                             + J716F_FRPC_MAX_CRCLIST * 4u + 4u;

    uint32_t cur = align_up(metalen, J716F_FRPC_ALIGN);
    for (uint32_t i = 0; i < n; ++i) {
        if (args[i].len > 0u) {
            cur = align_up(cur, J716F_FRPC_ALIGN);
            out_layout->arg_off[i] = cur;
            out_layout->arg_len[i] = args[i].len;
            if (args[i].len > dma_cap || cur > dma_cap - args[i].len) return -12;
            cur += args[i].len;
        }
    }
    const uint32_t aligned_sz = align_up(cur, 4096u);
    if (aligned_sz > dma_cap) return -12;

    memset(dma_va, 0, aligned_sz);
    out_layout->pkt_size = cur;
    out_layout->aligned_size = aligned_sz;

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t len = args[i].len;
        uint8_t *rpra_p = dma_va + rpra_off + i * 16u;
        uint8_t *list_p = dma_va + list_off + i * 8u;
        uint8_t *page_p = dma_va + pages_off + i * 16u;

        fr_wr64(rpra_p + 8u, len);
        fr_wr32(list_p + 0u, len ? 1u : 0u);
        fr_wr32(list_p + 4u, i);

        if (len > 0u) {
            const uint32_t off = out_layout->arg_off[i];
            const uint64_t arg_iova = dma_iova + off;
            const uint64_t pg_start = arg_iova & ~4095ULL;
            const uint64_t pg_end   = (arg_iova + len - 1ULL) & ~4095ULL;
            const uint64_t pg_size  = (pg_end - pg_start) + 4096ULL;

            /* DSP uses low 12 bits of rpra[i].pv as page offset inside pages[i].addr */
            fr_wr64(rpra_p + 0u, arg_iova);
            fr_wr64(page_p + 0u, pg_start);
            fr_wr64(page_p + 8u, pg_size);

            if (i < in_cnt && args[i].ptr) {
                memcpy(dma_va + off, args[i].ptr, len);
            }
        }
    }

    out_msg->client_id = client_id;
    out_msg->tid       = tid;
    out_msg->ctx       = ctx;
    out_msg->handle    = handle;
    out_msg->sc        = sc;
    out_msg->addr      = dma_iova;
    out_msg->size      = aligned_sz;
    return 0;
}

void j716f_frpc_unpack_outputs(const uint8_t *dma_va, const J716fFrpcLayout *layout,
                               const J716fFrpcArg *args) {
    if (!dma_va || !layout || !args) return;
    for (uint32_t i = layout->in_count; i < layout->total_count; ++i) {
        if (layout->arg_len[i] > 0u && args[i].ptr) {
            memcpy(args[i].ptr, dma_va + layout->arg_off[i], layout->arg_len[i]);
        }
    }
}

int j716f_frpc_parse_rsp(const uint8_t *buf, uint32_t len, J716fFrpcRsp *out) {
    if (!buf || !out || len < 12u) return -71;
    out->ctx    = fr_rd64(buf + 0u);
    out->retval = (int32_t)fr_rd32(buf + 8u);
    out->pad    = (len >= 16u) ? fr_rd32(buf + 12u) : 0u;
    return 0;
}

/* ==================== Reverse-RPC 8-byte iobuffer codec ==================== */

int j716f_frpc_decode_inbufs(uint32_t n_inbufs, const uint8_t *wire, uint32_t wire_len,
                             J716fFrpcInBuf *out_bufs, uint32_t max_bufs) {
    if (n_inbufs > max_bufs) return -22;
    if (n_inbufs == 0u) return 0;
    if (!wire || !out_bufs) return -22;

    uint32_t pos = 0u;
    for (uint32_t i = 0; i < n_inbufs; ++i) {
        if (pos + 4u > wire_len) return -71;
        const uint32_t sz = fr_rd32(wire + pos);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t rem = pos & 7u;
            if (rem) pos += (8u - rem);
            if (sz > wire_len || pos > wire_len - sz) return -71;
            out_bufs[i].ptr = wire + pos;
            out_bufs[i].len = sz;
            pos += sz;
        } else {
            out_bufs[i].ptr = wire + pos;
            out_bufs[i].len = 0u;
        }
    }
    return 0;
}

uint32_t j716f_frpc_encode_outbufs(uint32_t n_outbufs, const J716fFrpcOutBuf *out_bufs,
                                   uint8_t *dst, uint32_t dst_cap) {
    if (n_outbufs == 0u) return 0u;
    if (!out_bufs || !dst) return 0u;

    uint32_t pos = 0u;
    for (uint32_t i = 0; i < n_outbufs; ++i) {
        if (pos + 4u > dst_cap) return 0u;
        const uint32_t sz = out_bufs[i].len;
        fr_wr32(dst + pos, sz);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t rem = pos & 7u;
            if (rem) {
                const uint32_t pad = 8u - rem;
                if (pos + pad > dst_cap) return 0u;
                memset(dst + pos, 0, pad);
                pos += pad;
            }
            if (sz > dst_cap || pos > dst_cap - sz) return 0u;
            if (out_bufs[i].ptr) memcpy(dst + pos, out_bufs[i].ptr, sz);
            else memset(dst + pos, 0, sz);
            pos += sz;
        }
    }
    return pos;
}

/* ==================== Reverse-RPC remotectl + apps_std ==================== */

#define FRPC_LOCAL_HANDLE_APPS_STD  1u

static int cstr_valid(const J716fFrpcInBuf *b) {
    return b && b->ptr && b->len > 0u && b->ptr[b->len - 1u] == '\0';
}

/* Encode single-outbuf or two-outbuf reply into out_wire */
static uint32_t pack_reply(uint8_t *out_wire, uint32_t cap,
                           uint32_t n_out, const J716fFrpcOutBuf *ob,
                           uint32_t *out_wire_len) {
    if (n_out == 0u) {
        *out_wire_len = 0u;
        return J716F_FRPC_AEE_SUCCESS;
    }
    const uint32_t n = j716f_frpc_encode_outbufs(n_out, ob, out_wire, cap);
    if (n == 0u) {
        *out_wire_len = 0u;
        return J716F_FRPC_AEE_ENOMEMORY;
    }
    *out_wire_len = n;
    return J716F_FRPC_AEE_SUCCESS;
}

uint32_t j716f_frpc_dispatch_reverse(const J716fAppsStdOps *ops,
                                     uint32_t handle, uint32_t sc,
                                     const uint8_t *in_wire, uint32_t in_wire_len,
                                     uint8_t *out_wire, uint32_t out_wire_cap,
                                     uint32_t *out_wire_len) {
    if (!out_wire_len) return J716F_FRPC_AEE_EBADPARM;
    *out_wire_len = 0u;

    const uint32_t method  = j716f_frpc_sc_method(sc);
    const uint32_t n_in    = j716f_frpc_sc_inbufs(sc);
    const uint32_t n_out   = j716f_frpc_sc_outbufs(sc);
    J716fFrpcInBuf ib[J716F_FRPC_MAX_ARGS];
    memset(ib, 0, sizeof(ib));
    if (n_in > J716F_FRPC_MAX_ARGS ||
        j716f_frpc_decode_inbufs(n_in, in_wire, in_wire_len, ib, J716F_FRPC_MAX_ARGS) != 0) {
        return J716F_FRPC_AEE_EBADPARM;
    }

    /* ---- Handle 0: remotectl (open/close local interfaces) ---- */
    if (handle == J716F_FRPC_HANDLE_REMOTECTL) {
        if (method == 0u && n_in >= 2u && ib[0].len >= 8u && cstr_valid(&ib[1])) {
            const char *name = (const char *)ib[1].ptr;
            const uint32_t dlerr_cap = fr_rd32(ib[0].ptr + 4u);
            uint32_t out_handle = 0u;
            uint32_t dl_ret = 0u;
            uint32_t rc = J716F_FRPC_AEE_SUCCESS;
            if (strcmp(name, "apps_std") == 0) {
                out_handle = FRPC_LOCAL_HANDLE_APPS_STD;
                dl_ret = 0u;
            } else {
                out_handle = 0u;
                dl_ret = (uint32_t)(-5);
                rc = (uint32_t)(-5);
            }
            if (ops && ops->log_call) ops->log_call(ops->ctx, handle, method, dlerr_cap, name, rc);
            if (n_out >= 2u) {
                /* Encode directly into out_wire using exact dlerr_cap requested by DSP:
                 * [u32 8][pad 4 -> 8][u32 handle][u32 dl_ret] (16 B)
                 * [u32 dlerr_cap][if dlerr_cap>0: pad 4 -> 24, zeros[dlerr_cap]]
                 */
                const uint32_t hdr = (dlerr_cap > 0u) ? 24u : 20u;
                if (dlerr_cap > out_wire_cap || hdr > out_wire_cap - dlerr_cap) {
                    return J716F_FRPC_AEE_ENOMEMORY;
                }
                fr_wr32(out_wire + 0u,  8u);
                fr_wr32(out_wire + 4u,  0u);
                fr_wr32(out_wire + 8u,  out_handle);
                fr_wr32(out_wire + 12u, dl_ret);
                fr_wr32(out_wire + 16u, dlerr_cap);
                if (dlerr_cap > 0u) {
                    fr_wr32(out_wire + 20u, 0u);
                    memset(out_wire + 24u, 0, dlerr_cap);
                }
                *out_wire_len = hdr + dlerr_cap;
            }
            return rc;
        }
        if (method == 1u) {
            /* remotectl_close(handle, dlerr_cap -> dl_ret, dlerr[dlerr_cap]) */
            const uint32_t dlerr_cap = (n_in >= 1u && ib[0].len >= 8u)
                                           ? fr_rd32(ib[0].ptr + 4u)
                                           : ((n_in >= 1u && ib[0].len >= 4u) ? fr_rd32(ib[0].ptr) : 0u);
            if (n_out >= 2u) {
                /* [u32 4][pad 4 -> 8][u32 dl_ret=0] (12 B)
                 * [u32 dlerr_cap] (16 B)
                 * [if dlerr_cap>0: zeros[dlerr_cap] directly at off 16 (already 8-byte aligned!)]
                 */
                if (dlerr_cap > out_wire_cap || 16u > out_wire_cap - dlerr_cap) {
                    return J716F_FRPC_AEE_ENOMEMORY;
                }
                fr_wr32(out_wire + 0u,  4u);
                fr_wr32(out_wire + 4u,  0u);
                fr_wr32(out_wire + 8u,  0u);
                fr_wr32(out_wire + 12u, dlerr_cap);
                if (dlerr_cap > 0u) memset(out_wire + 16u, 0, dlerr_cap);
                *out_wire_len = 16u + dlerr_cap;
            }
            return J716F_FRPC_AEE_SUCCESS;
        }
        return J716F_FRPC_AEE_EUNSUPPORTED;
    }

    /* ---- Handle 1: apps_std ---- */
    if (handle != FRPC_LOCAL_HANDLE_APPS_STD || !ops) {
        const char *tag = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "unknown_handle";
        if (ops && ops->log_call) ops->log_call(ops->ctx, handle, method, sc, tag, J716F_FRPC_AEE_EUNSUPPORTED);
        return J716F_FRPC_AEE_EUNSUPPORTED;
    }

    /* Scratch output buffer for fread / readdir / stat (static? no, keep small or in caller out_wire!) */
    switch (method) {
    case 0u: { /* apps_std_fopen(path, mode -> fd) */
        if (n_in < 3u || !cstr_valid(&ib[1]) || !cstr_valid(&ib[2]) || !ops->open_file) {
            return J716F_FRPC_AEE_EBADPARM;
        }
        const char *path = (const char *)ib[1].ptr;
        const char *mode = (const char *)ib[2].ptr;
        const int fd = ops->open_file(ops->ctx, path, mode);
        const uint32_t rc = (fd >= 0) ? J716F_FRPC_AEE_SUCCESS : J716F_FRPC_AEE_EFAILED;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)fd);
        J716fFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 19u: { /* apps_std_fopen_with_env(env, delim, name, mode -> fd) */
        if (n_in < 5u || !cstr_valid(&ib[3]) || !cstr_valid(&ib[4]) || !ops->open_file) {
            return J716F_FRPC_AEE_EBADPARM;
        }
        const char *name = (const char *)ib[3].ptr;
        const char *mode = (const char *)ib[4].ptr;
        const int fd = ops->open_file(ops->ctx, name, mode);
        const uint32_t rc = (fd >= 0) ? J716F_FRPC_AEE_SUCCESS : J716F_FRPC_AEE_EFAILED;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, name, rc);
        if (rc != 0u) return rc;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)fd);
        J716fFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 2u: { /* apps_std_fflush(fd) */
        if (n_out > 0u) {
            uint8_t z[32] = {0};
            J716fFrpcOutBuf ob[1] = { {z, 0u} };
            (void)pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
        }
        return J716F_FRPC_AEE_SUCCESS;
    }
    case 3u: { /* apps_std_fclose(fd) */
        if (n_in < 1u || ib[0].len < 4u || !ops->close_file) return J716F_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr);
        return ops->close_file(ops->ctx, fd) == 0 ? J716F_FRPC_AEE_SUCCESS : J716F_FRPC_AEE_EFAILED;
    }
    case 4u: { /* apps_std_fread(fd, buf_size -> {written, is_eof}, data[buf_size]) */
        if (n_in < 1u || ib[0].len < 8u || !ops->read_file) return J716F_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const uint32_t want = fr_rd32(ib[0].ptr + 4u);
        /* Layout directly inside out_wire to avoid any big stack buffer:
         * [u32 8][pad 4 -> off 8][u32 written][u32 is_eof] (16 B)
         * [u32 want][pad 4 -> off 24][data[want]]
         */
        const uint32_t data_off = 24u;
        if (want > out_wire_cap || data_off > out_wire_cap - want) return J716F_FRPC_AEE_ENOMEMORY;
        uint32_t got = 0u;
        int eof = 0;
        if (ops->read_file(ops->ctx, fd, out_wire + data_off, want, &got, &eof) != 0) {
            return J716F_FRPC_AEE_EFAILED;
        }
        if (got < want) memset(out_wire + data_off + got, 0, want - got);
        fr_wr32(out_wire + 0u,  8u);
        fr_wr32(out_wire + 4u,  0u);
        fr_wr32(out_wire + 8u,  got);
        fr_wr32(out_wire + 12u, eof ? 1u : 0u);
        fr_wr32(out_wire + 16u, want);
        fr_wr32(out_wire + 20u, 0u);
        *out_wire_len = data_off + want;
        return J716F_FRPC_AEE_SUCCESS;
    }
    case 5u: { /* apps_std_fwrite(fd, data -> {written, is_eof}) */
        if (n_in < 2u || ib[0].len < 4u || !ops->write_file) return J716F_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        uint32_t wr = 0u;
        if (ops->write_file(ops->ctx, fd, ib[1].ptr, ib[1].len, &wr) != 0) {
            return J716F_FRPC_AEE_EFAILED;
        }
        uint8_t out0[8];
        fr_wr32(out0 + 0u, wr);
        fr_wr32(out0 + 4u, 0u);
        J716fFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 8u: { /* apps_std_ftell(fd -> pos) */
        if (n_in < 1u || ib[0].len < 4u || !ops->tell_file) return J716F_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        int32_t pos = 0;
        if (ops->tell_file(ops->ctx, fd, &pos) != 0) return J716F_FRPC_AEE_EFAILED;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)pos);
        J716fFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 9u: { /* apps_std_fseek(fd, offset, whence) */
        if (n_in < 1u || ib[0].len < 12u || !ops->seek_file) return J716F_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const int32_t off = (int32_t)fr_rd32(ib[0].ptr + 4u);
        const uint32_t whence = fr_rd32(ib[0].ptr + 8u);
        return ops->seek_file(ops->ctx, fd, off, whence) == 0
                   ? J716F_FRPC_AEE_SUCCESS
                   : J716F_FRPC_AEE_EFAILED;
    }
    case 12u: { /* apps_std_flen(fd -> u64 len) */
        if (n_in < 1u || ib[0].len < 4u || !ops->len_file) return J716F_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        uint64_t flen = 0ULL;
        if (ops->len_file(ops->ctx, fd, &flen) != 0) return J716F_FRPC_AEE_EFAILED;
        uint8_t out0[8];
        fr_wr64(out0, flen);
        J716fFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 25u: { /* apps_std_fremove(path) */
        if (n_in < 2u || !cstr_valid(&ib[1])) return J716F_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, 0u);
        if (ops->remove_path) (void)ops->remove_path(ops->ctx, path);
        return J716F_FRPC_AEE_SUCCESS;
    }
    case 26u: { /* apps_std_opendir(path -> u64 dir) */
        if (n_in < 2u || !cstr_valid(&ib[1]) || !ops->open_dir) return J716F_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        const int dd = ops->open_dir(ops->ctx, path);
        const uint32_t rc = (dd >= 0) ? J716F_FRPC_AEE_SUCCESS : J716F_FRPC_AEE_EFAILED;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[8];
        fr_wr64(out0, (uint64_t)(uint32_t)dd);
        J716fFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 27u: { /* apps_std_closedir(u64 dir) */
        if (n_in < 1u || ib[0].len < 8u || !ops->close_dir) return J716F_FRPC_AEE_EBADPARM;
        const int dd = (int)(uint32_t)fr_rd64(ib[0].ptr);
        return ops->close_dir(ops->ctx, dd) == 0 ? J716F_FRPC_AEE_SUCCESS : J716F_FRPC_AEE_EFAILED;
    }
    case 28u: { /* apps_std_readdir(u64 dir -> {u32 ino, char name[255], u32 is_eof}) = 264 B */
        if (n_in < 1u || ib[0].len < 8u || !ops->read_dir) return J716F_FRPC_AEE_EBADPARM;
        const int dd = (int)(uint32_t)fr_rd64(ib[0].ptr);
        uint8_t out0[264];
        memset(out0, 0, sizeof(out0));
        uint32_t ino = 0u;
        int eof = 1;
        if (ops->read_dir(ops->ctx, dd, (char *)(out0 + 4u), 255u, &ino, &eof) != 0) {
            return J716F_FRPC_AEE_EFAILED;
        }
        fr_wr32(out0 + 0u, ino);
        /* struct apps_std_DIRENT: u32 ino (0..3), char name[255] (4..258), pad (259), u32 eof (260..263) */
        fr_wr32(out0 + 260u, eof ? 1u : 0u);
        J716fFrpcOutBuf ob[1] = { {out0, 264u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 31u: { /* apps_std_stat(path -> 96-byte apps_std_STAT) */
        if (n_in < 2u || !cstr_valid(&ib[1]) || !ops->stat_path) return J716F_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        J716fFrpcStat st = {0, 0, 0};
        const int r = ops->stat_path(ops->ctx, path, &st);
        const uint32_t rc = (r == 0) ? J716F_FRPC_AEE_SUCCESS : J716F_FRPC_AEE_EFAILED;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[96];
        memset(out0, 0, sizeof(out0));
        /* Layout matches hexagonrpcd apps_std_stat: 24 * u32 = 96 bytes */
        fr_wr64(out0 + 0u,  0ULL);          /* tsz */
        fr_wr64(out0 + 8u,  1ULL);          /* dev */
        fr_wr64(out0 + 16u, st.ino);        /* ino */
        fr_wr32(out0 + 24u, st.mode);       /* mode */
        fr_wr32(out0 + 28u, 1u);            /* nlink */
        fr_wr64(out0 + 32u, 0ULL);          /* rdev */
        fr_wr64(out0 + 40u, st.size);       /* size */
        J716fFrpcOutBuf ob[1] = { {out0, 96u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 33u: { /* apps_std_frename(old, new) */
        if (n_in < 3u || !cstr_valid(&ib[1]) || !cstr_valid(&ib[2])) return J716F_FRPC_AEE_EBADPARM;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, (const char *)ib[1].ptr, 0u);
        if (ops->rename_path) {
            (void)ops->rename_path(ops->ctx, (const char *)ib[1].ptr, (const char *)ib[2].ptr);
        }
        return J716F_FRPC_AEE_SUCCESS;
    }
    default:
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, "unhandled_method", J716F_FRPC_AEE_EUNSUPPORTED);
        return J716F_FRPC_AEE_EUNSUPPORTED;
    }
}
