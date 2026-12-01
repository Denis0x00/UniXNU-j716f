// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-J716F board entry for native AppleUSBXDCI USB device stack (iPadOS 17.7.11 21H461).
// Opt-in via boot-arg usb=1/2/3 OR interactively from COM9 via `usbd kext` / `usbd go`.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *identifier);
extern "C" bool j716f_dwc3_bring_up(void);
extern "C" void j716f_dwc3_publish(void);
extern "C" void j716f_dwc3_diag(bool cycle);
extern "C" bool j716f_dwc3_sample_and_check(void);
extern "C" void j716f_dwc3_stop_and_release(void);
extern "C" void j716f_dwc3_set_host_loaded(int loaded);
extern "C" void j716f_dwc3_static_init(void) __asm__("__GLOBAL__sub_I_J716fQcomDwc3.cpp");
extern "C" void j716f_usb_debug_start_fallback(void) __attribute__((weak_import));
extern "C" volatile uint32_t native_usb_stats[48];

namespace {

volatile int gMetaLoaded = 0;

static int loadKextsAndMeta(char *out, size_t cap) {
    if (__atomic_load_n(&gMetaLoaded, __ATOMIC_ACQUIRE)) {
        if (out && cap) snprintf(out, cap, "[usbd] kext+meta already loaded (xdci=0x%x)\r\n", native_usb_stats[21]);
        return 0;
    }
    const kern_return_t loaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    native_usb_stats[21] = static_cast<uint32_t>(loaded);
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        native_usb_stats[0] = static_cast<uint32_t>(-9);
        IOLog("[J716F usbd] load AppleUSBXDCI failed rc=0x%x\n", static_cast<unsigned>(loaded));
        if (out && cap) snprintf(out, cap, "[usbd] load AppleUSBXDCI failed rc=0x%x\r\n", static_cast<unsigned>(loaded));
        return -9;
    }
    const kern_return_t muxLoaded = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBDeviceMux");
    const kern_return_t xhciLoaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    native_usb_stats[34] = static_cast<uint32_t>(xhciLoaded);
    const bool xhciOk = (xhciLoaded == kOSReturnSuccess || xhciLoaded == kOSKextReturnStartStopError);
    j716f_dwc3_set_host_loaded(xhciOk ? 1 : 0);
    IOLog("[J716F usbd] kext load xdci=0x%x mux=0x%x xhci=0x%x\n",
          static_cast<unsigned>(loaded), static_cast<unsigned>(muxLoaded), static_cast<unsigned>(xhciLoaded));

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        native_usb_stats[0] = static_cast<uint32_t>(-10);
        IOLog("[J716F usbd] preModLoad failed\n");
        if (out && cap) snprintf(out, cap, "[usbd] preModLoad failed\r\n");
        return -10;
    }
    j716f_dwc3_static_init();
    const OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        native_usb_stats[0] = static_cast<uint32_t>(-11);
        IOLog("[J716F usbd] postModLoad failed rc=0x%x\n", static_cast<unsigned>(postRc));
        if (out && cap) snprintf(out, cap, "[usbd] postModLoad failed rc=0x%x\r\n", static_cast<unsigned>(postRc));
        return -11;
    }
    __atomic_store_n(&gMetaLoaded, 1, __ATOMIC_RELEASE);
    if (out && cap) {
        snprintf(out, cap, "[usbd] kext+meta loaded OK xdci=0x%x mux=0x%x\r\n",
                 static_cast<unsigned>(loaded), static_cast<unsigned>(muxLoaded));
    }
    return 0;
}

static bool runNativeUsbWithWatch(unsigned fallbackSec) {
    if (!j716f_dwc3_bring_up()) {
        IOLog("[J716F usbd] hardware bring-up failed stage=%d\n", static_cast<int>(native_usb_stats[0]));
        return false;
    }
    if (loadKextsAndMeta(nullptr, 0) != 0) {
        return false;
    }
    j716f_dwc3_publish();
    if (static_cast<int>(native_usb_stats[0]) < 12) {
        IOLog("[J716F usbd] publish incomplete stage=%d\n", static_cast<int>(native_usb_stats[0]));
        return false;
    }
    if (!fallbackSec) return true;

    for (unsigned s = 0; s < fallbackSec; ++s) {
        IOSleep(1000);
        const bool ok = j716f_dwc3_sample_and_check();
        if ((s % 5u) == 0u || ok) {
            IOLog("[J716F usbd] watch t=%u/%us irq=%u pwr=%u/%u DSTS=0x%08x DALEPENA=0x%08x GEVNT=%u SGFSR=0x%x CBFSR=0x%x\n",
                  s + 1u, fallbackSec, native_usb_stats[11], native_usb_stats[12], native_usb_stats[13],
                  native_usb_stats[26], native_usb_stats[27], native_usb_stats[28],
                  native_usb_stats[25], native_usb_stats[30]);
        }
        if (ok) {
            IOLog("[J716F usbd] host enumerated AppleUSBXDCI at t=%us!\n", s + 1u);
            return true;
        }
    }
    IOLog("[J716F usbd] watch timeout (%us) without host config; rolling back\n", fallbackSec);
    return false;
}

static void nativeUsbWorker(void *, wait_result_t) {
    /* Wait until touch/WCN/GPU/Display early boot probes (TCS 0 + core kexts) finish. */
    IOSleep(12000);
    unsigned mode = 0;
    PE_parse_boot_argn("usb", &mode, sizeof(mode));
    const unsigned watchSec = (mode == 2u) ? 35u : 0u;
    const bool ok = runNativeUsbWithWatch(watchSec);
    if (!ok && mode == 2u) {
        j716f_dwc3_stop_and_release();
        if (&j716f_usb_debug_start_fallback) {
            j716f_usb_debug_start_fallback();
        }
        thread_terminate(current_thread());
        return;
    }
    if (ok && (mode == 2u || mode == 3u)) {
        j716f_dwc3_diag(mode == 3u);
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" int j716f_native_usb_load_kexts(char *out, size_t cap) {
    return loadKextsAndMeta(out, cap);
}

extern "C" bool j716f_native_usb_run_interactive(unsigned fallbackSec) {
    const bool ok = runNativeUsbWithWatch(fallbackSec);
    if (!ok) {
        j716f_dwc3_stop_and_release();
    }
    return ok;
}

extern "C" void j716f_native_usb_probe(void) {
    static int started = 0;
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usb", &enabled, sizeof(enabled)) || !enabled) {
        return;
    }
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    IOLog("[J716F usbd] native AppleUSBXDCI probe scheduled (usb=%u)\n", enabled);
    thread_t thread = nullptr;
    if (kernel_thread_start(nativeUsbWorker, nullptr, &thread) == KERN_SUCCESS && thread) {
        thread_deallocate(thread);
    }
}
