/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardware constants for Lenovo Xiaoxin Pad Pro 2021 (TB-J716F, SM8250-AC) ADSP
 * (LPASS) + Primary MI2S + 4x Cirrus Logic CS35L41 audio subsystem.
 *
 * Every address, IRQ, clock register, GPIO tile/mux, and audio routing parameter
 * is verified against:
 *   - TB-J716F stock DTB0+DTBO1 (/reserved-memory, /soc/qcom,lpass@17300000,
 *     /soc/i2c@990000/cs35l41@40..43, /soc/sound, /soc/qcom,msm-dai-mi2s)
 *   - TB-J716F stock vendor mixer_paths_mtp.xml (<path name="speaker"> ->
 *     PRIM_MI2S_RX 2ch + SPK1..SPK4)
 *   - Mainline Linux drivers/clk/qcom/gcc-sm8250.c & drivers/pinctrl/qcom/pinctrl-sm8250.c
 */
#ifndef J716F_AUDIO_BOARD_H
#define J716F_AUDIO_BOARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- ADSP (LPASS) PIL / SMEM / IPCC / AOSS / RPMh ---- */
#define J716F_ADSP_PIL_PHYS            0x8A100000ULL
#define J716F_ADSP_PIL_SIZE            0x01D00000ULL /* 29 MiB (pil_adsp_region@8a100000) */
#define J716F_ADSP_PAS_ID              1u
#define J716F_ADSP_REMOTE_PID          2u            /* SMEM / SMP2P / GLINK LPASS pid */

#define J716F_SMEM_PHYS                0x80900000ULL
#define J716F_SMEM_SIZE                0x00200000ULL /* 2 MiB (smem_region@80900000) */
#define J716F_TCSR_MUTEX_BASE          0x01F40000ULL
#define J716F_TCSR_MUTEX_STRIDE        0x00001000u
#define J716F_TCSR_MUTEX_SMEM_INDEX    3u
#define J716F_TCSR_MUTEX_SMEM_PHYS     (J716F_TCSR_MUTEX_BASE + J716F_TCSR_MUTEX_SMEM_INDEX * J716F_TCSR_MUTEX_STRIDE)

#define J716F_IPCC_PHYS                0x00408000ULL
#define J716F_IPCC_SIZE                0x00001000u
#define J716F_IPCC_GIC_SPI             229u          /* 0xe5 -> INTID 261 */

#define J716F_AOSS_QMP_PHYS            0x0C300000ULL
#define J716F_AOSS_QMP_SIZE            0x00001000u

#define J716F_CMD_DB_PHYS              0x80860000ULL
#define J716F_CMD_DB_SIZE              0x00020000u
#define J716F_RSC_DRV2_PHYS            0x18220000ULL
#define J716F_RSC_DRV2_SIZE            0x00010000u
#define J716F_RSC_TCS_OFFSET           0x0D00u
#define J716F_RSC_GIC_SPI              5u            /* INTID 37 */
/* Active TCS 0 is used by touch/WCN synchronous votes; ADSP owns active TCS 1. */
#define J716F_ADSP_RSC_TCS_INDEX       1u
#define J716F_ADSP_PROXY_CORNER        384u          /* 0x180 = RPMH_REGULATOR_LEVEL_TURBO */

/* SMEM item IDs (stock DTS: qcom,smp2p-adsp, qcom,glink/adsp, qcom,lpass@17300000) */
#define J716F_SMEM_ITEM_ADSP_CRASH     423u          /* 0x1a7 */
#define J716F_SMEM_ITEM_SMP2P_OUT      429u          /* 0x1ad */
#define J716F_SMEM_ITEM_SMP2P_IN       443u          /* 0x1bb */
#define J716F_SMEM_ITEM_GLINK_DESC     478u
#define J716F_SMEM_ITEM_GLINK_TX       479u
#define J716F_SMEM_ITEM_GLINK_RX       480u
#define J716F_ADSP_GLINK_FIFO_BYTES    0x4000u

/* SMP2P slave-kernel bits */
#define J716F_SMP2P_BIT_FATAL          (1u << 0)
#define J716F_SMP2P_BIT_READY          (1u << 1)
#define J716F_SMP2P_BIT_HANDOVER       (1u << 2)
#define J716F_SMP2P_BIT_STOP_ACK       (1u << 3)

/* ---- UFS LUN 4 modem_a/b firmware source ---- */
#define J716F_MODEM_UFS_LUN            4u
#define J716F_MODEM_A_FALLBACK_LBA     3206ULL
#define J716F_MODEM_A_FALLBACK_LAST    104325ULL

