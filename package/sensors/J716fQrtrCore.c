/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C QRTR v1 + QMI + Qualcomm SEE Protobuf core for TB-J716F SLPI sensors. */
#include "J716fQrtrCore.h"

#include <string.h>

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

/* ================================ QRTR v1 ================================ */

void j716f_qrtr_init(J716fQrtrState *st, uint32_t local_node) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->local_node = local_node ? local_node : J716F_QRTR_NODE_LOCAL;
    st->remote_node = J716F_QRTR_NODE_BCAST;
}

static uint32_t qrtr_write_hdr(uint8_t *out, size_t cap, const J716fQrtrHdr *h) {
    if (!out || !h || cap < J716F_QRTR_HDR_BYTES) return 0u;
    wr_le32(out + 0,  h->version);
    wr_le32(out + 4,  h->type);
    wr_le32(out + 8,  h->src_node);
    wr_le32(out + 12, h->src_port);
    wr_le32(out + 16, h->confirm_rx);
    wr_le32(out + 20, h->size);
    wr_le32(out + 24, h->dst_node);
    wr_le32(out + 28, h->dst_port);
    return J716F_QRTR_HDR_BYTES;
}

uint32_t j716f_qrtr_build_ctrl(uint8_t *out, size_t cap, uint32_t type,
                               uint32_t src_node, uint32_t dst_node,
                               uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    const uint32_t total = J716F_QRTR_HDR_BYTES + J716F_QRTR_CTRL_BYTES;
    if (!out || cap < total) return 0u;
    J716fQrtrHdr h = {
        J716F_QRTR_VERSION_1,
        type,
        src_node,
        J716F_QRTR_PORT_CTRL,
        0u,
        J716F_QRTR_CTRL_BYTES,
        dst_node,
        J716F_QRTR_PORT_CTRL,
    };
    if (!qrtr_write_hdr(out, cap, &h)) return 0u;
    wr_le32(out + 32, type);
    wr_le32(out + 36, w0);
    wr_le32(out + 40, w1);
    wr_le32(out + 44, w2);
    wr_le32(out + 48, w3);
    return total;
}

uint32_t j716f_qrtr_build_hello(uint8_t *out, size_t cap, uint32_t src_node) {
    return j716f_qrtr_build_ctrl(out, cap, J716F_QRTR_TYPE_HELLO,
                                 src_node, J716F_QRTR_NODE_BCAST,
                                 0u, 0u, 0u, 0u);
}

uint32_t j716f_qrtr_build_resume_tx(uint8_t *out, size_t cap, uint32_t src_node,
                                    uint32_t dst_node, uint32_t client_node, uint32_t client_port) {
    return j716f_qrtr_build_ctrl(out, cap, J716F_QRTR_TYPE_RESUME_TX,
                                 src_node, dst_node,
                                 client_node, client_port, 0u, 0u);
}

uint32_t j716f_qrtr_build_new_server(uint8_t *out, size_t cap, uint32_t src_node, uint32_t dst_node,
                                     uint32_t service, uint32_t instance, uint32_t node, uint32_t port) {
    return j716f_qrtr_build_ctrl(out, cap, J716F_QRTR_TYPE_NEW_SERVER,
                                 src_node, dst_node,
                                 service, instance, node, port);
}

uint32_t j716f_qrtr_build_data(uint8_t *out, size_t cap,
                               uint32_t src_node, uint32_t src_port,
                               uint32_t dst_node, uint32_t dst_port,
                               uint32_t confirm_rx,
                               const void *payload, uint32_t payload_len) {
    if (!out || (!payload && payload_len > 0u)) return 0u;
    const uint32_t padded = (payload_len + 3u) & ~3u;
    if (padded < payload_len) return 0u;
    const uint32_t total = J716F_QRTR_HDR_BYTES + padded;
    if (total < J716F_QRTR_HDR_BYTES || cap < total) return 0u;

    J716fQrtrHdr h = {
        J716F_QRTR_VERSION_1,
        J716F_QRTR_TYPE_DATA,
        src_node,
        src_port,
        confirm_rx ? 1u : 0u,
        payload_len,
        dst_node,
        dst_port,
    };
    if (!qrtr_write_hdr(out, cap, &h)) return 0u;
    if (payload_len > 0u) memcpy(out + J716F_QRTR_HDR_BYTES, payload, payload_len);
    if (padded > payload_len) {
        memset(out + J716F_QRTR_HDR_BYTES + payload_len, 0, padded - payload_len);
    }
    return total;
}

