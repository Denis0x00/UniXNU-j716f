// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef J716F_R41_UFS_TRANSPORT_H
#define J716F_R41_UFS_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>
#include "R35Handoff.h"
#include "AppsSmmuOwner.h"
#include "Sm8250UfsIo.h"
#include "UfsObservation.h"

namespace j716f_r41 {

constexpr uint64_t kRamSlotPhysical = 0xB007E000ULL;
constexpr uint64_t kRamSlotBytes = 0x1000ULL;
constexpr uint64_t kOwnerPagePhysical = 0xB007F000ULL;
constexpr uint32_t kOwnerOffsetInPage = 0xFF4U;
constexpr uint32_t kOwnerMagic = 0x4E574F4AU;  // 'JOWN'
constexpr uint8_t kKnownLun = 4;
constexpr uint64_t kKnownLba = 155466;
constexpr uint8_t kUserLun = 0;
constexpr size_t kBlockBytes = 4096;
constexpr size_t kLogicalBlockBytes = 512;

// Single-slot DMA geometry (kept bit-for-bit identical for slot 0 and 1-slot unit tests):
//   [0 .. 4096)        UTRL (32 x 32-byte entries; slot s uses even entry 2*s at offset 64*s)
//   [4096 .. 8192)     Slot 0 UCD (cmd @ +0, rsp @ +512, prdt @ +1024)
//   [8192 .. 139264)   Slot 0 128 KiB data area
constexpr size_t kDmaBytes = 139264;
constexpr size_t kDataOffset = 8192;
constexpr size_t kMaxDataBytes = 131072;   // 128 KiB = 32 x 4 KiB blocks
constexpr uint32_t kMaxChunkBlocks = 32;

// ShengUfs-aligned multi-slot DMA geometry (8 concurrent slots, even UTRD entries 0,2,...,14
// so every UTRD sits in its own 64-byte cache line on non-coherent streams):
//   [0 .. 139264)      Slot 0 (UTRL + slot 0 UCD + slot 0 data, identical to kDmaBytes)
//   [139264 .. 153600) Slots 1..7 UCDs (7 x 2048 B = 14 KiB)
//   [155648 .. 1073152) Slots 1..7 128 KiB data areas (4 KiB aligned, 7 x 128 KiB = 896 KiB)
constexpr unsigned kMaxSlots = 8;
constexpr size_t kExtraUcdOffset = kDmaBytes;
constexpr size_t kExtraUcdStride = 2048;
constexpr size_t kExtraDataOffset = 155648;  // 4 KiB aligned (>= 139264 + 7 * 2048 = 153600)
constexpr size_t kMultiSlotDmaBytes = kExtraDataOffset + (kMaxSlots - 1) * kMaxDataBytes;

constexpr unsigned kMaxRootWindows = 4;
constexpr uint64_t kDataStoreGuardBlocks = 16384ULL;        // 64 MiB guard after SHNGROOT image/windows
constexpr uint64_t kDataStoreTailReserveBlocks = 262144ULL; // 1 GiB default reserve before userdata end
constexpr uint32_t kUfsSpiNumber = 265U;                    // SM8250 ufshc@1d84000 GIC SPI 265 (0x109)

enum class Phase : unsigned {
  Waiting = 0,
  ReadRecord,
  VerifyHardware,
  AllocateDma,
  InstallOwner,
  SetupQueue,
  CommandNop,
  CommandPowerMode,
  Lun4SelfTest,
  Lun0Capacity,
  Lun0GptScan,
  Online,
  Quarantined
};

enum class Error : unsigned {
  None = 0,
  Busy,
  AlreadyInitialized,
  InvalidPlatform,
  InvalidBudget,
  RamSlotReadFailed,
  InvalidOwnerTail,
  InvalidRecord,
  RecordEpochMismatch,
  RecordNotMaintained,
  RecordUnsupportedClaim,
  GccObservationFailed,
  HciReadFailed,
  HciStateMismatch,
  SmmuReadFailed,
  SmmuHeaderMismatch,
  SmmuStreamMismatch,
  SmmuContextMismatch,
  HciDrift,
  DmaAllocFailed,
  DmaRangeInvalid,
  OwnerFailed,
  QueueSetupFailed,
  NopFailed,
  PowerModeFailed,
  Lun4TurFailed,
  Lun4CapacityFailed,
  Lun4ReadFailed,
  Lun4Mismatch,
  Lun0TurFailed,
  Lun0CapacityFailed,
  Lun0GptReadFailed,
  Lun0GptInvalid,
  NotOnline,
  ReadOutOfRange,
  ReadTransferFailed,
  PostCheckFailed
};

struct Budget {
  uint64_t command_timeout_ticks = 0;
  uint32_t command_max_polls = 0;
  unsigned tur_retries = 2;
};

struct Platform {
  void *context = nullptr;
  bool (*read_ram_slot)(void *, R35Record *out_record, uint32_t *out_jown_magic,
                        uint32_t *out_jown_seq) = nullptr;
  bool (*read32)(void *, uint64_t physical, uint32_t *out) = nullptr;
  bool (*read64)(void *, uint64_t physical, uint64_t *out) = nullptr;
  bool (*write32)(void *, uint64_t physical, uint32_t value) = nullptr;
  bool (*barrier)(void *) = nullptr;
  bool (*ticks)(void *, uint64_t *out) = nullptr;
  bool (*cache)(void *, sm8250_ufs::CacheOp op, size_t offset, size_t bytes) = nullptr;
  bool (*allocate_dma)(void *, sm8250_ufs::DmaView *out) = nullptr;
  void (*lock)(void *) = nullptr;
  void (*unlock)(void *) = nullptr;
  void (*pause)(void *) = nullptr;
  void (*log_fault)(void *, const char *stage, uint32_t is, uint32_t db,
                    uint32_t tdb, uint32_t rsr, uint32_t polls,
                    uint64_t elapsed_ticks) = nullptr;
  // Optional ShengUfs-aligned multi-slot & completion-interrupt hooks (null => polled 1-slot).
  uint32_t (*completion_gen)(void *, unsigned slot) = nullptr;
  void (*wait_completion)(void *, unsigned slot, uint32_t seen_gen, uint64_t start_ticks) = nullptr;
  void (*wait_slot_free)(void *, uint32_t *free_mask) = nullptr;
  void (*wake_slot_free)(void *, uint32_t *free_mask) = nullptr;
};

struct LunInfo {
  bool ready = false;
  uint64_t blocks = 0;
  uint32_t block_bytes = 0;
};

struct RootWindowSpec {
  char name[32] = {};
  uint64_t rel_offset = 0;    // offset within userdata partition (4 KiB aligned)
  uint64_t abs_offset = 0;    // absolute byte offset on LUN 0 (4 KiB aligned)
  uint64_t size_bytes = 0;    // window length (512 B multiple)
  uint8_t sha256[32] = {};
};

struct ShngRootManifest {
  bool valid = false;
  // 0=ok, 1=no-magic, 2=bad-version/count, 3=sha256-mismatch, 4=bounds, 5=name, 6=overlap, 7=missing-os-or-sysos
  uint32_t status = 1;
  uint32_t version = 0;
  uint32_t magic0 = 0;
  uint32_t magic1 = 0;
  uint64_t image_bytes = 0;
  uint32_t window_count = 0;
  RootWindowSpec windows[kMaxRootWindows] = {};
  int os_index = -1;
  int systemos_index = -1;
};

struct GptSummary {
  bool header_valid = false;
  bool entries_valid = false;
  uint32_t active_partitions = 0;
  bool found_userdata = false;
  uint64_t userdata_first_lba = 0;
  uint64_t userdata_last_lba = 0;
  ShngRootManifest manifest = {};
};

struct PostCheck {
  bool checked = false;
  bool display_slot4_unchanged = false;
  uint32_t cb2_fsr = 0;
  uint32_t cb3_fsr = 0;
  uint32_t cb2_tlbstatus = 0;
  uint32_t cb3_tlbstatus = 0;
  uint32_t utrlrsr = 0;
  uint32_t utrldbr = 0;
};

struct InitReport {
  Phase phase = Phase::Waiting;
  Error error = Error::None;
  uint64_t failed_address = 0;
  uint32_t jown_sequence = 0;
  uint32_t record_sequence = 0;
  uint32_t record_crc32 = 0;
  bool record_valid = false;
  bool hardware_matched = false;
  uint64_t dma_physical = 0;
  AppsSmmuResult owner_error = APPS_SMMU_OK;
  bool queue_started = false;
  bool lun4_matched = false;
  uint32_t lun4_crc32 = 0;
  LunInfo lun4 = {};
  LunInfo lun0 = {};
  GptSummary gpt = {};
  PostCheck post = {};
};

struct WriteWindow {
  bool armed = false;
  uint64_t first_lba = 0;
  uint64_t block_count = 0;
  uint64_t min_allowed_lba = 0;
  uint64_t max_allowed_lba_excl = 0;
};

struct Stats {
  uint64_t read_calls = 0;
  uint64_t read_commands = 0;
  uint64_t blocks_read = 0;
  uint64_t read_errors = 0;
  uint64_t write_calls = 0;
  uint64_t write_commands = 0;
  uint64_t blocks_written = 0;
  uint64_t write_errors = 0;
  uint64_t sync_commands = 0;
  uint32_t max_chunk_blocks = 0;
  uint32_t slot_count = 1;
  uint32_t slots_peak = 0;
  uint64_t slot_waits = 0;
  bool irq_mode = false;
  bool write_armed = false;
  bool quarantined = false;
};

const char *phaseName(Phase p);
const char *errorName(Error e);
uint32_t crc32Step(uint32_t crc, const uint8_t *data, size_t bytes);
uint32_t ieeeCrc32(const uint8_t *data, size_t bytes);

inline uint64_t hciAddress(unsigned index) {
  static constexpr unsigned kOffsets[R35_HCI_WORDS] = {
      0x00, 0x08, 0x34, 0x30, 0x20, 0x24, 0x50,
      0x54, 0x58, 0x60, 0x70, 0x74, 0x78, 0x80};
  return index < R35_HCI_WORDS ? R35_HCI_BASE + kOffsets[index] : 0;
}

inline uint64_t contextAddress(unsigned bank, unsigned word) {
  static constexpr unsigned kOffsets[R35_CONTEXT_WORDS] = {
      0x00, 0x04, 0x00, 0x00, 0x30, 0x10, 0x34, 0x38, 0x3C, 0x58, 0x7F4};
  if (bank < 2 || bank > 4 || word >= R35_CONTEXT_WORDS) return 0;
  if (word == R35Cbar) return R35_SMMU_BASE + 0x1000ULL + 4ULL * bank;
  if (word == R35Cba2r) return R35_SMMU_BASE + 0x1800ULL + 4ULL * bank;
  return R35_SMMU_BASE + 0x80000ULL + (static_cast<uint64_t>(bank) << 12) + kOffsets[word];
}

class Transport final {
 public:
  Transport() = default;
  Transport(const Transport &) = delete;
  Transport &operator=(const Transport &) = delete;

