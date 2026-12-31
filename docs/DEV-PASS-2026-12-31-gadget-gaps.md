# Gadget dev-pass handoff — appliance-side gaps from the TS-119 campaign (2026-12-31)

Draft handoff for the next dev pass, run with the phone plugged into the dev
PC (this machine). Custody: `PLAN-2026-12-31-normal-os.md` remains the device
SSOT; this file is the work order derived from the NAS-side campaign
(`nasjelly/docs/plan-nas-ts119-usb-link.md` §9). Owner commits as they see fit.

## 0. State in one paragraph

The appliance control plane is GREEN and tier-1 is demonstrated end-to-end:
caps fetch (`nasjelly-tcd 0.2.0`, `proto=v1`, `mode=transcode`,
`encode=[h264]`, `audio_enc=[aac,ac3]`), session lifecycle (open/finish/EOD/
close) disciplined, master-plan fixture control matched (48 KiB in / 420 KiB
out / 0.8 s), and the real-movie tier-1 audio offload (DTS→AC3 5.1) served
two attributed segments through the playback API from the TS-119. Services
auto-started after a cold reboot unattended. What remains is listed below —
none of it blocks tier-1, several block specific campaign rows.

## 1. First commands once the phone is on this PC

```sh
ping -c 3 172.16.42.1                      # USB-network path (Phase 1 acceptance route)
ssh mainline@172.16.42.1
rc-service nasjelly-gadget status && rc-service nasjelly-tcd status
pidof nasjelly-tcd && ps -o pid,etimes,cmd $(pidof nasjelly-tcd)   # etimes vs the
                                                                 # 2026-12-31 ~13:15 window (F4)
sha256sum /proc/$(pidof nasjelly-tcd)/exe                            # master-plan check #3
tr '\0' '\n' < /proc/$(pidof nasjelly-tcd)/environ | grep TCD_       # check #4 (conf.d exported?)
cat /sys/class/power_supply/battery/capacity /sys/class/power_supply/battery/status  # R5 charge
ls -l /dev/video*; lsmod | grep -i venus                             # tier-2 readiness (F7)
```

Locate the tcd log sink on-device (`logread | grep -i nasjelly`, `/var/log/*`,
engine stderr forwarding) and record the exact retrieval command — every item
below needs it as evidence. Known tunables surface (nasjelly-tcd.c):
`TCD_MODE`, `TCD_INPUT_FMT`, `TCD_FFMPEG_BIN`, `TCD_TICK_MS`, `TCD_RING_MIB`,
`TCD_STALL_TIMEOUT_MS`, `TCD_FUNC_NAME`, `TCD_EP_OUT/IN`, `TCD_MOUNT_POINT`,
`TCD_EXTRA_ARGS`, `TCD_OPTS` (initd passthrough; CLI beats env).

## 2. Findings → source map (what to implement)

All paths relative to `apkbuilds/device/testing/` unless stated.

### F1 — Input format hard-forced to `mpegts` (blocks MKV full-path control)

Symptom: feeding Matroska bytes (real movie OR the fixture remuxed to `.mkv`)
opens fine and accepts pushes but returns **0 bytes**; MPEG-TS input of the
same content is green. Mechanism is plain in the source: the engine is spawned
as `ffmpeg … -f <cfg.input_fmt> -i pipe:0` with `input_fmt` defaulting to
`"mpegts"`:

- `nasjelly-tcd/nasjelly-tcd.c:151` — `input_fmt` field ("ffmpeg -f for pipe:0 (default mpegts)")
- `:164` — default `"mpegts"`; `:256` — `TCD_INPUT_FMT` env; `:296` — `--input-fmt` CLI; `:1170` — argv insertion
- `:56` — skeleton note already flags "MKV probesize … gated on the D2 encoder proof"

Options (decide in-pass):
(a) **Recommended**: magic-sniff the first bytes reaching `in_ring` before
    spawning the engine — EBML `\x1A\x45\xDF\xA3` → `matroska`, periodic
    `0x47` sync cadence → `mpegts` — per session, ~20 lines of C, no protocol
    change, both containers then work.
(b) Drop `-f` and let ffmpeg probe (needs probesize tuning; was D2-gated; riskier).
(c) Contract route: production feeds are all `-f mpegts` by construction
    (tier-1 slices, harness audio feeder); declare raw-container full-path
    feeding out of scope and pre-mux on the host instead. NOTE: campaign row
    H-d ("full file") is blocked host-side anyway until H3 whole-file
    streaming lands (PUSH_CAP=8 MiB), so (c) defers rather than resolves.

