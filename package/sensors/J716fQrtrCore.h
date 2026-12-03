/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C, allocation-free QRTR v1 + QMI + Qualcomm SEE (SNS Client API) Protobuf
 * encoder/decoder for TB-J716F SLPI sensor bring-up.
 *
 * Host-testable under ASan/UBSan with zero IOKit or OS dependencies.
 */
#ifndef J716F_QRTR_CORE_H
#define J716F_QRTR_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- QRTR v1 wire constants (Linux net/qrtr/qrtr.c) ---- */
#define J716F_QRTR_VERSION_1            1u
#define J716F_QRTR_HDR_BYTES            32u
#define J716F_QRTR_CTRL_BYTES           20u
#define J716F_QRTR_NODE_LOCAL           1u
#define J716F_QRTR_NODE_BCAST           0xFFFFFFFFu
#define J716F_QRTR_PORT_CTRL            0xFFFFFFFEu
#define J716F_QRTR_PORT_CLIENT_BASE     0x4001u

enum {
    J716F_QRTR_TYPE_DATA        = 1u,
    J716F_QRTR_TYPE_HELLO       = 2u,
    J716F_QRTR_TYPE_BYE         = 3u,
    J716F_QRTR_TYPE_NEW_SERVER  = 4u,
    J716F_QRTR_TYPE_DEL_SERVER  = 5u,
    J716F_QRTR_TYPE_DEL_CLIENT  = 6u,
    J716F_QRTR_TYPE_RESUME_TX   = 7u,
    J716F_QRTR_TYPE_EXIT        = 8u,
    J716F_QRTR_TYPE_PING        = 9u,
    J716F_QRTR_TYPE_NEW_LOOKUP  = 10u,
    J716F_QRTR_TYPE_DEL_LOOKUP  = 11u,
};

typedef struct {
    uint32_t version;
    uint32_t type;
    uint32_t src_node;
    uint32_t src_port;
    uint32_t confirm_rx;
    uint32_t size;
    uint32_t dst_node;
    uint32_t dst_port;
} J716fQrtrHdr;

typedef struct {
    uint32_t service;
    uint32_t instance;
    uint32_t node;
    uint32_t port;
    uint8_t valid;
} J716fQrtrService;

#define J716F_QRTR_MAX_SERVERS          32u
#define J716F_QRTR_MAX_LOOKUPS          16u

typedef struct {
    uint32_t local_node;
    uint32_t remote_node;
    uint8_t hello_rx;
    uint8_t hello_tx;
    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_ctrl;
    uint32_t rx_data;
    uint32_t rx_bad;
    uint32_t resume_tx_sent;
    uint32_t server_count;
    uint32_t lookup_count;
    J716fQrtrService servers[J716F_QRTR_MAX_SERVERS];
    J716fQrtrService lookups[J716F_QRTR_MAX_LOOKUPS];
} J716fQrtrState;

/* Decoded QRTR frame view (zero-copy into input buffer). */
typedef struct {
    J716fQrtrHdr hdr;
    const uint8_t *payload;
    uint32_t payload_len;
    /* Set to 1 if caller should send a RESUME_TX to (hdr.src_node, hdr.src_port). */
    uint8_t need_resume_tx;
    /* Set to 1 if caller should reply with HELLO (e.g. received remote HELLO or PING). */
    uint8_t need_hello_reply;
} J716fQrtrRx;

void j716f_qrtr_init(J716fQrtrState *st, uint32_t local_node);

/* Build QRTR v1 wire packets; returns total wire byte length or 0 on error. */
uint32_t j716f_qrtr_build_ctrl(uint8_t *out, size_t cap, uint32_t type,
                               uint32_t src_node, uint32_t dst_node,
                               uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3);
uint32_t j716f_qrtr_build_hello(uint8_t *out, size_t cap, uint32_t src_node);
uint32_t j716f_qrtr_build_resume_tx(uint8_t *out, size_t cap, uint32_t src_node,
                                    uint32_t dst_node, uint32_t client_node, uint32_t client_port);
uint32_t j716f_qrtr_build_new_server(uint8_t *out, size_t cap, uint32_t src_node, uint32_t dst_node,
                                     uint32_t service, uint32_t instance, uint32_t node, uint32_t port);