  InitReport initialize(const Platform &platform, const Budget &budget,
                        const uint8_t (&lun4_reference)[kBlockBytes]);

  // Opt-in GIC SPI 265 UTRCE completion interrupt mode after initialize().
  // Safe to call only after caller attaches the SPI handler.
  bool enableInterruptMode();
  void disableInterruptMode();
  uint32_t outstandingMask() const {
    return __atomic_load_n(&outstanding_mask_, __ATOMIC_ACQUIRE);
  }
  unsigned slotCount() const { return slot_count_; }

  bool readBlocksWithSink(uint8_t lun, uint64_t lba, uint32_t block_count,
                          bool (*sink)(void *ctx, uint64_t byte_off,
                                       const uint8_t *src, size_t bytes),
                          void *sink_ctx);

  // Strictly read-only 512-byte logical window read mapped onto 4 KiB LUN 0 blocks.
  bool readWindow512WithSink(uint64_t abs_offset_bytes, uint64_t window_bytes,
                             uint64_t block512, uint64_t count512,
                             bool (*sink)(void *ctx, uint64_t dst_off,
                                          const uint8_t *src, size_t bytes),
                             void *sink_ctx, uint64_t *out_bytes = nullptr);

  // Read-only GPT partition lookup by ASCII name across online LUNs (LUN 0 and LUN 4),
  // matching upstream ShengUfs native_ufs_part_find(). Caller provides a 4 KiB scratch buffer
  // so the kernel frame stays well below -Wframe-larger-than=4096.
  bool findPartition(const char *name, uint8_t *scratch_block, uint32_t *out_lun,
                     uint64_t *out_first_lba, uint64_t *out_blocks);

