/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardware and protocol constants for Lenovo Xiaoxin Pad Pro 2021 (TB-J716F, SM8250-AC)
 * SLPI (SSC / DSPS) sensor subsystem.
 *
 * Verified against TB-J716F stock DTB0+DTBO1:
 *   - /reserved-memory/pil_slpi_region@88c00000 (0x88C00000, size 0x1500000 = 21 MiB)
 *   - /soc/qcom,ssc@5c00000 (qcom,pas-id = <0x0c>, qcom,smem-id = <0x1a8>,
 *     qcom,firmware-name = "slpi", vdd_cx = pm8150_l11_level, vdd_mx = pm8150_l4_level)
 *   - /soc/qcom,smp2p-dsps (qcom,smem = <0x1e1 0x1ae>, interrupts = <ipcc 4 2 1>,
 *     mboxes = <ipcc 4 2>, qcom,remote-pid = <3>, entries: master-kernel/slave-kernel/sleepstate)
 *   - /soc/qcom,glink/dsps (qcom,remote-pid = <3>, mboxes/interrupts = <ipcc 4 0>,
 *     channel "IPCRTR" for qcom,slpi_qrtr)
 */
#ifndef J716F_SLPI_BOARD_H
#define J716F_SLPI_BOARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SLPI (SSC / DSPS) PIL / SMEM / SMP2P / IPCC / GLINK ---- */
#define J716F_SLPI_PIL_PHYS             0x88C00000ULL
#define J716F_SLPI_PIL_SIZE             0x01500000ULL /* 21 MiB (inside UEFI PIL Reserved 0x86200000..0x90500000) */
#define J716F_SLPI_PAS_ID               12u           /* 0x0c */
#define J716F_SLPI_REMOTE_PID           3u            /* SMEM / SMP2P / GLINK DSPS pid */

#define J716F_SMEM_ITEM_SLPI_CRASH      424u          /* 0x1a8 */
#define J716F_SMEM_ITEM_SLPI_SMP2P_OUT  430u          /* 0x1ae */
#define J716F_SMEM_ITEM_SLPI_SMP2P_IN   481u          /* 0x1e1 */
#define J716F_SMEM_ITEM_SLPI_GLINK_DESC 478u
#define J716F_SMEM_ITEM_SLPI_GLINK_TX   479u
#define J716F_SMEM_ITEM_SLPI_GLINK_RX   480u
#define J716F_SLPI_GLINK_FIFO_BYTES     0x4000u

/* IPCC client for SLPI/SSC on SM8250 (qcom,ipcc@408000) */
#define QCOM_IPCC_CLIENT_SLPI           4u

/* GLINK QRTR & FastRPC transport channels */
#define J716F_SLPI_QRTR_CHANNEL         "IPCRTR"
#define J716F_SLPI_FASTRPC_CHANNEL      "fastrpcglink-apps-dsp"
#define J716F_SLPI_AOSS_LOAD_STATE      "{class: image, res: load_state, name: slpi, val: on}"

/* SDSP/SLPI FastRPC apps_smmu (0x15000000) SID from stock DTB qcom,msm_fastrpc_compute_cb13 */
#define J716F_SLPI_SMMU_SID             0x0541u
#define J716F_SLPI_SMMU_SID_IDX         1u            /* sid_pos = 32 -> (1ULL << 32) | phys32 */

/* Read-only UFS LUN 0 ext4 partitions for sensor registry/config (from rawprogram0_unsparse.xml) */
#define J716F_LUN0_PERSIST_FALLBACK_LBA    8ULL
#define J716F_LUN0_PERSIST_FALLBACK_BLOCKS 8192ULL    /* 32 MiB */
#define J716F_LUN0_VENDOR_FALLBACK_LBA     1665576ULL
#define J716F_LUN0_VENDOR_FALLBACK_BLOCKS  179379ULL  /* ~700 MiB (super_6 vendor) */

/* Well-known Qualcomm QMI service IDs observed on SM8250 SLPI */
#define J716F_QMI_SVC_SERVREG_LOCATOR   66u           /* 0x0042 */
#define J716F_QMI_SVC_SERVREG_NOTIF     67u           /* 0x0043 */
#define J716F_QMI_SVC_SNS_CLIENT        400u          /* 0x0190 */
#define J716F_QMI_SVC_TFTP_RFS          4096u         /* 0x1000 */

#ifdef __cplusplus
}
#endif

#endif /* J716F_SLPI_BOARD_H */
