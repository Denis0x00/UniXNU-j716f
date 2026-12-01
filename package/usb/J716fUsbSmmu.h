// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C11 SM8250 APPS SMMU Stage-1 WB-IS 1 GiB-block identity-map planner & programmer
// for Lenovo TB-J716F native USB0 (DWC3 @ 0x0A600000, SID 0x0000).
//
// Why Stage-1 WB-IS identity mapping is required for AppleUSBXDCI / AppleUSBXHCI:
//   Apple's USB controller drivers assume a hardware-coherent DMA fabric and perform
//   NO explicit ARM64 cache clean/invalidate on TRBs, event rings, or transfer buffers.
//   On SM8250, the shared bypass bank (top bank, SCTLR=0) leaves USB0 transactions
//   non-coherent; a dedicated AArch64 Stage-1 context bank with 1 GiB identity blocks
//   (PA 2 GiB..64 GiB, Normal Write-Back Read/Write-Allocate Inner-Shareable, MAIR0=0xFF,
//   T0SZ=28) makes USB0 DMA hardware-coherent with the Kryo 585 caches.
//
// Safety invariants:
//   - Unconditionally protects UFS SMR slots 2, 3 and Display SMR slot 4.
//   - Never touches any SMR matching UFS, SDC1, QUP/Touch, Display, or PCIe0/WCN SIDs.
//   - Reuses an existing exact (mask=0) non-protected SMR for SID 0x0000 if UEFI left one,
//     updating its S2CR cleanly instead of failing or duplicating SMRs.
//   - Reserves the top context bank (banks - 1) as the shared bypass bank.
#ifndef J716F_USB_SMMU_H
#define J716F_USB_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define J716F_USB_SMMU_BASE        0x15000000ULL
#define J716F_USB_SMMU_SIZE        0x000D0000u
#define J716F_USB_SMMU_SID_USB0    0x0000u

/* SMMU global register offsets */
#define J716F_USB_SMMU_IDR0        0x0020u
#define J716F_USB_SMMU_IDR1        0x0024u
#define J716F_USB_SMMU_IDR2        0x0028u
#define J716F_USB_SMMU_SGFSR       0x0048u
#define J716F_USB_SMMU_SMR(i)      (0x0800u + 4u * (i))
#define J716F_USB_SMMU_S2CR(i)     (0x0C00u + 4u * (i))
#define J716F_USB_SMMU_CBAR(b)     (0x1000u + 4u * (b))
#define J716F_USB_SMMU_CBA2R(b)    (0x1800u + 4u * (b))

/* Context bank register offsets */
#define J716F_USB_CB_SCTLR         0x0000u
#define J716F_USB_CB_TCR2          0x0010u
#define J716F_USB_CB_TTBR0_LO      0x0020u
#define J716F_USB_CB_TTBR0_HI      0x0024u
#define J716F_USB_CB_TTBR1_LO      0x0028u
#define J716F_USB_CB_TTBR1_HI      0x002Cu
#define J716F_USB_CB_TCR           0x0030u
#define J716F_USB_CB_MAIR0         0x0038u
#define J716F_USB_CB_MAIR1         0x003Cu
#define J716F_USB_CB_FSR           0x0058u
#define J716F_USB_CB_TLBIASID      0x0610u
#define J716F_USB_CB_TLBSYNC       0x07F0u
#define J716F_USB_CB_TLBSTATUS     0x07F4u

/* ARMv8 Stage-1 L1 1 GiB block descriptor bits:
 *   Valid block (bit 0 = 1, bit 1 = 0), AttrIndx=0 (MAIR0[7:0]=0xFF Normal WB-RWA),
 *   AP[1]=1 (EL0/EL1 RW, bit 6), SH=3 (Inner Shareable, bits 9:8), AF=1 (bit 10). */
#define J716F_USB_L1_BLOCK_ATTRS   ((1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL)
#define J716F_USB_L1_FIRST_GIB     2u
#define J716F_USB_L1_END_GIB       64u

struct j716f_usb_smmu_io {
    void *ctx;
    uint32_t (*rd)(void *ctx, unsigned offset);
    void (*wr)(void *ctx, unsigned offset, uint32_t value); /* must issue barrier */
    void (*delay_us)(void *ctx, unsigned us);
};

struct j716f_usb_smmu_plan {
    unsigned slot;
    unsigned bank;
    unsigned pages;
    unsigned groups;
    unsigned banks;
    bool reuse_smr;
    const char *error;
};