static void qrtr_record_service(J716fQrtrService *arr, uint32_t max_n, uint32_t *count,
                                uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
    /* Update existing entry if (service, node, port) matches */
    for (uint32_t i = 0; i < max_n; ++i) {
        if (arr[i].valid && arr[i].service == svc && arr[i].node == node && arr[i].port == port) {
            arr[i].instance = inst;
            return;
        }
    }
    for (uint32_t i = 0; i < max_n; ++i) {
        if (!arr[i].valid) {
            arr[i].service = svc;
            arr[i].instance = inst;
            arr[i].node = node;
            arr[i].port = port;
            arr[i].valid = 1u;
            ++(*count);
            return;
        }
    }
}

static void qrtr_remove_service(J716fQrtrService *arr, uint32_t max_n, uint32_t *count,
                                uint32_t svc, uint32_t node, uint32_t port) {
    for (uint32_t i = 0; i < max_n; ++i) {
        if (arr[i].valid && arr[i].service == svc && arr[i].node == node && arr[i].port == port) {
            arr[i].valid = 0u;
            if (*count > 0u) --(*count);
            return;
        }
    }
}

int j716f_qrtr_ingest(J716fQrtrState *st, const uint8_t *buf, uint32_t len, J716fQrtrRx *out) {
    if (!st || !buf || !out) return -22;
    memset(out, 0, sizeof(*out));
    if (len < J716F_QRTR_HDR_BYTES) {
        ++st->rx_bad;
        return -71;
    }

    J716fQrtrHdr *h = &out->hdr;
    h->version    = rd_le32(buf + 0);
    h->type       = rd_le32(buf + 4);
    h->src_node   = rd_le32(buf + 8);
    h->src_port   = rd_le32(buf + 12);
    h->confirm_rx = rd_le32(buf + 16);
    h->size       = rd_le32(buf + 20);
    h->dst_node   = rd_le32(buf + 24);
    h->dst_port   = rd_le32(buf + 28);

    if (h->version != J716F_QRTR_VERSION_1 || h->size > (len - J716F_QRTR_HDR_BYTES)) {
        ++st->rx_bad;
        return -71;
    }

    ++st->rx_packets;
    out->payload = buf + J716F_QRTR_HDR_BYTES;
    out->payload_len = h->size;
    if (h->src_node != 0u && h->src_node != J716F_QRTR_NODE_BCAST && h->src_node != st->local_node) {
        st->remote_node = h->src_node;
    }
    if (h->confirm_rx && h->type == J716F_QRTR_TYPE_DATA) {
        out->need_resume_tx = 1u;
    }

    if (h->type == J716F_QRTR_TYPE_DATA) {
        ++st->rx_data;
        return 0;
    }

    ++st->rx_ctrl;
    switch (h->type) {
    case J716F_QRTR_TYPE_HELLO:
        st->hello_rx = 1u;
        out->need_hello_reply = 1u;
        break;
    case J716F_QRTR_TYPE_PING:
        out->need_hello_reply = 1u;
        break;
    case J716F_QRTR_TYPE_NEW_SERVER:
        if (h->size >= J716F_QRTR_CTRL_BYTES) {
            const uint32_t svc  = rd_le32(out->payload + 4);
            const uint32_t inst = rd_le32(out->payload + 8);
            const uint32_t node = rd_le32(out->payload + 12);
            const uint32_t port = rd_le32(out->payload + 16);
            qrtr_record_service(st->servers, J716F_QRTR_MAX_SERVERS, &st->server_count,
                                svc, inst, node, port);
        }
        break;
    case J716F_QRTR_TYPE_DEL_SERVER:
        if (h->size >= J716F_QRTR_CTRL_BYTES) {
            const uint32_t svc  = rd_le32(out->payload + 4);
            const uint32_t node = rd_le32(out->payload + 12);
            const uint32_t port = rd_le32(out->payload + 16);
            qrtr_remove_service(st->servers, J716F_QRTR_MAX_SERVERS, &st->server_count,
                                svc, node, port);
        }
        break;
    case J716F_QRTR_TYPE_NEW_LOOKUP:
        if (h->size >= J716F_QRTR_CTRL_BYTES) {
            const uint32_t svc  = rd_le32(out->payload + 4);
            const uint32_t inst = rd_le32(out->payload + 8);
            const uint32_t node = rd_le32(out->payload + 12);
            const uint32_t port = rd_le32(out->payload + 16);
            qrtr_record_service(st->lookups, J716F_QRTR_MAX_LOOKUPS, &st->lookup_count,
                                svc, inst, node, port);
        }
        break;
    case J716F_QRTR_TYPE_DEL_LOOKUP:
        if (h->size >= J716F_QRTR_CTRL_BYTES) {
            const uint32_t svc  = rd_le32(out->payload + 4);
            const uint32_t node = rd_le32(out->payload + 12);
            const uint32_t port = rd_le32(out->payload + 16);
            qrtr_remove_service(st->lookups, J716F_QRTR_MAX_LOOKUPS, &st->lookup_count,
                                svc, node, port);
        }
        break;
    default:
        break;
    }
    return 0;
}

