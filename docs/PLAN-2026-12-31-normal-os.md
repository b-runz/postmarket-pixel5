# Plan: `normal-os` — single-rootfs standard Linux appliance (Pixel 5 redfin)

This is the ONLY planning doc in this repo and the complete brief for the task.
Source code and scripts are the truth — if anything here drifts from what the
scripts/APKBUILDs actually do, trust the code.

## Strategy — production release, assembled once

We know the final layout; every component is tested. This is a **production
release**, not an iteration exercise:

1. **The OS is assembled once, through the pmbootstrap chroot pipeline** —
   frozen feeds + version holds make it deterministic AND fast (~4 min warm).
   A clean clone + `scripts/build-and-flash.sh` must yield the identical
   flashed boot set + userdata image. Reproducibility IS the requirement;
   hand-assembled or native-only images cannot claim it.
2. **Everything is baked in as packages.** No runtime staging scripts,
   no gitignored rootfs extras — appliance content lives in aports and is
   installed into the rootfs by the build chain.
3. **Post-release bug policy is two-track:**
   - *Triage*: rebuild the small binary natively (clang cross recipe below)
     and scp it to the running phone — seconds, no reflash.
   - *Permanent*: land the fix in its aport, rerun the production pipeline,
     reflash. An scp'd binary is NEVER the deliverable; the shipped image is
     always reproducible from the repo.
4. Host-native builds of whole images (`scripts/native-cross-build.sh`) are a
   **triage aid only** — never part of the release chain.

## Goal

One filesystem on disk. Normal Linux phone:

```
ABL bootloader (unlocked)
  └─ boot.img: kernel + tiny initramfs        ← only RAM component (bootstrap)
       └─ mounts ext4 rootfs from userdata → switch_root
            └─ OpenRC: sshd, nasjelly-engine, nasjelly-gadget, nasjelly-tcd
```

Daily dev loop afterwards: `scp <bin> root@172.16.42.1:...`, edit
`/etc/conf.d/nasjelly-tcd`, `rc-service nasjelly-tcd restart`. Reflash only
when kernel / Venus modules / gadget topology change (rare). No rebuild-cpio →
repack-vendor_boot → button-hold cycle for daemon/engine tweaks.

## Device facts (established, do not re-derive)

- Pixel 5 `redfin`, fastboot serial `0A211FDD4001BN`, slot **b** active,
  bootloader unlocked (`verifiedbootstate=orange`). **Never relock.**
- Kernel: mainline-redfin-kernel (`kernel/linux` submodule, pinned
  `1afdfe0ab03e5c4251186bb0f47ff861a5a9dd02`), release string
  `7.3.0-next-20261021-*`, pmOS config. Venus V4L2 encoder VERIFIED working
  (`h264_v4l2m2m`, `/dev/video0`=encoder, `/dev/video1`=decoder).
- USB gadget composite `acm.usb0 + ffs.tc + ncm.usb0`; host sees
  `1d6b:0104`. NCM IPv4: device `172.16.42.1`, host NIC `enp0s20f0u2i2`
  = `172.16.42.2/24`.
- SSH over USB: `ssh -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no
  root@172.16.42.1` (appliance image) or `mainline@172.16.42.1` password
  `flow-test-dummy` (standard pmbootstrap install user; password-only).
- Fastboot entry is MANUAL: hold Volume-Down + Power ~3–5 s. No automatic
  reboot tricks are wanted or needed. If the phone ever drops back to fastboot
  after a reboot (unconfirmed-slot behavior), recovery = reflash the last
  signed boot set, `fastboot set_active b`, reboot.

## Source of truth & custody (established 2026-12-30)

