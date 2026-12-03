// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stage D1/D2 ADSP (LPASS) + 4x Cirrus Logic CS35L41 + Primary MI2S QDSP6 APR v2
// bring-up driver for Lenovo Xiaoxin Pad Pro 2021 (TB-J716F, SM8250-AC).
//
// Strictly opt-in:
//   - Boot-arg j716f-adsp=1: read-only survey (SMEM/SMP2P/QMP/RSC/LUN4 FAT16/CS35L41 I2C).
//   - Boot-arg j716f-adsp=2: boot ADSP from UFS LUN4 modem_a:/image/adsp.mdt+.bNN via TZ PAS 1,
//                            bring up SMP2P + GLINK + open "apr_audio_svc".
//   - Boot-arg j716f-audio=1: also probe & initialize 4x CS35L41 over i2c@990000.
//   - Boot-arg j716f-audio=2: also play a safe 1.5s stereo test tone (440 Hz L / 554 Hz R).
//   - Interactive COM9 commands: adsp, adsp.survey, adsp.boot, audio.amp, audio.tone.

#include "J716fAudioAbi.h"
#include "J716fAudioBoard.h"
#include "J716fCs35l41.h"
#include "J716fFat16.h"
#include "J716fQ6Apr.h"
#include "J716fQcomRpmh.h"
#include "J716fSmmuBypass.h"

extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
}

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern void j716f_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_J716fAudioService.cpp");
extern void j716f_audio_service_start(void);
extern volatile int32_t j716f_audio_service_stats[8];
extern volatile uint64_t j716f_audio_clock_stats[4];
extern int j716f_ufs_read_lun4(uint64_t lba4k, uint32_t count4k, uint8_t *dst)
    __attribute__((weak_import));
extern int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *)
    __attribute__((weak_import));
extern void j716f_slpi_on_ipcc(uint32_t ipcc_id) __attribute__((weak_import));
}

namespace {

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
};