const J716fQrtrService *j716f_qrtr_find_server(const J716fQrtrState *st, uint32_t service) {
    if (!st) return NULL;
    for (uint32_t i = 0; i < J716F_QRTR_MAX_SERVERS; ++i) {
        if (st->servers[i].valid && st->servers[i].service == service) {
            return &st->servers[i];
        }
    }
    return NULL;
}

/* ================================ QMI ================================ */

int j716f_qmi_parse(const uint8_t *buf, uint32_t len, J716fQmiMsg *out) {
    if (!buf || !out || len < J716F_QMI_HDR_BYTES) return -71;
    out->flags       = buf[0];
    out->txn_id      = rd_le16(buf + 1);
    out->msg_id      = rd_le16(buf + 3);
    out->payload_len = rd_le16(buf + 5);
    if ((uint32_t)out->payload_len > len - J716F_QMI_HDR_BYTES) return -71;
    out->tlvs = buf + J716F_QMI_HDR_BYTES;
    return 0;
}

const uint8_t *j716f_qmi_find_tlv(const J716fQmiMsg *msg, uint8_t type, uint16_t *out_len) {
    if (!msg || !msg->tlvs) return NULL;
    uint32_t pos = 0u;
    while (pos + 3u <= msg->payload_len) {
        const uint8_t t = msg->tlvs[pos];
        const uint16_t l = rd_le16(msg->tlvs + pos + 1u);
        pos += 3u;
        if (pos + l > msg->payload_len) return NULL;
        if (t == type) {
            if (out_len) *out_len = l;
            return msg->tlvs + pos;
        }
        pos += l;
    }
    return NULL;
}

uint32_t j716f_qmi_sns_build_req(uint8_t *out, size_t cap, uint16_t txn_id,
                                 const uint8_t *pb_req, uint16_t pb_len) {
    /* QMI_SNS_CLIENT_REQ_V01: TLV 0x01 = uint16_t payload_len + payload[pb_len] */
    if (!out || (!pb_req && pb_len > 0u)) return 0u;
    if (pb_len > 65000u) return 0u;
    const uint16_t tlv_val_len = (uint16_t)(2u + pb_len);
    const uint16_t qmi_len = (uint16_t)(3u + tlv_val_len);
    const uint32_t total = J716F_QMI_HDR_BYTES + qmi_len;
    if (cap < total) return 0u;

    out[0] = J716F_QMI_FLAG_REQ;
    wr_le16(out + 1, txn_id);
    wr_le16(out + 3, J716F_QMI_SNS_CLIENT_REQ_V01);
    wr_le16(out + 5, qmi_len);

    out[7] = 0x01u;
    wr_le16(out + 8, tlv_val_len);
    wr_le16(out + 10, pb_len);
    if (pb_len > 0u) memcpy(out + 12, pb_req, pb_len);
    return total;
}

