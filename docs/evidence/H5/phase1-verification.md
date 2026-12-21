# H5 Phase 1 — pre-flash verification (boot set + rootfs belong together)

Date: 2026-12-21 ~05:00 CET. Host: nuc. Device: Pixel 5 (redfin), serial 0A211FDD4001BN, in fastboot.

## Images under test (all from ONE `pmbootstrap install` run, 02:23:15 -> 02:24:19 CET)

| file | mtime | size |
|---|---|---|
| /home/brj/pmos-work/chroot_rootfs_google-redfin/boot/boot.img | 2026-12-21 02:24:13.262 | 22282240 |
| /home/brj/pmos-work/chroot_rootfs_google-redfin/boot/vendor_boot.img | 2026-12-21 02:24:12.472 | 12238848 |
| /home/brj/pmos-work/chroot_rootfs_google-redfin/boot/dtbo.img | 2026-12-20 18:02:11 | 4140 |
| /home/brj/pmos-work/chroot_native/home/pmos/rootfs/google-redfin.img | 2026-12-21 02:24:19.348 | 3434086400 |

Install run confirmed from /home/brj/pmos-work/log.txt (tail: image finalized 02:24:19;
`mkfs.ext4 -F -q -L pmOS_root -i 8192 /dev/installp2`, `mkfs.ext2 -F -q -L pmOS_boot /dev/installp1`
at 02:23:59/02:24:00; apk adds: device-google-redfin-1-r10, firmware-google-redfin-dtbo-1-r2,
firmware-google-redfin-venus-1-r2, linux-google-redfin-7.3.0_p20261221021919-r0).

Note: dtbo.img is a package payload (firmware-google-redfin-dtbo-1-r2.apk), so its mtime is the
package build time, not the install time. Integrity checked by hash below.

## 1. Timestamps: single install run — PASS

All four artifacts fall inside the final install run window (02:23:15-02:24:19) except dtbo,
which is a package payload; the same install log line installs firmware-google-redfin-dtbo-1-r2.apk.

## 2. Embedded UUIDs: boot cmdline vs GPT image — PASS (decisive)

Kernel cmdline embedded in the vendor_boot.img header (VNDRBOOT):

    quiet clk_ignore_unused pd_ignore_unused regulator_ignore_unused cpuidle.off=1
    console=tty0 ignore_loglevel printk.time=1 panic=0
    pmos_boot_uuid=a06fa8c3-d629-490e-95ff-1114372ade12
    pmos_root_uuid=39953d06-75a3-45f9-81af-a968c79b6d44
    pmos_rootfsopts=defaults

Filesystem UUIDs read directly from the GPT image's partitions (ext superblock s_uuid at
partition_offset+1024+0x68, raw bytes):

- p1 pmOS_boot  (ext2, starts sector 2048):   raw a06fa8c3d629490e95ff1114372ade12
  = pmos_boot_uuid in cmdline  -> MATCH
- p2 pmOS_root  (ext4, starts sector 999424): raw 39953d0675a345f981afa968c79b6d44
  = pmos_root_uuid in cmdline  -> MATCH

The initramfs finds the root partition via `blkid --uuid "$pmos_root_uuid"`
(init_functions.sh:461 in the postmarketos-mkinitfs output). Boot set and rootfs image
therefore belong to the same install run.

## 3. Kernel identity — PASS

- vmlinuz (22274906 bytes, 02:19) decompresses (lz4 frame magic 04 22 4d 18) to:
  `Linux version 7.3.0-next-20261021-00075-g6ae7be967f09 (brj@nuc) (clang version 23.1.7, LLD 23.1.7)`
- boot.img kernel_size field = 22274906 = size of that vmlinuz; kernel region at boot.img+4096.
- kernel/linux submodule HEAD = 6ae7be967f090f18504731052fcd708ebf11212a (the pinned kernel).
- Installed kernel apk: linux-google-redfin-7.3.0_p20261221021919-r0.apk (matches install log).

## 4. dtbo.img integrity — PASS

sha256(boot/dtbo.img) = 50a758a154e63f16f27baaf3a981602968ed3a4cf12fc0dda8853e027a0648af
sha256(boot/dtbo.img inside firmware-google-redfin-dtbo-1-r2.apk) = identical.

## 5. GPT image layout — PASS (matches pmbootstrap standard partition() flow)

google-redfin.img: GPT, 6707200 sectors, 2 partitions (parted defaults, names "primary"):

- p1: sectors 2048-999423 (487 MiB), type ESP (c12a7328-...), ext2, label pmOS_boot,
      GPT uuid 743fccb8-6f9a-49e6-a042-ff1c5ac1cc61
- p2: sectors 999424-6705151 (2.7 GiB), type Linux root (ARM-64) (b921b045-...), ext4,
      label pmOS_root, GPT uuid 1e958e83-c7e4-48fa-b361-5adc451f0942

(The whole GPT image is flashed to the stock `userdata` partition; the initramfs locates
pmOS_root inside it by filesystem UUID — the standard postmarketOS GPT flow.)

## 6. SSH authentication plan

- Image contains openssh-server (sshd in default runlevel); sshd_config default
  PasswordAuthentication yes; root account locked; NO authorized_keys baked into the image
  (only a placeholder juser@example.com string inside the pmOS installer script text).
- The final install run used `pmbootstrap -c configs/pmbootstrap.cfg install --password
  flow-test-dummy` (recovered from the opencode session database, message at
  time_created=1797816193180, command executed 02:23:15 CET — same run as these images).
- Therefore: ssh mainline@172.16.42.1 with password "flow-test-dummy" (sshpass available).

## 7. Device state before flashing (fastboot getvar)

    current-slot: b
    slot-suffixes: _a,_b
    secure-boot: PRODUCTION / secure: yes / unlocked: yes
    slot-retry-count: a:0, b:1
    slot-unbootable: a:yes / slot-successful: a:no

Task constraint: slot a flashing is owner-approved. Plan: `fastboot --set-active=a`, then
flash boot/vendor_boot/dtbo/userdata (slot a), then reboot and poll 172.16.42.1:22.