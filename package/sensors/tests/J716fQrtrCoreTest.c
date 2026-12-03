/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit tests for J716fQrtrCore (QRTR v1 + QMI + SEE Protobuf). */
#include "../J716fQrtrCore.h"
#include "../J716fSlpiBoard.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static void test_qrtr_ctrl_and_registry(void) {
    J716fQrtrState st;
    j716f_qrtr_init(&st, J716F_QRTR_NODE_LOCAL);

    uint8_t buf[128];
    uint32_t n = j716f_qrtr_build_hello(buf, sizeof(buf), 9u);
    assert(n == 52u);

    J716fQrtrRx rx;
    assert(j716f_qrtr_ingest(&st, buf, n, &rx) == 0);
    assert(st.hello_rx == 1u);
    assert(st.remote_node == 9u);
    assert(rx.need_hello_reply == 1u);
    assert(rx.need_resume_tx == 0u);

    /* NEW_SERVER for SNS_CLIENT_SVC (400) on node 9 port 12 */
    n = j716f_qrtr_build_new_server(buf, sizeof(buf), 9u, 1u,
                                    J716F_QMI_SVC_SNS_CLIENT, 1u, 9u, 12u);
    assert(n == 52u);
    assert(j716f_qrtr_ingest(&st, buf, n, &rx) == 0);
    assert(st.server_count == 1u);
    const J716fQrtrService *svc = j716f_qrtr_find_server(&st, J716F_QMI_SVC_SNS_CLIENT);
    assert(svc != NULL);
    assert(svc->node == 9u && svc->port == 12u && svc->instance == 1u);

    /* NEW_LOOKUP for TFTP_RFS (4096) */
    n = j716f_qrtr_build_ctrl(buf, sizeof(buf), J716F_QRTR_TYPE_NEW_LOOKUP,
                              9u, 1u, J716F_QMI_SVC_TFTP_RFS, 0u, 9u, 33u);
    assert(j716f_qrtr_ingest(&st, buf, n, &rx) == 0);
    assert(st.lookup_count == 1u);
    assert(st.lookups[0].service == J716F_QMI_SVC_TFTP_RFS);

    /* DATA with confirm_rx=1 and unaligned length (5 bytes -> padded to 8) */
    const uint8_t payload[5] = {1, 2, 3, 4, 5};
    n = j716f_qrtr_build_data(buf, sizeof(buf), 9u, 12u, 1u, 0x4001u, 1u, payload, 5u);
    assert(n == 32u + 8u);
    assert(j716f_qrtr_ingest(&st, buf, n, &rx) == 0);
    assert(rx.hdr.type == J716F_QRTR_TYPE_DATA);
    assert(rx.payload_len == 5u);
    assert(rx.need_resume_tx == 1u);
    assert(memcmp(rx.payload, payload, 5u) == 0);

    /* Negative: truncated / bad version */
    assert(j716f_qrtr_ingest(&st, buf, 16u, &rx) < 0);
    buf[0] = 2u;
    assert(j716f_qrtr_ingest(&st, buf, n, &rx) < 0);
}

static void test_qmi_and_sns_requests(void) {
    uint8_t pb[128];
    const uint32_t pblen = j716f_sns_build_suid_lookup_pb(pb, sizeof(pb), "accel");
    assert(pblen > 20u && pblen < sizeof(pb));

    uint8_t qmi[160];
    const uint32_t qlen = j716f_qmi_sns_build_req(qmi, sizeof(qmi), 7u, pb, (uint16_t)pblen);
    assert(qlen == 7u + 3u + 2u + pblen);

    J716fQmiMsg msg;
    assert(j716f_qmi_parse(qmi, qlen, &msg) == 0);
    assert(msg.flags == J716F_QMI_FLAG_REQ);
    assert(msg.txn_id == 7u);
    assert(msg.msg_id == J716F_QMI_SNS_CLIENT_REQ_V01);
    uint16_t tlen = 0u;
    const uint8_t *tlv = j716f_qmi_find_tlv(&msg, 0x01u, &tlen);
    assert(tlv != NULL && tlen == 2u + pblen);

    /* Parse synthetic QMI_SNS_CLIENT_RESP_V01 */
    uint8_t resp[32] = {
        J716F_QMI_FLAG_RESP, 7u, 0u, 0x20u, 0x00u, 18u, 0u,
        0x02u, 4u, 0u,  0u, 0u, 0u, 0u,
        0x10u, 8u, 0u,  0x42u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
    };
    assert(j716f_qmi_parse(resp, 7u + 18u, &msg) == 0);
    uint16_t res = 99u, err = 99u;
    uint64_t cid = 0u;
    assert(j716f_qmi_sns_parse_resp(&msg, &res, &err, &cid) == 0);
    assert(res == 0u && err == 0u && cid == 0x42ULL);

    /* Stream & on-change config builders + integer IEEE-754 helpers */
    assert(j716f_hz_to_f32(10u) == 0x41200000u);
    assert(j716f_hz_to_f32(20u) == 0x41A00000u);
    assert(j716f_f32_to_milli(0x411CF5C3u) == 9810);   /* ~9.81f */
    assert(j716f_f32_to_milli(0xBE4CCCCDu) == -200);   /* -0.2f */
    const J716fSnsSuid accel_suid = {0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL};
    assert(j716f_sns_build_stream_cfg_pb(pb, sizeof(pb), accel_suid, 20u) > 20u);
    assert(j716f_sns_build_onchange_cfg_pb(pb, sizeof(pb), accel_suid) > 20u);
}