int j716f_qmi_sns_parse_resp(const J716fQmiMsg *msg, uint16_t *out_result,
                             uint16_t *out_error, uint64_t *out_client_id) {
    if (!msg || msg->msg_id != J716F_QMI_SNS_CLIENT_RESP_V01) return -22;
    uint16_t tlen = 0u;
    const uint8_t *resp = j716f_qmi_find_tlv(msg, 0x02u, &tlen);
    if (!resp || tlen < 4u) return -71;
    if (out_result) *out_result = rd_le16(resp);
    if (out_error)  *out_error  = rd_le16(resp + 2u);
    if (out_client_id) {
        *out_client_id = 0u;
        const uint8_t *cid = j716f_qmi_find_tlv(msg, 0x10u, &tlen);
        if (cid && tlen >= 8u) *out_client_id = rd_le64(cid);
    }
    return 0;
}

int j716f_qmi_sns_parse_ind(const J716fQmiMsg *msg, uint64_t *out_client_id,
                            const uint8_t **out_pb, uint32_t *out_pb_len) {
    if (!msg || !out_pb || !out_pb_len) return -22;
    if (msg->msg_id != J716F_QMI_SNS_CLIENT_REPORT_IND_V01 &&
        msg->msg_id != J716F_QMI_SNS_CLIENT_JUMBO_IND_V01) {
        return -22;
    }
    uint16_t tlen = 0u;
    if (out_client_id) {
        *out_client_id = 0u;
        const uint8_t *cid = j716f_qmi_find_tlv(msg, 0x01u, &tlen);
        if (cid && tlen >= 8u) *out_client_id = rd_le64(cid);
    }
    const uint8_t *pl = j716f_qmi_find_tlv(msg, 0x02u, &tlen);
    if (!pl || tlen < 2u) return -71;
    const uint16_t cnt = rd_le16(pl);
    if ((uint32_t)cnt > (uint32_t)(tlen - 2u)) return -71;
    *out_pb = pl + 2u;
    *out_pb_len = cnt;
    return 0;
}

/* =========================== Protobuf helpers =========================== */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    int err;
} PbWr;

static void pb_put_byte(PbWr *w, uint8_t b) {
    if (w->err || w->pos >= w->cap) { w->err = 1; return; }
    w->buf[w->pos++] = b;
}

static void pb_put_varint(PbWr *w, uint64_t v) {
    do {
        uint8_t b = (uint8_t)(v & 0x7Fu);
        v >>= 7;
        if (v) b |= 0x80u;
        pb_put_byte(w, b);
    } while (v && !w->err);
}

static void pb_put_tag(PbWr *w, uint32_t field, uint32_t wire_type) {
    pb_put_varint(w, ((uint64_t)field << 3) | (wire_type & 7u));
}

static void pb_put_fixed32(PbWr *w, uint32_t v) {
    if (w->err || w->pos + 4u > w->cap) { w->err = 1; return; }
    wr_le32(w->buf + w->pos, v);
    w->pos += 4u;
}

static void pb_put_fixed64(PbWr *w, uint64_t v) {
    if (w->err || w->pos + 8u > w->cap) { w->err = 1; return; }
    wr_le64(w->buf + w->pos, v);
    w->pos += 8u;
}

static void pb_put_bytes(PbWr *w, uint32_t field, const void *data, uint32_t len) {
    pb_put_tag(w, field, 2u);
    pb_put_varint(w, len);
    if (w->err || w->pos + len > w->cap) { w->err = 1; return; }
    if (len > 0u) memcpy(w->buf + w->pos, data, len);
    w->pos += len;
}

typedef struct {
    const uint8_t *buf;
    uint32_t len;
    uint32_t pos;
} PbRd;

static int pb_read_varint(PbRd *r, uint64_t *out) {
    uint64_t v = 0u;
    unsigned shift = 0u;
    while (r->pos < r->len && shift < 64u) {
        const uint8_t b = r->buf[r->pos++];
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if (!(b & 0x80u)) {
            *out = v;
            return 0;
        }
        shift += 7u;
    }
    return -71;
}

