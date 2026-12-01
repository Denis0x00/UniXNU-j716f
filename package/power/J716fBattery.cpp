// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-J716F (SM8250-AC / PM8150B) battery & charger IOPMPowerSource provider for iPadOS 17.7.11.
// Uses PM8150B gen4 fuel gauge (PPID 0x240..0x243) and SMB5 charger (PPID 0x210..0x216)
// over the SPMI arbiter observer channels (same verified read-only path as J716fButtons.c).
//
// Boot-arg j716f-battery=<mode>:
//   0 (default) disabled
//   1           pure read-only SPMI observer (zero SPMI writes; recommended)
//   2           observer + optional FG SRAM temperature read

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stddef.h>
#include <stdint.h>

#include "J716fBatteryBoard.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
uint64_t ml_io_map(uint64_t phys_addr, uint64_t size);
void j716f_battery_static_init(void) __asm__("__GLOBAL__sub_I_J716fBattery.cpp");

char j716f_battery_row[128] = {};
volatile uint32_t j716f_battery_changes = 0;
volatile int j716f_battery_error = 0;
volatile uint32_t j716f_battery_published = 0;
volatile uint32_t j716f_battery_match = 0;
}

namespace {

constexpr uint64_t kSpmiCore          = 0x0C440000ULL;
constexpr uint64_t kSpmiChnls         = 0x0C600000ULL;
constexpr uint64_t kSpmiObsrvr        = 0x0E600000ULL;
constexpr uint64_t kSpmiCnfg          = 0x0C40A000ULL;
constexpr uint32_t kSpmiApidMap       = 0x900u;
constexpr uint32_t kSpmiCnfgOwner     = 0x700u;
constexpr uint32_t kSpmiMaxApids      = 512u;
constexpr uint64_t kSpmiObsApidStride = 0x80ULL;
constexpr uint64_t kSpmiChnlStride    = 0x10000ULL;
constexpr uint32_t kSpmiCmd           = 0x00u;
constexpr uint32_t kSpmiStatus        = 0x08u;
constexpr uint32_t kSpmiWdata0        = 0x10u;
constexpr uint32_t kSpmiRdata0        = 0x18u;
constexpr uint32_t kSpmiPolls         = 100000u;
constexpr uint32_t kPollMs            = 10000u;
constexpr uint32_t kRdyTries          = 100u;
constexpr uint32_t kImaTries          = 8u;

struct BatterySample {
    unsigned percent, stage, charge_enable, wd_cfg, soc_raw, temp_step;
    int voltage_mv, current_ma, temp_centi_c, temp_error;
    bool present, external, charging, full, temp_valid, temp_sram;
};

BatterySample gSample = {};
unsigned gMode = 0;
unsigned gFailures = 0;

volatile uint32_t *gCore = nullptr;
volatile uint32_t *gCnfg = nullptr;
uint32_t gApids = 0;
volatile uint32_t *gFgSoc = nullptr;
volatile uint32_t *gFgInfo = nullptr;
volatile uint32_t *gFgMemIf = nullptr;
volatile uint32_t *gChgr = nullptr;
volatile uint32_t *gBatIf = nullptr;
volatile uint32_t *gUsbIn = nullptr;
volatile uint32_t *gTypeC = nullptr;
volatile uint32_t *gTypeCCh = nullptr;
volatile uint32_t *gDcdc = nullptr;
volatile uint32_t *gDcdcCh = nullptr;
volatile uint32_t *gPmGpio2 = nullptr;
volatile uint32_t *gPmGpio2Ch = nullptr;
volatile bool gPmGpio2BoostOn = false;
volatile uint32_t *gMisc = nullptr;
volatile uint32_t *gFgMemIfCh = nullptr;
volatile uint8_t gLastTypecMisc = 0;
volatile uint8_t gLastTypecSrc = 0;
volatile uint8_t gLastTypecSnk = 0;
volatile uint8_t gLastTypecMode = 0;
volatile uint8_t gSeenTypecMisc = 0;
volatile uint8_t gSeenTypecSrc = 0;
volatile uint8_t gLastDcdcOtgCfg = 0;
volatile uint8_t gLastDcdcCmdOtg = 0;
volatile uint8_t gLastDcdcOtgSts = 0;
volatile uint32_t gLastPmGpio2 = 0;
volatile uint32_t gOtgAttempts = 0;
volatile int gLastOtgRc = 0;
extern "C" volatile uint32_t native_usb_stats[48] __attribute__((weak_import));
extern "C" void j716f_dwc3_sample_host(void) __attribute__((weak_import));

volatile uint32_t *pageOf(uint64_t phys) {
    uint64_t page = ml_io_map(phys & ~0xFFFULL, 0x1000u);
    return page ? reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(page + (phys & 0xFFFu))) : nullptr;
}

int apidOf(uint32_t ppid, uint32_t *apid) {
    int found = -1;
    for (uint32_t i = 0; i < gApids; ++i) {
        const uint32_t map = gCore[(kSpmiApidMap + 4u * i) / 4u];
        if (!map || ((map >> 8) & 0xFFFu) != ppid) continue;
        if (found < 0 || (gCnfg[(kSpmiCnfgOwner + 4u * i) / 4u] & 7u) == 0u) {
            found = static_cast<int>(i);
        }
    }
    if (found < 0) return -1;
    *apid = static_cast<uint32_t>(found);
    return 0;
}