typedef struct {
    int count;
    J716fSnsSuid suid;
    uint32_t msg_id;
    uint64_t ts;
    J716fSnsSuidEvent suid_ev;
    J716fSnsSensorSample sample;
} EvSink;

static void on_sns_ev(void *ctx, J716fSnsSuid suid, uint32_t msg_id,
                      uint64_t ts, const uint8_t *pl, uint32_t plen) {
    EvSink *s = (EvSink *)ctx;
    ++s->count;
    s->suid = suid;
    s->msg_id = msg_id;
    s->ts = ts;
    if (msg_id == J716F_SNS_MSGID_SUID_EVENT) {
        assert(j716f_sns_decode_suid_event(pl, plen, &s->suid_ev) == 0);
    } else if (msg_id == J716F_SNS_MSGID_STD_SENSOR_EV) {
        assert(j716f_sns_decode_sensor_event(pl, plen, &s->sample) == 0);
    }
}

static void test_sns_event_decoding(void) {
    /* Hand-craft sns_std_sensor_event with packed 3 floats (0.1, -0.2, 9.81) + status=3 */
    float vals[3] = {0.1f, -0.2f, 9.81f};
    uint8_t sensor_ev[32];
    size_t p = 0;
    sensor_ev[p++] = 0x0Au; /* field 1, wire type 2 (packed float) */
    sensor_ev[p++] = 12u;
    memcpy(sensor_ev + p, vals, 12u); p += 12u;
    sensor_ev[p++] = 0x10u; /* field 2, wire type 0 (status) */
    sensor_ev[p++] = 3u;

    /* Wrap in sns_client_event (msg_id=1025, ts=12345678, payload=sensor_ev) */
    uint8_t ev[64];
    size_t ep = 0;
    ev[ep++] = 0x0Du; wr32(ev + ep, J716F_SNS_MSGID_STD_SENSOR_EV); ep += 4u;
    ev[ep++] = 0x11u; wr64(ev + ep, 12345678ULL); ep += 8u;
    ev[ep++] = 0x1Au; ev[ep++] = (uint8_t)p;
    memcpy(ev + ep, sensor_ev, p); ep += p;

    /* Wrap in sns_client_event_msg (suid + events) */
    uint8_t suid_pb[18];
    suid_pb[0] = 0x09u; wr64(suid_pb + 1, 0xCAFEBABE00000001ULL);
    suid_pb[9] = 0x11u; wr64(suid_pb + 10, 0xDEADBEEF00000002ULL);

    uint8_t msg_pb[128];
    size_t mp = 0;
    msg_pb[mp++] = 0x0Au; msg_pb[mp++] = 18u;
    memcpy(msg_pb + mp, suid_pb, 18u); mp += 18u;
    msg_pb[mp++] = 0x12u; msg_pb[mp++] = (uint8_t)ep;
    memcpy(msg_pb + mp, ev, ep); mp += ep;

    /* Wrap in QMI_SNS_CLIENT_REPORT_IND_V01 */
    uint8_t qmi[192];
    const uint16_t qlen = (uint16_t)(11u + 3u + 2u + mp);
    qmi[0] = J716F_QMI_FLAG_IND;
    qmi[1] = 1u; qmi[2] = 0u;
    qmi[3] = 0x21u; qmi[4] = 0x00u;
    qmi[5] = (uint8_t)(qlen & 0xFFu); qmi[6] = (uint8_t)(qlen >> 8);
    qmi[7] = 0x01u; qmi[8] = 8u; qmi[9] = 0u;
    wr64(qmi + 10, 0x99ULL);
    qmi[18] = 0x02u;
    const uint16_t t2len = (uint16_t)(2u + mp);
    qmi[19] = (uint8_t)(t2len & 0xFFu); qmi[20] = (uint8_t)(t2len >> 8);
    qmi[21] = (uint8_t)(mp & 0xFFu); qmi[22] = (uint8_t)(mp >> 8);
    memcpy(qmi + 23, msg_pb, mp);

    J716fQmiMsg qm;
    assert(j716f_qmi_parse(qmi, 7u + qlen, &qm) == 0);
    uint64_t cid = 0u;
    const uint8_t *pb_out = NULL;
    uint32_t pb_len = 0u;
    assert(j716f_qmi_sns_parse_ind(&qm, &cid, &pb_out, &pb_len) == 0);
    assert(cid == 0x99ULL && pb_len == mp);

    EvSink sink;
    memset(&sink, 0, sizeof(sink));
    assert(j716f_sns_decode_client_event_msg(pb_out, pb_len, on_sns_ev, &sink) == 0);
    assert(sink.count == 1);
    assert(sink.suid.low == 0xCAFEBABE00000001ULL && sink.suid.high == 0xDEADBEEF00000002ULL);
    assert(sink.ts == 12345678ULL);
    assert(sink.sample.count == 3u);
    assert(sink.sample.milli[0] == 100);
    assert(sink.sample.milli[1] == -200);
    assert(sink.sample.milli[2] == 9810);
    assert(sink.sample.status == 3u);
}