### F2 — caps `audio_decode` list hardcoded and stale vs the pinned engine

`nasjelly-tcd.c:535` emits a fixed literal
`["aac","ac3","mp3","opus","flac","vorbis"]`, and the engine-comment block
(~`:1120`) still claims "DTS et al. undecodable on Alpine ffmpeg builds".
Both are wrong for the deployed `/usr/local/bin/ffmpeg-patched`
(N-131120-gec563a2e06): the 2026-12-31 H-c row **decoded DTS→encoded AC3 5.1
live**. Downstream this list is trusted by host-side gating
(`usb_ctrl::negotiate`, matrix decisions) — today's ladder happened to gate on
encoders only, but a stale decoder list can mis-route other sources.
Fix preference: enumerate the engine's real decoders once at startup
(`ffmpeg-patched -decoders`, parse codec names) instead of any new literal, so
caps can't drift again; cheap fallback = add `dts`/`dca` to the literal to
match the pinned build. Verify caps diff after: only the intended delta.

### F3 — `open_source` with an unresolvable source path times out instead of refusing cleanly

Observed host-side: relative/nonexistent SOURCE path → CTRL timeout
(`appliance refused the source: timed out waiting for the appliance`, exit 3);
absolute path → normal flow. Question for `handle_open`: does the path ever
touch the phone filesystem (stat/probe/engine arg)? Decide the contract —
either ignore the path entirely (bytes come over USB) or validate and answer
with a clean CTRL error — and make the timeout impossible for this class.

### F4 — Transient link-instability markers (verify device-side innocence)

During a mixed-load window on 2026-12-31 (~13:15 NAS-local) the NAS kernel
logged a burst of `usb_submit_urb returned -121` (EOVERFLOW), one
`did not claim interface 2` event, and the server's cached connection took an
ENODEV read failure; dedicated tier-1 runs afterwards were clean (no
recurrence, no stall/degraded spam). NAS dmesg showed **no** disconnect /
re-enumeration inside that window. On-phone checks: tcd `etimes` vs the
window (restart?), gadget/tcd log entries for function re-inits around it,
any engine crash/respawn. Background: the tcd header (~`:60-64`) documents
the ZLP-absent kernel + STAT-cadence-as-boundary design — relevant reading if
the device side looks clean. If device side is clean, the pre-authorized next
lever is campaign risk R8: mirror the daemon's ≤4 KiB slice discipline
host-side (Session::write currently splits ≤64 KiB; `TransferParams` has no
size knob yet — small additive change in `nasjelly/src/usb_dev.rs`).

### F5 — Echo mode for the formal GN2/G3 credit-flow record

`TCD_MODE=echo` (`nasjelly-tcd.c:237`; caps already advertise `echo=true`).
Procedure: set in `/etc/conf.d/nasjelly-tcd` → `rc-service nasjelly-tcd
restart` → run the G3 loopback / short-window check from the host → confirm
"no overrun, no stall, no park-breaker spam" → restore `transcode` mode and
restart. Record the run as the GN2 gate evidence on this kernel.

### F6 — D1 VID/PID pin (optional, whenever convenient)

Still gadget-default `1d6b:0104`: `device-google-redfin/deviceinfo:27-28`
carry `deviceinfo_usb_idVendor/idProduct`, and `nasjelly-gadget.sh:26-29`
documents the surgical runtime override to `0x1234:0x0001`. Host config
`candidates` carry both IDs during the transition (campaign R7) — pinning is
cosmetic for discovery but closes D1. If pinned: update the candidates
comment in the NAS config template.

### F7 — Tier-2 readiness checks (before the §6.3 full-transcode row)

- `/dev/video*` present, Venus modules loaded (`modules-load-venus.conf`).
- Engine spawn log signature: `engine started: pid …, input-fmt=…,
  target=h264_v4l2m2m …kbps, WxH@fps, audio=…` (nasjelly-tcd.c `ff_start`).
- During a tier-2 run: encoded-frame counter climbing / `/dev/video0` held
  (find the holder via `/proc/*/fd`) — the out-of-band V4L2-active proof the
  campaign row demands.
- Served segments ffprobe as re-encoded h264 (not copy).

## 3. Dev-loop mechanics from this PC