int waitDone(volatile uint32_t *engine) {
    for (uint32_t poll = 0; poll < kSpmiPolls; ++poll) {
        const uint32_t status = engine[kSpmiStatus / 4u];
        if (status & 1u) return (status & 0xEu) ? 2 : 0;
    }
    return 1;
}

int read8(volatile uint32_t *observer, uint8_t address, uint8_t *value) {
    if (!observer) return 3;
    observer[kSpmiCmd / 4u] = (1u << 27) | (static_cast<uint32_t>(address) << 4);
    const int rc = waitDone(observer);
    if (!rc) *value = static_cast<uint8_t>(observer[kSpmiRdata0 / 4u]);
    return rc;
}

int write8(volatile uint32_t *channel, uint8_t address, uint8_t value) {
    if (!channel) return 3;
    channel[kSpmiWdata0 / 4u] = value;
    channel[kSpmiCmd / 4u] = static_cast<uint32_t>(address) << 4;
    return waitDone(channel);
}

int write16(volatile uint32_t *channel, uint8_t address, uint16_t value) {
    if (!channel) return 3;
    channel[kSpmiWdata0 / 4u] = static_cast<uint32_t>(value);
    channel[kSpmiCmd / 4u] = (static_cast<uint32_t>(address) << 4) | 1u;
    return waitDone(channel);
}

int read16(volatile uint32_t *observer, uint8_t address, uint16_t *value) {
    uint8_t bytes[2] = {0, 0};
    int rc = read8(observer, address, &bytes[0]);
    if (!rc) rc = read8(observer, static_cast<uint8_t>(address + 1u), &bytes[1]);
    if (!rc) *value = battery_u16(bytes);
    return rc;
}

int iacsReady(volatile uint32_t *memif) {
    for (unsigned i = 0; i < kRdyTries; ++i) {
        uint8_t status = 0;
        if (read8(memif, BAT_FG_IMA_OPR_STS, &status)) return -1;
        if (status & BAT_FG_IACS_RDY) return 0;
        IOSleep(5);
    }
    return -2;
}

int fgSramRead16(uint16_t word, uint16_t *value, unsigned *step) {
    uint8_t cfg = 0;
    *step = 1;
    if (read8(gFgMemIf, BAT_FG_MEM_INTF_CFG, &cfg)) return -1;
    for (unsigned i = 0; i < kImaTries && (cfg & BAT_FG_MEM_GNT); ++i) {
        IOSleep(4);
        if (read8(gFgMemIf, BAT_FG_MEM_INTF_CFG, &cfg)) return -1;
    }
    if (cfg & BAT_FG_MEM_GNT) { *step = 2; return -2; }
    *step = 3;
    int rc = write8(gFgMemIfCh, BAT_FG_MEM_INTF_CFG, static_cast<uint8_t>(cfg | BAT_FG_MEM_GNT | BAT_FG_MEM_IACS_SLCT));
    uint8_t control = 0;
    if (!rc) rc = read8(gFgMemIf, BAT_FG_IMA_CTL, &control);
    if (!rc) rc = write8(gFgMemIfCh, BAT_FG_IMA_CTL, static_cast<uint8_t>(control & 0x3Fu));
    *step = 4;
    if (!rc) rc = iacsReady(gFgMemIf);
    *step = 5;
    if (!rc) rc = write16(gFgMemIfCh, BAT_FG_ADDR_LSB, word);
    *step = 6;
    if (!rc) rc = iacsReady(gFgMemIf);
    *step = 7;
    uint8_t bytes[2] = {0, 0};
    if (!rc) rc = read8(gFgMemIf, BAT_FG_SRAM_RD_DATA0, &bytes[0]);
    if (!rc) rc = read8(gFgMemIf, static_cast<uint8_t>(BAT_FG_SRAM_RD_DATA0 + 1u), &bytes[1]);
    uint8_t release = 0;
    if (!read8(gFgMemIf, BAT_FG_MEM_INTF_CFG, &release)) {
        (void)write8(gFgMemIfCh, BAT_FG_MEM_INTF_CFG,
                     static_cast<uint8_t>(release & ~(BAT_FG_MEM_GNT | BAT_FG_MEM_IACS_SLCT)));
    }
    if (!rc) *value = battery_u16(bytes);
    return rc;
}

int sampleTemp(BatterySample *s) {
    uint16_t first = 0, second = 0;
    int srma = -1;
    if (gMode == 2u && gFgMemIfCh) {
        srma = fgSramRead16(BAT_FG_TEMP_SRAM_WORD, &first, &s->temp_step);
        if (!srma) {
            unsigned step = 0;
            if (fgSramRead16(BAT_FG_TEMP_SRAM_WORD, &second, &step) || first != second) srma = -3;
        }
        if (!srma) {
            const int centi = battery_temp_millic(first) / 10;
            if (centi >= 500 && centi <= 5500) {
                s->temp_centi_c = centi;
                s->temp_valid = true;
                s->temp_sram = true;
                return 0;
            }
            srma = -7;
        }
    }
    if (read16(gFgInfo, BAT_FG_BATT_TEMP_LSB, &first)) return srma < -1 ? srma : -4;
    if (!first) return srma < -1 ? srma : -6;
    const int centi = battery_temp_millic(first) / 10;
    if (centi <= -4000 || centi >= 12500) return srma < -1 ? srma : -5;
    s->temp_centi_c = centi;
    s->temp_valid = true;
    s->temp_sram = false;
    return 0;
}

