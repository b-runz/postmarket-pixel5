# HEVC hardware decode on Pixel 5 (redfin) + postmarketOS — results

Status: **PROVEN** on the current standard build (H5, 2026-12-21), reproducing
the historical H3/H4 results on the rebuilt tree — and **REPRODUCED from a
clean clone** (H6, 2026-12-21): `git clone` + `git submodule update --init` +
`scripts/build-and-flash.sh` reaches USB network + SSH + HEVC decode using the
normal pmbootstrap flow (see the H6 section below and
`docs/evidence/H6/REPRODUCTION.md`).

* Device: Pixel 5 (redfin), serial 0A211FDD4001BN, running pmOS from **slot b**
  (`androidboot.slot_suffix=_b`, `docs/evidence/H5/ssh-verify.log`).
* Build: one `pmbootstrap install` run (rootfs 4Kn/GPT sector fix + AVB-signed
  boot set; `docs/evidence/H5/OUTCOME.md`, `boot-failure-rootcause.md`,
  `avb-signing-and-slot-decision.md`).
* Kernel: `7.3.0-next-20261021-00075-g6ae7be967f09` (pinned submodule @ `6ae7be967`).
* Userspace: ffmpeg 9.1 (Alpine build, gcc 15.2.0), libavformat tag
  `Lavf63.16.100` — same lib tag as the H3/H4 reference runs; `hevc_v4l2m2m`
  decoder and `libx264` encoder both present in the standard image.
* Access: unprivileged user `mainline` (groups wheel/video/netdev/plugdev),
  **no sudo used for any test**. `dmesg` is readable without sudo
  (`kernel.dmesg_restrict=0`).

## What is proven

1. **Venus HEVC decode works on the current build, usable without root.**
   `id` shows the `video` group; `v4l2-ctl --list-devices` lists
   `Qualcomm Venus video decoder` → `/dev/video0` (`qcom-venus-decoder`,
   mplane mem2mem) and `Qualcomm Venus video encoder` → `/dev/video1`.
   Device nodes are `root:video 0660`.
   Evidence: `docs/evidence/H5/00-env.txt`.

2. **Hardware decode is bit-exact vs software decode (720p30, 300 frames).**
   `ffmpeg -c:v hevc_v4l2m2m -i hevc-720p-10s.mp4 -an -pix_fmt yuv420p
   -f framemd5 -` produces a framemd5 file that is **byte-identical** (headers
   included) to the H3 software-decode reference
   (`docs/evidence/H3/sw.framemd5`) and to the H3 HW reference
   (`H3/hw-yuv420p.framemd5`); all 300 per-frame MD5s match. On the same
   device/build, the HW and SW runs are also byte-identical to each other.
   Corroborating H3 evidence: raw YUV md5 match (`H3/raw.yuv.md5`), PSNR inf /
   SSIM 1.000000 for all 300 frames (`H3/psnr.log`, `H3/ssim.log`), and the
   1080p decode-only framemd5 hw==sw (`H3/1080-hw.framemd5` ==
   `H3/1080-sw.framemd5`).
   Evidence: `docs/evidence/H5/02-framemd5-compare.txt`,
   `H5/h5-hw.framemd5`, `H5/h5-sw.framemd5`, `H5/h5-hw.stderr`.

3. **The Venus hardware is actually doing the work** (not a software fallback):
   ffmpeg reports `driver 'qcom-venus' on card 'Qualcomm Venus video decoder'
   in mplane mode`, `requesting formats: output=HEVC/none capture=NV12/yuv420p`,
   and the kernel `venus` interrupt counter (IRQ 156) reached 13984 after the
   test runs.
   Evidence: `H5/h5-hw.stderr`, `H5/h5-run60.stderr`, `H5/04-dmesg-venus.txt`.

