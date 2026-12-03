// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB-J716F board probe for unmodified upstream ShengHidInput (NativeHidInput.cpp).
// Loads IOHIDFamily + IOHIDEventDriver, registers NativeHidInput via late-init staging,
// and publishes Built-In/DisplayIntegrated/Digitizer properties for backboardd.
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void j716f_hid_static_init(void) __asm__("__GLOBAL__sub_I_NativeHidInput.cpp");
extern "C" IOService *native_hid_input_allocate(void);
extern "C" IOService *native_hid_touch_allocate(void);
extern "C" IOService *native_hid_sensor_allocate(void);
extern "C" IOService *native_hid_gyro_allocate(void);
extern "C" IOService *native_hid_orient_allocate(void);
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *identifier);
extern "C" volatile uint32_t j716f_legacy_transfer_calls;
extern "C" volatile uint32_t native_sensor_dispatch_stats[4] __attribute__((weak_import));
extern "C" void proc_name(int pid, char *buf, int size);

extern "C" {
volatile uint32_t j716f_hid_stage = 0;
volatile uint32_t j716f_hid_resource_found = 0;
volatile int j716f_hid_load_status = -1;
volatile int j716f_hid_driver_load_status = -1;
volatile int j716f_hid_meta_status = -1;
volatile uint64_t j716f_hid_object = 0;
volatile uint64_t j716f_hid_sensor_object = 0;
volatile uint64_t j716f_hid_gyro_object = 0;
volatile uint64_t j716f_hid_orient_object = 0;
volatile uint32_t j716f_hid_events[8] = {};
volatile int j716f_hid_results[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
volatile uint32_t j716f_hid_sensor_diag[5] = {}; // [0] opened, [1] ReportInterval, [2] EnqueueEventCount, [3] PrimaryUsagePage, [4] PrimaryUsage

static unsigned g_auto_configured = 0;
static unsigned g_auto_first = 0;
static unsigned g_auto_count = 1;
static unsigned g_auto_interval = 20;
static unsigned g_auto_sent = 0;
static uint64_t g_auto_next = 0;
static uint64_t g_auto_freq = 0;

static uint64_t counterNow(void) {
  uint64_t v = 0;
  __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v));
  return v;
}

bool native_hid_input_requested(void) {
  if (j716f_legacy_transfer_calls < 2) return false;
  if (!g_auto_configured) {
    g_auto_configured = 1;
    g_auto_first = 0;
    g_auto_count = 1;
    g_auto_interval = 20;
    PE_parse_boot_argn("offline-hid-auto-home", &g_auto_first, sizeof(g_auto_first));
    PE_parse_boot_argn("offline-hid-auto-home-count", &g_auto_count, sizeof(g_auto_count));
    PE_parse_boot_argn("offline-hid-auto-home-interval", &g_auto_interval, sizeof(g_auto_interval));
    if (g_auto_count > 8) g_auto_count = 8;
    if (g_auto_interval < 5) g_auto_interval = 5;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(g_auto_freq));
    if (g_auto_first && g_auto_freq) {
      g_auto_next = counterNow() + static_cast<uint64_t>(g_auto_first) * g_auto_freq;
    }
  }
  if (g_auto_first && g_auto_freq && g_auto_sent < g_auto_count && counterNow() >= g_auto_next) {
    ++g_auto_sent;
    g_auto_next += static_cast<uint64_t>(g_auto_interval) * g_auto_freq;
    return true;
  }
  return false;
}

static IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
  if (!depth || !parent) return nullptr;
  OSIterator *it = parent->getChildIterator(gIOServicePlane);
  if (!it) return nullptr;
  IORegistryEntry *found = nullptr;
  while (OSObject *child = it->getNextObject()) {
    IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
    if (!entry) continue;
    if (entry->metaCast("IOHIDEventDriver")) {
      found = entry;
      break;
    }
    if ((found = findEventDriver(entry, depth - 1))) break;
  }
  it->release();
  return found;
}

static uint32_t readU32Prop(IORegistryEntry *e, const char *key) {
  if (!e || !key) return 0u;
  OSObject *obj = e->copyProperty(key);
  if (!obj) return 0u;
  uint32_t val = 0u;
  if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
    val = num->unsigned32BitValue();
  } else if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
    val = b->isTrue() ? 1u : 0u;
  }
  obj->release();
  return val;
}

