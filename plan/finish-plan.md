# Plan: Pixel 5 (redfin) — recover, rebuild the standard pmbootstrap way

> Purpose of this repo: **recover** the Pixel 5 postmarketOS work after the
> `pm_os_redfin` tree was lost (2026-12-21 ~04:23), and **rebuild it with the
> normal pmbootstrap flow**. Priority is a quick build-and-test loop on the
> phone first; proving a clean clone reproduces it comes after.
>
> Target: **USB networking + SSH + hardware HEVC decode (hevc_v4l2m2m)** working
> from a standard `pmbootstrap install` + `flasher` flow.

## What was non-standard (and why the last H5 attempt failed)

1. Rootfs was hand-patched: `--no-image` installs, `tune2fs` UUID, `e2label`,
   `debugfs` fstab edits, and only partition 2 of the image was flashed.
   The standard flow writes one GPT image (`pmOS_boot` + `pmOS_root`) to
   `userdata` and the initramfs finds the "subpartitions" by label.
2. `boot.img` / initramfs on the phone did not belong to the flashed rootfs.
   They must come from the same `pmbootstrap install` run.
3. The kernel apk packages a prebuilt host `.output` via `--envkernel`
   (`/mnt/linux`). Fine for a fast loop, not standard for a clean clone.
4. All changes were made on a git tree that was later wiped; the history is gone.

## Constraints

* Never touch bootloader, radio, super, metadata. `userdata` + `boot` /
  `vendor_boot` / `dtbo` only. Slot `a` flashing is owner-approved.
* Kernel stays at `6ae7be967` (`7.3.0-next-20261021-00075-g6ae7be967f09`).
* No hand-edits of the rootfs image (no `tune2fs`/`debugfs` patching).
* No push, no tags (owner does those).
* Phone is currently in fastboot.
* Scratch/work files live in `/home/brj/pmos-work` (host `/tmp` is a small tmpfs).

## Phase 0 — Housekeeping (minutes)

1. Commit the loose files in this repo (`configs/channels.cfg`,
   `apkbuilds/pmaports.cfg`, `apkbuilds/deviceinfo_schema.toml`, staged
   renames to `apkbuilds/device/testing/...`).
2. Verify `kernel/linux` is a real checkout at `6ae7be967` (it is, HEAD
   matches). `.gitmodules` still points at the missing
   `/home/brj/source/pixel-pmos/redfin-linux`; repoint later (see Phase 4).
3. Copy surviving evidence into `docs/evidence/` before `/tmp` is lost:
   `/tmp/opencode/device-backup/{h3,h4}` and `/home/brj/pmos-work/log.txt`.

## Phase 1 — Quick test: flash the standard output we already have

Already built together by one `pmbootstrap install` (02:24):

* `google-redfin.img` (GPT: p1 `pmOS_boot`, p2 `pmOS_root`)
* `boot.img`, `vendor_boot.img`, `dtbo.img` (same run, same initramfs)

Steps (config: `configs/pmbootstrap.cfg`, work dir `/home/brj/pmos-work`):

1. Confirm the boot set and rootfs image belong together (timestamps /
   embedded UUIDs in the boot cmdline vs the image).
2. `pmbootstrap -c configs/pmbootstrap.cfg flasher flash_kernel`
3. `pmbootstrap -c configs/pmbootstrap.cfg flasher flash_rootfs`
   (if the flasher cannot be used, the same images with
   `fastboot flash boot|vendor_boot|dtbo|userdata`; no other partitions).
4. Boot. Poll `172.16.42.1` port 22 (host side is `172.16.42.2` on the USB
   gadget iface). Original image reached SSH in ~28 s.
5. If it fails: build a boot-only image with `pmos.debug-shell` added to the
   cmdline (initramfs telnet shell, :23), read `/pmOS_init.log` and dmesg.
   Evidence first, no guessing.

Exit: `ssh mainline@172.16.42.1` works.

## Phase 2 — Verify hardware HEVC decode (quick)

Run on the device, as `mainline` without sudo:

1. `id` shows `video` group; `v4l2-ctl --list-devices` lists the Venus nodes.
2. `ffmpeg -c:v hevc_v4l2m2m -i hevc-720p-10s.mp4 -an -pix_fmt yuv420p -f framemd5 -`
   equals the software decode framemd5 (reference:
   `docs/evidence/H3/*framemd5`).
3. 60 s 720p transcode HW decode + `libx264` (reference: H4 numbers,
   1800/1800 frames, ~3.7x realtime). Check dmesg for Venus errors.
4. Save outputs under `docs/evidence/H5/`.

## Phase 3 — Write-up and commit

* `docs/HEVC-RESULTS.md`: what is proven, evidence paths, numbers, caveats
  (720p30 8-bit 4:2:0 only; 1080p decode only; Main10/4:2:2/4K untested).
* Commit in this repo. No push.

## Phase 4 — Clean-clone reproduction (later, after Phases 1-3 pass)

Goal: from a clean clone, reach USB network + SSH + HEVC decode with only the
normal flow.

1. Make the kernel build standard: `linux-google-redfin` builds from source in
   the chroot (config in repo, source = the pinned kernel), no `/mnt/linux`
   envkernel paths. Fix `.gitmodules` URL to a reachable remote/local path.
2. Clean clone + `git submodule update --init`.
3. `pmbootstrap -c configs/pmbootstrap.cfg init`, then
   `pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin`,
   `pmbootstrap install`, `flasher flash_kernel`, `flasher flash_rootfs`.
4. Record: kernel release string, DTB sha256, module count, vmlinuz
   text_offset bytes (`00 00 08 00 00 00 00 00`), lz4 frame magic `04 22 4d 18`.
5. Repeat Phase 2 on the phone. Matching content values = reproduced.
   (No whole-image sha256 gate: abuild/mkfs timestamps are non-deterministic.)

## Repo layout

```
pixel5-pmos-distribution/
├── plan/finish-plan.md      # this document
├── configs/pmbootstrap.cfg  # committed pmbootstrap config
├── apkbuilds/               # pmaports-style tree (device/testing/{linux,device,firmware}-google-redfin)
├── kernel/linux/            # submodule -> redfin-linux @ 6ae7be967
├── docs/evidence/           # recovered H3/H4 + new H5 evidence
└── README.md
```

## Out of scope

* Remotes, tags, pushes (owner, manual).
* `pixel5-kernel` (holds the AVB private key; keep local/private).