uint32_t j716f_qrtr_build_data(uint8_t *out, size_t cap,
                               uint32_t src_node, uint32_t src_port,
                               uint32_t dst_node, uint32_t dst_port,
                               uint32_t confirm_rx,
                               const void *payload, uint32_t payload_len);

/* Parse one incoming QRTR v1 packet and update service/lookup registry.
 * Returns 0 on success, negative errno on malformed packet. */
int j716f_qrtr_ingest(J716fQrtrState *st, const uint8_t *buf, uint32_t len, J716fQrtrRx *out);

/* Lookup a discovered remote server by QMI service ID; returns NULL if absent. */
const J716fQrtrService *j716f_qrtr_find_server(const J716fQrtrState *st, uint32_t service);

/* ---- QMI wire constants (SNS Client API v01, service 400) ---- */
#define J716F_QMI_HDR_BYTES             7u
#define J716F_QMI_FLAG_REQ              0x00u
#define J716F_QMI_FLAG_RESP             0x02u
#define J716F_QMI_FLAG_IND              0x04u

#define J716F_QMI_SNS_CLIENT_REQ_V01          0x0020u
#define J716F_QMI_SNS_CLIENT_RESP_V01         0x0020u
#define J716F_QMI_SNS_CLIENT_REPORT_IND_V01   0x0021u
#define J716F_QMI_SNS_CLIENT_JUMBO_IND_V01    0x0022u

typedef struct {
    uint8_t flags;
    uint16_t txn_id;
    uint16_t msg_id;
    uint16_t payload_len;
    const uint8_t *tlvs;
} J716fQmiMsg;

int j716f_qmi_parse(const uint8_t *buf, uint32_t len, J716fQmiMsg *out);
const uint8_t *j716f_qmi_find_tlv(const J716fQmiMsg *msg, uint8_t type, uint16_t *out_len);

/* Wrap a serialized sns_client_request_msg protobuf into QMI_SNS_CLIENT_REQ_V01 (TLV 0x01). */
uint32_t j716f_qmi_sns_build_req(uint8_t *out, size_t cap, uint16_t txn_id,
                                 const uint8_t *pb_req, uint16_t pb_len);

/* Extract (result, error, client_id) from QMI_SNS_CLIENT_RESP_V01. Returns 0 on parse success. */
int j716f_qmi_sns_parse_resp(const J716fQmiMsg *msg, uint16_t *out_result,
                             uint16_t *out_error, uint64_t *out_client_id);

/* Extract protobuf sns_client_event_msg bytes from QMI_SNS_CLIENT_REPORT_IND_V01 / JUMBO_IND. */
int j716f_qmi_sns_parse_ind(const J716fQmiMsg *msg, uint64_t *out_client_id,
                            const uint8_t **out_pb, uint32_t *out_pb_len);

/* ---- Qualcomm SEE Protobuf (sns_client / sns_suid / sns_std_sensor) ---- */
#define J716F_SNS_SUID_LOOKUP_LOW       0xABABABABABABABABULL
#define J716F_SNS_SUID_LOOKUP_HIGH      0xABABABABABABABABULL

#define J716F_SNS_MSGID_SUID_REQ        512u
#define J716F_SNS_MSGID_SUID_EVENT      768u
#define J716F_SNS_MSGID_STD_SENSOR_CFG  513u
#define J716F_SNS_MSGID_ON_CHANGE_CFG   514u
#define J716F_SNS_MSGID_STD_ATTR_REQ    1u
#define J716F_SNS_MSGID_STD_SENSOR_EV   1025u
#define J716F_SNS_MSGID_STD_ERROR_EV    128u

typedef struct {
    uint64_t low;
    uint64_t high;
} J716fSnsSuid;

#define J716F_SNS_MAX_SUIDS             8u
typedef struct {
    char data_type[32];
    uint32_t count;
    J716fSnsSuid suids[J716F_SNS_MAX_SUIDS];
} J716fSnsSuidEvent;

