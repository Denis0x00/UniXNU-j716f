// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native AppleUSBXDCI device-mode controller driver for Lenovo TB-J716F (SM8250 "kona")
// on iPadOS 17.7.11 (21H461).
//
// Architecture:
//   - Brings up SM8250 USB0 (DWC3 @ 0x0A600000), RPMh rails, GCC GDSC/clocks/resets,
//     non-secure EUD attach, 7nm Synopsys Femto v2 HS PHY (0x088E3000), QSCRATCH
//     glitch-free UTMI clock mux + VBUS override, and an isolated APPS SMMU Stage-1
//     WB-IS 1 GiB identity-mapped context bank for SID 0x0000 so AppleUSBXDCI DMA is
//     hardware-coherent with Kryo 585 caches.
//   - Subclasses 21H461 AppleUSBXDCI via generated OriginalUsbXdciABI.h (exact 267-slot
//     vtable and 0x2440 instance layout verified against 21H461 kernelcache).
//   - Routes GIC SPI 133 (INTID 165) to AppleUSBXDCI through J716fDwc3Nub.
//   - Drives 21H461 IOUSBDeviceController cable connect/disconnect (slots 204/205) and
//     publishes IOResources/AppleUSBCableType="USBHost" for lockdownd / usbmuxd.
#include "OriginalUsbXdciABI.h"
#include "OriginalUsbXhciABI.h"
#include "J716fUsbDebugCdc.h"
#include "J716fUsbSmmu.h"
#include "J716fQcomRpmh.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
bool j716f_pmic_otg_vbus(bool enable) __attribute__((weak_import));
uint8_t j716f_pmic_typec_misc(void) __attribute__((weak_import));

// Read-only NULL metaclass pointer slot for prelink !bundle.id exclusions
// (IOUSBHostFamily -> AppleSMC and IOAccessoryManager -> AppleOnboardSerial OSDynamicCast GOT slots).
__attribute__((used, visibility("default")))
extern const void *const j716f_excluded_metaclass_slot = nullptr;

// Diagnostic telemetry array (matches UniXNU/QcomDwc3 layout for easy inspection):
//   [0]  stage (negative = failed step)
//   [1]  GSNPSID
//   [2]  GHWPARAMS0, [3] GHWPARAMS3, [4] GHWPARAMS7
//   [5]  GCC_USB30_PRIM_GDSCR, [6] reserved
//   [7]  SMMU slot | (bank << 16) | (reuse << 31)
//   [8]  PHY init status
//   [9]  RPMh rails voted count
//   [10] VBUS override state (0/1)
//   [11] GIC SPI 133 interrupt count
//   [12] powerOn calls, [13] powerOff calls
//   [14] controllerReset result, [15] DSTS at powerOn
//   [16] DCFG after reset, [17] GCTL after reset, [18] GUSB2PHYCFG after reset
//   [19] AppleUSBXDCI::start result, [20] cable connect/disconnect result
//   [21] OSKextLoadKextWithIdentifier(AppleUSBXDCI) result
//   [22..31] diag samples (GSBUSCFG0/1, GUCTL1, SMMU SGFSR, DSTS, DALEPENA, GEVNTCOUNT, EP0 DEPCMD, CB FSR, GEVNTSIZ)
//   [35] VBUS/role changes | (lastRole << 16)
//   [36] XHCI start/active | (powerState << 8) | (hostIrqs << 16)
//   [37] XHCI CAPLENGTH+HCIVERSION, [38] HCSPARAMS1
//   [39] XHCI PORTSC[0] (latest)
//   [40] XHCI USBCMD, [41] XHCI USBSTS, [42] XHCI PORTSC[1], [43] XHCI PORTSC[0] OR-seen, [44] GUSB2PHYCFG
volatile uint32_t native_usb_stats[48] = {};
}