static int pb_skip(PbRd *r, uint32_t wire_type) {
    uint64_t tmp = 0u;
    switch (wire_type) {
    case 0u:
        return pb_read_varint(r, &tmp);
    case 1u:
        if (r->pos + 8u > r->len) return -71;
        r->pos += 8u;
        return 0;
    case 2u:
        if (pb_read_varint(r, &tmp) != 0 || tmp > r->len - r->pos) return -71;
        r->pos += (uint32_t)tmp;
        return 0;
    case 5u:
        if (r->pos + 4u > r->len) return -71;
        r->pos += 4u;
        return 0;
    default:
        return -71;
    }
}

static int pb_decode_suid(const uint8_t *buf, uint32_t len, J716fSnsSuid *out) {
    PbRd r = {buf, len, 0u};
    memset(out, 0, sizeof(*out));
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (pb_read_varint(&r, &tag) != 0) return -71;
        const uint32_t field = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == 1u) {
            if (r.pos + 8u > r.len) return -71;
            out->low = rd_le64(r.buf + r.pos);
            r.pos += 8u;
        } else if (field == 2u && wt == 1u) {
            if (r.pos + 8u > r.len) return -71;
            out->high = rd_le64(r.buf + r.pos);
            r.pos += 8u;
        } else {
            if (pb_skip(&r, wt) != 0) return -71;
        }
    }
    return 0;
}
uint32_t j716f_sns_encode_client_req(uint8_t *out, size_t cap,
                                     J716fSnsSuid suid, uint32_t msg_id,
                                     const uint8_t *inner_payload, uint32_t inner_len) {
    if (!out || (!inner_payload && inner_len > 0u)) return 0u;

    /* 1. Encode sns_std_suid (18 bytes) */
    uint8_t suid_buf[24];
    PbWr sw = {suid_buf, sizeof(suid_buf), 0u, 0};
    pb_put_tag(&sw, 1u, 1u); pb_put_fixed64(&sw, suid.low);
    pb_put_tag(&sw, 2u, 1u); pb_put_fixed64(&sw, suid.high);
    if (sw.err) return 0u;

    /* 2. Encode suspend_config: client_proc_type=0 (APSS), delivery_type=0 (WAKEUP) */
    uint8_t susp_buf[8];
    PbWr cw = {susp_buf, sizeof(susp_buf), 0u, 0};
    pb_put_tag(&cw, 1u, 0u); pb_put_varint(&cw, 0u);
    pb_put_tag(&cw, 2u, 0u); pb_put_varint(&cw, 0u);
    if (cw.err) return 0u;

    /* 3. Encode sns_std_request: field 2 = payload (if non-empty) */
    uint8_t req_buf[256];
    PbWr rw = {req_buf, sizeof(req_buf), 0u, 0};
    if (inner_len > 0u) {
        pb_put_bytes(&rw, 2u, inner_payload, inner_len);
        if (rw.err) return 0u;
    }

    /* 4. Assemble sns_client_request_msg */
    PbWr w = {out, cap, 0u, 0};
    pb_put_bytes(&w, 1u, suid_buf, (uint32_t)sw.pos);
    pb_put_tag(&w, 2u, 5u);
    pb_put_fixed32(&w, msg_id);
    pb_put_bytes(&w, 3u, susp_buf, (uint32_t)cw.pos);
    pb_put_bytes(&w, 4u, req_buf, (uint32_t)rw.pos);
    return w.err ? 0u : (uint32_t)w.pos;
}

uint32_t j716f_sns_build_suid_lookup_pb(uint8_t *out, size_t cap, const char *data_type) {
    if (!out || !data_type || !data_type[0]) return 0u;
    const size_t slen = strlen(data_type);
    if (slen > 64u) return 0u;

    uint8_t inner[96];
    PbWr iw = {inner, sizeof(inner), 0u, 0};
    pb_put_bytes(&iw, 1u, data_type, (uint32_t)slen);
    /* field 2: register_updates = false */
    pb_put_tag(&iw, 2u, 0u);
    pb_put_varint(&iw, 0u);
    if (iw.err) return 0u;

    const J716fSnsSuid lookup_suid = {J716F_SNS_SUID_LOOKUP_LOW, J716F_SNS_SUID_LOOKUP_HIGH};
    return j716f_sns_encode_client_req(out, cap, lookup_suid, J716F_SNS_MSGID_SUID_REQ,
                                       inner, (uint32_t)iw.pos);
}

