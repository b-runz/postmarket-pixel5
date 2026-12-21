# H5 — root cause: "no SSH after AVB fix" = userdata GPT sector-size mismatch (4Kn)

Date: 2026-12-21. Host: nuc. Device: Pixel 5 (redfin), serial 0A211FDD4001BN.

## Symptom

After the AVB chain was fixed (see `avb-signing-and-slot-decision.md`), the phone
boots the kernel (AVB passes: `androidboot.vbmeta.digest` in the kernel cmdline
equals the sha256 of our signed `vbmeta.img`), the USB network comes up
(`172.16.42.1` answers ping), but there is **no SSH (:22)** and the device keeps
rebooting back to fastboot. Owner clue ("/run on userdata seemed to help") was
investigated and is a **red herring** for this failure (see below).

## Evidence chain (all captured live / from the device's own PMOS_LOGS disk)

1. The initramfs reached `fail_halt_boot` and exposed its log disk over USB
   (`export_logs` → 32 MiB vfat "PMOS_LOGS", mounted read-only on the host).
   `pmOS_init.txt`:
   ```
   PMOS STAGE 2 ... Setting up USB gadget through configfs
   Trying to start server ... 172.16.42.1:67 ... usb0
   Trying to mount subpartitions for 10 seconds...
   ERROR: failed to mount subpartitions!
   Creating logs disk ... Making logs available via mass storage ... Entering debug shell
   ```
   `fail_halt_boot` → `debug_shell` is why telnet :23 was open **without**
   `pmos.debug-shell` on the cmdline (the owner's earlier note that :23 requires
   the debug flag is only true for the *normal* debug-shell path; the
   fail-halt path starts telnetd unconditionally).

2. `/proc/partitions` (from the device): the UFS disk is fully visible —
   `sda` (124846080 KiB) with `sda1..sda19`. So storage/UFS is **not** the
   problem. `sda19` = 114409452 KiB (~109 GiB).

3. `blkid` (from the device): `/dev/sda19: PTTYPE="PMBR" PARTLABEL="userdata"` —
   only a **protective MBR**; the GPT inside userdata is not seen.

4. `fdisk -l /dev/sda19` (on the device):
   ```
   Note: sector size is 4096 (not 512)
   Disk /dev/sda19: 109G, ... 28602363 sectors
   /dev/sda19p1  ...  1  6707199  6707199  25.5G  ee  EFI GPT   <- protective MBR only
   ```
   The two real GPT partitions (pmOS_boot / pmOS_root) are **not** listed.

5. `/sys/block/sda/queue/logical_block_size` = **4096** (and physical = 4096):
   the Pixel 5 UFS is a 4Kn device.

6. `dd if=/dev/sda19 bs=512 skip=1 count=1 | od` (on the device) → `45 46 49 20
   50 41 52 54` = **"EFI PART" at byte 512** — the GPT header *is* present, but
   laid out for 512-byte sectors.

7. Live workaround test on the device:
   `losetup -f --show --sector-size 512 -P /dev/sda19` then `blkid`:
   ```
   /dev/loop1p1: LABEL="pmOS_boot" UUID="a06fa8c3-d629-490e-95ff-1114372ade12" ... ext2
   /dev/loop1p2: LABEL="pmOS_root" UUID="39953d06-75a3-45f9-81af-a968c79b6d44" ... ext4
   ```
   Both subpartitions — with UUIDs exactly matching `pmos_boot_uuid` /
   `pmos_root_uuid` in the kernel cmdline — are intact and readable **when the
   sector size is forced to 512**. The rootfs on userdata is fine.

8. Host image check (`google-redfin.img` from the install): `parted ... print` →
   `Partition Table: gpt`, 2 partitions, `Sector size (logical/physical):
   512B/512B`. LBA1 = "EFI PART". So pmbootstrap built the image with **512-byte
   sectors** (the default, because `deviceinfo_rootfs_image_sector_size` was unset).

9. Host mechanism validation: `losetup -b 4096 <img>` + `parted mklabel gpt` +
   `mkpart x2` puts the GPT header at **byte 4096** (zeros at byte 512), and a
   native-sector `fdisk -l` reads both partitions. So a 4096-sector image is what
   a 4Kn device needs.

## Root cause

`pmbootstrap install` created the userdata image (`google-redfin.img`) with a
**512-byte-sector GPT** (default). The Pixel 5's UFS reports **4096-byte logical
sectors** (4Kn). A GPT header must sit at LBA1 of the device's own sector size;
for this device that is byte 4096, but the image put it at byte 512. Every
4Kn-native reader therefore sees only the protective MBR:

- `fdisk`/`blkid`/kernel report `PTTYPE="PMBR"` and one "partition";
- the initramfs `mount_subpartitions()` counts partitions with `fdisk` and only
  proceeds to `losetup` when it sees exactly **2** — it sees 1, so it never
  losetups userdata, `find_root_partition` never finds `pmOS_root`, and after the
  10 s window it prints `ERROR: failed to mount subpartitions!`;