namespace {

constexpr uint64_t kCoreBase    = J716F_USB0_CORE_BASE;
constexpr uint64_t kAppleWindow = kCoreBase + 0xC000ULL;
constexpr uint64_t kAppleWinLen = 0x2000ULL;
constexpr uint64_t kQscratchPg  = kCoreBase + 0xF8000ULL;
constexpr uint32_t kQscratchOff = 0x800u;
constexpr uint32_t kUsbIrq      = 133u + 32u; /* GIC SPI 133 -> INTID 165 (verified from j716f stock DTS) */
constexpr unsigned kRpmhTcs     = 0u;

struct Region {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

Region gGcc, gEud, gPhy, gScratch, gSmmu;
IOBufferMemoryDescriptor *gSmmuTable = nullptr;
unsigned gSmmuSlot = 0xFFFFFFFFu;
unsigned gSmmuBank = 0;
unsigned gSmmuBanks = 0;
unsigned gSmmuPages = 0;
volatile bool gPowerOn = false;
volatile bool gCableConnected = false;

static inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void stage(int value) { native_usb_stats[0] = static_cast<uint32_t>(value); }

static bool mapRegion(Region &r, uint64_t pa, uint64_t bytes) {
    if (r.va) return true;
    IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
    r.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    r.va = r.map ? reinterpret_cast<volatile uint32_t *>(r.map->getVirtualAddress()) : nullptr;
    return r.va != nullptr;
}

static uint32_t smmuRd(void *ctx, unsigned off) {
    return reinterpret_cast<volatile uint32_t *>(ctx)[off / 4u];
}

static void smmuWr(void *ctx, unsigned off, uint32_t val) {
    reinterpret_cast<volatile uint32_t *>(ctx)[off / 4u] = val;
    barrier();
}

static void smmuDelay(void *, unsigned us) { IODelay(us); }

static void cleanCacheRange(const void *ptr, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    uintptr_t a = reinterpret_cast<uintptr_t>(ptr) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
    barrier();
    for (; a < end; a += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    barrier();
}

static bool rpmhSendActive(volatile uint32_t *rsc, const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    const QcomRscLayout layout = qcom_rsc_layout(rsc[0]);
    QcomRpmhWrite writes[24];
    /* Ensure DRV_IRQ_ENABLE latches TCS 0/1 completion and clear any stale TCS state first. */
    rsc[J716F_RSC_TCS_OFFSET / 4u] = rsc[J716F_RSC_TCS_OFFSET / 4u] | 3u;
    barrier();
    const unsigned pre = qcom_rpmh_finish(&layout, kRpmhTcs, writes, 24u);
    for (unsigned i = 0; i < pre; ++i) {
        rsc[(J716F_RSC_TCS_OFFSET + writes[i].offset) / 4u] = writes[i].value;
        barrier();
    }
    const unsigned n = qcom_rpmh_active_request(&layout, kRpmhTcs, addrs, vals, count, writes, 24u);
    if (!n) return false;
    for (unsigned i = 0; i < n; ++i) {
        rsc[(J716F_RSC_TCS_OFFSET + writes[i].offset) / 4u] = writes[i].value;
        barrier();
    }
    for (unsigned wait = 0; wait < 2000u; ++wait) {
        const uint32_t irqSt = rsc[(J716F_RSC_TCS_OFFSET + layout.irq_status) / 4u];
        if (irqSt & (1u << kRpmhTcs)) break;
        IODelay(10);
    }
    const unsigned m = qcom_rpmh_finish(&layout, kRpmhTcs, writes, 24u);
    for (unsigned i = 0; i < m; ++i) {
        rsc[(J716F_RSC_TCS_OFFSET + writes[i].offset) / 4u] = writes[i].value;
        barrier();
    }
    return true;
}

static bool votePowerRails() {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(J716F_CMD_DB_SIZE));
    if (!db) return false;
    Region dbw = {}, rsc = {};
    unsigned voted = 0;
    const bool mapped = mapRegion(dbw, J716F_CMD_DB_BASE, J716F_CMD_DB_SIZE) &&
                        mapRegion(rsc, J716F_RSC_DRV_BASE, J716F_RSC_DRV_SIZE);
    if (mapped) {
        for (uint32_t i = 0; i < J716F_CMD_DB_SIZE; i += 4u) {
            const uint32_t w = dbw.va[i / 4u];
            memcpy(db + i, &w, 4u);
        }
        QcomRpmhResource res = {};
        if (qcom_cmd_db_find(db, J716F_CMD_DB_SIZE, "xo.lvl", &res) == QcomRpmhOk && res.address) {
            uint32_t v = 3u;
            if (rpmhSendActive(rsc.va, &res.address, &v, 1u)) ++voted;
        }
        if (qcom_cmd_db_find(db, J716F_CMD_DB_SIZE, "cx.lvl", &res) == QcomRpmhOk && res.address) {
            uint32_t idx = 0u;
            if (qcom_rpmh_level_index(&res, 192u, &idx) == QcomRpmhOk) {
                if (rpmhSendActive(rsc.va, &res.address, &idx, 1u)) ++voted;
            }
        }
        static const struct { const char *name; uint32_t mv; } kLdos[] = {
            {"ldoa5",  880u},
            {"ldoa12", 1800u},
            {"ldoa2",  3072u},
            {"ldoa9",  1200u},
            {"ldoa18", 920u},
        };
        for (unsigned i = 0; i < sizeof(kLdos) / sizeof(kLdos[0]); ++i) {
            if (qcom_cmd_db_find(db, J716F_CMD_DB_SIZE, kLdos[i].name, &res) == QcomRpmhOk && res.address) {
                uint32_t addrs[3] = {res.address + 0x8u, res.address + 0x0u, res.address + 0x4u};
                uint32_t vals[3]  = {7u, kLdos[i].mv, 1u};
                if (rpmhSendActive(rsc.va, addrs, vals, 3u)) ++voted;
            }
        }
        IODelay(2000);
    }
    OSSafeReleaseNULL(dbw.map);
    OSSafeReleaseNULL(rsc.map);
    IOFreeData(db, J716F_CMD_DB_SIZE);
    native_usb_stats[9] = voted;
    return mapped && voted >= 5u;
}

static inline uint32_t gccRd(uint32_t off) { return gGcc.va[off / 4u]; }
static inline void gccWr(uint32_t off, uint32_t val) { gGcc.va[off / 4u] = val; barrier(); }
static inline uint32_t phyRd(uint32_t off) { return gPhy.va[off / 4u]; }
static inline void phyWr(uint32_t off, uint32_t val) { gPhy.va[off / 4u] = val; barrier(); }
static inline void phyMask(uint32_t off, uint32_t mask, uint32_t val) {
    phyWr(off, (phyRd(off) & ~mask) | (val & mask));
}

static void updateRcg(uint32_t cmdOff, uint32_t cfgOff, uint32_t cfgVal) {
    gccWr(cfgOff, cfgVal);
    gccWr(cmdOff, gccRd(cmdOff) | 1u);
    for (unsigned i = 0; i < 1000u; ++i) {
        if ((gccRd(cmdOff) & 1u) == 0u) break;
        IODelay(2);
    }
}

static bool clocksAndResets() {
    if (gccRd(GCC_USB30_PRIM_GDSCR) & GCC_GDSCR_SW_COLLAPSE) {
        gccWr(GCC_USB30_PRIM_GDSCR, gccRd(GCC_USB30_PRIM_GDSCR) & ~GCC_GDSCR_SW_COLLAPSE);
        for (unsigned i = 0; i < 5000u; ++i) {
            if (gccRd(GCC_USB30_PRIM_GDSCR) & GCC_GDSCR_PWR_ON) break;
            IODelay(5);
        }
    }
    native_usb_stats[5] = gccRd(GCC_USB30_PRIM_GDSCR);
    if ((native_usb_stats[5] & GCC_GDSCR_PWR_ON) == 0u) return false;

    if (gccRd(GCC_USB3PHY_PHY_PRIM_BCR) & 1u) gccWr(GCC_USB3PHY_PHY_PRIM_BCR, 0u);
    if (gccRd(GCC_USB3_PHY_PRIM_BCR) & 1u)    gccWr(GCC_USB3_PHY_PRIM_BCR, 0u);
    if (gccRd(GCC_QUSB2PHY_PRIM_BCR) & 1u)    gccWr(GCC_QUSB2PHY_PRIM_BCR, 0u);
    if (gccRd(GCC_USB30_PRIM_BCR) & 1u)       gccWr(GCC_USB30_PRIM_BCR, 0u);

    if (gccRd(GCC_USB30_PRIM_MASTER_CLK) & GCC_BRANCH_CLK_OFF) {
        gccWr(GCC_APCS_GPLL_ENA_VOTE, gccRd(GCC_APCS_GPLL_ENA_VOTE) | 1u);
        for (unsigned i = 0; i < 1000u; ++i) {
            if (gccRd(GCC_GPLL0_MODE) & (1u << 31)) break;
            IODelay(2);
        }
        updateRcg(GCC_USB30_PRIM_MASTER_CMD_RCGR, GCC_USB30_PRIM_MASTER_CFG_RCGR, 0x0601u);
        updateRcg(GCC_USB30_PRIM_MOCK_UTMI_CMD_RCGR, GCC_USB30_PRIM_MOCK_UTMI_CFG_RCGR, 0x0200u);
        updateRcg(GCC_USB3_PRIM_PHY_AUX_CMD_RCGR, GCC_USB3_PRIM_PHY_AUX_CFG_RCGR, 0x0200u);
    }

    static const uint32_t kBranches[] = {
        GCC_USB30_PRIM_MASTER_CLK,
        GCC_USB30_PRIM_SLEEP_CLK,
        GCC_USB30_PRIM_MOCK_UTMI_CLK,
        GCC_USB3_PRIM_PHY_AUX_CLK,
        GCC_USB3_PRIM_PHY_COM_AUX_CLK,
        GCC_USB3_PRIM_PHY_PIPE_CLK,
        GCC_CFG_NOC_USB3_PRIM_AXI_CLK,
        GCC_AGGRE_USB3_PRIM_AXI_CLK,
    };
    for (unsigned i = 0; i < sizeof(kBranches) / sizeof(kBranches[0]); ++i) {
        gccWr(kBranches[i], gccRd(kBranches[i]) | GCC_BRANCH_ENABLE_BIT);
    }
    for (unsigned i = 0; i < sizeof(kBranches) / sizeof(kBranches[0]); ++i) {
        if (kBranches[i] == GCC_USB3_PRIM_PHY_PIPE_CLK) continue;
        bool on = false;
        for (unsigned w = 0; w < 2000u; ++w) {
            if ((gccRd(kBranches[i]) & GCC_BRANCH_CLK_OFF) == 0u) { on = true; break; }
            IODelay(2);
        }
        if (!on) return false;
    }
    return true;
}

static void initFemtoHsPhy() {
    if (gEud.va) {
        const uint32_t attach = gEud.va[EUD_SW_ATTACH_DET / 4u];
        if ((attach & 1u) == 0u) {
            gEud.va[EUD_SW_ATTACH_DET / 4u] = attach | 1u;
            barrier();
            IODelay(200);
        }
    }

    // Full 7nm Synopsys Femto v2 HS PHY bring-up (matches stock TB-J716F DTB + UsbConfigDxe).
    gccWr(GCC_QUSB2PHY_PRIM_BCR, 1u);
    IODelay(150);
    gccWr(GCC_QUSB2PHY_PRIM_BCR, 0u);
    IODelay(150);

    phyMask(FEMTO_CFG0, 0x03u, 0x02u);
    phyMask(FEMTO_UTMI_CTRL5, 0x02u, 0x02u);
    phyMask(FEMTO_COMMON0, 0x70u, 0x00u);
    phyMask(FEMTO_COMMON1, 0x20u, 0x20u);
    phyMask(FEMTO_REFCLK, 0x03u, 0x02u);
    phyMask(FEMTO_COMMON1, 0x10u, 0x10u);
    phyMask(FEMTO_CTRL1, 0x01u, 0x01u);
    phyMask(FEMTO_RTUNE_SEL, 0x01u, 0x00u);
    phyWr(FEMTO_PARAM_OVRD_X0, 0x61u);
    phyWr(FEMTO_PARAM_OVRD_X1, 0x43u);
    phyWr(FEMTO_PARAM_OVRD_X2, 0x2Eu);
    phyWr(FEMTO_PARAM_OVRD_X3, 0x03u);
    phyMask(FEMTO_COMMON2, 0x01u, 0x01u);
    phyMask(FEMTO_UTMI_CTRL5, 0x01u, 0x00u);
    phyMask(FEMTO_CHARGING_DET_OUTPUT, 0x10u, 0x00u);
    phyMask(FEMTO_CHARGING_DET_OUTPUT, 0x40u, 0x00u);
    phyMask(FEMTO_COMMON0, 0x03u, 0x00u);
    phyMask(FEMTO_CHARGING_DET_CTRL, 0xFFu, 0x00u);
    phyMask(FEMTO_CTRL2, 0x08u, 0x08u);
    phyMask(FEMTO_CTRL2, 0x04u, 0x04u);
    phyMask(FEMTO_UTMI_CTRL0, 0x01u, 0x01u);
    phyMask(FEMTO_UTMI_CTRL5, 0x02u, 0x00u);
    phyMask(FEMTO_CTRL2, 0x08u, 0x00u);
    IODelay(150);
    phyMask(FEMTO_CFG0, 0x03u, 0x00u);
    IODelay(200);
    native_usb_stats[8] = 1u;
}

static void selectUtmiClock() {
    volatile uint32_t *qs = gScratch.va + (kQscratchOff / 4u);
    qs[0x08u / 4u] = qs[0x08u / 4u] | QSCRATCH_PIPE_UTMI_CLK_DIS;
    barrier();
    IODelay(100);
    qs[0x08u / 4u] = (qs[0x08u / 4u] & ~0x200u) | QSCRATCH_PIPE_UTMI_CLK_SEL | QSCRATCH_PIPE3_PHYSTATUS_SW;
    barrier();
    IODelay(100);
    qs[0x08u / 4u] = qs[0x08u / 4u] & ~QSCRATCH_PIPE_UTMI_CLK_DIS;
    barrier();
    qs[0x28u / 4u] = qs[0x28u / 4u] | 0x02u; /* CGCTL */
    barrier();
}

static void vbusOverride(bool on) {
    if (!gScratch.va) return;
    volatile uint32_t *qs = gScratch.va + (kQscratchOff / 4u);
    const uint32_t hsMask = QSCRATCH_UTMI_OTG_VBUS_VALID | QSCRATCH_SW_SESSVLD_SEL;
    if (on) {
        qs[0x10u / 4u] = qs[0x10u / 4u] | hsMask;
        qs[0x30u / 4u] = qs[0x30u / 4u] | QSCRATCH_LANE0_PWR_PRESENT;
    } else {
        qs[0x10u / 4u] = qs[0x10u / 4u] & ~hsMask;
        qs[0x30u / 4u] = qs[0x30u / 4u] & ~QSCRATCH_LANE0_PWR_PRESENT;
    }
    barrier();
    native_usb_stats[10] = on ? 1u : 0u;
}

static bool configureSmmuIdentity() {
    if (!mapRegion(gSmmu, J716F_USB_SMMU_BASE, J716F_USB_SMMU_SIZE)) return false;
    j716f_usb_smmu_io io{const_cast<uint32_t *>(gSmmu.va), smmuRd, smmuWr, smmuDelay};
    const j716f_usb_smmu_plan plan = j716f_usb_smmu_plan_identity(&io, J716F_USB_SMMU_SID_USB0);
    if (plan.error) {
        IOLog("[J716F usbd] SMMU plan failed: %s\n", plan.error);
        return false;
    }

    gSmmuTable = IOBufferMemoryDescriptor::withOptions(
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096u, 4096u);
    if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) {
        IOLog("[J716F usbd] SMMU L1 table alloc failed\n");
        return false;
    }
    uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
    j716f_usb_smmu_fill_l1_table(table);
    cleanCacheRange(table, 4096u);
    const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, 0);

