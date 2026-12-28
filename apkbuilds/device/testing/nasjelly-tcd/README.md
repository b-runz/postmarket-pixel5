# nasjelly-tcd — USB hardware-transcode daemon (Pixel 5 / redfin appliance)

Device-side daemon for the nasjelly USB hardware-transcoding feature
(spec: nasjelly repo `docs/plan-libusb-android-transcoding.md` §6.2 + §11.3 D3;
host side: `src/usb_dev.rs` + shared framing crate `proto/`, both DONE/frozen).

Ships: `/usr/bin/nasjelly-tcd`, `/etc/init.d/nasjelly-tcd`,
`/etc/conf.d/nasjelly-tcd`. Companion gadget script: `nasjelly-gadget.sh` in
the **device-google-redfin** package (D4).

## Language decision: C (not Rust) — evidence

The spec prefers Rust ("vendored proto crate = natural fit"), and it was tried
for real before falling back, per the task's timebox clause:

- Installed `rust` + `cargo` + `rust-src` (1.100.1-r0, frozen v3.25 feed) into
  `chroot_native` as a virtual package, then reverted cleanly afterwards
  (`toolchain-pin.sh check`: ALL PINNED COMPONENTS MATCH before and after).
- Plain cross attempt: `rustc --target aarch64-unknown-linux-musl` →
  `error[E0463]: can't find crate for std` — Alpine ships **stable** rustc with
  std only for its own triple, and there is no rustup to add targets. The feed
  contains **no** `rust-std-*` packages for any foreign target.
- `rustc -Z build-std=...` (even with `RUSTC_BOOTSTRAP=1`) → `unknown unstable
  option: build-std`: it is a **cargo**-level feature; the cargo `-Z build-std`
  route would additionally require nightly-gated cargo, compiling all of std
  from source on 4 cores, an offline-vendored `bytes` crate (frozen feed has no
  crates.io), a cross-linker config — **plus the same aarch64 musl sysroot the
  C path needs anyway**.

That is precisely the "pinned chroot fights cross-cargo setup" case the plan
provides a C escape hatch for. The C implementation here hand-rolls the frame
format, and byte-compatibility with the host crate is *proven*, not assumed:
vectors encoded by the real `nasjelly-tc-proto` crate (STAT golden bytes, an
adversarial mixed stream exercising resync + unknown-type skip-and-count, and a
64 KiB boundary frame) decode identically under `nj_wire.c` with
ASan+UBSan clean. See "Interop verification" below.

## Frozen wire format v1 (constants attestation)

All integers **BIG-ENDIAN**. Source of truth: `proto/src/frame.rs`,
`codec.rs`, `flow.rs` (host repo). Implemented by `nj_wire.[ch]`; verified
byte-for-byte against vectors produced by the host crate itself.

| Constant | Value | Notes |
|---|---|---|
| MAGIC | `0x4E 0x4A` ("NJ") | bytes 0..2 |
| VERSION | `1` | byte 2; anything else rejected |
| HEADER_LEN | `14` | magic(2)+ver(1)+type(1)+flags(2)+seq(4)+len(4) |
| MAX_PAYLOAD | `65536` (64 KiB) | larger `len` rejected without waiting for payload |
| flags | MUST be `0` | nonzero rejected (v1 reserves all bits) |
| seq | u32 BE, per ordered flow, +1/frame, wraps mod 2^32 | each direction runs its OWN encoder starting at 0; device→host flow is independent |
| CTRL_REQ | `0x01` host→device | JSON (provisional schema below) |
| CTRL_RESP | `0x02` device→host | JSON `{"ok":bool,"error":string?}` |
| DATA_IN | `0x03` host→device | raw source bytes |
| DATA_OUT | `0x04` device→host | raw transcoded bytes |
| STAT | `0x05` device→host | EXACTLY 4 bytes: free_input_bytes u32 BE |
| EVENT | `0x06` either | JSON, opaque in v1 |
| SEEK | `0x07` host→device | reserved; accepted-and-logged in v1 (suggests `{"pos":u64}`) |
| FLUSH | `0x08` either | empty; drops QUEUED INPUT only |
| EOD | `0x09` either | empty; host after last DATA_IN, device after last DATA_OUT |
| decoder flood guard | `4 MiB` buffered | discard buffer, report once (mirrors `codec::MAX_BUFFERED`) |

