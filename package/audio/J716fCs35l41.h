/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cirrus Logic CS35L41 smart amplifier register-program generator for TB-J716F.
 *
 * TB-J716F carries 4x CS35L41 on QUPv3 Wrap0 SE4 I2C (0x40, 0x41, 0x42, 0x43),
 * sharing Primary MI2S (PRI_MI2S_RX, 2ch 48 kHz 16-bit I2S, SCLK=1.536 MHz)
 * with internal boost (1.0 uH, 15 uF, 3.5 A peak).
 *
 * Direct ASP-to-DAC playback (CS35L41_DAC_PCM1_SRC = ASPRX1 0x08) drives the
 * amplifiers cleanly without needing Cirrus Halo DSP .wmfw firmware.
 * Pure C, zero hardware/IOKit dependencies; host-tested under ASan/UBSan. */
#ifndef J716F_CS35L41_H
#define J716F_CS35L41_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Verified CS35L41 32-bit register offsets (include/sound/cs35l41.h). */
#define CS35L41_REG_DEVID              0x00000000u /* Expect 0x00035A40 */
#define CS35L41_REG_REVID              0x00000004u /* 0xA0 / 0xB0 / 0xB2 */
#define CS35L41_REG_SFT_RESET          0x00000020u
#define CS35L41_REG_TEST_KEY_CTL       0x00000040u
#define CS35L41_REG_PWR_CTRL1          0x00002014u /* bit 0 = GLOBAL_EN */
#define CS35L41_REG_PWR_CTRL2          0x00002018u /* bit 0 = AMP_EN, bits 5:4 = BST_EN */
#define CS35L41_REG_PWR_CTRL3          0x0000201Cu
#define CS35L41_REG_PUP_PATCH_REG      0x00002084u
#define CS35L41_REG_PLL_CLK_CTRL       0x00002C04u
#define CS35L41_REG_GLOBAL_CLK_CTRL    0x00002C0Cu
#define CS35L41_REG_BSTCVRT_VCTRL1     0x00003800u
#define CS35L41_REG_BSTCVRT_PEAK_CUR   0x00003808u
#define CS35L41_REG_BSTCVRT_COEFF      0x00003810u
#define CS35L41_REG_BSTCVRT_SLOPE_LBST 0x00003814u
#define CS35L41_REG_SP_ENABLES         0x00004800u /* bit 16 = ASP_RX1_EN */
#define CS35L41_REG_SP_FORMAT          0x00004808u
#define CS35L41_REG_SP_HIZ_CTRL        0x0000480Cu
#define CS35L41_REG_SP_FRAME_RX_SLOT   0x00004820u
#define CS35L41_REG_SP_RX_WL           0x00004840u
#define CS35L41_REG_DAC_PCM1_SRC       0x00004C00u /* 0x08 = ASPRX1 */
#define CS35L41_REG_AMP_DIG_VOL_CTRL   0x00006000u
#define CS35L41_REG_AMP_GAIN_CTRL      0x00006C04u /* bits 9:5 = AMP_GAIN_PCM (0..20) */
#define CS35L41_REG_IRQ1_STATUS1       0x00010010u /* bit 24 = PUP_DONE, bit 23 = PDN_DONE */
#define CS35L41_REG_IRQ1_MASK1         0x00010020u
#define CS35L41_REG_IRQ1_MASK2         0x00010024u
#define CS35L41_REG_IRQ1_MASK3         0x00010028u
#define CS35L41_REG_IRQ1_MASK4         0x0001002Cu

#define CS35L41_DEVID_EXPECTED         0x00035A40u
#define CS35L41_DEVID_MASK             0x00FFFFF0u
#define CS35L41_IRQ1_PUP_DONE          (1u << 24)
#define CS35L41_IRQ1_PDN_DONE          (1u << 23)

/* Safe bring-up gain: 9 (~14.5 dB, matches stock mixer_paths default before speaker
 * protection DSP is loaded, well below max 20 = 20 dB). */
#define CS35L41_SAFE_PCM_GAIN          9u
#define CS35L41_MAX_PCM_GAIN           17u
#define CS35L41_MAX_STEPS              36u

typedef enum {
    J716F_CS_READ = 0,
    J716F_CS_WRITE = 1,
    J716F_CS_UPDATE = 2,
    J716F_CS_DELAY_MS = 3,
} J716fCsOp;

typedef struct {
    uint8_t op;
    uint32_t reg;
    uint32_t mask;
    uint32_t value;
} J716fCsStep;

/* Encode a 32-bit big-endian register address (4 B) or address+value (8 B) I2C payload. */
void j716f_cs35l41_be32(uint8_t out[4], uint32_t v);
uint32_t j716f_cs35l41_from_be32(const uint8_t in[4]);

/* Build register programs (returns step count <= CS35L41_MAX_STEPS).
 * slot: 0 for left channel (SPK1/SPK3), 1 for right channel (SPK2/SPK4).
 * pcm_gain: 0..CS35L41_MAX_PCM_GAIN (clamped). */
unsigned j716f_cs35l41_init_program(J716fCsStep *out, unsigned slot, unsigned pcm_gain);
unsigned j716f_cs35l41_power_up_program(J716fCsStep *out);
unsigned j716f_cs35l41_power_down_program(J716fCsStep *out);
unsigned j716f_cs35l41_status_program(J716fCsStep *out);

#ifdef __cplusplus
}
#endif

#endif /* J716F_CS35L41_H */
