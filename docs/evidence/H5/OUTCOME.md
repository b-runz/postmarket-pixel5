# H5 Phase 1 — outcome report (2026-12-21 ~05:15 CET)

> **RESOLVED (2026-12-21 ~05:53 CET).** The AVB blocker below was cleared by
> signing the pmOS boot set with the pixel5-kernel AVB chain (`scripts/avb-sign.sh`,
> see `avb-signing-and-slot-decision.md`); the kernel then booted (AVB accepted —
> `androidboot.vbmeta.digest` matches our vbmeta). Boot then failed for a *different*
> reason: pmbootstrap built the userdata GPT image with 512-byte sectors while the
> Pixel 5 UFS is 4Kn (4096-byte), so the initramfs could not find the rootfs
> subpartitions. Full root-cause analysis, the standard pmbootstrap fix
> (`deviceinfo_rootfs_image_sector_size="4096"`), and SSH verification are in
> `boot-failure-rootcause.md` + `ssh-verify.log`. **`ssh mainline@172.16.42.1`
> now works** (normal tmpfs `/run`). The historical report is unchanged below.

## Result: flashing DONE and verified; boot FAILED at ABL/AVB — hard blocker, owner decision needed

Exit goal (`ssh mainline@172.16.42.1`) NOT reached. Root cause identified with evidence
below. Nothing risky was done; device left in fastboot with the verified standard image set
flashed to slot a.

## What was done (exact commands)

### Verification (all PASS — see phase1-verification.md)
- Confirmed boot set (boot.img 02:24:13, vendor_boot.img 02:24:12, dtbo.img = firmware pkg
  payload, sha256 match) and google-redfin.img (02:24:19) came from ONE install run
  (log.txt: 02:23:15→02:24:19, final attempt `pmbootstrap -c configs/pmbootstrap.cfg install
  --password flow-test-dummy`, recovered from opencode session db).
- Decisive: vendor_boot cmdline `pmos_boot_uuid=a06fa8c3-d629-490e-95ff-1114372ade12` /
  `pmos_root_uuid=39953d06-75a3-45f9-81af-a968c79b6d44` == raw ext fs UUIDs of p1/p2 in
  google-redfin.img. Kernel in boot.img == vmlinuz (byte-identical kernel region),
  `Linux version 7.3.0-next-20261021-00075-g6ae7be967f09`, submodule @ 6ae7be967f09.

### Flashing (slot a, owner-approved)
- `fastboot --set-active=a` (was b) — OK.
- `pmbootstrap -c configs/pmbootstrap.cfg flasher flash_kernel` — FAILED twice:
  1. without `PMB_CHANNELS_CFG`: aports git-repo remote check fails (apkbuilds tree has no
     remote). Fixed by using the same env as the original install:
     `PMB_CHANNELS_CFG=configs/channels.cfg`.
  2. with it: pmbootstrap ran (and mkinitfs trigger regenerated boot.img/vendor_boot.img at
     04:58 — same sizes, same cmdline UUIDs, kernel region byte-identical to vmlinuz), then
     died: `ERROR: Couldn't find kconfigcheck.toml in the pmaports directory`. No such file
     anywhere on the host (not in pmbootstrap package, not in any pmaports checkout).
     The partial apkbuilds tree lacks this pmaports infrastructure file → flash_kernel is
     unusable via pmbootstrap until Phase 4 adds it.
- Fallback (plan-sanctioned, "same images with fastboot flash boot|vendor_boot|dtbo|userdata"):
  - `fastboot flash boot boot.img` → boot_a OKAY
  - `fastboot flash vendor_boot vendor_boot.img` → vendor_boot_a OKAY
  - `fastboot flash dtbo dtbo.img` → dtbo_a OKAY
  - `pmbootstrap ... flasher flash_rootfs` started `fastboot flash userdata` inside the native
    chroot but the host session was interrupted (server restart); re-ran with plain fastboot:
    `fastboot flash userdata google-redfin.img` → 3 sparse chunks, all OKAY, 70.2 s.
  - Only these partitions were touched. bootloader/radio/super/metadata/vbmeta untouched.

### Boot attempt 1 (standard images, slot a)
- `fastboot reboot` → device came back in fastboot ~30 s later. No USB gadget, no ping to
  172.16.42.1, kernel never started (nothing in host dmesg beyond fastboot enumeration).