int sampleNow(BatterySample *s) {
    uint8_t soc[2] = {0, 0}, stage = 0, enable = 0, usbin = 0, batif = 0, wd = 0;
    uint16_t vbat = 0, vbat_cp = 0, ibat = 0, ibat_cp = 0;
    if (read8(gFgSoc, BAT_FG_MSOC, &soc[0]) || read8(gFgSoc, BAT_FG_MSOC_CP, &soc[1]) || soc[0] != soc[1]) return -1;
    if (read16(gFgInfo, BAT_FG_VBATT_LSB, &vbat) || read16(gFgInfo, BAT_FG_VBATT_LSB_CP, &vbat_cp) || vbat != vbat_cp) return -2;
    if (read16(gFgInfo, BAT_FG_IBATT_LSB, &ibat) || read16(gFgInfo, BAT_FG_IBATT_LSB_CP, &ibat_cp) || ibat != ibat_cp) return -3;
    if (read8(gChgr, BAT_SMB_CHG_STAGE, &stage) || read8(gChgr, BAT_SMB_CHG_ENABLE, &enable)) return -4;
    if (read8(gUsbIn, BAT_SMB_USBIN_RT_STS, &usbin) || read8(gBatIf, BAT_SMB_BATIF_RT_STS, &batif)) return -5;
    if (read8(gMisc, BAT_SMB_WDOG_CFG, &wd)) return -6;

    s->soc_raw = soc[0];
    s->voltage_mv = battery_voltage_uv(vbat) / 1000;
    s->percent = battery_percent_with_voltage_guard(soc[0], s->voltage_mv);
    s->current_ma = -battery_current_ua(ibat) / 1000;
    s->stage = stage & 7u;
    s->charge_enable = enable & 1u;
    s->wd_cfg = wd;
    s->external = (usbin & BAT_SMB_USBIN_PLUGIN) != 0u;
    s->present = (batif & BAT_SMB_BATT_MISSING) == 0u;
    s->charging = battery_charging(s->stage) && s->external;
    s->full = s->stage == BAT_SMB_STAGE_TERMINATE;
    s->temp_valid = false;
    s->temp_sram = false;
    s->temp_step = 0;
    s->temp_error = sampleTemp(s);
    return 0;
}

void formatTemp(int centi, char *text, unsigned capacity) {
    const int absC = centi < 0 ? -centi : centi;
    snprintf(text, capacity, "%s%d.%02dC", centi < 0 ? "-" : "", absC / 100, absC % 100);
}

void publishRow(const BatterySample &s) {
    char temperature[16] = "";
    char source[20] = "";
    if (s.temp_valid) {
        formatTemp(s.temp_centi_c, temperature, sizeof(temperature));
        snprintf(source, sizeof(source), "%s", s.temp_sram ? "sram" : "reg");
    } else {
        snprintf(source, sizeof(source), "ro");
    }
    snprintf(j716f_battery_row, sizeof(j716f_battery_row),
             "%u%%(r%u) %dmV %dmA %s stg%u en%u ext%u bat%u wd53=%02x t:%s%s",
             s.percent, s.soc_raw, s.voltage_mv, s.current_ma,
             s.temp_valid ? temperature : "n/a", s.stage, s.charge_enable,
             s.external ? 1u : 0u, s.present ? 1u : 0u, s.wd_cfg, source,
             s.charging ? " chg" : "");
}

} // namespace

class J716fBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(J716fBattery)
    const OSSymbol *fFullyCharged = nullptr;
    const OSSymbol *fDesignCapacity = nullptr;
    const OSSymbol *fTemperature = nullptr;
    const OSSymbol *fTransport = nullptr;
    const OSSymbol *fType = nullptr;
    bool fPublished = false;
    bool fHasExternal = false;
    bool fExternal = false;

    void setNumber(const OSSymbol *key, long long value) {
        OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(value), 32);
        if (!number) return;
        setPSProperty(key, number);
        number->release();
    }

