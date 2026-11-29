/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "J716fCs35l41.h"

typedef struct {
    J716fCsStep *p;
    unsigned n;
} CsProg;

static void add_r(CsProg *g, uint32_t reg) {
    if (g->n < CS35L41_MAX_STEPS) {
        g->p[g->n++] = (J716fCsStep){J716F_CS_READ, reg, 0u, 0u};
    }
}

static void add_w(CsProg *g, uint32_t reg, uint32_t val) {
    if (g->n < CS35L41_MAX_STEPS) {
        g->p[g->n++] = (J716fCsStep){J716F_CS_WRITE, reg, 0u, val};
    }
}

static void add_u(CsProg *g, uint32_t reg, uint32_t mask, uint32_t val) {
    if (g->n < CS35L41_MAX_STEPS) {
        g->p[g->n++] = (J716fCsStep){J716F_CS_UPDATE, reg, mask, val & mask};
    }
}

static void add_d(CsProg *g, uint32_t ms) {
    if (g->n < CS35L41_MAX_STEPS) {
        g->p[g->n++] = (J716fCsStep){J716F_CS_DELAY_MS, 0u, 0u, ms};
    }
}

void j716f_cs35l41_be32(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)(v >> 24);
    out[1] = (uint8_t)(v >> 16);
    out[2] = (uint8_t)(v >> 8);
    out[3] = (uint8_t)(v & 0xFFu);
}

uint32_t j716f_cs35l41_from_be32(const uint8_t in[4]) {
    return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) |
           ((uint32_t)in[2] << 8)  | (uint32_t)in[3];
}

unsigned j716f_cs35l41_init_program(J716fCsStep *out, unsigned slot, unsigned pcm_gain) {
    CsProg g = {out, 0u};
    if (pcm_gain > CS35L41_MAX_PCM_GAIN) pcm_gain = CS35L41_MAX_PCM_GAIN;
    slot &= 0x3Fu;

    /* Probe device & revision IDs first. */
    add_r(&g, CS35L41_REG_DEVID);
    add_r(&g, CS35L41_REG_REVID);

    /* Mask all IRQ1 lines (host polls IRQ1_STATUS1). */
    add_w(&g, CS35L41_REG_IRQ1_MASK1, 0xFFFFFFFFu);
    add_w(&g, CS35L41_REG_IRQ1_MASK2, 0xFFFFFFFFu);
    add_w(&g, CS35L41_REG_IRQ1_MASK3, 0xFFFFFFFFu);
    add_w(&g, CS35L41_REG_IRQ1_MASK4, 0xFFFFFFFFu);

    /* Internal boost config for TB-J716F stock DTS:
     *   ind = 1000 nH -> lbst_val = 0, slope = 0x75
     *   cap = 15 uF   -> cbst_range = 0, K1 = 0x24, K2 = 0x24
     *   ipk = 3500 mA -> ((3500 - 1600) / 50) + 0x10 = 0x36 */
    add_u(&g, CS35L41_REG_BSTCVRT_COEFF, 0x0000FFFFu, (0x24u << 8) | 0x24u);
    add_u(&g, CS35L41_REG_BSTCVRT_SLOPE_LBST, 0x0000FF03u, (0x75u << 8) | 0x00u);
    add_u(&g, CS35L41_REG_BSTCVRT_PEAK_CUR, 0x0000007Fu, 0x36u);
    add_u(&g, CS35L41_REG_PWR_CTRL2, 0x00000030u, 0x2u << 4); /* BST_EN = default active */

    /* SDOUT HiZ on unused slots (stock DTS cirrus,asp-sdout-hiz = 3). */
    add_u(&g, CS35L41_REG_SP_HIZ_CTRL, 0x00000003u, 0x03u);

    /* Serial port: I2S (fmt = 2 << 8), slave BCLK/LRCLK (0), 16-bit RX width & word length. */
    add_u(&g, CS35L41_REG_SP_FORMAT, 0xFF000755u, (16u << 24) | (2u << 8));
    add_u(&g, CS35L41_REG_SP_RX_WL, 0x0000003Fu, 16u);
    add_u(&g, CS35L41_REG_GLOBAL_CLK_CTRL, 0x0000001Fu, 0x03u); /* 48 kHz */

    /* PLL locked to 1.536 MHz SCLK (clk_sel=0, refclk code=0x1B per cs35l41_pll_sysclk[]). */
    add_u(&g, CS35L41_REG_PLL_CLK_CTRL, 0x00000800u, 0x0800u);        /* OPENLOOP = 1 */
    add_u(&g, CS35L41_REG_PLL_CLK_CTRL, 0x000007E0u, 0x1Bu << 5);     /* REFCLK_FREQ = 1.536 MHz */
    add_u(&g, CS35L41_REG_PLL_CLK_CTRL, 0x00000010u, 0x0000u);        /* PLL_CLK_EN = 0 */
    add_u(&g, CS35L41_REG_PLL_CLK_CTRL, 0x00000007u, 0x0000u);        /* PLL_CLK_SEL = SCLK */
    add_u(&g, CS35L41_REG_PLL_CLK_CTRL, 0x00000800u, 0x0000u);        /* OPENLOOP = 0 */
    add_u(&g, CS35L41_REG_PLL_CLK_CTRL, 0x00000010u, 0x0010u);        /* PLL_CLK_EN = 1 */

    /* Route ASP RX1 directly to DAC PCM1 (bypassing Halo DSP); assign channel slot & safe gain. */
    add_u(&g, CS35L41_REG_DAC_PCM1_SRC, 0x0000007Fu, 0x08u);          /* ASPRX1 */
    add_u(&g, CS35L41_REG_SP_FRAME_RX_SLOT, 0x0000003Fu, slot);
    add_u(&g, CS35L41_REG_AMP_GAIN_CTRL, 0x000003E0u, pcm_gain << 5);
    /* Digital volume 0 dB (bits 13:3 = 0x000), soft-ramp 4 ms (bits 2:0 = 4). */
    add_u(&g, CS35L41_REG_AMP_DIG_VOL_CTRL, 0x00003FFFu, 0x0004u);

    return g.n;
}