- `wait_root_partition` then times out (30 s) → `fail_halt_boot` → debug shell
  (telnet :23) + PMOS_LOGS disk; the real rootfs is never mounted, so **sshd never
  starts and there is no SSH**. The repeated ~52 s reboot-to-fastboot cycles are
  ABL retrying the failing boot.

This is independent of slot and of AVB (AVB was already fixed and passes). It is
also why "flashing various userdata images" and the sshd//run experiments did
nothing: the failure happens in the initramfs, long before any rootfs `/run`,
sshd or fstab is reached. (The owner's "/run on userdata helped" observation
cannot apply to this boot path — the device never switch_root's. H3/H4 worked
because the pixel5-kernel flow keeps the whole rootfs in RAM as the vendor
ramdisk and never uses userdata subpartitions.)

## Fix (standard pmbootstrap way)

pmaports documents the exact option for this hardware (`deviceinfo_schema.toml`:
*"Some devices made after 2016 with UFS storage use 4096 byte sectors and
therefore need this option to boot."*). Set it in the device package:

```
# apkbuilds/device/testing/device-google-redfin/deviceinfo
deviceinfo_rootfs_image_sector_size="4096"
```

pmbootstrap then creates the image on a `losetup -b 4096` loop device, so parted
places the GPT header at byte 4096; the 4Kn device reads it natively,
`mount_subpartitions` sees the 2 subpartitions, finds `pmOS_root` by UUID, mounts
the rootfs and switches root. The initramfs `losetup --sector-size` also matches.
No rootfs hand-edits; the change is one deviceinfo line + reinstall + reflash.

## Secondary issue hit while applying the fix (stale pmbootstrap state)

The first reinstall after the deviceinfo change failed at
`mkfs.ext4 ... /dev/installp2` with *"No such device or address while trying to
determine filesystem size"*. Cause: an earlier interrupted run had left a
dangling `/dev/loop0` (back-file `google-redfin.img (deleted)`) and **stale
`/dev/installp1`/`installp2` bind mounts** in `chroot_native/dev` pointing at that
dead loop. `pmb.helpers.mount.bind_file()` skips a destination that is already
mounted, so `partitions_mount()` re-bound only `loop1p1/loop1p2` and left the
stale `installp2` in place; `mkfs.ext4` then hit the dead device (ENXIO). pmbootstrap's
own cleanup could not detach the dangling loop because its back-file string carries
the `" (deleted)"` suffix and no longer matches. Resolution: detach the stale
loops and remove the stale `chroot_native` bind mounts, then re-run `pmbootstrap
install` (clean state). See `install.log` / `install2.log`.

## Fix verification (2026-12-21 ~05:52 CET) — PASS

After `deviceinfo_rootfs_image_sector_size="4096"` + `pmbootstrap install`
(cleaned state) + re-sign (`scripts/avb-sign.sh`) + flash to slot b:

- New userdata image `google-redfin.img` sha256
  `4985a07527b100eb65fede93298e6491ae2626547f5df7df0df62d7abb268beb`:
  GPT header now at byte 4096 (zeros at 512); native-4096 `fdisk`/`parted` read
  both subpartitions (p1 pmOS_boot 480M EFI System, p2 pmOS_root 2.7G Linux
  root). Partition UUIDs `0745a4c2-...` / `16f490ec-...` match the regenerated
  boot set's cmdline (`pmos_boot_uuid` / `pmos_root_uuid`).
- Re-signed boot set (`/home/brj/pmos-work/h5-avb2`), chain verified:
  vbmeta `d0934c155d048321c8e087cffacda41ae3cf4a0c50356b95cda3b64784db8ca3`
  (SHA256_RSA2048, pixel5-kernel key via `AVB_KEY` env — key never copied).
- Flashed slot b: boot_b, vendor_boot_b, dtbo_b, vbmeta_b, userdata (all OKAY),
  `set_active b`, `reboot` — see `flash-4kn-slotb.log`.
- **SSH :22 opened after ~21 s.** `ssh mainline@172.16.42.1` (password
  `flow-test-dummy`, sshpass) logs in — see `ssh-verify.log`:
  - `Linux google-redfin 7.3.0-next-20261021-00075-g6ae7be967f09` (pinned kernel)
  - `id` -> uid=10000(mainline), groups wheel/video/netdev/plugdev
  - `/proc/cmdline`: `androidboot.slot_suffix=_b`,
    `androidboot.vbmeta.digest=d0934c15...` (= our vbmeta sha256, AVB accepted),
    `pmos_boot_uuid=0745a4c2...`, `pmos_root_uuid=16f490ec...`
  - **`/run` is a normal tmpfs**: `run on /run type tmpfs (rw,nosuid,nodev,...)`
    — no /run-on-disk hack needed; the owner's /run clue was a red herring.
  - `/` = `/dev/loop0p2 ... ext4 (rw)` (pmOS_root via the standard
    losetup-subpartition path, resized by the initramfs to fill userdata —
    normal pmOS behavior), 99.3G free.
  - `rc-status`: sshd [started] in default runlevel.

Root cause confirmed fixed: the 4Kn-sector userdata GPT is now read natively, the
initramfs finds pmOS_root, mounts the rootfs and switch_root succeeds, sshd
starts, SSH works — with a normal tmpfs /run.