Decoder semantics mirrored from `codec.rs`: structural malformation
(bad magic/version/flags/oversized len) → resync to next magic (counted);
well-framed frames with a type outside the frozen set → skipped by validated
length + counted (never resync inside a payload); no input path panics
(fuzz-shaped tests in the host crate informed the C test vectors).

Daemon behaviours the host depends on (gate G3):

- **STAT cadence**: pthread ticker every `TCD_TICK_MS` (default **15 ms**;
  contract ~5–20 ms). The host sends NO DATA_IN before the first STAT, so one
  is also emitted immediately at link-up.
- **STAT values REPLACE the ledger**: every tick advertises the TRUE current
  free bytes of the input ring (ground truth; never incremental).
- **FLUSH/EOD honoured**; **CTRL open answered** with `{"ok":true}` or
  `{"ok":false,"error":"..."}`.
- Output backpressure mirrors credit discipline: when the tx queue saturates,
  ffmpeg stdout stops being drained → the encoder blocks on its pipe.

## Provisional control-plane & capability schemas (TODO(H3))

CTRL_REQ (from host `usb_dev.rs` `CodecProfile`, provisional):

```json
{"cmd":"open","path":"/share/Download/…mkv",
 "profile":{"video":"hevc","width":1920,"height":800,"fps":24,
            "video_bitrate_kbps":9700,"audio_codec":"aac","audio_channels":6}}
```

Commands handled: `open`, `close`, `ping`, `caps`. Malformed JSON (or missing
`cmd`) → `{"ok":false,"error":"malformed request"}` (defensive, never fatal).
Unknown cmd → `{"ok":false,"error":"unsupported cmd '…'"}`. `open` while busy
→ `{"ok":false,"error":"busy"}` (single session v1).

Capability JSON (schema `nasjelly-tcd/caps@0.1`, **provisional — TODO(H3)**;
emitted at startup as an EVENT frame, on `{"cmd":"caps"}`, and written to
`/run/nasjelly-tcd-caps.json`):

```json
{
  "schema": "nasjelly-tcd/caps@0.1",
  "daemon": {"name":"nasjelly-tcd","version":"0.1.0","proto_version":1},
  "mode": "transcode",
  "transport": {"interface_class":255,
                "vid_pid_policy":"gadget-default (D1 may pin 0x1234:0x0001)",
                "bulk_max_packet":{"fs":64,"hs":512,"ss":1024}},
  "profiles": {
    "decode":[{"codec":"h264","engine":"v4l2m2m","device":"/dev/video0"},
              {"codec":"hevc","engine":"v4l2m2m","device":"/dev/video0","note":"Main10 TBD @G2"}],
    "encode":[{"codec":"h264","engine":"v4l2m2m","device":"/dev/video1","note":"profiles/levels TBD @G2 (venus-enc untested)"}],
    "audio_decode":["aac","ac3","mp3","opus","flac","vorbis"],
    "audio_encode":["aac"],
    "audio_note":"DTS/DTS-HD not decodable by Alpine ffmpeg builds -> always re-encode to AAC (spec 11.7)"
  },
  "limits": {"max_width":1920,"max_height":1080,"max_fps":30,
             "max_video_bitrate_kbps":8000,"max_sessions":1,
             "input_ring_bytes":8388608,"stat_tick_ms":15},
  "features": {"echo_mode":true,"seek":false,"flush":true,"zlp_auto_append":false},
  "notes":"values PROVISIONAL pending D2 encoder proof + G1 speed evidence; schema TODO(H3)"
}
```

Clamping policy (provisional, logged): width≤1920, height≤1080, fps≤30,
bitrate≤8000 kbps; default bitrate 4000 kbps; audio defaults to AAC/2ch unless
the profile says `none`/`off`. Real negotiation lands with H3.

EVENT payloads used in v1 (opaque per contract): `{"event":"capabilities",…}`,
`{"event":"session","state":"started|finished|stalled|engine_error",…}`.

## FunctionFS findings (kernel recon @ 1afdfe0ab) — how the daemon reaches the endpoints

Verified against `drivers/usb/gadget/function/f_fs.c`,
`Documentation/usb/functionfs.rst`, `functionfs-desc.rst` and
`include/uapi/linux/usb/functionfs.h` in this tree:

1. **Redfin enables the configfs path, not legacy**: kernel config has
   `CONFIG_USB_F_FS=y`, `CONFIG_USB_LIBCOMPOSITE=y`, `CONFIG_USB_CONFIGFS=y`,
   `CONFIG_USB_CONFIGFS_F_FS=y`, `CONFIG_CONFIGFS_FS=y` (all built-in) while
   `# CONFIG_USB_FUNCTIONFS is not set` (legacy g_ffs.ko absent).
2. **Mount source == configfs instance name**: `mkdir functions/ffs.tc`
   registers an `ffs_dev` named `tc`; the daemon's
   `mount("functionfs", <mnt>, "functionfs", 0, "tc")` ACQUIRES it by name
   (`ffs_fs_get_tree` → `kstrdup(fc->source)` → `ffs_acquire_dev`). Unknown
   name → `-ENOENT`; double mount → `-EBUSY`. The mount provides `ep0`.
3. **Descriptor protocol via ep0** (unchanged from the classic API): write the
   v2 descriptors blob in ONE write (`head.length` must equal the write size;
   layout `magic LE32=3 | length | flags(FS|HS|SS) | fs_count | hs_count |
   ss_count | sections` — counts read only for flag bits 0..2, no eventfd/os
   fields when those flags are clear), then the strings blob (empty, 16 B).
   The strings write creates the endpoint files and flips configfs `ready`
   (`desc_ready` via `ffs_ready()`).
4. **Endpoint file naming**: WITHOUT `FUNCTIONFS_VIRTUAL_ADDR` files are named
   by declaration index — `ep%u`: our bulk OUT (addr 0x01, declared first)
   becomes **ep1** (daemon READs host data), bulk IN (addr 0x82, second)
   becomes **ep2** (daemon WRITEs to host). With the flag they'd be hex-address
   names (`ep01`/`ep82`). We declare neither RW_PROXY nor VIRTUAL_ADDR, but
   all paths are runtime-configurable (`TCD_EP_*`) with autodiscovery +
   candidate logging, so D1 can pin whatever the spike observes without code
   changes.
5. **Bind gating**: `ffs_do_functionfs_bind` returns `-ENODEV` unless
   `desc_ready` — the composite binds only once every linked function is
   ready. Hence: `nasjelly-gadget.sh` leaves the UDC unbound; THIS daemon
   writes descriptors and then binds (`echo <udc> > <gadget>/UDC`, discovered
   from `/sys/class/udc`, single write of `"name\n"`).
6. **Lifecycle**: closing ALL functionfs files disables the function
   (`ffs_data_closed`), so ep0 is kept open permanently and polled for events
   (`BIND/UNBIND/ENABLE/DISABLE/SETUP/SUSPEND/RESUME`, 12-byte records). Clean
   shutdown unmounts → host observes a clean disconnect (the G5 failover
   trigger). Daemon restarts handle stale mounts (detect via
   `/proc/self/mounts`, lazy-detach, remount).
7. **ioctls available in THIS tree**: `FUNCTIONFS_FIFO_STATUS _IO('g',1)`,
   `FIFO_FLUSH _IO('g',2)`, `CLEAR_HALT _IO('g',3)`, `INTERFACE_REVMAP`
   (128), `ENDPOINT_REVMAP` (129), `ENDPOINT_DESC` (130), DMABUF (131–133).
   Used: `CLEAR_HALT` on write errors/halts.

### ZLP note (why STAT cadence matters beyond credits)

This tree has **no ZLP-enable ioctl** (the newest docs mention one; the uapi
header and f_fs.c here do not implement it). A bulk-IN transfer whose length is
an exact multiple of wMaxPacketSize therefore has no natural terminator, and a
libusb reader can park until its timeout. Our 15 ms STAT frames (18 bytes,
short packets) double as terminators for such stalls, and the host reader
treats timeouts as "keep polling" — so worst case a stalled read recovers within
one tick instead of hanging. Recorded here so G3 results can be interpreted; if
bring-up shows pathological latency, revisit (e.g. pad frames to avoid exact
multiples, or upstream the ZLP ioctl).

## Boot sequencing & the "g-tc" resolution (single-UDC reality)