- **tcd triage rebuild** (master-plan recipe; release form stays aports):
  ```sh
  cd ~/source/postmarket-pixel5
  W=build/native/tmp/<fix-name>
  make -C apkbuilds/device/testing/nasjelly-tcd \
    CC="clang --target=aarch64-linux-musl --sysroot=$W/sysroot \
        -resource-dir=$W/clang-rt/usr/lib/llvm23/lib/clang/23 -rtlib=compiler-rt" \
    CFLAGS="-O2 -std=c11 -Wall -Wextra" LDFLAGS="-static -fuse-ld=lld" all
  llvm-strip --strip-all apkbuilds/device/testing/nasjelly-tcd/nasjelly-tcd
  # push:  scp nasjelly-tcd mainline@172.16.42.1:/usr/bin/nasjelly-tcd.new
  #        ssh … 'mv … && rc-service nasjelly-tcd restart'
  ```
  Sysroot bits come from cached `musl-dev-aarch64.apk` +
  `compiler-rt-aarch64.apk` in `build/cache_distfiles/`.
- **Gadget script/init changes**: `device-google-redfin/nasjelly-gadget.{sh,initd}`,
  `deviceinfo` → push + `rc-service nasjelly-gadget restart`. WARNING: the
  composite re-inits = USB re-enumeration. When the phone goes back to the
  NAS afterwards, just re-run the NAS `start.sh` — it resolves the new
  minor dynamically (fixed 2026-12-31; the old Dev#=minor recipe is dead).
- **Host test binary**: `cargo build --release` in `~/source/nasjelly`
  (x86_64; default features include the vendored-libusb usb stack, compiles
  natively) → `target/release/nasjelly usb-transcode-test …`. Config: the
  master-plan `nasjelly-test.toml` pattern with local paths. `max_sessions=1`
  per daemon — never run the NAS-side server harness concurrently while
  testing from the PC.
- **Local test assets without the NAS**:
  - 2 s h264/aac MPEG-TS fixture: master-plan lavfi recipe (testsrc+sine →
    libx264+aac → mpegts).
  - MKV twin for F1 regressions: `ffmpeg -i fixture.ts -c copy fixture.mkv`.
  - DTS-5.1 excerpt (GL1/tier-1 vectors): extract from the NAS movie
    (`ssh nas '/share/HDA_DATA/nasjelly/bin/ffmpeg-static -ss 300 -t 60 -map
    0:a:1 -c copy -f mpegts /tmp/excerpt.ts'` ≈ 11 MB → scp back), or
    synthesize locally — verified 2026-12-31 on this PC (encoder name is
    `dca`, codec `dts`; experimental):
    ```sh
    ffmpeg -v error -f lavfi -i "sine=frequency=100:duration=3" \
      -ac 6 -c:a dca -strict experimental -ar 48000 dtsynth.mka -y
    # ffprobe: stream,dts,48000,6 ✓
    ```
    Good enough as a decode-stress vector; the harness GL1 feeder remuxes any
    readable source container to `-f mpegts` itself.

## 4. Regression matrix after EVERY device change

1. Caps shape: `mode=transcode daemon=nasjelly-tcd 0.2.0 proto=v1 …
   encode=[h264] audio_enc=[aac,ac3]` plus only intended deltas (F2 changes
   `audio_decode`).
2. Fixture control (TS): rc=0, received > 0 (2026-12-31 baseline: 48 KiB in /
   420 KiB out / 0.8 s; master-plan known-good class: 94/397/0.8).
3. Audio-only GL1 (ac3, 6 ch, window 60) on a DTS source: rc=0, output
   ffprobes `ac3/48000/6ch`. Caveat printed by the harness itself: host
   `PUSH_CAP`=8 MiB truncates a 60 s × 1536 kbps feed to ~43 s effective
   (both accountings printed); whole-file rows stay blocked until H3
   regardless of device state.
4. F1 regression (once implemented): the `.mkv` twin of the fixture yields
   > 0 bytes on full-path, and the `.ts` fixture stays green.
5. Session lifecycle in device logs: `transcode session finished` +
   `teardown: natural finish` (never watchdog); consecutive runs show no
   leaked session (max_sessions=1 makes a leak an immediate "busy" refusal).
6. F5 echo check only when formally scheduling GN2.

## 5. Verified-good — do not re-litigate

Connect/claim/config + caps request&push; open/finish/EOD/close discipline
(the load-bearing EOD-race fix holds); STAT/credit flow under sustained
windows (13 s H-c run + two-window tier-1 playback run, zero stall/overrun
messages); cold-boot autostart of gadget+tcd (observed 2026-12-31); tier-1
`video:"copy"` branch (r7) with pre-spawn audio-target validation; fragmented
Matroska output contract on pipe:1 (host repack consumes verbatim); device
identity strings + HS-480 enumeration behind the Alcor hub.