  // Read-only UniPro DME_GET via UFSHCI UIC registers (0x90..0x9C),
  // matching upstream ShengUfs native_ufs_dme_get().
  bool dmeGet(uint32_t attribute, uint32_t selector, uint32_t *out_value);

  // Computes safe LUN 0 userdata LBA bounds [min_lba, max_excl) for an opt-in
  // persistent Data overlay strictly after SHNGROOT + 64 MiB guard and before
  // tail_reserve_blocks (default 1 GiB, configurable via log-reserve=<MiB>).
  bool computeDataStoreBounds(uint64_t *out_min_lba, uint64_t *out_max_excl,
                              uint64_t tail_reserve_blocks = kDataStoreTailReserveBlocks) const;

  // One-shot immutable write-window arming. Until armed (and always if
  // quarantined), all WRITE(10) and SYNCHRONIZE CACHE(10) commands are refused.
  bool armWriteWindow(uint64_t first_lba, uint64_t block_count,
                      uint64_t tail_reserve_blocks = kDataStoreTailReserveBlocks);
  const WriteWindow &writeWindow() const { return write_window_; }

  // Guarded 4 KiB block writes and cache sync restricted to LUN 0 inside the
  // armed WriteWindow. Always returns false while unarmed or quarantined.
  bool writeBlocks(uint8_t lun, uint64_t lba, uint32_t block_count,
                   const uint8_t *src, bool fua = true);
  bool syncCache(uint8_t lun);

