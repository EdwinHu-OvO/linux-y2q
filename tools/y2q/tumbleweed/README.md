# y2q openSUSE Tumbleweed `stable dev` Workflow

All ongoing y2q hardware and distro development targets the existing openSUSE
Tumbleweed rootfs on `userdata` (`UUID=ddfc5813-f8d7-4d07-8828-59dc4448fdd1`).

## Canonical Boot Track (`stable dev`)

- Kernel config: `arch/arm64/configs/y2q_defconfig` (`CONFIG_LOCALVERSION="-y2q-dev"`, release `7.3.0-y2q-dev+`)
- Canonical ESP slot: `/boot/efi/STABLE-DEV/`
  - `/STABLE-DEV/Image.efi`
  - `/STABLE-DEV/initrd-7.3.0-y2q-dev+` (native `dracut` built on-device with `/etc/dracut.conf.d/90-y2q.conf`)
  - `/STABLE-DEV/sm8250-samsung-y2q.dtb` (reference copy matching `/EFI/DTB/sm8250-samsung-y2q.dtb`)
- Canonical BLS entry: `/boot/efi/loader/entries/y2q-stable-dev.conf` (template: `y2q-stable-dev.conf`), set as `default` in `/boot/efi/loader/loader.conf`.
- Standard UEFI FDT handoff: Mu-Silicium loads `/EFI/DTB/sm8250-samsung-y2q.dtb` and passes it via `gFdtTableGuid`; `y2q-stable-dev.conf` must NOT carry a `dtb=` override.

## Bringing Up & Promoting Future Batches

To keep the 599 MiB `cache` ESP from fragmenting or filling up, do NOT create a
new permanent per-feature directory (`/TW-<feature>/`) for every hardware batch:

1. **Stage in a single reusable test slot (`/DEV-TEST/`)**:
   - Build in `out/linux-y2q-dev-test/` with an isolated localversion override (e.g., `LOCALVERSION=-y2q-test`) if the batch is risky, and deploy to `/boot/efi/DEV-TEST/` + `/boot/efi/loader/entries/y2q-dev-test.conf` (optionally with an explicit `dtb=/DEV-TEST/...` during initial bring-up).
   - Keep `y2q-stable-dev.conf` and `/EFI/DTB/sm8250-samsung-y2q.dtb` untouched as the immediate rollback while iterating.
2. **Promote into `stable dev` once verified**:
   - Merge the verified changes into `arch/arm64/configs/y2q_defconfig` (keeping `CONFIG_LOCALVERSION="-y2q-dev"`) and `arch/arm64/boot/dts/qcom/sm8250-samsung-y2q.dts`.
   - Build `Image`, `qcom/sm8250-samsung-y2q.dtb`, and `modules` (`O=../out/linux-y2q-stable-dev ARCH=arm64 LLVM=1`).
   - Install `/usr/lib/modules/7.3.0-y2q-dev+` (`root:root`, `restorecon`, `depmod -a`), regenerate `/STABLE-DEV/initrd-7.3.0-y2q-dev+` via `dracut --force`, and atomically update `/STABLE-DEV/Image.efi`, `/STABLE-DEV/sm8250-samsung-y2q.dtb`, and `/EFI/DTB/sm8250-samsung-y2q.dtb` (keeping a previous DTB backup until verified).
   - Boot `y2q-stable-dev.conf`, verify the new batch AND confirm zero regressions on existing `stable dev` features, then clean up `/boot/efi/DEV-TEST/`, `y2q-dev-test.conf`, and temporary test modules.
3. **Sync repository & docs**:
   - Commit and push `linux/` to private `origin/master`.
   - Update `Mu-Silicium/Platforms/Samsung/y2qPkg/DeviceTree/check.py` (if DT topology changed) and run `sync.py --update` + `check.py`.
   - Update `STATUS.md` and `docs/`.