/* ---- QUPv3 Wrapper 0 SE4 I2C (4x CS35L41 @ 0x40..0x43) ---- */
#define J716F_AUDIO_QUP_WRAP_PHYS      0x009C0000ULL
#define J716F_AUDIO_QUP_WRAP_SIZE      0x00002000u
#define J716F_AUDIO_I2C_SE_PHYS        0x00990000ULL /* i2c@990000, SE4 */
#define J716F_AUDIO_I2C_SE_SIZE        0x00004000u
#define J716F_AUDIO_QUP0_SMMU_SID      0x05A3u       /* qcom,qupv3_0_geni_se@9c0000 */
#define J716F_AUDIO_ADSP_SMMU_SID      0x1801u       /* q6asmdai / msm-audio-ion on apps_smmu */
#define J716F_AUDIO_ADSP_SMMU_SID_MASK 0x000Fu       /* qcom,smmu-sid-mask = <0xf> -> stream idx 1 */
#define J716F_AUDIO_APPS_SMMU_PHYS     0x15000000ULL
#define J716F_AUDIO_APPS_SMMU_SIZE     0x00100000u

/* SM8250 GCC QUPv3 Wrapper 0 SE4 clocks (drivers/clk/qcom/gcc-sm8250.c) */
#define J716F_GCC_BASE_PHYS            0x00100000ULL
#define J716F_GCC_APCS_VOTE8_OFF       0x52008u
#define J716F_GCC_GPLL0_VOTE_OFF       0x52018u
#define J716F_GCC_GPLL0_MODE_OFF       0x00000u

#define J716F_GCC_VOTE_QUP0_M_AHB      (1u << 6)     /* halt 0x17004 */
#define J716F_GCC_VOTE_QUP0_S_AHB      (1u << 7)     /* halt 0x17008 */
#define J716F_GCC_VOTE_QUP0_CORE       (1u << 8)     /* halt 0x23000 */
#define J716F_GCC_VOTE_QUP0_CORE_2X    (1u << 9)     /* halt 0x23008 */
#define J716F_GCC_VOTE_QUP0_S4         (1u << 14)    /* halt 0x174cc */
#define J716F_GCC_VOTE_QUP0_SE4_ALL    (J716F_GCC_VOTE_QUP0_M_AHB | J716F_GCC_VOTE_QUP0_S_AHB | \
                                        J716F_GCC_VOTE_QUP0_CORE  | J716F_GCC_VOTE_QUP0_CORE_2X | \
                                        J716F_GCC_VOTE_QUP0_S4)

#define J716F_GCC_QUP0_M_AHB_CBCR_OFF  0x17004u
#define J716F_GCC_QUP0_S_AHB_CBCR_OFF  0x17008u
#define J716F_GCC_QUP0_S4_CBCR_OFF     0x174CCu
#define J716F_GCC_QUP0_S4_RCG_OFF      0x174D0u
#define J716F_GCC_QUP0_CORE_CBCR_OFF   0x23000u
#define J716F_GCC_QUP0_CORE2X_CBCR_OFF 0x23008u

/* ---- SM8250 TLMM Tiles & Audio GPIOs ---- */
#define J716F_TLMM_WEST_PHYS           0x0F100000ULL
#define J716F_TLMM_SOUTH_PHYS          0x0F500000ULL
#define J716F_TLMM_NORTH_PHYS          0x0F900000ULL
#define J716F_TLMM_STRIDE              0x00001000u

/* I2C2 / QUP0 SE4 pins (TLMM NORTH, func 1 = qup4) */
#define J716F_GPIO_AUDIO_I2C_SDA       8u
#define J716F_GPIO_AUDIO_I2C_SCL       9u
/* Shared CS35L41 reset pin (TLMM SOUTH, active-high GPIO output) */
#define J716F_GPIO_CS35L41_RESET       131u
/* Primary MI2S pins (TLMM WEST, func 1 = mi2s0_*) */
#define J716F_GPIO_PRI_MI2S_SCK        138u
#define J716F_GPIO_PRI_MI2S_DATA0      139u
#define J716F_GPIO_PRI_MI2S_DATA1      140u
#define J716F_GPIO_PRI_MI2S_WS         141u

/* CS35L41 VA-supply (pm8150_l16 = ldoa16, 3025 mV, shared with BT-VDD-ASD) */
#define J716F_AUDIO_VA_RAIL_NAME       "ldoa16"
#define J716F_AUDIO_VA_RAIL_MV         3025u

