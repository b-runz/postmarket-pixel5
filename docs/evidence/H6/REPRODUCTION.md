# H6 — clean-clone reproduction record (2026-12-21)

**RESULT: REPRODUCED.** From a clean clone of this repo, the normal
pmbootstrap flow plus the documented AVB step reached **USB network + SSH +
HEVC decode** on the Pixel 5, and every recorded content value matches the
H5/H3/H4 references (table below; Phase 2 in `PHASE2-RESULTS.md`). No
whole-image sha gate (abuild/mkfs timestamps are non-deterministic —
`plan/finish-plan.md` Phase 4).

## What was executed (the documented flow)

```sh
git clone /home/brj/source/pixel5-pmos-distribution /home/brj/pmos-work/clean-clone
cd /home/brj/pmos-work/clean-clone
git submodule update --init        # -> kernel/linux @ 6ae7be967f09... (from the
                                   #    bare repo at the .gitmodules url)
AVB_KEY=/home/brj/source/pixel5-kernel/keys/avb.pem \
    scripts/build-and-flash.sh     # full log: build-and-flash.log (here),
                                   # $WORK/h6-build-and-flash.log on the host
```

`scripts/build-and-flash.sh` (documented in README.md) ran, in order:

1. **Stale-state cleanup** — detached dangling loops, unmounted the stale
   `chroot_native/dev/install*`+`loop0p*` bind mounts (the H5 rootcause-doc
   scenario recurred between runs and was handled each time), removed the
   old rootfs chroot, dropped stale envkernel-era kernel packages/indexes.
2. **Kernel mirror** — bare clone of the `kernel/linux` submodule into
   `$WORK/cache_git/redfin-linux.git` (bind-mounted into every chroot as
   `/mnt/pmbootstrap/git`); verified submodule HEAD == APKBUILD `_commit`
   (`6ae7be967f090f18504731052fcd708ebf11312a`).
3. **`pmbootstrap init`** — non-interactive (every prompt = config default;
   "zap chroots" = y). Requires `PMB_CHANNELS_CFG=configs/channels.cfg`
   (exported by the script; `apkbuilds/` has no git remote).
4. **`pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin`**
   — the kernel builds **from source in the chroot**: `prepare()` clones the
   mirror and checks out the pinned commit (git-verified), the committed
   `config-google-redfin.aarch64` becomes `.config`, `make Image modules`
   (clang/LLVM), `package()` = modules_install + redfin DTB + the kernel-image
   recipe (text_offset 0x80000, lz4 FRAME). No `--envkernel`, no `/mnt/linux`.
   (First full build: ~2 h 40 m on 4 cores; reruns skip up-to-date packages.)
5. **`pmbootstrap install --password flow-test-dummy`** — one install run
   produced the boot set (`chroot_rootfs_google-redfin/boot/`) and the
   4Kn-sector userdata GPT image (`deviceinfo_rootfs_image_sector_size="4096"`).
6. **AVB signing** — `scripts/avb-sign.sh` (pixel5-kernel chain: hash
   footers + SHA256_RSA2048 vbmeta, fixed salt; key via `$AVB_KEY`, read in
   place, never copied) + chain verification; signed set staged into the
   chroot boot dir for the flasher. Hashes: `image-sha256.txt`,
   `avb-sha256.txt`.
7. **Enter fastboot from the running system** — `reboot(2)`
   `LINUX_REBOOT_CMD_RESTART2 "bootloader"` via the qcom-pon reboot-mode
   driver (the mechanism pixel5-kernel's `reboot2` uses; no partition
   touched). Device entered fastboot in ~20 s.
8. **Flash slot b** — partitions touched: **boot_b, vendor_boot_b, dtbo_b,
   vbmeta_b, userdata ONLY** (never bootloader/radio/super/metadata):
   - `pmbootstrap flasher flash_kernel --no-install` → boot_b + vendor_boot_b
     (the staged AVB-signed images; `--no-install` keeps the flasher from
     regenerating unsigned boot images; the kconfig check passed —
     `kconfigcheck.toml` infra)
   - `pmbootstrap flasher flash_dtbo` → dtbo_b
   - raw `fastboot flash vbmeta_b` (pmbootstrap's `flash_vbmeta` would
     generate a verification-disabled vbmeta — not our chain)
   - `pmbootstrap flasher flash_rootfs` → userdata (3 sparse chunks, 68.7 s)
   - `fastboot --set-active=b`, `fastboot reboot`
   Preconditions checked first: `product: redfin`, `unlocked: yes`,
   `current-slot: b`.
9. **Boot wait** — ping answered 15 s after the reboot; **SSH up 26 s after
   the reboot** (`ssh mainline@172.16.42.1`).

## Boot verification (boot-verify.txt)

- `uname -r`: **7.3.0-next-20261021-00075-g6ae7be967f09** (the pinned kernel,
  built in the chroot: `#1 SMP PREEMPT_DYNAMIC Mon Dec 21 08:34:39 UTC 2026`)
- `androidboot.slot_suffix=_b` (slot b, as before), `slot_retry_count=0`
- `androidboot.vbmeta.digest=03f993c0...` = our signed vbmeta → **AVB
  accepted the chain**; `verifiedbootstate=orange` (unlocked)
