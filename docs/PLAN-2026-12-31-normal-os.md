# Plan: `normal-os` — single-rootfs standard Linux appliance

Date: 2026-12-31 · Branch: `normal-os` (from `feat/usb-transcode` @ `2298f40`)
Status: PLANNED — implementation happens in a fresh session; this doc is the
complete brief. Companion reading: `docs/HANDOFF-2026-12-30-nasjelly-transcode.md`
(incl. the "Session result 2026-12-30/31" appendix with the full bug post-mortem).

## Goal

One filesystem. One world. A normal Linux phone:

```
ABL bootloader
  └─ boot.img: kernel + tiny initramfs      ← ONLY RAM component (bootstrap)
       └─ mounts rootfs (ext4) from UFS → switch_root
            └─ OpenRC boots services: sshd, nasjelly-gadget, nasjelly-tcd, ...
                 ONE ext4 rootfs on disk: all binaries, configs, services
```

Daily dev loop becomes:

- push a binary: `scp <bin> root@172.16.42.1:/usr/local/bin/` (or wherever)
- adjust behavior: edit `/etc/conf.d/nasjelly-tcd` (authoritative again)
- apply: `rc-service nasjelly-tcd restart`
- reflash only when kernel / Venus modules / gadget topology change (rare)

No more rebuild-cpio → repack-vendor_boot → fastboot → physical-button cycle
for daemon/engine tweaks. No RAM/disk split-brain.

## Why — pain that motivated this (verified 2026-12-30/31)

Current architecture is a RAM initramfs appliance baked into `vendor_boot`,
with the phone's REAL pmOS installation loop-mounted read-only at `/pmos` as a
legacy engine fallback, plus chroot wrapper shims. Consequences observed:

- Every daemon iteration cost ~10 min (native build → rootfs cpio → pack
  vendor_boot+vbmeta → fastboot flash) **plus a manual Volume-Down+Power hold**
  (`reboot bootloader` is not honored by the init).
- `/etc/init.d/nasjelly-tcd` never sourced `/etc/conf.d/nasjelly-tcd` (this
  OpenRC build does not auto-export conf.d), so `TCD_FFMPEG_BIN` silently fell
  back to the default `/usr/bin/ffmpeg` — a 49-byte chroot wrapper running the
  DISTRO ffmpeg inside `/pmos` instead of our patched build. Cost a day of
  `/proc` forensics to find. Fixed in `1416d5b`; the pattern must survive any
  migration.
- Runtime edits to the RAM rootfs are wiped by every reboot.

## Current state (facts established, do not re-derive blindly)

### Boot & storage
- Flash pipeline: `build/native/build-console-vendor-boot.sh` packs
  `build/native/p5work/rootfs.cpio.lz4` (+ kernel/dtbo passthrough) into
  `build/native/console-images/{vendor_boot,vbmeta}.img`; flashed to
  `vendor_boot_b` + `vbmeta_b`. **`boot.img`/`dtbo.img` were never touched by
  this pipeline** — the original pmOS boot.img may still be installed
  (VERIFY in Phase 0; if intact, Phase 1 gets much cheaper).
- Slot `_b` active; `androidboot.mode=recovery`/`bootreason=watchdog` observed;
  bootloader unlocked (`verifiedbootstate=orange`, `device_state=unlocked`).
- Kernel: `7.3.0-next-20261021-...-g1afdfe0ab03e` aarch64, redfin.
- `/` today = initramfs (`rootfs on / type rootfs`), ~193 binaries in
  `/usr/bin` (busybox-ish + openrc + our staged pieces).
- `/pmos` = **the phone's original, properly-flashed pmOS rootfs**:
  `/dev/loop0` ← `/dev/sda19` @ offset `511705088`, ext4, mounted ro. 693
  binaries incl. dynamic distro ffmpeg (`/pmos/usr/bin/ffmpeg`, 461 KB, needs
  `/pmos` libs — cannot run outside the chroot). Mounted at boot by
  `nasjelly-engine` service via `build/native/tmp/nasjelly-engine.sh`
  (also modprobes Venus and stages the `/usr/bin/ffmpeg` wrapper).
- The sda19-offset layout suggests the rootfs image sits embedded in a larger
  partition rather than as a clean standalone partition → map the GPT in
  Phase 0 before deciding whether to reuse as-is or repartition properly
  (repartition touches userdata: user decision + hands-on window).

### Appliance software (all committed on `feat/usb-transcode`, carried here)
- `apkbuilds/device/testing/nasjelly-tcd/` — daemon C source + APKBUILD +
  initd/confd. Daemon is static musl, built natively (host clang recipe below).
- `apkbuilds/device/testing/device-google-redfin/` (r16) — gadget composition
  scripts + venus modules-load conf + oneshot gadget initd fix.
