# Upstream AuroraCsm

Vendored unmodified from `mu-j514sap` (`upstream/unified-windows` branch):

- **Source directory:** `Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/`
- **Commit:** `449acaddf7f5741ae86060d55ff71dd26f4c974b`
- **Copyright:** `Copyright (c) 2026 Aurora Silicon`
- **License:** `BSD-2-Clause-Patent`

Excluded from this vendor directory:
- `AuroraCsmUefiHost.c` / `AuroraCsmBridgeDeps.c` / `AuroraCsm.inf` (replaced by `brick`'s EL1 `Hypervisor.framework` guest host in `src/guest/`).
- `tests/AuroraCsmHostMain.c` (replaced by `brick`'s native host VMM in `src/host/`).
- `roms/*.asm` (pre-assembled ROM headers `AuroraCsmBiosRom.h` / `AuroraCsmVgaRom.h` are included).