bool mapWindow(Window &w, uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    if (w.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return false;
    w.map = mem->map(kIOMapAnywhere | cache);
    mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void unmapWindow(Window &w) {
    if (w.map) w.map->release();
    w.map = nullptr;
    w.va = nullptr;
}

inline uint32_t rd32(const Window &w, uint64_t off) {
    return *reinterpret_cast<volatile uint32_t *>(w.va + off);
}

inline void wr32(const Window &w, uint64_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void cacheRange(const void *start, size_t len, int op) { // 0 clean, 1 clean+inval, 2 inval
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + len;
    for (; a < end; a += line) {
        if (op == 0)      __asm__ volatile("dc cvac, %0"  :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else              __asm__ volatile("dc ivac, %0"  :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
}

/* ---- Shared global state ---- */
enum AdspStage : int32_t {
    kStIdle = 0,
    kStMapped = 1,
    kStSurveyed = 2,
    kStFwMounted = 3,
    kStSmp2pReady = 4,
    kStDoorbells = 5,
    kStQmpSent = 6,
    kStRailsVoted = 7,
    kStPilLoaded = 8,
    kStPasStarted = 9,
    kStAdspUp = 10,
    kStGlinkUp = 11,
    kStAprOpen = 12,
};

struct AmpInfo {
    uint8_t addr;
    uint8_t slot;
    bool present;
    uint32_t devid;
    uint32_t revid;
    uint32_t irq1;
    int lastRc;
};

struct AudioState {
    IOLock *opLock = nullptr;
    int32_t stage = kStIdle;
    int32_t lastErr = 0;
    char crashText[80] = {};

    /* MMIO windows */
    Window smemW, mutexW, ipccW, aossW, rscW, cmdDbW;
    Window gccLow, gccQup0, gccCore, gccVote;
    Window tlmmNorth, tlmmSouth, tlmmWest;
    Window qupWrap, i2cSe, smmuW;
    Window lpiTlmmW, vaMacroW, txMacroW;

    /* Survey & IPC telemetry */
    uint32_t smemBits = 0;
    int32_t smp2pSlaveBits = -1;
    uint32_t qmpRaw = 0;
    uint32_t rscDrvId = 0;
    uint32_t bootMs = 0;
    int64_t lastScmX0 = 0;
    uint64_t lastScmX1 = 0;
    uint32_t ipccIrqs = 0;
    uint32_t lcxIdx = 0;
    uint32_t lmxIdx = 0;
    bool modemMounted = false;
    uint64_t modemLba = 0;
    uint64_t modemBlocks = 0;
    uint32_t adspSplitCount = 0;
    uint32_t adspJoinedKiB = 0;
    bool aprOpen = false;
    uint32_t glinkRx = 0;
    uint32_t glinkTx = 0;

    /* Protocol objects */
    QcomSmem smem = {};
    QcomSmemPartition part = {};
    QcomSmp2p p2p = {};
    int stopEntry = -1;
    QcomQmp qmp = {};
    QcomGlink glink = {};
    QcomGlinkChannel *aprCh = nullptr;
    QcomRscLayout rscLayout = {};
    QcomRpmhResource lcx = {}, lmx = {};
    volatile uint32_t pendingEv = 0;
    bool irqsAttached = false;
    bool glinkRunning = false;
    bool pollThreadStarted = false;

    /* APR response inbox (protected by aprLock; glink TX/RX protected by glinkLock) */
    IOLock *glinkLock = nullptr;
    IOLock *aprLock = nullptr;
    struct AprInbox {
        bool valid;
        uint32_t len;
        uint8_t data[256];
    } inbox[16] = {};
    uint32_t inboxHead = 0;
    uint32_t inboxTail = 0;
    uint32_t aprTokenSeq = 1;
    uint32_t aprRxTotal = 0;
    uint32_t writeDoneCount = 0;
    uint32_t readDoneCount = 0;
    J716fAsmReadDone readDoneQ[16] = {};
    uint32_t readDoneHead = 0;
    uint32_t readDoneTail = 0;

    /* I2C QUP0 SE4 & 4x CS35L41 state */
    bool i2cReady = false;
    bool i2cUseDma = false;
    uint32_t i2cFwRev = 0;
    uint32_t i2cIfDis = 0;
    unsigned i2cTxDepth = 16;
    uint32_t i2cLastIrq = 0;
    int i2cSmmuSlot = -1;
    int i2cSmmuBank = -1;
    IOBufferMemoryDescriptor *i2cDmaMem = nullptr;
    uint8_t *i2cDmaTx = nullptr;
    uint8_t *i2cDmaRx = nullptr;
    uint64_t i2cDmaTxPa = 0;
    uint64_t i2cDmaRxPa = 0;
    AmpInfo amps[J716F_CS35L41_COUNT] = {
        {J716F_CS35L41_ADDR_SPK1, 0u, false, 0u, 0u, 0u, 0},
        {J716F_CS35L41_ADDR_SPK2, 1u, false, 0u, 0u, 0u, 0},
        {J716F_CS35L41_ADDR_SPK3, 0u, false, 0u, 0u, 0u, 0},
        {J716F_CS35L41_ADDR_SPK4, 1u, false, 0u, 0u, 0u, 0},
    };
    uint32_t ampsFound = 0;

    /* Tone playback telemetry */
    bool adspSmmuReady = false;
    int adspSmmuSlot = -1;
    int adspSmmuBank = -1;
    int32_t toneStage = 0;
    int32_t toneErr = 0;
    uint16_t lastCoppId = 0;
    uint32_t lastMemHandle = 0;
    uint32_t toneBufsSent = 0;
    uint64_t lastDspAddr = 0;

    /* Stage D3 CoreAudio service (J716fAudio IOService + continuous Q6ASM streaming) */
    IOLock *svcWakeLock = nullptr;
    uint32_t svcWakeVar = 0;
    IOBufferMemoryDescriptor *svcControlMem = nullptr;
    IOBufferMemoryDescriptor *svcOutRingMem = nullptr;
    IOBufferMemoryDescriptor *svcInRingMem = nullptr;
    IOBufferMemoryDescriptor *svcDmaBuf = nullptr;
    J716fAudioControl *svcCtl = nullptr;
    int16_t *svcOutRing = nullptr;
    int16_t *svcInRing = nullptr;
    uint8_t *svcDmaVa = nullptr;
    uint64_t svcDmaPa = 0;
    uint64_t svcDspAddr = 0;
    volatile uint32_t svcServing = 0;
    volatile uint32_t svcWant = 0;
    volatile uint32_t svcWriteDonePending = 0;
    bool svcThreadStarted = false;
    bool svcPublished = false;
    bool svcRunning = false;
    uint16_t svcCoppId = 0;
    uint32_t svcMemHandle = 0;
    uint32_t svcInFlight = 0;
    uint64_t svcNext = 0;
    uint64_t svcDone = 0;
    uint64_t svcFirst = 0;
    int64_t svcBaseLead = 0;
    uint32_t svcStopAskedMs = 0;
    uint32_t svcStarts = 0;
    uint32_t svcStops = 0;
    uint32_t svcSentTotal = 0;
    uint32_t svcDoneTotal = 0;
    uint32_t svcResyncs = 0;
    int32_t svcLastErr = 0;
    uint32_t svcGain = 15u;

    /* Stage D4: Bolero DMIC hardware + Q6ASM capture (session 2) + CoreAudio input */
    bool micHwReady = false;
    uint32_t micDmicIdx = 0u; /* 0 = DMIC0 (speaker-mic), 2 = DMIC2 (handset-mic) */
    uint32_t micMacroVoteHandle = 0u;
    uint32_t micDcodecVoteHandle = 0u;
    uint32_t micClkMask = 0u;
    uint32_t micVaCoreId = 0u;
    uint32_t micPmEnInfo = 0u;
    uint32_t micPmSelInfo = 0u;
    int32_t micStage = 0;
    int32_t micErr = 0;
    uint32_t micTestAsked = 0u;
    uint32_t micTestGot = 0u;
    uint32_t micTestBytes = 0u;
    int32_t micTestPeak = 0;
    int32_t micTestMean = 0;
    uint32_t micTestNz = 0u;
    int16_t micTestMin = 0;
    int16_t micTestMax = 0;
    bool capRunning = false;
    uint16_t capCoppId = 0u;
    uint32_t capMemHandle = 0u;
    uint32_t capInFlight = 0u;
    uint64_t capNext = 0u;
    uint64_t capDone = 0u;
    uint64_t capPos = 0u;
    int64_t capBaseGap = 0;
    uint32_t capStarts = 0u;
    uint32_t capStops = 0u;
    uint32_t capResyncs = 0u;
    int32_t capLastErr = 0;
};

AudioState g;

/* ---- UFS LUN 4 FAT16 split firmware loader ---- */
J716fFat16Vol gModemVol;
QcomMdtSplit gAdspSplit;
J716fFat16File gAdspPieces[QCOM_MDT_MAX_SEGMENTS];
uint8_t gAdspPieceValid[QCOM_MDT_MAX_SEGMENTS];

int ufsLun4ReadAdapter(void *, uint64_t lba4k, uint32_t count4k, uint8_t *dst) {
    if (!&j716f_ufs_read_lun4) return -38;
    return j716f_ufs_read_lun4(lba4k, count4k, dst);
}

int adspPieceRead(void *, unsigned piece, uint64_t offset, void *to, size_t length) {
    if (piece >= QCOM_MDT_MAX_SEGMENTS || !gAdspPieceValid[piece]) return -2;
    return j716f_fat16_read(&gModemVol, &gAdspPieces[piece], offset, to, length);
}

int adspJoinedRead(void *ctx, uint64_t offset, void *to, size_t length) {
    return qcom_mdt_split_read(&gAdspSplit, adspPieceRead, ctx, offset, to, length);
}

int mountModemAndFindAdsp() {
    if (g.modemMounted && g.adspSplitCount > 0u) return 0;
    if (!&j716f_ufs_read_lun4) return -38;

    J716fGptRange rng = {0, 0};
    int rc = j716f_gpt_find_partition(ufsLun4ReadAdapter, nullptr, "modem_a", &rng);
    if (rc != J716F_FAT_OK) {
        rc = j716f_gpt_find_partition(ufsLun4ReadAdapter, nullptr, "modem_b", &rng);
    }
    if (rc != J716F_FAT_OK) {
        rng.first_lba = J716F_MODEM_A_FALLBACK_LBA;
        rng.last_lba = J716F_MODEM_A_FALLBACK_LAST;
    }
    const uint64_t blocks = rng.last_lba - rng.first_lba + 1ULL;
    rc = j716f_fat16_mount(&gModemVol, ufsLun4ReadAdapter, nullptr, rng.first_lba, blocks);
    if (rc != J716F_FAT_OK) return rc;
    g.modemMounted = true;
    g.modemLba = rng.first_lba;
    g.modemBlocks = blocks;

    J716fFat16File mdtFile = {};
    rc = j716f_fat16_find(&gModemVol, "/image/adsp.mdt", &mdtFile);
    if (rc != J716F_FAT_OK || mdtFile.size < 64u || mdtFile.size > 65536u) {
        return rc != J716F_FAT_OK ? rc : -71;
    }
    static uint8_t mdtHdr[65536];
    rc = j716f_fat16_read(&gModemVol, &mdtFile, 0u, mdtHdr, mdtFile.size);
    if (rc != J716F_FAT_OK) return rc;

    rc = qcom_mdt_split(&gAdspSplit, mdtHdr, mdtFile.size);
    if (rc != QcomMdtOk) return rc;

    memset(gAdspPieceValid, 0, sizeof(gAdspPieceValid));
    for (unsigned i = 0; i < gAdspSplit.count && i < QCOM_MDT_MAX_SEGMENTS; ++i) {
        if (gAdspSplit.piece[i].size == 0u) continue;
        char path[32];
        snprintf(path, sizeof(path), "/image/adsp.b%02u", i);
        rc = j716f_fat16_find(&gModemVol, path, &gAdspPieces[i]);
        if (rc != J716F_FAT_OK) return rc;
        gAdspPieceValid[i] = 1u;
    }
    g.adspSplitCount = gAdspSplit.count;
    g.adspJoinedKiB = static_cast<uint32_t>(gAdspSplit.size / 1024ULL);
    return 0;
}

/* ---- SMEM / TCSR hardware mutex ---- */
bool lockSmem() {
    for (unsigned i = 0; i < 50000u; ++i) {
        wr32(g.mutexW, 0u, 1u);
        if (rd32(g.mutexW, 0u) == 1u) return true;
        IODelay(2);
    }
    return false;
}

void unlockSmem() {
    wr32(g.mutexW, 0u, 0u);
}

int allocSmemItem(uint16_t id, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&g.smem, &g.part, id, size);
    unlockSmem();
    return (rc == QcomSmemExists) ? 0 : rc;
}

volatile uint8_t *findSmemItem(uint16_t id, uint32_t *outSize) {
    uint32_t at = 0u, bytes = 0u;
    if (qcom_smem_find(&g.smem, &g.part, id, &at, &bytes) != QcomSmemOk) return nullptr;
    if (outSize) *outSize = bytes;
    return g.smemW.va + at;
}

void readCrashReason() {
    QcomSmemPartition global = {};
    uint32_t at = 0u, bytes = 0u;
    if (qcom_smem_partition(&g.smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != QcomSmemOk) return;
    if (qcom_smem_find(&g.smem, &global, J716F_SMEM_ITEM_ADSP_CRASH, &at, &bytes) != QcomSmemOk || !bytes) return;
    size_t n = 0;
    for (; n < sizeof(g.crashText) - 1u && n < bytes; ++n) {
        const char c = static_cast<char>(g.smemW.va[at + n]);
        if (!c) break;
        g.crashText[n] = (c >= 32 && c < 127) ? c : '.';
    }
    g.crashText[n] = '\0';
}

/* ---- IPCC doorbells & IRQ handler ---- */
enum : uint32_t {
    kEvSmp2p = 1u << 0,
    kEvGlink = 1u << 1,
    kEvAop   = 1u << 2,
};

void ringIpcc(uint32_t client, uint32_t signal) {
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(g.ipccW, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));
}

void ipccIrqHandler(void *) {
    uint32_t ev = 0u;
    for (unsigned guard = 0; guard < 32u; ++guard) {
        const uint32_t id = rd32(g.ipccW, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr32(g.ipccW, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) ev |= kEvSmp2p;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) ev |= kEvGlink;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) ev |= kEvAop;
        else if (&j716f_slpi_on_ipcc) j716f_slpi_on_ipcc(id);
    }
    ++g.ipccIrqs;
    if (ev) {
        __atomic_fetch_or(&g.pendingEv, ev, __ATOMIC_RELEASE);
        thread_wakeup(const_cast<uint32_t *>(&g.pendingEv));
    }
}

void drainIpccPolled() {
    uint32_t ev = 0u;
    for (unsigned guard = 0; guard < 16u; ++guard) {
        const uint32_t id = rd32(g.ipccW, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr32(g.ipccW, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) ev |= kEvSmp2p;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) ev |= kEvGlink;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) ev |= kEvAop;
        else if (&j716f_slpi_on_ipcc) j716f_slpi_on_ipcc(id);
    }
    if (ev) __atomic_fetch_or(&g.pendingEv, ev, __ATOMIC_RELEASE);
}

/* ---- RPMh Active TCS 1 helper (never collides with touch/WCN TCS 0) ---- */
int rpmhSendTcs1(const uint32_t *addrs, const uint32_t *vals, unsigned count) {
    if (!g.rscW.va || count == 0u || count > 4u) return -22;
    const uint64_t tcsOff = J716F_RSC_TCS_OFFSET;
    const uint32_t tcs = J716F_ADSP_RSC_TCS_INDEX;
    const uint32_t mask = 1u << tcs;

    wr32(g.rscW, tcsOff + 0u, rd32(g.rscW, tcsOff + 0u) | mask);

    QcomRpmhWrite fin[8] = {};
    unsigned fn = qcom_rpmh_finish(&g.rscLayout, tcs, fin, 8u);
    for (unsigned i = 0; i < fn; ++i) wr32(g.rscW, tcsOff + fin[i].offset, fin[i].value);

    QcomRpmhWrite wrs[16] = {};
    unsigned wn = qcom_rpmh_active_request(&g.rscLayout, tcs, addrs, vals, count, wrs, 16u);
    if (!wn) return -22;
    for (unsigned i = 0; i < wn; ++i) wr32(g.rscW, tcsOff + wrs[i].offset, wrs[i].value);

    bool done = false;
    for (unsigned i = 0; i < 10000u; ++i) {
        if (rd32(g.rscW, tcsOff + g.rscLayout.irq_status) & mask) {
            done = true;
            break;
        }
        IODelay(5);
    }
    fn = qcom_rpmh_finish(&g.rscLayout, tcs, fin, 8u);
    for (unsigned i = 0; i < fn; ++i) wr32(g.rscW, tcsOff + fin[i].offset, fin[i].value);
    return done ? 0 : -110;
}

bool copyCmdDb(uint8_t *dst) {
    if (!g.cmdDbW.va || !dst) return false;
    for (uint32_t off = 0u; off < J716F_CMD_DB_SIZE; off += 4u) {
        const uint32_t w = rd32(g.cmdDbW, off);
        memcpy(dst + off, &w, 4u);
    }
    return true;
}

int voteVrmRailTcs1(const char *name, uint32_t mv) {
    if (!g.cmdDbW.va) return -12;
    uint8_t *db = static_cast<uint8_t *>(IOMalloc(J716F_CMD_DB_SIZE));
    if (!db) return -12;
    copyCmdDb(db);
    QcomRpmhResource res = {};
    int rc = qcom_cmd_db_find(db, J716F_CMD_DB_SIZE, name, &res);
    IOFree(db, J716F_CMD_DB_SIZE);
    if (rc != QcomRpmhOk) return rc;
    const uint32_t addrs[3] = {res.address + 8u, res.address + 0u, res.address + 4u};
    const uint32_t vals[3]  = {7u, mv, 1u};
    int r = rpmhSendTcs1(addrs, vals, 3u);
    IOSleep(2);
    return r;
}

int voteAdspProxyRails(uint32_t lcxIdx, uint32_t lmxIdx) {
    const uint32_t addrs[2] = {g.lcx.address, g.lmx.address};
    const uint32_t vals[2]  = {lcxIdx, lmxIdx};
    int rc = rpmhSendTcs1(addrs, vals, 2u);
    g.lcxIdx = lcxIdx;
    g.lmxIdx = lmxIdx;
    return rc;
}

/* ---- SM8250 SIP SMC64 PAS call ---- */
struct ScmRes {
    int64_t x0;
    uint64_t x1;
};

ScmRes callPasScm(uint32_t cmd, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c) {
    ScmRes r = {-1, 0};
    for (unsigned busy = 0; busy < 20u; ++busy) {
        uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, cmd);
        uint64_t session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = 0;
            register uint64_t x6 __asm__("x6") = session;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                               "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :
                             : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            r.x0 = static_cast<int64_t>(x0);
            r.x1 = x1;
            if (r.x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000u) break;
            fn = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        if (r.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    g.lastScmX0 = r.x0;
    g.lastScmX1 = r.x1;
    return r;
}

/* ---- GLINK callbacks ---- */
uint8_t gAprStorage[512u * 8u];

void glinkKickCb(void *) {
    ringIpcc(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

void aopKickCb(void *) {
    ringIpcc(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

void smp2pKick() {
    ringIpcc(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
}

void glinkStateCb(void *, QcomGlinkChannel *ch, int up) {
    if (up) {
        g.aprCh = ch;
        g.aprOpen = true;
        g.stage = kStAprOpen;
        IOLog("[J716F adsp] GLINK channel '%s' up!\n", ch->name);
    } else if (ch == g.aprCh) {
        g.aprOpen = false;
    }
}

void glinkReceiveCb(void *, QcomGlinkChannel *ch, const uint8_t *data, uint32_t length) {
    ++g.glinkRx;
    if (ch != g.aprCh || !data || length < Q6_APR_HDR_BYTES) return;
    ++g.aprRxTotal;

    J716fAprMsg msg = {};
    if (j716f_apr_parse(data, length, &msg) == 0) {
        if (msg.opcode == Q6_ASM_DATA_EVENT_WRITE_DONE_V2) {
            __atomic_add_fetch(&g.writeDoneCount, 1u, __ATOMIC_RELAXED);
            if (__atomic_load_n(&g.svcServing, __ATOMIC_ACQUIRE)) {
                __atomic_add_fetch(&g.svcWriteDonePending, 1u, __ATOMIC_ACQ_REL);
                if (g.svcWakeLock) IOLockWakeup(g.svcWakeLock, &g.svcWakeVar, false);
            }
            return;
        }
        if (msg.opcode == Q6_ASM_DATA_EVENT_READ_DONE_V2) {
            J716fAsmReadDone rd = {};
            if (j716f_apr_decode_asm_read_done(&msg, &rd) == 0 && g.aprLock) {
                IOLockLock(g.aprLock);
                const uint32_t next = (g.readDoneHead + 1u) & 15u;
                if (next != g.readDoneTail) {
                    g.readDoneQ[g.readDoneHead] = rd;
                    g.readDoneHead = next;
                }
                IOLockUnlock(g.aprLock);
                __atomic_add_fetch(&g.readDoneCount, 1u, __ATOMIC_RELAXED);
                if (g.svcWakeLock) IOLockWakeup(g.svcWakeLock, &g.svcWakeVar, false);
            }
            return;
        }
    }
    if (g.aprLock && length <= sizeof(g.inbox[0].data)) {
        IOLockLock(g.aprLock);
        const uint32_t next = (g.inboxHead + 1u) & 15u;
        if (next != g.inboxTail) {
            g.inbox[g.inboxHead].valid = true;
            g.inbox[g.inboxHead].len = length;
            memcpy(g.inbox[g.inboxHead].data, data, length);
            g.inboxHead = next;
        }
        IOLockUnlock(g.aprLock);
    }
}

void serviceSmp2p() {
    if (!g.p2p.in) {
        volatile uint8_t *inItem = findSmemItem(J716F_SMEM_ITEM_SMP2P_IN, nullptr);
        if (inItem && qcom_smp2p_check_in(reinterpret_cast<const volatile uint32_t *>(inItem),
                                          0u, J716F_ADSP_REMOTE_PID) == 0) {
            g.p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
        }
    }
    if (!g.p2p.in) return;
    uint32_t val = 0u, changed = 0u;
    if (qcom_smp2p_service(&g.p2p, "slave-kernel", &val, &changed) > 0) {
        smp2pKick();
    }
    const int idx = qcom_smp2p_find_in(&g.p2p, "slave-kernel");
    if (idx >= 0) {
        g.smp2pSlaveBits = static_cast<int32_t>(val);
        if (val & J716F_SMP2P_BIT_FATAL) readCrashReason();
    }
}

void serviceGlink() {
    if (g.glinkLock) IOLockLock(g.glinkLock);
    if (!g.glink.rx.data) {
        uint32_t rxSize = 0u;
        volatile uint8_t *rxFifo = findSmemItem(J716F_SMEM_ITEM_GLINK_RX, &rxSize);
        if (rxFifo && rxSize >= 256u) {
            qcom_glink_set_rx(&g.glink, rxFifo, rxSize);
        }
    }
    (void)qcom_glink_poll(&g.glink);
    if (g.glinkLock) IOLockUnlock(g.glinkLock);
}

void glinkBackgroundLoop(void *, wait_result_t) {
    while (g.glinkRunning) {
        drainIpccPolled();
        (void)__atomic_exchange_n(&g.pendingEv, 0u, __ATOMIC_ACQ_REL);
        serviceSmp2p();
        serviceGlink();
        IOSleep(2);
    }
}

/* ---- Common mapping & read-only survey ---- */
bool ensureCoreMapped() {
    if (!mapWindow(g.smemW, J716F_SMEM_PHYS, J716F_SMEM_SIZE)) return false;
    if (!mapWindow(g.mutexW, J716F_TCSR_MUTEX_SMEM_PHYS, 0x1000u)) return false;
    if (!mapWindow(g.ipccW, J716F_IPCC_PHYS, J716F_IPCC_SIZE)) return false;
    if (!mapWindow(g.aossW, J716F_AOSS_QMP_PHYS, J716F_AOSS_QMP_SIZE)) return false;
    if (!mapWindow(g.rscW, J716F_RSC_DRV2_PHYS, J716F_RSC_DRV2_SIZE)) return false;
    if (!mapWindow(g.cmdDbW, J716F_CMD_DB_PHYS, J716F_CMD_DB_SIZE)) return false;

    g.smem.base = g.smemW.va;
    g.smem.size = static_cast<uint32_t>(J716F_SMEM_SIZE);
    g.rscDrvId = rd32(g.rscW, 0u);
    g.rscLayout = qcom_rsc_layout(g.rscDrvId);
    if (g.stage < kStMapped) g.stage = kStMapped;
    return true;
}

void runSurveyLocked() {
    if (!ensureCoreMapped()) {
        g.lastErr = -12;
        return;
    }
    uint32_t bits = 0u;
    if (qcom_smem_partition(&g.smem, QCOM_SMEM_HOST_APPS, J716F_ADSP_REMOTE_PID, &g.part) == QcomSmemOk) {
        bits |= (1u << 8);
        const uint16_t ids[5] = {
            J716F_SMEM_ITEM_SMP2P_IN,
            J716F_SMEM_ITEM_SMP2P_OUT,
            J716F_SMEM_ITEM_GLINK_DESC,
            J716F_SMEM_ITEM_GLINK_TX,
            J716F_SMEM_ITEM_GLINK_RX,
        };
        for (unsigned i = 0; i < 5u; ++i) {
            if (findSmemItem(ids[i], nullptr)) bits |= (1u << i);
        }
    }
    QcomSmemPartition global = {};
    if (qcom_smem_partition(&g.smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == QcomSmemOk) {
        bits |= (1u << 9);
    }
    g.smemBits = bits;
    g.smp2pSlaveBits = -1;
    if (volatile uint8_t *in = findSmemItem(J716F_SMEM_ITEM_SMP2P_IN, nullptr)) {
        QcomSmp2p v = {};
        v.in = reinterpret_cast<volatile uint32_t *>(in);
        v.local_pid = 0;
        v.remote_pid = J716F_ADSP_REMOTE_PID;
        if (qcom_smp2p_check_in(v.in, 0u, J716F_ADSP_REMOTE_PID) == 0) {
            const int idx = qcom_smp2p_find_in(&v, "slave-kernel");
            if (idx >= 0) g.smp2pSlaveBits = static_cast<int32_t>(qcom_smp2p_in_value(&v, idx));
        }
    }
    g.qmpRaw = rd32(g.aossW, 0u);
    readCrashReason();
    (void)mountModemAndFindAdsp();
    if (g.stage < kStSurveyed) g.stage = kStSurveyed;
}

/* ---- AOSS QMP load_state ---- */
int sendAossLoadState() {
    qcom_qmp_init(&g.qmp, reinterpret_cast<volatile uint32_t *>(g.aossW.va), 0x400u, aopKickCb, nullptr);
    const uint32_t t0 = nowMs();
    while (nowMs() - t0 < 2000u) {
        drainIpccPolled();
        const int st = qcom_qmp_step(&g.qmp);
        if (st == QcomQmpOpen) break;
        if (st < 0) return st;
        IOSleep(2);
    }
    if (g.qmp.state != QcomQmpOpen) return -110;

    int rc = qcom_qmp_send(&g.qmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (rc != QcomQmpSending) return rc;

    const uint32_t t1 = nowMs();
    while (nowMs() - t1 < 1500u) {
        drainIpccPolled();
        const int st = qcom_qmp_step(&g.qmp);
        if (st == QcomQmpOpen) return 0;
        if (st < 0) return st;
        IOSleep(2);
    }
    qcom_qmp_abandon(&g.qmp);
    return -110;
}

/* ---- Full ADSP boot + GLINK + apr_audio_svc open ---- */
int bootAdspLocked() {
    if (g.aprOpen && g.stage >= kStAprOpen) return 0;

    runSurveyLocked();
    if (!g.smemW.va) return -12;

    int rc = mountModemAndFindAdsp();
    if (rc != 0) { g.lastErr = rc; g.stage = -kStFwMounted; return rc; }
    g.stage = kStFwMounted;

    /* Ensure APPS<->LPASS SMEM partition + SMP2P outbound item exist */
    if (qcom_smem_partition(&g.smem, QCOM_SMEM_HOST_APPS, J716F_ADSP_REMOTE_PID, &g.part) != QcomSmemOk) {
        g.lastErr = -2; g.stage = -kStSmp2pReady; return -2;
    }
    rc = allocSmemItem(J716F_SMEM_ITEM_SMP2P_OUT, QCOM_SMP2P_ITEM_BYTES);
    if (rc != 0) { g.lastErr = rc; g.stage = -kStSmp2pReady; return rc; }
    volatile uint8_t *outItem = findSmemItem(J716F_SMEM_ITEM_SMP2P_OUT, nullptr);
    if (!outItem) { g.lastErr = -2; g.stage = -kStSmp2pReady; return -2; }

    qcom_smp2p_init_out(&g.p2p, reinterpret_cast<volatile uint32_t *>(outItem),
                        0u, J716F_ADSP_REMOTE_PID);
    g.stopEntry = qcom_smp2p_add_entry(&g.p2p, "master-kernel");
    if (g.stopEntry < 0) { g.lastErr = -28; g.stage = -kStSmp2pReady; return -28; }
    g.stage = kStSmp2pReady;

    /* Enable IPCC doorbells for AOP QMP, LPASS SMP2P, and LPASS GLINK */
    if (!g.irqsAttached) {
        wr32(g.ipccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP));
        wr32(g.ipccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P));
        wr32(g.ipccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP));
        if (&armcpu_spi_attach) {
            (void)armcpu_spi_attach(32u + J716F_IPCC_GIC_SPI, false, ipccIrqHandler, nullptr, nullptr, nullptr);
        }
        g.irqsAttached = true;
    }
    smp2pKick();
    g.stage = kStDoorbells;

    /* AOSS QMP load_state */
    rc = sendAossLoadState();
    if (rc != 0) {
        IOLog("[J716F adsp] AOSS QMP load_state rc=%d (continuing)\n", rc);
    }
    g.stage = kStQmpSent;

    /* RPMh proxy votes: lcx.lvl & lmx.lvl @ TURBO (384) via Active TCS 1 */
    uint8_t *dbCopy = static_cast<uint8_t *>(IOMalloc(J716F_CMD_DB_SIZE));
    if (dbCopy) {
        copyCmdDb(dbCopy);
        uint32_t lcxIdx = 0u, lmxIdx = 0u;
        if (qcom_cmd_db_find(dbCopy, J716F_CMD_DB_SIZE, "lcx.lvl", &g.lcx) == QcomRpmhOk &&
            qcom_cmd_db_find(dbCopy, J716F_CMD_DB_SIZE, "lmx.lvl", &g.lmx) == QcomRpmhOk &&
            qcom_rpmh_level_index(&g.lcx, J716F_ADSP_PROXY_CORNER, &lcxIdx) == QcomRpmhOk &&
            qcom_rpmh_level_index(&g.lmx, J716F_ADSP_PROXY_CORNER, &lmxIdx) == QcomRpmhOk) {
            (void)voteAdspProxyRails(lcxIdx, lmxIdx);
        }
        IOFree(dbCopy, J716F_CMD_DB_SIZE);
    }
    g.stage = kStRailsVoted;

    /* Parse split adsp.mdt + .bNN image */
    static QcomMdtImage mdt = {};
    rc = qcom_mdt_parse(&mdt, gAdspSplit.size, adspJoinedRead, nullptr);
    if (rc != QcomMdtOk) { g.lastErr = rc; g.stage = -kStPilLoaded; return rc; }

    const uint64_t metaBytes = qcom_mdt_metadata_size(&mdt);
    const uint64_t metaAligned = (metaBytes + 4095ULL) & ~4095ULL;
    const uint64_t span = qcom_mdt_span(&mdt);
    if (metaBytes == 0u || metaAligned > 65536ULL || span == 0u || span > J716F_ADSP_PIL_SIZE) {
        g.lastErr = -71; g.stage = -kStPilLoaded; return -71;
    }

    IOBufferMemoryDescriptor *metaBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        metaAligned, 0xFFFFFFF000ULL);
    if (!metaBuf || metaBuf->prepare() != kIOReturnSuccess) {
        if (metaBuf) metaBuf->release();
        g.lastErr = -12; g.stage = -kStPilLoaded; return -12;
    }
    addr64_t segLen = 0;
    const uint64_t metaPa = metaBuf->getPhysicalSegment(0, &segLen);
    uint8_t *metaVa = static_cast<uint8_t *>(metaBuf->getBytesNoCopy());
    memset(metaVa, 0, metaAligned);
    rc = qcom_mdt_metadata(&mdt, adspJoinedRead, nullptr, metaVa, metaAligned);
    if (rc != QcomMdtOk) {
        metaBuf->release();
        g.lastErr = rc; g.stage = -kStPilLoaded; return rc;
    }
    cacheRange(metaVa, metaAligned, 1);

    /* PAS_INIT_IMAGE(PAS=1, meta_pa) */
    ScmRes sr = callPasScm(QCOM_SCM_PAS_INIT_IMAGE,
                           qcom_scm_args(2u, QCOM_SCM_VAL, QCOM_SCM_RW, 0u),
                           J716F_ADSP_PAS_ID, metaPa, 0u);
    if (sr.x0 != 0 || sr.x1 != 0) {
        metaBuf->release();
        g.lastErr = static_cast<int32_t>(sr.x0 ? sr.x0 : -1);
        g.stage = -kStPilLoaded;
        return g.lastErr;
    }

    /* PAS_MEM_SETUP(PAS=1, 0x8A100000, span) */
    sr = callPasScm(QCOM_SCM_PAS_MEM_SETUP,
                    qcom_scm_args(3u, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL),
                    J716F_ADSP_PAS_ID, J716F_ADSP_PIL_PHYS, span);
    if (sr.x0 != 0 || sr.x1 != 0) {
        metaBuf->release();
        g.lastErr = static_cast<int32_t>(sr.x0 ? sr.x0 : -2);
        g.stage = -kStPilLoaded;
        return g.lastErr;
    }

    /* Map PIL carveout write-combined, stream every loadable segment directly, then UNMAP before AUTH! */
    Window pilW = {};
    if (!mapWindow(pilW, J716F_ADSP_PIL_PHYS, J716F_ADSP_PIL_SIZE, kIOMapWriteCombineCache)) {
        metaBuf->release();
        g.lastErr = -12; g.stage = -kStPilLoaded; return -12;
    }
    static uint8_t chunk[65536];
    for (unsigned i = 0; i < mdt.count; ++i) {
        const QcomMdtSegment *seg = &mdt.segment[i];
        if (!seg->load) continue;
        uint64_t off = 0u;
        rc = qcom_mdt_place(&mdt, i, J716F_ADSP_PIL_PHYS, J716F_ADSP_PIL_SIZE, &off);
        if (rc != QcomMdtOk) {
            unmapWindow(pilW);
            metaBuf->release();
            g.lastErr = rc; g.stage = -kStPilLoaded; return rc;
        }
        uint64_t done = 0u;
        while (done < seg->file_size) {
            const size_t take = (seg->file_size - done > sizeof(chunk))
                                    ? sizeof(chunk)
                                    : static_cast<size_t>(seg->file_size - done);
            rc = adspJoinedRead(nullptr, seg->file_offset + done, chunk, take);
            if (rc != 0) {
                unmapWindow(pilW);
                metaBuf->release();
                g.lastErr = rc; g.stage = -kStPilLoaded; return rc;
            }
            memcpy(const_cast<uint8_t *>(pilW.va + off + done), chunk, take);
            done += take;
        }
        if (seg->memory_size > seg->file_size) {
            memset(const_cast<uint8_t *>(pilW.va + off + seg->file_size), 0,
                   static_cast<size_t>(seg->memory_size - seg->file_size));
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    unmapWindow(pilW);
    g.stage = kStPilLoaded;

    /* PAS_AUTH_AND_RESET(PAS=1) */
    const uint32_t tStart = nowMs();
    sr = callPasScm(QCOM_SCM_PAS_AUTH_AND_RESET,
                    qcom_scm_args(1u, QCOM_SCM_VAL, 0u, 0u),
                    J716F_ADSP_PAS_ID, 0u, 0u);
    metaBuf->release();
    if (sr.x0 != 0 || sr.x1 != 0) {
        g.lastErr = static_cast<int32_t>(sr.x0 ? sr.x0 : -3);
        g.stage = -kStPasStarted;
        return g.lastErr;
    }
    g.stage = kStPasStarted;

    /* Wait up to 5 s for SMP2P slave-kernel ready & handover */
    bool adspReady = false;
    while (nowMs() - tStart < 5000u) {
        drainIpccPolled();
        serviceSmp2p();
        if (g.smp2pSlaveBits >= 0) {
            const uint32_t v = static_cast<uint32_t>(g.smp2pSlaveBits);
            if (v & J716F_SMP2P_BIT_FATAL) {
                readCrashReason();
                g.lastErr = -5; g.stage = -kStAdspUp; return -5;
            }
            if (v & J716F_SMP2P_BIT_READY) {
                adspReady = true;
                g.bootMs = nowMs() - tStart;
                if (v & J716F_SMP2P_BIT_HANDOVER) break;
            }
        }
        IOSleep(5);
    }
    if (!adspReady) {
        readCrashReason();
        g.lastErr = -110; g.stage = -kStAdspUp; return -110;
    }
    /* Drop proxy rail votes after handover */
    if (g.lcx.address && g.lmx.address) (void)voteAdspProxyRails(0u, 0u);
    g.stage = kStAdspUp;

    /* Bring up GLINK SMEM transport + open "apr_audio_svc" */
    rc = allocSmemItem(J716F_SMEM_ITEM_GLINK_DESC, 32u);
    if (rc == 0) rc = allocSmemItem(J716F_SMEM_ITEM_GLINK_TX, J716F_ADSP_GLINK_FIFO_BYTES);
    if (rc != 0) { g.lastErr = rc; g.stage = -kStGlinkUp; return rc; }

    uint32_t txSize = 0u;
    volatile uint8_t *desc = findSmemItem(J716F_SMEM_ITEM_GLINK_DESC, nullptr);
    volatile uint8_t *txFifo = findSmemItem(J716F_SMEM_ITEM_GLINK_TX, &txSize);
    if (!desc || !txFifo || txSize < 256u) { g.lastErr = -2; g.stage = -kStGlinkUp; return -2; }

    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    /* Descriptor words: our FIFO's tail & head, then DSP's FIFO's tail & head */
    const QcomGlinkFifo tx = {&d[1], &d[0], txFifo, txSize};
    const QcomGlinkFifo rx = {&d[3], &d[2], nullptr, 0u};
    qcom_glink_init(&g.glink, tx, rx, glinkKickCb, nullptr);

    const QcomGlinkClient client = {glinkStateCb, glinkReceiveCb};
    g.aprCh = qcom_glink_channel(&g.glink, J716F_ADSP_APR_CHANNEL, 512u, 8u, gAprStorage, &client, nullptr, 1);
    if (!g.aprCh) { g.lastErr = -12; g.stage = -kStGlinkUp; return -12; }
    g.stage = kStGlinkUp;

    const uint32_t tApr = nowMs();
    while (nowMs() - tApr < 4000u && !g.aprOpen) {
        drainIpccPolled();
        serviceSmp2p();
        serviceGlink();
        IOSleep(2);
    }
    if (!g.aprOpen) {
        g.lastErr = -110; g.stage = -kStAprOpen; return -110;
    }

    if (!g.pollThreadStarted) {
        g.glinkRunning = true;
        thread_t th = nullptr;
        if (kernel_thread_start(glinkBackgroundLoop, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
            g.pollThreadStarted = true;
        }
    }
    return 0;
}

/* ---- APR synchronous send/wait helper ---- */
int aprSendAndWait(const uint8_t *pkt, uint32_t len, uint32_t token,
                   uint32_t expectOpcode, J716fAprMsg *outMsg, uint8_t outBuf[256], uint32_t timeoutMs) {
    if (!g.aprOpen || !g.aprCh) return -19;
    int rc = QcomGlinkAgain;
    const uint32_t tSend = nowMs();
    while (nowMs() - tSend < timeoutMs) {
        if (g.glinkLock) IOLockLock(g.glinkLock);
        rc = qcom_glink_send(&g.glink, g.aprCh, pkt, len);
        if (g.glinkLock) IOLockUnlock(g.glinkLock);
        if (rc != QcomGlinkAgain) break;
        if (!g.pollThreadStarted) {
            drainIpccPolled();
            serviceGlink();
        }
        IOSleep(2);
    }
    if (rc != QcomGlinkOk) return rc;
    ++g.glinkTx;

    const uint32_t t0 = nowMs();
    while (nowMs() - t0 < timeoutMs) {
        if (!g.pollThreadStarted) {
            drainIpccPolled();
            qcom_glink_poll(&g.glink);
        }
        bool got = false;
        uint32_t rlen = 0u;
        IOLockLock(g.aprLock);
        while (g.inboxTail != g.inboxHead) {
            const uint32_t idx = g.inboxTail;
            g.inboxTail = (g.inboxTail + 1u) & 15u;
            if (!g.inbox[idx].valid) continue;
            J716fAprMsg m = {};
            if (j716f_apr_parse(g.inbox[idx].data, g.inbox[idx].len, &m) == 0) {
                if (m.token == token &&
                    (m.opcode == expectOpcode || m.opcode == Q6_APR_BASIC_RSP_RESULT)) {
                    rlen = g.inbox[idx].len;
                    memcpy(outBuf, g.inbox[idx].data, rlen);
                    got = true;
                    break;
                }
            }
        }
        IOLockUnlock(g.aprLock);
        if (got) {
            (void)j716f_apr_parse(outBuf, rlen, outMsg);
            if (outMsg->opcode == Q6_APR_BASIC_RSP_RESULT) {
                J716fAprBasicRsp br = {};
                if (j716f_apr_decode_basic_rsp(outMsg, &br) == 0 && br.status != 0u) {
                    return -static_cast<int>(br.status);
                }
            }
            return 0;
        }
        IOSleep(2);
    }
    return -110;
}

/* ---- GENI I2C on QUPv3 Wrap0 SE4 (i2c@990000) for 4x CS35L41 ---- */
constexpr uint32_t kGeniForceDefault = 0x020u;
constexpr uint32_t kGeniOutputCtrl   = 0x024u;
constexpr uint32_t kGeniCgcCtrl      = 0x028u;
constexpr uint32_t kGeniStatus       = 0x040u;
constexpr uint32_t kGeniClkSel       = 0x07Cu;
constexpr uint32_t kGeniClkCfg       = 0x048u;
constexpr uint32_t kGeniIfDisable    = 0x064u;
constexpr uint32_t kGeniFwRevision   = 0x068u;
constexpr uint32_t kGeniByteGran     = 0x254u;
constexpr uint32_t kGeniDmaModeEn    = 0x258u;
constexpr uint32_t kGeniTxPack0      = 0x260u;
constexpr uint32_t kGeniTxPack1      = 0x264u;
constexpr uint32_t kGeniTxLen        = 0x26Cu;
constexpr uint32_t kGeniRxLen        = 0x270u;
constexpr uint32_t kGeniSclCounters  = 0x278u;
constexpr uint32_t kGeniRxPack0      = 0x284u;
constexpr uint32_t kGeniRxPack1      = 0x288u;
constexpr uint32_t kGeniMCmd0        = 0x600u;
constexpr uint32_t kGeniMCmdCtrl     = 0x604u;
constexpr uint32_t kGeniMIrqStatus   = 0x610u;
constexpr uint32_t kGeniMIrqEn       = 0x614u;
constexpr uint32_t kGeniMIrqClear    = 0x618u;
constexpr uint32_t kGeniSIrqClear    = 0x648u;
constexpr uint32_t kGeniTxFifo       = 0x700u;
constexpr uint32_t kGeniRxFifo       = 0x780u;
constexpr uint32_t kGeniRxFifoStatus = 0x804u;
constexpr uint32_t kGeniTxWatermark  = 0x80Cu;
constexpr uint32_t kGeniRxWatermark  = 0x810u;
constexpr uint32_t kGeniRxRfrWm      = 0x814u;
constexpr uint32_t kSeDmaTxPtrL      = 0xC30u;
constexpr uint32_t kSeDmaTxPtrH      = 0xC34u;
constexpr uint32_t kSeDmaTxAttr      = 0xC38u;
constexpr uint32_t kSeDmaTxLen       = 0xC3Cu;
constexpr uint32_t kSeDmaTxIrqStat   = 0xC40u;
constexpr uint32_t kSeDmaTxIrqClr    = 0xC44u;
constexpr uint32_t kSeDmaTxIrqEnSet  = 0xC4Cu;
constexpr uint32_t kSeDmaTxFsmRst    = 0xC58u;
constexpr uint32_t kSeDmaRxPtrL      = 0xD30u;
constexpr uint32_t kSeDmaRxPtrH      = 0xD34u;
constexpr uint32_t kSeDmaRxAttr      = 0xD38u;
constexpr uint32_t kSeDmaRxLen       = 0xD3Cu;
constexpr uint32_t kSeDmaRxIrqStat   = 0xD40u;
constexpr uint32_t kSeDmaRxIrqClr    = 0xD44u;
constexpr uint32_t kSeDmaRxIrqEnSet  = 0xD4Cu;
constexpr uint32_t kSeDmaRxFsmRst    = 0xD58u;
constexpr uint32_t kSeGsiEventEn     = 0xE18u;
constexpr uint32_t kSeIrqEn          = 0xE1Cu;
constexpr uint32_t kSeHwParam0       = 0xE24u;
constexpr uint32_t kSeDmaGeneralCfg  = 0xE30u;

constexpr uint32_t kMCmdDone         = 1u << 0;
constexpr uint32_t kMCmdCancelDone   = 1u << 4;
constexpr uint32_t kMCmdAbortDone    = 1u << 5;
constexpr uint32_t kMErrors          = (1u << 1) | (1u << 2) | (1u << 3) | (0x3Fu << 9);
constexpr uint32_t kMRxWatermark     = 1u << 26;
constexpr uint32_t kMRxLast          = 1u << 27;
constexpr uint32_t kMTxWatermark     = 1u << 30;
constexpr uint32_t kDmaDone          = 1u << 0;
constexpr uint32_t kDmaEot           = 1u << 1;
constexpr uint32_t kDmaAhbErr        = 1u << 2;

uint32_t smmuRdCb(void *ctx, unsigned o) {
    return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(ctx) + o);
}
void smmuWrCb(void *ctx, unsigned o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(ctx) + o) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void i2cRecover() {
    wr32(g.i2cSe, kGeniTxWatermark, 0u);
    wr32(g.i2cSe, kGeniMCmdCtrl, 1u << 2); /* CANCEL */
    for (unsigned i = 0; i < 4000u; ++i) {
        const uint32_t st = rd32(g.i2cSe, kGeniMIrqStatus);
        if (st & (kMCmdCancelDone | kMCmdDone)) { wr32(g.i2cSe, kGeniMIrqClear, st); break; }
        IODelay(2);
    }
    if (rd32(g.i2cSe, kGeniStatus) & 1u) {
        wr32(g.i2cSe, kGeniMCmdCtrl, 1u << 1); /* ABORT */
        for (unsigned i = 0; i < 4000u; ++i) {
            const uint32_t st = rd32(g.i2cSe, kGeniMIrqStatus);
            if (st & (kMCmdAbortDone | kMCmdDone)) { wr32(g.i2cSe, kGeniMIrqClear, st); break; }
            IODelay(2);
        }
    }
    if (g.i2cUseDma) {
        wr32(g.i2cSe, kSeDmaTxFsmRst, 1u);
        wr32(g.i2cSe, kSeDmaRxFsmRst, 1u);
        wr32(g.i2cSe, kSeDmaTxIrqClr, 0xFFFFFFFFu);
        wr32(g.i2cSe, kSeDmaRxIrqClr, 0xFFFFFFFFu);
    }
    wr32(g.i2cSe, kGeniMIrqClear, 0xFFFFFFFFu);
}

int initAudioI2cLocked() {
    if (g.i2cReady) return 0;
    if (!ensureCoreMapped()) return -12;

    /* 1. Power CS35L41 VA-supply (ldoa16 = 3025 mV) via Active TCS 1 */
    (void)voteVrmRailTcs1(J716F_AUDIO_VA_RAIL_NAME, J716F_AUDIO_VA_RAIL_MV);

    /* 2. Map GCC, TLMM, QUP0 wrapper & SE4 */
    if (!mapWindow(g.gccLow,   J716F_GCC_BASE_PHYS + 0x00000u, 0x1000u) ||
        !mapWindow(g.gccQup0,  J716F_GCC_BASE_PHYS + 0x17000u, 0x1000u) ||
        !mapWindow(g.gccCore,  J716F_GCC_BASE_PHYS + 0x23000u, 0x1000u) ||
        !mapWindow(g.gccVote,  J716F_GCC_BASE_PHYS + 0x52000u, 0x1000u) ||
        !mapWindow(g.tlmmNorth, J716F_TLMM_NORTH_PHYS + J716F_GPIO_AUDIO_I2C_SDA * J716F_TLMM_STRIDE, 2u * J716F_TLMM_STRIDE) ||
        !mapWindow(g.tlmmSouth, J716F_TLMM_SOUTH_PHYS + J716F_GPIO_CS35L41_RESET * J716F_TLMM_STRIDE, J716F_TLMM_STRIDE) ||
        !mapWindow(g.qupWrap,  J716F_AUDIO_QUP_WRAP_PHYS, J716F_AUDIO_QUP_WRAP_SIZE) ||
        !mapWindow(g.i2cSe,    J716F_AUDIO_I2C_SE_PHYS, J716F_AUDIO_I2C_SE_SIZE)) {
        return -12;
    }

    /* 3. Enable GPLL0 & QUP0 SE4 branch clocks */
    wr32(g.gccVote, J716F_GCC_GPLL0_VOTE_OFF & 0xFFFu, rd32(g.gccVote, J716F_GCC_GPLL0_VOTE_OFF & 0xFFFu) | 1u);
    for (unsigned i = 0; i < 4000u && !(rd32(g.gccLow, 0u) & (1u << 31)); ++i) IODelay(10);

    wr32(g.gccVote, J716F_GCC_APCS_VOTE8_OFF & 0xFFFu,
         rd32(g.gccVote, J716F_GCC_APCS_VOTE8_OFF & 0xFFFu) | J716F_GCC_VOTE_QUP0_SE4_ALL);
    auto running = [](uint32_t cbcr) { return !(cbcr & (1u << 31)) || (cbcr & 2u); };
    bool clkOk = false;
    for (unsigned i = 0; i < 3000u && !clkOk; ++i) {
        const uint32_t c0 = rd32(g.gccQup0, J716F_GCC_QUP0_M_AHB_CBCR_OFF & 0xFFFu);
        const uint32_t c1 = rd32(g.gccQup0, J716F_GCC_QUP0_S_AHB_CBCR_OFF & 0xFFFu);
        const uint32_t c2 = rd32(g.gccCore, J716F_GCC_QUP0_CORE_CBCR_OFF & 0xFFFu);
        const uint32_t c3 = rd32(g.gccCore, J716F_GCC_QUP0_CORE2X_CBCR_OFF & 0xFFFu);
        const uint32_t c4 = rd32(g.gccQup0, J716F_GCC_QUP0_S4_CBCR_OFF & 0xFFFu);
        clkOk = running(c0) && running(c1) && running(c2) && running(c3) && !(c4 & (1u << 31));
        if (!clkOk) IODelay(10);
    }
    if (!clkOk) return -110;

    /* Select 19.2 MHz TCXO on QUP0 S4 RCG (0x174D0) */
    const uint32_t rcgOff = J716F_GCC_QUP0_S4_RCG_OFF & 0xFFFu;
    unsigned clkSel = 0u;
    if (!(rd32(g.gccQup0, rcgOff + 0x14u) & 1u)) {
        wr32(g.gccQup0, rcgOff + 0x04u, 0u); /* TCXO 19.2 MHz, div 1 */
        wr32(g.gccQup0, rcgOff + 0x00u, rd32(g.gccQup0, rcgOff + 0x00u) | 1u);
        for (unsigned i = 0; i < 1000u && (rd32(g.gccQup0, rcgOff + 0x00u) & 1u); ++i) IODelay(5);
    }

    /* 4. Configure GPIO 8 (SDA) & GPIO 9 (SCL) func 1 = qup4 (2mA, no-pull) */
    wr32(g.tlmmNorth, 0u * J716F_TLMM_STRIDE, 0x004u);
    wr32(g.tlmmNorth, 1u * J716F_TLMM_STRIDE, 0x004u);

    /* 5. Pulse shared CS35L41 reset GPIO 131 (active-high: LOW 5ms -> HIGH 15ms) */
    wr32(g.tlmmSouth, 0u, (1u << 9) | (7u << 6) | 3u); /* output, 16mA, pull-up */
    wr32(g.tlmmSouth, 4u, 0u);
    IOSleep(5);
    wr32(g.tlmmSouth, 4u, 2u);
    IOSleep(15);

    /* 6. Init GENI SE4 I2C (400 kHz from 19.2 MHz) */
    g.i2cFwRev = rd32(g.i2cSe, kGeniFwRevision);
    g.i2cIfDis = rd32(g.i2cSe, kGeniIfDisable);
    const uint32_t proto = (g.i2cFwRev >> 8) & 0xFFu;
    if (proto != 3u) return -71; /* Must be GENI_PROTO_I2C */

    const uint32_t qupVer = rd32(g.qupWrap, 4u);
    const uint32_t major = qupVer >> 28, minor = (qupVer >> 16) & 0xFFFu;
    const uint32_t depthMask = ((major == 3u && minor >= 10u) || major > 3u) ? 0xFF0000u : 0x3F0000u;
    g.i2cTxDepth = (rd32(g.i2cSe, kSeHwParam0) & depthMask) >> 16;
    if (g.i2cTxDepth < 4u) g.i2cTxDepth = 16u;

    wr32(g.i2cSe, kSeGsiEventEn, 0u);
    wr32(g.i2cSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(g.i2cSe, kGeniSIrqClear, 0xFFFFFFFFu);
    wr32(g.i2cSe, kSeDmaTxIrqClr, 0xFFFFFFFFu);
    wr32(g.i2cSe, kSeDmaRxIrqClr, 0xFFFFFFFFu);
    wr32(g.i2cSe, kGeniCgcCtrl, rd32(g.i2cSe, kGeniCgcCtrl) | 0x7Fu);
    wr32(g.i2cSe, kSeDmaGeneralCfg, rd32(g.i2cSe, kSeDmaGeneralCfg) | 0x0Fu);
    wr32(g.i2cSe, kGeniOutputCtrl, 0x7Fu);
    wr32(g.i2cSe, kGeniForceDefault, 1u);

    wr32(g.i2cSe, kGeniClkSel, clkSel);
    wr32(g.i2cSe, kGeniClkCfg, (2u << 4) | 1u);
    wr32(g.i2cSe, kGeniSclCounters, (5u << 20) | (11u << 10) | 22u);
    wr32(g.i2cSe, kGeniTxPack0, 0x7F8FEu);
    wr32(g.i2cSe, kGeniTxPack1, 0xFFEFEu);
    wr32(g.i2cSe, kGeniRxPack0, 0x7F8FEu);
    wr32(g.i2cSe, kGeniRxPack1, 0xFFEFEu);
    wr32(g.i2cSe, kGeniByteGran, 0u);

    g.i2cUseDma = (g.i2cIfDis & 1u) != 0u;
    if (!g.i2cUseDma) {
        wr32(g.i2cSe, kGeniDmaModeEn, 0u);
        wr32(g.i2cSe, kGeniTxWatermark, 0u);
        wr32(g.i2cSe, kGeniRxWatermark, g.i2cTxDepth - 3u);
        wr32(g.i2cSe, kGeniRxRfrWm, g.i2cTxDepth - 2u);
        wr32(g.i2cSe, kGeniMIrqEn, kMCmdDone | kMErrors | kMCmdCancelDone | kMCmdAbortDone |
                                   kMTxWatermark | kMRxWatermark | kMRxLast);
        wr32(g.i2cSe, kSeIrqEn, rd32(g.i2cSe, kSeIrqEn) | (1u << 2));
    } else {
        g.i2cDmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            4096u, 0xFFFFFFF000ULL);
        if (!g.i2cDmaMem || g.i2cDmaMem->prepare() != kIOReturnSuccess) return -12;
        addr64_t segLen = 0;
        const uint64_t phys = g.i2cDmaMem->getPhysicalSegment(0, &segLen);
        uint8_t *virt = static_cast<uint8_t *>(g.i2cDmaMem->getBytesNoCopy());
        memset(virt, 0, 4096u);
        cacheRange(virt, 4096u, 1);
        g.i2cDmaTx = virt;
        g.i2cDmaRx = virt + 2048u;
        g.i2cDmaTxPa = phys;
        g.i2cDmaRxPa = phys + 2048u;

        if (!mapWindow(g.smmuW, J716F_AUDIO_APPS_SMMU_PHYS, J716F_AUDIO_APPS_SMMU_SIZE)) return -12;
        struct smmu_io sio = {const_cast<uint8_t *>(g.smmuW.va), smmuRdCb, smmuWrCb};
        struct smmu_plan plan = smmu_plan_bypass(&sio, J716F_AUDIO_QUP0_SMMU_SID, phys, 4096u);
        g.i2cSmmuSlot = static_cast<int>(plan.slot);
        g.i2cSmmuBank = static_cast<int>(plan.bank);
        if (plan.error || plan.slot == 2u || plan.slot == 3u || plan.slot == 4u) return -101;
        if (smmu_configure_bypass(&sio, &plan, J716F_AUDIO_QUP0_SMMU_SID)) return -102;

        wr32(g.i2cSe, kGeniMIrqEn, kMErrors | kMCmdCancelDone | kMCmdAbortDone);
        wr32(g.i2cSe, kGeniDmaModeEn, 1u);
        wr32(g.i2cSe, kSeIrqEn, 0x7u);
    }

    g.i2cReady = true;
    return 0;
}

int i2cWriteRaw(uint8_t addr, const uint8_t *buf, uint32_t len, bool hold) {
    const uint32_t param = (static_cast<uint32_t>(addr) << 9) | (hold ? (1u << 2) : 0u);
    if (g.i2cUseDma) {
        memcpy(g.i2cDmaTx, buf, len);
        cacheRange(g.i2cDmaTx, len, 0);
        wr32(g.i2cSe, kGeniMIrqClear, 0xFFFFFFFFu);
        wr32(g.i2cSe, kSeDmaTxIrqClr, 0xFFFFFFFFu);
        wr32(g.i2cSe, kGeniTxLen, len);
        wr32(g.i2cSe, kGeniMCmd0, (1u << 27) | param);
        wr32(g.i2cSe, kSeDmaTxIrqEnSet, kDmaDone | kDmaEot | kDmaAhbErr);
        wr32(g.i2cSe, kSeDmaTxPtrL, static_cast<uint32_t>(g.i2cDmaTxPa));
        wr32(g.i2cSe, kSeDmaTxPtrH, static_cast<uint32_t>(g.i2cDmaTxPa >> 32));
        wr32(g.i2cSe, kSeDmaTxAttr, 1u);
        wr32(g.i2cSe, kSeDmaTxLen, len);
        for (unsigned p = 0; p < 50000u; ++p) {
            const uint32_t ts = rd32(g.i2cSe, kSeDmaTxIrqStat);
            const uint32_t ms = rd32(g.i2cSe, kGeniMIrqStatus);
            if (ts) wr32(g.i2cSe, kSeDmaTxIrqClr, ts);
            if (ms) wr32(g.i2cSe, kGeniMIrqClear, ms);
            if ((ts & kDmaAhbErr) || (ms & kMErrors)) { g.i2cLastIrq = ms; i2cRecover(); return -5; }
            if (ts & kDmaDone) return 0;
            IODelay(1);
        }
        i2cRecover();
        return -110;
    }

    wr32(g.i2cSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(g.i2cSe, kGeniTxLen, len);
    wr32(g.i2cSe, kGeniMCmd0, (1u << 27) | param);
    uint32_t pushed = 0u;
    wr32(g.i2cSe, kGeniTxWatermark, 1u);
    for (unsigned p = 0; p < 50000u; ++p) {
        const uint32_t st = rd32(g.i2cSe, kGeniMIrqStatus);
        if (!st) { IODelay(1); continue; }
        wr32(g.i2cSe, kGeniMIrqClear, st);
        if (st & kMErrors) { g.i2cLastIrq = st; i2cRecover(); return -5; }
        if ((st & kMTxWatermark) && pushed < len) {
            while (pushed < len) {
                uint32_t w = 0u;
                for (unsigned b = 0; b < 4u && pushed < len; ++b, ++pushed) {
                    w |= static_cast<uint32_t>(buf[pushed]) << (8u * b);
                }
                wr32(g.i2cSe, kGeniTxFifo, w);
            }
            wr32(g.i2cSe, kGeniTxWatermark, 0u);
        }
        if (st & kMCmdDone) {
            wr32(g.i2cSe, kGeniTxWatermark, 0u);
            return (pushed >= len) ? 0 : -5;
        }
    }
    i2cRecover();
    return -110;
}

int i2cReadRaw(uint8_t addr, uint8_t *out, uint32_t len) {
    const uint32_t param = static_cast<uint32_t>(addr) << 9;
    if (g.i2cUseDma) {
        memset(g.i2cDmaRx, 0, len);
        cacheRange(g.i2cDmaRx, len, 1);
        wr32(g.i2cSe, kGeniMIrqClear, 0xFFFFFFFFu);
        wr32(g.i2cSe, kSeDmaRxIrqClr, 0xFFFFFFFFu);
        wr32(g.i2cSe, kGeniRxLen, len);
        wr32(g.i2cSe, kGeniMCmd0, (2u << 27) | param);
        wr32(g.i2cSe, kSeDmaRxIrqEnSet, kDmaDone | kDmaEot | kDmaAhbErr);
        wr32(g.i2cSe, kSeDmaRxPtrL, static_cast<uint32_t>(g.i2cDmaRxPa));
        wr32(g.i2cSe, kSeDmaRxPtrH, static_cast<uint32_t>(g.i2cDmaRxPa >> 32));
        wr32(g.i2cSe, kSeDmaRxAttr, 0u);
        wr32(g.i2cSe, kSeDmaRxLen, len);
        for (unsigned p = 0; p < 50000u; ++p) {
            const uint32_t rs = rd32(g.i2cSe, kSeDmaRxIrqStat);
            const uint32_t ms = rd32(g.i2cSe, kGeniMIrqStatus);
            if (rs) wr32(g.i2cSe, kSeDmaRxIrqClr, rs);
            if (ms) wr32(g.i2cSe, kGeniMIrqClear, ms);
            if ((rs & kDmaAhbErr) || (ms & kMErrors)) { g.i2cLastIrq = ms; i2cRecover(); return -5; }
            if (rs & kDmaDone) {
                cacheRange(g.i2cDmaRx, len, 2);
                memcpy(out, g.i2cDmaRx, len);
                return 0;
            }
            IODelay(1);
        }
        i2cRecover();
        return -110;
    }

    wr32(g.i2cSe, kGeniMIrqClear, 0xFFFFFFFFu);
    wr32(g.i2cSe, kGeniRxLen, len);
    wr32(g.i2cSe, kGeniMCmd0, (2u << 27) | param);
    uint32_t got = 0u;
    for (unsigned p = 0; p < 50000u; ++p) {
        const uint32_t st = rd32(g.i2cSe, kGeniMIrqStatus);
        if (!st) { IODelay(1); continue; }
        wr32(g.i2cSe, kGeniMIrqClear, st);
        if (st & kMErrors) { g.i2cLastIrq = st; i2cRecover(); return -5; }
        if (st & (kMRxWatermark | kMRxLast | kMCmdDone)) {
            uint32_t words = rd32(g.i2cSe, kGeniRxFifoStatus) & 0x01FFFFFFu;
            while (words-- && got < len) {
                const uint32_t w = rd32(g.i2cSe, kGeniRxFifo);
                for (unsigned b = 0; b < 4u && got < len; ++b, ++got) {
                    out[got] = static_cast<uint8_t>((w >> (8u * b)) & 0xFFu);
                }
            }
        }
        if (st & kMCmdDone) return (got >= len) ? 0 : -5;
    }
    i2cRecover();
    return -110;
}

int csRead32(uint8_t addr, uint32_t reg, uint32_t *val) {
    uint8_t tx[4], rx[4];
    j716f_cs35l41_be32(tx, reg);
    int rc = i2cWriteRaw(addr, tx, 4u, true);
    if (rc != 0) return rc;
    rc = i2cReadRaw(addr, rx, 4u);
    if (rc != 0) return rc;
    *val = j716f_cs35l41_from_be32(rx);
    return 0;
}

int csWrite32(uint8_t addr, uint32_t reg, uint32_t val) {
    uint8_t tx[8];
    j716f_cs35l41_be32(tx, reg);
    j716f_cs35l41_be32(tx + 4, val);
    return i2cWriteRaw(addr, tx, 8u, false);
}

int csRunProgram(uint8_t addr, const J716fCsStep *steps, unsigned count,
                 uint32_t *reads, unsigned maxReads) {
    unsigned ridx = 0u;
    for (unsigned i = 0; i < count; ++i) {
        const J716fCsStep &s = steps[i];
        if (s.op == J716F_CS_DELAY_MS) {
            IOSleep(s.value);
        } else if (s.op == J716F_CS_WRITE) {
            int rc = csWrite32(addr, s.reg, s.value);
            if (rc != 0) return rc;
        } else if (s.op == J716F_CS_READ) {
            uint32_t v = 0u;
            int rc = csRead32(addr, s.reg, &v);
            if (rc != 0) return rc;
            if (reads && ridx < maxReads) reads[ridx++] = v;
        } else if (s.op == J716F_CS_UPDATE) {
            uint32_t cur = 0u;
            int rc = csRead32(addr, s.reg, &cur);
            if (rc != 0) return rc;
            const uint32_t next = (cur & ~s.mask) | (s.value & s.mask);
            if (next != cur) {
                rc = csWrite32(addr, s.reg, next);
                if (rc != 0) return rc;
            }
        }
    }
    return 0;
}

int probeAmpsLocked(bool doInit, unsigned pcmGain = CS35L41_SAFE_PCM_GAIN) {
    int rc = initAudioI2cLocked();
    if (rc != 0) return rc;

    g.ampsFound = 0u;
    J716fCsStep steps[CS35L41_MAX_STEPS];
    for (unsigned i = 0; i < J716F_CS35L41_COUNT; ++i) {
        AmpInfo &a = g.amps[i];
        uint32_t reads[4] = {};
        if (doInit) {
            const unsigned n = j716f_cs35l41_init_program(steps, a.slot, pcmGain);
            a.lastRc = csRunProgram(a.addr, steps, n, reads, 4u);
            a.devid = reads[0];
            a.revid = reads[1];
        } else {
            const unsigned n = j716f_cs35l41_status_program(steps);
            a.lastRc = csRunProgram(a.addr, steps, n, reads, 4u);
            a.devid = reads[0];
            a.revid = reads[1];
            a.irq1  = reads[2];
        }
        a.present = (a.lastRc == 0 && (a.devid & CS35L41_DEVID_MASK) == CS35L41_DEVID_EXPECTED);
        if (a.present) ++g.ampsFound;
    }
    return g.ampsFound > 0u ? 0 : -19;
}

/* ---- Configure TLMM WEST Primary MI2S pins (GPIO 138..141, func 1, 8mA) ---- */
bool configPriMi2sPins() {
    if (!mapWindow(g.tlmmWest, J716F_TLMM_WEST_PHYS + J716F_GPIO_PRI_MI2S_SCK * J716F_TLMM_STRIDE,
                   4u * J716F_TLMM_STRIDE)) {
        return false;
    }
    /* func=1 (bits 5:2 = 1 << 2 = 0x04), drive=8mA (3 << 6 = 0xC0), bias-disable (0) -> 0xC4 */
    for (unsigned i = 0; i < 4u; ++i) {
        wr32(g.tlmmWest, i * J716F_TLMM_STRIDE, 0x0C4u);
    }
    return true;
}

/* ---- Configure apps_smmu pass-through for ADSP audio DMA SID 0x1801 ---- */
int setupAdspSmmuLocked(uint64_t phys, uint32_t bytes) {
    if (g.adspSmmuReady) return 0;
    if (!mapWindow(g.smmuW, J716F_AUDIO_APPS_SMMU_PHYS, J716F_AUDIO_APPS_SMMU_SIZE)) return -12;
    struct smmu_io sio = {const_cast<uint8_t *>(g.smmuW.va), smmuRdCb, smmuWrCb};
    struct smmu_plan plan = smmu_plan_bypass(&sio, J716F_AUDIO_ADSP_SMMU_SID, phys, bytes);
    g.adspSmmuSlot = static_cast<int>(plan.slot);
    g.adspSmmuBank = static_cast<int>(plan.bank);
    if (plan.error) {
        IOLog("[J716F audio] adsp smmu plan failed: %s\n", plan.error);
        return -101;
    }
    if (const char *err = smmu_configure_bypass(&sio, &plan, J716F_AUDIO_ADSP_SMMU_SID)) {
        IOLog("[J716F audio] adsp smmu cfg failed: %s\n", err);
        return -102;
    }
    g.adspSmmuReady = true;
    return 0;
}

/* ---- Play a safe 1.5s stereo sine tone (440 Hz L / 554 Hz R) through PRI_MI2S + 4x CS35L41 ---- */
int playTestToneLocked() {
    if (g.svcRunning) return -16; /* busy serving CoreAudio */
    g.toneStage = 1;
    g.toneErr = 0;
    g.toneBufsSent = 0;

    int rc = bootAdspLocked();
    if (rc != 0) { g.toneErr = rc; return rc; }

    g.toneStage = 2;
    if (!configPriMi2sPins()) { g.toneErr = -12; return -12; }

    g.toneStage = 3;
    rc = probeAmpsLocked(true);
    if (rc != 0) { g.toneErr = rc; return rc; }

    /* Allocate 64 KiB physically contiguous <4 GiB audio DMA buffer (4 x 16 KiB periods = ~85 ms/period) */
    constexpr uint32_t kPeriodBytes = 16384u; /* 4096 stereo S16 frames = 85.33 ms @ 48 kHz */
    constexpr uint32_t kNumPeriods = 4u;
    constexpr uint32_t kTotalDmaBytes = kPeriodBytes * kNumPeriods;

    IOBufferMemoryDescriptor *pcmBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kTotalDmaBytes, 0xFFFFFFF000ULL);
    if (!pcmBuf || pcmBuf->prepare() != kIOReturnSuccess) {
        if (pcmBuf) pcmBuf->release();
        g.toneErr = -12;
        return -12;
    }
    addr64_t segLen = 0;
    const uint64_t pcmPa = pcmBuf->getPhysicalSegment(0, &segLen);
    uint8_t *pcmVa = static_cast<uint8_t *>(pcmBuf->getBytesNoCopy());
    if (!pcmPa || !pcmVa || segLen < kTotalDmaBytes || (pcmPa + kTotalDmaBytes) > 0x100000000ULL) {
        pcmBuf->release();
        g.toneErr = -14;
        return -14;
    }

    /* Configure apps_smmu pass-through for ADSP audio stream SID 0x1801; Q6ASM expects
     * stream index (SID & 0xF = 1) in upper 32 bits (matching SM8250 msm-audio-ion / q6asm-dai). */
    rc = setupAdspSmmuLocked(pcmPa, kTotalDmaBytes);
    if (rc != 0) {
        pcmBuf->release();
        g.toneErr = rc;
        return rc;
    }
    const uint64_t sidIdx = static_cast<uint64_t>(J716F_AUDIO_ADSP_SMMU_SID & J716F_AUDIO_ADSP_SMMU_SID_MASK);
    const uint64_t dspAddr = pcmPa | (sidIdx << 32);
    g.lastDspAddr = dspAddr;

    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = 0u, plen = 0u;
    uint16_t coppId = 0u;
    uint32_t memHandle = 0u;
    bool afeStarted = false, admOpened = false, asmOpened = false, ampsPowered = false;

    /* 1. Q6AFE: enable PRI_MI2S_IBIT (1.536 MHz), configure I2S SD1 stereo, start port */
    g.toneStage = 4;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                       Q6_AFE_CLK_ID_PRI_MI2S_IBIT, J716F_AUDIO_BCLK_HZ, 1u);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.toneStage = 5;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_i2s_cfg(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                     Q6_AFE_I2S_SD1, Q6_AFE_I2S_STEREO,
                                     Q6_AFE_I2S_WS_SRC_INTERNAL, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.toneStage = 6;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_START, Q6_AFE_PORT_PRI_MI2S_RX);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    afeStarted = true;

    /* 2. Power up all present CS35L41 amplifiers now that PRI_MI2S BCLK is live */
    g.toneStage = 7;
    {
        J716fCsStep upSteps[CS35L41_MAX_STEPS];
        const unsigned upN = j716f_cs35l41_power_up_program(upSteps);
        for (unsigned i = 0; i < J716F_CS35L41_COUNT; ++i) {
            if (!g.amps[i].present) continue;
            uint32_t stReads[2] = {};
            g.amps[i].lastRc = csRunProgram(g.amps[i].addr, upSteps, upN, stReads, 2u);
            g.amps[i].irq1 = stReads[0];
        }
        ampsPowered = true;
    }

    /* 3. Q6ADM: open playback COPP on PRI_MI2S_RX */
    g.toneStage = 8;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_open_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                     J716F_AUDIO_CHANNELS, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ADM_CMDRSP_DEVICE_OPEN_V5, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    {
        J716fAdmOpenRsp admRsp = {};
        if (j716f_apr_decode_adm_open_rsp(&rsp, &admRsp) != 0 || admRsp.status != 0u) {
            rc = admRsp.status ? -static_cast<int>(admRsp.status) : -71;
            goto cleanup;
        }
        coppId = admRsp.copp_id;
        g.lastCoppId = coppId;
        admOpened = true;
    }

    /* 4. Q6ASM: open write stream (session 1, stream 1), map shared DMA memory, set PCM format */
    g.toneStage = 9;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_open_write_v3(pkt, sizeof(pkt), tok, 1u, 1u, J716F_AUDIO_BITS);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    asmOpened = true;

    g.toneStage = 10;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_mem_map(pkt, sizeof(pkt), tok, 1u, dspAddr, kTotalDmaBytes);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ASM_CMDRSP_SHARED_MEM_MAP, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    {
        J716fAsmMapRsp mapRsp = {};
        if (j716f_apr_decode_asm_map_rsp(&rsp, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
            rc = -71;
            goto cleanup;
        }
        memHandle = mapRsp.mem_map_handle;
        g.lastMemHandle = memHandle;
    }

    g.toneStage = 11;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_media_fmt_pcm(pkt, sizeof(pkt), tok, 1u, 1u,
                                           J716F_AUDIO_CHANNELS, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    /* 5. Q6ADM: route ASM session 1 -> PRI_MI2S_RX COPP */
    g.toneStage = 12;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_matrix_map(pkt, sizeof(pkt), tok, 1u, coppId);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    /* 6. Q6ASM: RUN stream and submit 18 periods (~1.54 s) of 440/554 Hz sine wave */
    g.toneStage = 13;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_run_v2(pkt, sizeof(pkt), tok, 1u, 1u);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.toneStage = 14;
    {
        uint32_t phaseL = 0u, phaseR = 0u;
        const uint32_t startDone = g.writeDoneCount;
        constexpr uint32_t kTotalPeriods = 18u;
        for (uint32_t p = 0; p < kTotalPeriods; ++p) {
            /* Keep at most kNumPeriods buffers in flight */
            const uint32_t waitT0 = nowMs();
            while (p >= kNumPeriods && (g.writeDoneCount - startDone) <= (p - kNumPeriods)) {
                if (nowMs() - waitT0 > 1000u) break;
                IOSleep(5);
            }
            const uint32_t slot = p % kNumPeriods;
            const uint32_t off = slot * kPeriodBytes;
            j716f_audio_gen_tone_s16le(reinterpret_cast<int16_t *>(pcmVa + off),
                                       kPeriodBytes / 4u, J716F_AUDIO_SAMPLE_RATE,
                                       440u, 554u, 4096, &phaseL, &phaseR);
            cacheRange(pcmVa + off, kPeriodBytes, 0);
            tok = ++g.aprTokenSeq;
            plen = j716f_q6asm_build_write_v2(pkt, sizeof(pkt), tok, 1u, 1u,
                                              dspAddr + off, memHandle, kPeriodBytes, p + 1u);
            int wrc = QcomGlinkAgain;
            const uint32_t sendT0 = nowMs();
            while (nowMs() - sendT0 < 500u) {
                if (g.glinkLock) IOLockLock(g.glinkLock);
                wrc = qcom_glink_send(&g.glink, g.aprCh, pkt, plen);
                if (g.glinkLock) IOLockUnlock(g.glinkLock);
                if (wrc != QcomGlinkAgain) break;
                IOSleep(2);
            }
            if (wrc != QcomGlinkOk) { rc = wrc; break; }
            ++g.glinkTx;
            ++g.toneBufsSent;
        }
        /* Wait briefly for remaining queued periods to finish playing */
        const uint32_t drainT0 = nowMs();
        while ((g.writeDoneCount - startDone) < g.toneBufsSent && nowMs() - drainT0 < 1200u) {
            IOSleep(10);
        }
    }
    g.toneStage = 15;

cleanup:
    if (rc != 0) {
        IOLog("[J716F audio] tone failed at stg=%d rc=%d\n", g.toneStage, rc);
    }
    if (ampsPowered) {
        J716fCsStep dnSteps[CS35L41_MAX_STEPS];
        const unsigned dnN = j716f_cs35l41_power_down_program(dnSteps);
        for (unsigned i = 0; i < J716F_CS35L41_COUNT; ++i) {
            if (!g.amps[i].present) continue;
            (void)csRunProgram(g.amps[i].addr, dnSteps, dnN, nullptr, 0u);
        }
    }
    if (asmOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_close(pkt, sizeof(pkt), tok, 1u, 1u);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (memHandle) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_mem_unmap(pkt, sizeof(pkt), tok, 1u, memHandle);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (admOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6adm_build_close_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX, coppId);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (afeStarted) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_STOP, Q6_AFE_PORT_PRI_MI2S_RX);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                           Q6_AFE_CLK_ID_PRI_MI2S_IBIT, 0u, 0u);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    pcmBuf->release();
    g.toneErr = rc;
    return rc;
}

/* ---- Stage D3/D4: CoreAudio AudioServerPlugIn service (J716fAudio IOService) ---- */
constexpr uint32_t kSvcPeriodFrames = J716F_AUDIO_PERIOD_FRAMES; /* 480 frames = 10 ms */
constexpr uint32_t kSvcPeriodBytes  = kSvcPeriodFrames * J716F_AUDIO_OUT_CHANNELS * 2u; /* 1920 B */
constexpr uint32_t kSvcCapBytes     = kSvcPeriodFrames * J716F_AUDIO_IN_CHANNELS * 2u;  /* 960 B */
constexpr uint32_t kSvcSlots        = 8u;
constexpr uint32_t kSvcInFlight     = 4u;
constexpr uint32_t kSvcDmaBytes     = 65536u;
constexpr uint32_t kSvcOutDmaBytes  = 32768u; /* [0 .. 32 KiB) playback */
constexpr uint32_t kSvcCapDmaOff    = 32768u; /* [32 .. 64 KiB) capture */
constexpr uint32_t kSvcCapDmaBytes  = 32768u;
constexpr uint32_t kSvcRingFrames   = J716F_AUDIO_RING_FRAMES;
constexpr uint32_t kSvcLeadFrames   = 30u * kSvcPeriodFrames; /* 300 ms */
constexpr uint32_t kSvcKeepMs       = 5000u;
constexpr int64_t  kSvcDriftLimit   = 3 * static_cast<int64_t>(kSvcPeriodFrames);

/* ---- Stage D4: PM8150B SPMI GPIO helper for DMIC_EN (GPIO 12) & DMIC_SEL (GPIO 1) ---- */
int spmiWaitDone(volatile uint32_t *eng) {
    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = eng[0x08u / 4u];
        if (st & 1u) return (st & 0xEu) ? 2 : 0;
    }
    return 1;
}

int spmiRead8(volatile uint32_t *obs, uint8_t reg, uint8_t *out) {
    if (!obs || !out) return 3;
    obs[0x00u / 4u] = (1u << 27) | (static_cast<uint32_t>(reg) << 4);
    const int rc = spmiWaitDone(obs);
    if (!rc) *out = static_cast<uint8_t>(obs[0x18u / 4u]);
    return rc;
}

int spmiWrite8(volatile uint32_t *chnl, uint8_t reg, uint8_t val) {
    if (!chnl) return 3;
    chnl[0x10u / 4u] = val;
    chnl[0x00u / 4u] = static_cast<uint32_t>(reg) << 4;
    return spmiWaitDone(chnl);
}

/* Packs diagnostic word: (owner<<28)|(subtype<<20)|(before44<<12)|(after44<<4)|(rc&0xF) */
uint32_t configPm8150bGpioOut(uint16_t ppid, bool high) {
    Window coreW, cnfgW;
    if (!mapWindow(coreW, J716F_AUDIO_SPMI_CORE_PHYS, 0x2000u) ||
        !mapWindow(cnfgW, J716F_AUDIO_SPMI_CNFG_PHYS, 0x2000u)) {
        unmapWindow(coreW);
        unmapWindow(cnfgW);
        return 0xFu;
    }
    volatile uint32_t *core = reinterpret_cast<volatile uint32_t *>(coreW.va);
    volatile uint32_t *cnfg = reinterpret_cast<volatile uint32_t *>(cnfgW.va);
    const uint32_t apids = core[1] & 0x7FFu;
    int apid = -1, owner = 15;
    for (uint32_t i = 0; i < apids && i < 512u; ++i) {
        const uint32_t m = core[(0x0900u + 4u * i) / 4u];
        if (!m || ((m >> 8) & 0xFFFu) != ppid) continue;
        const int own = static_cast<int>(cnfg[(0x0700u + 4u * i) / 4u] & 7u);
        if (apid < 0 || own == 0) { apid = static_cast<int>(i); owner = own; }
    }
    unmapWindow(cnfgW);
    unmapWindow(coreW);
    if (apid < 0) return 0xEu;

    uint8_t subtype = 0u, before44 = 0u, after44 = 0u;
    int rc = 0;
    const uint64_t obsPhys = J716F_AUDIO_SPMI_OBSRVR_PHYS + 0x80ULL * static_cast<uint64_t>(apid);
    Window obsW;
    if (mapWindow(obsW, obsPhys & ~0xFFFULL, 0x1000u)) {
        volatile uint32_t *obs = reinterpret_cast<volatile uint32_t *>(obsW.va + (obsPhys & 0xFFFu));
        (void)spmiRead8(obs, 0x05u, &subtype);
        rc = spmiRead8(obs, 0x44u, &before44);
        after44 = before44;
        if (rc == 0 && owner == 0) {
            Window chW;
            const uint64_t chPhys = J716F_AUDIO_SPMI_CHNLS_PHYS + 0x10000ULL * static_cast<uint64_t>(apid);
            if (mapWindow(chW, chPhys, 0x1000u)) {
                volatile uint32_t *ch = reinterpret_cast<volatile uint32_t *>(chW.va);
                const uint8_t outSrc = high ? 0x80u : 0x00u;
                rc = spmiWrite8(ch, 0x40u, 0x01u); /* MODE_CTL: digital output */
                if (!rc) rc = spmiWrite8(ch, 0x42u, 0x05u); /* DIG_PULL_CTL: no pull */
                if (!rc) rc = spmiWrite8(ch, 0x44u, outSrc); /* DIG_OUT_SRC_CTL: constant HIGH/LOW */
                if (!rc) rc = spmiWrite8(ch, 0x45u, 0x02u); /* DIG_OUT_DRV_CTL: CMOS medium */
                if (!rc) rc = spmiWrite8(ch, 0x46u, 0x80u); /* EN_CTL: enable */
                if (!rc) (void)spmiRead8(obs, 0x44u, &after44);
                unmapWindow(chW);
            } else {
                rc = 0xDu;
            }
        } else if (owner != 0) {
            rc = 0xCu;
        }
        unmapWindow(obsW);
    } else {
        rc = 0xBu;
    }
    return ((static_cast<uint32_t>(owner) & 0xFu) << 28) |
           (static_cast<uint32_t>(subtype) << 20) |
           (static_cast<uint32_t>(before44) << 12) |
           (static_cast<uint32_t>(after44) << 4) |
           (static_cast<uint32_t>(rc) & 0xFu);
}

bool popReadDone(J716fAsmReadDone *out) {
    if (!g.aprLock || !out) return false;
    bool got = false;
    IOLockLock(g.aprLock);
    if (g.readDoneTail != g.readDoneHead) {
        *out = g.readDoneQ[g.readDoneTail];
        g.readDoneTail = (g.readDoneTail + 1u) & 15u;
        got = true;
    }
    IOLockUnlock(g.aprLock);
    return got;
}

void drainReadDoneQueue() {
    if (!g.aprLock) return;
    IOLockLock(g.aprLock);
    g.readDoneTail = g.readDoneHead;
    IOLockUnlock(g.aprLock);
}

void selectBoleroDmicLocked(uint32_t dmicIdx) {
    if (!g.txMacroW.va) return;
    if (dmicIdx > 3u) dmicIdx = 0u;
    g.micDmicIdx = dmicIdx;
    constexpr uint32_t kDec = J716F_BOLERO_DECIMATOR;
    const uint32_t muxCfg0 = 0x0100u + 8u * kDec; /* CDC_TX_INP_MUX_ADC_MUX2_CFG0 = 0x0110 */
    const uint32_t muxCfg1 = 0x0104u + 8u * kDec; /* CDC_TX_INP_MUX_ADC_MUX2_CFG1 = 0x0114 */
    const uint32_t pathCtl = 0x0400u + 0x80u * kDec; /* CDC_TX2_TX_PATH_CTL = 0x0500 */
    const uint32_t pathCfg = 0x0404u + 0x80u * kDec; /* CDC_TX2_TX_PATH_CFG0 = 0x0504 */
    const uint32_t volCtl  = 0x040Cu + 0x80u * kDec; /* CDC_TX2_TX_VOL_CTL = 0x050C */
    const uint32_t sec2    = 0x0418u + 0x80u * kDec; /* CDC_TX2_TX_PATH_SEC2 = 0x0518 */

    /* Mute DEC2 while switching mux */
    wr32(g.txMacroW, pathCtl, (rd32(g.txMacroW, pathCtl) & ~0x3Fu) | 0x04u | 0x10u);
    /* Select MSM_DMIC (0) in CFG1, and DMIC0..DMIC3 (1..4) in CFG0 bits [7:4] */
    wr32(g.txMacroW, muxCfg1, rd32(g.txMacroW, muxCfg1) & ~0x3u);
    wr32(g.txMacroW, muxCfg0, (rd32(g.txMacroW, muxCfg0) & ~0xF0u) | (((dmicIdx + 1u) & 0xFu) << 4));
    /* ADC_DMIC_SEL = 1 (bit 7), HPF = 75 Hz (1 << 5), ADC_MODE = default (0) */
    wr32(g.txMacroW, pathCfg, (rd32(g.txMacroW, pathCfg) & ~0xE6u) | 0xA0u);
    /* Enable DEC2 clock (bit 5) at 48 kHz (0x04), keep muted during HPF reset */
    wr32(g.txMacroW, pathCtl, (rd32(g.txMacroW, pathCtl) & ~0x3Fu) | 0x20u | 0x10u | 0x04u);
    /* Toggle HPF zero-gate per lpass-tx-macro.c */
    wr32(g.txMacroW, sec2, rd32(g.txMacroW, sec2) & ~0x1u);
    IOSleep(2);
    wr32(g.txMacroW, sec2, (rd32(g.txMacroW, sec2) & ~0x3u) | 0x1u);
    IOSleep(6);
    /* +12 dB digital gain (0x0C) for clear MEMS voice level without clipping */
    wr32(g.txMacroW, volCtl, 0x0Cu);
    IOSleep(45);
    /* Unmute DEC2 */
    wr32(g.txMacroW, pathCtl, rd32(g.txMacroW, pathCtl) & ~0x10u);
}

int setupMicHardwareLocked(uint32_t dmicIdx) {
    if (dmicIdx > 3u) dmicIdx = 0u;
    if (g.micHwReady) {
        if (dmicIdx != g.micDmicIdx) selectBoleroDmicLocked(dmicIdx);
        return 0;
    }
    g.micStage = 1;
    g.micErr = 0;

    int rc = bootAdspLocked();
    if (rc != 0) { g.micErr = rc; return rc; }

    /* 1. Configure PM8150B DMIC_EN = LOW (active-low) & DMIC_SEL = HIGH */
    g.micStage = 2;
    g.micPmEnInfo  = configPm8150bGpioOut(J716F_PM8150B_DMIC_EN_PPID, false);
    g.micPmSelInfo = configPm8150bGpioOut(J716F_PM8150B_DMIC_SEL_PPID, true);

    /* 2. Q6AFE LPASS Core HW Votes (MACRO + DCODEC) — MUST succeed before touching 0x032x/0x033x MMIO! */
    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = 0u, plen = 0u;

    g.micStage = 3;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_lpass_hw_vote(pkt, sizeof(pkt), tok, Q6_AFE_LPASS_HW_MACRO_BLOCK, "lpass");
    rc = aprSendAndWait(pkt, plen, tok, Q6_AFE_CMDRSP_LPASS_HW_VOTE, &rsp, rspBuf, 1000u);
    if (rc != 0) { g.micErr = rc; return rc; }
    {
        J716fAfeVoteRsp vr = {};
        if (j716f_apr_decode_afe_vote_rsp(&rsp, &vr) == 0) g.micMacroVoteHandle = vr.client_handle;
    }

    g.micStage = 4;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_lpass_hw_vote(pkt, sizeof(pkt), tok, Q6_AFE_LPASS_HW_DCODEC_BLOCK, "lpass");
    rc = aprSendAndWait(pkt, plen, tok, Q6_AFE_CMDRSP_LPASS_HW_VOTE, &rsp, rspBuf, 1000u);
    if (rc != 0) { g.micErr = rc; return rc; }
    {
        J716fAfeVoteRsp vr = {};
        if (j716f_apr_decode_afe_vote_rsp(&rsp, &vr) == 0) g.micDcodecVoteHandle = vr.client_handle;
    }

    /* 3. Q6AFE Bolero VA & TX core MCLKs (19.2 MHz, fallback 9.6 MHz if refused) */
    g.micStage = 5;
    static const uint32_t kBoleroClks[4] = {
        Q6_AFE_CLK_ID_VA_CORE_MCLK,
        Q6_AFE_CLK_ID_VA_CORE_2X_MCLK,
        Q6_AFE_CLK_ID_TX_CORE_MCLK,
        Q6_AFE_CLK_ID_TX_CORE_NPL_MCLK,
    };
    g.micClkMask = 0u;
    for (unsigned i = 0; i < 4u; ++i) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, 0u, kBoleroClks[i], J716F_BOLERO_MCLK_HZ, 1u);
        int crc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
        if (crc != 0) {
            tok = ++g.aprTokenSeq;
            plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, 0u, kBoleroClks[i], 9600000u, 1u);
            crc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
            if (crc == 0) g.micClkMask |= (1u << (i + 4u));
        } else {
            g.micClkMask |= (1u << i);
        }
    }
    /* TX_CORE_MCLK (bit 2/6) and VA_CORE_MCLK (bit 0/4) must be running */
    if (!(g.micClkMask & 0x11u) || !(g.micClkMask & 0x44u)) {
        g.micErr = -5;
        return -5;
    }

    /* 4. Map LPI TLMM (0x033C0000), VA Macro (0x03370000), and TX Macro (0x03220000) */
    g.micStage = 6;
    if (!mapWindow(g.lpiTlmmW, J716F_LPASS_LPI_TLMM_PHYS, J716F_LPASS_LPI_TLMM_SIZE) ||
        !mapWindow(g.vaMacroW, J716F_LPASS_VA_MACRO_PHYS, J716F_LPASS_VA_MACRO_SIZE) ||
        !mapWindow(g.txMacroW, J716F_LPASS_TX_MACRO_PHYS, J716F_LPASS_TX_MACRO_SIZE)) {
        g.micErr = -12;
        return -12;
    }

    /* 5. Configure LPI TLMM DMIC01 (GPIO 6 CLK / 7 DATA) & DMIC23 (GPIO 8 CLK / 9 DATA)
     *    func=1 (0x04), 8 mA (0xC0), CLK=output-high (OE 0x200, VAL 0x2), DATA=input (OE 0) */
    g.micStage = 7;
    wr32(g.lpiTlmmW, J716F_LPI_GPIO_DMIC01_CLK  * J716F_LPASS_LPI_STRIDE + 4u, 0x002u);
    wr32(g.lpiTlmmW, J716F_LPI_GPIO_DMIC01_CLK  * J716F_LPASS_LPI_STRIDE + 0u, 0x2C4u);
    wr32(g.lpiTlmmW, J716F_LPI_GPIO_DMIC01_DATA * J716F_LPASS_LPI_STRIDE + 0u, 0x0C4u);
    wr32(g.lpiTlmmW, J716F_LPI_GPIO_DMIC23_CLK  * J716F_LPASS_LPI_STRIDE + 4u, 0x002u);
    wr32(g.lpiTlmmW, J716F_LPI_GPIO_DMIC23_CLK  * J716F_LPASS_LPI_STRIDE + 0u, 0x2C4u);
    wr32(g.lpiTlmmW, J716F_LPI_GPIO_DMIC23_DATA * J716F_LPASS_LPI_STRIDE + 0u, 0x0C4u);

    /* 6. Enable Bolero VA macro fsgen + DMIC0 (DMIC0/1) & DMIC1 (DMIC2/3) 2.4 MHz clocks */
    g.micStage = 8;
    const uint32_t id0 = rd32(g.vaMacroW, 0x00C0u) & 0xFFu;
    const uint32_t id1 = rd32(g.vaMacroW, 0x00C4u) & 0xFFu;
    const uint32_t id2 = rd32(g.vaMacroW, 0x00C8u) & 0xFFu;
    g.micVaCoreId = (id0 << 16) | (id1 << 8) | id2;

    wr32(g.vaMacroW, 0x0000u, rd32(g.vaMacroW, 0x0000u) | 0x01u); /* MCLK_CONTROL_EN */
    wr32(g.vaMacroW, 0x0004u, rd32(g.vaMacroW, 0x0004u) | 0x03u); /* FS_CNT EN | CLR */
    wr32(g.vaMacroW, 0x0004u, (rd32(g.vaMacroW, 0x0004u) & ~0x02u) | 0x01u); /* release CLR */
    wr32(g.vaMacroW, 0x0080u, rd32(g.vaMacroW, 0x0080u) | 0x02u); /* FS_BROADCAST_EN */
    wr32(g.vaMacroW, 0x0094u, rd32(g.vaMacroW, 0x0094u) & ~(1u << 7)); /* clear RESET_ALL_DMICS */
    const uint32_t dmicCtl = (J716F_BOLERO_DMIC_DIV_2P4M << 1) | 1u; /* DIV4 (2.4 MHz) + ENABLE */
    wr32(g.vaMacroW, 0x0084u, (rd32(g.vaMacroW, 0x0084u) & ~0xFu) | dmicCtl); /* DMIC0/1 clk */
    wr32(g.vaMacroW, 0x0088u, (rd32(g.vaMacroW, 0x0088u) & ~0xFu) | dmicCtl); /* DMIC2/3 clk */

    /* 7. Enable Bolero TX macro MCLK + FS counter & select DMIC on DEC2 */
    g.micStage = 9;
    wr32(g.txMacroW, 0x0090u, rd32(g.txMacroW, 0x0090u) | 0x01u); /* FREQ_MCLK = 9.6 MHz */
    wr32(g.txMacroW, 0x0000u, rd32(g.txMacroW, 0x0000u) | 0x01u); /* MCLK_CONTROL_EN */
    wr32(g.txMacroW, 0x0004u, rd32(g.txMacroW, 0x0004u) | 0x01u); /* FS_CNT_EN */
    selectBoleroDmicLocked(dmicIdx);

    g.micHwReady = true;
    g.micStage = 10;
    IOLog("[J716F audio] Bolero DMIC%u ready (va=0x%06x clks=0x%x pm_en=0x%08x pm_sel=0x%08x)\n",
          dmicIdx, g.micVaCoreId, g.micClkMask, g.micPmEnInfo, g.micPmSelInfo);
    return 0;
}

uint64_t div128by64(uint64_t hi, uint64_t lo, uint64_t d) {
    if (d == 0ULL) return 0ULL;
    uint64_t q = 0ULL;
    uint64_t r = hi % d;
    for (int i = 63; i >= 0; --i) {
        const uint64_t bit = (lo >> i) & 1ULL;
        const bool carry = (r >> 63) != 0ULL;
        r = (r << 1) | bit;
        if (carry || r >= d) {
            r -= d;
            q |= (1ULL << i);
        }
    }
    return q;
}

uint64_t svcFramesNow() {
    if (!g.svcCtl || !g.svcCtl->ticks_per_frame_q32) return 0ULL;
    const uint64_t now = mach_absolute_time();
    const uint64_t anchor = g.svcCtl->out_anchor_host;
    if (now <= anchor) return 0ULL;
    const uint64_t dt = now - anchor;
    return div128by64(dt >> 32, dt << 32, g.svcCtl->ticks_per_frame_q32);
}

void svcNotePeak(const int16_t *p, uint32_t count, unsigned shift = 0u) {
    int32_t peak = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t v = p[i] < 0 ? -static_cast<int32_t>(p[i]) : static_cast<int32_t>(p[i]);
        if (v > peak) peak = v;
    }
    if (peak > 0x7FFF) peak = 0x7FFF;
    const uint32_t cur = static_cast<uint32_t>(j716f_audio_service_stats[7]);
    if (static_cast<uint32_t>(peak) > ((cur >> shift) & 0xFFFFu)) {
        j716f_audio_service_stats[7] = static_cast<int32_t>(
            (cur & ~(0xFFFFu << shift)) | (static_cast<uint32_t>(peak) << shift));
    }
}

void svcSyncCapture() {
    const int64_t gap = static_cast<int64_t>(svcFramesNow()) - static_cast<int64_t>(g.capPos);
    if (g.capDone < 2u * kSvcInFlight) return;
    if (g.capDone == 2u * kSvcInFlight) {
        g.capBaseGap = gap;
        return;
    }
    const int64_t drift = gap - g.capBaseGap;
    if (drift > kSvcDriftLimit || drift < -kSvcDriftLimit) {
        const int64_t next = static_cast<int64_t>(g.capPos) + drift;
        g.capPos = (next > 0) ? static_cast<uint64_t>(next) : 0ULL;
        ++g.capResyncs;
    }
}

void svcSyncPlayback() {
    const uint64_t now = svcFramesNow();
    const uint64_t played = g.svcDone - g.svcFirst;
    const int64_t lead = static_cast<int64_t>(g.svcNext * kSvcPeriodFrames) - static_cast<int64_t>(now);
    if (played < 2u * kSvcInFlight) return;
    if (played == 2u * kSvcInFlight) {
        g.svcBaseLead = lead;
        const int64_t want = lead + 2 * static_cast<int64_t>(kSvcPeriodFrames);
        g.svcCtl->lead_frames = static_cast<uint32_t>(
            want < static_cast<int64_t>(kSvcLeadFrames) ? static_cast<int64_t>(kSvcLeadFrames)
            : want > 24000 ? 24000 : want);
        return;
    }
    const int64_t drift = lead - g.svcBaseLead;
    if (drift > kSvcDriftLimit || drift < -kSvcDriftLimit) {
        const int64_t target = static_cast<int64_t>(now) + g.svcBaseLead + static_cast<int64_t>(kSvcPeriodFrames / 2u);
        g.svcNext = (target > 0) ? (static_cast<uint64_t>(target) / kSvcPeriodFrames) : 0ULL;
        ++g.svcResyncs;
    }
}

bool svcSubmitPeriod(uint64_t n) {
    if (!g.svcRunning || !g.svcDmaVa || !g.svcOutRing || !g.svcCtl || !g.aprCh) return false;
    const uint32_t slot = static_cast<uint32_t>(n % kSvcSlots);
    const uint32_t off = slot * kSvcPeriodBytes;
    int16_t *dst = reinterpret_cast<int16_t *>(g.svcDmaVa + off);
    const uint32_t at = static_cast<uint32_t>((n * kSvcPeriodFrames) % kSvcRingFrames);
    const uint32_t head = (kSvcRingFrames - at < kSvcPeriodFrames) ? (kSvcRingFrames - at) : kSvcPeriodFrames;

    memcpy(dst, g.svcOutRing + at * J716F_AUDIO_OUT_CHANNELS, head * J716F_AUDIO_OUT_CHANNELS * 2u);
    if (head < kSvcPeriodFrames) {
        memcpy(dst + head * J716F_AUDIO_OUT_CHANNELS, g.svcOutRing,
               (kSvcPeriodFrames - head) * J716F_AUDIO_OUT_CHANNELS * 2u);
    }
    /* Clear consumed frames so multiple CoreAudio IO contexts mix cleanly without stale wrap audio. */
    memset(g.svcOutRing + at * J716F_AUDIO_OUT_CHANNELS, 0, head * J716F_AUDIO_OUT_CHANNELS * 2u);
    if (head < kSvcPeriodFrames) {
        memset(g.svcOutRing, 0, (kSvcPeriodFrames - head) * J716F_AUDIO_OUT_CHANNELS * 2u);
    }

    uint64_t recent = 0;
    nanoseconds_to_absolutetime(100000000ULL, &recent);
    const uint32_t want = __atomic_load_n(&g.svcWant, __ATOMIC_ACQUIRE);
    if ((want & J716fAudioOutputRunning) &&
        mach_absolute_time() - g.svcCtl->out_written_host < recent &&
        g.svcCtl->out_written < (n + 1u) * kSvcPeriodFrames) {
        g.svcCtl->out_late = g.svcCtl->out_late + 1u;
    } else if ((want & J716fAudioOutputRunning) && g.svcCtl->out_written >= (n + 1u) * kSvcPeriodFrames) {
        uint32_t run = 0u, longest = 0u, loud = 0u;
        for (uint32_t i = 0; i < kSvcPeriodFrames; ++i) {
            const bool quiet = (dst[2u * i] == 0 && dst[2u * i + 1u] == 0);
            run = quiet ? (run + 1u) : 0u;
            if (run > longest) longest = run;
            if (!quiet) ++loud;
        }
        if (longest >= 64u && loud) g.svcCtl->out_holes = g.svcCtl->out_holes + 1u;
    }
    svcNotePeak(dst, kSvcPeriodFrames * J716F_AUDIO_OUT_CHANNELS);
    cacheRange(dst, kSvcPeriodBytes, 0);

    uint8_t pkt[128];
    const uint32_t tok = ++g.aprTokenSeq;
    const uint32_t plen = j716f_q6asm_build_write_v2(pkt, sizeof(pkt), tok, 1u, 1u,
                                                     g.svcDspAddr + off, g.svcMemHandle,
                                                     kSvcPeriodBytes, static_cast<uint32_t>(n + 1u));
    int wrc = QcomGlinkAgain;
    const uint32_t t0 = nowMs();
    while (nowMs() - t0 < 200u) {
        if (g.glinkLock) IOLockLock(g.glinkLock);
        wrc = qcom_glink_send(&g.glink, g.aprCh, pkt, plen);
        if (g.glinkLock) IOLockUnlock(g.glinkLock);
        if (wrc != QcomGlinkAgain) break;
        IOSleep(1);
    }
    if (wrc != QcomGlinkOk) {
        g.svcLastErr = wrc;
        return false;
    }
    ++g.glinkTx;
    ++g.svcSentTotal;
    ++g.svcInFlight;
    return true;
}

int svcOpenOutputLocked() {
    if (g.svcRunning) return 0;
    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = 0u, plen = 0u;
    int rc = 0;
    bool afeStarted = false, admOpened = false, asmOpened = false, ampsUp = false;
    uint16_t coppId = 0u;
    uint32_t memHandle = 0u;

    /* 1. Q6AFE PRI_MI2S_RX clock + I2S SD1 stereo + start */
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                       Q6_AFE_CLK_ID_PRI_MI2S_IBIT, J716F_AUDIO_BCLK_HZ, 1u);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_i2s_cfg(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                     Q6_AFE_I2S_SD1, Q6_AFE_I2S_STEREO,
                                     Q6_AFE_I2S_WS_SRC_INTERNAL, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_START, Q6_AFE_PORT_PRI_MI2S_RX);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    afeStarted = true;

    /* 2. Power up all present CS35L41 amps */
    {
        J716fCsStep upSteps[CS35L41_MAX_STEPS];
        const unsigned upN = j716f_cs35l41_power_up_program(upSteps);
        for (unsigned i = 0; i < J716F_CS35L41_COUNT; ++i) {
            if (!g.amps[i].present) continue;
            uint32_t stReads[2] = {};
            g.amps[i].lastRc = csRunProgram(g.amps[i].addr, upSteps, upN, stReads, 2u);
            g.amps[i].irq1 = stReads[0];
        }
        ampsUp = true;
    }

    /* 3. Q6ADM open COPP */
    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_open_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                     J716F_AUDIO_CHANNELS, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ADM_CMDRSP_DEVICE_OPEN_V5, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    {
        J716fAdmOpenRsp admRsp = {};
        if (j716f_apr_decode_adm_open_rsp(&rsp, &admRsp) != 0 || admRsp.status != 0u) {
            rc = admRsp.status ? -static_cast<int>(admRsp.status) : -71;
            goto fail;
        }
        coppId = admRsp.copp_id;
        admOpened = true;
    }

    /* 4. Q6ASM open write stream + map shared 64 KiB DMA buffer + media format + route + run */
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_open_write_v3(pkt, sizeof(pkt), tok, 1u, 1u, J716F_AUDIO_BITS);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    asmOpened = true;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_mem_map(pkt, sizeof(pkt), tok, 1u, g.svcDspAddr, kSvcOutDmaBytes);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ASM_CMDRSP_SHARED_MEM_MAP, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    {
        J716fAsmMapRsp mapRsp = {};
        if (j716f_apr_decode_asm_map_rsp(&rsp, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
            rc = -71;
            goto fail;
        }
        memHandle = mapRsp.mem_map_handle;
    }

    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_media_fmt_pcm(pkt, sizeof(pkt), tok, 1u, 1u,
                                           J716F_AUDIO_CHANNELS, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_matrix_map(pkt, sizeof(pkt), tok, 1u, coppId);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_run_v2(pkt, sizeof(pkt), tok, 1u, 1u);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    g.svcCoppId = coppId;
    g.svcMemHandle = memHandle;
    g.lastCoppId = coppId;
    g.lastMemHandle = memHandle;
    memset(g.svcOutRing, 0, kSvcRingFrames * J716F_AUDIO_OUT_CHANNELS * 2u);
    (void)__atomic_exchange_n(&g.svcWriteDonePending, 0u, __ATOMIC_ACQ_REL);
    g.svcNext = g.svcDone = g.svcFirst = (svcFramesNow() + kSvcPeriodFrames - 1u) / kSvcPeriodFrames;
    g.svcCtl->out_frames = 0ULL;
    g.svcInFlight = 0u;
    g.svcRunning = true;
    while (g.svcInFlight < kSvcInFlight && svcSubmitPeriod(g.svcNext)) ++g.svcNext;
    __atomic_or_fetch(&g.svcCtl->state, J716fAudioOutputRunning, __ATOMIC_ACQ_REL);
    ++g.svcStarts;
    g.svcLastErr = 0;
    return 0;

fail:
    g.svcLastErr = rc;
    IOLog("[J716F audio] svcOpenOutput failed rc=%d\n", rc);
    if (ampsUp) {
        J716fCsStep dnSteps[CS35L41_MAX_STEPS];
        const unsigned dnN = j716f_cs35l41_power_down_program(dnSteps);
        for (unsigned i = 0; i < J716F_CS35L41_COUNT; ++i) {
            if (g.amps[i].present) (void)csRunProgram(g.amps[i].addr, dnSteps, dnN, nullptr, 0u);
        }
    }
    if (asmOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_close(pkt, sizeof(pkt), tok, 1u, 1u);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (memHandle) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_mem_unmap(pkt, sizeof(pkt), tok, 1u, memHandle);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (admOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6adm_build_close_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX, coppId);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (afeStarted) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_STOP, Q6_AFE_PORT_PRI_MI2S_RX);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                           Q6_AFE_CLK_ID_PRI_MI2S_IBIT, 0u, 0u);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    return rc;
}

void svcCloseOutputLocked() {
    if (!g.svcRunning) return;
    g.svcRunning = false;
    __atomic_and_fetch(&g.svcCtl->state, ~J716fAudioOutputRunning, __ATOMIC_ACQ_REL);

    J716fCsStep dnSteps[CS35L41_MAX_STEPS];
    const unsigned dnN = j716f_cs35l41_power_down_program(dnSteps);
    for (unsigned i = 0; i < J716F_CS35L41_COUNT; ++i) {
        if (g.amps[i].present) (void)csRunProgram(g.amps[i].addr, dnSteps, dnN, nullptr, 0u);
    }

    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = ++g.aprTokenSeq;
    uint32_t plen = j716f_q6asm_build_close(pkt, sizeof(pkt), tok, 1u, 1u);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);

    if (g.svcMemHandle) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_mem_unmap(pkt, sizeof(pkt), tok, 1u, g.svcMemHandle);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
        g.svcMemHandle = 0u;
    }

    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_close_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX, g.svcCoppId);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);

    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_STOP, Q6_AFE_PORT_PRI_MI2S_RX);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);

    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_clock_set(pkt, sizeof(pkt), tok, Q6_AFE_PORT_PRI_MI2S_RX,
                                       Q6_AFE_CLK_ID_PRI_MI2S_IBIT, 0u, 0u);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    ++g.svcStops;
}