public:
    bool start(IOService *provider) override {
        if (!IOPMPowerSource::start(provider)) return false;
        fFullyCharged = OSSymbol::withCString("FullyCharged");
        fDesignCapacity = OSSymbol::withCString("DesignCapacity");
        fTemperature = OSSymbol::withCString("Temperature");
        fTransport = OSSymbol::withCString("Internal");
        fType = OSSymbol::withCString("InternalBattery");
        return fFullyCharged && fDesignCapacity && fTemperature && fTransport && fType;
    }

    void stop(IOService *provider) override {
        OSSafeReleaseNULL(fFullyCharged);
        OSSafeReleaseNULL(fDesignCapacity);
        OSSafeReleaseNULL(fTemperature);
        OSSafeReleaseNULL(fTransport);
        OSSafeReleaseNULL(fType);
        IOPMPowerSource::stop(provider);
    }

    void update(const BatterySample &s) {
        setBatteryInstalled(s.present);
        setExternalConnected(s.external);
        setExternalChargeCapable(s.external);
        setIsCharging(s.charging);
        setCurrentCapacity(s.present ? s.percent : 0u);
        setMaxCapacity(100u);
        setVoltage(s.voltage_mv > 0 ? static_cast<unsigned>(s.voltage_mv) : 0u);
        setAmperage(s.current_ma);
        setAtWarnLevel(s.percent <= 20u);
        setAtCriticalLevel(s.percent <= 5u);
        unsigned minutes = BAT_TIME_UNKNOWN;
        const int mag = s.current_ma < 0 ? -s.current_ma : s.current_ma;
        if (s.present && mag > 20) {
            const unsigned long long ma = static_cast<unsigned long long>(mag);
            const unsigned long long cap =
                (s.charging ? (100u - s.percent) : s.percent) * static_cast<unsigned long long>(BAT_DESIGN_MAH) / 100ULL;
            const unsigned long long est = cap * 60ULL / ma;
            if (est < 0x7FFFULL) minutes = static_cast<unsigned>(est);
        }
        setTimeRemaining(static_cast<int>(minutes));
        setNumber(fFullyCharged, s.full ? 1 : 0);
        setNumber(fDesignCapacity, BAT_DESIGN_MAH);
        if (s.temp_valid) setNumber(fTemperature, s.temp_centi_c > 0 ? s.temp_centi_c : 0);
        setPSProperty(fTransport, const_cast<OSSymbol *>(fTransport));
        setPSProperty(fType, const_cast<OSSymbol *>(fType));
        updateStatus();
        if (!fPublished) {
            fPublished = true;
            j716f_battery_published = 1u;
            char temperature[16] = "";
            if (s.temp_valid) formatTemp(s.temp_centi_c, temperature, sizeof(temperature));
            IOLog("[J716F bat] published %u%% %dmV %dmA %s stg=%u%s%s\n",
                  s.percent, s.voltage_mv, s.current_ma,
                  s.temp_valid ? temperature : "n/a", s.stage,
                  s.charging ? " chg" : "", s.external ? " ext" : "");
        }
        if (!fHasExternal || fExternal != s.external) {
            IOPMrootDomain *domain = IOService::getPMRootDomain();
            if (domain) {
                domain->receivePowerNotification(kIOPMSetACAdaptorConnected | (s.external ? kIOPMSetValue : 0u));
            }
            fHasExternal = true;
            fExternal = s.external;
        }
    }
};

OSDefineMetaClassAndStructors(J716fBattery, IOPMPowerSource)

namespace {

J716fBattery *gBattery = nullptr;

int loadClass() {
    static int state = 0;
    if (state) return state > 0 ? 0 : state;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        state = -1;
        return state;
    }
    j716f_battery_static_init();
    state = OSMetaClass::postModLoad(handle) ? -2 : 1;
    return state > 0 ? 0 : state;
}

unsigned verifyMatch(J716fBattery *battery) {
    OSDictionary *matching = IOService::serviceMatching("IOPMPowerSource");
    IOService *found = matching ? IOService::copyMatchingService(matching) : nullptr;
    const unsigned result = found == battery ? 1u : (found ? 2u : 0u);
    if (found) found->release();
    OSSafeReleaseNULL(matching);
    return result;
}

bool attachBattery(const BatterySample &sample) {
    if (loadClass()) return false;
    J716fBattery *battery = new J716fBattery;
    if (!battery) return false;
    if (!battery->init()) {
        battery->release();
        return false;
    }
    IOService *domain = IOService::getPMRootDomain();
    if (!domain || !battery->attach(domain) || !battery->start(domain)) {
        battery->release();
        return false;
    }
    battery->setName("J716fBattery");
    battery->update(sample);
    battery->registerService(kIOServiceSynchronous);
    battery->retain();
    gBattery = battery;
    j716f_battery_match = verifyMatch(battery);
    IOLog("[J716F bat] IOPMPowerSource match=%u\n", j716f_battery_match);
    return true;
}

extern "C" void j716f_dwc3_vbus(int online) __attribute__((weak_import));
extern "C" void j716f_dwc3_role(int role) __attribute__((weak_import));

int pollUsbRole(int *vbusOut) {
    uint8_t usbin = 0, typec = 0, src = 0, snk = 0;
    if (read8(gUsbIn, BAT_SMB_USBIN_RT_STS, &usbin)) return -1;
    if (gTypeC) {
        if (!read8(gTypeC, BAT_SMB_TYPEC_MISC_STS, &typec)) {
            gLastTypecMisc = typec;
            gSeenTypecMisc = static_cast<uint8_t>(gSeenTypecMisc | typec);
        }
        if (!read8(gTypeC, BAT_SMB_TYPEC_SRC_STS, &src)) {
            gLastTypecSrc = src;
            gSeenTypecSrc = static_cast<uint8_t>(gSeenTypecSrc | src);
        }
        if (!read8(gTypeC, BAT_SMB_TYPEC_SNK_STS, &snk)) {
            gLastTypecSnk = snk;
        }
    }
    const int role = battery_usb_role_ex(usbin, typec, src);
    if (vbusOut) *vbusOut = (role == 1) ? 1 : 0;
    return role;
}

