# Dev-pass results — gadget gaps (work order: DEV-PASS-2026-12-31-gadget-gaps.md)

Executed 2026-12-31 from the dev PC with the phone on USB. Phone found in
**fastboot** (`18d1:4ee0`); rebooted into normal OS (slot b, retry-count 1).
Final running appliance binary: `nasjelly-tcd` **b390ae386f0ca437…** (static
aarch64-musl, clang cross recipe, stripped). Host test binary rebuilt from
`~/source/nasjelly` with the R8 change (93/93 tests green).

## Item outcomes

### F1 — input format hard-forced to mpegts — FIXED (option a: magic sniff)

Engine spawn deferred to first buffered input; per-session sniff before
spawn: EBML `1A 45 DF A3` → `matroska`, 0x47 sync at packet starts 0/188/376
→ `mpegts`, inconclusive (EOD < window, or no magic in first 64 KiB) →
`cfg.input_fmt` fallback (legacy behaviour). Open now answers before the
engine exists; a missing engine stays a clean synchronous CTRL refusal
(`access(X_OK)` check kept). Log signature: `input sniff: N bytes buffered ->
-f <fmt> (<reason>); spawning engine`.

Evidence (device log, final build):
- `.ts` fixture: `-f mpegts (0x47 sync cadence)` — 48 KiB in / 420 KiB out.
- `.mkv` twin: `-f matroska (EBML magic)` — **34 KiB in / 420 KiB out**
  (campaign baseline for MKV full-path was 0 bytes).
- GL1 DTS synth (feeder-remuxed to TS): `-f mpegts (0x47 sync cadence)`.

In-pass bug caught and fixed: first implementation had
`SNIFF_TS_LEN = 3*188 = 564` against a 512-byte peek buffer — the TS branch
was unreachable and TS inputs passed only via the fallback (which defaults to
mpegts, masking the bug). Threshold corrected to `2*188+1 = 377`; explicit
sync-cadence matches confirmed afterwards.

### F2 — stale hardcoded caps `audio_decode` — FIXED (enumeration)

`caps_enum_audio_decoders()` runs `<ffmpeg_bin> -hide_banner -decoders` once
at startup; audio-flagged decoder names populate caps `audio_decode` (JSON,
no trailing comma). Fallback literal ( historic six + `dts`/`dca`) when the
engine is missing/unparsable. `dca` additionally advertises the `dts` alias
because host gating matches MediaInfo-style names (`usb_ctrl::decodes_audio`;
ffmpeg calls DTS "dca"). Stale `audio_note` replaced; ff_start comment block
corrected (the pinned ffmpeg-patched DOES decode DTS — campaign row H-c).

Resulting caps: **226 decoders**, valid JSON (3825 B), includes dts, dca,
aac, ac3, mp3, opus, flac, vorbis, eac3, truehd. Buffers resized en route
(peek buf 64 KiB vs measured 27.5 KB output; `audio_decode_json` 8 KiB;
`CAPS_JSON_MAX` 12 KiB). Caps diff vs the 2026-12-31 shape: only the intended
`audio_decode`/`audio_note` deltas (+ mode/version/policy fields unchanged
except vid_pid_policy — see F6).

### F3 — open_source path timeout — CONTRACT DECIDED + documented; device innocent

Answer to the work order's question: **the path never touches the phone
filesystem** — `handle_open` extracts it for the journal only; bytes always
arrive as DATA_IN on bulk-OUT; the engine never sees it. Contract decided:
**ignore the path entirely** (bytes come over USB), documented in a header
comment on `handle_open`; path journaled truncated (`%.120s`). Every open
gets a CTRL_RESP within milliseconds (ok/busy/clean-refusal), so a
source-path-shaped timeout cannot originate from the daemon.

Empirical check from the PC: relative-path open of an existing fixture
behaves identically to absolute (48/420 KiB, rc=0); nonexistent paths never
reach the appliance through the debug harness (local `is_file` gate, exit 1).
The campaign's exit-3 observation therefore came from a different entry point
(playback API has no is_file gate) or was transient — either way the device
side cannot produce it. No device behaviour change beyond documentation.

### F4 — link-instability markers — device-side verification + R8 lever applied

Phone was found in fastboot (state predates this pass), then cold-rebooted:
the 2026-12-31 ~13:15 window's device-side state is unrecoverable (no
persistent syslog; fresh boot). Everything observable since is clean: daemon
never restarted spontaneously (single etimes run), no function re-inits
outside deliberate restarts, no stall/overrun/degraded events, park-guard
episodes are the documented idle-SIGALRM behaviour only.

