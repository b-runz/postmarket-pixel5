# H5 Phase 2 — HEVC hardware decode verification (2026-12-21 ~05:57 CET)

**RESULT: PASS.** Hardware HEVC decode (Venus, `hevc_v4l2m2m`) works on the
current pmOS build (slot b), as unprivileged user `mainline` (video group,
no sudo), bit-exact vs the H3 software reference, and the 60 s transcode
reproduces the H4 numbers and output byte-for-byte. Full write-up:
`docs/HEVC-RESULTS.md`.

## Checks and outcomes

| # | Check | Outcome | Evidence |
|---|-------|---------|----------|
| 1 | `id` shows `video` group; no sudo needed | PASS — groups: wheel(10), video(27), netdev(28), plugdev(102), mainline(10000) | `00-env.txt` |
| 2 | `v4l2-ctl --list-devices` lists Venus nodes | PASS — decoder `/dev/video0` (qcom-venus-decoder), encoder `/dev/video1`; `/dev/video*` root:video 0660 | `00-env.txt` |
| 3 | HW framemd5 == SW reference framemd5 | PASS — byte-identical (incl. headers) to `H3/sw.framemd5`; also == H5 device SW run; 300/300 frame MD5s | `02-framemd5-compare.txt`, `h5-hw.framemd5`, `h5-sw.framemd5` |
| 4 | 60 s 720p transcode HW decode + libx264 | PASS — 1800/1800 frames, 3.74x realtime, rtime 16.046 s; output md5 == H4 `out-60s.mp4` | `h5-run60.stderr`, `06-transcode-compare.txt` |
| 5 | dmesg Venus errors | PASS — no new dmesg lines during/after tests (692 before == 692 after); only pre-existing boot-time notes (also in H3 dmesg): `VenusLow : error reading F/W version`, udevd v4l2-mem2mem coldplug | `04-dmesg-venus.txt` |

## Environment facts

- Device: Pixel 5 (redfin), pmOS from **slot b** (`androidboot.slot_suffix=_b`,
  see `H5/ssh-verify.log`), kernel `7.3.0-next-20261021-00075-g6ae7be967f09`.
- ffmpeg 9.1 (Alpine, gcc 15.2.0), libavformat tag Lavf63.16.100 — same lib tag
  as the H3/H4 reference runs; `hevc_v4l2m2m` decoder + `libx264` encoder present.
- **No packages were missing** (ffmpeg, v4l2-utils already in the standard
  image): no apk install on the device, no package-dep fix needed.
- Test media copied from `docs/evidence/H3/` to `/home/mainline/h5/` (runtime
  data; sha256 verified, see `05-media-checksums.txt`). No rootfs changes.
- Venus actually used: IRQ 156 "venus" counter 13984 after the run.

## Files in this directory (Phase 2)

- `00-env.txt` — id, v4l2-ctl list/info, device nodes, ffmpeg version, dmesg baseline
- `01-framemd5-run.txt` — the two framemd5 runs (exit codes, sizes, md5s)
- `02-framemd5-compare.txt` — H5 HW vs H3 SW reference vs H5 SW comparisons
- `03-transcode-run.txt` — 60 s transcode run log (exit, timestamps, size, md5)
- `04-dmesg-venus.txt` — post-test dmesg Venus/error grep + interrupt count + thermal
- `05-media-checksums.txt` — host vs device sha256 of test media
- `06-transcode-compare.txt` — H5 vs H4 numbers table
- `h5-hw.framemd5`, `h5-hw.stderr` — HW decode (hevc_v4l2m2m) 10 s clip
- `h5-sw.framemd5`, `h5-sw.stderr` — SW decode (native hevc) same clip, same build
- `h5-run60.stderr` — 60 s transcode full ffmpeg log (incl. -benchmark)
- `thermal.before`, `thermal.after` — thermal zone snapshots around the transcode