void publishUsbDiagProperty() {
    if (!gBattery) return;
    char buf[384];
    const uint32_t s20 = (&native_usb_stats) ? native_usb_stats[20] : 0u;
    const uint32_t s34 = (&native_usb_stats) ? native_usb_stats[34] : 0u;
    const uint32_t s35 = (&native_usb_stats) ? native_usb_stats[35] : 0u;
    const uint32_t s36 = (&native_usb_stats) ? native_usb_stats[36] : 0u;
    const uint32_t s39 = (&native_usb_stats) ? native_usb_stats[39] : 0u;
    const uint32_t s40 = (&native_usb_stats) ? native_usb_stats[40] : 0u;
    const uint32_t s41 = (&native_usb_stats) ? native_usb_stats[41] : 0u;
    const uint32_t s42 = (&native_usb_stats) ? native_usb_stats[42] : 0u;
    const uint32_t s43 = (&native_usb_stats) ? native_usb_stats[43] : 0u;
    const uint32_t s44 = (&native_usb_stats) ? native_usb_stats[44] : 0u;
    const uint32_t irq = (&native_usb_stats) ? native_usb_stats[11] : 0u;
    snprintf(buf, sizeof(buf),
             "misc=%02x/%02x src=%02x/%02x otg=%02x/%02x/sts=%02x(n=%u,rc=%d) g2=%08x "
             "role=%u chg=0x%x xhci=0x%x/0x%x cmd=%08x sts=%08x ps0=%08x/%08x ps1=%08x phy2=%08x irq=%u",
             gLastTypecMisc, gSeenTypecMisc, gLastTypecSrc, gSeenTypecSrc,
             gLastDcdcCmdOtg, gLastDcdcOtgCfg, gLastDcdcOtgSts, gOtgAttempts, gLastOtgRc,
             gLastPmGpio2, s20, s35, s34, s36, s40, s41, s39, s43, s42, s44, irq);
    gBattery->setProperty("J716fUsbDiag", buf);
}

void notifyUsbState(int role, int vbus, int &lastRole, int &lastVbus) {
    if (&j716f_dwc3_role) {
        if (role != lastRole) {
            lastRole = role;
            lastVbus = vbus;
            IOLog("[J716F bat] USB role -> %d (misc=0x%02x src=0x%02x snk=0x%02x)\n",
                  role, gLastTypecMisc, gLastTypecSrc, gLastTypecSnk);
            j716f_dwc3_role(role);
        }
        return;
    }
    if (vbus != lastVbus) {
        lastVbus = vbus;
        if (&j716f_dwc3_vbus) j716f_dwc3_vbus(vbus);
    }
}

void batteryThread(void *, wait_result_t) {
    bool publishFailLogged = false;
    bool first = true;
    int lastVbus = -1;
    int lastRole = -1;
    for (;;) {
        BatterySample sample = {};
        if (sampleNow(&sample)) {
            j716f_battery_error = -1;
            if (!gFailures++) {
                snprintf(j716f_battery_row, sizeof(j716f_battery_row), "no sample (PM8150B FG did not answer)");
                j716f_battery_changes = j716f_battery_changes + 1u;
            }
        } else {
            int vbus = sample.external ? 1 : 0;
            const int role = pollUsbRole(&vbus);
            if (role >= 0) {
                notifyUsbState(role, vbus, lastRole, lastVbus);
            } else if (vbus != lastVbus) {
                lastVbus = vbus;
                if (&j716f_dwc3_vbus) j716f_dwc3_vbus(vbus);
            }
            const bool changed = first || sample.percent != gSample.percent ||
                                 sample.charging != gSample.charging ||
                                 sample.external != gSample.external ||
                                 sample.stage != gSample.stage ||
                                 sample.voltage_mv != gSample.voltage_mv ||
                                 sample.current_ma != gSample.current_ma;
            first = false;
            gSample = sample;
            gFailures = 0;
            j716f_battery_error = 0;
            if (!gBattery && !attachBattery(sample)) {
                j716f_battery_error = -2;
                if (!publishFailLogged) {
                    publishFailLogged = true;
                    IOLog("[J716F bat] publish failed, retrying every %us\n", kPollMs / 1000u);
                }
            } else if (gBattery) {
                gBattery->update(sample);
                publishUsbDiagProperty();
                if (!j716f_battery_match) {
                    const unsigned found = verifyMatch(gBattery);
                    if (found) j716f_battery_match = found;
                }
                publishRow(sample);
                if (changed) j716f_battery_changes = j716f_battery_changes + 1u;
            }
        }
        /* Poll USBIN_RT_STS + TYPE_C_MISC_STATUS every 500ms during the 10s battery interval so
         * Type-C hot-plug (Device <-> Host OTG <-> Detached) reacts within 0.5s with zero SPMI writes. */
        constexpr uint32_t kVbusPollMs = 500u;
        for (uint32_t waited = 0; waited < kPollMs; waited += kVbusPollMs) {
            IOSleep(kVbusPollMs);
            int vbus = 0;
            const int role = pollUsbRole(&vbus);
            if (role == 2) {
                if (&j716f_dwc3_sample_host) j716f_dwc3_sample_host();
                if (gDcdc) {
                    uint8_t osts = 0;
                    if (!read8(gDcdc, 0x0Du, &osts)) gLastDcdcOtgSts = osts;
                }
            }
            if (role >= 0 && (role != lastRole || vbus != lastVbus)) {
                notifyUsbState(role, vbus, lastRole, lastVbus);
                break;
            }
        }
    }
}