__attribute__((noinline)) void native_hid_live_checkpoint(IOService *device) {
  if (!device) return;
  if (IORegistryEntry *driver = findEventDriver(device, 4)) {
    static IORegistryEntry *published_for = nullptr;
    static IORegistryEntry *published_sensor_for = nullptr;
    static IORegistryEntry *published_gyro_for = nullptr;
    static IORegistryEntry *published_orient_for = nullptr;
    if (device->getProperty("DisplayIntegrated") && published_for != driver) {
      published_for = driver;
      driver->setProperty("Built-In", kOSBooleanTrue);
      driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
      driver->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
      driver->setProperty("PrimaryUsage", static_cast<unsigned long long>(4), 32);
      if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
        iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        iface->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
        iface->setProperty("PrimaryUsage", static_cast<unsigned long long>(4), 32);
      }
      IOLog("[J716F hid] IOHIDEventDriver bound with Built-In Digitizer properties\n");
    } else if (device->getProperty("SlpiMotionSensor")) {
      if (published_sensor_for != driver) {
        published_sensor_for = driver;
        driver->setProperty("Built-In", kOSBooleanTrue);
        if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
          iface->setProperty("Built-In", kOSBooleanTrue);
        }
        IOLog("[J716F hid] IOHIDEventDriver bound for Built-In SLPI Accelerometer\n");
      }
      j716f_hid_sensor_diag[0] = readU32Prop(driver, "DeviceOpenedByEventSystem");
      j716f_hid_sensor_diag[1] = readU32Prop(driver, "ReportInterval");
      j716f_hid_sensor_diag[2] = readU32Prop(driver, "EnqueueEventCount");
      j716f_hid_sensor_diag[3] = readU32Prop(driver, "PrimaryUsagePage");
      j716f_hid_sensor_diag[4] = readU32Prop(driver, "PrimaryUsage");
    } else if (device->getProperty("SlpiGyroSensor") && published_gyro_for != driver) {
      published_gyro_for = driver;
      driver->setProperty("Built-In", kOSBooleanTrue);
      if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
      }
      IOLog("[J716F hid] IOHIDEventDriver bound for Built-In SLPI Gyroscope\n");
    } else if (device->getProperty("SlpiOrientSensor") && published_orient_for != driver) {
      published_orient_for = driver;
      driver->setProperty("Built-In", kOSBooleanTrue);
      if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
      }
      IOLog("[J716F hid] IOHIDEventDriver bound for Built-In SLPI Orientation (0x20/0x8A)\n");
    }
  }
}

void native_hid_input_observed(unsigned event, int result) {
  if (event < 8) {
    const uint32_t prev = j716f_hid_events[event];
    j716f_hid_events[event] = prev + 1U;
    j716f_hid_results[event] = result;
    if ((event == 4 || event == 6) && prev < 3) {
      IOLog("[J716F hid] report event=%u count=%u status=0x%x\n",
            event, prev + 1U, static_cast<unsigned>(result));
    }
  }
}