- Service order: `nasjelly-engine` (Venus mods + pmos loop mount + wrapper) →
  `nasjelly-gadget` (composes ffs.tc function into composite; leaves UDC
  unbound) → `nasjelly-tcd` (mounts functionfs, writes f_fs descriptors →
  flips configfs ready, binds UDC, forks the ffmpeg engine per session).
- `/usr/local/bin/ffmpeg-patched` = our FFmpeg `N-131120-gec563a2e06` +
  extradata patch (FFmpeg repo commit `5274abbb0f`, repo
  `/home/brj/source/FFmpeg`). Staged by `EXTRAS_PATCHED_FFMPEG=1` in
  `build/native/make-rootfs-extras.sh` (gitignored dir — provenance of the
  staged binary should be pinned down during migration; ideally becomes an APK).
- Host side: `/home/brj/source/nasjelly` @ `79f4eeb` (branch feat/usb-transcode).

### End-to-end status: GREEN
`sudo -n target/release/nasjelly usb-transcode-test --config
/tmp/opencode/nasjelly-test.toml /tmp/opencode/nasjelly-test.ts` →
`pushed 94 KiB, received 397 KiB of transcoded output in ~0.8s — OK`,
verified from cold boot on the r19 image (no live patches). Fixtures live in
PC `/tmp/opencode` (toml + 2 s testsrc `.ts`); recreate if wiped (recipe in
session logs / handoff appendix). Known-good image checksums:
`build/native/console-images/SHA256SUMS.txt`.

### Device access
- SSH: `ssh -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no
  root@172.16.42.1` over the NCM leg of the USB gadget (host NIC
  `enp0s20f0u2i2` = 172.16.42.2/24). Gadget `1d6b:0104`; fastboot serial
  `0A211FDD4001BN`.
- No scp/sftp-server binary on device yet (policy: system tools may be
  installed with `apk add` on the phone).
- Entering fastboot requires the physical hold (Vol-Down + Power ~3–5 s);
  `fastboot reboot` / ssh reboot work fine otherwise.
- `busybox syslogd` is NOT started by default; daemon `syslog(3)` output is
  lost unless you start it manually (`busybox syslogd` → `/var/log/messages`).
  Consider making this permanent in the new rootfs (logger/syslog service).

### Load-bearing fixes that MUST survive migration
1. **conf.d sourcing**: init script does `set -a; . /etc/conf.d/<svc>; set +a`
   (committed `1416d5b`). Any new service follows the same pattern.
2. **EOD race fix**: stdin closed only after `in_ring` drains
   (`input_close_pending`). Closing early truncates the source and wedges
   ffmpeg finalize forever (`wchar=0`, `__futex_wait`).
3. **ffs stall guards** (kernel 7.3.0-next pathology): epfile reads/writes can
   park inside `ffs_epfile_io` despite `O_NONBLOCK`, and ops larger than the
   UDC's posted requests (~4 KiB class) NEVER complete. Daemon uses 4 KiB
   slices + one-shot SIGALRM park-breaker + rx cooldown + tx-before-rx poll
   order + heartbeat/ring-trace telemetry. Do not delete during porting; they
   also fixed the "service refuses to stop" pathology (`rc-service restart`
   is clean now).
4. `send_ok()` length fix (9→11 bytes) — trivial but was fatal.

### Native build recipe (project policy tooling)
```
W=build/native/tmp/tcd-sendok-fix
make -C apkbuilds/device/testing/nasjelly-tcd \
  CC="clang --target=aarch64-linux-musl --sysroot=$W/sysroot \
      -resource-dir=$W/clang-rt/usr/lib/llvm23/lib/clang/23 -rtlib=compiler-rt" \
  CFLAGS="-O2 -std=c11 -Wall -Wextra" LDFLAGS="-static -fuse-ld=lld" all
llvm-strip --strip-all apkbuilds/device/testing/nasjelly-tcd/nasjelly-tcd
```
Sysroot comes from cached `musl-dev-aarch64.apk` + `compiler-rt-aarch64.apk`
in `build/cache_distfiles/`. Rootfs staging overrides: `NASJELLY_TCD_BIN=` /
`NASJELLY_TCD_INITD=` in `make-rootfs-extras.sh`.

## Policies & constraints (user rules — binding)

- **Our own binaries**: build with native/host toolchain ONLY — no chroot, no
  pmbootstrap builds. Deploy directly over SSH for iteration; bake into images
  only when persistence demands it.
- **System tools** missing on the phone: install on the phone with `apk add`.
- Black panel accepted; screen/display work stays on `exp/console-screen`
  (out of scope here).
- Prefer remote-recoverable steps; flag anything needing physical interaction
  BEFORE doing it (fastboot entry, cable games, userdata-affecting
  repartition).
