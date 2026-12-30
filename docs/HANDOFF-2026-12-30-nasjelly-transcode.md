# Handoff — NASJelly transcode appliance (2026-12-30)

Session is paused for debugging in a fresh session. This file records the exact
state; no further flashing or debugging was done after the host USB test hit
`EBUSY`.

## TL;DR

- The phone boots the persistent appliance image from slot b: SSH, Venus engine,
  patched FFmpeg, `nasjelly-tcd` r3, and the ACM+NCM+ffs.tc composite all work.
- The appliance-shaped transcode test passes: mpegts -> `h264_v4l2m2m` ->
  Matroska, `PIPE_EXIT=0`, 97,264-byte MKV, H.264 High 640x480 30 fps.
- Current blocker is host-side: `nasjelly usb-transcode-test` connects to the
  gadget but fails with `USB I/O error: Resource busy` because
  `src/usb_dev.rs` calls `set_active_configuration()` on the already-active
  composite. A fix is written but **not built or tested** (cargo build was
  interrupted).
- A newer image with the `nasjelly-gadget` oneshot fix (device package r16) is
  built but **not flashed**. The running image is the r15-based appliance image;
  its gadget service reports `crashed` even though the gadget is functional.
- User accepts the black panel; screen work stays on `exp/console-screen`.

## Repositories and branch names

| Repo | Current branch | HEAD | Working-tree state |
|---|---|---|---|
| `/home/brj/source/postmarket-pixel5` | `feat/usb-transcode` | `b2b185733d56746b7d648ebf765e28b079ff1f97` | Uncommitted appliance changes (below) |
| `/home/brj/source/p5-console-screen` (worktree) | `exp/console-screen` | `968987f7bf371f091747baa5ef5eadd389d3e424` | Clean; screen/refgen work + evidence |
| `/home/brj/source/FFmpeg` | `master` | `ec563a2e06fe10fb36363e34d01a81616dc0de4f` | Uncommitted V4L2 M2M extradata patch in 3 files |
| `/home/brj/source/nasjelly` | `feat/usb-transcode` | `b37960bfb178cb3be622f6b806e1afacae7c925b` | Uncommitted `src/usb_dev.rs` EBUSY fix |
| `kernel/linux` submodule | `redfin` | `1afdfe0ab03e5c4251186bb0f47ff861a5a9dd02` | No kernel changes; untracked `push.sh` only |

Final product branch names to use/announce:

- `postmarket-pixel5`: **`feat/usb-transcode`** — final NASJelly transcode
  appliance source and image recipe.
- `postmarket-pixel5`: **`feat/console-screen`** — create from
  `exp/console-screen` (squash/rewrite, do not merge the `exp/` branch directly)
  if the black-panel/screen support is included in the final image.
- `FFmpeg`: **`fix/v4l2-m2m-extradata`** — create from `master` for the three
  modified files.
- `nasjelly`: **`feat/usb-transcode`** — host-side USB transport fix.
- Kernel: **`redfin`** at `1afdfe0ab` (no new kernel branch).

## Device state (verified over SSH)

- Pixel 5 redfin, serial `0A211FDD4001BN`, slot b active, unlocked, AVB orange.
- SSH: `root@172.16.42.1` (host `172.16.42.2/24`). Dropbear regenerates its
  host key each ramdisk boot, so use `UserKnownHostsFile=/dev/null` or accept
  the new fingerprint.
- Running image (r15-based appliance, flashed 2026-12-30 21:06):
  - `vendor_boot.img` sha256
    `1cbd3119dce9a364a00fc7e9198d1f036d760c483c57bbaff11bdd286e1d8c74`
  - `vbmeta.img` sha256
    `63d3ec0b348fba378dc9e6dece4d6963fcba1a0bdfe86db551a08054973f974e`
  - rootfs sha256
    `3721b94ac52fea7303e68351e223edce73917ee46ba82e7a1f3c756af400e9bf`
- Services on the running image:
  - `nasjelly-tcd`: started (pid file `/run/nasjelly-tcd.pid`)
  - `nasjelly-engine`: started
  - `screen-display`: started
  - `nasjelly-gadget`: **crashed** (r15 initd bug; functionally the gadget is
    composed and bound anyway)
- Gadget: `UDC=a600000.usb`, functions `acm.usb0 ffs.tc ncm.usb0`, config links
  `acm.usb0 ffs.tc ncm.usb0`; host sees `1d6b:0104`.
- Persistent paths: `/usr/local/bin/ffmpeg-patched` (sha256
  `74f8492acc48604be2de77a90a86a81a16eb016e47e45e2387dae0d299237b21`),
  `/usr/bin/nasjelly-tcd` (r3), `/usr/local/bin/nasjelly-engine.sh`,
  `/etc/conf.d/nasjelly-tcd` with
  `TCD_FFMPEG_BIN="/usr/local/bin/ffmpeg-patched"`.