  PostCheck postCheck();

  bool online() const {
    return __atomic_load_n(&online_, __ATOMIC_ACQUIRE) != 0 &&
           __atomic_load_n(&quarantined_, __ATOMIC_ACQUIRE) == 0;
  }
  const LunInfo &lun0() const { return report_.lun0; }
  const LunInfo &lun4() const { return report_.lun4; }
  const InitReport &initReport() const { return report_; }
  Stats stats() const;

 private:
  struct SlotLayout {
    unsigned index = 0;
    uint32_t entry = 0;      // UTRL entry index (2 * index)
    uint32_t bit = 1U;       // 1U << entry
    size_t utrd_off = 0;     // 32 * entry (64 * index -> own cache line)
    size_t ucd_off = 0;
    size_t rsp_off = 0;
    size_t prdt_off = 0;
    size_t data_off = 0;
  };

  unsigned busy_ = 0;
  unsigned initialized_ = 0;
  unsigned online_ = 0;
  unsigned quarantined_ = 0;
  uint32_t expected_ie_ = 0;
  unsigned slot_count_ = 1;
  uint32_t slot_free_mask_ = 1U;
  uint32_t outstanding_mask_ = 0;
  uint32_t slots_in_use_ = 0;
  uint32_t slots_peak_ = 0;
  uint32_t slot_waiters_ = 0;
  uint64_t slot_waits_ = 0;
  SlotLayout slots_[kMaxSlots] = {};

  Platform platform_ = {};
  Budget budget_ = {};
  R35Record record_ = {};
  sm8250_ufs::DmaView dma_ = {};
  AppsSmmuClaim claim_ = {};
  AppsSmmuToken token_ = {};
  InitReport report_ = {};

  uint64_t read_calls_ = 0;
  uint64_t read_commands_ = 0;
  uint64_t blocks_read_ = 0;
  uint64_t read_errors_ = 0;
  uint64_t write_calls_ = 0;
  uint64_t write_commands_ = 0;
  uint64_t blocks_written_ = 0;
  uint64_t write_errors_ = 0;
  uint64_t sync_commands_ = 0;
  uint32_t max_chunk_blocks_ = 0;
  WriteWindow write_window_ = {};

  bool failInit(Error e, uint64_t addr = 0);
  void quarantine(uint32_t reason);
  bool read32(uint64_t pa, uint32_t &out);
  bool read64(uint64_t pa, uint64_t &out);
  bool writeHci32(uint32_t offset, uint32_t val);
  bool cacheOp(sm8250_ufs::CacheOp op, size_t off, size_t bytes);

  void configureSlots(unsigned count);
  int acquireSlot();
  void releaseSlot(unsigned slot_idx);

  bool verifyRecord();
  bool verifyHardware();
  bool verifyDmaRange(const sm8250_ufs::DmaView &dma);
  bool setupOwnerAndQueue();

  enum class DataDir : uint8_t { None = 0, FromDevice = 1, ToDevice = 2 };

  struct CmdOutcome {
    bool ok = false;
    uint32_t ocs = 15;
    uint8_t rsp_type = 0;
    uint8_t rsp_status = 0;
    uint8_t scsi_status = 0;
    uint8_t sense_key = 0;
  };
  bool allowUpiu(const uint8_t upiu[32], uint32_t data_bytes, DataDir dir) const;
  CmdOutcome submitOnSlot(unsigned slot_idx, const uint8_t upiu[32],
                          uint32_t data_bytes, DataDir dir);
  bool cmdNopSlot0();
  bool cmdPowerModeSlot0();
  bool cmdTurSlot0(uint8_t lun);
  bool cmdReadCapacitySlot0(uint8_t lun, LunInfo &out);
  bool cmdRead10Chunk(unsigned slot_idx, uint8_t lun, uint64_t lba, uint32_t blocks, uint8_t *dst);
  bool cmdWrite10Chunk(unsigned slot_idx, uint8_t lun, uint64_t lba, uint32_t blocks,
                       const uint8_t *src, bool fua);
  bool cmdSyncCache10(unsigned slot_idx, uint8_t lun);
  bool scanLun0GptSlot0();
  void parseShngRootSlot0();

  static bool observeReadThunk(void *ctx, uint64_t pa, uint32_t *out);
};

}  // namespace j716f_r41

#endif