- PMOS packaging machinery may be used for OS-level operations (flashing the
  base install), distinct from the "our binaries" policy — get user approval
  at the decision point anyway.

## Phases

### Phase 0 — fact-finding (read-only; safe over existing SSH)
1. Dissect the currently-installed `boot.img` vs `vendor_boot.img` ramdisks
   (they're on the PC or dumpable via fastboot): which init actually runs as
   PID 1 today? Does the installed boot.img still contain the original pmOS
   initramfs? Is its rootfs-finding logic usable as-is?
2. Map the GPT of `/dev/sda`: partitions, sizes, fs types, labels. Can the
   sda19 ext4 mount **rw**? Free space? Where is userdata; what would a
   clean pmbootstrap-style layout look like vs. reusing what's there?
3. Inspect the sda19 rootfs contents (mount it somewhere temp): pmOS version
   (`/etc/os-release`, apk db), existing packages, sshd config, network setup,
   whether it already has openssh + a working init.
4. Inventory everything the RAM appliance provides that the disk rootfs must
   absorb: `/etc/init.d/*` + runlevel symlinks, modules-load confs, mdev hooks,
   ssh key staging, resolv/hosts, busybox applets the scripts rely on.
5. Write findings into this doc (append a "Phase 0 findings" section) before
   touching anything.

**Exit criterion:** a written answer to "can we boot the EXISTING sda19
rootfs with the EXISTING boot.img, yes/no, and what's missing."

### Phase 1 — make stock pmOS the real system
Decision point (needs user approval + possibly hands-on window):
- **Cheap path** (if Phase 0 says boot.img is intact/original pmOS): point the
  existing chain at the disk rootfs, bring up sshd + network, done.
- **Full path**: reflash base pmOS via standard pmOS flashing machinery
  (repartition implications → userdata wipe → explicit user sign-off).
Acceptance: SSH into the DISK rootfs; survives reboot; appliance services
disabled for now is fine. Keep the rescue gadget path working.

### Phase 2 — move the appliance in as a tenant
- Install onto the disk rootfs: `nasjelly-tcd` (APK preferred; scp interim
  OK), `ffmpeg-patched` (become a proper APK: `packaging` policy allows
  host-built artifacts in an APKBUILD), gadget composition package
  (device-google-redfin r16), Venus firmware/modules package.
- Wire Venus module loading via modules-load conf / tiny initd — retire
  `nasjelly-engine.sh`'s mount+wrapper sections (its modprobe role moves).
- `TCD_FFMPEG_BIN` → the installed patched path; keep the conf.d `set -a`
  pattern; consider adding a startup log of resolved engine path + version
  banner (would have made the original bug visible in line one).
- Enable runlevels; ordering deps already encode gadget→tcd sequencing.
Acceptance: host-side `usb-transcode-test` GREEN against the disk-based
appliance, verified from a cold boot.

### Phase 3 — retire the scaffolding
- Remove from the daily workflow: vendor_boot appliance packing (scripts stay
  in repo marked legacy), `/pmos` loop-mount concept, `/usr/bin/ffmpeg`
  wrapper, `NASJELLY_TCD_*` staging overrides (superseded by real packages).
- Update `HANDOFF-2026-12-30-nasjelly-transcode.md`: new dev loop, recovery
  procedure (what to reflash when), artifact locations.
- Decide (user): clean partition layout vs. living with the sda19 offset
  quirk forever.
- Optional hygiene: promote gitignored `build/native` recipes into tracked
  `scripts/` so the old flow remains reproducible for reference.

## Risks & trade-offs (accepted-by-design list)

- Recovery profile changes: storage corruption now means unbootable-until-
  reflash (vs. today's touch-storage-can't-hurt-it). Mitigation: keep a
  known-good rootfs/boot image set on the PC; document recovery in handoff.
- Boot slightly slower (mount 2.6 GB ext4 + full openrc vs bare initramfs).
- SSH-over-USB comes up a few seconds later after power-on. Same automation.
- Anything that assumed RAM-rootfs immutability (nothing should) goes away.

## Verification checklist (run at end of Phase 2 and after any change)

1. `ping 172.16.42.1` after cold boot; ssh in.
2. `rc-service nasjelly-gadget status` / `nasjelly-tcd status` → started.
3. `sha256sum /proc/$(pidof nasjelly-tcd)/exe` matches expected build.
4. `tr '\0' '\n' < /proc/$(pidof nasjelly-tcd)/environ | grep TCD_` shows the
   intended tunables (conf.d actually exported!).
5. Host: `nasjelly usb-transcode-test` → received > 0 KiB, exit 0.
6. Device log shows `transcode session finished` + `teardown: natural finish`
   (not watchdog).