- `pmos_boot_uuid` / `pmos_root_uuid` in the cmdline == the flashed
  userdata image's partition UUIDs (image-sha256.txt) → boot set and rootfs
  belong to the SAME install run
- `/run` = normal tmpfs; `/` = /dev/loop0p2 ext4 rw (resized to fill
  userdata, 99.2G free); sshd started; `id`: mainline in wheel/video/netdev/
  plugdev

## Recorded values vs H5 (task item 4) — ALL MATCH

Extracted from the H6 kernel apk (`linux-google-redfin-7.3.0-r1.apk`, built
from source in the chroot) and the device:

| Value | H5 (reference) | H6 (clean clone) | Match |
|---|---|---|---|
| kernel release string | `7.3.0-next-20261021-00075-g6ae7be967f09` | `7.3.0-next-20261021-00075-g6ae7be967f09` | YES |
| DTB sha256 (sm7250-google-redfin.dtb) | `c6bf3511db79f04c2c4a82c86528daf2bf1c9643c9bd9bf6e2aa7b1b12a21da9` (77526 B) | `c6bf3511db79f04c2c4a82c86528daf2bf1c9643c9bd9bf6e2aa7b1b12a21da9` (77526 B) | YES |
| module count (.ko.zst in kernel apk) | 1734 | 1734 | YES |
| vmlinuz text_offset bytes (offset 8, decompressed) | `00 00 08 00 00 00 00 00` | `00 00 08 00 00 00 00 00` | YES |
| vmlinuz lz4 frame magic (offset 0) | `04 22 4d 18` | `04 22 4d 18` | YES |

(Compressed vmlinuz size differs — H5 22274906 B vs H6 22298927 B: different
build environment (H5 prebuilt on the host, H6 in the chroot); not a content
gate. The DTB — compiled by the kernel's own dtc from the same source — is
byte-identical.)

## Device verification (Phase 2) — see PHASE2-RESULTS.md

All checks PASS: Venus nodes + video group without sudo; HW framemd5
byte-identical to the H3 reference (300/300 frame MD5s); HW==SW on this
build; 60 s transcode 1800/1800 frames at 3.74x with the output md5
`9da5ffdd9e27163a4ad875de8e66ec2a` == H4's committed artifact; no new dmesg
lines / no Venus errors during tests; Venus IRQ counter 13766.

## Repo changes that made the clean clone work (commits, oldest first)

- `c77d90d` configs: relative `aports` (works from any checkout root);
  `channels.cfg` `branch_pmaports=master` so init's branch logic is a no-op
  on this tree (it would otherwise try to fetch a nonexistent `main`).
- `722092f` apkbuilds: from-source kernel APKBUILD (chroot build from the
  submodule mirror) + `kconfigcheck.toml` (verbatim upstream) +
  `kconfig-generic.toml` (empty placeholder — only read for
  `pmb:generic-kernel` packages; upstream pmaports ships no such file).
- `4cc055d` scripts: `build-and-flash.sh` (the documented flow).
- `cec6172` README: clean-clone reproduction section.
- `b04e48f`…`8f0ccae` (script fixes, each found by a live run and explained
  in its commit message): stale-state cleanup (sudo/root-owned files),
  root-owned `cache_git`, init SIGPIPE (`yes` vs finite input), the
  work-dir-relative `aports` init redirect, stale local APKINDEX handling
  (keep current indexes so reruns don't rebuild the 2.5 h kernel; drop them
  only when stale packages were removed), unmount-inside-chroots before
  `rm -rf` (mounted-/proc disaster), `/tmp`-quota independence (TMPDIR +
  awk instead of `tac`), abuild rc2 adaptations (firmware basename
  checksums + flat `$srcdir`; kernel host-tool makedepends `elfutils-dev` +
  `linux-headers`), deviceinfo sha512 refresh, `sudo cp` staging of the
  signed set, fastboot `getvar` result-on-stderr handling + retries, and the
  upstream `kconfigcheck.toml` arch typo (`x64_64` → `x86_64`) that broke
  the flasher's kconfig check.
- Kernel source availability: `/home/brj/source/pixel-pmos/redfin-linux`
  (the `.gitmodules` url) was missing after the tree loss — restored 2026-12-21
  as a bare repo cloned from the surviving submodule git dir
  (`.git/modules/kernel/linux`), so the pinned commit is fetchable from a
  clean clone. (Recreation command documented in README.md.)

## Known quirks observed (not blockers)

- **A/B slot confirmation**: pmOS does not confirm slot boots on this device;
  after a reboot of a never-confirmed slot, ABL marks the slot unbootable and
  drops to fastboot (observed with the H5 build; recovery = reflash the
  signed boot set + `set_active b` + `reboot`, verified). The flash flow is
  unaffected (it flashes and boots in one pass). Current boot shows
  `slot_successful=no` with the device running fine.
- **Host `/tmp` is quota-limited** (EDQUOT on small writes): the script keeps
  all tempfiles in `$WORK/tmp` (TMPDIR) and avoids `/tmp`-buffering tools.
- **`PMB_CHANNELS_CFG` is required** for every pmbootstrap command on this
  tree (`apkbuilds/` has no git remote).
- **fastboot (android-tools 37.0.0) prints getvar results on stderr.**
- Upstream pmaports `kconfigcheck.toml` contains an arch typo that breaks
  pmbootstrap 3.13.0's sanity check (fixed locally with a documented
  deviation comment).