    const char *err = j716f_usb_smmu_configure_identity(&io, &plan, J716F_USB_SMMU_SID_USB0, tablePa);
    if (err) {
        IOLog("[J716F usbd] SMMU identity config failed: %s (slot=%u bank=%u)\n", err, plan.slot, plan.bank);
        return false;
    }
    gSmmuSlot = plan.slot;
    gSmmuBank = plan.bank;
    gSmmuBanks = plan.banks;
    gSmmuPages = plan.pages;
    native_usb_stats[7] = plan.slot | (plan.bank << 16) | (plan.reuse_smr ? (1u << 31) : 0u);
    IOLog("[J716F usbd] SMMU WB-IS identity active slot=%u bank=%u reuse=%u l1_pa=0x%llx\n",
          plan.slot, plan.bank, plan.reuse_smr ? 1u : 0u, static_cast<unsigned long long>(tablePa));
    return true;
}

static bool bringUpHardware() {
    stage(1);
    if (!mapRegion(gGcc, J716F_GCC_BASE, J716F_GCC_SIZE) ||
        !mapRegion(gEud, J716F_EUD_BASE, J716F_EUD_SIZE) ||
        !mapRegion(gPhy, J716F_HSPHY_BASE, J716F_HSPHY_SIZE) ||
        !mapRegion(gScratch, kQscratchPg, 0x1000u)) {
        stage(-1);
        return false;
    }
    stage(2);
    if (!votePowerRails()) {
        stage(-2);
        return false;
    }
    stage(3);
    if (!clocksAndResets()) {
        stage(-3);
        return false;
    }
    stage(4);
    if (!configureSmmuIdentity()) {
        stage(-4);
        return false;
    }
    stage(5);
    initFemtoHsPhy();
    IOSleep(2);
    selectUtmiClock();
    stage(6);

    Region win = {};
    if (!mapRegion(win, kAppleWindow, 0x1000u)) {
        stage(-6);
        return false;
    }
    const uint32_t gsnpsid = win.va[0x120u / 4u];
    native_usb_stats[1] = gsnpsid;
    OSSafeReleaseNULL(win.map);
    const uint32_t tag = gsnpsid & DWC3_GSNPSID_MASK;
    if (tag != DWC3_GSNPSID_USB3 && tag != DWC3_GSNPSID_USB31 &&
        tag != DWC3_GSNPSID_USB31_3331 && tag != 0x33320000u) {
        IOLog("[J716F usbd] unexpected GSNPSID=0x%08x\n", gsnpsid);
        stage(-7);
        return false;
    }
    stage(7);
    IOLog("[J716F usbd] SM8250 DWC3 hardware ready GSNPSID=0x%08x\n", gsnpsid);
    return true;
}

} // namespace

