# serial.md — spec: USB serial console (A) + Wi-Fi/SSH (D), modem follow-up

Status: phases 1+2 implemented (branch `ser`, merged to master): phase 1 =
serial-console service (device pkgrel 12) + `../fastboot` `ser` wrapper;
phase 2 = `firmware-google-redfin-wlan` subpackage (board-2.bin COMMITTED
prebuilt from Alpine's linux-firmware-ath10k-20261124-r2 base +
bdwlan-redfin.bin under the PoC-proven names — exact recipe in the APKBUILD;
an initial build()-time encoder variant hit an unexplained abuild rc2 checksum
flake on the vendored script and was replaced by the deterministic artifact —
plus wlanmdsp.mbn at the qcom path) + connman(+openrc) in the boot runlevel via
the device package (pkgrel 13). Both ride in ONE image/dispatch
(the in-flight serial-only build was cancelled to get there sooner — the v2
per-artifact cache made that free). Pending: the single CI run + on-device
test lists. Phase 3 remains SPEC ONLY. Covers the two access paths for the
redfin pmOS image plus the pm-convention plan for modem bring-up.

## Build & iteration strategy (read first)

Iteration is asymmetric, so the work is split accordingly:

- **Termux (this host) — minor parts only.** File edits, `sh -n`/shellcheck on
  service scripts, YAML/workflow validation, `sha512sum` regeneration for
  aport checksums, fetching input blobs with `gh api` (firmware from
  pixel5-kernel), reading logs/artifacts with `gh run view`. Nothing large is
  compiled or packaged here; no pmbootstrap build on this host.