#define J716F_SNS_MAX_DATA_FLOATS       8u
typedef struct {
    uint32_t count;
    uint32_t raw_f32[J716F_SNS_MAX_DATA_FLOATS]; /* raw IEEE-754 binary32 bits (kernel-safe, no FP regs) */
    int32_t milli[J716F_SNS_MAX_DATA_FLOATS];    /* converted value * 1000 (clamped) */
    uint32_t status;
} J716fSnsSensorSample;

/* Pure-integer IEEE-754 binary32 helpers (zero FP/NEON instructions for XNU -mgeneral-regs-only). */
int32_t j716f_f32_to_milli(uint32_t f32_bits);
uint32_t j716f_hz_to_f32(uint32_t hz);

/* Encode sns_client_request_msg wrapping an inner request payload. */
uint32_t j716f_sns_encode_client_req(uint8_t *out, size_t cap,
                                     J716fSnsSuid suid, uint32_t msg_id,
                                     const uint8_t *inner_payload, uint32_t inner_len);

/* Build complete sns_client_request_msg protobufs for common operations. */
uint32_t j716f_sns_build_suid_lookup_pb(uint8_t *out, size_t cap, const char *data_type);
uint32_t j716f_sns_build_stream_cfg_pb(uint8_t *out, size_t cap, J716fSnsSuid suid, uint32_t sample_rate_hz);
uint32_t j716f_sns_build_onchange_cfg_pb(uint8_t *out, size_t cap, J716fSnsSuid suid);

/* Decode sns_client_event_msg protobuf: invokes callback for each inner sns_client_event. */
typedef void (*J716fSnsEventCb)(void *ctx, J716fSnsSuid suid, uint32_t msg_id,
                                uint64_t timestamp, const uint8_t *payload, uint32_t payload_len);
int j716f_sns_decode_client_event_msg(const uint8_t *pb, uint32_t len,
                                      J716fSnsEventCb cb, void *ctx);

/* Decode inner sns_suid_event (msg_id 768) or sns_std_sensor_event (msg_id 1025). */
int j716f_sns_decode_suid_event(const uint8_t *pb, uint32_t len, J716fSnsSuidEvent *out);
int j716f_sns_decode_sensor_event(const uint8_t *pb, uint32_t len, J716fSnsSensorSample *out);

/* Apple kHIDPage_AppleVendorMotion (0xFF0C) DeviceOrientation indices (usage = 0x64 + idx) */
enum {
    J716F_ORIENT_AMBIGUOUS           = 0u, /* 0x64 */
    J716F_ORIENT_PORTRAIT            = 1u, /* 0x65 */
    J716F_ORIENT_PORTRAIT_UPSIDEDOWN = 2u, /* 0x66 */
    J716F_ORIENT_LANDSCAPE_LEFT      = 3u, /* 0x67 */
    J716F_ORIENT_LANDSCAPE_RIGHT     = 4u, /* 0x68 */
    J716F_ORIENT_FACE_UP             = 5u, /* 0x69 */
    J716F_ORIENT_FACE_DOWN           = 6u, /* 0x6A */
};

typedef struct {
    uint32_t current;        /* committed J716F_ORIENT_* (0 = none yet) */
    uint32_t candidate;      /* pending orientation during debounce */
    uint32_t streak;         /* consecutive samples matching candidate */
    uint32_t min_streak;     /* required consecutive samples (default 4) */
    uint32_t allow_portrait; /* 0 = landscape 0/180 + flat only; 1 = full 4-way */
} J716fOrientFilter;

/* Convert SLPI milli-m/s^2 (9807 = 1g) to signed milli-g clamped to [-16000, +16000]. */
int32_t j716f_accel_mps2_to_mg(int32_t milli_mps2);

/* Classify gravity vector (ax, ay, az in SLPI milli-m/s^2) with hysteresis & debounce.
 * Returns 1 if committed orientation changed (check f->current), 0 otherwise. */
void j716f_orient_filter_init(J716fOrientFilter *f, uint32_t min_streak);
void j716f_orient_filter_set_portrait(J716fOrientFilter *f, uint32_t allow);
int  j716f_orient_filter_update(J716fOrientFilter *f, int32_t ax_mm, int32_t ay_mm, int32_t az_mm);

#ifdef __cplusplus
}
#endif

#endif /* J716F_QRTR_CORE_H */