**Bonus finding (appliance observability):** the log sink itself failed partway
through the window — `/usr/sbin/logread` is a custom reader for **logbookd**
(in-memory SQLite, `-r` reduced-write mode; DB checkpoints only on USR1/exit,
so stale mtime is normal). logbookd stopped ingesting from `/dev/log` at
13:36:42 device time while staying alive — all afternoon tcd logging was
blind. Fixed by `rc-service logbookd restart` (re-bound `/dev/log`; logread
flowing again). Also cleaned up: a wedged `syslog` service (crashed, stale
pidfile) was zapped/stopped — it was never on the working log path
(logbookd owns `/dev/log`); image cleanup candidate: drop/disable it to avoid
the bind-order race. Correlation worth noting for the campaign: the ingest
failure began in the same period as the NAS-side -121 burst.

R8 lever APPLIED (pre-authorized condition met): host `TransferParams` gains
`write_slice` (default **4 KiB**, mirroring daemon `RXBUF_SZ`); `Session::write`
chunks DATA_IN at `min(write_slice, MAX_PAYLOAD)` and flushes at most one
slice per URB (`write_slice ≥ URB_BATCH_MAX` restores full §4.2 coalescing).
Two pre-existing tests updated honestly (coalescing test now raises the slice
explicitly; starvation test asserts the real invariant — delivered bytes ≤
advertised ring, never overrun — instead of an artifact-zero that the old
batching accidentally produced). New test pins the default discipline.
All regression runs below executed under 4 KiB slicing: no throughput concern
(48 KiB/420 KiB/0.9 s baseline matched; 2.8 MiB run: 5013 KiB out / 6.4 s).

### F5 — echo mode / GN2 evidence — RECORDED (after fixing echo itself)

Discovery: the G3 loopback data path **was never implemented** — header,
usage text and caps advertise `DATA_IN -> DATA_OUT passthrough`, but nothing
copied in_ring → out_ring in echo mode (engine never spawns there). Echo
sessions took input and returned nothing (first run: pushed 48 KiB, received
0, 30 s harness timeout). Implemented `echo_pump()` (verbatim copy under the
same backpressure discipline) + fixed the EOD ordering race
(`echo_maybe_finish` now requires **out_ring empty too**, else the tx-FIFO
EOD could overtake unframed tail bytes).

GN2 run (TCD_MODE=echo, conf.d): **pushed 48 KiB / received 48 KiB / 0.1 s**,
device log `echo session opened` → `EOD from host` → `echo: EOD sent to host
(rx=15 tx=16)`, zero stall/overrun/degraded events in-window (the two grep
hits were the sudo command line and the startup banner's `stall=30000ms`
parameter). Mode restored to `transcode` afterwards (conf.d + restart,
verified by the transcode rows below).

### F6 — D1 VID/PID pin — LANDED AT SOURCE LEVEL (live re-enumeration deferred)

- `device-google-redfin/deviceinfo`: idVendor/idProduct → `0x1234`/`0x0001`
  (takes effect in shipped images at the next production build).
- `nasjelly-gadget.sh`: new step 2b pins the pair at every boot (idempotent,
  unbinds first if needed; script left unbound for tcd as designed). Staged
  to the running phone (`/usr/lib/device-google-redfin/`, syntax-checked on
  device) — **applies at next boot/gadget restart**.
- tcd caps `vid_pid_policy` string updated to the pinned state.
- Host templates updated per the work order: `deploy/qnap/nasjelly.toml`
  candidates → `["1234:0001", "1d6b:0104"]` (pinned first, default listed
  during transition); `nasjelly.example.toml` comment refreshed. Test config
  `/tmp/opencode/nasjelly-test.toml` carries both.

Deliberately NOT done: live composite re-enumeration mid-session. This is a
remote-only pass; changing the running identity risks losing the NCM/SSH path
with no hands-on recovery. The pin is cosmetic for discovery (candidates
carry both IDs — campaign R7) and lands cleanly at the next reboot/reflash.

### F7 — tier-2 readiness — checks pass; V4L2-active proof captured

- `/dev/video0` + `/dev/video1` present; venus_enc/venus_dec/v4l2_mem2mem
  loaded ✓ (also checked at §1 battery).
