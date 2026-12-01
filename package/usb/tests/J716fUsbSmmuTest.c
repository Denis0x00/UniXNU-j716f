/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan/UBSan unit tests for SM8250 USB0 Stage-1 WB-IS SMMU identity planner. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../J716fUsbSmmu.h"

struct FakeSmmu {
    uint32_t *regs;
    size_t nwords;
    bool force_bad_s2cr_readback;
    unsigned delays;
};

static uint32_t fake_rd(void *ctx, unsigned off) {
    struct FakeSmmu *f = (struct FakeSmmu *)ctx;
    assert((off & 3u) == 0u);
    assert(off / 4u < f->nwords);
    if (f->force_bad_s2cr_readback && off >= 0x0C00u && off < 0x0E00u) {
        return 0x00030000u; /* simulate FAULT readback */
    }
    return f->regs[off / 4u];
}

static void fake_wr(void *ctx, unsigned off, uint32_t val) {
    struct FakeSmmu *f = (struct FakeSmmu *)ctx;
    assert((off & 3u) == 0u);
    assert(off / 4u < f->nwords);
    f->regs[off / 4u] = val;
}

static void fake_delay(void *ctx, unsigned us) {
    struct FakeSmmu *f = (struct FakeSmmu *)ctx;
    (void)us;
    f->delays++;
}

static void init_sm8250_smmu(struct FakeSmmu *f) {
    memset(f->regs, 0, f->nwords * sizeof(uint32_t));
    f->force_bad_s2cr_readback = false;
    f->delays = 0;
    /* SM8250 APPS SMMU geometry: 128 SMRs, 74 CBs, 128 global pages (pages = 1<<(6+1) = 128) */
    f->regs[J716F_USB_SMMU_IDR0 / 4u] = (1u << 30) | 128u;
    f->regs[J716F_USB_SMMU_IDR1 / 4u] = (6u << 28) | 74u;
    /* Pre-populate UFS on slots 2, 3 (bank 73 bypass) and Display on slot 4 (bank 4 active) */
    f->regs[J716F_USB_SMMU_SMR(2) / 4u]  = 0x80000000u | 0x0060u;
    f->regs[J716F_USB_SMMU_S2CR(2) / 4u] = 73u;
    f->regs[J716F_USB_SMMU_SMR(3) / 4u]  = 0x80000000u | 0x00E0u;
    f->regs[J716F_USB_SMMU_S2CR(3) / 4u] = 73u;
    f->regs[J716F_USB_SMMU_SMR(4) / 4u]  = 0x80000000u | (0x0402u << 16) | 0x0820u;
    f->regs[J716F_USB_SMMU_S2CR(4) / 4u] = 4u;
    f->regs[((128u + 4u) * 4096u + J716F_USB_CB_SCTLR) / 4u] = 1u;
}

static void test_l1_table_layout(void) {
    uint64_t tbl[512];
    j716f_usb_smmu_fill_l1_table(tbl);
    assert(tbl[0] == 0ULL);
    assert(tbl[1] == 0ULL);
    for (uint64_t i = 2; i < 64; ++i) {
        assert(tbl[i] == ((i << 30) | J716F_USB_L1_BLOCK_ATTRS));
        assert((tbl[i] & 3ULL) == 1ULL); /* L1 block */
        assert(((tbl[i] >> 8) & 3ULL) == 3ULL); /* Inner Shareable */
        assert(((tbl[i] >> 10) & 1ULL) == 1ULL); /* AF */
    }
    for (uint64_t i = 64; i < 512; ++i) {
        assert(tbl[i] == 0ULL);
    }
}

