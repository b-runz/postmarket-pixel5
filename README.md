# Pixel 5 (redfin) pmOS distribution layout

This repository is the recovery and rebuild setup (the original `pm_os_redfin` tree was lost on 2026-12-21; see `plan/finish-plan.md`) and a clean-checkout reproduction setup for the Pixel 5
(postmarketOS / Alpine, codenamed `redfin`, SoC SM7250). It follows the normal
pmbootstrap flow: one committed config, standard APKBUILD packages (the kernel
builds from source inside the pmbootstrap chroot), and one kernel submodule.
The only non-standard step is the AVB signing of the boot set (this device's
ABL only boots images signed with the owner's chain) — it is scripted and
documented below.

## Contents

- `plan/finish-plan.md` — the finish-line plan (configs + kernel patches only;
  H5/device verification out of scope).
- `configs/pmbootstrap.cfg` — committed pmbootstrap config (relative `aports`
  path: works from the root of any checkout; see below).
- `configs/channels.cfg` — channels file used via `PMB_CHANNELS_CFG` (this
  tree's `apkbuilds/` has no git remote of its own).
- `apkbuilds/` — the three device APKBUILD packages
  (`device/testing/{linux,device,firmware}-google-redfin`) plus the pmaports
  infrastructure files pmbootstrap needs from the aports root
  (`pmaports.cfg`, `kconfigcheck.toml`, `kconfig-generic.toml`).
- `kernel/linux/` — git submodule → `redfin-linux` @ `6ae7be967` (the pinned
  kernel the `linux-google-redfin` APKBUILD builds from).
- `scripts/avb-sign.sh` — applies the pixel5-kernel AVB chain (hash footers +
  SHA256_RSA2048 vbmeta, fixed salt) to a pmOS header-v3 boot set. The key is
  referenced via `$AVB_KEY` and never copied.
- `scripts/build-and-flash.sh` — the documented clean-clone flow (see below).
- `docs/evidence/` — H3/H4 reference runs and the H5/H6 reproduction records.

## Original repos (keep untouched)

This repo references, but does not own, the following source-of-truth repos:

- `/home/brj/source/pixel-pmos/pm_os_redfin` — APKBUILD package sources
- `/home/brj/source/pixel-pmos/redfin-linux` — kernel source (submodule).
  This path was missing after the tree loss; on 2026-12-21 it was restored as
  a bare repo cloned from the surviving submodule git dir
  (`<this repo>/.git/modules/kernel/linux`), so the `.gitmodules` URL is
  reachable again and the pinned commit `6ae7be967` is fetchable. If it is
  ever lost again, recreate it from any checkout with the submodule
  initialized:
  `git clone --bare <checkout>/kernel/linux /home/brj/source/pixel-pmos/redfin-linux`
- `/home/brj/source/pixel-pmos/redfin-vpu` — Venus VPU static-analysis report

Do not edit these repos from within this distribution repo.

## Clean-clone reproduction

Goal: from a clean clone of this repo, reach USB networking + SSH + HEVC
decode on the Pixel 5 using the normal pmbootstrap flow plus the documented
AVB step. Recorded result: `docs/evidence/H6/` (matches the H5/H3/H4 content
values).

### Prerequisites (host)

- `pmbootstrap` ≥ 3.13, `fastboot`, `sshpass`, passwordless `sudo` (only for
  the stale-loop/mount cleanup stage), ~10 GiB free in the work dir.
- The bare kernel mirror repo at the `.gitmodules` URL
  (`/home/brj/source/pixel-pmos/redfin-linux`, see above) so
  `git submodule update --init` works.
- `AVB_KEY` environment variable pointing at the AVB RSA private key
  (`/home/brj/source/pixel5-kernel/keys/avb.pem` on the reference host). The
  key is read in place by `avbtool`; it is never copied, printed or committed.
- The phone: either already in fastboot, or running pmOS with SSH reachable at
  `172.16.42.1` (the script reboots it into fastboot itself — see step 4). If
  neither, put it into fastboot manually (hold Power + Volume Down).

### Steps

```sh
git clone <this repo> /home/brj/pmos-work/clean-clone
cd /home/brj/pmos-work/clean-clone
git submodule update --init          # kernel @ 6ae7be967 from the local mirror repo
AVB_KEY=/home/brj/source/pixel5-kernel/keys/avb.pem \
    scripts/build-and-flash.sh       # full log: /home/brj/pmos-work/h6-build-and-flash.log
```

`scripts/build-and-flash.sh` runs, in order (run it from the repo root):

1. **Stale-state cleanup** — detaches dangling loop devices and removes the
   stale `chroot_native/dev/install*` bind mounts (these broke `pmbootstrap
   install` with ENXIO during H5 — see
   `docs/evidence/H5/boot-failure-rootcause.md`), removes the old rootfs
   chroot, and deletes envkernel-era kernel packages (`7.3.0_p2026...`) that
   would otherwise outrank the from-source package.
2. **Kernel mirror** — bare-clones the `kernel/linux` submodule into
   `$WORK/cache_git/redfin-linux.git` (pmbootstrap bind-mounts that dir into
   every chroot as `/mnt/pmbootstrap/git`). Verifies submodule HEAD ==
   APKBUILD `_commit`.
3. **`pmbootstrap init`** — non-interactive (`yes ""`): every prompt takes the
   config default; "zap chroots" = y gives the fresh state. Requires
   `PMB_CHANNELS_CFG=configs/channels.cfg` (exported by the script; also
   needed for any manual pmbootstrap command on this tree — `apkbuilds/` has
   no git remote, so pmbootstrap cannot derive channels.cfg itself).
4. **`pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin`**
   — the kernel APKBUILD builds from source in the chroot: `prepare()` clones
   the mirror and checks out the pinned commit (git-verified), the committed
   `config-google-redfin.aarch64` becomes `.config`, `make Image modules`,
   then packages modules/DTB/`vmlinuz` (text_offset `0x80000` + lz4 frame,
   the redfin ABL requirements). No `--envkernel`, no `/mnt/linux`.
5. **`pmbootstrap install --password flow-test-dummy`** — one install run
   produces the boot set + the 4Kn-sector userdata GPT image
   (`deviceinfo_rootfs_image_sector_size="4096"`; root cause:
   `docs/evidence/H5/boot-failure-rootcause.md`).
6. **AVB signing** — `scripts/avb-sign.sh` over the install's boot set
   (fixed salt → deterministic), signed copies staged back into the chroot's
   `boot/` dir.
7. **Enter fastboot** — if the phone is running pmOS: `reboot(2)`
   `RESTART2 "bootloader"` over SSH (the qcom-pon reboot-mode mechanism, the
   same one pixel5-kernel's `reboot2` uses — no partition is touched).
8. **Flash slot b** — `pmbootstrap flasher flash_kernel --no-install` (boot +
   vendor_boot, the staged signed images; `--no-install` stops the flasher
   regenerating unsigned ones), `flasher flash_dtbo`, raw `fastboot flash
   vbmeta_b` (pmbootstrap's `flash_vbmeta` would generate a
   verification-disabled vbmeta — not our chain), `flasher flash_rootfs`
   (userdata), `set_active b`, `reboot`. Partitions touched: **boot_b,
   vendor_boot_b, dtbo_b, vbmeta_b, userdata ONLY** — never bootloader, radio,
   super, or metadata.
9. **Boot wait** — polls `172.16.42.1` + SSH, prints kernel/slot/id.

Then run the Phase 2 device checks (HEVC decode verification — commands and
reference values in `docs/HEVC-RESULTS.md` and `docs/evidence/H6/`).

### Notes / known quirks

- **`PMB_CHANNELS_CFG` is required** for every pmbootstrap command on this
  tree (no git remote in `apkbuilds/`). The committed `configs/channels.cfg`
  sets `branch_pmaports=master` for `edge` on purpose so `pmbootstrap init`'s
  branch-switch logic is a no-op here (it would otherwise try to fetch a
  nonexistent `main` branch of this repo).
- **kconfigcheck.toml** (verbatim upstream pmaports file) is required by
  `pmbootstrap flasher flash_kernel` / `kconfig check`. **kconfig-generic.toml**
  is only read for APKBUILDs with `options="pmb:generic-kernel"` (none here;
  upstream pmaports does not ship the file either) — it is an empty, commented
  placeholder.
- **pmOS does not confirm A/B slot boots on this device.** After a reboot of a
  slot that was never "confirmed", ABL marks the slot unbootable and drops to
  fastboot instead of booting. The flash flow is unaffected (it flashes and
  boots in one pass); if the phone ever ends up back in fastboot after a
  reboot, recovery = reflash the last signed boot set + `set_active b` +
  `reboot` (proven 2026-12-21, `docs/evidence/H6/`).
- The device user password for the test image is the dummy
  `flow-test-dummy` (`PMOS_PASSWORD` env override); SSH auth is
  password-only, no keys are baked in.