static void test_orient_filter(void) {
    assert(j716f_accel_mps2_to_mg(9807) == 1000);
    assert(j716f_accel_mps2_to_mg(-9807) == -1000);
    assert(j716f_accel_mps2_to_mg(500000) == 16000);
    assert(j716f_accel_mps2_to_mg(-500000) == -16000);

    J716fOrientFilter f;
    j716f_orient_filter_init(&f, 3u);
    /* Face-up: (0, 0, +9807) needs 3 samples to commit */
    assert(j716f_orient_filter_update(&f, 50, 40, 9787) == 0);
    assert(j716f_orient_filter_update(&f, 50, 40, 9787) == 0);
    assert(j716f_orient_filter_update(&f, 50, 40, 9787) == 1);
    assert(f.current == J716F_ORIENT_FACE_UP);
    assert(j716f_orient_filter_update(&f, 50, 40, 9787) == 0);

    /* Free-fall / jolt ignored */
    assert(j716f_orient_filter_update(&f, 100, 100, 100) == 0);
    assert(f.current == J716F_ORIENT_FACE_UP);

    /* Upright normal landscape (+X up -> orient 1 = 0 deg on 2560x1600 GOP) */
    assert(j716f_orient_filter_update(&f, 9500, 200, 500) == 0);
    assert(j716f_orient_filter_update(&f, 9500, 200, 500) == 0);
    assert(j716f_orient_filter_update(&f, 9500, 200, 500) == 1);
    assert(f.current == J716F_ORIENT_PORTRAIT);

    /* Upside-down landscape (-X up -> orient 2 = 180 deg) */
    assert(j716f_orient_filter_update(&f, -9600, 100, 400) == 0);
    assert(j716f_orient_filter_update(&f, -9600, 100, 400) == 0);
    assert(j716f_orient_filter_update(&f, -9600, 100, 400) == 1);
    assert(f.current == J716F_ORIENT_PORTRAIT_UPSIDEDOWN);

    /* 90 deg CCW portrait (-Y up -> orient 3) */
    assert(j716f_orient_filter_update(&f, 100, -9600, 400) == 0);
    assert(j716f_orient_filter_update(&f, 100, -9600, 400) == 0);
    assert(j716f_orient_filter_update(&f, 100, -9600, 400) == 1);
    assert(f.current == J716F_ORIENT_LANDSCAPE_LEFT);

    /* 90 deg CW portrait (+Y up -> orient 4) */
    assert(j716f_orient_filter_update(&f, 100, 9600, 400) == 0);
    assert(j716f_orient_filter_update(&f, 100, 9600, 400) == 0);
    assert(j716f_orient_filter_update(&f, 100, 9600, 400) == 1);
    assert(f.current == J716F_ORIENT_LANDSCAPE_RIGHT);

    /* Landscape-safe mode (j716f-sensors=2): holds landscape on +/-Y tilt, flips 0<->180 on +/-X */
    j716f_orient_filter_init(&f, 3u);
    j716f_orient_filter_set_portrait(&f, 0u);
    assert(j716f_orient_filter_update(&f, 9600, 0, 200) == 0);
    assert(j716f_orient_filter_update(&f, 9600, 0, 200) == 0);
    assert(j716f_orient_filter_update(&f, 9600, 0, 200) == 1);
    assert(f.current == J716F_ORIENT_PORTRAIT);
    for (int i = 0; i < 6; ++i) {
        assert(j716f_orient_filter_update(&f, 100, -9600, 200) == 0);
        assert(j716f_orient_filter_update(&f, 100,  9600, 200) == 0);
    }
    assert(f.current == J716F_ORIENT_PORTRAIT);
    assert(j716f_orient_filter_update(&f, -9600, 0, 200) == 0);
    assert(j716f_orient_filter_update(&f, -9600, 0, 200) == 0);
    assert(j716f_orient_filter_update(&f, -9600, 0, 200) == 1);
    assert(f.current == J716F_ORIENT_PORTRAIT_UPSIDEDOWN);
}

int main(void) {
    test_qrtr_ctrl_and_registry();
    test_qmi_and_sns_requests();
    test_sns_event_decoding();
    test_orient_filter();
    printf("J716fQrtrCoreTest: PASS\n");
    return 0;
}