void j716f_hid_input_probe(void) {
  unsigned enabled = 0;
  if (!PE_parse_boot_argn("offline-hid-input", &enabled, sizeof(enabled)) || enabled != 1) {
    return;
  }
  if (j716f_hid_stage != 0) return;
  j716f_hid_stage = 1;

  j716f_hid_load_status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
  if (j716f_hid_load_status == kOSReturnSuccess) {
    j716f_hid_driver_load_status = OSKext::loadKextWithIdentifier(
        "com.apple.iokit.IOHIDEventDriver", true, false,
        kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
  }
  j716f_hid_stage = 2;

  uint32_t hid_dev_size = 0;
  if (const OSSymbol *sym = OSSymbol::withCString("IOHIDDevice")) {
    if (const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym)) {
      hid_dev_size = meta->getClassSize();
    }
    sym->release();
  }

  if (j716f_hid_load_status != kOSReturnSuccess) {
    IOLog("[J716F hid] IOHIDFamily load failed rc=0x%x\n",
          static_cast<unsigned>(j716f_hid_load_status));
    return;
  }

  OSDictionary *match = IOService::serviceMatching("IOHIDResource");
  IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
  j716f_hid_resource_found = resource != nullptr ? 1U : 0U;

  unsigned send_home = 0;
  PE_parse_boot_argn("offline-hid-home", &send_home, sizeof(send_home));
  if (resource && send_home == 1 && hid_dev_size == 208) {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) {
      j716f_hid_static_init();
      j716f_hid_meta_status = OSMetaClass::postModLoad(handle);
      if (j716f_hid_meta_status == kOSReturnSuccess) {
        IOService *device = native_hid_input_allocate();
        j716f_hid_object = reinterpret_cast<uintptr_t>(device);
        const bool valid = device && device->metaCast("IOHIDDevice") && device->init();
        native_hid_input_observed(0, valid ? 0 : kIOReturnError);
        const bool attached = valid && device->attach(resource);
        native_hid_input_observed(1, attached ? 0 : kIOReturnError);
        const bool started = attached && device->start(resource);
        if (!started) {
          native_hid_input_observed(7, kIOReturnError);
          if (attached) device->detach(resource);
          OSSafeReleaseNULL(device);
          j716f_hid_object = 0;
          IOLog("[J716F hid] NativeHidInput start failed (valid=%u att=%u)\n",
                unsigned(valid), unsigned(attached));
        } else {
          IOLog("[J716F hid] NativeHidInput published (drv_rc=0x%x dev_sz=%u)\n",
                static_cast<unsigned>(j716f_hid_driver_load_status), hid_dev_size);
          /* Register dedicated Built-In SLPI Accelerometer (0xFF00/3) and Gyroscope (0xFF00/9) HID devices. */
          IOService *sensorDev = native_hid_sensor_allocate();
          const bool sValid = sensorDev && sensorDev->metaCast("IOHIDDevice") && sensorDev->init();
          const bool sAtt = sValid && sensorDev->attach(resource);
          const bool sStarted = sAtt && sensorDev->start(resource);
          if (!sStarted) {
            if (sAtt) sensorDev->detach(resource);
            OSSafeReleaseNULL(sensorDev);
            IOLog("[J716F hid] SLPI Accelerometer HID start failed (v=%u a=%u)\n",
                  unsigned(sValid), unsigned(sAtt));
          } else {
            j716f_hid_sensor_object = reinterpret_cast<uintptr_t>(sensorDev);
            IOLog("[J716F hid] SLPI Accelerometer HID published\n");
          }
          IOService *gyroDev = native_hid_gyro_allocate();
          const bool gValid = gyroDev && gyroDev->metaCast("IOHIDDevice") && gyroDev->init();
          const bool gAtt = gValid && gyroDev->attach(resource);
          const bool gStarted = gAtt && gyroDev->start(resource);
          if (!gStarted) {
            if (gAtt) gyroDev->detach(resource);
            OSSafeReleaseNULL(gyroDev);
            IOLog("[J716F hid] SLPI Gyroscope HID start failed (v=%u a=%u)\n",
                  unsigned(gValid), unsigned(gAtt));
          } else {
            j716f_hid_gyro_object = reinterpret_cast<uintptr_t>(gyroDev);
            IOLog("[J716F hid] SLPI Gyroscope HID published\n");
          }
          /* Ensure kernel IOHIDEventDriver (not DriverKit AppleUserHIDEventDriver) binds
           * to our Built-In 0x20/0x8A Orientation HID interface. */
          if (gIOCatalogue) {
            OSDictionary *pers = OSDictionary::withCapacity(6);
            OSDictionary *pm = OSDictionary::withCapacity(1);
            OSString *bid = OSString::withCString("com.apple.iokit.IOHIDFamily");
            OSString *cls = OSString::withCString("IOHIDEventDriver");
            OSString *prov = OSString::withCString("IOHIDInterface");
            OSString *prod = OSString::withCString("TB-J716F SLPI Orientation");
            OSNumber *score = OSNumber::withNumber(1000000ULL, 32);
            OSArray *arr = OSArray::withCapacity(1);
            if (pers && pm && bid && cls && prov && prod && score && arr) {
              pm->setObject("Product", prod);
              pers->setObject("CFBundleIdentifier", bid);
              pers->setObject("IOClass", cls);
              pers->setObject("IOProviderClass", prov);
              pers->setObject("IOProbeScore", score);
              pers->setObject("IOMatchDefer", kOSBooleanTrue);
              pers->setObject("IOPropertyMatch", pm);
              arr->setObject(pers);
              const bool added = gIOCatalogue->addDrivers(arr, false);
              IOLog("[J716F hid] registered kernel IOHIDEventDriver personality for SLPI Orientation (added=%u)\n",
                    unsigned(added));
            }
            OSSafeReleaseNULL(arr);
            OSSafeReleaseNULL(score);
            OSSafeReleaseNULL(prod);
            OSSafeReleaseNULL(prov);
            OSSafeReleaseNULL(cls);
            OSSafeReleaseNULL(bid);
            OSSafeReleaseNULL(pm);
            OSSafeReleaseNULL(pers);
          }
          IOService *orientDev = native_hid_orient_allocate();
          const bool oValid = orientDev && orientDev->metaCast("IOHIDDevice") && orientDev->init();
          const bool oAtt = oValid && orientDev->attach(resource);
          const bool oStarted = oAtt && orientDev->start(resource);
          if (!oStarted) {
            if (oAtt) orientDev->detach(resource);
            OSSafeReleaseNULL(orientDev);
            IOLog("[J716F hid] SLPI Orientation HID start failed (v=%u a=%u)\n",
                  unsigned(oValid), unsigned(oAtt));
          } else {
            j716f_hid_orient_object = reinterpret_cast<uintptr_t>(orientDev);
            IOLog("[J716F hid] SLPI Orientation HID published\n");
          }
        }
      } else {
        IOLog("[J716F hid] postModLoad failed rc=%d\n", j716f_hid_meta_status);
      }
    }
  } else {
    IOLog("[J716F hid] skipped res=%u home=%u dev_sz=%u\n",
          j716f_hid_resource_found, send_home, hid_dev_size);
  }
  OSSafeReleaseNULL(resource);
  OSSafeReleaseNULL(match);
  j716f_hid_stage = 3;
}

