# TB-J716F（SM8250）9008 修复 A/B 槽位 `retry=0 / unbootable` 撞 ABL 恢复指南

## 1. 问题现象

联想小新 Pad Pro 2021（`TB-J716F`）连续重启失败或强制重启后，可能卡在 **ABL Fastboot**（`is-userspace: no`），无法正常启动 iPadOS，也无法进入 `fastbootd`：

```text
fastboot -s HA1Q9SKY getvar all
...
(bootloader) current-slot:b
(bootloader) slot-retry-count:b:0
(bootloader) slot-unbootable:b:yes
(bootloader) slot-successful:b:no
(bootloader) slot-retry-count:a:7
(bootloader) slot-unbootable:a:no
```

并且联想原厂 ABL 禁用了以下 Fastboot 命令：
- `fastboot set_active a/b` → `FAILED (remote: 'unknown command')`
- `fastboot flash boot_b ...` → `FAILED (remote: 'unknown command')`
- `fastboot oem edl` → `FAILED (remote: 'unknown command')`
- 当活动槽位 `slot-unbootable:yes` 时，`fastboot reboot fastboot` 也会被 ABL 拒绝：
  `Failed to boot into userspace fastboot; one or more components might be unbootable.`

## 2. 根因原理（高通 SM8250 UFS LUN 4 GPT A/B 属性位）

高通 SM8250 `bootctrl` 将 A/B 槽位状态存放在 **UFS LUN 4（`sde`）GPT 分区表** 中 `boot_a` / `boot_b` 条目的 64 位 `Attributes` 字段的高 16 位（`bit 48..55`）：

| Bit 位置 | 名称 | 说明 |
|---|---|---|
| `bits [49:48]` | `priority` | 2-bit 优先级（`3` 为最高） |
| `bit 50` | `active` | `1` = 当前活动槽位，`0` = 非活动 |
| `bits [53:51]` | `retry_count` | 3-bit 剩余启动重试次数（最大 `7` = `0b111`） |
| `bit 54` | `successful` | `1` = 已标记启动成功（**设为 `1` 后 ABL 不再递减 `retry_count`**） |
| `bit 55` | `unbootable` | `1` = 不可启动，`0` = 可启动 |

实机 `TB-J716F` LUN 4 GPT 实测对照：
- 正常备用槽位（`boot_a`，`prio=3, active=0, retry=7, succ=0, unboot=0`）：
  `attr = 0x003b000000000000`（`hi = 0x003b`）
- 撞 ABL 耗尽槽位（`boot_b`，`prio=3, active=1, retry=0, succ=0, unboot=1`）：
  `attr = 0x0087000000000000`（`hi = 0x0087`）
- **推荐修复目标值（`prio=3, active=1, retry=7, succ=1, unboot=0`）**：
  `attr = 0x007f000000000000`（`hi = 0x007f`）
  （非活动槽位对应为 `0x007b000000000000`，即 `prio=3, active=0, retry=7, succ=1, unboot=0`）

> **关键提示**：同时必须更新 **Primary GPT（LUN 4 扇区 `0..5`）** 与 **Backup GPT（LUN 4 末尾 5 个扇区，`BackupLBA - 4 .. BackupLBA`）**，并重新计算 Partition Entries CRC32 与两个 GPT Header 的 CRC32。

## 3. 必备工具与关键参数

- **QPST 工具**：
  - `C:\Program Files (x86)\Qualcomm\QPST\bin\QSaharaServer.exe`
  - `C:\Program Files (x86)\Qualcomm\QPST\bin\fh_loader.exe`
- **Firehose 引导文件**（来自原厂 ZUI 15.0.485 固件包）：
  - `D:\TB_J716F_UNIXNU\TB_J716F_ZUI_15.0.485\image\prog_firehose_ddr.elf`
- **UFS LUN 4 分区几何（4096 B 扇区，`rawprogram4_unsparse.xml` 实测）**：
  - `boot_a`：`physical_partition_number="4"`, `start_sector="130566"`, `num_partition_sectors="24576"`（96 MiB）
  - `boot_b`：`physical_partition_number="4"`, `start_sector="301434"`, `num_partition_sectors="24576"`（96 MiB）
  - `PrimaryGPT`：LUN 4 `start_sector="0"`, `num_partition_sectors="6"`（24 KiB）
  - `BackupGPT`：LUN 4 `start_sector="BackupLBA - 4"`（实机为 `524283`）, `num_partition_sectors="5"`（20 KiB）