// Provider nub supplying the 0x0A60C000 register window and GIC SPI 133 interrupt line
// to AppleUSBXDCI via standard IOService interrupt callbacks.
class J716fDwc3Nub;
static J716fDwc3Nub *volatile gActiveNub = nullptr;
static bool gLineAttached = false;

class J716fDwc3Nub : public IOService {
    OSDeclareDefaultStructors(J716fDwc3Nub)
    IOInterruptAction action_ = nullptr;
    OSObject *target_ = nullptr;
    void *refcon_ = nullptr;
    bool enabled_ = false;

    static void primary(void *) {
        J716fDwc3Nub *self = gActiveNub;
        native_usb_stats[11] = native_usb_stats[11] + 1u;
        if (self && self->action_) {
            self->action_(self->target_, self->refcon_, self, 0);
        }
    }

    void unmask() {
        if (gActiveNub == this) {
            armcpu_spi_mask(kUsbIrq, !enabled_);
        }
    }

public:
    static void route(J716fDwc3Nub *nub) {
        armcpu_spi_mask(kUsbIrq, true);
        gActiveNub = nub;
        __asm__ volatile("dmb ish" ::: "memory");
        if (nub) nub->unmask();
    }

    IOReturn getInterruptType(int source, int *type) override {
        if (source != 0 || !type) return kIOReturnNoInterrupt;
        *type = kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override {
        if (source != 0 || !handler) return kIOReturnNoInterrupt;
        if (action_) return kIOReturnNoResources;
        target_ = owner;
        refcon_ = context;
        action_ = handler;
        enabled_ = false;
        __asm__ volatile("dmb ish" ::: "memory");
        if (!gLineAttached) {
            if (armcpu_spi_attach(kUsbIrq, false, primary, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
                action_ = nullptr;
                return kIOReturnNoResources;
            }
            gLineAttached = true;
        }
        unmask();
        return kIOReturnSuccess;
    }

    IOReturn unregisterInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled_ = false;
        unmask();
        action_ = nullptr;
        target_ = nullptr;
        refcon_ = nullptr;
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled_ = true;
        unmask();
        return kIOReturnSuccess;
    }

    IOReturn disableInterrupt(int source) override {
        if (source != 0) return kIOReturnNoInterrupt;
        enabled_ = false;
        unmask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(J716fDwc3Nub, IOService)

// SM8250 subclass of 21H461 AppleUSBXDCI.
// Exact 21H461 member offsets (cross-checked against AppleT8011USBXDCI):
//   +0x230  IOMemoryMap * _regMap
//   +0x238  void *        _regVa
//   +0x2410 uint32_t[4]   _params ({numEventBuffers, powerDownScale, nump, periodic})
class J716fDwc3Xdci : public AppleUSBXDCI {
    OSDeclareDefaultStructors(J716fDwc3Xdci)

    uint32_t regRd(uint32_t offset) {
        return (*reinterpret_cast<volatile uint32_t **>(
            reinterpret_cast<uint8_t *>(this) + kXdciRegVaOff))[offset / 4u];
    }
    void regWr(uint32_t offset, uint32_t value) {
        (*reinterpret_cast<volatile uint32_t **>(
            reinterpret_cast<uint8_t *>(this) + kXdciRegVaOff))[offset / 4u] = value;
        barrier();
    }

public:
    void free() override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap **mapSlot = reinterpret_cast<IOMemoryMap **>(self + kXdciRegMapOff);
        if (*mapSlot) {
            (*mapSlot)->release();
            *mapSlot = nullptr;
        }
        *reinterpret_cast<uint64_t *>(self + kXdciRegVaOff) = 0;
        AppleUSBXDCI::free();
    }

    bool start(IOService *provider) override {
        uint8_t *self = reinterpret_cast<uint8_t *>(this);
        IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
        if (!map) return false;
        *reinterpret_cast<IOMemoryMap **>(self + kXdciRegMapOff) = map;
        *reinterpret_cast<uint64_t *>(self + kXdciRegVaOff) = map->getVirtualAddress();
        return AppleUSBXDCI::start(provider);
    }

    // Slot 179 (pure virtual): IOUSBDeviceController::0x6181fdc checks this to decide whether
    // to keep a pre-filtered IOPort transport configuration list (true) or build standard
    // High-Speed/Full-Speed configuration descriptors itself (false, matching QcomDwc3).
    // Returning true here caused GET_DESCRIPTOR(Configuration) to fail after SET_ADDRESS!
    bool isTransportActive() override { return false; }

    // Slot 255 (pure virtual): AppleUSBXDCI slot 184 (called by startUSBStack!) queries this to
    // decide whether a USB host cable is attached; returning false makes slot 184 return -1 and
    // causes IOUSBDeviceController::startUSBStack() to abort with "not connected" before powerOn().
    bool isPowerActive() override { return gCableConnected; }

    // Slot 256 (pure virtual): called by AppleUSBXDCI::goOnBus(true).
    IOReturn powerOn() override {
        native_usb_stats[12] = native_usb_stats[12] + 1u;
        selectUtmiClock();
        vbusOverride(true);
        gPowerOn = true;
        native_usb_stats[15] = regRd(0x70Cu);
        IOLog("[J716F usbd] powerOn #%u DSTS=0x%08x\n", native_usb_stats[12], native_usb_stats[15]);
        return kIOReturnSuccess;
    }

    // Slot 257 (pure virtual): called by AppleUSBXDCI::goOnBus(false).
    IOReturn powerOff() override {
        native_usb_stats[13] = native_usb_stats[13] + 1u;
        gPowerOn = false;
        vbusOverride(false);
        IOLog("[J716F usbd] powerOff #%u\n", native_usb_stats[13]);
        return kIOReturnSuccess;
    }

    // Slot 258 (pure virtual): called during AppleUSBXDCI::init().
    // Single event buffer/interrupter (matching Linux dwc3 & QcomDwc3); powerDownScale & nump
    // are refreshed dynamically from hardware registers after controllerReset().
    void configureParameters() override {
        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + kXdciParamsOff);
        fields[0] = 1u;
        fields[1] = 0u;
        fields[2] = 4u;
        fields[3] = 4u;
    }

    // Slot 263: re-apply SM8250 DWC3 core quirks after Synopsys soft reset.
    IOReturn controllerReset() override {
        const IOReturn result = AppleUSBXDCI::controllerReset();
        native_usb_stats[14] = static_cast<uint32_t>(result);
        if (result != kIOReturnSuccess) return result;

        uint32_t *fields = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + kXdciParamsOff);
        const uint32_t gctl = regRd(0x110u);
        fields[1] = gctl >> 19;
        // PRTCAPDIR = Device (2)
        regWr(0x110u, (gctl & ~(3u << 12)) | (2u << 12));

        // Compute NUMP from GHWPARAMS0/6/7 (Linux dwc3_gadget_setup_nump)
        const uint32_t hw0 = regRd(0x140u);
        const uint32_t hw6 = regRd(0x158u);
        const uint32_t hw7 = regRd(0x15Cu);
        const uint32_t mdwidth = ((hw0 >> 8) & 0xFFu) | (((hw6 >> 8) & 3u) << 8);
        const uint32_t ram2 = hw7 >> 16;
        const uint32_t ramBytes = (ram2 * mdwidth) / 8u;
        uint32_t nump = (ramBytes > 40u) ? ((ramBytes - 40u) / 1024u) : 1u;
        if (nump > 16u) nump = 16u;
        if (nump == 0u) nump = 1u;
        fields[2] = nump;
        native_usb_stats[2] = hw0;
        native_usb_stats[3] = regRd(0x14Cu);
        native_usb_stats[4] = hw7;

        // SM8250 AXI burst + Femto HS PHY non-suspend quirks + High-Speed cap
        regWr(0x100u, regRd(0x100u) | 0x0Eu);
        regWr(0x104u, (regRd(0x104u) & ~0xF00u) | 0xE00u);
        regWr(0x200u, regRd(0x200u) & ~((1u << 6) | (1u << 8)));
        regWr(0x2C0u, regRd(0x2C0u) & ~(1u << 17));
        regWr(0x700u, regRd(0x700u) & ~7u); /* USB 2.0 High-Speed */
        selectUtmiClock();

        native_usb_stats[16] = regRd(0x700u);
        native_usb_stats[17] = regRd(0x110u);
        native_usb_stats[18] = regRd(0x200u);
        IOLog("[J716F usbd] controllerReset OK DCFG=0x%08x GCTL=0x%08x GUSB2PHYCFG=0x%08x nump=%u\n",
              native_usb_stats[16], native_usb_stats[17], native_usb_stats[18], nump);
        return result;
    }