int mapHardware() {
    gCore = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(ml_io_map(kSpmiCore, 0x2000u)));
    if (!gCore) return -1;
    gApids = gCore[1] & 0x7FFu;
    if (gCore[0] < 0x50000000u || gCore[0] >= 0x70000000u || !gApids || gApids > kSpmiMaxApids) return -2;
    gCnfg = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(ml_io_map(kSpmiCnfg, 0x1000u)));
    if (!gCnfg) return -3;

    static const struct { uint32_t ppid; volatile uint32_t **observer; } kMap[] = {
        {BAT_PPID_FG_SOC, &gFgSoc},
        {BAT_PPID_FG_INFO, &gFgInfo},
        {BAT_PPID_FG_MEMIF, &gFgMemIf},
        {BAT_PPID_SMB_CHGR, &gChgr},
        {BAT_PPID_SMB_BATIF, &gBatIf},
        {BAT_PPID_SMB_USBIN, &gUsbIn},
        {BAT_PPID_SMB_MISC, &gMisc},
    };
    for (unsigned i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
        uint32_t apid = 0;
        if (apidOf(kMap[i].ppid, &apid)) {
            snprintf(j716f_battery_row, sizeof(j716f_battery_row),
                     "SPMI missing PPID 0x%x (apids=%u)", kMap[i].ppid, gApids);
            j716f_battery_changes = j716f_battery_changes + 1u;
            return -4;
        }
        *kMap[i].observer = pageOf(kSpmiObsrvr + kSpmiObsApidStride * apid);
        if (!*kMap[i].observer) return -5;
    }
    if (gMode == 2u) {
        uint32_t apid = 0;
        if (apidOf(BAT_PPID_FG_MEMIF, &apid)) return -6;
        gFgMemIfCh = pageOf(kSpmiChnls + kSpmiChnlStride * apid);
        if (!gFgMemIfCh) return -7;
    }
    /* Optional Type-C observer+channel (PPID 0x215) and DCDC OTG VBUS boost channel (PPID 0x211). */
    uint32_t typecApid = 0;
    if (!apidOf(BAT_PPID_SMB_TYPEC, &typecApid)) {
        gTypeC = pageOf(kSpmiObsrvr + kSpmiObsApidStride * typecApid);
        const uint32_t tcOwner = gCnfg[(kSpmiCnfgOwner + 4u * typecApid) / 4u] & 7u;
        if (tcOwner == 0u) {
            gTypeCCh = pageOf(kSpmiChnls + kSpmiChnlStride * typecApid);
        }
        uint8_t modeCfg = 0;
        if (gTypeC && !read8(gTypeC, BAT_SMB_TYPEC_MODE_CFG, &modeCfg)) {
            gLastTypecMode = modeCfg;
            /* Ensure Type-C is enabled in DRP (not disabled or forced Sink-only/Source-only by UEFI). */
            const uint8_t forceMask = BAT_SMB_TYPEC_DISABLE_CMD | BAT_SMB_TYPEC_EN_SNK_ONLY | BAT_SMB_TYPEC_EN_SRC_ONLY;
            if (gTypeCCh && (modeCfg & forceMask)) {
                const uint8_t drp = static_cast<uint8_t>(modeCfg & ~forceMask);
                (void)write8(gTypeCCh, BAT_SMB_TYPEC_MODE_CFG, drp);
                (void)read8(gTypeC, BAT_SMB_TYPEC_MODE_CFG, &modeCfg);
                gLastTypecMode = modeCfg;
            }
        }
        IOLog("[J716F bat] TypeC apid=%u owner=%u ch=%s mode_cfg=0x%02x\n",
              typecApid, tcOwner, gTypeCCh ? "ok" : "ro", gLastTypecMode);
    }
    uint32_t dcdcApid = 0;
    if (!apidOf(BAT_PPID_SMB_DCDC, &dcdcApid)) {
        gDcdc = pageOf(kSpmiObsrvr + kSpmiObsApidStride * dcdcApid);
        const uint32_t owner = gCnfg[(kSpmiCnfgOwner + 4u * dcdcApid) / 4u] & 7u;
        if (owner == 0u) {
            gDcdcCh = pageOf(kSpmiChnls + kSpmiChnlStride * dcdcApid);
        }
        uint8_t otgCfg = 0, cmdOtg = 0;
        if (gDcdc) {
            (void)read8(gDcdc, BAT_SMB_DCDC_OTG_CFG, &otgCfg);
            (void)read8(gDcdc, BAT_SMB_DCDC_CMD_OTG, &cmdOtg);
            gLastDcdcOtgCfg = otgCfg;
            gLastDcdcCmdOtg = cmdOtg;
        }
        IOLog("[J716F bat] DCDC apid=%u owner=%u otg_ch=%s otg_cfg=0x%02x cmd_otg=0x%02x\n",
              dcdcApid, owner, gDcdcCh ? "ok" : "ro", gLastDcdcOtgCfg, gLastDcdcCmdOtg);
    }
    /* PM8150B GPIO 2 (PPID 0x2C1 = qcom,boost_en in TB-J716F stock DTB, active-high). */
    uint32_t g2Apid = 0;
    if (!apidOf(BAT_PPID_PM8150B_GPIO2, &g2Apid)) {
        gPmGpio2 = pageOf(kSpmiObsrvr + kSpmiObsApidStride * g2Apid);
        const uint32_t g2Owner = gCnfg[(kSpmiCnfgOwner + 4u * g2Apid) / 4u] & 7u;
        if (g2Owner == 0u) {
            gPmGpio2Ch = pageOf(kSpmiChnls + kSpmiChnlStride * g2Apid);
        }
        if (gPmGpio2) {
            uint8_t st = 0, md = 0, src = 0, en = 0;
            (void)read8(gPmGpio2, 0x08u, &st);
            (void)read8(gPmGpio2, 0x40u, &md);
            (void)read8(gPmGpio2, 0x44u, &src);
            (void)read8(gPmGpio2, 0x46u, &en);
            gLastPmGpio2 = (static_cast<uint32_t>(st) << 24) |
                           (static_cast<uint32_t>(md) << 16) |
                           (static_cast<uint32_t>(src) << 8) | en;
        }
        IOLog("[J716F bat] boost_en(0x2c1) apid=%u owner=%u ch=%s reg=0x%08x\n",
              g2Apid, g2Owner, gPmGpio2Ch ? "ok" : "ro", gLastPmGpio2);
    }
    return 0;
}