/* ---- Stage D4: Q6ASM Session 2 continuous capture (TX_CODEC_DMA_TX_3 -> CoreAudio inRing) ---- */
bool svcAskCapturePeriod(uint64_t n) {
    if (!g.capRunning || !g.svcDmaVa || !g.aprCh || !g.capMemHandle) return false;
    const uint32_t slot = static_cast<uint32_t>(n % kSvcSlots);
    const uint32_t off = kSvcCapDmaOff + slot * kSvcCapBytes;
    cacheRange(g.svcDmaVa + off, kSvcCapBytes, 1); /* clean+inval before DSP DMA write */

    uint8_t pkt[128];
    const uint32_t tok = static_cast<uint32_t>(n & 0xFFFFu);
    const uint32_t plen = j716f_q6asm_build_read_v2(pkt, sizeof(pkt), tok, 2u, 1u,
                                                    g.svcDspAddr + off, g.capMemHandle,
                                                    kSvcCapBytes, static_cast<uint32_t>(n + 1u));
    int wrc = QcomGlinkAgain;
    const uint32_t t0 = nowMs();
    while (nowMs() - t0 < 200u) {
        if (g.glinkLock) IOLockLock(g.glinkLock);
        wrc = qcom_glink_send(&g.glink, g.aprCh, pkt, plen);
        if (g.glinkLock) IOLockUnlock(g.glinkLock);
        if (wrc != QcomGlinkAgain) break;
        IOSleep(1);
    }
    if (wrc != QcomGlinkOk) {
        g.capLastErr = wrc;
        return false;
    }
    ++g.glinkTx;
    ++g.capInFlight;
    return true;
}