4. **60 s 720p transcode (HW decode + libx264) reproduces the H4 numbers.**
   Same command as H4 (`-c:v hevc_v4l2m2m -i … -c:v libx264 -preset veryfast
   -crf 23 -pix_fmt yuv420p -an`): 1800/1800 frames, 3.74x realtime,
   rtime 16.046 s (H4: 16.007 s), and the output file is **byte-identical**
   (md5 `9da5ffdd9e27163a4ad875de8e66ec2a`) to the committed H4 artifact
   `docs/evidence/H4/out-60s.mp4` — i.e. the result is reproducible across
   builds.
   Evidence: `H5/h5-run60.stderr`, `H5/03-transcode-run.txt`,
   `H5/06-transcode-compare.txt`, `H5/thermal.before|after`.

5. **No Venus errors in dmesg during or after the tests.** dmesg line count
   unchanged across the runs (692 → 692). The only codec-related lines are
   boot-time and pre-existing — the identical messages appear in the H3 dmesg
   (`H3/dmesg-after-decode.txt` lines 405, 480):
   * `qcom-venus aa00000.video-codec: VenusLow : error reading F/W version`
     (non-fatal; decode works regardless — proven above),
   * udevd coldplug `v4l2-mem2mem.ko.zst error=No such file or directory`
     (module is built into the kernel, not a `.ko` file).
   Evidence: `H5/04-dmesg-venus.txt`.

6. **Nothing special was needed beyond the standard image.** No packages were
   missing (ffmpeg, v4l2-utils ship in the image), so no on-device apk
   installs and no package-dependency fixes were required. Test media were
   copied from `docs/evidence/H3/` into `/home/mainline/h5/` as runtime data
   (sha256-verified, `H5/05-media-checksums.txt`); the rootfs image was not
   touched.

## Numbers

| Test | Metric | H3/H4 reference | H5 (current build) |
|------|--------|-----------------|--------------------|
| 720p 10 s decode, HW (`hevc_v4l2m2m`) | frames / speed / rtime | 300 / 8.16x / 1.226 s | 300 / 8.08x / 1.238 s |
| 720p 10 s decode, SW (native hevc) | frames / speed / rtime | 300 / 6.84x / 1.461 s | 300 / 6.88x / 1.453 s |
| HW vs SW framemd5 | 300-frame MD5s | identical (H3) | identical (byte-identical files) |
| 60 s transcode HW decode + libx264 veryfast crf 23 | frames | 1800/1800 (H4) | 1800/1800 |
| ″ | speed / rtime | 3.74x / 16.007 s (H4) | 3.74x / 16.046 s |
| ″ | utime / stime / maxrss | 90.843 s / 2.492 s / 266108 KiB | 91.673 s / 2.683 s / 264716 KiB |
| ″ | output md5 | `9da5ffdd…ec2a` | `9da5ffdd…ec2a` (byte-identical) |
| Thermal (video-thermal zone) | before → after transcode | — | 34.6 °C → 42.9 °C (no throttling) |
| Venus interrupts (IRQ 156) | after tests | — | 13984 |

## Evidence index

* `docs/evidence/H6/` — **clean-clone reproduction record**:
  `REPRODUCTION.md` (flow, commits, recorded values vs H5, quirks),
  `PHASE2-RESULTS.md` (checks table), `build-and-flash.log` (the successful
  run), `image-sha256.txt`/`avb-sha256.txt` (flashed images + UUID/AVB
  cross-checks), `boot-verify.txt`, `00-env.txt` … `06-transcode-compare.txt`
  + `h6-*`/`thermal.*` raw outputs
* `docs/evidence/H5/PHASE2-RESULTS.md` — Phase 2 summary (checks table)
* `docs/evidence/H5/00-env.txt` … `06-transcode-compare.txt` — env, runs,
  comparisons, dmesg, checksums (see PHASE2-RESULTS.md for the list)
* `docs/evidence/H5/h5-*.framemd5`, `h5-*.stderr`, `h5-run60.stderr`,
  `thermal.before|after` — raw outputs