- **GitHub Actions — all big bins and full packaging.** Every image (kernel,
  firmware aports incl. board-2.bin build, device package, rootfs, AVB set)
  builds in `build-images.yml`. Local flashing/testing uses the resulting
  artifact via `../fastboot/fb` (slot b, only-what's-needed, as established).
- **One-shot, try-all.** A CI run costs ≥1 h (full kernel rebuild whenever the
  cache key changes; ~10–15 min on a cache hit), so we do NOT iterate through
  tight gate sequences. Instead:
  - all changes for a phase land in ONE commit and ONE dispatch;
  - CI steps for a phase's new functionality are written to COLLECT EVIDENCE
    WITHOUT FAILING the run (diagnostic steps: list installed files, dump
    gadget configfs state, `modinfo`/`ls /sys/class`, board-2.bin hash compare
    against the PoC reference, tail of dmesg-equivalents from the build log) —
    a phase run should teach us everything even if a feature misbehaves;
  - real feature validation happens on-device after the single run, against
    the phase test list; a failed test does not trigger another CI loop until
    we have diagnosed it from the collected evidence + device state (serial
    console from phase 1 makes this cheap — that's why phase 1 goes first);
  - strict gates are deferred: we accept "builds + evidence collected" as the
    CI pass condition for a phase, and treat test failures as diagnose-then-
    fix-in-next-single-run.

Cache-key situation (updated 2026-12-23, cache scheme v2): packages are now
cached in TWO per-artifact entries — a kernel entry keyed ONLY on
`linux-google-redfin/**`, and an fwdev entry keyed on the firmware+device aport
trees (workflow/cfg/scripts deliberately out of every key; manual v2→v3 bump
for deliberate global invalidation). Phase 2's firmware APKBUILD edit therefore
NO LONGER forces a kernel rebuild — it misses only the fast fwdev entry. The
one-commit/one-dispatch discipline stays (it bounds diagnosis loops), but the
"cache miss ⇒ 2.5 h" tax that motivated it is gone. Phase 1's own busting cost
was the pmbootstrap-parser workflow patch (incident log below); after that run
succeeds, further device/firmware-only edits are cache hits except the first
run under the new v2 keys (empty start).

---

## Background / constraints (measured, not assumed)

Host = unrooted Android phone running Termux (the CI/flashing host):

- `termux-usb` + Termux:API work: raw usbfs fd via `termux-usb -e/-E`
  (proven by `../fastboot/fb`, the fastboot-over-termux-usb wrapper).
- Host kernel cannot bind USB network functions: `CONFIG_USB_NET_RNDIS_HOST`
  not set in the pmOS kernel config and the host side has no netlink access
  from apps anyway (`ip link` → "Cannot bind netlink socket: Permission
  denied"; `/sys/class/net`, `/proc/net/*` unreadable). Same story for CDC-ACM
  in-kernel binding. **Conclusion: anything over USB must be a userspace
  client on the usbfs fd — exactly what `fb` already does for fastboot.**
- Host TCP/IP works fine (curl/ping to the internet succeed). So anything
  IP-based only needs the *phone* to be reachable on an IP network — not USB.

Target = Pixel 5 (redfin) running this repo's pmOS image, currently:
- gadget composed by pmbootstrap initfs from `deviceinfo_usb_network_function`
  (= `rndis.usb0`), usb0 at 172.16.42.1, `unudhcpd` in the boot runlevel.
- kernel already carries the PoC's patches incl. the pd_mapper fix that lets
  the modem power domain start the WLAN PD (pixel5-kernel kernel commit B).

Non-goals: no root on either side; no changes to the pmbootstrap fork if a
rootfs-side solution works; USB/RNDIS path stays as-is (additive changes only);
no personal EFS/IMEI material committed to this repo.

---

## Phase 1 — CDC-ACM serial console (option A)

Goal: a login shell on the phone over the existing USB cable, from Termux,
with no host kernel driver and no root.

Build split: ALL of the image change is small files (service units, APKBUILD
edit) — but the image itself builds on GH. Local work ends at
`sh -n`-clean files + regenerated checksums + one dispatch. Kernel is ready:
`CONFIG_USB_CONFIGFS_ACM=y`; the ACM function appears as `ttyGS0`.

### 1.1 Target side (this repo, `device-google-redfin`)

Approach (preferred): rootfs-side configfs reconfiguration — no pmbootstrap
fork change needed.

- New openrc service (device package, boot runlevel, ordered early) that:
  1. reads the current gadget dir (e.g. `/sys/kernel/config/usb_gadget/g1`),
  2. unbinds the UDC (`echo "" > UDC`),
  3. creates `functions/acm.usb0` (or `acm.GS0`) and symlinks it into the
     existing composite config, **keeping the existing rndis function**,
  4. rebinds the UDC.
  Expected side effect: a brief USB disconnect/reconnect at boot; usb0 and
  unudhcpd come back unchanged.
- New openrc service: `agetty 115200 ttyGS0` (busybox agetty; verify the base
  image's agetty variant at implementation time — check locally against the
  last artifact's apk contents if needed, cheap `gh run`/apk inspection).
- Fallback if rootfs reconfiguration proves racy against the initfs gadget
  setup: do the same in an initfs hook shipped by the device package
  (`files-initfs` mechanism), or a pmbootstrap-fork gadget change — last
  resort, since it leaves this repo. NOTE: under one-shot rules we do not
  pre-decide this; the CI evidence step (below) tells us which path the
  gadget actually took, and the fallback is a second single run only if the
  evidence says so.

Deliverables: APKBUILD changes (pkgrel bump, new service files, checksums via
`sha512sum` locally — pmbootstrap not needed here), device package installs
the service units into `/etc/init.d/` + runlevel symlinks (same pattern as
`unudhcpd.usb0` already in the APKBUILD).

CI evidence step (added to the workflow, non-fatal, runs after build): dump
the built device package contents (`tar tzf`/apk info) so the artifact review
confirms the services are installed — zero extra runs spent discovering a
packaging miss.

IMPLEMENTATION NOTE (deviation): the package-cache key hashes
`.github/workflows/build-images.yml` itself, so ADDING the evidence step to the
workflow would flip phase 1 from the planned cache-hit (minutes) to a full
~2.5 h kernel rebuild — self-defeating. Decision: phase 1 dispatches WITHOUT
the workflow edit; packaging-miss evidence is collected afterwards locally
(`gh api`/artifact inspection, and the on-device test list below shows a
missing service immediately). The workflow evidence step stays deferred until
a phase that edits the workflow anyway (phase 2 firmware APKBUILD already
costs a cache miss); when added, it should dump the device-package APK contents
as originally specified.

### 1.2 Host side (`../fastboot` repo, new `ser` wrapper)

Pure host-side Python — testable HERE, no CI involved (this is exactly the
"minor parts" category):

- enumerate interfaces, find the ACM function (control iface class `0x02`
  subclass `0x02` + its CDC-Data `0x0A` iface), claim it;
- control requests: `SET_LINE_CODING` (115200 8N1), `SET_CONTROL_LINE_STATE`
  with DTR|RTS (the phone's getty waits for DTR);
- data loop: bulk-OUT stdin → endpoint, bulk-IN endpoint → stdout, raw termios
  on the local tty; local echo on; quit key (e.g. `~.`);
- no shell interpolation of arguments (termux-usb callback constraint, same as
  `fb`).

Develop/test `ser` against the CURRENT image first (it won't find an ACM
iface — that itself is a clean negative test of the enumerator), then against
the phase-1 image.

### 1.3 Tests (phase 1) — run on-device after the single CI run

1. `./fb detect` on the booted phone shows an additional interface pair
   (02/02 control + 0A data) next to the existing rndis pair.
2. `./ser` reaches a `login:` prompt; logging in with the device user works;
   `uname -r` and `id` return.
3. Regression: unudhcpd path unaffected (from a Linux host, since this Termux
   host can't do USB-net anyway); ssh over usb0 still works from the Linux
   host.
4. Reboot the phone: both services come up unattended, `./ser` works again
   after a single cable re-enumeration.

---

## Phase 2 — Wi-Fi + SSH (option D), the daily driver

Goal: phone associates to home Wi-Fi on boot; Termux reaches it over plain
TCP/IP (`ssh`), no USB involved. Termux's normal network stack works.

(Under cache scheme v2 a firmware APKBUILD edit no longer forces a kernel
rebuild — see "Cache-key situation" above. Keep phase 2 as one
commit/dispatch anyway to bound diagnosis loops.) Everything below lands in
one commit/dispatch: firmware subpackage, device-package dependency bump,
stack config, evidence steps.

### 2.1 Firmware (this repo, `firmware-google-redfin`) — big bins, built on GH

Inputs are the semi-confirmed PoC files from `b-runz/pixel5-kernel`, fetched
locally with `gh api` (small files, fine here) and committed as aport sources:
`bdwlan-redfin.bin`, `wlanmdsp.mbn` (acceptance passed in the PoC:
`iw dev wlan0 scan` lists SSIDs from a fresh boot — association/DHCP still to
be verified on this image, hence "semi").

The board-2.bin build (ath10k-bdencoder run) happens in the aport `build()`
ON THE CI RUNNER, never locally. pm convention (NOT the PoC's
`firmware.sh` cpio-into-initramfs):

- extend `firmware-google-redfin` with a `$pkgname-wlan` subpackage (the
  APKBUILD already reserves this: "modem, EFS and ath10k firmware come with
  the Wi-Fi plan"):
  - vendor `bdwlan-redfin.bin` + `board-2.json` + `ath10k-bdencoder`
    (qca-swiss-army-knife, commit as recorded in pixel5-kernel provenance);
  - `build()` runs ath10k-bdencoder to produce `board-2.bin` with the
    proven names (`bus=snoc,qmi-board-id=0,qmi-chip-id=320,variant=google_redfin`
    + the two fallback ids);
  - install layout:
    - `/lib/firmware/ath10k/WCN3990/hw1.0/board-2.bin`
    - `/lib/firmware/qcom/sm7250/redfin/wlanmdsp.mbn`
- `device-google-redfin` depends on `firmware-google-redfin-wlan`.

CI evidence step (non-fatal): after build, print `sha256sum` of the built
board-2.bin and of every installed firmware file, and (if the PoC reference
is fetchable as an artifact) diff against it — the byte-compare the old plan
wanted as a local gate becomes a one-line log entry in the same run.

### 2.2 Kernel

Nothing to change: `CONFIG_ATH10K_SNOC=m`, `CONFIG_ATH10K_CE=m`,
`CONFIG_ATH10K=m`, cfg80211 present; modules ship in `linux-google-redfin`.
The pd_mapper (WLAN PD) patch is already in the pinned kernel commit.
Loading is normal udev/modprobe-on-ifup; no modules-initfs entry needed
(the interface is probed when the stack brings wlan0 up — if evidence says
otherwise, the modules-load.d fix rides the next single run).

### 2.3 Network stack + SSH server (target)

- Use the pmOS base's standard stack (connman on this base — confirm what
  `postmarketos-base` pulls at implementation time by inspecting the last
  artifact's package list locally; iwd/NetworkManager are acceptable
  substitutes, but stay with the base default).
- One-time provisioning: SSID/PSK via the standard stack config
  (connman: `/var/lib/connman/*.config` or `connmanctl`); credentials are
  device-local, never committed. Enter them over the phase-1 serial console
  (that's the payoff of phase 1 going first: provisioning never needs another
  CI cycle or a Linux host).
- SSH server: dropbear (pmOS default) — ensure it's in the boot runlevel;
  optionally install an authorized_keys for the `mainline` user (public key
  only).
- Address: DHCP from the home router. Discovery without a router UI: note the
  lease via serial (`ip -4 addr show wlan0`) or enable avahi/mDNS if the base
  makes it trivial — optional, not required.

### 2.4 Host side

Nothing new: Termux `ssh mainline@<phone-ip>`. Optionally `~/.ssh/config`
alias. This replaces USB for daily use; USB (fastboot/`ser`) remains for
rescue and flashing.

### 2.5 Tests (phase 2) — on-device after the single CI run

1. On phone (via serial): `iw dev wlan0 scan` lists ≥1 SSID (PoC acceptance
   criterion, reproduced on this image).
2. `iw`/stack assoc succeeds; `ip -4 addr show wlan0` has a router-DHCP
   address; default route present.
3. From Termux: `ssh mainline@<ip>` logs in; `apk` works over it (outbound
   NAT via the router).
4. Reboot: association and sshd come up unattended, no serial needed.
5. Regression: USB rndis + unudhcpd + `fb` flashing all still work.

Failure handling: diagnose over serial (dmesg, stack logs, firmware load
errors), fix, and re-run ONCE with the full corrected set — no per-fix CI
pings.

---

## Phase 3 — modem bring-up, linux/pm convention (spec only, later)

The PoC (`pixel5-kernel`) brought the modem up with a non-standard layout:
firmware + EFS packed into an initramfs cpio (`firmware.sh`), manual
`qrtr-lookup` checks. **This repo does not copy that.** pm convention:

- Firmware: `$pkgname-modem` subpackage of `firmware-google-redfin`
  (`modem.mdt`, `modem.b00..b34`, `modemr.jsn` from pixel5-kernel
  `firmware/modem/`, fetched via `gh api`) installed under the standard
  firmware path (`/lib/firmware/qcom/sm7250/redfin/`, matching where the
  kernel's qcom/qrtr loader looks — confirm path against pmaports qcom
  devices). Built/packaged on GH like phase 2.
- EFS: **rmtfs** as a boot-runlevel service (the pattern pmaports' qcom
  devices use), sourcing EFS from the `modemst1/2` partitions when present
  and generating sane defaults otherwise. No committed personal EFS in this
  repo (the PoC repo's "IMEI/EFS may be committed" decision does not carry
  over here).
- Userspace: ModemManager (Alpine/pmaports standard) for modem
  management/registration; ofono only if voice/SMS is ever wanted. Kernel
  side is already staged: `CONFIG_MHI_BUS=m`, `CONFIG_MHI_NET=m`,
  `CONFIG_RMNET=m`, qrtr support in the pinned kernel (PoC acceptance saw
  `qrtr-lookup` service 69). No `qmi_wwan` (USB-only, irrelevant for the
  integrated modem).
- Open question to resolve before implementation: exact QMI transport on
  sm7250 (mhi_net/qmi channel vs qrtr-based) — settle by reading how current
  pmaports qcom devices (e.g. sdm845-family) wire ModemManager, then mirror
  that. Resolvable locally (reading pmaports via `gh`/git), no CI needed.

Phase 3 rides as one single commit/dispatch (discipline, not cache cost —
v2 caching spares the kernel for firmware-only edits). Phase 3 test (when implemented):
ModemManager reports the modem, SIM registration succeeds, a data call brings
up an IP interface; EFS persists across reboots.

---

## Incident log

- 2026-12-23 (evening, CI): **first kernel-cache-HIT run died in packaging**
  (`Couldn't build firmware-google-redfin-1-r3.apk`: abuild "can't create
  .../packages/pmos/aarch64/*.apk: Permission denied"). Root cause: the v2
  cache-unpack step pre-created /mnt/pmos-work/packages via sudo and chowned
  it to the RUNNER user, but abuild runs in the native chroot as "pmos"
  (uid 12345 = pmb.config.chroot_uid_user) through the /home/pmos/packages
  symlink into that tree. Cache-miss runs never hit this (tree freshly
  created by pmos); the empty-start v2 run masked it. Fix: resolve the
  chroot's pmos uid at unpack time (fallback 12345) and chown accordingly.
  Workflow files are outside every cache key, so the restored entries
  survive. Re-dispatched after the pkgrel-14 device fix.

- 2026-12-23 (afternoon): **phase-1 on-device test FAILED — gadget bulk data
  path wedged after the rootfs serial-console reconfiguration.** First flash
  of the phase-1+2 image (CI run 51302271699, master@82992d5) onto slot b:
  boot set + sparse userdata (547 MiB, ~65 s) flashed clean, phone rebooted
  into pmOS. From Termux the gadget enumerated as `18d1:d001` "postmarketOS"
  with TWO 02/02-style interface pairs. Diagnosis journey (all evidence in
  ../fastboot/.tmp + docs/evidence there):
  1. `ser` initially found nothing / hung: two host-side tool bugs fixed —
     `serial_console.py` sent CDC class requests with wIndex=iInterface
     instead of the control interface number (DTR never asserted), and a
     stale `rest` NameError; later also: Linux `f_rndis` presents its control
     iface as 02/02/**0xFF** (see f_rndis.c), indistinguishable from ACM by
     class alone — `find_acm_pair` now excludes proto-0xFF candidates (the
     real f_acm default is 0x01 AT_V25TER).
  2. With correct pair selection (ctrl 2/data 3) + DTR|RTS asserted, bulk OUT
     to the ACM port still timed out (errno 110), bulk IN silent.
  3. A well-formed REMOTE_NDIS_INITIALIZE to the rndis endpoints ALSO timed
     out — and after a host-side USBDEVFS_RESET too. Negotiated speed was
     HIGH (480M) the whole time; control transfers (descriptors, SET_CONTROL_
     LINE_STATE) worked throughout. => device-side wedge, not host/cable.
  4. Fresh power-cycle + enumeration-timeline watch captured the smoking gun:
     the **initfs-stage gadget (single clean bind, rndis-only composition)
     had a perfectly healthy bulk path (OUT completed in 0.00 s)**; ~27 s
     later the rootfs serial-console service did its unbind→add-acm.gs0→
     rebind cycle, and every subsequent session showed all-bulk-dead again
     (deterministic across boots). Host bus reset does NOT recover it.
  5. Conclusion (hypothesis, pending post-fix verification): on this
    kernel/port, adding a function to an already-bound composite via the
    unbind/rebind cycle leaves DWC3/composite endpoint state broken. The
    phase-1 risk note ("ACM gadget reconfigure at boot may race the initfs
    gadget setup") materialized in a worse form than the planned fallback
    trigger.
  - **Fix (device-google-redfin pkgrel 14, one commit):** new mkinitfs hook
    `usr/share/mkinitfs/hooks/50-redfin-acm-console.sh` (runs in init_2nd's
    /hooks phase BEFORE root mount — mkinitfs 2.12.x collects hook dirs from
    every package, verified in its Go source) performs the unbind→mkdir→link→
    rebind cycle ONCE, early and quiet, with kmsg logging + UDC-state
    verification and restore-on-failure paths; `serial-console.sh` now skips
    ALL UDC reconfiguration when acm.gs0 already exists (straight to agetty);
    second hook `/hooks-cleanup/51-redfin-initlog.sh` persists /pmOS_init.log
    + dmesg into /sysroot/var/log for post-mortems. Open question deliberately
    left for the single post-CI test: whether moving the cycle earlier (vs.
    rootfs-time) avoids the wedge; if it still wedges, the kmsg/log dumps say
    where, and the next lever is kernel-side (endpoint realloc) rather than
    userspace reshuffling.
  - Side artifacts kept: sparse-image flash flow (userdata 547 MiB sparse vs
    3.21 GiB raw — also sidesteps max-download-size 0x10000000), `serx`
    pty-scripting wrapper, usbdevfs `disconnect_claim` support (this kernel
    drops plain USBDEVFS_DISCONNECT; use _IOR('U',27) DISCONNECT_CLAIM).

- 2026-12-23: first phase-1 dispatch failed in dependency resolution with
  `ERROR: Key provides specified twice in block` (ocaml-compiler-libs). Root
  cause: pmbootstrap 3.13.0's APKINDEX parser rejects repeated keys, but the
  apk format allows multiple `p:` lines and Alpine edge community currently
  ships ocaml-compiler-libs with two `p:` groups. Only cache-hit runs hit the
  code path (packages_get_locally_built_apks -> full index parse), which is why
  master's cache-miss run succeeded the same morning. Fixed by patching
  from_apkindex_block to merge repeated provides/depends (workflow step "Patch
  pmbootstrap APKINDEX parser", marker `merged-by-redfin-ci`; drop when a
  pmbootstrap release carries the fix). Consequence: the workflow edit flips
  this run's cache key, so it is a full rebuild (~1.2 h) instead of minutes.

- 2026-12-23 (late): phase-1 on-device test of pkgrel-14 (CI run
  51412896150, ser@1b70b88): COMPOSITION WORKS, CONSOLE STILL DEAD — and
  the deliberately-left-open question ("does moving the cycle earlier avoid
  the wedge?") is ANSWERED: **NO**. Two independent fresh boots (flash-boot
  ~22:54 and power-cycle boot ~23:00 local), identical outcome: the gadget
  enumerates with the intended full composition (4 ifaces = rndis + real
  CDC-ACM pair, ctrl 2 / data 3), the EP0/control path stays healthy
  indefinitely (descriptor dumps succeed minutes later), but EVERY bulk
  endpoint is dead composite-wide FROM BIRTH — ACM bulk-IN and bulk-OUT
  timeouts (UDC refuses OUT), SET_LINE_CODING -> EPIPE, and a well-formed
  RNDIS REMOTE_NDIS_INITIALIZE times out on OUT *and* IN; zero bytes
  received across four scripted DTR-asserted sessions. This fits the prior
  evidence exactly: no-cycle single-bind gadgets (the rndis-only initfs
  stage) are perfectly healthy, while ANY unbind -> add-function -> rebind
  cycle wedges. Verdict: on this port (DWC3, pinned kernel
  7.3.0-next-20261021) the CYCLE ITSELF is fatal regardless of when or
  where it runs — userspace reshuffling cannot fix it. Fix leads (owner
  decision): (a) kernel-side investigation of DWC3/composite endpoint
  realloc across rebind (kernel repo b-runz/mainline-redfin-kernel); (b)
  compose acm.gs0 into the FIRST bind so no cycle ever runs — currently
  blocked by init_2nd.sh ordering (setup_usb_network creates g1, links
  rndis.usb0 and BINDS the UDC before run_hooks /hooks, where the 50-* hook
  lives; verified in the extracted initfs) — needs an initfs-level
  injection point; (c) phase-2 pivot (Wi-Fi/ssh first) requires a
  policy-safe credential-provisioning mechanism, else chicken-and-egg;
  (d) rndis-as-host-ethernet is BLOCKED on the unrooted host (host
  sysfs//proc/modules unreadable from Termux, and f_rndis presents
  class-unbindable 02/02-proto-FF descriptors, so no autobind either).
  Missing evidence: the hook/service kmsg decision trace (/var/log/redfin-
  *.log via the logdump hook) is unreachable while USB is wedged — there is
  no offline read path (fastboot cannot fetch userdata; slot-a Android
  cannot see slot-b partitions) — so whether the final cycle came from the
  hook or from a rootfs-service skip-check failure stays ambiguous pending
  a clean multi-boot enumeration trace (.tmp/boot_trace.sh: non-blocking
  record + fire-and-forget per-transition descriptor capture; an earlier
  blocking-probe harvester was found to hide transitions). Tooling note for
  future sessions: `termux-usb -e` black-holes the child's STDOUT (it
  inherits stderr) — hence the capture harnesses .tmp/ser_wrap.sh and
  .tmp/cap_wrap.sh.

## Risks / open items

- ACM gadget reconfigure at boot may race the initfs gadget setup → under
  one-shot rules the CI evidence dump decides whether the fallback hook
  location is needed; at most two single runs for phase 1.
- "Semi-confirmed" Wi-Fi firmware: scan proven in the PoC, association/DHCP
  not yet — phase 2 test 2 is the real gate; if assoc fails, diagnose over
  serial, fix once, re-run once.
- board-2.bin reproducibility: bdencoder version pinned in the aport; the
  byte-compare lives in the CI evidence step, not as a local gate.
- Termux host can never validate the USB-net path itself; USB-network tests
  run from the Linux host only.
- One-shot trade-off accepted explicitly: slower feedback per change, but
  each run yields maximal evidence; gates degrade to "builds + evidence
  collected + on-device test list".