int svcOpenInputLocked() {
    if (g.capRunning) return 0;
    if (!g.micHwReady) {
        const int hrc = setupMicHardwareLocked(g.micDmicIdx);
        if (hrc != 0) { g.capLastErr = hrc; return hrc; }
    }
    if (!g.svcDmaVa || !g.svcInRing || !g.svcCtl) return -12;

    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = 0u, plen = 0u;
    int rc = 0;
    bool afeStarted = false, admOpened = false, asmOpened = false;
    uint16_t coppId = 0u;
    uint32_t memHandle = 0u;

    /* 1. Q6AFE: configure & start TX_CODEC_DMA_TX_3 (0xB037, mono 48 kHz S16, DEC2 bitmask) */
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_cdc_dma_cfg(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3,
                                         J716F_AUDIO_SAMPLE_RATE, J716F_AUDIO_BITS,
                                         J716F_AUDIO_IN_CHANNELS, 1u << J716F_BOLERO_DECIMATOR);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_START, Q6_AFE_PORT_TX_CODEC_DMA_TX_3);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    afeStarted = true;

    /* 2. Q6ADM: open LIVE_REC COPP on TX_CODEC_DMA_TX_3 */
    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_open_v5_path(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3,
                                          Q6_ADM_PATH_LIVE_REC, J716F_AUDIO_IN_CHANNELS,
                                          J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ADM_CMDRSP_DEVICE_OPEN_V5, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    {
        J716fAdmOpenRsp admRsp = {};
        if (j716f_apr_decode_adm_open_rsp(&rsp, &admRsp) != 0 || admRsp.status != 0u) {
            rc = admRsp.status ? -static_cast<int>(admRsp.status) : -71;
            goto fail;
        }
        coppId = admRsp.copp_id;
        admOpened = true;
    }

    /* 3. Q6ASM session 2: open read v3, map upper 32 KiB DMA half, set PCM enc cfg, route TX, run */
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_open_read_v3(pkt, sizeof(pkt), tok, 2u, 1u, J716F_AUDIO_BITS);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    asmOpened = true;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_mem_map(pkt, sizeof(pkt), tok, 2u, g.svcDspAddr + kSvcCapDmaOff, kSvcCapDmaBytes);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ASM_CMDRSP_SHARED_MEM_MAP, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;
    {
        J716fAsmMapRsp mapRsp = {};
        if (j716f_apr_decode_asm_map_rsp(&rsp, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
            rc = -71;
            goto fail;
        }
        memHandle = mapRsp.mem_map_handle;
    }

    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_enc_cfg_pcm(pkt, sizeof(pkt), tok, 2u, 1u,
                                         J716F_AUDIO_IN_CHANNELS, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_matrix_map_dir(pkt, sizeof(pkt), tok, Q6_ADM_MATRIX_AUDIO_TX, 2u, coppId);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    drainReadDoneQueue();
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_run_v2(pkt, sizeof(pkt), tok, 2u, 1u);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto fail;

    g.capCoppId = coppId;
    g.capMemHandle = memHandle;
    memset(g.svcInRing, 0, kSvcRingFrames * J716F_AUDIO_IN_CHANNELS * 2u);
    g.capPos = svcFramesNow();
    g.svcCtl->in_written = g.capPos;
    g.svcCtl->in_frames = 0ULL;
    g.capNext = 0ULL;
    g.capDone = 0ULL;
    g.capInFlight = 0u;
    g.capRunning = true;
    while (g.capInFlight < kSvcInFlight && svcAskCapturePeriod(g.capNext)) ++g.capNext;
    __atomic_or_fetch(&g.svcCtl->state, J716fAudioInputRunning, __ATOMIC_ACQ_REL);
    ++g.capStarts;
    g.capLastErr = 0;
    return 0;

fail:
    g.capLastErr = rc;
    IOLog("[J716F audio] svcOpenInput failed rc=%d\n", rc);
    if (asmOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_close(pkt, sizeof(pkt), tok, 2u, 1u);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (memHandle) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_mem_unmap(pkt, sizeof(pkt), tok, 2u, memHandle);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (admOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6adm_build_close_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3, coppId);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (afeStarted) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_STOP, Q6_AFE_PORT_TX_CODEC_DMA_TX_3);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    return rc;
}

void svcCloseInputLocked() {
    if (!g.capRunning) return;
    g.capRunning = false;
    __atomic_and_fetch(&g.svcCtl->state, ~J716fAudioInputRunning, __ATOMIC_ACQ_REL);

    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = ++g.aprTokenSeq;
    uint32_t plen = j716f_q6asm_build_close(pkt, sizeof(pkt), tok, 2u, 1u);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);

    if (g.capMemHandle) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_mem_unmap(pkt, sizeof(pkt), tok, 2u, g.capMemHandle);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
        g.capMemHandle = 0u;
    }

    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_close_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3, g.capCoppId);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);

    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_STOP, Q6_AFE_PORT_TX_CODEC_DMA_TX_3);
    (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    drainReadDoneQueue();
    ++g.capStops;
}