    // Slots 264 & 265 (pure virtual): no-op in AppleT8011USBXDCI.
    void enablePeriodicMode() override {}
    void disablePeriodicMode() override {}

    void notifyCable(bool connected) {
        gCableConnected = connected;
        if (connected) {
            (void)handleCableConnected();
        } else {
            (void)handleCableDisconnected();
        }
    }

    void enableLifecycleDebug() {
        // Offset 0x1BC in 21H461 IOUSBDeviceController is debugMask (bit 0 = lifecycle/errors, bit 3 = goOnBus, bit 30 = IOLog).
        *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x1BCu) |= 0x4000000Bu;
    }

    void readControllerInternals(uint64_t &desc, uint64_t &pending, uint8_t &forcedOff) const {
        const uint8_t *self = reinterpret_cast<const uint8_t *>(this);
        desc = *reinterpret_cast<const uint64_t *>(self + 0x148u);
        pending = *reinterpret_cast<const uint64_t *>(self + 0x160u);
        forcedOff = self[0xCCu];
    }
};
OSDefineMetaClassAndStructors(J716fDwc3Xdci, AppleUSBXDCI)

// SM8250 subclass of 21H461 AppleUSBXHCI (Host / OTG mode).
// Overrides only the 3 platform-specific slots:
//   slot 188: desiredPower() -> kIOUSBHostPowerStateOn (3)
//   slot 291: read64()  -> 32-bit lo+hi MMIO reads
//   slot 293: write64() -> 32-bit hi-then-lo MMIO writes (Synopsys DWC3 XHCI_WRITE_64_HI_LO quirk
//                          so 64-bit DMA pointers above 4 GiB latch with the high word already set)
class J716fDwc3Xhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(J716fDwc3Xhci)

public:
    uint32_t desiredPower() override { return 3u; }

    uint64_t read64(void *base, uint32_t offset) override {
        volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(
            reinterpret_cast<uint8_t *>(base) + offset);
        const uint32_t lo = p[0];
        const uint32_t hi = p[1];
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }

    void write64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(
            reinterpret_cast<uint8_t *>(base) + offset);
        p[1] = static_cast<uint32_t>(value >> 32);
        barrier();
        p[0] = static_cast<uint32_t>(value & 0xFFFFFFFFu);
        barrier();
    }

    void enableHostDebug() {
        // Offset 0x42C in 21H461 AppleUSBXHCI is _debugOptions (bit 0 = errors, bit 3 = lifecycle, bit 30 = IOLog).
        *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + 0x42Cu) |= 0x4000000Bu;
    }
};
OSDefineMetaClassAndStructors(J716fDwc3Xhci, AppleUSBXHCI)

