// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "R41UfsTransport.h"
#include "R41Sha256.h"
#include "ReadCommandPolicy.h"
#include "SmmuGroupPlan.h"

namespace j716f_r41 {
namespace {
namespace rp = shengufs::read_policy;
namespace sg = shengufs::smmu_group;

constexpr uint64_t kGccBase = 0x00100000ULL;
constexpr uint64_t kHciBase = R35_HCI_BASE;
constexpr uint64_t kSmmuBase = R35_SMMU_BASE;
constexpr uint32_t kDisplaySlot = 4;
constexpr uint32_t kDisplaySmr = 0x84020820U;
constexpr uint32_t kDisplayS2cr = 0x00000004U;
constexpr uint32_t kUfsSlot4e0 = 2;
constexpr uint32_t kUfsSlotE0 = 3;
constexpr uint32_t kUfsSmr4e0 = 0x800004e0U;
constexpr uint32_t kUfsSmrE0 = 0x800000e0U;
constexpr uint32_t kHciFatalMask = 0x71880U;
constexpr uint32_t kHciInitFatalMask = 0x71884U;
constexpr uint32_t kIsUtrcsBit = 1U << 0;
constexpr uint32_t kIsUccsBit = 1U << 10;
constexpr uint32_t kUtrdIntBit = 1U << 24;

struct BusyGuard {
  unsigned &flag;
  bool held;
  explicit BusyGuard(unsigned &f)
      : flag(f), held(__atomic_exchange_n(&f, 1U, __ATOMIC_ACQUIRE) == 0) {}
  ~BusyGuard() {
    if (held) __atomic_store_n(&flag, 0U, __ATOMIC_RELEASE);
  }
};

struct LockGuard {
  const Platform &p;
  explicit LockGuard(const Platform &plat) : p(plat) {
    if (p.lock) p.lock(p.context);
  }
  ~LockGuard() {
    if (p.unlock) p.unlock(p.context);
  }
};

void clearBytes(uint8_t *p, size_t n) {
  for (size_t i = 0; i < n; ++i) p[i] = 0;
}

void copyBytes(uint8_t *d, const uint8_t *s, size_t n) {
  for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

bool bytesEqual(const uint8_t *a, const uint8_t *b, size_t n) {
  uint8_t diff = 0;
  for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

void storeLe32(uint8_t *p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

uint32_t loadLe32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t loadLe64(const uint8_t *p) {
  return static_cast<uint64_t>(loadLe32(p)) |
         (static_cast<uint64_t>(loadLe32(p + 4)) << 32);
}

uint32_t loadBe32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

bool rangesOverlap(uint64_t a_base, uint64_t a_len, uint64_t b_base, uint64_t b_len) {
  return a_base < b_base + b_len && b_base < a_base + a_len;
}

bool isZeroGuid(const uint8_t guid[16]) {
  for (unsigned i = 0; i < 16; ++i) {
    if (guid[i] != 0) return false;
  }
  return true;
}

bool asciiEqual(const char *a, const char *b) {
  while (*a && *b) {
    if (*a != *b) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

void decodeUtf16LeAscii(const uint8_t *src, unsigned code_units, char *dst, size_t dst_cap) {
  size_t out = 0;
  for (unsigned i = 0; i < code_units && out + 1 < dst_cap; ++i) {
    const uint16_t ch = static_cast<uint16_t>(src[2 * i]) |
                        (static_cast<uint16_t>(src[2 * i + 1]) << 8);
    if (ch == 0) break;
    dst[out++] = (ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '?';
  }
  dst[out] = '\0';
}

bool allowReadOnlyUpiu(const uint8_t upiu[32], uint32_t data_bytes, bool from_device) {
  const uint8_t tc = upiu[0];
  if (tc == 0x00) {
    return data_bytes == 0 && !from_device;
  }
  if (tc == 0x16) {
    return data_bytes == 0 && !from_device &&
           upiu[5] == 1 && upiu[12] == 3 && upiu[13] == 2;
  }
  if (tc == 0x01) {
    const uint8_t cdb0 = upiu[16];
    if (cdb0 == 0x00) {
      return data_bytes == 0 && !from_device;
    }
    if (cdb0 == 0x25) {
      return data_bytes == 8 && from_device;
    }
    if (cdb0 == 0x28) {
      const uint32_t blocks = (static_cast<uint32_t>(upiu[23]) << 8) | upiu[24];
      return from_device && blocks >= 1 && blocks <= kMaxChunkBlocks &&
             data_bytes == blocks * kBlockBytes;
    }
  }
  return false;
}

struct WindowSliceCtx {
  uint64_t leading_skip;
  uint64_t total_bytes;
  bool (*user_sink)(void *, uint64_t, const uint8_t *, size_t);
  void *user_ctx;
  uint64_t copied;
};

bool windowSliceSink(void *ctx, uint64_t byte_off, const uint8_t *src, size_t bytes) {
  auto &s = *static_cast<WindowSliceCtx *>(ctx);
  const uint64_t chunk_end = byte_off + bytes;
  const uint64_t want_start = s.leading_skip;
  const uint64_t want_end = s.leading_skip + s.total_bytes;
  if (chunk_end <= want_start || byte_off >= want_end) return true;
  const uint64_t ov_start = byte_off > want_start ? byte_off : want_start;
  const uint64_t ov_end = chunk_end < want_end ? chunk_end : want_end;
  const size_t copy_len = static_cast<size_t>(ov_end - ov_start);
  const uint64_t src_off = ov_start - byte_off;
  const uint64_t dst_off = ov_start - want_start;
  if (!s.user_sink(s.user_ctx, dst_off, src + src_off, copy_len)) return false;
  s.copied += copy_len;
  return true;
}

bool copyBlockSink(void *ctx, uint64_t byte_off, const uint8_t *src, size_t bytes) {
  uint8_t *dst = static_cast<uint8_t *>(ctx);
  copyBytes(dst + byte_off, src, bytes);
  return true;
}

uint8_t g_init_block[kBlockBytes] = {};

}  // namespace

const char *phaseName(Phase p) {
  switch (p) {
    case Phase::Waiting: return "waiting";
    case Phase::ReadRecord: return "read-record";
    case Phase::VerifyHardware: return "verify-hardware";
    case Phase::AllocateDma: return "allocate-dma";
    case Phase::InstallOwner: return "install-owner";
    case Phase::SetupQueue: return "setup-queue";
    case Phase::CommandNop: return "cmd-nop";
    case Phase::CommandPowerMode: return "cmd-power";
    case Phase::Lun4SelfTest: return "lun4-self-test";
    case Phase::Lun0Capacity: return "lun0-capacity";
    case Phase::Lun0GptScan: return "lun0-gpt-scan";
    case Phase::Online: return "online";
    case Phase::Quarantined: return "quarantined";
  }
  return "unknown";
}

const char *errorName(Error e) {
  switch (e) {
    case Error::None: return "none";
    case Error::Busy: return "busy";
    case Error::AlreadyInitialized: return "already-init";
    case Error::InvalidPlatform: return "invalid-platform";
    case Error::InvalidBudget: return "invalid-budget";
    case Error::RamSlotReadFailed: return "ram-slot-read";
    case Error::InvalidOwnerTail: return "invalid-owner-tail";
    case Error::InvalidRecord: return "invalid-record";
    case Error::RecordEpochMismatch: return "record-epoch-mismatch";
    case Error::RecordNotMaintained: return "record-not-maintained";
    case Error::RecordUnsupportedClaim: return "record-unsupported-claim";
    case Error::GccObservationFailed: return "gcc-observation";
    case Error::HciReadFailed: return "hci-read";
    case Error::HciStateMismatch: return "hci-state-mismatch";
    case Error::SmmuReadFailed: return "smmu-read";
    case Error::SmmuHeaderMismatch: return "smmu-header-mismatch";
    case Error::SmmuStreamMismatch: return "smmu-stream-mismatch";
    case Error::SmmuContextMismatch: return "smmu-context-mismatch";
    case Error::HciDrift: return "hci-drift";
    case Error::DmaAllocFailed: return "dma-alloc";
    case Error::DmaRangeInvalid: return "dma-range";
    case Error::OwnerFailed: return "owner";
    case Error::QueueSetupFailed: return "queue-setup";
    case Error::NopFailed: return "nop";
    case Error::PowerModeFailed: return "power-mode";
    case Error::Lun4TurFailed: return "lun4-tur";
    case Error::Lun4CapacityFailed: return "lun4-capacity";
    case Error::Lun4ReadFailed: return "lun4-read";
    case Error::Lun4Mismatch: return "lun4-mismatch";
    case Error::Lun0TurFailed: return "lun0-tur";
    case Error::Lun0CapacityFailed: return "lun0-capacity";
    case Error::Lun0GptReadFailed: return "lun0-gpt-read";
    case Error::Lun0GptInvalid: return "lun0-gpt-invalid";
    case Error::NotOnline: return "not-online";
    case Error::ReadOutOfRange: return "read-out-of-range";
    case Error::ReadTransferFailed: return "read-transfer-failed";
    case Error::PostCheckFailed: return "post-check-failed";
  }
  return "unknown";
}

uint32_t crc32Step(uint32_t crc, const uint8_t *data, size_t bytes) {
  static constexpr uint32_t kNibble[16] = {
      0x00000000U, 0x1DB71064U, 0x3B6E20C8U, 0x26D930ACU,
      0x76DC4190U, 0x6B6B51F4U, 0x4DB26158U, 0x5005713CU,
      0xEDB88320U, 0xF00F9344U, 0xD6D6A3E8U, 0xCB61B38CU,
      0x9B64C2B0U, 0x86D3D2D4U, 0xA00AE278U, 0xBDBDF21CU,
  };
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= data[i];
    crc = (crc >> 4) ^ kNibble[crc & 0x0FU];
    crc = (crc >> 4) ^ kNibble[crc & 0x0FU];
  }
  return crc;
}

uint32_t ieeeCrc32(const uint8_t *data, size_t bytes) {
  return crc32Step(0xFFFFFFFFU, data, bytes) ^ 0xFFFFFFFFU;
}

bool Transport::failInit(Error e, uint64_t addr) {
  if (report_.error == Error::None) {
    report_.error = e;
    report_.failed_address = addr;
  }
  return false;
}

void Transport::quarantine(uint32_t reason) {
  __atomic_store_n(&online_, 0U, __ATOMIC_RELEASE);
  const unsigned first = (__atomic_exchange_n(&quarantined_, 1U, __ATOMIC_ACQ_REL) == 0U);
  write_window_.armed = false;
  report_.phase = Phase::Quarantined;
  if (first && token_.lease_id) {
    LockGuard guard(platform_);
    (void)apps_smmu_owner_quarantine(&token_, 0x52343100U | (reason & 0xFFU));
    if (platform_.wake_slot_free) {
      platform_.wake_slot_free(platform_.context, &slot_free_mask_);
    }
  }
}

bool Transport::read32(uint64_t pa, uint32_t &out) {
  return platform_.read32 && platform_.read32(platform_.context, pa, &out);
}

bool Transport::read64(uint64_t pa, uint64_t &out) {
  return platform_.read64 && platform_.read64(platform_.context, pa, &out);
}

bool Transport::writeHci32(uint32_t offset, uint32_t val) {
  bool allowed = false;
  if (offset == 0x20 && (val == kIsUtrcsBit || val == kIsUccsBit)) {
    allowed = true;
  } else if (offset == 0x24 && val <= kIsUtrcsBit) {
    allowed = true;
  } else if (offset == 0x58 && val != 0U && (val & (val - 1U)) == 0U) {
    for (unsigned s = 0; s < slot_count_; ++s) {
      if (val == slots_[s].bit) {
        allowed = true;
        break;
      }
    }
  } else if (offset == 0x60 && val <= 1U) {
    allowed = true;
  } else if (offset == 0x50 && val == static_cast<uint32_t>(dma_.physical)) {
    allowed = true;
  } else if (offset == 0x54 && val == static_cast<uint32_t>(dma_.physical >> 32)) {
    allowed = true;
  } else if (offset == 0x90 && val == 0x01U) {
    // Read-only UIC DME_GET only.
    allowed = true;
  } else if (offset == 0x94 || offset == 0x98 || offset == 0x9C) {
    allowed = true;
  }
  if (!allowed) return false;
  return platform_.barrier(platform_.context) &&
         platform_.write32(platform_.context, kHciBase + offset, val) &&
         platform_.barrier(platform_.context);
}

bool Transport::cacheOp(sm8250_ufs::CacheOp op, size_t off, size_t bytes) {
  if (!bytes || off >= dma_.bytes || bytes > dma_.bytes - off) return false;
  const size_t first = off & ~size_t(63);
  const size_t end = (off + bytes + 63) & ~size_t(63);
  if (end > dma_.bytes || end <= first) return false;
  return platform_.barrier(platform_.context) &&
         platform_.cache(platform_.context, op, first, end - first) &&
         platform_.barrier(platform_.context);
}

void Transport::configureSlots(unsigned count) {
  if (count == 0) count = 1;
  if (count > kMaxSlots) count = kMaxSlots;
  slot_count_ = count;
  slot_free_mask_ = (count == 32) ? 0xFFFFFFFFU : ((1U << count) - 1U);
  slots_in_use_ = 0;
  slots_peak_ = 0;
  slot_waiters_ = 0;
  slot_waits_ = 0;
  __atomic_store_n(&outstanding_mask_, 0U, __ATOMIC_RELEASE);

  for (unsigned s = 0; s < count; ++s) {
    SlotLayout &sl = slots_[s];
    sl.index = s;
    sl.entry = 2U * s;
    sl.bit = 1U << sl.entry;
    sl.utrd_off = static_cast<size_t>(sl.entry) * 32U;  // 64 * s (own 64-byte cache line)
    if (s == 0) {
      sl.ucd_off = 4096U;
      sl.rsp_off = 4608U;
      sl.prdt_off = 5120U;
      sl.data_off = kDataOffset;
    } else {
      sl.ucd_off = kExtraUcdOffset + static_cast<size_t>(s - 1U) * kExtraUcdStride;
      sl.rsp_off = sl.ucd_off + 512U;
      sl.prdt_off = sl.ucd_off + 1024U;
      sl.data_off = kExtraDataOffset + static_cast<size_t>(s - 1U) * kMaxDataBytes;
    }
  }
}

int Transport::acquireSlot() {
  LockGuard guard(platform_);
  while (slot_free_mask_ == 0U) {
    if (!online()) return -1;
    ++slot_waits_;
    if (platform_.wait_slot_free) {
      ++slot_waiters_;
      platform_.wait_slot_free(platform_.context, &slot_free_mask_);
      if (slot_waiters_ > 0) --slot_waiters_;
    } else {
      return -1;
    }
  }
  if (!online()) return -1;
  const unsigned s = static_cast<unsigned>(__builtin_ctz(slot_free_mask_));
  slot_free_mask_ &= ~(1U << s);
  ++slots_in_use_;
  if (slots_in_use_ > slots_peak_) slots_peak_ = slots_in_use_;
  return static_cast<int>(s);
}

void Transport::releaseSlot(unsigned slot_idx) {
  if (slot_idx >= slot_count_) return;
  LockGuard guard(platform_);
  slot_free_mask_ |= (1U << slot_idx);
  if (slots_in_use_ > 0) --slots_in_use_;
  if (slot_waiters_ > 0 && platform_.wake_slot_free) {
    platform_.wake_slot_free(platform_.context, &slot_free_mask_);
  }
}

bool Transport::enableInterruptMode() {
  if (!online()) return false;
  LockGuard guard(platform_);
  if (!online()) return false;
  if (!writeHci32(0x24, kIsUtrcsBit)) return false;
  __atomic_store_n(&expected_ie_, kIsUtrcsBit, __ATOMIC_RELEASE);
  return true;
}

void Transport::disableInterruptMode() {
  LockGuard guard(platform_);
  __atomic_store_n(&expected_ie_, 0U, __ATOMIC_RELEASE);
  (void)writeHci32(0x24, 0U);
}

bool Transport::observeReadThunk(void *ctx, uint64_t pa, uint32_t *out) {
  auto &self = *static_cast<Transport *>(ctx);
  return out && self.read32(pa, *out);
}

bool Transport::verifyRecord() {
  report_.phase = Phase::ReadRecord;
  record_ = {};
  uint32_t jown_magic = 0, jown_seq = 0;
  if (!platform_.read_ram_slot(platform_.context, &record_, &jown_magic, &jown_seq))
    return failInit(Error::RamSlotReadFailed, kRamSlotPhysical);
  report_.jown_sequence = jown_seq;
  if (jown_magic != kOwnerMagic || jown_seq == 0)
    return failInit(Error::InvalidOwnerTail, kOwnerPagePhysical + kOwnerOffsetInPage);

  report_.record_sequence = record_.boot_sequence;
  report_.record_crc32 = record_.crc32;

  if (!r35_record_validate(&record_))
    return failInit(Error::InvalidRecord, kRamSlotPhysical);
  if (record_.tz_exclusion_proven || record_.dma_ownership_granted ||
      record_.global_dma_drain_proven || record_.root_ready)
    return failInit(Error::RecordUnsupportedClaim, kRamSlotPhysical);
  if (record_.boot_sequence != jown_seq)
    return failInit(Error::RecordEpochMismatch, kRamSlotPhysical);
  if (record_.status != R35Maintained || record_.phase != R35Done ||
      !record_.finished || !record_.host_stopped ||
      record_.disabled_mask != 0xCU || record_.synchronized_mask != 0xCU ||
      !record_.routes_unchanged || !record_.display_config_unchanged ||
      !record_.old_namespace_captured || !record_.post_detacher_recorded ||
      !record_.post_detacher_preserved || !record_.maintenance_record_valid ||
      record_.selected_slots[0] != kUfsSlot4e0 || record_.selected_slots[1] != kUfsSlotE0 ||
      record_.selected_banks[0] != 2 || record_.selected_banks[1] != 3)
    return failInit(Error::RecordNotMaintained, kRamSlotPhysical);

  report_.record_valid = true;
  return true;
}

bool Transport::verifyHardware() {
  report_.phase = Phase::VerifyHardware;
  if (!platform_.barrier(platform_.context))
    return failInit(Error::HciReadFailed, kHciBase);

  const auto *profile = shengufs::platformProfile(shengufs::Platform::Sm8250);
  const shengufs::PlatformIdentity identity{profile->soc, profile->controller,
                                            profile->host, profile->smmu};
  const shengufs::Range ranges[] = {
      {kGccBase, 0x80000}, {kHciBase, 0x3000}, {kSmmuBase, 0x100000}};
  const shengufs::ReadGrant grant{ranges, 3, true};
  const auto obs = shengufs::observeUfs(shengufs::Platform::Sm8250, identity,
                                        grant, observeReadThunk, this);
  if (obs.status != shengufs::ObservationStatus::Captured)
    return failInit(Error::GccObservationFailed, obs.failedAddress ? obs.failedAddress : kGccBase);

  uint32_t hci1[R35_HCI_WORDS] = {};
  for (unsigned i = 0; i < R35_HCI_WORDS; ++i) {
    const uint64_t pa = hciAddress(i);
    if (!read32(pa, hci1[i])) return failInit(Error::HciReadFailed, pa);
    if (i != R35Is && hci1[i] != record_.after.hci[i])
      return failInit(Error::HciStateMismatch, pa);
  }
  if (hci1[R35Ver] != 0x300U || (hci1[R35Cap] & (1U << 30)) ||
      hci1[R35Hce] != 1U || (hci1[R35Hcs] & 0x3FU) != 0x0FU ||
      (hci1[R35Is] & kHciInitFatalMask) || hci1[R35Ie] != 0U ||
      hci1[R35TransferDoorbell] != 0U || hci1[R35TaskDoorbell] != 0U ||
      hci1[R35TransferRunStop] != 0U || hci1[R35TaskRunStop] != 0U)
    return failInit(Error::HciStateMismatch, kHciBase);

  static const unsigned hdr_offsets[4] = {0x20, 0x24, 0x28, 0x00};
  for (unsigned i = 0; i < 4; ++i) {
    uint32_t v = 0;
    const uint64_t pa = kSmmuBase + hdr_offsets[i];
    if (!read32(pa, v)) return failInit(Error::SmmuReadFailed, pa);
    if (v != record_.after.headers[i]) return failInit(Error::SmmuHeaderMismatch, pa);
  }

  unsigned match4e0 = 0, matchE0 = 0;
  for (unsigned i = 0; i < R35_GROUPS; ++i) {
    uint32_t smr = 0, s2cr = 0;
    const uint64_t pa_smr = kSmmuBase + 0x800 + 4U * i;
    const uint64_t pa_s2cr = kSmmuBase + 0xC00 + 4U * i;
    if (!read32(pa_smr, smr)) return failInit(Error::SmmuReadFailed, pa_smr);
    if (!read32(pa_s2cr, s2cr)) return failInit(Error::SmmuReadFailed, pa_s2cr);

    if (i == kUfsSlot4e0) {
      if (smr != kUfsSmr4e0 || s2cr != 2U) return failInit(Error::SmmuStreamMismatch, pa_smr);
      ++match4e0;
      continue;
    }
    if (i == kUfsSlotE0) {
      if (smr != kUfsSmrE0 || s2cr != 3U) return failInit(Error::SmmuStreamMismatch, pa_smr);
      ++matchE0;
      continue;
    }
    if (i == kDisplaySlot) {
      if (smr != kDisplaySmr || s2cr != kDisplayS2cr)
        return failInit(Error::SmmuStreamMismatch, pa_smr);
      continue;
    }
    if (!(smr & 0x80000000U)) continue;
    const uint32_t mask = (smr >> 16) & 0x7FFFU;
    const uint32_t type = (s2cr >> 16) & 3U;
    const uint32_t bank = s2cr & 255U;
    if ((((smr ^ 0x4e0U) & 0xFFFFU) & ~mask) == 0 ||
        (((smr ^ 0x0e0U) & 0xFFFFU) & ~mask) == 0)
      return failInit(Error::SmmuStreamMismatch, pa_smr);
    if (type == 0 && (bank == 2 || bank == 3))
      return failInit(Error::SmmuStreamMismatch, pa_s2cr);
  }
  if (match4e0 != 1 || matchE0 != 1)
    return failInit(Error::SmmuStreamMismatch, kSmmuBase + 0x800);

  for (unsigned idx = 0; idx < 2; ++idx) {
    const unsigned bank = idx + 2;
    const R35Context &expected = record_.after.context[idx];
    for (unsigned w = 0; w < R35_CONTEXT_WORDS; ++w) {
      uint32_t val = 0;
      const uint64_t pa = contextAddress(bank, w);
      if (!read32(pa, val)) return failInit(Error::SmmuReadFailed, pa);
      if (val != expected.words[w]) return failInit(Error::SmmuContextMismatch, pa);
    }
    const uint64_t cb_base = kSmmuBase + 0x80000ULL + (static_cast<uint64_t>(bank) << 12);
    for (unsigned t = 0; t < 2; ++t) {
      uint64_t wide = 0;
      const uint64_t pa = cb_base + 0x20ULL + 8ULL * t;
      if (!read64(pa, wide)) return failInit(Error::SmmuReadFailed, pa);
      if (wide != expected.ttbr[t]) return failInit(Error::SmmuContextMismatch, pa);
    }
    const uint32_t sctlr = expected.words[R35Sctlr];
    const uint32_t cbar = expected.words[R35Cbar];
    const uint32_t cba2r = expected.words[R35Cba2r];
    const uint32_t fsr = expected.words[R35Fsr];
    const uint32_t tlbstatus = expected.words[R35Tlbstatus];
    if ((sctlr & 1U) || ((cbar >> 16) & 3U) != 1U || cba2r != 1U ||
        (fsr & ~0x400U) != 0U || tlbstatus != 0U)
      return failInit(Error::SmmuContextMismatch, cb_base);
  }

  if (!platform_.barrier(platform_.context)) return failInit(Error::HciDrift, kHciBase);
  for (unsigned i = 0; i < R35_HCI_WORDS; ++i) {
    uint32_t v = 0;
    const uint64_t pa = hciAddress(i);
    if (!read32(pa, v)) return failInit(Error::HciReadFailed, pa);
    if (v != hci1[i]) return failInit(Error::HciDrift, pa);
  }

  report_.hardware_matched = true;
  return true;
}

bool Transport::verifyDmaRange(const sm8250_ufs::DmaView &dma) {
  const bool single_ok = (dma.bytes == kDmaBytes);
  const bool multi_ok = (dma.bytes == kMultiSlotDmaBytes);
  if (!dma.cpu || (reinterpret_cast<uintptr_t>(dma.cpu) & 4095U) ||
      (!single_ok && !multi_ok) || !dma.physical || (dma.physical & 4095U) ||
      dma.physical > UINT64_MAX - dma.bytes ||
      reinterpret_cast<uintptr_t>(dma.cpu) > UINTPTR_MAX - dma.bytes)
    return false;
  const rp::OwnedDmaLayout layout{
      {dma.physical, kDmaBytes},
      {dma.physical, 32},
      {dma.physical + 4096, 32},
      {dma.physical + 4608, 512},
      {dma.physical + 5120, 16},
      {dma.physical + kDataOffset, kMaxDataBytes}};
  if (rp::validateLayout(layout) != rp::Error::None) return false;
  const uint32_t id2 = record_.after.headers[2];
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = sg::addressBits((id2 >> shift) & 15U);
    if (!bits) return false;
    const uint64_t limit = 1ULL << bits;
    if (dma.physical >= limit || dma.bytes > limit - dma.physical) return false;
  }
  if (!(record_.after.hci[R35Cap] & (1U << 24)) &&
      dma.physical + dma.bytes - 1 > UINT32_MAX)
    return false;
  static const uint64_t forbidden[][2] = {
      {0x00100000ULL, 0x00080000ULL},
      {0x01D84000ULL, 0x00014000ULL},
      {0x15000000ULL, 0x00100000ULL},
      {0x9C000000ULL, 0x02400000ULL},
      {0xB0000000ULL, 0x00080000ULL},
  };
  for (const auto &r : forbidden) {
    if (rangesOverlap(dma.physical, dma.bytes, r[0], r[1])) return false;
  }
  return true;
}

bool Transport::setupOwnerAndQueue() {
  report_.phase = Phase::AllocateDma;
  dma_ = {};
  if (!platform_.allocate_dma(platform_.context, &dma_))
    return failInit(Error::DmaAllocFailed, 0);
  report_.dma_physical = dma_.physical;
  if (!verifyDmaRange(dma_)) return failInit(Error::DmaRangeInvalid, dma_.physical);

  const unsigned nutrs = (record_.after.hci[R35Cap] & 0x1FU) + 1U;
  unsigned desired_slots = 1U;
  if (dma_.bytes == kMultiSlotDmaBytes) {
    const unsigned max_even = (nutrs + 1U) / 2U;
    desired_slots = max_even < kMaxSlots ? max_even : kMaxSlots;
    if (desired_slots == 0) desired_slots = 1U;
  }
  configureSlots(desired_slots);

  report_.phase = Phase::InstallOwner;
  claim_ = {};
  claim_.client_id = 0x4A37313646523431ULL;  // "J716FR41"
  claim_.handoff_epoch = (static_cast<uint64_t>(record_.boot_sequence) << 32) | 1ULL;
  claim_.controller_base = kHciBase;
  claim_.smmu_base = kSmmuBase;
  claim_.sid_count = 2;
  claim_.slot_count = 2;
  claim_.sids[0] = 0x00e0;
  claim_.sids[1] = 0x04e0;
  claim_.slots[0] = kUfsSlotE0;
  claim_.slots[1] = kUfsSlot4e0;
  claim_.bank = 2;
  claim_.dma_base = dma_.physical;
  claim_.dma_bytes = dma_.bytes;

  AppsSmmuHandoff handoff = {};
  handoff.authorization_id =
      record_.boot_id ^ (static_cast<uint64_t>(record_.boot_sequence) << 32) ^ record_.crc32;
  if (handoff.authorization_id == 0) handoff.authorization_id = 1;
  handoff.flags = APPS_SMMU_HANDOFF_REQUIRED;
  handoff.claim = claim_;

  report_.owner_error = apps_smmu_owner_install_handoff(&handoff);
  if (report_.owner_error != APPS_SMMU_OK) return failInit(Error::OwnerFailed, kSmmuBase);
  report_.owner_error = apps_smmu_owner_try_acquire(&claim_, &token_);
  if (report_.owner_error != APPS_SMMU_OK) return failInit(Error::OwnerFailed, kSmmuBase);
  report_.owner_error = apps_smmu_owner_publication_begin(&token_);
  if (report_.owner_error != APPS_SMMU_OK) return failInit(Error::OwnerFailed, kSmmuBase);
  report_.owner_error = apps_smmu_owner_publication_complete(&token_);
  if (report_.owner_error != APPS_SMMU_OK) return failInit(Error::OwnerFailed, kSmmuBase);

  report_.phase = Phase::SetupQueue;
  if (!writeHci32(0x50, static_cast<uint32_t>(dma_.physical)) ||
      !writeHci32(0x54, static_cast<uint32_t>(dma_.physical >> 32)))
    return failInit(Error::QueueSetupFailed, kHciBase + 0x50);

  uint32_t lo = 0, hi = 0, rsr = 0;
  if (!read32(kHciBase + 0x50, lo) || !read32(kHciBase + 0x54, hi) ||
      !read32(kHciBase + 0x60, rsr) ||
      (static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32)) != dma_.physical ||
      rsr != 0U)
    return failInit(Error::QueueSetupFailed, kHciBase + 0x50);

  if (!writeHci32(0x60, 1U)) return failInit(Error::QueueSetupFailed, kHciBase + 0x60);

  uint32_t hce = 0, hcs = 0, db = 0, tdb = 0, ie = 0, is = 0;
  if (!read32(kHciBase + 0x34, hce) || !read32(kHciBase + 0x30, hcs) ||
      !read32(kHciBase + 0x60, rsr) || !read32(kHciBase + 0x58, db) ||
      !read32(kHciBase + 0x78, tdb) || !read32(kHciBase + 0x24, ie) ||
      !read32(kHciBase + 0x20, is) ||
      hce != 1U || (hcs & 3U) != 3U || rsr != 1U || db != 0U || tdb != 0U ||
      ie != 0U || (is & kHciFatalMask) != 0U ||
      apps_smmu_owner_queue_started(&token_) != APPS_SMMU_OK) {
    quarantine(static_cast<uint32_t>(Error::QueueSetupFailed));
    return failInit(Error::QueueSetupFailed, kHciBase + 0x60);
  }

  report_.queue_started = true;
  return true;
}

bool Transport::allowUpiu(const uint8_t upiu[32], uint32_t data_bytes, DataDir dir) const {
  if (dir != DataDir::ToDevice &&
      allowReadOnlyUpiu(upiu, data_bytes, dir == DataDir::FromDevice)) {
    return true;
  }
  if (!write_window_.armed || __atomic_load_n(&quarantined_, __ATOMIC_ACQUIRE) != 0) {
    return false;
  }
  if (upiu[0] != 0x01 || upiu[2] != kUserLun) {
    return false;
  }
  const uint8_t cdb0 = upiu[16];
  if (cdb0 == 0x2A) {
    if (dir != DataDir::ToDevice || upiu[1] != 0x20 || (upiu[17] & ~0x08U) != 0) {
      return false;
    }
    const uint32_t blocks = (static_cast<uint32_t>(upiu[23]) << 8) | upiu[24];
    if (blocks == 0 || blocks > kMaxChunkBlocks || data_bytes != blocks * kBlockBytes) {
      return false;
    }
    const uint64_t lba = static_cast<uint64_t>(loadBe32(upiu + 18));
    if (lba < write_window_.first_lba || lba < write_window_.min_allowed_lba) {
      return false;
    }
    const uint64_t win_end = write_window_.first_lba + write_window_.block_count;
    if (lba >= win_end || blocks > win_end - lba ||
        lba >= write_window_.max_allowed_lba_excl ||
        blocks > write_window_.max_allowed_lba_excl - lba) {
      return false;
    }
    return true;
  }
  if (cdb0 == 0x35) {
    return dir == DataDir::None && data_bytes == 0 && upiu[1] == 0x00;
  }
  return false;
}

Transport::CmdOutcome Transport::submitOnSlot(unsigned slot_idx, const uint8_t upiu[32],
                                              uint32_t data_bytes, DataDir dir) {
  CmdOutcome out = {};
  if (slot_idx >= slot_count_ || __atomic_load_n(&quarantined_, __ATOMIC_ACQUIRE)) return out;
  if (!allowUpiu(upiu, data_bytes, dir)) return out;
  AppsSmmuResult owner_rc = APPS_SMMU_OK;
  {
    LockGuard guard(platform_);
    owner_rc = apps_smmu_owner_validate(&token_, &claim_);
  }
  if (owner_rc != APPS_SMMU_OK) {
    if (platform_.log_fault) {
      platform_.log_fault(platform_.context, "owner-validate",
                          static_cast<uint32_t>(owner_rc), 0U, 0U, 0U, slot_idx, 0ULL);
    }
    quarantine(static_cast<uint32_t>(Error::OwnerFailed));
    return out;
  }

  const SlotLayout &sl = slots_[slot_idx];
  const uint32_t ie_want = __atomic_load_n(&expected_ie_, __ATOMIC_ACQUIRE);

  uint32_t hce = 0, hcs = 0, ie = 0, is = 0, db = 0, tdb = 0, rsr = 0, lo = 0, hi = 0;
  if (!platform_.barrier(platform_.context) ||
      !read32(kHciBase + 0x34, hce) || !read32(kHciBase + 0x30, hcs) ||
      !read32(kHciBase + 0x24, ie) || !read32(kHciBase + 0x20, is) ||
      !read32(kHciBase + 0x58, db) || !read32(kHciBase + 0x78, tdb) ||
      !read32(kHciBase + 0x60, rsr) || !read32(kHciBase + 0x50, lo) ||
      !read32(kHciBase + 0x54, hi) ||
      hce != 1U || (hcs & 3U) != 3U || ie != ie_want || (is & kHciFatalMask) != 0U ||
      (db & sl.bit) != 0U || tdb != 0U || rsr != 1U ||
      (static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32)) != dma_.physical) {
    if (platform_.log_fault) {
      platform_.log_fault(platform_.context, "pre-submit", is, db, tdb, rsr, 0U, 0ULL);
    }
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }

  uint8_t *utrd = dma_.cpu + sl.utrd_off;
  uint8_t *ucd = dma_.cpu + sl.ucd_off;
  uint8_t *prdt = dma_.cpu + sl.prdt_off;
  clearBytes(utrd, 64);
  clearBytes(ucd, 1088);

  const uint32_t dir_bits = (dir == DataDir::FromDevice) ? (2U << 25)
                          : (dir == DataDir::ToDevice)   ? (1U << 25)
                                                         : 0U;
  const uint32_t int_bit = (ie_want != 0U) ? kUtrdIntBit : 0U;
  const uint64_t ucd_pa = dma_.physical + sl.ucd_off;
  storeLe32(utrd + 0, 0x10000000U | dir_bits | int_bit);
  storeLe32(utrd + 8, 15U);
  storeLe32(utrd + 16, static_cast<uint32_t>(ucd_pa));
  storeLe32(utrd + 20, static_cast<uint32_t>(ucd_pa >> 32));
  storeLe32(utrd + 24, 128U | (128U << 16));
  storeLe32(utrd + 28, (data_bytes ? 1U : 0U) | (256U << 16));

  copyBytes(ucd, upiu, 32);
  if (data_bytes) {
    const uint64_t data_pa = dma_.physical + sl.data_off;
    storeLe32(prdt + 0, static_cast<uint32_t>(data_pa));
    storeLe32(prdt + 4, static_cast<uint32_t>(data_pa >> 32));
    storeLe32(prdt + 8, 0U);
    storeLe32(prdt + 12, data_bytes - 1U);
  }

  if (!cacheOp(sm8250_ufs::CacheOp::CleanInvalidate, sl.utrd_off, 64) ||
      !cacheOp(sm8250_ufs::CacheOp::CleanInvalidate, sl.ucd_off, 1088)) {
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }
  if (data_bytes) {
    const auto pre_op = (dir == DataDir::ToDevice) ? sm8250_ufs::CacheOp::CleanInvalidate
                                                   : sm8250_ufs::CacheOp::Invalidate;
    if (!cacheOp(pre_op, sl.data_off, data_bytes)) {
      quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
      return out;
    }
  }

  if (ie_want == 0U && !writeHci32(0x20, kIsUtrcsBit)) {
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }
  __atomic_or_fetch(&outstanding_mask_, sl.bit, __ATOMIC_RELEASE);
  if (!writeHci32(0x58, sl.bit)) {
    __atomic_and_fetch(&outstanding_mask_, ~sl.bit, __ATOMIC_RELEASE);
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }

  uint64_t t0 = 0;
  if (!platform_.ticks(platform_.context, &t0)) {
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }

  bool done = false;
  uint32_t polls_used = 0;
  uint64_t last_now = t0;
  for (uint32_t poll = 0; poll < budget_.command_max_polls; ++poll) {
    polls_used = poll + 1U;
    const uint32_t seen_gen =
        platform_.completion_gen ? platform_.completion_gen(platform_.context, slot_idx) : 0U;
    uint64_t now = 0;
    if (!read32(kHciBase + 0x58, db) || !read32(kHciBase + 0x78, tdb) ||
        !read32(kHciBase + 0x20, is) || !read32(kHciBase + 0x60, rsr) ||
        !platform_.ticks(platform_.context, &now) ||
        rsr != 1U || (is & kHciFatalMask) != 0U || now < t0) {
      if (platform_.log_fault) {
        platform_.log_fault(platform_.context, "poll-fatal", is, db, tdb, rsr,
                            polls_used, now >= t0 ? (now - t0) : 0ULL);
      }
      quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
      return out;
    }
    last_now = now;
    if ((db & sl.bit) == 0U) {
      done = true;
      break;
    }
    if (now - t0 >= budget_.command_timeout_ticks) {
      if (read32(kHciBase + 0x58, db) && (db & sl.bit) == 0U) {
        done = true;
        break;
      }
      if (platform_.log_fault) {
        platform_.log_fault(platform_.context, "poll-timeout", is, db, tdb, rsr,
                            polls_used, now - t0);
      }
      quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
      return out;
    }
    if (ie_want != 0U && platform_.wait_completion) {
      platform_.wait_completion(platform_.context, slot_idx, seen_gen, t0);
    } else if (poll >= 64U && (poll & 63U) == 0U && platform_.pause) {
      platform_.pause(platform_.context);
    }
  }
  if (!done) {
    if (platform_.log_fault) {
      platform_.log_fault(platform_.context, "poll-exhausted", is, db, tdb, rsr,
                          polls_used, last_now >= t0 ? (last_now - t0) : 0ULL);
    }
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }
  __atomic_and_fetch(&outstanding_mask_, ~sl.bit, __ATOMIC_RELEASE);

  if (!cacheOp(sm8250_ufs::CacheOp::Invalidate, sl.utrd_off, 64) ||
      !cacheOp(sm8250_ufs::CacheOp::Invalidate, sl.rsp_off, 512)) {
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }
  if (data_bytes && dir == DataDir::FromDevice &&
      !cacheOp(sm8250_ufs::CacheOp::Invalidate, sl.data_off, data_bytes)) {
    quarantine(static_cast<uint32_t>(Error::ReadTransferFailed));
    return out;
  }

  out.ocs = loadLe32(utrd + 8) & 0xFFU;
  const uint8_t *rsp = dma_.cpu + sl.rsp_off;
  out.rsp_type = rsp[0] & 0x3FU;
  out.rsp_status = rsp[6];
  out.scsi_status = rsp[7];
  if (out.rsp_type == 0x21 && out.scsi_status == 0x02) {
    const uint16_t dseg = (static_cast<uint16_t>(rsp[10]) << 8) | rsp[11];
    if (dseg >= 5) out.sense_key = rsp[34 + 2] & 0x0FU;
  }
  if (out.ocs != 0 || rsp[3] != upiu[3]) return out;
  out.ok = true;
  return out;
}

bool Transport::cmdNopSlot0() {
  uint8_t upiu[32] = {};
  upiu[0] = 0x00;
  upiu[3] = 0;
  const auto res = submitOnSlot(0, upiu, 0, DataDir::None);
  return res.ok && res.rsp_type == 0x20 && res.rsp_status == 0;
}

bool Transport::cmdPowerModeSlot0() {
  uint8_t upiu[32] = {};
  upiu[0] = 0x16;
  upiu[3] = 0;
  upiu[5] = 1;
  upiu[12] = 3;
  upiu[13] = 2;
  const auto res = submitOnSlot(0, upiu, 0, DataDir::None);
  if (!res.ok || res.rsp_type != 0x36 || res.rsp_status != 0) return false;
  return loadBe32(dma_.cpu + slots_[0].rsp_off + 20) == 0x11U;
}

bool Transport::cmdTurSlot0(uint8_t lun) {
  for (unsigned attempt = 0; attempt <= budget_.tur_retries; ++attempt) {
    uint8_t upiu[32] = {};
    upiu[0] = 0x01;
    upiu[2] = lun;
    upiu[3] = 0;
    upiu[16] = 0x00;
    const auto res = submitOnSlot(0, upiu, 0, DataDir::None);
    if (!res.ok || res.rsp_type != 0x21 || res.rsp_status != 0) return false;
    if (res.scsi_status == 0x00) return true;
    if (((res.scsi_status == 0x02 && res.sense_key == 0x06) ||
         res.scsi_status == 0x08 || res.scsi_status == 0x28) &&
        attempt < budget_.tur_retries)
      continue;
    return false;
  }
  return false;
}

bool Transport::cmdReadCapacitySlot0(uint8_t lun, LunInfo &out) {
  out = {};
  uint8_t upiu[32] = {};
  upiu[0] = 0x01;
  upiu[1] = 0x40;
  upiu[2] = lun;
  upiu[3] = 0;
  upiu[15] = 8;
  upiu[16] = 0x25;
  const auto res = submitOnSlot(0, upiu, 8, DataDir::FromDevice);
  if (!res.ok || res.rsp_type != 0x21 || res.rsp_status != 0 || res.scsi_status != 0)
    return false;
  const uint8_t *d = dma_.cpu + slots_[0].data_off;
  const uint32_t last_lba = loadBe32(d);
  const uint32_t blk_bytes = loadBe32(d + 4);
  if (blk_bytes != kBlockBytes || last_lba == 0 || last_lba == 0xFFFFFFFFU)
    return false;
  out.ready = true;
  out.blocks = static_cast<uint64_t>(last_lba) + 1ULL;
  out.block_bytes = blk_bytes;
  return true;
}

bool Transport::cmdRead10Chunk(unsigned slot_idx, uint8_t lun, uint64_t lba,
                               uint32_t blocks, uint8_t *dst) {
  if (slot_idx >= slot_count_ || blocks == 0 || blocks > kMaxChunkBlocks || lba > 0xFFFFFFFFULL)
    return false;
  const LunInfo &info = (lun == kUserLun) ? report_.lun0 :
                        (lun == kKnownLun) ? report_.lun4 : LunInfo{};
  if (!info.ready || lba >= info.blocks || blocks > info.blocks - lba)
    return false;

  const SlotLayout &sl = slots_[slot_idx];
  const uint32_t bytes = blocks * kBlockBytes;
  for (unsigned attempt = 0; attempt <= budget_.tur_retries; ++attempt) {
    uint8_t upiu[32] = {};
    upiu[0] = 0x01;
    upiu[1] = 0x40;
    upiu[2] = lun;
    upiu[3] = static_cast<uint8_t>(sl.entry);
    upiu[12] = static_cast<uint8_t>(bytes >> 24);
    upiu[13] = static_cast<uint8_t>(bytes >> 16);
    upiu[14] = static_cast<uint8_t>(bytes >> 8);
    upiu[15] = static_cast<uint8_t>(bytes);
    upiu[16] = 0x28;
    upiu[18] = static_cast<uint8_t>(lba >> 24);
    upiu[19] = static_cast<uint8_t>(lba >> 16);
    upiu[20] = static_cast<uint8_t>(lba >> 8);
    upiu[21] = static_cast<uint8_t>(lba);
    upiu[23] = static_cast<uint8_t>(blocks >> 8);
    upiu[24] = static_cast<uint8_t>(blocks);

    const auto res = submitOnSlot(slot_idx, upiu, bytes, DataDir::FromDevice);
    if (!res.ok || res.rsp_type != 0x21 || res.rsp_status != 0) return false;
    if (res.scsi_status == 0x00) {
      if (dst) copyBytes(dst, dma_.cpu + sl.data_off, bytes);
      __atomic_add_fetch(&read_commands_, 1ULL, __ATOMIC_RELAXED);
      __atomic_add_fetch(&blocks_read_, blocks, __ATOMIC_RELAXED);
      uint32_t prev = __atomic_load_n(&max_chunk_blocks_, __ATOMIC_RELAXED);
      while (blocks > prev && !__atomic_compare_exchange_n(
                                  &max_chunk_blocks_, &prev, blocks, false,
                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
      return true;
    }
    if ((res.scsi_status == 0x08 || res.scsi_status == 0x28) && attempt < budget_.tur_retries)
      continue;
    return false;
  }
  return false;
}

bool Transport::cmdWrite10Chunk(unsigned slot_idx, uint8_t lun, uint64_t lba, uint32_t blocks,
                                const uint8_t *src, bool fua) {
  if (slot_idx >= slot_count_ || !write_window_.armed || lun != kUserLun || !src ||
      blocks == 0 || blocks > kMaxChunkBlocks || lba > 0xFFFFFFFFULL) {
    return false;
  }
  const uint64_t win_end = write_window_.first_lba + write_window_.block_count;
  if (lba < write_window_.first_lba || lba >= win_end || blocks > win_end - lba) {
    return false;
  }
  const SlotLayout &sl = slots_[slot_idx];
  const uint32_t bytes = blocks * kBlockBytes;
  for (unsigned attempt = 0; attempt <= budget_.tur_retries; ++attempt) {
    copyBytes(dma_.cpu + sl.data_off, src, bytes);
    uint8_t upiu[32] = {};
    upiu[0] = 0x01;
    upiu[1] = 0x20;
    upiu[2] = lun;
    upiu[3] = static_cast<uint8_t>(sl.entry);
    upiu[12] = static_cast<uint8_t>(bytes >> 24);
    upiu[13] = static_cast<uint8_t>(bytes >> 16);
    upiu[14] = static_cast<uint8_t>(bytes >> 8);
    upiu[15] = static_cast<uint8_t>(bytes);
    upiu[16] = 0x2A;
    upiu[17] = fua ? 0x08U : 0x00U;
    upiu[18] = static_cast<uint8_t>(lba >> 24);
    upiu[19] = static_cast<uint8_t>(lba >> 16);
    upiu[20] = static_cast<uint8_t>(lba >> 8);
    upiu[21] = static_cast<uint8_t>(lba);
    upiu[23] = static_cast<uint8_t>(blocks >> 8);
    upiu[24] = static_cast<uint8_t>(blocks);

    const auto res = submitOnSlot(slot_idx, upiu, bytes, DataDir::ToDevice);
    if (!res.ok || res.rsp_type != 0x21 || res.rsp_status != 0) return false;
    if (res.scsi_status == 0x00) {
      __atomic_add_fetch(&write_commands_, 1ULL, __ATOMIC_RELAXED);
      __atomic_add_fetch(&blocks_written_, blocks, __ATOMIC_RELAXED);
      uint32_t prev = __atomic_load_n(&max_chunk_blocks_, __ATOMIC_RELAXED);
      while (blocks > prev && !__atomic_compare_exchange_n(
                                  &max_chunk_blocks_, &prev, blocks, false,
                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
      return true;
    }
    if ((res.scsi_status == 0x08 || res.scsi_status == 0x28) && attempt < budget_.tur_retries)
      continue;
    return false;
  }
  return false;
}

bool Transport::cmdSyncCache10(unsigned slot_idx, uint8_t lun) {
  if (slot_idx >= slot_count_ || !write_window_.armed || lun != kUserLun) return false;
  const SlotLayout &sl = slots_[slot_idx];
  for (unsigned attempt = 0; attempt <= budget_.tur_retries; ++attempt) {
    uint8_t upiu[32] = {};
    upiu[0] = 0x01;
    upiu[1] = 0x00;
    upiu[2] = lun;
    upiu[3] = static_cast<uint8_t>(sl.entry);
    upiu[16] = 0x35;

    const auto res = submitOnSlot(slot_idx, upiu, 0, DataDir::None);
    if (!res.ok || res.rsp_type != 0x21 || res.rsp_status != 0) return false;
    if (res.scsi_status == 0x00) {
      __atomic_add_fetch(&sync_commands_, 1ULL, __ATOMIC_RELAXED);
      return true;
    }
    if ((res.scsi_status == 0x08 || res.scsi_status == 0x28) && attempt < budget_.tur_retries)
      continue;
    return false;
  }
  return false;
}

void Transport::parseShngRootSlot0() {
  GptSummary &g = report_.gpt;
  ShngRootManifest &m = g.manifest;
  m = {};
  if (!g.found_userdata || g.userdata_last_lba < g.userdata_first_lba ||
      g.userdata_last_lba >= report_.lun0.blocks) {
    m.status = 1;
    return;
  }
  if (!cmdRead10Chunk(0, kUserLun, g.userdata_first_lba, 1, g_init_block)) {
    m.status = 1;
    return;
  }
  m.magic0 = loadLe32(g_init_block);
  m.magic1 = loadLe32(g_init_block + 4);
  if (m.magic0 != 0x474E4853U || m.magic1 != 0x544F4F52U) {
    m.status = 1;
    return;
  }

  m.version = loadLe32(g_init_block + 8);
  const uint32_t count = loadLe32(g_init_block + 12);
  const uint64_t image_bytes = loadLe64(g_init_block + 16);
  if (!((m.version == 1 && count >= 1 && count <= kMaxRootWindows) ||
        (m.version == 2 && count >= 1 && count <= 8))) {
    m.status = 2;
    return;
  }

  uint8_t digest[32] = {};
  sha256Compute(g_init_block, 4064, digest);
  if (!bytesEqual(digest, g_init_block + 4064, 32)) {
    m.status = 3;
    return;
  }

  const uint64_t part_bytes = (g.userdata_last_lba - g.userdata_first_lba + 1ULL) * kBlockBytes;
  if (image_bytes < kBlockBytes || (image_bytes & (kBlockBytes - 1)) != 0 ||
      image_bytes > part_bytes) {
    m.status = 4;
    return;
  }

  const uint64_t ud_base_bytes = g.userdata_first_lba * kBlockBytes;
  uint32_t wcount = 0;
  for (uint32_t idx = 0; idx < count; ++idx) {
    const uint8_t *e = g_init_block + 24 + 128 * idx;
    const uint64_t offset = loadLe64(e + 32);
    const uint64_t size = loadLe64(e + 40);
    const uint32_t bsz = loadLe32(e + 48);
    const uint32_t flags = loadLe32(e + 52);
    const bool is_window = (bsz == kLogicalBlockBytes && flags == 1U);
    const bool is_object = (m.version == 2 && bsz == kBlockBytes && flags == 3U);
    if (!is_window && !is_object) {
      m.status = 7;
      return;
    }
    if ((offset & (kBlockBytes - 1)) != 0 || offset < kBlockBytes || size == 0 ||
        (is_window && (size & (kLogicalBlockBytes - 1)) != 0) ||
        offset >= image_bytes || size > image_bytes - offset ||
        ((size + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1)) > image_bytes - offset) {
      m.status = 4;
      return;
    }
    unsigned nlen = 0;
    while (nlen < 32 && e[nlen] >= 0x20 && e[nlen] <= 0x7E) ++nlen;
    if (nlen == 0 || nlen == 32 || e[nlen] != 0) {
      m.status = 5;
      return;
    }
    if (!is_window) continue;
    if (wcount >= kMaxRootWindows) {
      m.status = 7;
      return;
    }
    const uint64_t padded_size = (size + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
    for (uint32_t prev = 0; prev < wcount; ++prev) {
      if (asciiEqual(reinterpret_cast<const char *>(e), m.windows[prev].name)) {
        m.status = 5;
        return;
      }
      const uint64_t prev_padded =
          (m.windows[prev].size_bytes + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
      if (rangesOverlap(offset, padded_size, m.windows[prev].rel_offset, prev_padded)) {
        m.status = 6;
        return;
      }
    }
    auto &slot = m.windows[wcount];
    copyBytes(reinterpret_cast<uint8_t *>(slot.name), e, nlen);
    slot.name[nlen] = '\0';
    slot.rel_offset = offset;
    slot.abs_offset = ud_base_bytes + offset;
    slot.size_bytes = size;
    copyBytes(slot.sha256, e + 56, 32);
    if (asciiEqual(slot.name, "OS")) m.os_index = static_cast<int>(wcount);
    if (asciiEqual(slot.name, "SystemOS")) m.systemos_index = static_cast<int>(wcount);
    ++wcount;
  }

  if (m.os_index < 0 || m.systemos_index < 0) {
    m.status = 7;
    return;
  }
  m.image_bytes = image_bytes;
  m.window_count = wcount;
  m.status = 0;
  m.valid = true;
}

bool Transport::scanLun0GptSlot0() {
  report_.phase = Phase::Lun0GptScan;
  GptSummary &g = report_.gpt;
  g = {};

  if (!cmdRead10Chunk(0, kUserLun, 1, 1, g_init_block))
    return failInit(Error::Lun0GptReadFailed, 1);

  if (loadLe64(g_init_block) != 0x5452415020494645ULL)
    return failInit(Error::Lun0GptInvalid, 1);

  const uint32_t hdr_size = loadLe32(g_init_block + 12);
  const uint32_t hdr_crc = loadLe32(g_init_block + 16);
  if (hdr_size < 92 || hdr_size > kBlockBytes)
    return failInit(Error::Lun0GptInvalid, 1);

  uint8_t saved_crc[4];
  copyBytes(saved_crc, g_init_block + 16, 4);
  clearBytes(g_init_block + 16, 4);
  const uint32_t calc_hdr_crc = ieeeCrc32(g_init_block, hdr_size);
  copyBytes(g_init_block + 16, saved_crc, 4);
  if (calc_hdr_crc != hdr_crc)
    return failInit(Error::Lun0GptInvalid, 1);

  g.header_valid = true;
  const uint64_t entry_lba = loadLe64(g_init_block + 72);
  const uint32_t total_slots = loadLe32(g_init_block + 80);
  const uint32_t entry_size = loadLe32(g_init_block + 84);
  const uint32_t entries_crc = loadLe32(g_init_block + 88);

  if (entry_size < 128 || entry_size > kBlockBytes ||
      (kBlockBytes % entry_size) != 0 ||
      total_slots == 0 || total_slots > 256 ||
      entry_lba < 2 || entry_lba >= report_.lun0.blocks)
    return failInit(Error::Lun0GptInvalid, entry_lba);

  const uint64_t total_entry_bytes = static_cast<uint64_t>(total_slots) * entry_size;
  const uint64_t entry_blocks = (total_entry_bytes + kBlockBytes - 1) / kBlockBytes;
  if (entry_blocks == 0 || entry_blocks > 32 ||
      entry_blocks > report_.lun0.blocks - entry_lba)
    return failInit(Error::Lun0GptInvalid, entry_lba);

  uint32_t running_crc = 0xFFFFFFFFU;
  uint64_t remaining_bytes = total_entry_bytes;
  uint32_t slot_index = 0;

  for (uint64_t b = 0; b < entry_blocks; ++b) {
    if (!cmdRead10Chunk(0, kUserLun, entry_lba + b, 1, g_init_block))
      return failInit(Error::Lun0GptReadFailed, entry_lba + b);
    const size_t chunk = remaining_bytes < kBlockBytes
                             ? static_cast<size_t>(remaining_bytes)
                             : kBlockBytes;
    running_crc = crc32Step(running_crc, g_init_block, chunk);
    remaining_bytes -= chunk;

    for (size_t off = 0; off + entry_size <= chunk && slot_index < total_slots;
         off += entry_size, ++slot_index) {
      const uint8_t *e = g_init_block + off;
      if (isZeroGuid(e)) continue;
      ++g.active_partitions;
      char name[24] = {};
      decodeUtf16LeAscii(e + 56, 36, name, sizeof(name));
      if (asciiEqual(name, "userdata")) {
        g.found_userdata = true;
        g.userdata_first_lba = loadLe64(e + 32);
        g.userdata_last_lba = loadLe64(e + 40);
      }
    }
  }

  if ((running_crc ^ 0xFFFFFFFFU) != entries_crc)
    return failInit(Error::Lun0GptInvalid, entry_lba);

  g.entries_valid = true;
  parseShngRootSlot0();
  return true;
}

PostCheck Transport::postCheck() {
  PostCheck p = {};
  uint32_t smr4 = 0, s2cr4 = 0;
  const bool ok =
      read32(kSmmuBase + 0x800 + 4U * kDisplaySlot, smr4) &&
      read32(kSmmuBase + 0xC00 + 4U * kDisplaySlot, s2cr4) &&
      read32(contextAddress(2, R35Fsr), p.cb2_fsr) &&
      read32(contextAddress(3, R35Fsr), p.cb3_fsr) &&
      read32(contextAddress(2, R35Tlbstatus), p.cb2_tlbstatus) &&
      read32(contextAddress(3, R35Tlbstatus), p.cb3_tlbstatus) &&
      read32(kHciBase + 0x60, p.utrlrsr) &&
      read32(kHciBase + 0x58, p.utrldbr);
  p.checked = ok;
  p.display_slot4_unchanged = ok && smr4 == kDisplaySmr && s2cr4 == kDisplayS2cr;
  return p;
}

InitReport Transport::initialize(const Platform &platform, const Budget &budget,
                                 const uint8_t (&lun4_reference)[kBlockBytes]) {
  BusyGuard busy(busy_);
  if (!busy.held) {
    InitReport r;
    r.error = Error::Busy;
    return r;
  }
  if (__atomic_exchange_n(&initialized_, 1U, __ATOMIC_ACQ_REL)) {
    InitReport r;
    r.error = Error::AlreadyInitialized;
    return r;
  }
  report_ = {};
  if (!platform.read_ram_slot || !platform.read32 || !platform.read64 ||
      !platform.write32 || !platform.barrier || !platform.ticks ||
      !platform.cache || !platform.allocate_dma) {
    failInit(Error::InvalidPlatform);
    return report_;
  }
  if (!budget.command_timeout_ticks || !budget.command_max_polls ||
      budget.command_max_polls > 1000000 || budget.tur_retries > 4) {
    failInit(Error::InvalidBudget);
    return report_;
  }
  platform_ = platform;
  budget_ = budget;
  __atomic_store_n(&expected_ie_, 0U, __ATOMIC_RELEASE);

  if (!verifyRecord() || !verifyHardware() || !setupOwnerAndQueue()) {
    return report_;
  }

  report_.phase = Phase::CommandNop;
  if (!cmdNopSlot0()) {
    quarantine(static_cast<uint32_t>(Error::NopFailed));
    failInit(Error::NopFailed, kHciBase + 0x58);
    return report_;
  }
  report_.phase = Phase::CommandPowerMode;
  if (!cmdPowerModeSlot0()) {
    quarantine(static_cast<uint32_t>(Error::PowerModeFailed));
    failInit(Error::PowerModeFailed, kHciBase + 0x58);
    return report_;
  }

  report_.phase = Phase::Lun4SelfTest;
  if (!cmdTurSlot0(kKnownLun)) {
    quarantine(static_cast<uint32_t>(Error::Lun4TurFailed));
    failInit(Error::Lun4TurFailed, kHciBase + 0x58);
    return report_;
  }
  if (!cmdReadCapacitySlot0(kKnownLun, report_.lun4) ||
      report_.lun4.blocks <= kKnownLba) {
    quarantine(static_cast<uint32_t>(Error::Lun4CapacityFailed));
    failInit(Error::Lun4CapacityFailed, kHciBase + 0x58);
    return report_;
  }
  if (!cmdRead10Chunk(0, kKnownLun, kKnownLba, 1, g_init_block)) {
    quarantine(static_cast<uint32_t>(Error::Lun4ReadFailed));
    failInit(Error::Lun4ReadFailed, kKnownLba);
    return report_;
  }
  report_.lun4_crc32 = ieeeCrc32(g_init_block, kBlockBytes);
  bool matched = true;
  for (size_t i = 0; i < kBlockBytes; ++i) {
    if (g_init_block[i] != lun4_reference[i]) {
      matched = false;
      break;
    }
  }
  report_.lun4_matched = matched;
  if (!matched) {
    quarantine(static_cast<uint32_t>(Error::Lun4Mismatch));
    failInit(Error::Lun4Mismatch, kKnownLba);
    return report_;
  }

  report_.phase = Phase::Lun0Capacity;
  if (!cmdTurSlot0(kUserLun)) {
    quarantine(static_cast<uint32_t>(Error::Lun0TurFailed));
    failInit(Error::Lun0TurFailed, kHciBase + 0x58);
    return report_;
  }
  if (!cmdReadCapacitySlot0(kUserLun, report_.lun0) || report_.lun0.blocks < 64) {
    quarantine(static_cast<uint32_t>(Error::Lun0CapacityFailed));
    failInit(Error::Lun0CapacityFailed, kHciBase + 0x58);
    return report_;
  }
  if (!scanLun0GptSlot0()) {
    quarantine(static_cast<uint32_t>(report_.error));
    return report_;
  }

  report_.post = postCheck();
  if (!report_.post.checked || !report_.post.display_slot4_unchanged ||
      (report_.post.cb2_fsr & ~0x400U) != 0U ||
      (report_.post.cb3_fsr & ~0x400U) != 0U ||
      report_.post.cb2_tlbstatus != 0U || report_.post.cb3_tlbstatus != 0U) {
    quarantine(static_cast<uint32_t>(Error::PostCheckFailed));
    failInit(Error::PostCheckFailed, kSmmuBase);
    return report_;
  }

  report_.phase = Phase::Online;
  __atomic_store_n(&online_, 1U, __ATOMIC_RELEASE);
  return report_;
}

bool Transport::readBlocksWithSink(uint8_t lun, uint64_t lba, uint32_t block_count,
                                   bool (*sink)(void *ctx, uint64_t byte_off,
                                                const uint8_t *src, size_t bytes),
                                   void *sink_ctx) {
  if (!online() || !sink || block_count == 0) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const LunInfo &info = (lun == kUserLun) ? report_.lun0 :
                        (lun == kKnownLun) ? report_.lun4 : LunInfo{};
  if (!info.ready || lba >= info.blocks || block_count > info.blocks - lba) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }

  const int slot_id = acquireSlot();
  if (slot_id < 0) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const unsigned s = static_cast<unsigned>(slot_id);
  const SlotLayout &sl = slots_[s];
  __atomic_add_fetch(&read_calls_, 1ULL, __ATOMIC_RELAXED);

  bool ok = true;
  uint32_t remaining = block_count;
  uint64_t cur_lba = lba;
  uint64_t byte_off = 0;
  while (remaining > 0) {
    const uint32_t chunk = remaining > kMaxChunkBlocks ? kMaxChunkBlocks : remaining;
    if (!cmdRead10Chunk(s, lun, cur_lba, chunk, nullptr)) {
      __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
      ok = false;
      break;
    }
    const size_t chunk_bytes = static_cast<size_t>(chunk) * kBlockBytes;
    if (!sink(sink_ctx, byte_off, dma_.cpu + sl.data_off, chunk_bytes)) {
      __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
      ok = false;
      break;
    }
    cur_lba += chunk;
    byte_off += chunk_bytes;
    remaining -= chunk;
  }
  releaseSlot(s);
  return ok;
}

bool Transport::readWindow512WithSink(uint64_t abs_offset_bytes, uint64_t window_bytes,
                                      uint64_t block512, uint64_t count512,
                                      bool (*sink)(void *ctx, uint64_t dst_off,
                                                   const uint8_t *src, size_t bytes),
                                      void *sink_ctx, uint64_t *out_bytes) {
  if (out_bytes) *out_bytes = 0;
  if (!online() || !sink || !report_.lun0.ready || count512 == 0 ||
      (abs_offset_bytes & (kBlockBytes - 1)) != 0 ||
      window_bytes == 0 || (window_bytes & (kLogicalBlockBytes - 1)) != 0) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const uint64_t total_blocks512 = window_bytes / kLogicalBlockBytes;
  if (block512 >= total_blocks512 || count512 > total_blocks512 - block512) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const uint64_t lun_bytes = report_.lun0.blocks * kBlockBytes;
  const uint64_t padded_window = (window_bytes + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
  if (abs_offset_bytes >= lun_bytes || padded_window > lun_bytes - abs_offset_bytes) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }

  const uint64_t abs_start = abs_offset_bytes + block512 * kLogicalBlockBytes;
  const uint64_t total_bytes = count512 * kLogicalBlockBytes;
  const uint64_t first_lba = abs_start / kBlockBytes;
  const uint64_t last_lba = (abs_start + total_bytes - 1ULL) / kBlockBytes;
  const uint64_t lba_count = last_lba - first_lba + 1ULL;
  if (lba_count == 0 || lba_count > UINT32_MAX) {
    __atomic_add_fetch(&read_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }

  WindowSliceCtx slice{abs_start & (kBlockBytes - 1), total_bytes, sink, sink_ctx, 0};
  const bool ok = readBlocksWithSink(
      kUserLun, first_lba, static_cast<uint32_t>(lba_count), windowSliceSink, &slice);
  if (out_bytes) *out_bytes = slice.copied;
  return ok && slice.copied == total_bytes;
}

bool Transport::findPartition(const char *name, uint8_t *scratch_block, uint32_t *out_lun,
                              uint64_t *out_first_lba, uint64_t *out_blocks) {
  if (!online() || !name || !name[0] || !scratch_block || !out_lun || !out_first_lba || !out_blocks) {
    return false;
  }
  static constexpr uint8_t kScanLuns[2] = {kUserLun, kKnownLun};
  uint8_t *blk = scratch_block;
  for (uint8_t lun : kScanLuns) {
    const LunInfo &info = (lun == kUserLun) ? report_.lun0 : report_.lun4;
    if (!info.ready || info.blocks < 6) continue;
    if (!readBlocksWithSink(lun, 1, 1, copyBlockSink, blk)) continue;
    if (loadLe64(blk) != 0x5452415020494645ULL) continue;
    const uint64_t entries_lba = loadLe64(blk + 72);
    const uint32_t count = loadLe32(blk + 80);
    const uint32_t esize = loadLe32(blk + 84);
    if (esize < 128 || esize > kBlockBytes || (kBlockBytes % esize) != 0 ||
        count == 0 || count > 512 || entries_lba < 2 || entries_lba >= info.blocks) {
      continue;
    }
    const uint32_t per_block = static_cast<uint32_t>(kBlockBytes / esize);
    const uint32_t entry_blocks = (count + per_block - 1U) / per_block;
    if (entry_blocks > info.blocks - entries_lba) continue;
    for (uint32_t b = 0; b < entry_blocks; ++b) {
      if (!readBlocksWithSink(lun, entries_lba + b, 1, copyBlockSink, blk)) break;
      for (uint32_t idx = 0; idx < per_block; ++idx) {
        const uint32_t slot = b * per_block + idx;
        if (slot >= count) break;
        const uint8_t *e = blk + static_cast<size_t>(idx) * esize;
        if (isZeroGuid(e)) continue;
        const uint64_t first = loadLe64(e + 32);
        const uint64_t last = loadLe64(e + 40);
        if (!first || last < first || last >= info.blocks) continue;
        char pname[40] = {};
        decodeUtf16LeAscii(e + 56, 36, pname, sizeof(pname));
        if (asciiEqual(pname, name)) {
          *out_lun = lun;
          *out_first_lba = first;
          *out_blocks = last - first + 1ULL;
          return true;
        }
      }
    }
  }
  return false;
}

bool Transport::dmeGet(uint32_t attribute, uint32_t selector, uint32_t *out_value) {
  if (!online() || !out_value) return false;
  *out_value = 0xFFFFFFFFU;
  LockGuard guard(platform_);
  if (!online()) return false;

  // Wait for HCS.UCRDY (bit 3).
  bool ready = false;
  for (unsigned i = 0; i < 10000; ++i) {
    uint32_t hcs = 0;
    if (!read32(kHciBase + 0x30, hcs)) return false;
    if (hcs & (1U << 3)) {
      ready = true;
      break;
    }
  }
  if (!ready) return false;

  if (!writeHci32(0x20, kIsUccsBit) ||
      !writeHci32(0x94, (attribute << 16) | (selector & 0xFFFFU)) ||
      !writeHci32(0x98, 0U) ||
      !writeHci32(0x9C, 0U) ||
      !writeHci32(0x90, 0x01U)) {
    return false;
  }

  for (unsigned i = 0; i < 100000; ++i) {
    uint32_t is = 0;
    if (!read32(kHciBase + 0x20, is)) return false;
    if (is & kIsUccsBit) {
      uint32_t arg2 = 0, arg3 = 0;
      const bool rd_ok = read32(kHciBase + 0x98, arg2) && read32(kHciBase + 0x9C, arg3);
      (void)writeHci32(0x20, kIsUccsBit);
      if (!rd_ok) return false;
      const uint32_t code = arg2 & 0xFFU;
      if (code == 0U) {
        *out_value = arg3;
        return true;
      }
      *out_value = 0xFFFF0000U | code;
      return false;
    }
  }
  return false;
}

bool Transport::computeDataStoreBounds(uint64_t *out_min_lba, uint64_t *out_max_excl,
                                       uint64_t tail_reserve_blocks) const {
  if (out_min_lba) *out_min_lba = 0;
  if (out_max_excl) *out_max_excl = 0;
  if (!online() || !report_.lun0.ready) return false;
  const GptSummary &g = report_.gpt;
  const ShngRootManifest &m = g.manifest;
  if (!g.header_valid || !g.entries_valid || !g.found_userdata || !m.valid) return false;
  if (g.userdata_first_lba < 64ULL || g.userdata_last_lba < g.userdata_first_lba ||
      g.userdata_last_lba >= report_.lun0.blocks) {
    return false;
  }

  uint64_t protected_bytes = m.image_bytes;
  for (uint32_t i = 0; i < m.window_count && i < kMaxRootWindows; ++i) {
    const uint64_t padded =
        (m.windows[i].size_bytes + kBlockBytes - 1ULL) & ~uint64_t(kBlockBytes - 1ULL);
    if (m.windows[i].rel_offset <= UINT64_MAX - padded) {
      const uint64_t win_end = m.windows[i].rel_offset + padded;
      if (win_end > protected_bytes) protected_bytes = win_end;
    }
  }
  const uint64_t protected_blocks = (protected_bytes + kBlockBytes - 1ULL) / kBlockBytes;
  if (protected_blocks == 0 ||
      protected_blocks > UINT64_MAX - g.userdata_first_lba ||
      kDataStoreGuardBlocks > UINT64_MAX - (g.userdata_first_lba + protected_blocks)) {
    return false;
  }
  const uint64_t min_lba = g.userdata_first_lba + protected_blocks + kDataStoreGuardBlocks;
  const uint64_t ud_end_excl = g.userdata_last_lba + 1ULL;
  if (ud_end_excl <= tail_reserve_blocks) return false;
  const uint64_t max_excl = ud_end_excl - tail_reserve_blocks;
  if (min_lba >= max_excl || max_excl > 0x100000000ULL) return false;
  if (out_min_lba) *out_min_lba = min_lba;
  if (out_max_excl) *out_max_excl = max_excl;
  return true;
}

bool Transport::armWriteWindow(uint64_t first_lba, uint64_t block_count,
                               uint64_t tail_reserve_blocks) {
  if (!online() || block_count == 0) return false;
  LockGuard guard(platform_);
  if (!online() || write_window_.armed) return false;
  uint64_t min_lba = 0, max_excl = 0;
  if (!computeDataStoreBounds(&min_lba, &max_excl, tail_reserve_blocks)) return false;
  if (first_lba < min_lba || first_lba >= max_excl || block_count > max_excl - first_lba ||
      first_lba + block_count > 0x100000000ULL) {
    return false;
  }
  write_window_ = {true, first_lba, block_count, min_lba, max_excl};
  return true;
}

bool Transport::writeBlocks(uint8_t lun, uint64_t lba, uint32_t block_count,
                            const uint8_t *src, bool fua) {
  if (!online() || !src || block_count == 0 || lun != kUserLun || !write_window_.armed) {
    __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const uint64_t win_end = write_window_.first_lba + write_window_.block_count;
  if (lba < write_window_.first_lba || lba >= win_end || block_count > win_end - lba) {
    __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }

  const int slot_id = acquireSlot();
  if (slot_id < 0) {
    __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const unsigned s = static_cast<unsigned>(slot_id);
  __atomic_add_fetch(&write_calls_, 1ULL, __ATOMIC_RELAXED);

  bool ok = true;
  uint32_t remaining = block_count;
  uint64_t cur_lba = lba;
  const uint8_t *cur_src = src;
  while (remaining > 0) {
    const uint32_t chunk = remaining > kMaxChunkBlocks ? kMaxChunkBlocks : remaining;
    if (!cmdWrite10Chunk(s, lun, cur_lba, chunk, cur_src, fua)) {
      __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
      ok = false;
      break;
    }
    cur_lba += chunk;
    cur_src += static_cast<size_t>(chunk) * kBlockBytes;
    remaining -= chunk;
  }
  releaseSlot(s);
  return ok;
}

bool Transport::syncCache(uint8_t lun) {
  if (!online() || lun != kUserLun || !write_window_.armed) {
    __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const int slot_id = acquireSlot();
  if (slot_id < 0) {
    __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
    return false;
  }
  const unsigned s = static_cast<unsigned>(slot_id);
  const bool ok = cmdSyncCache10(s, lun);
  if (!ok) {
    __atomic_add_fetch(&write_errors_, 1ULL, __ATOMIC_RELAXED);
  }
  releaseSlot(s);
  return ok;
}

Stats Transport::stats() const {
  Stats s;
  s.read_calls = __atomic_load_n(&read_calls_, __ATOMIC_RELAXED);
  s.read_commands = __atomic_load_n(&read_commands_, __ATOMIC_RELAXED);
  s.blocks_read = __atomic_load_n(&blocks_read_, __ATOMIC_RELAXED);
  s.read_errors = __atomic_load_n(&read_errors_, __ATOMIC_RELAXED);
  s.write_calls = __atomic_load_n(&write_calls_, __ATOMIC_RELAXED);
  s.write_commands = __atomic_load_n(&write_commands_, __ATOMIC_RELAXED);
  s.blocks_written = __atomic_load_n(&blocks_written_, __ATOMIC_RELAXED);
  s.write_errors = __atomic_load_n(&write_errors_, __ATOMIC_RELAXED);
  s.sync_commands = __atomic_load_n(&sync_commands_, __ATOMIC_RELAXED);
  s.max_chunk_blocks = __atomic_load_n(&max_chunk_blocks_, __ATOMIC_RELAXED);
  s.slot_count = slot_count_;
  s.slots_peak = slots_peak_;
  s.slot_waits = slot_waits_;
  s.irq_mode = __atomic_load_n(&expected_ie_, __ATOMIC_ACQUIRE) != 0U;
  s.write_armed = write_window_.armed;
  s.quarantined = __atomic_load_n(&quarantined_, __ATOMIC_ACQUIRE) != 0;
  return s;
}

}  // namespace j716f_r41