void svcHandleReadDone(const J716fAsmReadDone &rd) {
    if (g.capInFlight) --g.capInFlight;
    if (!g.capRunning || !g.svcDmaVa || !g.svcInRing || !g.svcCtl) return;
    if (rd.status == 0u) {
        const uint64_t addr = (static_cast<uint64_t>(rd.buf_addr_msw) << 32) | rd.buf_addr_lsw;
        const uint64_t base = g.svcDspAddr + kSvcCapDmaOff;
        if (addr >= base && addr + kSvcCapBytes <= base + kSvcSlots * kSvcCapBytes) {
            const uint32_t slot = static_cast<uint32_t>((addr - base) / kSvcCapBytes) % kSvcSlots;
            uint8_t *slotVa = g.svcDmaVa + kSvcCapDmaOff + slot * kSvcCapBytes;
            cacheRange(slotVa, kSvcCapBytes, 2); /* invalidate before reading DSP DMA data */
            const uint32_t off = (rd.offset < kSvcCapBytes) ? (rd.offset & ~1u) : 0u;
            const uint32_t avail = kSvcCapBytes - off;
            const uint32_t bytes = (rd.total_size && rd.total_size <= avail) ? rd.total_size : avail;
            const int16_t *src = reinterpret_cast<const int16_t *>(slotVa + off);
            const uint32_t count = bytes / 2u;
            svcSyncCapture();
            const uint64_t t = g.capPos;
            for (uint32_t i = 0; i < count; ++i) g.svcInRing[(t + i) % kSvcRingFrames] = src[i];
            if (count) svcNotePeak(src, count, 16u);
            g.capPos = t + count;
            g.svcCtl->in_written = g.capPos;
            ++g.capDone;
            g.svcCtl->in_frames = g.svcCtl->in_frames + count;
        }
    }
    while (g.capInFlight < kSvcInFlight && svcAskCapturePeriod(g.capNext)) ++g.capNext;
}