namespace {

constexpr uint64_t kXhciWinLen = 0x8000ULL;

J716fDwc3Xdci *gController = nullptr;
J716fDwc3Nub *gDeviceNub = nullptr;
J716fDwc3Xhci *gHostController = nullptr;
J716fDwc3Nub *gHostNub = nullptr;
IOLock *gRoleLock = nullptr;
// Role values: -1 = unknown, 0 = detached, 1 = device (XDCI), 2 = host (XHCI)
int gRoleWanted = -1;
int gRoleApplied = 0;
bool gHostLoaded = false;

uint32_t gHostStartIrqBase = 0;

static void resetCoreAndSetRole(bool host) {
    Region win = {};
    if (!mapRegion(win, kAppleWindow, 0x1000u)) return;
    volatile uint32_t *r = win.va;

    // Synopsys DWC3 role-switch core soft reset (matches Linux __dwc3_set_mode & UniXNU QcomDwc3).
    // Do NOT pulse GUSB2PHYCFG.PHYSOFTRST here without re-running Femto HS PHY initialization,
    // which would leave the 7nm UTMI transceiver wedged in Host mode.
    r[0x110u / 4u] = r[0x110u / 4u] | (1u << 11);  /* GCTL.CORESOFTRESET */
    barrier();
    IOSleep(100);

    uint32_t gctl = r[0x110u / 4u] & ~(1u << 11);
    r[0x110u / 4u] = gctl;
    barrier();
    IOSleep(10);

    gctl = (gctl & ~(3u << 12)) | ((host ? 1u : 2u) << 12); /* PRTCAPDIR: 1=Host, 2=Device */
    gctl |= (1u << 0); /* DSBLCLKGTNG (matches stock TB-J716F DTB snps,disable-clk-gating) */
    r[0x110u / 4u] = gctl;
    barrier();
    IOSleep(10);

    // SM8250 AXI burst + Femto HS PHY non-suspend quirks + 8-bit UTMI turnaround (USBTRDTIM=9)
    r[0x100u / 4u] = r[0x100u / 4u] | 0x0Eu;
    r[0x104u / 4u] = (r[0x104u / 4u] & ~0xF00u) | 0xE00u;
    uint32_t phy2 = r[0x200u / 4u] & ~((1u << 6) | (1u << 8) | (1u << 3) | (0xFu << 10));
    phy2 |= (9u << 10); /* 8-bit UTMI PHYIF=0, USBTRDTIM=9 */
    r[0x200u / 4u] = phy2;
    r[0x2C0u / 4u] = r[0x2C0u / 4u] & ~(1u << 17);
    if (host) {
        r[0x12Cu / 4u] = r[0x12Cu / 4u] | (1u << 14); /* GUCTL.USBHSTINAUTORETRYEN */
        r[0x630u / 4u] = (r[0x630u / 4u] & ~0x3Fu) | (1u << 7) | 0x20u; /* GFLADJ 30MHz sideband */
    }
    barrier();
    native_usb_stats[44] = r[0x200u / 4u];
    selectUtmiClock();
    vbusOverride(false);
    OSSafeReleaseNULL(win.map);
}

static void sampleHostRegs() {
    if (!gHostController) return;
    Region xop = {};
    if (mapRegion(xop, kCoreBase, 0x1000u)) {
        const uint32_t capLen = xop.va[0x00u / 4u] & 0xFFu;
        const uint32_t cmd = xop.va[(capLen + 0x00u) / 4u];
        const uint32_t sts = xop.va[(capLen + 0x04u) / 4u];
        const uint32_t ps0 = xop.va[(capLen + 0x400u) / 4u];
        const uint32_t ps1 = xop.va[(capLen + 0x410u) / 4u];
        native_usb_stats[39] = ps0;
        native_usb_stats[40] = cmd;
        native_usb_stats[41] = sts;
        native_usb_stats[42] = ps1;
        native_usb_stats[43] = native_usb_stats[43] | ps0;
        OSSafeReleaseNULL(xop.map);
    }
    const uint32_t pwr = static_cast<uint32_t>(gHostController->getPowerState() & 0xFFu);
    const uint32_t hirq = (native_usb_stats[11] - gHostStartIrqBase) & 0xFFFFu;
    native_usb_stats[36] = 1u | (pwr << 8) | (hirq << 16);
}

static void stopHostController() {
    sampleHostRegs();
    gHostController = nullptr;
    // Match upstream QcomDwc3::leaveRole(kRoleHost): terminate the host nub synchronously
    // WHILE the shared DWC3 interrupt is still routed so AppleUSBXHCI completes its stop/halt
    // commands cleanly without deadlocking roleThread or IOPM.
    if (gHostNub) {
        gHostNub->terminate(kIOServiceSynchronous);
        gHostNub->release();
        gHostNub = nullptr;
    }
    J716fDwc3Nub::route(nullptr);
    if (&j716f_pmic_otg_vbus) {
        (void)j716f_pmic_otg_vbus(false);
    }
    // Keep high bits (last powerState & hostIrqs) intact for post-OTG diagnostics; clear bit 0 (active).
    native_usb_stats[36] = native_usb_stats[36] & ~1u;
    IOLog("[J716F usbh] AppleUSBXHCI stopped (cmd=0x%08x sts=0x%08x ps0=0x%08x ps1=0x%08x)\n",
          native_usb_stats[40], native_usb_stats[41], native_usb_stats[39], native_usb_stats[42]);
}

static bool startHostController() {
    if (!gHostLoaded) {
        IOLog("[J716F usbh] AppleUSBXHCI kext not loaded; skipping host start\n");
        return false;
    }
    if (gHostNub) return true;

    J716fDwc3Nub::route(nullptr);
    resetCoreAndSetRole(true);

    if (&j716f_pmic_otg_vbus) {
        (void)j716f_pmic_otg_vbus(true);
        IOSleep(50);
    }

    // Snapshot xHCI capability registers before handing off to AppleUSBXHCI
    Region xwin = {};
    if (mapRegion(xwin, kCoreBase, 0x1000u)) {
        native_usb_stats[37] = xwin.va[0x00u / 4u]; /* CAPLENGTH + HCIVERSION */
        native_usb_stats[38] = xwin.va[0x04u / 4u]; /* HCSPARAMS1 */
        native_usb_stats[39] = xwin.va[0x10u / 4u]; /* HCCPARAMS1 */
        OSSafeReleaseNULL(xwin.map);
    }

    J716fDwc3Nub *nub = OSTypeAlloc(J716fDwc3Nub);
    IOService *platform = IOService::getPlatform();
    IODeviceMemory *range = IODeviceMemory::withRange(kCoreBase, kXhciWinLen);
    const OSObject *rangeObj = range;
    OSArray *ranges = rangeObj ? OSArray::withObjects(&rangeObj, 1) : nullptr;
    OSData *builtIn = OSData::withBytes("\1", 1);
    OSData *busZero = OSData::withBytes("\0\0\0\0", 4);
    OSNumber *locId = OSNumber::withNumber(0x01000000ULL, 32);
    OSNumber *wakeSupply = OSNumber::withNumber(1500ULL, 32);
    OSNumber *wakePortLimit = OSNumber::withNumber(900ULL, 32);
    OSNumber *sleepPwr = OSNumber::withNumber(0ULL, 32);
    if (!nub || !nub->init() || !ranges || !platform || !builtIn || !busZero || !locId || !wakeSupply || !wakePortLimit || !sleepPwr) {
        OSSafeReleaseNULL(sleepPwr);
        OSSafeReleaseNULL(wakePortLimit);
        OSSafeReleaseNULL(wakeSupply);
        OSSafeReleaseNULL(locId);
        OSSafeReleaseNULL(busZero);
        OSSafeReleaseNULL(builtIn);
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(range);
        OSSafeReleaseNULL(nub);
        return false;
    }
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", busZero);
    nub->setProperty("built-in", builtIn);
    nub->setProperty("locationID", locId);
    nub->setProperty("kUSBWakePowerSupply", wakeSupply);
    nub->setProperty("kUSBWakePortCurrentLimit", wakePortLimit);
    nub->setProperty("kUSBSleepPowerSupply", sleepPwr);
    nub->setProperty("kUSBSleepPortCurrentLimit", sleepPwr);
    OSSafeReleaseNULL(sleepPwr);
    OSSafeReleaseNULL(wakePortLimit);
    OSSafeReleaseNULL(wakeSupply);
    OSSafeReleaseNULL(locId);
    OSSafeReleaseNULL(busZero);
    OSSafeReleaseNULL(builtIn);
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);

    if (!nub->attach(platform)) {
        nub->release();
        return false;
    }
    // Do NOT call PMinit()/registerPowerDriver()/makeUsable() on the bare nub: IOService::joinPMtree
    // already delegates to platform->PMRegisterDevice(nub, host), whereas an un-acked power driver on
    // the nub blocks IOPMrootDomain display-sleep / lock-screen transitions (matching upstream QcomDwc3).
    nub->registerService();

    gHostStartIrqBase = native_usb_stats[11];
    native_usb_stats[43] = 0u;
    J716fDwc3Nub::route(nub);

    bool started = false;
    J716fDwc3Xhci *host = OSTypeAlloc(J716fDwc3Xhci);
    if (host && host->init() && host->attach(nub)) {
        unsigned hostMode = 0, usbMode = 0;
        PE_parse_boot_argn("usb-host", &hostMode, sizeof(hostMode));
        PE_parse_boot_argn("usb", &usbMode, sizeof(usbMode));
        if (hostMode >= 2u || usbMode >= 2u) {
            host->enableHostDebug();
        }
        started = host->start(nub);
        if (!started) {
            host->detach(nub);
        } else {
            gHostController = host;
        }
    }
    OSSafeReleaseNULL(host);

    native_usb_stats[36] = started ? 1u : 0u;
    if (!started) {
        IOLog("[J716F usbh] AppleUSBXHCI::start FAILED (cap=0x%08x hcs1=0x%08x hcc1=0x%08x)\n",
              native_usb_stats[37], native_usb_stats[38], native_usb_stats[39]);
        J716fDwc3Nub::route(nullptr);
        nub->terminate(kIOServiceSynchronous);
        nub->release();
        if (&j716f_pmic_otg_vbus) (void)j716f_pmic_otg_vbus(false);
        return false;
    }
    gHostNub = nub;
    IOSleep(250);
    sampleHostRegs();
    IOLog("[J716F usbh] AppleUSBXHCI ACTIVE pwr=%u cmd=0x%08x sts=0x%08x ps0=0x%08x ps1=0x%08x\n",
          static_cast<unsigned int>(gHostController ? gHostController->getPowerState() : 0u),
          native_usb_stats[40], native_usb_stats[41], native_usb_stats[39], native_usb_stats[42]);
    return true;
}

extern "C" void j716f_dwc3_sample_host(void) {
    // Host sampling runs exclusively on roleThread while gHostNub/gHostController are owned there.
}

