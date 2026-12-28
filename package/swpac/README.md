# J716F Software PAC (SW-PAC) kernel layer

The files in this directory are ported from `UniXNU-pipa-macos27` (`package/`), which provides
the 3-tier Software PAC + ARMv8.3+/v8.4+ compatibility stack for the same SM8250-AC
(ARMv8.2-A, no `FEAT_PAuth`) SoC used by the Lenovo TB-J716F.

Upstream source: `https://github.com/Denis0x00/UniXNU-pipa-macos27` (pipa, Xiaomi Pad 6).

| File | Role |
| --- | --- |
| `SwPacBoard.h`, `PipaSwPac.cpp`, `PipaSwPac.h` | Tier 3 EL0+EL1 synchronous-trap emulator (`sw-pac=canonical|qarma|off`) |
| `SwPacPatcherBoard.h`, `PipaSwPacPatcher.cpp`, `PipaSwPacPatcher.h` | Tier 2 trap-once in-place code rewriter (`sw-pac-rewrite=1`) |
| `J716fSwPacSupport.cpp` | J716F platform state symbols required by the shared ArmCpu/GopFramebuffer drivers and the probe entry |

The `pipa_swpac_*` symbol and boot-argument names are kept identical to the upstream code so the
XNU patches in `patches/xnu-12377/` apply and the two implementations can be diffed directly.
All upstream SPDX BSD-2-Clause-Patent headers are preserved.

Tier 1 (offline Mach-O / rootfs / dyld shared cache rewriting) is host-side and lives in
`scripts/rewrite-arm64e-pac.py` + `scripts/prepare-arm64e-rootfs.py` (to be added with the
rootfs stage; the kernel Tier 2/3 layer does not depend on them at build time).