- **Kernel**: `kernel/linux` (this repo's submodule) is THE ONE kernel
  checkout — remote `git@github.com:b-runz/mainline-redfin-kernel.git`,
  branch `redfin` at the APKBUILD `_commit` pin, tree clean. Every kernel
  change is committed and pushed there (owner pushes manually).
- **Scripts / packages / configs**: this repo —
  `git@github.com:b-runz/postmarket-pixel5.git`.
- **Private material lives OUTSIDE public git**, in one plain directory:
  `~/source/pixel5-private/` (NOT a git repo): AVB signing key
  (`keys/avb.pem`), EFS/modem firmware blobs, vendored tools
  (`avbtool.py`, `mkbootimg/`, `mkcpio.py`, `mkdtboimg.py`), the proven
  stage scripts (`config.sh`, `rootfs.sh`, `firmware.sh`, `images.sh`,
  `flash.sh`, `kernel.sh`, `build.sh`, `dtb_sanity.sh`), the 69 pinned
  baseline apks (`rootfs/apk/`), `dtbo/nomatch.dts`, and
  `pixel5-kernel-history.bundle` (full history of the former private
  repo — restore with `git clone pixel5-kernel-history.bundle`).
  The old `~/source/pixel5-kernel/` working copy was removed 2026-12-31
  after a verified byte-compare of everything needed. Production needs
  NOTHING from here except `AVB_KEY` pointing at `keys/avb.pem` — the
  firmware aport vendors its own blobs/tools. Action: keep an off-machine
  backup of `avb.pem` (+ optionally the bundle).
- **Known-good recovery sets stay on disk** until a green production image
  replaces them: `build/native/console-images/` (+ SHA256SUMS) and
  `build/native/p5work/images/` (signed boot set).
- **Native build environment kept intact for now**: `build/cache_ccache_x86_64`
  (chroot-path rebuild saver), `build/native/src/out` (the native path's
  incremental state — NOT covered by ccache), `build/toolchain-apk-backup`,
  `build/cache_distfiles` (exact kernel tarball + vendored sysroot apks).
  `build/native/src/clone` was removed 2026-12-30; `native-cross-build.sh`
  recreates it from the mirror automatically when needed.

## Build & flash

**pmbootstrap + its chroots are REQUIRED to complete this plan.** The base OS,
the device/firmware/kernel packages, and the userdata rootfs GPT image all
come from the pmbootstrap pipeline (`init` → `build` → `install`) running in
`build/chroot_native` and the package chroots. There is no native-build-only
route to a finished phone: host-native builds produce individual binaries or a
boot set, never the installable rootfs. The one host-native script below is a
triage aid, NEVER part of the release chain.

### Standard path — `scripts/build-and-flash.sh` (pmbootstrap)

One command does everything (stale-state cleanup → `pmbootstrap init` → build
`linux-google-redfin device-google-redfin firmware-google-redfin` →
`pmbootstrap install` → AVB sign → flash slot b → wait for SSH):

```sh
AVB_KEY=/path/to/avb.pem scripts/build-and-flash.sh
```

- `AVB_KEY` (RSA-2048 PEM, never committed) is required; signing parameters
  are baked into `scripts/avb-sign.sh`. This device trusts it because the
  bootloader is unlocked.
- Modes: default `clean` (GitHub tarball source, checksummed); `MODE=mirror`
  (offline, uses `build/cache_git/redfin-linux.git`); `BUILD_ONLY=1` /
  `IMAGES_ONLY=1` stop before flash/device stages; `FORCE=1` forces rebuild.
  **Do NOT use `DEV=1`** — `--src` builds stamp date-versioned `_p*` apks that
  destroy package-version reuse (see speed rules below).
- Manual equivalent commands (all need the channels cfg):

```sh
export PMB_CHANNELS_CFG=configs/channels.cfg
pmbootstrap -c configs/pmbootstrap.cfg init
pmbootstrap -c configs/pmbootstrap.cfg build --lax \
    linux-google-redfin device-google-redfin firmware-google-redfin
pmbootstrap -c configs/pmbootstrap.cfg install --password flow-test-dummy
scripts/avb-sign.sh   # then flash per below
```

### Toolchain discipline (why builds stay fast)

- Frozen Alpine v3.25 feed (`configs/channels.cfg`), exact-version holds in
  `build/chroot_native/etc/apk/world`, pins in `configs/toolchain.versions`.
  Health gate: `scripts/kbuild doctor`; realign with `scripts/kbuild --fix`.
- **NEVER run `pmbootstrap zap`** — it destroys the preserved chroot + holds.
- Use `/usr/bin/pmbootstrap` (3.13.0). `~/.local/bin/pmbootstrap` is 3.10 and
  refuses this work dir.
- Speed lever: unchanged inputs → identical apk version → pmbootstrap skips
  the package entirely (~4 min total installs). Keep `_commit`/pkgrel stable;
  never randomize versions.
- `PMB_CHANNELS_CFG=configs/channels.cfg` is required for every manual
  pmbootstrap invocation (`apkbuilds/` has no git remote).

### Triage-only — `scripts/native-cross-build.sh` (never a release path)

Builds the kernel on the host (x86_64→aarch64 cross, ccache-incremental) from
the local bare mirror, stages into the `~/source/pixel5-private` `$WORK` contract,
runs that project's unmodified `rootfs.sh`/`firmware.sh`/`images.sh`, signs,
and with `--flash` writes `boot/vendor_boot/dtbo/vbmeta_b` + `set_active b`.
Proven bootable 2026-12-29. Output lands in `build/native/p5work/images/`.

Limits: it produces ONLY the signed boot set — it has no rootfs/userdata
production and bypasses the pinned package pipeline. Use it solely to answer
kernel/boot-set questions on a live device; every release artifact comes from
the pmbootstrap pipeline.

### Flashing (phone already in fastboot — user puts it there manually)

Partitions touched, nothing else — **never bootloader, radio, super, metadata**:
`boot_b`, `vendor_boot_b`, `dtbo_b`, `vbmeta_b`, `userdata`.

```sh
fastboot getvar product | grep redfin     # sanity
fastboot flash boot_b         <boot>.img
fastboot flash vendor_boot_b  <vendor_boot>.img
fastboot flash dtbo_b         <dtbo>.img
fastboot flash vbmeta_b       <vbmeta>.img
fastboot flash userdata       <rootfs-gpt-image>.img   # or: pmbootstrap flasher flash_rootfs
fastboot set_active b
fastboot reboot                            # or let the user power-cycle
```

Image locations: standard path → pmbootstrap work dir
(`$WORK/install/*.img`, signed boot set staged in the chroot `boot/`) — this
is the only source of the userdata GPT image; kernel-only script →
`build/native/p5work/images/` (boot set only, no userdata); legacy RAM-appliance
(vendor_boot-only, being retired) → `build/native/console-images/` with
`SHA256SUMS.txt` known-good checksums.

### Our own binaries (native = triage recipe + apport parity; releases are aports)

- **`nasjelly-tcd` daemon** (static musl C, apport at
  `apkbuilds/device/testing/nasjelly-tcd/`; gadget scripts in
  `apkbuilds/device/testing/device-google-redfin/`):

```sh
W=build/native/tmp/tcd-sendok-fix
make -C apkbuilds/device/testing/nasjelly-tcd \
  CC="clang --target=aarch64-linux-musl --sysroot=$W/sysroot \
      -resource-dir=$W/clang-rt/usr/lib/llvm23/lib/clang/23 -rtlib=compiler-rt" \
  CFLAGS="-O2 -std=c11 -Wall -Wextra" LDFLAGS="-static -fuse-ld=lld" all
llvm-strip --strip-all apkbuilds/device/testing/nasjelly-tcd/nasjelly-tcd
```

  Sysroot comes from cached `musl-dev-aarch64.apk` + `compiler-rt-aarch64.apk`
  in `build/cache_distfiles/`. This recipe is the TRIAGE path (patch a running
  phone in seconds); the same tree builds the release APK through pmbootstrap.
- **Patched FFmpeg** (V4L2 M2M extradata fix): repo `/home/brj/source/FFmpeg`
  (patch committed there), built binary
  `build/native/src/ffmpeg-build/ffmpeg` → deployed as
  `/usr/local/bin/ffmpeg-patched` (reports `N-131120-gec563a2e06`). Release
  form: an APKBUILD wrapping the pinned binary (Phase 2).
- Missing system tools: install ON the phone with `apk add`.

## Phases (implementation happens next session)

### Phase 0 — collapsed: layout is decided

The final layout is known and every component is tested: clean standard GPT
(`pmOS_boot` + `pmOS_root`) produced by `pmbootstrap install`, fresh userdata.
The old sda19-offset rootfs, the RAM-appliance concept, and the sda19-reuse
question are NOT carried forward. The one open item is owner sign-off on the
userdata wipe (it happens as part of flashing userdata). Optional 5-minute
record before wiping: `sgdisk -p /dev/sda > build/native/logs/pre-migration-gpt.txt`.

### Phase 1 — production base install

Run the standard pmbootstrap chain ("Standard path" above): signed boot set +
userdata GPT image from ONE reproducible pipeline → user puts the phone in
fastboot manually → flash slot b.

Acceptance: SSH into the DISK rootfs (`mainline@172.16.42.1`), survives
reboot, USB-network/rescue path comes up.

### Phase 2 — bake the appliance in as packages (no runtime staging)

- Every piece becomes a package built by the pmbootstrap chain:
  `nasjelly-tcd` (aport exists), gadget composition (`device-google-redfin`
  r16), Venus firmware/modules, patched FFmpeg as an APKBUILD wrapping the
  pinned binary. Wire them into the device package / rootfs install so
  `pmbootstrap install` bakes them in — no `make-rootfs-extras.sh` staging.
- Set `TCD_FFMPEG_BIN=/usr/local/bin/ffmpeg-patched` in
  `/etc/conf.d/nasjelly-tcd`; keep the conf.d `set -a; . conf.d; set +a`
  pattern (see load-bearing fixes); log resolved engine path + version at
  startup.
- Enable runlevels (ordering deps already encode gadget→tcd).

Acceptance: host-side `usb-transcode-test` GREEN from a cold boot (test
section below).

### Phase 3 — retire the scaffolding

- The gitignored `build/native` staging world (`make-rootfs-extras.sh`,
  `build-console-vendor-boot.sh`, console-images) leaves the loop entirely;
  delete or mark clearly legacy after the first green production image.
- Remove the `/pmos` loop-mount concept, `/usr/bin/ffmpeg` chroot wrapper,
  `NASJELLY_TCD_*` staging overrides (all superseded by packages).

## Load-bearing fixes (live in source; MUST survive migration)

1. **conf.d sourcing**: every init script does `set -a; . /etc/conf.d/<svc>;
   set +a` (this OpenRC build does not auto-export conf.d — commit `1416d5b`).
   New services follow the same pattern.
2. **EOD race**: stdin to ffmpeg closes only after `in_ring` drains
   (`input_close_pending`); early close truncates the source and wedges
   ffmpeg finalize forever.
3. **ffs stall guards** (kernel 7.3.0-next pathology): endpoint ops larger
   than ~4 KiB never complete and epfile I/O can park despite `O_NONBLOCK`.
   Daemon uses 4 KiB slices + one-shot SIGALRM park-breaker + rx cooldown +
   tx-before-rx poll order + heartbeat telemetry. Do not delete during porting.
4. `send_ok()` ack length (9→11 bytes) — trivial but was fatal.

## How we test the bins once migrated

Run after Phase 2 acceptance and after ANY change. Host repo:
`/home/brj/source/nasjelly` (branch `feat/usb-transcode`, `cargo build --release`).

### On-device checks (over SSH)

1. `ping 172.16.42.1` after cold boot; ssh in.
2. `rc-service nasjelly-gadget status` and `rc-service nasjelly-tcd status`
   → started.
3. `sha256sum /proc/$(pidof nasjelly-tcd)/exe` matches the expected build.
4. `tr '\0' '\n' < /proc/$(pidof nasjelly-tcd)/environ | grep TCD_` shows the
   intended tunables (proves conf.d was exported).

### Host-side end-to-end transcode test

Fixtures live in PC `/tmp/opencode/` (recreate if wiped):

- `nasjelly-test.toml`:

```toml
server_name = "NasJelly-Test"
port = 8096
username = "user"
password = "test"
ffmpeg = "ffmpeg"
ffprobe = "ffprobe"

[usb_device]
enable = true
vid = 0x1d6b
pid = 0x0104
require_vendor_class = true
max_sessions = 1
fallback_local = true

[[folders]]
name = "Test"
path = "/tmp/opencode"
```

- `nasjelly-test.ts` (2 s H.264/AAC mpegts):

```sh
ffmpeg -f lavfi -i testsrc=duration=2:size=640x480:rate=30 \
       -f lavfi -i sine=frequency=440:duration=2 \
       -c:v libx264 -c:a aac -f mpegts /tmp/opencode/nasjelly-test.ts
```

Run:

```sh
cd /home/brj/source/nasjelly && cargo build --release
sudo target/release/nasjelly usb-transcode-test \
    --config /tmp/opencode/nasjelly-test.toml /tmp/opencode/nasjelly-test.ts
```

GREEN = `received > 0 KiB of transcoded output — OK`, exit 0, from a COLD
boot with no live patches. Last known-good result: 94 KiB in / 397 KiB out in
~0.8 s. Device log must show `transcode session finished` +
`teardown: natural finish` (not watchdog).

## Policies & constraints (binding)

- **Two-track bug policy** (see Strategy): native rebuild + scp for triage on
  a running phone; permanent fixes land in aports and ship through the
  production pmbootstrap pipeline. Never ship an scp'd binary.
- **System tools**: `apk add` on the phone.
- Black panel accepted; screen/display work is out of scope.
- Flag anything needing physical interaction (fastboot entry, cable games,
  userdata-affecting repartition) BEFORE doing it.
- Partitions: `boot_b`, `vendor_boot_b`, `dtbo_b`, `vbmeta_b`, `userdata`
  only. Never relock the bootloader. Never `pmbootstrap zap`.
- **pmbootstrap + chroot is mandatory** for anything that produces the OS:
  base install, packages, userdata image. Host-native toolchains are only for
  our own binaries (recipes above) and optional kernel boot-set iteration.
- No pushes/tags from automation — the owner controls remotes.