static void roleThread(void *, wait_result_t) {
    for (;;) {
        IOLockLock(gRoleLock);
        while (gRoleWanted == gRoleApplied || gRoleWanted < 0) {
            if (gRoleApplied != 2) {
                IOLockSleep(gRoleLock, &gRoleWanted, THREAD_UNINT);
            } else {
                uint64_t deadline = 0;
                clock_interval_to_deadline(1, kSecondScale, &deadline);
                IOLockSleepDeadline(gRoleLock, &gRoleWanted, deadline, THREAD_UNINT);
                if (gRoleWanted == gRoleApplied) {
                    IOLockUnlock(gRoleLock);
                    sampleHostRegs();
                    IOLockLock(gRoleLock);
                }
            }
        }
        const int want = gRoleWanted;
        const int prev = gRoleApplied;
        IOLockUnlock(gRoleLock);

        if (prev == 2 && want != 2) {
            stopHostController();
            resetCoreAndSetRole(false);
        }
        if (prev == 1 && want != 1) {
            IOService::getResourceService()->removeProperty("AppleUSBCableType");
            const uint32_t beforeOff = native_usb_stats[13];
            if (gController) gController->notifyCable(false);
            for (unsigned i = 0; i < 200u && native_usb_stats[13] == beforeOff; ++i) {
                IOSleep(10);
            }
            native_usb_stats[20] = 0u;
            IOLog("[J716F usbd] cable disconnected notified (powerOff=%u)\n", native_usb_stats[13]);
        }

        if (want == 2) {
            if (startHostController()) {
                native_usb_stats[20] = 2u;
            }
        } else if (want == 1) {
            if (&j716f_pmic_otg_vbus) (void)j716f_pmic_otg_vbus(false);
            J716fDwc3Nub::route(gDeviceNub);
            IOService::getResourceService()->setProperty("AppleUSBCableType", "USBHost");
            if (gController) gController->notifyCable(true);
            native_usb_stats[20] = 1u;
            IOLog("[J716F usbd] cable connected notified\n");
        } else {
            J716fDwc3Nub::route(nullptr);
            native_usb_stats[20] = 0u;
        }

        gRoleApplied = want;
        native_usb_stats[35] = ((native_usb_stats[35] & 0xFFFFu) + 1u) | (static_cast<uint32_t>(want) << 16);
    }
}

} // namespace

extern "C" void j716f_dwc3_set_host_loaded(int loaded) {
    gHostLoaded = (loaded != 0);
}

extern "C" void j716f_dwc3_role(int role) {
    unsigned forcedHost = 0;
    if (PE_parse_boot_argn("usb-host", &forcedHost, sizeof(forcedHost)) && forcedHost) {
        role = 2;
    }
    const int clamped = (role == 2) ? 2 : (role ? 1 : 0);
    if (!gRoleLock) {
        gRoleWanted = clamped;
        return;
    }
    IOLockLock(gRoleLock);
    gRoleWanted = clamped;
    IOLockWakeup(gRoleLock, &gRoleWanted, false);
    IOLockUnlock(gRoleLock);
}

extern "C" void j716f_dwc3_vbus(int online) {
    unsigned forcedHost = 0;
    if (PE_parse_boot_argn("usb-host", &forcedHost, sizeof(forcedHost)) && forcedHost) {
        return;
    }
    // Preserve pending or active Host role if Type-C is in Source/DFP mode.
    if (online == 0) {
        if (gRoleLock) {
            IOLockLock(gRoleLock);
            const bool keepHost = (gRoleWanted == 2 || gRoleApplied == 2);
            IOLockUnlock(gRoleLock);
            if (keepHost) return;
        } else if (gRoleWanted == 2 || gRoleApplied == 2) {
            return;
        }
    }
    j716f_dwc3_role(online ? 1 : 0);
}

extern "C" bool j716f_dwc3_bring_up(void) { return bringUpHardware(); }

extern "C" void j716f_dwc3_publish(void) {
    if (gController && gDeviceNub) {
        stage(12);
        j716f_dwc3_vbus(1);
        IOLog("[J716F usbd] AppleUSBXDCI reused and reactivated (stage=12)\n");
        return;
    }
    do {
        OSData *zero = OSData::withBytes("\0\0\0\0", 1);
        J716fDwc3Nub *nub = OSTypeAlloc(J716fDwc3Nub);
        IOService *platform = IOService::getPlatform();
        IODeviceMemory *range = IODeviceMemory::withRange(kAppleWindow, kAppleWinLen);
        const OSObject *rangeObj = range;
        OSArray *ranges = rangeObj ? OSArray::withObjects(&rangeObj, 1) : nullptr;
        if (!nub || !nub->init() || !ranges || !zero || !platform) {
            OSSafeReleaseNULL(ranges);
            OSSafeReleaseNULL(range);
            OSSafeReleaseNULL(zero);
            OSSafeReleaseNULL(nub);
            stage(-12);
            break;
        }
        nub->setDeviceMemory(ranges);
        nub->setName("usb-drd0");
        nub->setProperty("bus-number", zero);
        nub->setProperty("configuration-string", const_cast<char *>("standardMuxOnly"), 16);
        nub->setProperty("u1-init-disable", true);
        nub->setProperty("u2-init-disable", true);
        if (!nub->attach(platform)) {
            OSSafeReleaseNULL(ranges);
            OSSafeReleaseNULL(range);
            OSSafeReleaseNULL(zero);
            OSSafeReleaseNULL(nub);
            stage(-13);
            break;
        }
        nub->registerService();
        OSSafeReleaseNULL(ranges);
        OSSafeReleaseNULL(range);
        OSSafeReleaseNULL(zero);
        stage(10);

        J716fDwc3Xdci *controller = OSTypeAlloc(J716fDwc3Xdci);
        if (!controller || !controller->init()) {
            OSSafeReleaseNULL(controller);
            stage(-14);
            break;
        }
        if (!controller->attach(nub)) {
            controller->release();
            stage(-15);
            break;
        }
        gActiveNub = nub;
        controller->setProperty("ConfigurationType", "standardBringup");
        const bool started = controller->start(nub);
        native_usb_stats[19] = started ? 1u : 0u;
        if (!started) {
            controller->detach(nub);
            controller->release();
            stage(-16);
            break;
        }
        unsigned usbMode = 0;
        if (PE_parse_boot_argn("usb", &usbMode, sizeof(usbMode)) && usbMode >= 2u) {
            controller->enableLifecycleDebug();
        }
        gCableConnected = (gRoleWanted == 1 || gRoleWanted < 0);
        controller->registerService();
        stage(11);
        gController = controller;
        gDeviceNub = nub;

        gRoleLock = IOLockAlloc();
        thread_t thread = nullptr;
        if (!gRoleLock || kernel_thread_start(roleThread, nullptr, &thread) != KERN_SUCCESS) {
            stage(-17);
            break;
        }
        thread_deallocate(thread);
        __atomic_thread_fence(__ATOMIC_RELEASE);

        unsigned forcedHost = 0;
        if (PE_parse_boot_argn("usb-host", &forcedHost, sizeof(forcedHost)) && forcedHost) {
            j716f_dwc3_role(2);
        } else if (gRoleWanted < 0) {
            // If battery/Type-C thread has not yet reported role, default to Device mode so a
            // host attached at boot enumerates immediately.
            j716f_dwc3_role(1);
        } else {
            j716f_dwc3_role(gRoleWanted);
        }
        stage(12);
        IOLog("[J716F usbd] AppleUSBXDCI+XHCI DRD ready (stage=12 host_kext=%u)\n", gHostLoaded ? 1u : 0u);
    } while (false);
}