static uint64_t readU64Prop(IORegistryEntry *e, const char *key) {
  if (!e || !key) return 0ULL;
  OSObject *obj = e->copyProperty(key);
  if (!obj) return 0ULL;
  uint64_t val = 0ULL;
  if (OSNumber *num = OSDynamicCast(OSNumber, obj)) val = num->unsigned64BitValue();
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) val = b->isTrue() ? 1ULL : 0ULL;
  obj->release();
  return val;
}

static int dumpHidDev(char *out, size_t cap, const char *label, IOService *dev) {
  if (!dev) return snprintf(out, cap, "[usb] HID(%s): null\r\n", label);
  IORegistryEntry *drv = findEventDriver(dev, 4);
  if (!drv) return snprintf(out, cap, "[usb] HID(%s): no IOHIDEventDriver\r\n", label);
  IORegistryEntry *iface = drv->getParentEntry(gIOServicePlane);

  const uint32_t pup = readU32Prop(drv, "PrimaryUsagePage");
  const uint32_t pu  = readU32Prop(drv, "PrimaryUsage");
  const uint32_t bi  = readU32Prop(drv, "Built-In");
  const uint32_t opD = readU32Prop(dev, "DeviceOpenedByEventSystem");
  const uint32_t opI = readU32Prop(iface, "DeviceOpenedByEventSystem");
  const uint32_t opE = readU32Prop(drv, "DeviceOpenedByEventSystem");
  const uint32_t ri  = readU32Prop(drv, "ReportInterval");
  const uint32_t hr  = readU32Prop(dev, "HandleReportCount");
  const uint32_t hasAcc = drv->getProperty("Accel") ? 1u : 0u;
  const uint32_t hasGyr = drv->getProperty("Gyro") ? 1u : 0u;
  const uint32_t hasOri = drv->getProperty("DeviceOrientation") ? 1u : 0u;
  const uint64_t mask = readU64Prop(drv, "HIDEventServiceProperties");
  const uint64_t smask = readU64Prop(drv, "SupportedEventMask");

  const char *dcls = drv->getMetaClass() ? drv->getMetaClass()->getClassName() : "?";
  int pos = snprintf(
      out, cap,
      "[usb] HID(%s): cls=%s up=0x%x/%u bi=%u open=(d=%u,i=%u,e=%u) ri=%u hr=%u acc=%u gyr=%u ori=%u mask=0x%llx sm=0x%llx\r\n",
      label, dcls, pup, pu, bi, opD, opI, opE, ri, hr, hasAcc, hasGyr, hasOri,
      static_cast<unsigned long long>(mask), static_cast<unsigned long long>(smask));

  if (OSIterator *it = drv->getChildIterator(gIOServicePlane)) {
    unsigned idx = 0;
    while (OSObject *c = it->getNextObject()) {
      IORegistryEntry *ce = OSDynamicCast(IORegistryEntry, c);
      if (!ce) continue;
      const char *cname = ce->getMetaClass() ? ce->getMetaClass()->getClassName() : "?";
      const uint32_t enq = readU32Prop(ce, "EnqueueEventCount");
      const uint32_t drp = readU32Prop(ce, "DroppedEventCount");
      const uint32_t let = readU32Prop(ce, "LastEventType");
      if (pos > 0 && static_cast<size_t>(pos) + 120u < cap) {
        pos += snprintf(out + pos, cap - static_cast<size_t>(pos),
                        "[usb]   child[%u]: %s enq=%u drop=%u lastType=%u\r\n",
                        idx, cname, enq, drp, let);
      }
      ++idx;
    }
    it->release();
  }
  return pos;
}