static inline bool j716f_usb_smmu_is_protected_sid(uint16_t sid) {
    static const uint16_t kProtected[] = {
        0x0060u, 0x00E0u, 0x04E0u, /* UFS0 */
        0x00C0u, 0x04A0u,          /* SDC1 */
        0x0043u, 0x0056u, 0x0076u, 0x05A3u, 0x05B6u, /* QUP / Touch */
        0x0800u, 0x0820u, 0x0821u, 0x0822u, 0x0C20u, 0x0C21u, 0x0C22u, /* MDP / Display */
    };
    if (sid >= 0x1C00u && sid <= 0x1C1Fu) return true; /* PCIe0 / QCA6390 WCN */
    for (unsigned i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); ++i) {
        if (sid == kProtected[i]) return true;
    }
    return false;
}

static inline bool j716f_usb_smmu_smr_hits_protected(uint32_t smr) {
    const uint32_t mask = (smr >> 16) & 0x7FFFu;
    static const uint16_t kProtected[] = {
        0x0060u, 0x00E0u, 0x04E0u,
        0x00C0u, 0x04A0u,
        0x0043u, 0x0056u, 0x0076u, 0x05A3u, 0x05B6u,
        0x0800u, 0x0820u, 0x0821u, 0x0822u, 0x0C20u, 0x0C21u, 0x0C22u,
        0x1C00u, 0x1C01u, 0x1C08u, 0x1C10u,
    };
    for (unsigned i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); ++i) {
        if (((smr ^ kProtected[i]) & 0x7FFFu & ~mask) == 0u) return true;
    }
    return false;
}

static inline void j716f_usb_smmu_fill_l1_table(uint64_t table[512]) {
    memset(table, 0, 512u * sizeof(uint64_t));
    for (uint64_t gib = J716F_USB_L1_FIRST_GIB; gib < J716F_USB_L1_END_GIB; ++gib) {
        table[gib] = (gib << 30) | J716F_USB_L1_BLOCK_ATTRS;
    }
}

static inline struct j716f_usb_smmu_plan j716f_usb_smmu_plan_identity(
    const struct j716f_usb_smmu_io *io, uint16_t sid) {
    struct j716f_usb_smmu_plan plan = {0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u, 0u, false, NULL};
    if (!io || !io->rd || !io->wr) {
        plan.error = "null smmu io";
        return plan;
    }
    if (j716f_usb_smmu_is_protected_sid(sid)) {
        plan.error = "refusing protected stream id";
        return plan;
    }

    const uint32_t idr0 = io->rd(io->ctx, J716F_USB_SMMU_IDR0);
    const uint32_t idr1 = io->rd(io->ctx, J716F_USB_SMMU_IDR1);
    unsigned groups = idr0 & 0xFFu;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 0xFFu;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !groups || banks < 2u || banks > 128u || pages > 128u ||
        (pages + banks) * 4096u > J716F_USB_SMMU_SIZE) {
        plan.error = "unsupported smmu geometry";
        return plan;
    }
    plan.groups = groups;
    plan.banks  = banks;
    plan.pages  = pages;

    uint64_t used_banks[2] = {0u, 0u};
    unsigned free_slot = 0xFFFFFFFFu;
    unsigned reuse_slot = 0xFFFFFFFFu;
    unsigned match_count = 0u;

    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = io->rd(io->ctx, J716F_USB_SMMU_SMR(i));
        if (!(smr & 0x80000000u)) {
            if (free_slot == 0xFFFFFFFFu && i != 2u && i != 3u && i != 4u) {
                free_slot = i;
            }
            continue;
        }
        const uint32_t s2cr = io->rd(io->ctx, J716F_USB_SMMU_S2CR(i));
        if (((s2cr >> 16) & 3u) == 0u) {
            const unsigned cb = s2cr & 0x7Fu;
            used_banks[cb / 64u] |= 1ULL << (cb % 64u);
        }
        const uint32_t mask = (smr >> 16) & 0x7FFFu;
        if (((smr ^ sid) & 0x7FFFu & ~mask) == 0u) {
            ++match_count;
            if (i == 2u || i == 3u || i == 4u || j716f_usb_smmu_smr_hits_protected(smr)) {
                plan.error = "stream conflicts with protected smr";
                return plan;
            }
            if (mask != 0u) {
                plan.error = "stream covered by masked smr";
                return plan;
            }
            reuse_slot = i;
        }
    }

    if (match_count > 1u) {
        plan.error = "duplicate smr for stream";
        return plan;
    }
    if (reuse_slot != 0xFFFFFFFFu) {
        plan.slot = reuse_slot;
        plan.reuse_smr = true;
    } else if (free_slot != 0xFFFFFFFFu) {
        plan.slot = free_slot;
        plan.reuse_smr = false;
    } else {
        plan.error = "no free smr slot";
        return plan;
    }

    /* Reserve banks - 1 for shared bypass; pick highest unused & disabled context bank. */
    unsigned chosen_bank = 0xFFFFFFFFu;
    for (unsigned b = banks - 1u; b-- > 0u;) {
        if ((used_banks[b / 64u] >> (b % 64u)) & 1ULL) continue;
        const uint32_t sctlr = io->rd(io->ctx, (pages + b) * 4096u + J716F_USB_CB_SCTLR);
        if (sctlr & 1u) continue;
        chosen_bank = b;
        break;
    }
    if (chosen_bank == 0xFFFFFFFFu) {
        plan.error = "no free context bank";
        return plan;
    }
    plan.bank = chosen_bank;
    return plan;
}