extern "C" void j716f_dwc3_smmu_probe_ro(char *out, size_t cap) {
    if (!out || cap == 0) return;
    Region smmu = {};
    if (!mapRegion(smmu, J716F_USB_SMMU_BASE, J716F_USB_SMMU_SIZE)) {
        snprintf(out, cap, "[usbd] SMMU map failed\r\n");
        return;
    }
    j716f_usb_smmu_io io{const_cast<uint32_t *>(smmu.va), smmuRd, smmuWr, smmuDelay};
    const j716f_usb_smmu_plan plan = j716f_usb_smmu_plan_identity(&io, J716F_USB_SMMU_SID_USB0);
    const uint32_t curSmr = (plan.slot < plan.groups) ? smmuRd(io.ctx, J716F_USB_SMMU_SMR(plan.slot)) : 0u;
    const uint32_t curS2cr = (plan.slot < plan.groups) ? smmuRd(io.ctx, J716F_USB_SMMU_S2CR(plan.slot)) : 0u;
    snprintf(out, cap,
             "[usbd] SMMU ro: groups=%u banks=%u pages=%u err=%s slot=%u bank=%u reuse=%u cur_smr=0x%08x cur_s2cr=0x%08x\r\n",
             plan.groups, plan.banks, plan.pages, plan.error ? plan.error : "none",
             plan.slot, plan.bank, plan.reuse_smr ? 1u : 0u, curSmr, curS2cr);
    OSSafeReleaseNULL(smmu.map);
}

extern "C" void j716f_dwc3_snapshot(char *out, size_t cap) {
    if (!out || cap == 0) return;
    snprintf(out, cap,
             "[usbd] stage=%d id=0x%08x smmu=0x%08x kext=0x%x/0x%x start=%u/%u role=%u irq=%u pwr=%u/%u "
             "rst=0x%x DSTS=0x%08x DALEPENA=0x%08x GEVNT=%u SGFSR=0x%x CBFSR=0x%x\r\n",
             static_cast<int>(native_usb_stats[0]), native_usb_stats[1], native_usb_stats[7],
             native_usb_stats[21], native_usb_stats[34], native_usb_stats[19], native_usb_stats[36],
             native_usb_stats[20], native_usb_stats[11], native_usb_stats[12], native_usb_stats[13],
             native_usb_stats[14], native_usb_stats[26] ? native_usb_stats[26] : native_usb_stats[15],
             native_usb_stats[27], native_usb_stats[28], native_usb_stats[25], native_usb_stats[30]);
}

extern "C" bool j716f_dwc3_sample_and_check(void) {
    Region win = {};
    if (!mapRegion(win, kAppleWindow, 0x1000u)) return false;
    native_usb_stats[22] = win.va[0x100u / 4u];
    native_usb_stats[23] = win.va[0x104u / 4u];
    native_usb_stats[24] = win.va[0x11Cu / 4u];
    native_usb_stats[26] = win.va[0x70Cu / 4u];
    native_usb_stats[27] = win.va[0x720u / 4u];
    native_usb_stats[28] = win.va[0x40Cu / 4u];
    native_usb_stats[29] = win.va[0x80Cu / 4u];
    native_usb_stats[31] = win.va[0x408u / 4u];
    native_usb_stats[32] = win.va[0x704u / 4u]; /* DCTL */
    native_usb_stats[33] = win.va[0x700u / 4u]; /* DCFG */
    if (gSmmu.va) {
        native_usb_stats[25] = gSmmu.va[0x48u / 4u];
        native_usb_stats[30] = gSmmu.va[(gSmmuPages + gSmmuBank) * 1024u + (0x58u / 4u)];
    }
    OSSafeReleaseNULL(win.map);
    if (gController && native_usb_stats[12] == 0u) {
        uint64_t desc = 0, pending = 0;
        uint8_t forcedOff = 0;
        gController->readControllerInternals(desc, pending, forcedOff);
        IOLog("[J716F usbd] ctrl desc=%u pending=%u forcedOff=%u DCTL=0x%08x DCFG=0x%08x\n",
              desc ? 1u : 0u, pending ? 1u : 0u, static_cast<unsigned>(forcedOff),
              native_usb_stats[32], native_usb_stats[33]);
    }
    // Considered enumerated once interrupts arrived AND host activated non-EP0 endpoints (DALEPENA bits > 1).
    return (native_usb_stats[11] > 0u) && ((native_usb_stats[27] & ~3u) != 0u);
}

extern "C" void j716f_dwc3_stop_and_release(void) {
    IOLog("[J716F usbd] stopping native USB and restoring SMMU bypass for COM9 fallback\n");
    if (gHostController || gHostNub) {
        stopHostController();
    }
    IOService::getResourceService()->removeProperty("AppleUSBCableType");
    if (gController) {
        gController->notifyCable(false);
        IOSleep(100);
    }
    if (gRoleLock) {
        IOLockLock(gRoleLock);
        gRoleWanted = 0;
        gRoleApplied = 0;
        IOLockUnlock(gRoleLock);
    } else {
        gRoleWanted = 0;
        gRoleApplied = 0;
    }
    J716fDwc3Nub::route(nullptr);
    vbusOverride(false);
    Region win = {};
    if (mapRegion(win, kAppleWindow, 0x1000u)) {
        win.va[0x704u / 4u] = win.va[0x704u / 4u] & ~(1u << 31); /* DCTL.RunStop = 0 */
        barrier();
        OSSafeReleaseNULL(win.map);
    }
    if (gSmmu.va && gSmmuSlot != 0xFFFFFFFFu && gSmmuBanks >= 2u) {
        const unsigned bypassBank = gSmmuBanks - 1u;
        gSmmu.va[J716F_USB_SMMU_S2CR(gSmmuSlot) / 4u] = bypassBank;
        /* Disable the dedicated WB-IS bank so a subsequent re-entry can reuse the same bank cleanly. */
        gSmmu.va[(gSmmuPages + gSmmuBank) * 1024u + (J716F_USB_CB_SCTLR / 4u)] = 0u;
        barrier();
    }
    IOSleep(100);
}

extern "C" void j716f_dwc3_diag(bool cycle) {
    Region win = {};
    if (!mapRegion(win, kAppleWindow, 0x1000u) || !gSmmu.va) return;
    const uint32_t pages = gSmmuPages;
    const uint32_t bank = gSmmuBank;
    for (uint32_t tick = 0;; ++tick) {
        if ((tick % 40u) == 0u) {
            native_usb_stats[22] = win.va[0x100u / 4u];
            native_usb_stats[23] = win.va[0x104u / 4u];
            native_usb_stats[24] = win.va[0x11Cu / 4u];
            native_usb_stats[25] = gSmmu.va[0x48u / 4u];
            native_usb_stats[26] = win.va[0x70Cu / 4u];
            native_usb_stats[27] = win.va[0x720u / 4u];
            native_usb_stats[28] = win.va[0x40Cu / 4u];
            native_usb_stats[29] = win.va[0x80Cu / 4u];
            native_usb_stats[30] = gSmmu.va[(pages + bank) * 1024u + (0x58u / 4u)];
            native_usb_stats[31] = win.va[0x408u / 4u];
            if ((tick % 200u) == 0u) {
                IOLog("[J716F usbd] diag irq=%u pwr=%u/%u DSTS=0x%08x DALEPENA=0x%08x GEVNT=%u SGFSR=0x%x CBFSR=0x%x\n",
                      native_usb_stats[11], native_usb_stats[12], native_usb_stats[13],
                      native_usb_stats[26], native_usb_stats[27], native_usb_stats[28],
                      native_usb_stats[25], native_usb_stats[30]);
            }
        }
        if (cycle && tick == 1600u) j716f_dwc3_vbus(0);
        if (cycle && tick == 1800u) j716f_dwc3_vbus(1);
        IOSleep(50);
    }
}