* `docs/evidence/H3/` — reference framemd5s (`sw.framemd5`,
  `hw-yuv420p.framemd5`, `1080-*.framemd5`), PSNR/SSIM logs, test media
  (`hevc-720p-10s.mp4`, `hevc-720p-60s.mp4`, `hevc-1080p-5s.mp4`)
* `docs/evidence/H4/` — transcode reference (`run60.sh`, `run60.stderr`,
  `out-60s.mp4` byte-identical to the H5 output)
* `docs/evidence/H5/OUTCOME.md`, `boot-failure-rootcause.md`,
  `avb-signing-and-slot-decision.md`, `ssh-verify.log` — how the device got
  into this state (Phase 1)

## Caveats / not tested

* **Content tested:** HEVC **Main, 8-bit, 4:2:0** only. Full verification
  (decode + transcode) at **720p30**; **1080p30 decode-only** was proven in H3
  (framemd5 hw==sw). Main10, 4:2:2, 4:4:4 and 4K are **untested** — do not
  assume they work.
* **Encode path untested:** `/dev/video1` (`qcom-venus-encoder`) exists but no
  HEVC encode test was run.
* The boot-time dmesg note `VenusLow : error reading F/W version` is
  pre-existing (also in H3) and non-fatal; it was not investigated further.
* Test media and outputs live under `/home/mainline/h5/` (H5) and
  `/home/mainline/h6/` (H6) on the device — runtime data, wiped by any
  reinstall; the repo evidence is the durable copy.
* **A/B slot confirmation quirk (H6):** pmOS does not confirm slot boots on
  this device; after a reboot of a never-confirmed slot, ABL marks the slot
  unbootable and drops to fastboot. Recovery = reflash the signed boot set +
  `set_active b` + `reboot` (verified). The flash flow is unaffected (it
  flashes and boots in one pass). Details: `docs/evidence/H6/REPRODUCTION.md`.
* The H5 transcode output blob was not duplicated into `docs/evidence/H5/`
  because it is byte-identical (md5) to the committed `H4/out-60s.mp4`; the
  run is deterministic and re-runnable.
* Reproducing this state from a clean clone also requires the Phase 1 AVB step
  (`scripts/avb-sign.sh` + flashing the slot-b boot set and vbmeta_b, per
  `avb-signing-and-slot-decision.md`) — see Phase 4 below.

## H6 — clean-clone reproduction (2026-12-21): REPRODUCED

From a clean clone (`/home/brj/pmos-work/clean-clone`): `git submodule
update --init` (kernel @ `6ae7be967` from the restored bare repo at the
`.gitmodules` url) + `AVB_KEY=… scripts/build-and-flash.sh` — the documented
normal flow (pmbootstrap init/build/install + flasher, plus the AVB signing
step) — reached **USB network + SSH + HEVC decode**. Full record:
`docs/evidence/H6/REPRODUCTION.md`; Phase 2 checks:
`docs/evidence/H6/PHASE2-RESULTS.md`.

Recorded values vs H5 (task item 4) — **all match** (extracted from the H6
kernel apk built from source in the chroot + the booted device):

| Value | H5 | H6 | Match |
|---|---|---|---|
| kernel release | `7.3.0-next-20261021-00075-g6ae7be967f09` | same | YES |
| DTB sha256 | `c6bf3511…21da9` (77526 B) | same | YES |
| module count | 1734 | 1734 | YES |
| vmlinuz text_offset (offset 8, decompressed) | `00 00 08 00 00 00 00 00` | same | YES |
| vmlinuz lz4 frame magic | `04 22 4d 18` | same | YES |