bool setPmGpio2Boost(bool high) {
    unsigned allowBoostGpio = 1u;
    PE_parse_boot_argn("j716f-otg-boost-gpio", &allowBoostGpio, sizeof(allowBoostGpio));
    if (!allowBoostGpio || !gPmGpio2Ch) return false;
    int rc = write8(gPmGpio2Ch, 0x40u, 0x01u);                  /* MODE_CTL: digital output */
    if (!rc) rc = write8(gPmGpio2Ch, 0x42u, 0x05u);             /* DIG_PULL_CTL: no pull */
    if (!rc) rc = write8(gPmGpio2Ch, 0x44u, high ? 0x80u : 0u); /* DIG_OUT_SRC_CTL: constant HIGH/LOW */
    if (!rc) rc = write8(gPmGpio2Ch, 0x45u, 0x02u);             /* DIG_OUT_DRV_CTL: CMOS medium */
    if (!rc) rc = write8(gPmGpio2Ch, 0x46u, 0x80u);             /* EN_CTL: enable */
    if (!rc) gPmGpio2BoostOn = high;
    if (gPmGpio2) {
        uint8_t st = 0, md = 0, src = 0, en = 0;
        (void)read8(gPmGpio2, 0x08u, &st);
        (void)read8(gPmGpio2, 0x40u, &md);
        (void)read8(gPmGpio2, 0x44u, &src);
        (void)read8(gPmGpio2, 0x46u, &en);
        gLastPmGpio2 = (static_cast<uint32_t>(st) << 24) |
                       (static_cast<uint32_t>(md) << 16) |
                       (static_cast<uint32_t>(src) << 8) | en;
    }
    return rc == 0;
}

} // namespace