void j716f_hid_diag_snapshot(char *out, size_t cap) {
  if (!out || cap < 64u) return;
  size_t off = 0u;
  int n = dumpHidDev(out, cap, "main",
                     reinterpret_cast<IOService *>(static_cast<uintptr_t>(j716f_hid_object)));
  if (n > 0) off += static_cast<size_t>(n);
  if (off + 64u < cap) {
    n = dumpHidDev(out + off, cap - off, "accel",
                   reinterpret_cast<IOService *>(static_cast<uintptr_t>(j716f_hid_sensor_object)));
    if (n > 0) off += static_cast<size_t>(n);
  }
  if (off + 64u < cap) {
    n = dumpHidDev(out + off, cap - off, "gyro",
                   reinterpret_cast<IOService *>(static_cast<uintptr_t>(j716f_hid_gyro_object)));
    if (n > 0) off += static_cast<size_t>(n);
  }
  if (off + 64u < cap) {
    n = dumpHidDev(out + off, cap - off, "orient",
                   reinterpret_cast<IOService *>(static_cast<uintptr_t>(j716f_hid_orient_object)));
    if (n > 0) off += static_cast<size_t>(n);
  }
  if (off + 96u < cap) {
    uint32_t d0 = 0, d1 = 0, d2 = 0, d3 = 0;
    if (native_sensor_dispatch_stats) {
      d0 = native_sensor_dispatch_stats[0];
      d1 = native_sensor_dispatch_stats[1];
      d2 = native_sensor_dispatch_stats[2];
      d3 = native_sensor_dispatch_stats[3];
    }
    int locdPid = -1, bbdPid = -1, sbPid = -1;
    char pname[32];
    for (int pid = 1; pid <= 512; ++pid) {
      pname[0] = '\0';
      proc_name(pid, pname, static_cast<int>(sizeof(pname)));
      if (pname[0] == '\0') continue;
      if (strcmp(pname, "locationd") == 0) locdPid = pid;
      else if (strcmp(pname, "backboardd") == 0) bbdPid = pid;
      else if (strcmp(pname, "SpringBoard") == 0) sbPid = pid;
    }
    (void)snprintf(out + off, cap - off,
                   "[usb] HID(disp): non_dig=%u acc=%u gyr=%u ori=%u pids=(locd=%d bbd=%d sb=%d)\r\n",
                   d0, d1, d2, d3, locdPid, bbdPid, sbPid);
  }
}
}