void audioServiceLoop(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "j716f-audio");
    for (;;) {
        const uint32_t want = __atomic_load_n(&g.svcWant, __ATOMIC_ACQUIRE);
        if (want & J716fAudioOutputRunning) {
            g.svcStopAskedMs = 0u;
            if (!g.svcRunning) {
                IOLockLock(g.opLock);
                (void)svcOpenOutputLocked();
                IOLockUnlock(g.opLock);
            }
        } else if (g.svcRunning) {
            if (!g.svcStopAskedMs) {
                g.svcStopAskedMs = nowMs();
            } else if (nowMs() - g.svcStopAskedMs >= kSvcKeepMs) {
                g.svcStopAskedMs = 0u;
                IOLockLock(g.opLock);
                svcCloseOutputLocked();
                IOLockUnlock(g.opLock);
            }
        }

        if ((want & J716fAudioInputRunning) && !g.capRunning && g.micHwReady) {
            IOLockLock(g.opLock);
            (void)svcOpenInputLocked();
            IOLockUnlock(g.opLock);
        } else if (!(want & J716fAudioInputRunning) && g.capRunning) {
            IOLockLock(g.opLock);
            svcCloseInputLocked();
            IOLockUnlock(g.opLock);
        }

        const uint32_t doneN = __atomic_exchange_n(&g.svcWriteDonePending, 0u, __ATOMIC_ACQ_REL);
        if (doneN && g.svcRunning) {
            for (uint32_t i = 0; i < doneN; ++i) {
                if (g.svcInFlight) --g.svcInFlight;
                ++g.svcDone;
                ++g.svcDoneTotal;
            }
            g.svcCtl->out_frames = (g.svcDone - g.svcFirst) * kSvcPeriodFrames;
            svcSyncPlayback();
            while (g.svcInFlight < kSvcInFlight && svcSubmitPeriod(g.svcNext)) ++g.svcNext;
        }

        if (g.capRunning) {
            J716fAsmReadDone rd = {};
            while (popReadDone(&rd)) svcHandleReadDone(rd);
        }

        uint64_t deadline = 0;
        clock_interval_to_deadline((g.svcRunning || g.capRunning) ? 10u : 200u, kMillisecondScale, &deadline);
        IOLockLock(g.svcWakeLock);
        if (__atomic_load_n(&g.svcWriteDonePending, __ATOMIC_ACQUIRE) == 0u &&
            (!g.capRunning || g.readDoneTail == g.readDoneHead)) {
            IOLockSleepDeadline(g.svcWakeLock, &g.svcWakeVar, deadline, THREAD_UNINT);
        }
        IOLockUnlock(g.svcWakeLock);
    }
}