- `/dev/video0` encoder, `/dev/video1` decoder; `ffmpeg-patched` reports
  `N-131120-gec563a2e06`.
- Panel goes black; user explicitly accepted this. No further screen/PHY work
  is needed for the appliance.
- Slot b has previously shown `androidboot.slot_successful=no` and
  `slot_retry_count=0`; if a future boot falls back to slot a, re-run
  `fastboot set_active b` before flashing/rebooting.

## Built but NOT flashed (pending image)

`build/native/console-images/` currently contains the r16-based appliance image:

- `vendor_boot.img` sha256
  `7b18735b2f5b6fcd5b0017b1df11409601974ff9306ac23a8f57da69e442883f`
- `vbmeta.img` sha256
  `16817956ec8cf57f178793a1e4e06e944090774d9aeb61bdec424368aecf8e18`
- rootfs `build/native/p5work/rootfs.cpio.lz4` sha256
  `325c8cbb62f5c8e0097ebacfff9a4487767bd33adc1e4fc37c63169a3a89927a`
  (38,519,107 bytes)

This image adds `device-google-redfin` r16 (proper oneshot
`nasjelly-gadget.initd`), `nasjelly-tcd` r3, patched FFmpeg, screen modules
(20-module closure including refgen), and boot-enabled gadget/tcd. It has not
been flashed yet.

Built APKs:

- `build/packages/edge/aarch64/nasjelly-tcd-0.1.0-r3.apk`
- `build/packages/edge/aarch64/device-google-redfin-1-r16.apk`

## Source changes not yet committed

### `postmarket-pixel5` (`feat/usb-transcode`)

- `apkbuilds/device/testing/nasjelly-tcd/nasjelly-tcd.c`:
  endpoint descriptor type `0x05`, `ffs.<suffix>` discovery, functionfs
  `mount(name, path, "functionfs", 0, NULL)`, `-pix_fmt nv12`.
- `apkbuilds/device/testing/nasjelly-tcd/APKBUILD`: `pkgrel=3`,
  `makedepends="clang lld llvm23"`, versioned `llvm-strip`, refreshed
  `sha512sums`.
- `apkbuilds/device/testing/device-google-redfin/nasjelly-gadget.initd`:
  converted from foreground `command=` to a real `start()` oneshot.
- `apkbuilds/device/testing/device-google-redfin/APKBUILD`: `pkgrel=16`,
  refreshed `sha512sums`.
- Pre-existing/unrelated modified files also present: `configs/pmbootstrap.cfg`,
  `opencode.json`; untracked `docs/caching-strategy.md`,
  `plan/native-cross-plan.md`, `plan/prompt-phone-test.md`,
  `plan/userdata-nasjelly-dtsac3-plan.md`, `scripts/native-cross-build.sh`.
  Do not accidentally commit these as part of the appliance change.

### `FFmpeg` (`master`)

- `fftools/ffmpeg_enc.c`
- `libavcodec/v4l2_m2m_enc.c`
- `libavformat/matroskaenc.c`
- Patch copy: `postmarket-pixel5/build/native/v4l2-m2m-enc-extradata.patch`
- Built binary: `postmarket-pixel5/build/native/src/ffmpeg-build/ffmpeg`

### `nasjelly` (`feat/usb-transcode`)

- `src/usb_dev.rs`: skip `set_active_configuration()` when the composite is
  already on the desired configuration (fixes `EBUSY`).
- **The release binary is stale**: `target/release/nasjelly` is from 20:22,
  before the 21:08 source edit. `cargo build --release` was interrupted and
  must be rerun.

## Evidence and logs

Under `postmarket-pixel5/build/native/logs/`:

- `r11-tcd-r3-build.txt`, `r11-device-r16-build.txt` — APK builds
- `r11-appliance-rootfs.txt`, `r11-appliance-images.txt` — image build/verify
- `r11-appliance-flash.txt` — first flash attempt (vendor_boot send failed),
  then successful retry of both partitions
- `r12-appliance-verify.txt` — services, gadget, ffmpeg, video nodes
- `r12-transcode-test.txt` — `PIPE_EXIT=0`, 97,264-byte MKV
- `r12-nasjelly-usb-test.txt` — host test: candidate found, connected, then
  `EBUSY` (pre-fix)
- `r12-nasjelly-build.txt` — interrupted cargo build
- Screen evidence: `r1`-`r10` logs and
  `docs/journal/2026-12-30-screen-console.md` on `exp/console-screen`

## Resume steps

1. In `/home/brj/source/nasjelly`: review `src/usb_dev.rs`, run
   `cargo build --release`, then rerun:
   `sudo target/release/nasjelly usb-transcode-test --config /tmp/opencode/nasjelly-test.toml /tmp/opencode/nasjelly-test.ts`
   (config uses VID/PID `0x1d6b:0x0104`; source is a 2 s H.264/AAC mpegts).