int32_t j716f_f32_to_milli(uint32_t bits) {
    const uint32_t sign = bits >> 31;
    const int32_t exp = (int32_t)((bits >> 23) & 0xFFu) - 127;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (((bits >> 23) & 0xFFu) == 0xFFu) return 0; /* Inf / NaN */
    if (((bits >> 23) & 0xFFu) == 0u) return 0;    /* 0 / subnormal (< 1e-37) */

    /* value * 1000 = (mantissa * 1000) * 2^(exp - 23), mantissa in [2^23, 2^24) */
    const uint64_t m = ((uint64_t)(0x800000u | frac)) * 1000ULL;
    const int32_t shift = exp - 23;
    uint64_t mag = 0u;
    if (shift >= 0) {
        if (shift >= 30) {
            mag = 2000000000ULL;
        } else {
            mag = m << shift;
        }
    } else {
        const uint32_t rshift = (uint32_t)(-shift);
        if (rshift >= 63u) {
            mag = 0u;
        } else {
            mag = (m + (1ULL << (rshift - 1u))) >> rshift;
        }
    }
    if (mag > 2000000000ULL) mag = 2000000000ULL;
    return sign ? -(int32_t)mag : (int32_t)mag;
}

uint32_t j716f_hz_to_f32(uint32_t hz) {
    if (hz == 0u) return 0u;
    uint32_t msb = 31u;
    while (msb > 0u && ((hz >> msb) & 1u) == 0u) --msb;
    const uint32_t exp = 127u + msb;
    uint32_t frac = 0u;
    if (msb <= 23u) {
        frac = (hz << (23u - msb)) & 0x7FFFFFu;
    } else {
        frac = (hz >> (msb - 23u)) & 0x7FFFFFu;
    }
    return (exp << 23) | frac;
}

uint32_t j716f_sns_build_stream_cfg_pb(uint8_t *out, size_t cap, J716fSnsSuid suid, uint32_t sample_rate_hz) {
    uint8_t inner[16];
    const uint32_t fbits = j716f_hz_to_f32(sample_rate_hz);
    PbWr iw = {inner, sizeof(inner), 0u, 0};
    pb_put_tag(&iw, 1u, 5u);
    pb_put_fixed32(&iw, fbits);
    if (iw.err) return 0u;
    return j716f_sns_encode_client_req(out, cap, suid, J716F_SNS_MSGID_STD_SENSOR_CFG,
                                       inner, (uint32_t)iw.pos);
}

uint32_t j716f_sns_build_onchange_cfg_pb(uint8_t *out, size_t cap, J716fSnsSuid suid) {
    return j716f_sns_encode_client_req(out, cap, suid, J716F_SNS_MSGID_ON_CHANGE_CFG, NULL, 0u);
}

static int pb_decode_single_event(const uint8_t *buf, uint32_t len, J716fSnsSuid suid,
                                  J716fSnsEventCb cb, void *ctx) {
    PbRd r = {buf, len, 0u};
    uint32_t msg_id = 0u;
    uint64_t ts = 0u;
    const uint8_t *payload = NULL;
    uint32_t payload_len = 0u;

    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (pb_read_varint(&r, &tag) != 0) return -71;
        const uint32_t field = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == 5u) {
            if (r.pos + 4u > r.len) return -71;
            msg_id = rd_le32(r.buf + r.pos);
            r.pos += 4u;
        } else if (field == 2u && wt == 1u) {
            if (r.pos + 8u > r.len) return -71;
            ts = rd_le64(r.buf + r.pos);
            r.pos += 8u;
        } else if (field == 3u && wt == 2u) {
            uint64_t blen = 0u;
            if (pb_read_varint(&r, &blen) != 0 || blen > r.len - r.pos) return -71;
            payload = r.buf + r.pos;
            payload_len = (uint32_t)blen;
            r.pos += payload_len;
        } else {
            if (pb_skip(&r, wt) != 0) return -71;
        }
    }
    if (cb) cb(ctx, suid, msg_id, ts, payload, payload_len);
    return 0;
}