static inline const char *j716f_usb_smmu_configure_identity(
    const struct j716f_usb_smmu_io *io,
    const struct j716f_usb_smmu_plan *plan,
    uint16_t sid,
    uint64_t l1_table_pa) {
    if (!io || !io->rd || !io->wr || !plan) return "null arg";
    if (plan->error) return plan->error;
    if ((l1_table_pa & 0xFFFULL) != 0ULL || l1_table_pa == 0ULL) return "unaligned table pa";
    if (plan->slot == 2u || plan->slot == 3u || plan->slot == 4u) return "protected slot";
    if (plan->bank >= plan->banks - 1u) return "invalid bank";

    const unsigned cb = (plan->pages + plan->bank) * 4096u;
    io->wr(io->ctx, J716F_USB_SMMU_CBA2R(plan->bank), 1u);
    io->wr(io->ctx, J716F_USB_SMMU_CBAR(plan->bank), (1u << 16) | (0xFu << 12) | (3u << 8));
    io->wr(io->ctx, cb + J716F_USB_CB_TCR2, 2u | (7u << 15));
    io->wr(io->ctx, cb + J716F_USB_CB_TCR, 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    io->wr(io->ctx, cb + J716F_USB_CB_TTBR0_LO, (uint32_t)l1_table_pa);
    io->wr(io->ctx, cb + J716F_USB_CB_TTBR0_HI, (uint32_t)(l1_table_pa >> 32));
    io->wr(io->ctx, cb + J716F_USB_CB_TTBR1_LO, 0u);
    io->wr(io->ctx, cb + J716F_USB_CB_TTBR1_HI, 0u);
    io->wr(io->ctx, cb + J716F_USB_CB_MAIR0, 0xFFu);
    io->wr(io->ctx, cb + J716F_USB_CB_MAIR1, 0u);

    io->wr(io->ctx, cb + J716F_USB_CB_TLBIASID, 0u);
    io->wr(io->ctx, cb + J716F_USB_CB_TLBSYNC, 0u);
    for (unsigned i = 0; i < 1000u; ++i) {
        if ((io->rd(io->ctx, cb + J716F_USB_CB_TLBSTATUS) & 1u) == 0u) break;
        if (io->delay_us) io->delay_us(io->ctx, 10u);
    }

    const uint32_t fsr = io->rd(io->ctx, cb + J716F_USB_CB_FSR);
    io->wr(io->ctx, cb + J716F_USB_CB_FSR, fsr);
    /* M | TRE | AFE | CFRE | ASIDPNE */
    io->wr(io->ctx, cb + J716F_USB_CB_SCTLR,
           (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12));

    /* Point S2CR to the new WB-IS identity bank BEFORE enabling/confirming SMR. */
    io->wr(io->ctx, J716F_USB_SMMU_S2CR(plan->slot), plan->bank);
    io->wr(io->ctx, J716F_USB_SMMU_SMR(plan->slot), 0x80000000u | (uint32_t)(sid & 0x7FFFu));

    const uint32_t rb_sctlr = io->rd(io->ctx, cb + J716F_USB_CB_SCTLR);
    const uint32_t rb_s2cr  = io->rd(io->ctx, J716F_USB_SMMU_S2CR(plan->slot));
    const uint32_t rb_smr   = io->rd(io->ctx, J716F_USB_SMMU_SMR(plan->slot));
    if ((rb_sctlr & 1u) == 0u || (rb_s2cr & 0xFFu) != plan->bank ||
        rb_smr != (0x80000000u | (uint32_t)(sid & 0x7FFFu))) {
        return "smmu identity readback mismatch";
    }
    return NULL;
}

#ifdef __cplusplus
}
#endif

#endif /* J716F_USB_SMMU_H */