unsigned j716f_cs35l41_power_up_program(J716fCsStep *out) {
    CsProg g = {out, 0u};
    /* Enable ASP RX1 */
    add_u(&g, CS35L41_REG_SP_ENABLES, 1u << 16, 1u << 16);
    /* Mainline cs35l41_pup_patch */
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x00000055u);
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x000000AAu);
    add_w(&g, CS35L41_REG_PUP_PATCH_REG, 0x002F1AA0u);
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x000000CCu);
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x00000033u);
    /* Enable amp block + global enable (INT_BOOST mode) */
    add_u(&g, CS35L41_REG_PWR_CTRL2, 0x00000001u, 0x00000001u); /* AMP_EN = 1 */
    add_u(&g, CS35L41_REG_PWR_CTRL1, 0x00000001u, 0x00000001u); /* GLOBAL_EN = 1 */
    add_d(&g, 5u);
    add_r(&g, CS35L41_REG_IRQ1_STATUS1);
    add_w(&g, CS35L41_REG_IRQ1_STATUS1, CS35L41_IRQ1_PUP_DONE);
    return g.n;
}

unsigned j716f_cs35l41_power_down_program(J716fCsStep *out) {
    CsProg g = {out, 0u};
    /* Global disable & amp off */
    add_u(&g, CS35L41_REG_PWR_CTRL1, 0x00000001u, 0x00000000u); /* GLOBAL_EN = 0 */
    add_d(&g, 5u);
    add_w(&g, CS35L41_REG_IRQ1_STATUS1, CS35L41_IRQ1_PDN_DONE);
    add_u(&g, CS35L41_REG_PWR_CTRL2, 0x00000001u, 0x00000000u); /* AMP_EN = 0 */
    /* Mainline cs35l41_pdn_patch */
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x00000055u);
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x000000AAu);
    add_w(&g, CS35L41_REG_PUP_PATCH_REG, 0x002F1AA3u);
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x000000CCu);
    add_w(&g, CS35L41_REG_TEST_KEY_CTL, 0x00000033u);
    add_u(&g, CS35L41_REG_SP_ENABLES, 1u << 16, 0u);
    return g.n;
}

unsigned j716f_cs35l41_status_program(J716fCsStep *out) {
    CsProg g = {out, 0u};
    add_r(&g, CS35L41_REG_DEVID);
    add_r(&g, CS35L41_REG_REVID);
    add_r(&g, CS35L41_REG_IRQ1_STATUS1);
    add_r(&g, CS35L41_REG_PWR_CTRL1);
    return g.n;
}