## 4. 完整安全恢复步骤（9008 / EDL 模式）

### 步骤 1：让平板进入 Qualcomm 9008（EDL）模式
在 Windows 设备管理器确认出现 `Qualcomm HS-USB QDLoader 9008 (COMx)`（例如 `COM6`）。

### 步骤 2：加载 Firehose Programmer
```powershell
& "C:\Program Files (x86)\Qualcomm\QPST\bin\QSaharaServer.exe" `
  -p \\.\COM6 `
  -s 13:D:\TB_J716F_UNIXNU\TB_J716F_ZUI_15.0.485\image\prog_firehose_ddr.elf
```

### 步骤 3：读出并备份当前 LUN 4 主/备 GPT
使用 `fh_loader.exe` 分别读取：
- Primary GPT：LUN 4 `start_sector="0"`, `num_partition_sectors="6"`（`SECTOR_SIZE_IN_BYTES="4096"`）
- Backup GPT：从 Primary Header（偏移 `4096 + 32`）读出 `BackupLBA`，再读取 LUN 4 `start_sector="BackupLBA - 4"`, `num_partition_sectors="5"`

**写回前必须先本地备份原始主/备 GPT**，并校验：
1. Primary/Backup Header 均为 `EFI PART` 且 Header CRC32 合法；
2. Primary/Backup Entries 数组完全一致且 Entries CRC32 合法；
3. 核对 `boot_a` / `boot_b` 的实机 `attr` 确实符合预期 `retry` / `unbootable` 位。

### 步骤 4：修改 `boot_a` / `boot_b` 属性位并重算 CRC32
- 将目标活动槽位（例如 `boot_a` 或 `boot_b`）的高字节 `bits [55:48]` 写为 **`0x7F`**（`prio=3, active=1, retry=7, succ=1, unboot=0`）；
- 将另一备用槽位的高字节 `bits [55:48]` 写为 **`0x7B`**（`prio=3, active=0, retry=7, succ=1, unboot=0`）；
- 对修改后的 Partition Entries 计算新的 `CRC32`（写入 Primary Header `+88` 与 Backup Header `+88`）；
- 分别将 Primary Header `+16` 与 Backup Header `+16` 清零后重算 Header `CRC32` 并回填。

### 步骤 5：写回主/备 GPT 并复位重启
生成包含 PrimaryGPT（`start_sector="0"`, `6` 扇区）与 BackupGPT（`start_sector="BackupLBA - 4"`, `5` 扇区，`readbackverify="true"`）的 XML，执行：

```powershell
& "C:\Program Files (x86)\Qualcomm\QPST\bin\fh_loader.exe" `
  --port=\\.\COM6 --memoryname=ufs `
  --sendxml=write_lun4_gpt_retry7.xml `
  --search_path=. --noprompt --zlpawarehost=1 --reset
```

### 步骤 6：如复位后因 `misc` BCB 残留进入 `fastbootd`
说明目标槽位已恢复可引导！此时直接利用 `fastbootd` 同步刷写双槽并清除 BCB 重启：

```powershell
fastboot -s HA1Q9SKY flash boot_a boot.img
fastboot -s HA1Q9SKY flash boot_b boot.img
fastboot -s HA1Q9SKY set_active a
fastboot -s HA1Q9SKY reboot
```

## 5. 日常防复发建议
1. **双槽同步**：每次验证新镜像或确认稳定版后，通过 `fastbootd` 同时刷入 `boot_a` 与 `boot_b`，并保持 `set_active a`。
2. **标记 `successful=1`**：只要 GPT 中 `boot_a`/`boot_b` 的 `bit 54 (successful)` 置 `1`，ABL 每次引导都不会扣减 `retry_count`，彻底避免连重启 7 次后撞 ABL。
3. **9008 直接刷写 `boot_a` / `boot_b` 安全守则**：写入前先用 `fh_loader` 读回目标 `start_sector` 的第 1 个 4 KiB 扇区，确认前 8 字节为 `ANDROID!` 后再执行 `<program>`，且 `num_partition_sectors` 严禁超过 `24576`（96 MiB）。