Spec D4 says "create `g-tc` bound alongside the existing rndis gadget". A phone
has ONE peripheral-mode UDC (dwc3), and one UDC binds ONE gadget: two
independently-bound gadgets (`g1` rndis, `g-tc` ffs) cannot coexist. The
physically correct composition — exactly what `serial-console.sh` already does
proven for `acm.gs0` — is adding the `ffs.tc` FUNCTION to the EXISTING
composite gadget next to `rndis.usb0` (brief re-enumeration when rebinding;
Linux hosts match RNDIS by class, unaffected):

1. `nasjelly-gadget.service` (boot, oneshot, rootfs-only — NEVER touches
   initramfs/rescue files): configfs check → find `g*` → unbind UDC →
   `mkdir functions/ffs.tc` (idempotent) → symlink into `configs/c*` →
   leave UDC UNBOUND → log candidates → exit 0.
2. `nasjelly-tcd.service` (`need nasjelly-gadget`): wait for
   `functions/ffs.tc` → mount functionfs `tc` → write descriptors+strings
   (ready=1, ep1/ep2 appear) → bind UDC → STAT ticker + protocol loop.
   Order races self-heal (patient wait + retrying setup).

**Self-disable fallback** (incident f5a80b3 follow-up): if daemon bring-up
fails 10 times in a row it does NOT sit there holding the composite hostage —
a configfs composite cannot bind while ANY linked function is not ready
(`-ENODEV` from `ffs_do_functionfs_bind`), which is exactly how r14 lost the
rescue rndis link. On final failure the daemon tears itself out: close ep
files → lazy-detach the functionfs mount → unlink `ffs.tc` from every
`configs/c*` → `rmdir functions/ffs.tc` → rebind the UDC when it is currently
unbound, so the remaining composite (rescue rndis) enumerates again → syslog
`EVENT self-disable: …`. Recovery is then a manual `rc-service nasjelly-tcd
start` once the cause is fixed. Shutdown on SIGTERM never self-disables (the
function stays composed; only FAILED bring-up unwinds).

Naming note (bug fix, pkgrel 2): the configfs instance DIRECTORY is
`functions/ffs.<suffix>` while the functionfs MOUNT SOURCE is the bare
`<suffix>` (`mkdir functions/ffs.tc` registers `ffs_dev` "tc"). The daemon
previously probed `functions/<suffix>` and could therefore never see the
function `nasjelly-gadget.sh` created — discovery/ready checks now use
`functions/ffs.<suffix>` everywhere; the mount source stays `TCD_FUNC_NAME`.

VID/PID: left at the gadget defaults for now; if D1 pins `0x1234:0x0001`
(host default discovery values), set them on the gadget directory in
`nasjelly-gadget.sh` (documented there + noted in caps JSON
`vid_pid_policy`). bDeviceClass stays whatever the composite uses; OUR
interface carries class `0xFF` (vendor-specific) from the descriptor blob.

## D1 open questions (for the on-device spike; daemon adapts via config, never code)

- Actual UDC name under `/sys/class/udc/*` for redfin dwc3 (autodiscovery logs
  every candidate; pin via `TCD_UDC` if >1 exists).
- Whether typec orientation/hotplug affects enumeration timing (rebind window
  vs usb0 DHCP lease: expect one brief network bounce when the gadget service
  re-enumerates; confirm unudhcpd recovers).
- Real ep node visibility/ordering (expect `ep0/ep1/ep2` under the daemon's
  mount dir; override via `TCD_EP_CTL/TCD_EP_OUT/TCD_EP_IN` if different).
- Final VID/PID policy (gadget defaults vs `0x1234:0x0001`).
- SuperSpeed negotiation (Pixel 5 is USB 3.1 Gen1): record `lsusb -t`; our
  descriptors declare FS/HS/SS MPS 64/512/1024.
- ep0 SETUP-event traffic on a vendor interface with no vendor control
  requests in v1 (informational logging only so far).
- Gate G1 throughput through f_fs bulk (target >30 MB/s each direction).

## Engine model & teardown mapping

`--transcode` spawns (PROVISIONAL template, tuned at D2/G2):

```
ffmpeg -hide_banner -loglevel warning [-f <TCD_INPUT_FMT=mpegts>] -i pipe:0 \
       -c:v h264_v4l2m2m -b:v <kbps>k [-s WxH] [-r fps] \
       [-c:a aac -ac N | -an] -f matroska pipe:1
```

