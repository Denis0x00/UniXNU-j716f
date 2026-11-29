// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOKit service ("J716fAudio") and IOUserClient ("J716fAudioUserClient") for iPadOS 17
// CoreAudio AudioServerPlugIn (hal/J716fAudioPlugIn.c).
// Compiled with late-init __mod_init_func stripping; J716fAdspProbe.cpp registers its
// OSMetaClass via preModLoad / __GLOBAL__sub_I_J716fAudioService.cpp / postModLoad and
// calls j716f_audio_service_start() once ADSP + 4x CS35L41 are ready.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include "J716fAudioAbi.h"

extern "C" IOBufferMemoryDescriptor *j716f_audio_memory(uint32_t type);
extern "C" int j716f_audio_request(uint32_t selector);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t pmap_find_pa(void *pmap, uint64_t va);

// [0] state (1 published, <0 fail), [1] opens, [2] closes, [3] requests,
// [4] refused, [5] memory maps, [6] clock ok/err, [7] peak
extern "C" { volatile int32_t j716f_audio_service_stats[8] = {}; }
extern "C" { volatile uint64_t j716f_audio_clock_stats[4] = {}; }

// CoreAudio assumes Apple's 24 MHz mach_absolute_time clock; SM8250 runs at 19.2 MHz.
// Patch the 24000000.0 double constant in CoreAudio's dyld shared cache page once so
// audiomxd/mediaserverd pace IO cycles at true 19.2 MHz without 25% drift/stutter.
static IOReturn setHostClock(task_t task, uint64_t address) {
    constexpr uint64_t kApple24MhzBits = 0x4176E36000000000ULL; /* 24000000.0 */
    j716f_audio_clock_stats[1] = address;
    j716f_audio_clock_stats[2] = 0;
    j716f_audio_clock_stats[3] = 0;
    j716f_audio_clock_stats[0] = 1;
    if ((address & 7u) || address < 0x180000000ULL || address >= 0x400000000ULL) {
        return kIOReturnBadArgument;
    }
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, 8, kIODirectionOut, task);
    if (!memory) return kIOReturnNoMemory;
    j716f_audio_clock_stats[0] = 2;
    IOReturn r = memory->prepare();
    if (r != kIOReturnSuccess) {
        memory->release();
        return r;
    }
    uint64_t seen = 0;
    j716f_audio_clock_stats[0] = 3;
    r = copyin(address, &seen, 8) ? kIOReturnNotReadable : kIOReturnNoResources;
    j716f_audio_clock_stats[3] = seen;
    const uint64_t pa = (r == kIOReturnNoResources) ? pmap_find_pa(get_task_pmap(task), address) : 0ULL;
    j716f_audio_clock_stats[2] = pa;
    if (pa) {
        j716f_audio_clock_stats[0] = 4;
        volatile uint64_t *value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
        mach_timebase_info_data_t tb = {};
        clock_timebase_info(&tb);
        const uint64_t hz = (1000000000ULL * tb.denom) / tb.numer;
        const unsigned top = 63u - static_cast<unsigned>(__builtin_clzll(hz));
        const uint64_t bits = (static_cast<uint64_t>(1023u + top) << 52) |
                              ((hz << (52u - top)) & ((1ULL << 52) - 1ULL));
        r = kIOReturnUnsupported;
        if (*value == seen && (seen == kApple24MhzBits || seen == bits)) {
            j716f_audio_clock_stats[0] = 5;
            *value = bits;
            __asm__ volatile("dsb sy" ::: "memory");
            j716f_audio_clock_stats[0] = 0;
            j716f_audio_service_stats[6] = 1;
            r = kIOReturnSuccess;
        }
    }
    memory->complete();
    memory->release();
    return r;
}

class J716fAudio : public IOService {
    OSDeclareDefaultStructors(J716fAudio)
public:
    bool startAudio() {
        setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
        setProperty("IOUserClientClass", "J716fAudioUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(J716fAudio, IOService)

class J716fAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(J716fAudioUserClient)
    task_t owner = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        owner = task;
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(J716fAudio, provider) || !IOUserClient::start(provider)) return false;
        j716f_audio_service_stats[1] = j716f_audio_service_stats[1] + 1;
        return true;
    }
    IOReturn clientClose() override {
        (void)j716f_audio_request(J716fAudioStopOutput);
        (void)j716f_audio_request(J716fAudioStopInput);
        j716f_audio_service_stats[2] = j716f_audio_service_stats[2] + 1;
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = j716f_audio_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m; /* caller consumes retained reference */
        j716f_audio_service_stats[5] = j716f_audio_service_stats[5] + 1;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override {
        (void)dispatch;
        (void)target;
        (void)reference;
        if (selector == J716fAudioSetHostClock && args->scalarInputCount == 1u && !args->structureInputSize) {
            return setHostClock(owner, args->scalarInput[0]);
        }
        if (selector > J716fAudioStopInput || args->scalarInputCount || args->structureInputSize) {
            return kIOReturnBadArgument;
        }
        j716f_audio_service_stats[3] = j716f_audio_service_stats[3] + 1;
        if (j716f_audio_request(selector) != 0) {
            j716f_audio_service_stats[4] = j716f_audio_service_stats[4] + 1;
            return kIOReturnNotReady;
        }
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(J716fAudioUserClient, IOUserClient)

extern "C" void j716f_audio_service_start(void) {
    J716fAudio *audio = OSTypeAlloc(J716fAudio);
    if (!audio || !audio->init() || !audio->attach(IOService::getPlatform())) {
        if (audio) audio->release();
        j716f_audio_service_stats[0] = -1;
        return;
    }
    if (!audio->start(IOService::getPlatform()) || !audio->startAudio()) {
        j716f_audio_service_stats[0] = -2;
        audio->detach(IOService::getPlatform());
        audio->release();
        return;
    }
    j716f_audio_service_stats[0] = 1;
    audio->release(); /* platform attachment holds the reference */
}