- Engine spawn signature logged every run: `engine started: pid …,
  input-fmt=…, target=h264_v4l2m2m 4000kbps, WxH@fps, audio=…` ✓.
- **Out-of-band V4L2 proof**: during a 2.8 MiB full-transcode run, the engine
  process (`ffmpeg-patched`) held exactly one `/dev/video*` fd across six
  consecutive 300 ms polls (~1.8 s of encoder activity) ✓.
- Re-encoded (not copy) output: proxy evidence this pass — 34 KiB source →
  420 KiB served output at the 4000 kbps target (a `-c:v copy` run yields
  ≈ input size), plus the h264_v4l2m2m engine signature above. Direct
  ffprobe-of-served-artifact belongs to the §6.3 playback-API row (pending
  H3 whole-file streaming); noted, not blocking.
- Caps note discrepancy observed (not fixed, informational): caps lists
  encode device `/dev/video1` / decode `/dev/video0`, while the plan's device
  facts say video0=encoder — ffmpeg selects by name (`h264_v4l2m2m`), so
  nothing breaks, but the strings deserve a sanity pass at G2.

## Regression matrix (final state, binary b390ae38)

| # | Row | Result |
|---|-----|--------|
| 1 | Caps shape | `mode=transcode`, daemon nasjelly-tcd 0.2.0 proto=v1, encode=[h264], audio_enc=[aac,ac3]; audio_decode enumerated (226, intended delta); vid_pid_policy=pinned (F6); valid JSON |
| 2 | Fixture control (TS) | rc=0 — 48 KiB in / 420 KiB out / 0.9 s (baseline match, under R8 4 KiB slicing) |
| 3 | GL1 audio-only DTS→AC3 5.1 | rc=0 — output ffprobes `ac3/48000/6ch` |
| 4 | F1 regression | `.mkv` twin > 0 (420 KiB out, EBML match); `.ts` green (sync match) |
| 5 | Session lifecycle | every run: `transcode session finished` + `teardown: natural finish`; zero watchdog teardowns; three+ consecutive runs with max_sessions=1 — no leak |
| 6 | F5 echo (GN2) | recorded above; mode restored to transcode |

Battery R5: qcom-qg battery 99%, Charging. Master-plan checks #3/#4: running
exe sha tracked每 rebuild; conf.d TCD_* exported into the daemon environ ✓.

## Files changed (owner commits as they see fit)

postmarket-pixel5 (uncommitted on top of 08b99ec):
- `apkbuilds/device/testing/nasjelly-tcd/nasjelly-tcd.c` — F1 sniff + deferred
  spawn; F2 enumeration; F3 contract comment; F5 echo_pump + EOD-order fix;
  F6 policy string. Version string left at 0.2.0 per the work order's caps
  matrix — owner may want a bump at commit time.
- `apkbuilds/device/testing/nasjelly-tcd/nasjelly-tcd.confd` — TCD_INPUT_FMT
  comment now describes fallback semantics.
- `apkbuilds/device/testing/device-google-redfin/nasjelly-gadget.sh` — F6
  step 2b pin + header policy rewrite.
- `apkbuilds/device/testing/device-google-redfin/deviceinfo` — F6 pin.
- `docs/DEV-PASS-2026-12-31-gadget-gaps-RESULTS.md` — this file.

nasjelly (host repo):
- `src/usb_dev.rs` — R8 `write_slice` knob + slice-disciplined `Session::write`.
- `src/usb_dev/tests.rs` — two tests updated for R8 semantics + one new pin.
- `src/usb_backend.rs` — struct literal field.
- `deploy/qnap/nasjelly.toml`, `nasjelly.example.toml` — F6 candidates/comment.

## Recommended follow-ups (not done this pass)

1. Live-pin verification: reboot the phone once (gadget.sh step 2b applies),
   confirm host sees `1234:0001`, run one fixture row, then retire the
   1d6b:0104 candidate when convenient.
2. Production pipeline rerun so deviceinfo/deviceinfo-level changes ship
   (two-track policy: scp'd binaries are never the deliverable).
3. logbookd: investigate the 13:36:42 ingest death (same window as the
   campaign's -121 burst); consider supervising it, and resolving the
   syslog-vs-logbookd `/dev/log` bind-order overlap in the image.
4. caps encode/decode device-string sanity pass at G2 (F7 note).
5. Host `write_slice` could surface as a `[usb_device]` config knob later
   (kept usb_dev.rs-local per the work order's "small additive change").