Matroska on the stdout pipe (streamable; MP4's end-of-file moov is wrong for a
live pipe). MKV sources may need `TCD_INPUT_FMT=matroska` + probing hints via
`TCD_EXTRA_ARGS`. stderr is pumped into the journal (`ffmpeg:` lines).
Host EOD → stdin closed → ffmpeg finalizes → stdout EOF → output ring drains →
our EOD (same tx FIFO ⇒ ordered after queued DATA_OUT). Engine crash before
host EOD → EVENT + abort (host falls back per H4). Watchdog stall →
EVENT + teardown.

The engine sits behind `nj_engine_ops` (start/feed/drain/eof/finish_input/
stop/ctx_free): M3+'s hand-rolled V4L2 request-API pipeline slots in beside
the ffmpeg shim. Spec's "teardown via fd close / VIDIOC_REQBUFS reset" maps to
fd-close + TERM/KILL for a subprocess engine (closing the pipes kills ffmpeg);
REQBUFS-style buffer resets become relevant only for the in-process V4L2 engine.

## Priv-drop decision (spec D3: "decide at implementation")

**Runs as root in this skeleton.** Rationale: the daemon must (a) manage
configfs/functionfs (mount, descriptor writes, UDC bind), (b) keep the ep fds
open for its lifetime, and (c) let the ffmpeg child reach Venus
(`/dev/video*` is root:video 0660). Root makes (a)–(c) trivially correct; a
priv-drop adds failure modes that cannot be validated before hardware bring-up.
Future hardening (tracked, not implemented): after setup, drop to a dedicated
`nasjelly` user in the `video` group (setgid/setuid AFTER all fds are open —
fds survive the drop; ffmpeg inherits group access). Documented in the initd
header too.

## Build notes

- `options="!check !archcheck !tracedeps pmb:cross-native"` (repo/kernel
  precedent). `$CC` exported by pmbootstrap for cross-native points at a
  nonexistent `aarch64-*-gcc`; the APKBUILD drives pinned **clang23/lld23**
  explicitly (same philosophy as the kernel APKBUILD's `LLVM=1`).
- Two runtime-provider apks are vendored as checksummed `source=` entries from
  the frozen feed's own aarch64 repo and extracted in `prepare()`:
  - `musl-dev-1.2.6-r7.apk` — the aarch64 musl sysroot (headers + libc.a + crt
    objects), version-identical to the pinned native musl-dev;
  - `compiler-rt-23.1.6-r0.apk` — clang's OWN aarch64-musl CRT
    (`clang_rt.crtbegin/crtend` + `libclang_rt.builtins-aarch64.a`), wired via
    `-resource-dir=<extracted> -rtlib=compiler-rt`. Without it the cross-link
    dies on missing `crtbeginT.o/-lgcc` (no cross-gcc exists in this feed);
    installing compiler-rt as a makedepend instead would risk a dependency
    conflict against the pinned clang23 holds (feed ships 23.1.6 vs pinned
    23.1.7 — empirically fine because resource dirs key on MAJOR version only,
    but vendoring keeps chroot_native untouched regardless). Re-check both on
    any deliberate toolchain bump day.
- Static musl link (`-static`, verified via ELF type/PT_INTERP checks in
  build()): hermetic appliance binary. No `-lpthread` (musl folds pthreads
  into libc).
- `!strip` + explicit `llvm-strip --strip-all` in package(): abuild's default
  stripper is the host binutils `strip`, which cannot read foreign-format ELFs;
  llvm-strip comes from the pinned llvm23-linker-tools core toolchain.
- Interop verification performed host-side (out of tree): vectors generated by
  the REAL `nasjelly-tc-proto` crate decode identically through `nj_wire.c`
  under ASan+UBSan; plus golden-byte unit vectors (types, BE encodings, wrap,
  rejection rules, byte-at-a-time reassembly, flood guard, payload bounds).

## Modes & quick reference

```sh
# gate-G3 loopback (no ffmpeg needed):
/usr/bin/nasjelly-tcd --echo --tick-ms 15
# production transcode (defaults come from /etc/conf.d/nasjelly-tcd):
rc-service nasjelly-tcd start
rc-service nasjelly-tcd status
# capability snapshot without a host:
cat /run/nasjelly-tcd-caps.json
```

Logging: syslog(3) tag `nasjelly-tcd` (equivalent of `logger -t nasjelly-tcd`
without forking per line) + unconditional stderr echo. Counters journaled
every 60 s during runs.