- getvar after: current-slot:a, slot-retry-count:a decreased 0→1, slot-unbootable:a reset to
  no → ABL attempted slot a and failed immediately.

### Boot attempt 2 (plan debug path: pmos.debug-shell)
- `fastboot --cmdline "pmos.debug-shell" boot boot.img` → ABL: `boot.img missing cmdline or
  OS version` / `Error calling AvbLoadAndVerifyBootImages Load Error`. One-shot boot with
  cmdline override is rejected by this ABL.
- Rebuilt boot.img with `pmos.debug-shell` appended via the standard toolchain (temporarily
  appended the flag to usr/lib/kernel-cmdline.d/50-device-google-redfin.conf in the rootfs
  chroot, ran `mkinitfs` in the chroot — same trigger path that regenerated the images at
  04:58; no hand-edits, rootfs image untouched). Rebuilt cmdline verified to contain
  `pmos.debug-shell` plus both UUIDs.
- `fastboot flash boot` (boot_a) + `fastboot reboot` → same immediate fastboot return.
  retry-count:a now 3. Debug shell (telnet :23) never came up — kernel never started.

### Root cause (evidence-based)
- Phone's vbmeta (dumped earlier from the device, /home/brj/source/pixel-dump/pixel-dump/vbmeta_b.img):
  header Flags: 0, and hash descriptors for boot/dtbo/vendor_boot with Flags: 0
  → AVB hash verification ENABLED, no verification-disabled flag.
- Expected boot digest per vbmeta: 9c35adaaac4ea188a1437d1bedb7d921a104c54e8b7e66db9c79e79308bcf04c
  Actual boot.img sha256: 230de3e17acfe9f0acc0d450055d9389fdd53cea7da9c6d864cd6a80de0f1a15
  → mismatch; our images have no AVB footer at all.
- Therefore ABL's AvbLoadAndVerifyBootImages rejects every boot/vendor_boot we flash →
  immediate return to fastboot. This is independent of slot and of the debug flag.
- Historical note: the proven H3/H4 SSH+HEVC runs booted from slot _b (H3 dmesg:
  androidboot.slot_suffix=_b, slot_successful=yes) with ABL r3-0.3; current ABL is r3-0.6.
  The old flash scripts in bash history flashed slot b only and never flashed vbmeta —
  how that boot passed AVB is not documented in surviving evidence.

## Blocker / owner decision needed
Booting these unsigned pmOS images requires disabling AVB verification on this phone, i.e.
flashing the vbmeta partition (e.g. `avbtool make_vbmeta_image --flags 2` → vbmeta_a/b, which
is exactly what `pmbootstrap flasher flash_vbmeta` would do). That partition is explicitly
outside the approved set ("userdata + boot/vendor_boot/dtbo only", "never touch
bootloader/radio/super/metadata"). Phase 1 cannot exit without one of:
1. Owner approves flashing vbmeta with verification disabled (flags=2), slot a (and b?).
2. Owner confirms another approved mechanism for AVB on this device.
Until then the phone is left: fastboot mode, slot a active, verified standard image set in
boot_a/vendor_boot_a/dtbo_a, standard GPT rootfs image in userdata. Slot b untouched.

## Restore/rollback performed
- Debug flag removed from the chroot cmdline fragment; boot set rebuilt via mkinitfs —
  byte-identical to the verified originals (sha256 230de3e1… / 09022577…, deterministic
  rebuild) and re-flashed to boot_a.
- Backups of the verified images: /home/brj/pmos-work/h5-scratch/{boot.img.orig,vendor_boot.img.orig,50-device-google-redfin.conf.orig}

## Notes for Phase 4 / next steps
- `pmbootstrap flasher flash_kernel` needs `kconfigcheck.toml` (+ `kconfig-generic.toml` for
  some checks) in the aports tree; add them when standardizing the apkbuilds tree.
- pmbootstrap flasher requires `PMB_CHANNELS_CFG=configs/channels.cfg` on this tree (no git
  remote in apkbuilds) — same as the original install command.
- SSH auth is password-only on the image: user `mainline`, password `flow-test-dummy`
  (final install run used `--password flow-test-dummy`; sshpass available on host).
  No authorized_keys baked in.