Phase 2 on the H6 build: HW framemd5 **byte-identical** to the H3 reference
(300/300 frame MD5s; HW==SW on this build); 60 s transcode **1800/1800**
frames at **3.74x**, output md5 `9da5ffdd…ec2a` **byte-identical to the
committed H4 artifact**; no new dmesg lines / no Venus errors during the
tests; Venus IRQ counter 13766. (Compressed vmlinuz size differs from H5 —
different build environment; not a content gate, per the plan.)

## Phase 4 status — DONE (H6, 2026-12-21)

All five Phase 4 items from `plan/finish-plan.md` (plus what H5 Phase 1-2
surfaced) are complete:

1. **Standard kernel build** — `linux-google-redfin` builds from source in
   the chroot; no `--envkernel`/`/mnt/linux`. (At H6 time the source came
   from the submodule mirror at `/mnt/pmbootstrap/git/redfin-linux.git`,
   pinned commit git-verified; the local bare repo
   `/home/brj/source/pixel-pmos/redfin-linux` was the restored `.gitmodules`
   url then.) Since then the kernel has a real remote —
   `https://github.com/b-runz/mainline-redfin-kernel.git` (branch `redfin`,
   pinned `6ae7be967`) — and the APKBUILD's standard source is the pinned
   commit as a GitHub tarball; `MODE=mirror` keeps the bare-mirror path as
   the offline fallback (README "Build modes").
2. **kconfigcheck infra** — `apkbuilds/kconfigcheck.toml` (verbatim upstream,
   one documented arch-typo fix) + `kconfig-generic.toml` (empty placeholder;
   only read for `pmb:generic-kernel` packages) → `pmbootstrap flasher
   flash_kernel`/`flash_rootfs` work (used for the H6 flash).
3. **PMB_CHANNELS_CFG** — required on this tree (`apkbuilds/` has no git
   remote); exported by `scripts/build-and-flash.sh` and documented (README).
4. **AVB + slot-b flash in the documented flow** — `scripts/build-and-flash.sh`
   integrates `scripts/avb-sign.sh` (key via `$AVB_KEY`, never copied),
   flashes slot b via the pmbootstrap flasher (+ raw fastboot for the signed
   vbmeta), `set_active b`, boots.
5. **Clean clone → … → SSH, values recorded, Phase 2 repeated** — done;
   matching content values = reproduced (tables above).

## Kernel re-pin (2026-12-21) — release-string reference update

The kernel was re-pinned from `6ae7be967` (the original pin, never pushed to
the GitHub remote; preserved locally as the submodule's `redfin-original`
branch) to the pushed `redfin` tip `1afdfe0ab03e5c4251186bb0f47ff861a5a9dd02`,
which is **content-identical** (same tree `66791e65…`, empty diff) but
SHA-diverged (no merge-base — the local recovery clone was shallow). Recorded
per owner decision:

- **Kernel release-string git suffix changes: `g6ae7be967f09` →
  `g1afdfe0ab03e`** (`setlocalversion` emits the first 12 SHA chars; the
  owner's note abbreviated it `g1afdfe0ab03`). The new git-based reference
  release string is `7.3.0-next-20261021-00075-g1afdfe0ab03e`. The values
  above (`…-g6ae7be967f09`) are the H5/H6-era ones and recorded the old pin —
  they stay **as-is** (historical evidence is not rewritten).
- **The clean-mode tarball build carries no git suffix** (`7.3.0-next-20261021`):
  GitHub tarballs contain no `.git`. That is a property of tarball builds, not
  a content difference.
- **Content gates unchanged** (identical tree): DTB sha256
  `c6bf3511db79f04c2c4a82c86528daf2bf1c9643c9bd9bf6e2aa7b1b12a21da9` (77526 B),
  module count 1734 (`.ko.zst`), vmlinuz text_offset `00 00 08 00 00 00 00 00`,
  lz4 frame magic `04 22 4d 18`.
- See README "Kernel re-pin" for the full record, and
  `docs/evidence/H6/RE-PIN-ADDENDUM.md` for the note alongside the H6 evidence.
