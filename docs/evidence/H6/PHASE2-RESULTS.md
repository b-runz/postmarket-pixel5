# H6 Phase 2 — HEVC hardware decode verification (2026-12-21 ~11:20 CET)

**RESULT: PASS.** On the clean-clone build (slot b, kernel
`7.3.0-next-20261021-00075-g6ae7be967f09`, booted from the H6 flash),
hardware HEVC decode (Venus, `hevc_v4l2m2m`) works as unprivileged user
`mainline` (video group, no sudo), is bit-exact vs the H3 software-decode
reference, and the 60 s transcode reproduces the H4 numbers and output
byte-for-byte. Full write-up: `docs/HEVC-RESULTS.md`; reproduction record:
`REPRODUCTION.md`.

## Checks and outcomes

| # | Check | Outcome | Evidence |
|---|-------|---------|----------|
| 1 | `id` shows `video` group; no sudo needed | PASS — groups: wheel(10), video(27), netdev(28), plugdev(102), mainline(10000) | `00-env.txt` |
| 2 | `v4l2-ctl --list-devices` lists Venus nodes | PASS — decoder `/dev/video0` (qcom-venus, mplane mem2mem, Driver version 7.3.0), encoder `/dev/video1`; nodes root:video 0660 | `00-env.txt` |
| 3 | HW framemd5 == H3 SW reference framemd5 | PASS — byte-identical (incl. headers, md5 `79f21c9d...`); also == H3 `hw-yuv420p.framemd5` (data) and == H6 device SW run; 300/300 frame MD5s | `02-framemd5-compare.txt`, `h6-hw.framemd5`, `h6-sw.framemd5` |
| 4 | 60 s 720p transcode HW decode + libx264 | PASS — 1800/1800 frames, 3.74x realtime, rtime 16.035 s; output md5 == H4 `out-60s.mp4` (`9da5ffdd...`) | `h6-run60.stderr`, `03-transcode-run.txt`, `06-transcode-compare.txt` |
| 5 | dmesg Venus errors | PASS — no new dmesg lines during/after tests (689 before == 689 after); only pre-existing boot-time notes (identical messages in H3/H5 dmesg): `VenusLow : error reading F/W version`, boot-time DSI clk warning | `04-dmesg-venus.txt` |

## Environment facts

- Device: Pixel 5 (redfin), serial 0A211FDD4001BN, pmOS from **slot b**
  (`androidboot.slot_suffix=_b`, `androidboot.vbmeta.digest` = the H6 signed
  vbmeta — see `boot-verify.txt`, `image-sha256.txt`).
- ffmpeg 9.1 (Alpine edge), libavformat tag `Lavf63.16.100` — same lib tag
  as the H3/H4/H5 reference runs; `hevc_v4l2m2m` decoder + `libx264`
  encoder present in the standard image.
- **No packages were missing**: no on-device apk installs, no
  package-dependency fixes. Test media copied from `docs/evidence/H3/` to
  `/home/mainline/h6/` (sha256-verified, `05-media-checksums.txt`); the
  rootfs image was not touched.
- Venus actually used: IRQ "venus" counter 13766 after the runs.
- Thermal (video-thermal): 31.9 °C → 38.9 °C across the transcode (no
  throttling) — `thermal.before|after`, `06-transcode-compare.txt`.

## Files in this directory (Phase 2)

- `00-env.txt` — id, v4l2-ctl list/info, device nodes, ffmpeg version
- `01-framemd5-run.txt` — the two framemd5 runs (exit codes, sizes, md5s)
- `02-framemd5-compare.txt` — H6 HW vs H3 references vs H6 SW comparisons
- `03-transcode-run.txt` — 60 s transcode run log (exit, dmesg counts, md5)
- `04-dmesg-venus.txt` — post-test dmesg Venus grep + interrupts + thermal
- `05-media-checksums.txt` — host vs device sha256 of test media
- `06-transcode-compare.txt` — H6 vs H4 numbers table
- `h6-hw.framemd5`, `h6-hw.stderr` — HW decode (hevc_v4l2m2m) 10 s clip
- `h6-sw.framemd5`, `h6-sw.stderr` — SW decode (native hevc) same clip
- `h6-run60.stderr` — 60 s transcode full ffmpeg log (incl. -benchmark)
- `thermal.before`, `thermal.after` — thermal zone snapshots around it
- `boot-verify.txt`, `image-sha256.txt`, `avb-sha256.txt`,
  `build-and-flash.log`, `REPRODUCTION.md` — build/flash/boot record