bool setupSvcSharedAndDmaLocked() {
    if (g.svcCtl && g.svcOutRing && g.svcInRing && g.svcDmaVa) return true;

    const IOOptionBits shared =
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    if (!g.svcControlMem) {
        g.svcControlMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096u, 4096u);
    }
    if (!g.svcOutRingMem) {
        g.svcOutRingMem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, shared, kSvcRingFrames * J716F_AUDIO_OUT_CHANNELS * 2u, 4096u);
    }
    if (!g.svcInRingMem) {
        g.svcInRingMem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, shared, kSvcRingFrames * J716F_AUDIO_IN_CHANNELS * 2u, 4096u);
    }
    if (!g.svcControlMem || !g.svcOutRingMem || !g.svcInRingMem) return false;

    if (!g.svcDmaBuf) {
        g.svcDmaBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kSvcDmaBytes, 0xFFFFFFF000ULL);
        if (!g.svcDmaBuf || g.svcDmaBuf->prepare() != kIOReturnSuccess) return false;
        addr64_t segLen = 0;
        g.svcDmaPa = g.svcDmaBuf->getPhysicalSegment(0, &segLen);
        g.svcDmaVa = static_cast<uint8_t *>(g.svcDmaBuf->getBytesNoCopy());
        if (!g.svcDmaPa || !g.svcDmaVa || segLen < kSvcDmaBytes || (g.svcDmaPa + kSvcDmaBytes) > 0x100000000ULL) {
            return false;
        }
        memset(g.svcDmaVa, 0, kSvcDmaBytes);
        cacheRange(g.svcDmaVa, kSvcDmaBytes, 1);
    }
    if (setupAdspSmmuLocked(g.svcDmaPa, kSvcDmaBytes) != 0) return false;
    const uint64_t sidIdx = static_cast<uint64_t>(J716F_AUDIO_ADSP_SMMU_SID & J716F_AUDIO_ADSP_SMMU_SID_MASK);
    g.svcDspAddr = g.svcDmaPa | (sidIdx << 32);
    g.lastDspAddr = g.svcDspAddr;

    g.svcCtl = static_cast<J716fAudioControl *>(g.svcControlMem->getBytesNoCopy());
    g.svcOutRing = static_cast<int16_t *>(g.svcOutRingMem->getBytesNoCopy());
    g.svcInRing = static_cast<int16_t *>(g.svcInRingMem->getBytesNoCopy());
    memset(g.svcCtl, 0, 4096u);
    memset(g.svcOutRing, 0, kSvcRingFrames * J716F_AUDIO_OUT_CHANNELS * 2u);
    memset(g.svcInRing, 0, kSvcRingFrames * J716F_AUDIO_IN_CHANNELS * 2u);

    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    g.svcCtl->rate = J716F_AUDIO_RATE;
    g.svcCtl->out_channels = J716F_AUDIO_OUT_CHANNELS;
    g.svcCtl->in_channels = J716F_AUDIO_IN_CHANNELS;
    g.svcCtl->period_frames = kSvcPeriodFrames;
    g.svcCtl->ring_frames = kSvcRingFrames;
    g.svcCtl->lead_frames = kSvcLeadFrames;
    const uint64_t nsNum = 1000000000ULL * tb.denom;
    g.svcCtl->ticks_per_frame_q32 = div128by64(
        nsNum >> 32, nsNum << 32, static_cast<uint64_t>(J716F_AUDIO_RATE) * tb.numer);
    g.svcCtl->out_anchor_host = mach_absolute_time();
    g.svcCtl->in_anchor_host = g.svcCtl->out_anchor_host;
    g.svcCtl->version = J716F_AUDIO_VERSION;
    __atomic_store_n(&g.svcCtl->magic, J716F_AUDIO_MAGIC, __ATOMIC_RELEASE);
    return true;
}

int startCoreAudioServiceLocked() {
    if (__atomic_load_n(&g.svcServing, __ATOMIC_ACQUIRE)) return 0;

    uint32_t gainArg = g.svcGain;
    (void)PE_parse_boot_argn("j716f-audio-gain", &gainArg, sizeof(gainArg));
    if (gainArg > CS35L41_MAX_PCM_GAIN) gainArg = CS35L41_MAX_PCM_GAIN;
    g.svcGain = gainArg;

    int rc = bootAdspLocked();
    if (rc != 0) { g.svcLastErr = rc; return rc; }
    if (!configPriMi2sPins()) { g.svcLastErr = -12; return -12; }
    rc = probeAmpsLocked(true, g.svcGain);
    if (rc != 0) { g.svcLastErr = rc; return rc; }
    if (!setupSvcSharedAndDmaLocked()) { g.svcLastErr = -12; return -12; }

    if (!g.svcPublished) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) { g.svcLastErr = -19; return -19; }
        j716f_audio_service_static_init();
        if (OSMetaClass::postModLoad(handle)) { g.svcLastErr = -22; return -22; }
        j716f_audio_service_start();
        g.svcPublished = true;
    }

    /* Stage D4: bring up Bolero DMIC0 hardware best-effort so CoreAudio input is ready */
    if (setupMicHardwareLocked(0u) == 0) {
        __atomic_or_fetch(&g.svcCtl->state, J716fAudioInputReady, __ATOMIC_ACQ_REL);
    }

    __atomic_or_fetch(&g.svcCtl->state, J716fAudioOutputReady, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g.svcServing, 1u, __ATOMIC_RELEASE);

    if (!g.svcThreadStarted) {
        thread_t th = nullptr;
        if (kernel_thread_start(audioServiceLoop, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
            g.svcThreadStarted = true;
        } else {
            g.svcLastErr = -12;
            return -12;
        }
    }
    IOLog("[J716F audio] CoreAudio service ready (gain=%u smmu=%d/%d dsp=0x%llx)\n",
          g.svcGain, g.adspSmmuSlot, g.adspSmmuBank, static_cast<unsigned long long>(g.svcDspAddr));
    g.svcLastErr = 0;
    return 0;
}