int j716f_sns_decode_client_event_msg(const uint8_t *pb, uint32_t len,
                                      J716fSnsEventCb cb, void *ctx) {
    if (!pb || len == 0u) return -71;
    PbRd r = {pb, len, 0u};
    J716fSnsSuid suid = {0u, 0u};

    /* First pass: locate SUID (field 1) in case events precede SUID on wire */
    PbRd scan = r;
    while (scan.pos < scan.len) {
        uint64_t tag = 0u;
        if (pb_read_varint(&scan, &tag) != 0) return -71;
        const uint32_t field = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == 2u) {
            uint64_t blen = 0u;
            if (pb_read_varint(&scan, &blen) != 0 || blen > scan.len - scan.pos) return -71;
            if (pb_decode_suid(scan.buf + scan.pos, (uint32_t)blen, &suid) != 0) return -71;
            scan.pos += (uint32_t)blen;
        } else {
            if (pb_skip(&scan, wt) != 0) return -71;
        }
    }

    /* Second pass: dispatch every repeated sns_client_event (field 2) */
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (pb_read_varint(&r, &tag) != 0) return -71;
        const uint32_t field = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (field == 2u && wt == 2u) {
            uint64_t blen = 0u;
            if (pb_read_varint(&r, &blen) != 0 || blen > r.len - r.pos) return -71;
            if (pb_decode_single_event(r.buf + r.pos, (uint32_t)blen, suid, cb, ctx) != 0) return -71;
            r.pos += (uint32_t)blen;
        } else {
            if (pb_skip(&r, wt) != 0) return -71;
        }
    }
    return 0;
}
int j716f_sns_decode_suid_event(const uint8_t *pb, uint32_t len, J716fSnsSuidEvent *out) {
    if (!pb || !out) return -22;
    memset(out, 0, sizeof(*out));
    PbRd r = {pb, len, 0u};
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (pb_read_varint(&r, &tag) != 0) return -71;
        const uint32_t field = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == 2u) {
            uint64_t slen = 0u;
            if (pb_read_varint(&r, &slen) != 0 || slen > r.len - r.pos) return -71;
            const size_t copy = (slen < sizeof(out->data_type) - 1u)
                                    ? (size_t)slen
                                    : (sizeof(out->data_type) - 1u);
            memcpy(out->data_type, r.buf + r.pos, copy);
            out->data_type[copy] = '\0';
            r.pos += (uint32_t)slen;
        } else if (field == 2u && wt == 2u) {
            uint64_t blen = 0u;
            if (pb_read_varint(&r, &blen) != 0 || blen > r.len - r.pos) return -71;
            if (out->count < J716F_SNS_MAX_SUIDS) {
                if (pb_decode_suid(r.buf + r.pos, (uint32_t)blen, &out->suids[out->count]) != 0) {
                    return -71;
                }
                ++out->count;
            }
            r.pos += (uint32_t)blen;
        } else {
            if (pb_skip(&r, wt) != 0) return -71;
        }
    }
    return 0;
}
int j716f_sns_decode_sensor_event(const uint8_t *pb, uint32_t len, J716fSnsSensorSample *out) {
    if (!pb || !out) return -22;
    memset(out, 0, sizeof(*out));
    PbRd r = {pb, len, 0u};
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (pb_read_varint(&r, &tag) != 0) return -71;
        const uint32_t field = (uint32_t)(tag >> 3);
        const uint32_t wt = (uint32_t)(tag & 7u);
        if (field == 1u && wt == 5u) {
            /* Unpacked float */
            if (r.pos + 4u > r.len) return -71;
            const uint32_t bits = rd_le32(r.buf + r.pos);
            r.pos += 4u;
            if (out->count < J716F_SNS_MAX_DATA_FLOATS) {
                out->raw_f32[out->count] = bits;
                out->milli[out->count] = j716f_f32_to_milli(bits);
                ++out->count;
            }
        } else if (field == 1u && wt == 2u) {
            /* Packed repeated float */
            uint64_t blen = 0u;
            if (pb_read_varint(&r, &blen) != 0 || blen > r.len - r.pos || (blen & 3u) != 0u) {
                return -71;
            }
            const uint32_t end = r.pos + (uint32_t)blen;
            while (r.pos + 4u <= end) {
                const uint32_t bits = rd_le32(r.buf + r.pos);
                r.pos += 4u;
                if (out->count < J716F_SNS_MAX_DATA_FLOATS) {
                    out->raw_f32[out->count] = bits;
                    out->milli[out->count] = j716f_f32_to_milli(bits);
                    ++out->count;
                }
            }
        } else if (field == 2u && wt == 0u) {
            uint64_t stv = 0u;
            if (pb_read_varint(&r, &stv) != 0) return -71;
            out->status = (uint32_t)stv;
        } else {
            if (pb_skip(&r, wt) != 0) return -71;
        }
    }
    return 0;
}