extern "C" bool j716f_pmic_otg_vbus(bool enable) {
    gOtgAttempts = gOtgAttempts + 1u;
    if (!gDcdcCh && !gPmGpio2Ch) {
        gLastOtgRc = -10;
        return false;
    }
    if (enable && gUsbIn) {
        uint8_t usbin = 0, typec = 0, src = 0;
        (void)read8(gUsbIn, BAT_SMB_USBIN_RT_STS, &usbin);
        if (gTypeC) {
            (void)read8(gTypeC, BAT_SMB_TYPEC_MISC_STS, &typec);
            (void)read8(gTypeC, BAT_SMB_TYPEC_SRC_STS, &src);
        }
        /* Never drive 5V OTG boost against an external upstream host/charger VBUS. */
        const bool isSource = ((typec & BAT_SMB_TYPEC_SNK_SRC_MODE) != 0u) ||
                              ((src & (BAT_SMB_TYPEC_SRC_RD_OPEN | BAT_SMB_TYPEC_SRC_RD_RA_VCONN)) != 0u);
        if ((usbin & BAT_SMB_USBIN_PLUGIN) && !isSource) {
            gLastOtgRc = -11;
            IOLog("[J716F bat] OTG VBUS enable blocked (external USBIN present)\n");
            return false;
        }
    }
    if (!enable && gPmGpio2BoostOn) {
        (void)setPmGpio2Boost(false);
    }
    int rc = -10;
    uint8_t rb = 0;
    if (gDcdcCh) {
        if (gDcdc) {
            uint8_t otgCfg = 0;
            if (!read8(gDcdc, BAT_SMB_DCDC_OTG_CFG, &otgCfg)) {
                /* Configure VBUS OTG for software CMD_OTG control (clear OTG_EN_SRC_CFG_BIT). */
                if (otgCfg & BAT_SMB_DCDC_OTG_SRC_HW) {
                    (void)write8(gDcdcCh, BAT_SMB_DCDC_OTG_CFG, static_cast<uint8_t>(otgCfg & ~BAT_SMB_DCDC_OTG_SRC_HW));
                    (void)read8(gDcdc, BAT_SMB_DCDC_OTG_CFG, &otgCfg);
                }
                gLastDcdcOtgCfg = otgCfg;
            }
        }
        const uint8_t want = enable ? BAT_SMB_DCDC_OTG_EN : 0u;
        rc = write8(gDcdcCh, BAT_SMB_DCDC_CMD_OTG, want);
        if (gDcdc) {
            (void)read8(gDcdc, BAT_SMB_DCDC_CMD_OTG, &rb);
            gLastDcdcCmdOtg = rb;
            uint8_t osts = 0;
            if (!read8(gDcdc, 0x0Du, &osts)) gLastDcdcOtgSts = osts;
        }
    }
    bool boostOk = false;
    if (enable) {
        boostOk = setPmGpio2Boost(true);
    }
    gLastOtgRc = (rc == 0) ? 0 : (boostOk ? 0 : rc);
    IOLog("[J716F bat] OTG VBUS %s rc=%d cmd=0x%02x cfg=0x%02x sts=0x%02x g2=0x%08x typec=0x%02x\n",
          enable ? "ON" : "OFF", gLastOtgRc, rb, gLastDcdcOtgCfg, gLastDcdcOtgSts, gLastPmGpio2, gLastTypecMisc);
    return gLastOtgRc == 0;
}

extern "C" uint8_t j716f_pmic_typec_misc(void) {
    if (gTypeC) {
        uint8_t v = 0;
        if (!read8(gTypeC, BAT_SMB_TYPEC_MISC_STS, &v)) gLastTypecMisc = v;
    }
    return gLastTypecMisc;
}

extern "C" void j716f_battery_usb_diag_snapshot(char *out, size_t cap) {
    if (!out || cap == 0) return;
    const uint32_t s20 = (&native_usb_stats) ? native_usb_stats[20] : 0u;
    const uint32_t s34 = (&native_usb_stats) ? native_usb_stats[34] : 0u;
    const uint32_t s35 = (&native_usb_stats) ? native_usb_stats[35] : 0u;
    const uint32_t s36 = (&native_usb_stats) ? native_usb_stats[36] : 0u;
    const uint32_t s39 = (&native_usb_stats) ? native_usb_stats[39] : 0u;
    const uint32_t s40 = (&native_usb_stats) ? native_usb_stats[40] : 0u;
    const uint32_t s41 = (&native_usb_stats) ? native_usb_stats[41] : 0u;
    const uint32_t s42 = (&native_usb_stats) ? native_usb_stats[42] : 0u;
    const uint32_t s43 = (&native_usb_stats) ? native_usb_stats[43] : 0u;
    const uint32_t s44 = (&native_usb_stats) ? native_usb_stats[44] : 0u;
    const uint32_t irq = (&native_usb_stats) ? native_usb_stats[11] : 0u;
    snprintf(out, cap,
             "[usb] USB_DIAG: mode=%02x misc=%02x/%02x src=%02x/%02x snk=%02x otg=%02x/%02x/sts=%02x(n=%u,rc=%d) g2=%08x "
             "role=%u chg=0x%x xhci=0x%x/0x%x cmd=%08x sts=%08x ps0=%08x/%08x ps1=%08x phy2=%08x irq=%u\r\n",
             gLastTypecMode, gLastTypecMisc, gSeenTypecMisc, gLastTypecSrc, gSeenTypecSrc, gLastTypecSnk,
             gLastDcdcCmdOtg, gLastDcdcOtgCfg, gLastDcdcOtgSts, gOtgAttempts, gLastOtgRc,
             gLastPmGpio2, s20, s35, s34, s36, s40, s41, s39, s43, s42, s44, irq);
}

extern "C" void j716f_battery_snapshot(char *out, size_t cap) {
    if (!out || cap == 0) return;
    snprintf(out, cap, "[usb] BATTERY: mode=%u pub=%u match=%u err=%d %s\r\n",
             gMode, j716f_battery_published, j716f_battery_match, j716f_battery_error,
             j716f_battery_row[0] ? j716f_battery_row : "(pending)");
}

extern "C" void j716f_battery_probe(void) {
    static int started = 0;
    unsigned mode = 0;
    if (!PE_parse_boot_argn("j716f-battery", &mode, sizeof(mode)) || !mode || mode > 2u) {
        return;
    }
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    gMode = mode;
    IOLog("[J716F bat] probe mode=%u\n", gMode);
    const int rc = mapHardware();
    if (rc) {
        j716f_battery_error = rc;
        IOLog("[J716F bat] SPMI map failed rc=%d\n", rc);
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(batteryThread, nullptr, &thread) == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
    } else {
        j716f_battery_error = -12;
    }
}