/* ---- Stage D4 diagnostic: capture 2.0 s (200 x 10 ms) from DMIC[0..3] via COM9 audio.mic ---- */
int captureMicTestLocked(uint32_t dmicIdx) {
    if (g.capRunning) return -16; /* busy serving CoreAudio input */
    g.micTestAsked = 0u;
    g.micTestGot = 0u;
    g.micTestBytes = 0u;
    g.micTestPeak = 0;
    g.micTestMean = 0;
    g.micTestNz = 0u;
    g.micTestMin = 32767;
    g.micTestMax = -32768;

    int rc = setupMicHardwareLocked(dmicIdx);
    if (rc != 0) return rc;
    if (!setupSvcSharedAndDmaLocked()) { g.micErr = -12; return -12; }

    uint8_t pkt[128], rspBuf[256];
    J716fAprMsg rsp = {};
    uint32_t tok = 0u, plen = 0u;
    bool afeStarted = false, admOpened = false, asmOpened = false;
    uint16_t coppId = 0u;
    uint32_t memHandle = 0u;

    g.micStage = 11;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_cdc_dma_cfg(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3,
                                         J716F_AUDIO_SAMPLE_RATE, J716F_AUDIO_BITS,
                                         J716F_AUDIO_IN_CHANNELS, 1u << J716F_BOLERO_DECIMATOR);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.micStage = 12;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_START, Q6_AFE_PORT_TX_CODEC_DMA_TX_3);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    afeStarted = true;

    g.micStage = 13;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_open_v5_path(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3,
                                          Q6_ADM_PATH_LIVE_REC, J716F_AUDIO_IN_CHANNELS,
                                          J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ADM_CMDRSP_DEVICE_OPEN_V5, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    {
        J716fAdmOpenRsp admRsp = {};
        if (j716f_apr_decode_adm_open_rsp(&rsp, &admRsp) != 0 || admRsp.status != 0u) {
            rc = admRsp.status ? -static_cast<int>(admRsp.status) : -71;
            goto cleanup;
        }
        coppId = admRsp.copp_id;
        admOpened = true;
    }

    g.micStage = 14;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_open_read_v3(pkt, sizeof(pkt), tok, 2u, 1u, J716F_AUDIO_BITS);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    asmOpened = true;

    g.micStage = 15;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_mem_map(pkt, sizeof(pkt), tok, 2u, g.svcDspAddr + kSvcCapDmaOff, kSvcCapDmaBytes);
    rc = aprSendAndWait(pkt, plen, tok, Q6_ASM_CMDRSP_SHARED_MEM_MAP, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;
    {
        J716fAsmMapRsp mapRsp = {};
        if (j716f_apr_decode_asm_map_rsp(&rsp, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
            rc = -71;
            goto cleanup;
        }
        memHandle = mapRsp.mem_map_handle;
    }

    g.micStage = 16;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_enc_cfg_pcm(pkt, sizeof(pkt), tok, 2u, 1u,
                                         J716F_AUDIO_IN_CHANNELS, J716F_AUDIO_BITS, J716F_AUDIO_SAMPLE_RATE);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.micStage = 17;
    tok = ++g.aprTokenSeq;
    plen = j716f_q6adm_build_matrix_map_dir(pkt, sizeof(pkt), tok, Q6_ADM_MATRIX_AUDIO_TX, 2u, coppId);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.micStage = 18;
    drainReadDoneQueue();
    tok = ++g.aprTokenSeq;
    plen = j716f_q6asm_build_run_v2(pkt, sizeof(pkt), tok, 2u, 1u);
    rc = aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 1000u);
    if (rc != 0) goto cleanup;

    g.micStage = 19;
    {
        constexpr uint32_t kTotalPeriods = 200u; /* 2.0 s @ 10 ms/period */
        auto askOne = [&](uint32_t n) -> bool {
            const uint32_t slot = n % kSvcSlots;
            const uint32_t off = kSvcCapDmaOff + slot * kSvcCapBytes;
            cacheRange(g.svcDmaVa + off, kSvcCapBytes, 1);
            const uint32_t rlen = j716f_q6asm_build_read_v2(pkt, sizeof(pkt), n, 2u, 1u,
                                                            g.svcDspAddr + off, memHandle,
                                                            kSvcCapBytes, n + 1u);
            int wrc = QcomGlinkAgain;
            const uint32_t t0 = nowMs();
            while (nowMs() - t0 < 300u) {
                if (g.glinkLock) IOLockLock(g.glinkLock);
                wrc = qcom_glink_send(&g.glink, g.aprCh, pkt, rlen);
                if (g.glinkLock) IOLockUnlock(g.glinkLock);
                if (wrc != QcomGlinkAgain) break;
                IOSleep(1);
            }
            if (wrc != QcomGlinkOk) return false;
            ++g.glinkTx;
            ++g.micTestAsked;
            return true;
        };

        for (uint32_t i = 0; i < kSvcInFlight; ++i) {
            if (!askOne(i)) { rc = -5; goto cleanup; }
        }
        uint64_t sumAbs = 0ULL, totalSamples = 0ULL;
        const uint32_t tLoop = nowMs();
        while (g.micTestGot < kTotalPeriods && (nowMs() - tLoop) < 4000u) {
            J716fAsmReadDone rd = {};
            if (!popReadDone(&rd)) {
                IOSleep(2);
                continue;
            }
            if (rd.status != 0u) { rc = -static_cast<int>(rd.status); break; }
            const uint64_t addr = (static_cast<uint64_t>(rd.buf_addr_msw) << 32) | rd.buf_addr_lsw;
            const uint64_t base = g.svcDspAddr + kSvcCapDmaOff;
            if (addr >= base && addr + kSvcCapBytes <= base + kSvcSlots * kSvcCapBytes) {
                const uint32_t slot = static_cast<uint32_t>((addr - base) / kSvcCapBytes) % kSvcSlots;
                uint8_t *slotVa = g.svcDmaVa + kSvcCapDmaOff + slot * kSvcCapBytes;
                cacheRange(slotVa, kSvcCapBytes, 2);
                const uint32_t off = (rd.offset < kSvcCapBytes) ? (rd.offset & ~1u) : 0u;
                const uint32_t avail = kSvcCapBytes - off;
                const uint32_t bytes = (rd.total_size && rd.total_size <= avail) ? rd.total_size : avail;
                const int16_t *pcm = reinterpret_cast<const int16_t *>(slotVa + off);
                const uint32_t count = bytes / 2u;
                for (uint32_t i = 0; i < count; ++i) {
                    const int16_t s = pcm[i];
                    if (s < g.micTestMin) g.micTestMin = s;
                    if (s > g.micTestMax) g.micTestMax = s;
                    const int32_t a = s < 0 ? -static_cast<int32_t>(s) : static_cast<int32_t>(s);
                    sumAbs += static_cast<uint64_t>(a);
                    ++totalSamples;
                    if (a > g.micTestPeak) g.micTestPeak = a;
                    if (a != 0) ++g.micTestNz;
                }
                g.micTestBytes += bytes;
            }
            ++g.micTestGot;
            if (g.micTestAsked < kTotalPeriods) (void)askOne(g.micTestAsked);
        }
        g.micTestMean = totalSamples ? static_cast<int32_t>(sumAbs / totalSamples) : 0;
        if (rc == 0 && g.micTestGot < kTotalPeriods) rc = -110;
    }
    if (rc == 0) g.micStage = 20;

cleanup:
    if (rc != 0) {
        IOLog("[J716F audio] mic test failed at stg=%d rc=%d\n", g.micStage, rc);
    }
    if (asmOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_close(pkt, sizeof(pkt), tok, 2u, 1u);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (memHandle) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6asm_build_mem_unmap(pkt, sizeof(pkt), tok, 2u, memHandle);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (admOpened) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6adm_build_close_v5(pkt, sizeof(pkt), tok, Q6_AFE_PORT_TX_CODEC_DMA_TX_3, coppId);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    if (afeStarted) {
        tok = ++g.aprTokenSeq;
        plen = j716f_q6afe_build_port_cmd(pkt, sizeof(pkt), tok, Q6_AFE_CMD_DEVICE_STOP, Q6_AFE_PORT_TX_CODEC_DMA_TX_3);
        (void)aprSendAndWait(pkt, plen, tok, Q6_APR_BASIC_RSP_RESULT, &rsp, rspBuf, 500u);
    }
    drainReadDoneQueue();
    g.micErr = rc;
    return rc;
}

void audioBootThread(void *arg, wait_result_t) {
    const uint32_t mode = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    const uint32_t adspMode = mode & 0xFu;
    const uint32_t audioMode = (mode >> 8) & 0xFu;

    /* Give R41 UFS + touch/WCN boot probes a moment to settle before touching LUN4 / TCS1 */
    IOSleep(1500);
    IOLockLock(g.opLock);
    if (audioMode >= 2u) {
        (void)playTestToneLocked();
        (void)startCoreAudioServiceLocked();
    } else if (audioMode == 1u) {
        (void)startCoreAudioServiceLocked();
    } else if (adspMode >= 2u) {
        (void)bootAdspLocked();
    } else if (adspMode == 1u) {
        runSurveyLocked();
        (void)probeAmpsLocked(false);
    }
    IOLockUnlock(g.opLock);
}

void ensureLocks() {
    if (!g.opLock) g.opLock = IOLockAlloc();
    if (!g.glinkLock) g.glinkLock = IOLockAlloc();
    if (!g.aprLock) g.aprLock = IOLockAlloc();
    if (!g.svcWakeLock) g.svcWakeLock = IOLockAlloc();
}

} // namespace

extern "C" {

IOBufferMemoryDescriptor *j716f_audio_memory(uint32_t type) {
    if (!__atomic_load_n(&g.svcServing, __ATOMIC_ACQUIRE)) return nullptr;
    IOBufferMemoryDescriptor *m = (type == J716fAudioMemoryControl) ? g.svcControlMem
                                : (type == J716fAudioMemoryOutput)  ? g.svcOutRingMem
                                : (type == J716fAudioMemoryInput)   ? g.svcInRingMem
                                : nullptr;
    if (m) m->retain();
    return m;
}

int j716f_audio_request(uint32_t selector) {
    if (!__atomic_load_n(&g.svcServing, __ATOMIC_ACQUIRE)) return -1;
    switch (selector) {
    case J716fAudioStartOutput:
        __atomic_or_fetch(&g.svcWant, J716fAudioOutputRunning, __ATOMIC_ACQ_REL);
        break;
    case J716fAudioStopOutput:
        __atomic_and_fetch(&g.svcWant, ~J716fAudioOutputRunning, __ATOMIC_ACQ_REL);
        break;
    case J716fAudioStartInput:
        __atomic_or_fetch(&g.svcWant, J716fAudioInputRunning, __ATOMIC_ACQ_REL);
        break;
    case J716fAudioStopInput:
        __atomic_and_fetch(&g.svcWant, ~J716fAudioInputRunning, __ATOMIC_ACQ_REL);
        break;
    default:
        return -1;
    }
    if (g.svcWakeLock) IOLockWakeup(g.svcWakeLock, &g.svcWakeVar, false);
    return 0;
}

void j716f_audio_probe(void) {
    ensureLocks();
    uint32_t adspMode = 0u, audioMode = 0u;
    (void)PE_parse_boot_argn("j716f-adsp", &adspMode, sizeof(adspMode));
    (void)PE_parse_boot_argn("j716f-audio", &audioMode, sizeof(audioMode));
    if (adspMode == 0u && audioMode == 0u) return;

    const uintptr_t packed = (static_cast<uintptr_t>(audioMode & 0xFu) << 8) | (adspMode & 0xFu);
    thread_t th = nullptr;
    if (kernel_thread_start(audioBootThread, reinterpret_cast<void *>(packed), &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}

void j716f_adsp_snapshot(char *out, size_t cap) {
    if (!out || cap < 64u) return;
    int pos = snprintf(
        out, cap,
        "[usb] ADSP: stg=%d err=%d smem=0x%x smp2p=%d qmp=0x%08x rsc=0x%08x ipcc_irq=%u boot=%ums\r\n"
        "[usb] ADSP_FW: mounted=%u lba=%llu blks=%llu pieces=%u joined=%uKiB scm=(%lld,0x%llx) apr=%u rx=%u tx=%u wd=%u\r\n"
        "[usb] AUDIO_I2C: rdy=%u dma=%u fw=0x%08x if=0x%x smmu=(%d/%d) amps=%u/%u\r\n",
        g.stage, g.lastErr, g.smemBits, g.smp2pSlaveBits, g.qmpRaw, g.rscDrvId, g.ipccIrqs, g.bootMs,
        g.modemMounted ? 1u : 0u,
        static_cast<unsigned long long>(g.modemLba),
        static_cast<unsigned long long>(g.modemBlocks),
        g.adspSplitCount, g.adspJoinedKiB,
        static_cast<long long>(g.lastScmX0),
        static_cast<unsigned long long>(g.lastScmX1),
        g.aprOpen ? 1u : 0u, g.glinkRx, g.glinkTx, g.writeDoneCount,
        g.i2cReady ? 1u : 0u, g.i2cUseDma ? 1u : 0u, g.i2cFwRev, g.i2cIfDis,
        g.i2cSmmuSlot, g.i2cSmmuBank, g.ampsFound, J716F_CS35L41_COUNT);
    if (pos < 0 || static_cast<size_t>(pos) >= cap) return;
    for (unsigned i = 0; i < J716F_CS35L41_COUNT && static_cast<size_t>(pos) + 80u < cap; ++i) {
        const AmpInfo &a = g.amps[i];
        int n = snprintf(out + pos, cap - static_cast<size_t>(pos),
                         "[usb] SPK%u(@0x%02x slot=%u): ok=%u dev=0x%08x rev=0x%02x irq=0x%08x rc=%d\r\n",
                         i + 1u, a.addr, a.slot, a.present ? 1u : 0u,
                         a.devid, a.revid & 0xFFu, a.irq1, a.lastRc);
        if (n > 0) pos += n;
    }
    if (g.toneStage && static_cast<size_t>(pos) + 128u < cap) {
        pos += snprintf(out + pos, cap - static_cast<size_t>(pos),
                        "[usb] TONE: stg=%d err=%d smmu=(%d/%d) dsp=0x%llx copp=%u mem=0x%x sent=%u done=%u\r\n",
                        g.toneStage, g.toneErr, g.adspSmmuSlot, g.adspSmmuBank,
                        static_cast<unsigned long long>(g.lastDspAddr),
                        g.lastCoppId, g.lastMemHandle, g.toneBufsSent, g.writeDoneCount);
    }
    if ((g.svcServing || g.svcLastErr) && static_cast<size_t>(pos) + 220u < cap) {
        const J716fAudioDiag *diag = g.svcCtl
            ? reinterpret_cast<const J716fAudioDiag *>(reinterpret_cast<const uint8_t *>(g.svcCtl) + J716F_AUDIO_DIAG_OFFSET)
            : nullptr;
        pos += snprintf(
            out + pos, cap - static_cast<size_t>(pos),
            "[usb] AUDIO_SVC: srv=%u run=%u gain=%u st=%d open=%d/%d req=%d map=%d start=%u/%u per=%u/%u late=%u hole=%u resync=%u err=%d\r\n",
            g.svcServing, g.svcRunning ? 1u : 0u, g.svcGain,
            j716f_audio_service_stats[0], j716f_audio_service_stats[1], j716f_audio_service_stats[2],
            j716f_audio_service_stats[3], j716f_audio_service_stats[5],
            g.svcStarts, g.svcStops, g.svcSentTotal, g.svcDoneTotal,
            g.svcCtl ? g.svcCtl->out_late : 0u, g.svcCtl ? g.svcCtl->out_holes : 0u,
            g.svcResyncs, g.svcLastErr);
        if (diag && static_cast<size_t>(pos) + 180u < cap) {
            pos += snprintf(
                out + pos, cap - static_cast<size_t>(pos),
                "[usb] AUDIO_HAL: loads=%u vol=%u(%u) wr=%u peak=%u/%u in_pk=%u in_miss=%u clk=%u(rc=%d) unk=%u\r\n",
                diag->loads, diag->volume_milli, diag->volume_sets, diag->writes,
                diag->mix_peak, static_cast<uint32_t>(j716f_audio_service_stats[7]) & 0xFFFFu,
                (static_cast<uint32_t>(j716f_audio_service_stats[7]) >> 16) & 0xFFFFu,
                diag->in_misses, diag->host_clock, diag->host_clock_result, diag->count);
        }
    }
    if ((g.micStage || g.micHwReady || g.capStarts) && static_cast<size_t>(pos) + 220u < cap) {
        pos += snprintf(
            out + pos, cap - static_cast<size_t>(pos),
            "[usb] MIC: hw=%u stg=%d err=%d dmic=%u va=0x%06x clks=0x%x pm=(en=0x%08x,sel=0x%08x) test=(%u/%u %uB pk=%d mean=%d nz=%u rng=[%d,%d]) cap=(run=%u st=%u/%u per=%llu resync=%u err=%d)\r\n",
            g.micHwReady ? 1u : 0u, g.micStage, g.micErr, g.micDmicIdx, g.micVaCoreId, g.micClkMask,
            g.micPmEnInfo, g.micPmSelInfo,
            g.micTestGot, g.micTestAsked, g.micTestBytes, g.micTestPeak, g.micTestMean, g.micTestNz,
            g.micTestMin, g.micTestMax,
            g.capRunning ? 1u : 0u, g.capStarts, g.capStops,
            static_cast<unsigned long long>(g.capDone), g.capResyncs, g.capLastErr);
    }
    if (g.crashText[0] && static_cast<size_t>(pos) + 96u < cap) {
        snprintf(out + pos, cap - static_cast<size_t>(pos), "[usb] ADSP_CRASH: %s\r\n", g.crashText);
    }
}

int j716f_adsp_survey_now(void) {
    ensureLocks();
    IOLockLock(g.opLock);
    runSurveyLocked();
    IOLockUnlock(g.opLock);
    return g.lastErr;
}

int j716f_adsp_boot_now(void) {
    ensureLocks();
    IOLockLock(g.opLock);
    const int rc = bootAdspLocked();
    IOLockUnlock(g.opLock);
    return rc;
}

int j716f_audio_amp_probe_now(void) {
    ensureLocks();
    IOLockLock(g.opLock);
    const int rc = probeAmpsLocked(false);
    IOLockUnlock(g.opLock);
    return rc;
}

int j716f_audio_play_tone_now(void) {
    ensureLocks();
    IOLockLock(g.opLock);
    const int rc = playTestToneLocked();
    IOLockUnlock(g.opLock);
    return rc;
}

int j716f_audio_service_start_now(void) {
    ensureLocks();
    IOLockLock(g.opLock);
    const int rc = startCoreAudioServiceLocked();
    IOLockUnlock(g.opLock);
    return rc;
}

int j716f_audio_mic_test_now(uint32_t dmic_idx) {
    ensureLocks();
    IOLockLock(g.opLock);
    const int rc = captureMicTestLocked(dmic_idx);
    IOLockUnlock(g.opLock);
    return rc;
}

/* ---- Shared Qualcomm IPC/PM helpers for sibling subsystems (SLPI) ---- */
int j716f_qcom_ipcc_enable(uint32_t client, uint32_t signal) {
    ensureLocks();
    IOLockLock(g.opLock);
    if (!ensureCoreMapped()) {
        IOLockUnlock(g.opLock);
        return -12;
    }
    wr32(g.ipccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(client, signal));
    if (!g.irqsAttached) {
        wr32(g.ipccW, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP));
        if (&armcpu_spi_attach) {
            (void)armcpu_spi_attach(32u + J716F_IPCC_GIC_SPI, false, ipccIrqHandler, nullptr, nullptr, nullptr);
        }
        g.irqsAttached = true;
    }
    IOLockUnlock(g.opLock);
    return 0;
}

void j716f_qcom_ipcc_ring(uint32_t client, uint32_t signal) {
    if (!g.ipccW.va) return;
    ringIpcc(client, signal);
}

void j716f_qcom_ipcc_drain(void) {
    if (!g.ipccW.va) return;
    drainIpccPolled();
}

int j716f_qcom_aoss_qmp_send(const char *json) {
    if (!json || !json[0]) return -22;
    ensureLocks();
    IOLockLock(g.opLock);
    if (!ensureCoreMapped()) {
        IOLockUnlock(g.opLock);
        return -12;
    }
    if (g.qmp.state != QcomQmpOpen) {
        qcom_qmp_init(&g.qmp, reinterpret_cast<volatile uint32_t *>(g.aossW.va), 0x400u, aopKickCb, nullptr);
        const uint32_t t0 = nowMs();
        while (nowMs() - t0 < 2000u) {
            drainIpccPolled();
            const int st = qcom_qmp_step(&g.qmp);
            if (st == QcomQmpOpen) break;
            if (st < 0) {
                IOLockUnlock(g.opLock);
                return st;
            }
            IOSleep(2);
        }
        if (g.qmp.state != QcomQmpOpen) {
            IOLockUnlock(g.opLock);
            return -110;
        }
    }
    int rc = qcom_qmp_send(&g.qmp, json);
    if (rc != QcomQmpSending) {
        IOLockUnlock(g.opLock);
        return rc;
    }
    const uint32_t t1 = nowMs();
    while (nowMs() - t1 < 1500u) {
        drainIpccPolled();
        const int st = qcom_qmp_step(&g.qmp);
        if (st == QcomQmpOpen) {
            IOLockUnlock(g.opLock);
            return 0;
        }
        if (st < 0) {
            IOLockUnlock(g.opLock);
            return st;
        }
        IOSleep(2);
    }
    qcom_qmp_abandon(&g.qmp);
    IOLockUnlock(g.opLock);
    return -110;
}

int j716f_qcom_vote_proxy_rails(int enable) {
    ensureLocks();
    IOLockLock(g.opLock);
    if (!ensureCoreMapped()) {
        IOLockUnlock(g.opLock);
        return -12;
    }
    int rc = 0;
    if (enable) {
        if (!g.lcx.address || !g.lmx.address) {
            uint8_t *dbCopy = static_cast<uint8_t *>(IOMalloc(J716F_CMD_DB_SIZE));
            if (!dbCopy) {
                IOLockUnlock(g.opLock);
                return -12;
            }
            copyCmdDb(dbCopy);
            uint32_t lcxIdx = 0u, lmxIdx = 0u;
            if (qcom_cmd_db_find(dbCopy, J716F_CMD_DB_SIZE, "lcx.lvl", &g.lcx) == QcomRpmhOk &&
                qcom_cmd_db_find(dbCopy, J716F_CMD_DB_SIZE, "lmx.lvl", &g.lmx) == QcomRpmhOk &&
                qcom_rpmh_level_index(&g.lcx, J716F_ADSP_PROXY_CORNER, &lcxIdx) == QcomRpmhOk &&
                qcom_rpmh_level_index(&g.lmx, J716F_ADSP_PROXY_CORNER, &lmxIdx) == QcomRpmhOk) {
                rc = voteAdspProxyRails(lcxIdx, lmxIdx);
            } else {
                rc = -2;
            }
            IOFree(dbCopy, J716F_CMD_DB_SIZE);
        } else {
            uint32_t lcxIdx = 0u, lmxIdx = 0u;
            if (qcom_rpmh_level_index(&g.lcx, J716F_ADSP_PROXY_CORNER, &lcxIdx) == QcomRpmhOk &&
                qcom_rpmh_level_index(&g.lmx, J716F_ADSP_PROXY_CORNER, &lmxIdx) == QcomRpmhOk) {
                rc = voteAdspProxyRails(lcxIdx, lmxIdx);
            }
        }
    } else if (g.lcx.address && g.lmx.address) {
        rc = voteAdspProxyRails(0u, 0u);
    }
    IOLockUnlock(g.opLock);
    return rc;
}

} // extern "C"