static void test_fresh_slot_and_protected_slots(void) {
    struct FakeSmmu f = { (uint32_t *)calloc(J716F_USB_SMMU_SIZE / 4u, 4u), J716F_USB_SMMU_SIZE / 4u, false, 0 };
    assert(f.regs != NULL);
    init_sm8250_smmu(&f);
    /* Mark slots 0 and 1 busy with unrelated SIDs so planner must skip protected 2,3,4 and pick slot 5 */
    f.regs[J716F_USB_SMMU_SMR(0) / 4u] = 0x80000000u | 0x0111u;
    f.regs[J716F_USB_SMMU_S2CR(0) / 4u] = 73u;
    f.regs[J716F_USB_SMMU_SMR(1) / 4u] = 0x80000000u | 0x0112u;
    f.regs[J716F_USB_SMMU_S2CR(1) / 4u] = 72u; /* bank 72 occupied -> must pick bank 71 */

    struct j716f_usb_smmu_io io = { &f, fake_rd, fake_wr, fake_delay };
    struct j716f_usb_smmu_plan p = j716f_usb_smmu_plan_identity(&io, J716F_USB_SMMU_SID_USB0);
    assert(p.error == NULL);
    assert(p.slot == 5u);
    assert(p.bank == 71u);
    assert(p.reuse_smr == false);

    const char *err = j716f_usb_smmu_configure_identity(&io, &p, J716F_USB_SMMU_SID_USB0, 0x12345000ULL);
    assert(err == NULL);
    assert(f.regs[J716F_USB_SMMU_SMR(5) / 4u] == 0x80000000u);
    assert(f.regs[J716F_USB_SMMU_S2CR(5) / 4u] == 71u);
    assert(f.regs[((128u + 71u) * 4096u + J716F_USB_CB_MAIR0) / 4u] == 0xFFu);
    assert(f.regs[((128u + 71u) * 4096u + J716F_USB_CB_TTBR0_LO) / 4u] == 0x12345000u);
    assert((f.regs[((128u + 71u) * 4096u + J716F_USB_CB_SCTLR) / 4u] & 1u) == 1u);
    /* Verify UFS and Display SMRs untouched */
    assert(f.regs[J716F_USB_SMMU_SMR(2) / 4u] == (0x80000000u | 0x0060u));
    assert(f.regs[J716F_USB_SMMU_SMR(3) / 4u] == (0x80000000u | 0x00E0u));
    assert(f.regs[J716F_USB_SMMU_SMR(4) / 4u] == (0x80000000u | (0x0402u << 16) | 0x0820u));
    free(f.regs);
}

static void test_reuse_uefi_usb0_smr(void) {
    struct FakeSmmu f = { (uint32_t *)calloc(J716F_USB_SMMU_SIZE / 4u, 4u), J716F_USB_SMMU_SIZE / 4u, false, 0 };
    assert(f.regs != NULL);
    init_sm8250_smmu(&f);
    /* UEFI HALIOMMUDxe left USB0 SID 0x0000 mapped on slot 9 -> bypass bank 73 */
    f.regs[J716F_USB_SMMU_SMR(9) / 4u]  = 0x80000000u | 0x0000u;
    f.regs[J716F_USB_SMMU_S2CR(9) / 4u] = 73u;

    struct j716f_usb_smmu_io io = { &f, fake_rd, fake_wr, fake_delay };
    struct j716f_usb_smmu_plan p = j716f_usb_smmu_plan_identity(&io, J716F_USB_SMMU_SID_USB0);
    assert(p.error == NULL);
    assert(p.slot == 9u);
    assert(p.bank == 72u);
    assert(p.reuse_smr == true);

    const char *err = j716f_usb_smmu_configure_identity(&io, &p, J716F_USB_SMMU_SID_USB0, 0x180000000ULL);
    assert(err == NULL);
    assert(f.regs[J716F_USB_SMMU_S2CR(9) / 4u] == 72u);
    assert(f.regs[((128u + 72u) * 4096u + J716F_USB_CB_TTBR0_LO) / 4u] == 0x80000000u);
    assert(f.regs[((128u + 72u) * 4096u + J716F_USB_CB_TTBR0_HI) / 4u] == 1u);
    free(f.regs);
}

static void test_reject_masked_and_protected(void) {
    struct FakeSmmu f = { (uint32_t *)calloc(J716F_USB_SMMU_SIZE / 4u, 4u), J716F_USB_SMMU_SIZE / 4u, false, 0 };
    assert(f.regs != NULL);
    init_sm8250_smmu(&f);
    struct j716f_usb_smmu_io io = { &f, fake_rd, fake_wr, fake_delay };

    /* Refuse protected SIDs */
    assert(j716f_usb_smmu_plan_identity(&io, 0x0060u).error != NULL);
    assert(j716f_usb_smmu_plan_identity(&io, 0x0820u).error != NULL);
    assert(j716f_usb_smmu_plan_identity(&io, 0x1C00u).error != NULL);

    /* Refuse masked SMR covering SID 0x0000 */
    f.regs[J716F_USB_SMMU_SMR(10) / 4u] = 0x80000000u | (0x000Fu << 16) | 0x0000u;
    assert(j716f_usb_smmu_plan_identity(&io, J716F_USB_SMMU_SID_USB0).error != NULL);

    /* Readback mismatch detection */
    f.regs[J716F_USB_SMMU_SMR(10) / 4u] = 0u;
    struct j716f_usb_smmu_plan p = j716f_usb_smmu_plan_identity(&io, J716F_USB_SMMU_SID_USB0);
    assert(p.error == NULL);
    f.force_bad_s2cr_readback = true;
    assert(j716f_usb_smmu_configure_identity(&io, &p, J716F_USB_SMMU_SID_USB0, 0x100000000ULL) != NULL);
    free(f.regs);
}

int main(void) {
    test_l1_table_layout();
    test_fresh_slot_and_protected_slots();
    test_reuse_uefi_usb0_smr();
    test_reject_masked_and_protected();
    puts("J716fUsbSmmuTest: PASS");
    return 0;
}