/* 4x Cirrus Logic CS35L41 I2C 7-bit addresses on i2c@990000 */
#define J716F_CS35L41_COUNT            4u
#define J716F_CS35L41_ADDR_SPK1        0x40u /* Left  channel (slot 0) */
#define J716F_CS35L41_ADDR_SPK2        0x41u /* Right channel (slot 1) */
#define J716F_CS35L41_ADDR_SPK3        0x42u /* Left  channel (slot 0) */
#define J716F_CS35L41_ADDR_SPK4        0x43u /* Right channel (slot 1) */

/* Board boost components from stock DTS (identical across all 4 amps) */
#define J716F_CS35L41_BOOST_IND_NH     1000u
#define J716F_CS35L41_BOOST_CAP_UF     15u
#define J716F_CS35L41_BOOST_IPK_MA     3500u

/* Audio format constants: 48 kHz, 16-bit signed LE stereo over PRI_MI2S_RX */
#define J716F_AUDIO_SAMPLE_RATE        48000u
#define J716F_AUDIO_CHANNELS           2u
#define J716F_AUDIO_BITS               16u
#define J716F_AUDIO_BCLK_HZ            (J716F_AUDIO_SAMPLE_RATE * J716F_AUDIO_CHANNELS * J716F_AUDIO_BITS) /* 1,536,000 Hz */

/* ---- Stage D4: SM8250 Bolero VA/TX Macro + LPI TLMM + PM8150B DMIC Switches ----
 * Verified against TB-J716F stock DTB (lpi_pinctrl@33c0000, va-macro@3370000,
 * tx-macro@3220000, sound/qcom,msm-dmic-{sel,en}-gpio) and stock mixer_paths_mtp.xml:
 *   - Built-in mics are direct Digital MEMS Microphones (DMIC0 / DMIC2), no WCD938x.
 *   - speaker-mic  (dmic1): DMIC_EN=LOW, DMIC_SEL=HIGH, TX_AIF1_CAP DEC2 <- DMIC0 (LPI GPIO 6/7)
 *   - handset-mic  (dmic2): DMIC_EN=LOW, DMIC_SEL=HIGH, TX_AIF1_CAP DEC2 <- DMIC2 (LPI GPIO 8/9)
 *   - LPASS MMIO MUST ONLY be accessed after Q6AFE REMOTE_LPASS_CORE_HW_VOTE (MACRO + DCODEC). */
#define J716F_LPASS_TX_MACRO_PHYS      0x03220000ULL
#define J716F_LPASS_TX_MACRO_SIZE      0x00001000u
#define J716F_LPASS_VA_MACRO_PHYS      0x03370000ULL
#define J716F_LPASS_VA_MACRO_SIZE      0x00001000u
#define J716F_LPASS_LPI_TLMM_PHYS      0x033C0000ULL
#define J716F_LPASS_LPI_TLMM_SIZE      0x0000E000u /* 14 LPI GPIOs x 0x1000 */
#define J716F_LPASS_LPI_STRIDE         0x00001000u

#define J716F_LPI_GPIO_DMIC01_CLK      6u
#define J716F_LPI_GPIO_DMIC01_DATA     7u
#define J716F_LPI_GPIO_DMIC23_CLK      8u
#define J716F_LPI_GPIO_DMIC23_DATA     9u

#define J716F_BOLERO_MCLK_HZ           19200000u /* 2x 9.6 MHz core MCLK */
#define J716F_BOLERO_DECIMATOR         2u        /* TX_DEC2 (stock mixer_paths_mtp.xml) */
#define J716F_BOLERO_DMIC_DIV_2P4M     2u        /* 9.6 MHz / 4 = 2.4 MHz (stock tx-dmic-sample-rate) */

/* PM8150B SPMI GPIOs (USID 2, pinctrl@c000): GPIO 1 = DMIC_SEL (0x2C0), GPIO 12 = DMIC_EN (0x2CB) */
#define J716F_AUDIO_SPMI_CORE_PHYS     0x0C440000ULL
#define J716F_AUDIO_SPMI_CHNLS_PHYS    0x0C600000ULL
#define J716F_AUDIO_SPMI_OBSRVR_PHYS   0x0E600000ULL
#define J716F_AUDIO_SPMI_CNFG_PHYS     0x0C40A000ULL
#define J716F_PM8150B_DMIC_SEL_PPID    0x2C0u /* PM8150B GPIO 1 (active-high select) */
#define J716F_PM8150B_DMIC_EN_PPID     0x2CBu /* PM8150B GPIO 12 (active-low enable) */

/* Audio APR service channel over GLINK */
#define J716F_ADSP_APR_CHANNEL         "apr_audio_svc"

#ifdef __cplusplus
}
#endif

#endif /* J716F_AUDIO_BOARD_H */