/* ==================== Gravity -> DeviceOrientation Filter ==================== */

int32_t j716f_accel_mps2_to_mg(int32_t milli_mps2) {
    int64_t mg = ((int64_t)milli_mps2 * 1000LL) / 9807LL;
    if (mg > 16000LL) mg = 16000LL;
    if (mg < -16000LL) mg = -16000LL;
    return (int32_t)mg;
}

void j716f_orient_filter_init(J716fOrientFilter *f, uint32_t min_streak) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    f->min_streak = (min_streak > 0u) ? min_streak : 4u;
    f->allow_portrait = 1u;
}

void j716f_orient_filter_set_portrait(J716fOrientFilter *f, uint32_t allow) {
    if (!f) return;
    f->allow_portrait = allow ? 1u : 0u;
}

static int32_t i32_abs(int32_t v) {
    return (v < 0) ? (v == INT32_MIN ? INT32_MAX : -v) : v;
}

int j716f_orient_filter_update(J716fOrientFilter *f, int32_t ax_mm, int32_t ay_mm, int32_t az_mm) {
    if (!f) return 0;
    const int32_t ax = i32_abs(ax_mm);
    const int32_t ay = i32_abs(ay_mm);
    const int32_t az = i32_abs(az_mm);

    /* Ignore free-fall or extreme linear-acceleration jolts (gravity ~ 9807 mm/s^2) */
    const int32_t l1 = ax + ay + az;
    if (l1 < 5500 || l1 > 20000) return 0;

    /*
     * TB-J716F hardware-calibrated BMI220 frame (measured via SLPI on 2560x1600 GOP display):
     *   +Z_slpi = out of screen (flat face-up -> az ≈ +9.8 m/s^2)
     *   +X_slpi = top long edge / front camera (normal upright landscape -> ax ≈ +9.8 m/s^2)
     *   +Y_slpi = left short edge, -Y_slpi = right short edge / USB-C (right-hand rule)
     *
     * On the 2560x1600 landscape-native GOP display (display-rotation=0):
     *   orient 1 (0x65) = 0 deg upright landscape  -> +X_slpi
     *   orient 2 (0x66) = 180 deg upside-down      -> -X_slpi
     *   orient 3 (0x67) = 90 deg CCW (right edge up) -> -Y_slpi
     *   orient 4 (0x68) = 90 deg CW  (left edge up)  -> +Y_slpi
     */
    uint32_t next = J716F_ORIENT_AMBIGUOUS;
    if (az >= 7800 && ax < 4500 && ay < 4500) {
        next = (az_mm >= 0) ? J716F_ORIENT_FACE_UP : J716F_ORIENT_FACE_DOWN;
    } else if (ax >= 6000 && ax >= ay + 1500) {
        next = (ax_mm >= 0) ? J716F_ORIENT_PORTRAIT : J716F_ORIENT_PORTRAIT_UPSIDEDOWN;
    } else if (ay >= 6000 && ay >= ax + 1500) {
        if (!f->allow_portrait) return 0;
        next = (ay_mm < 0) ? J716F_ORIENT_LANDSCAPE_LEFT : J716F_ORIENT_LANDSCAPE_RIGHT;
    } else {
        /* Deadband hysteresis zone: keep current orientation */
        return 0;
    }

    if (next == f->current) {
        f->candidate = next;
        f->streak = f->min_streak;
        return 0;
    }
    if (next == f->candidate) {
        if (f->streak < f->min_streak) ++f->streak;
    } else {
        f->candidate = next;
        f->streak = 1u;
    }
    if (f->streak >= f->min_streak) {
        f->current = next;
        return 1;
    }
    return 0;
}