2. If the host test passes, flash the pending r16 image:
   `fastboot flash vendor_boot_b build/native/console-images/vendor_boot.img`,
   `fastboot flash vbmeta_b build/native/console-images/vbmeta.img`,
   `fastboot set_active b`, `fastboot reboot`. Verify
   `nasjelly-gadget` now reports `started`, SSH returns, and rerun both the
   appliance-shaped ffmpeg test and the host USB test.
3. Commit the source changes on the final branches listed above. Create the
   FFmpeg branch and, if screen support ships, a clean `feat/console-screen`
   from the exp work. Promote the ignored `build/native` recipes/patches into
   tracked `scripts/`/`patches/` before calling the product reproducible.
4. Decide whether to pin gadget VID/PID to the nasjelly defaults
   `0x1234:0x0001` or keep documenting the `0x1d6b:0x0104` override.

## Build notes

- Use **`/usr/bin/pmbootstrap` (3.13.0)**. `~/.local/bin/pmbootstrap` is 3.10
  and refuses the existing work directory (version 9 vs 8).
- Checksum/build commands used:
  `PMB_CHANNELS_CFG=configs/channels.cfg /usr/bin/pmbootstrap -c configs/pmbootstrap.cfg checksum <pkg>`
  and `... build --lax <pkg>`.
- Final rootfs build env:
  `EXTRAS_NO_FFMPEG=1 EXTRAS_PATCHED_FFMPEG=1 EXTRAS_SCREEN=1`
  with `EXTRAS_MANUAL` unset (enables gadget/tcd). `EXTRAS_NO_FFMPEG=1` skips
  the pmOS ffmpeg closure; the patched static-ish binary is staged separately.
- `build/` is gitignored. The current image recipe lives in
  `build/native/make-rootfs-extras.sh`; it is not yet a tracked deliverable.

## Session result 2026-12-30/31 — END-TO-END GREEN

`nasjelly usb-transcode-test` passes against the flashed appliance:
`pushed 94 KiB, received 397 KiB of transcoded output in ~0.8s — OK`, verified
from a cold boot with no live patches. Bugs found and fixed on the way:

**Host (nasjelly repo)**
- `usb_dev.rs`: skip `set_active_configuration()` when the composite is already
  at the target config (re-setting on a bound composite returns EBUSY).
- Harness ordering: `drop(session)` before the output drain fire-and-forgets the
  CTRL close, killing ffmpeg mid-flush; now waits for natural completion, then
  awaits a graceful `close()` before exit (stops device-side session leaks that
  made the next open refuse `busy`).

**Device daemon (`nasjelly-tcd.c`)**
- `send_ok()` shipped a hardcoded 9-byte length for an 11-byte JSON ack — every
  successful CTRL response was malformed on the host.
- **EOD race (the engine hang):** `NJ_TEOD` closed ffmpeg's stdin immediately
  while `in_ring` still held unfed bytes; the feed loop is gated on
  `input_closed`, so the source was truncated and ffmpeg's finalize wedged
  (`rchar` complete, `wchar=0`, `__futex_wait`). Close is now deferred until the
  ring drains (`input_close_pending`).
- **kernel ffs stall guards** (pmOS kernel 7.3.0-next): epfile reads/writes can
  park inside `ffs_epfile_io` despite `O_NONBLOCK`, and ops sized beyond the
  UDC's posted requests (~4 KiB class) never complete at all. Both endpoint I/O
  paths now use 4 KiB slices wrapped in a one-shot 500→50 ms SIGALRM that breaks
  parks with EINTR (+ rx cooldown), tx is registered before rx in the poll set,
  and a heartbeat + ring trace lets the STAT thread dump the cause if a pass
  ever exceeds 3 s. Side effect: SIGTERM responsiveness restored (the old
  "start-stop-daemon refuses to stop" was EINTR → re-enter the same parked op).
- `-b:v` suffix typo: `%llum` shipped `4000m` (≈4 bit/s) to ffmpeg; now `%lluk`.

**Packaging/init**
- **The last-mile bug:** `/etc/init.d/nasjelly-tcd` never sourced
  `/etc/conf.d/nasjelly-tcd` (this OpenRC build does not auto-export conf.d), so
  `TCD_FFMPEG_BIN` silently fell back to the default `/usr/bin/ffmpeg` chroot
  wrapper → the *distro* ffmpeg ran instead of `ffmpeg-patched` and hung at
  Venus. Init script now does `set -a; . conf.d; set +a`.
- `make-rootfs-extras.sh` gained `NASJELLY_TCD_BIN=` / `NASJELLY_TCD_INITD=`
  staging overrides (native-build policy: our binaries never via pmbootstrap).
- FFmpeg tree: V4L2 M2M extradata patch committed (encoder emits SPS/PPS with
  the first packet; harvest → NEW_EXTRADATA side data → Matroska CodecPrivate
  reservation).

Remaining per the plan: H3 packaging/seek semantics, H4 failover, and promoting
`build/native` recipes into tracked deliverables.
