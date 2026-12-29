# screen.md — spec: get console view (or controlled black screen) instead of the frozen bootloader logo

Status: S0 EXECUTED 2026-12-30 (probe only — nothing flashed, no build). Verdict + full evidence:
`build/native/logs/s0-probe.txt` (committed copy: `docs/evidence/S0-screen-probe.txt`).
Summary: 18-module display closure loads clean; msm-mdss probe hard-blocked (-110) by the
UNBOUND dispcc (`qcom,sm7250-dispcc` @ af00000 — mdss `power-domains = <&dispcc MDSS_GDSC>`
has no genpd provider). dispcc-sm8250.ko (SM7250 support = kernel/linux e3213e711, alias
verified) was staged + modprobed on-device but its probe never fired — the one open item.
Next step: manual bind `echo af00000.clock-controller >
/sys/bus/platform/drivers/disp_cc-sm8250/bind`, then rebind msm-mdss. Panel is BLACK (user
observation) — acceptable per this spec; our modules never touched display HW.
Goal: after boot, the panel shows EITHER the fbcon console (`console=tty0` is already in
the cmdline) OR is deliberately dark — replacing the stuck Google/bootloader logo. Both
outcomes are acceptable; a frozen logo is not. Access paths (serial ACM console, NCM SSH)
must not regress at any step.

## Measured state (verified live, 2026-12-30 — trust these over guesses)

Phone (post-rboot, pmOS booted headless, running kernel `7.3.0-next-20261021-00075-g1afdfe0ab03e`):

- Panel is held by the BOOTLOADER splash; nothing in Linux touches the DSI pipeline:
  `/sys/class/drm` absent, `/proc/consoles` empty, `/proc/fb` shows only an fbcon wrapper.
- Gadget composite = `acm.usb0` + `ncm.usb0` ONLY (no `ffs.tc` this boot — nasjelly stack
  is NOT running; that is a separate track, see HANDOFF-nasjelly-redfin.md).
- Rootfs carries only 24 `.ko`s: the venus/wifi/qcom-glue closure staged by
  `build/native/make-rootfs-extras.sh` §4. NO drm modules installed — but they EXIST:
- Warm native build tree `build/native/src/out` (8.3 GB, built Dec 29 @ kernel `1afdfe0ab`,
  == running kernel) already contains compiled `msm.ko`, `panel-samsung-s6e3hc2.ko`
  (the exact Pixel 5 panel, DSC cmd-mode) + DSI/DPU deps. Its `.config` differs from
  `apkbuilds/device/testing/linux-google-redfin/config-google-redfin.aarch64` by 7 lines,
  NONE display/backlight/FB related. Staged module kver in `build/native/p5work/kernel/modules`
  matches `uname -r` exactly.
- `arm-smmu 3da0000.iommu` probe fails `-110` (deferred-probe timeout). This is the
  **adreno (GPU)** SMMU per the DTS (`adreno_smmu: iommu@3da0000`) — NOT a display blocker
  (mdss uses apps_smmu/context banks), but note it for later GPU work.
- No `backlight` node exists in `sm7250-google-redfin.dts` → no brightness control.
  After DSI init the panel will either keep the bootloader backlight state (visible console)
  or go dark. Decide which is acceptable BEFORE S1 sign-off (both satisfy this spec).

Host workstation (this box, 4 cores / 15 GB):

- Phone is USB-attached here: NCM netdev `enp0s20f0u2i2` bound by kernel `cdc_ncm`.
- ROUTE TRAP: `enp0s31f6` (linkdown), `tailscale0`, `wlan0` ALL claim `172.16.42.0/24`;
  the kernel picks the dead NIC by default. Runtime fix applied (NOT persistent):
  `sudo ip route add 172.16.42.1/32 dev enp0s20f0u2i2 scope link src 172.16.42.2`.
  NM profile `pixel5-ncm` = manual `172.16.42.2/24` on `enp0s20f0u2i2`. Re-apply the /32
  route after any network churn, or persist via nmcli route-metric.
- Phone side: `usb0 = 172.16.42.1/24` UP, dropbear listening on :22. SSH credentials
  UNVERIFIED — if ssh auth fails, fall back to host `python3 -m http.server` + phone-side
  fetch over 172.16.42.x (busybox wget/curl), serial console as last resort.
- Serial console: root shell (no login) on host `/dev/ttyACM0`. Drive it with raw termios
  (`stty -F /dev/ttyACM0 115200 raw -echo -crtscts` + python os.open/select). When reading
  command output, use the split-marker trick (`echo aaa""bbb` so the marker never matches
  its own terminal echo) or output detection breaks.

## Hard constraints (inherited from HANDOFF-nasjelly-redfin.md §2 + session findings)

- Flash slot b only: `boot_b`, `dtbo_b`, `vbmeta_b`, `userdata_b`/userdata. NEVER touch
  bootloader, radio, `super`, `metadata`.
- No pmbootstrap chroot (forbidden). Native flow only (`build/native/*` scripts).
- Do NOT edit `.config` unless forced. Any `.config` edit regenerates
  `include/generated/autoconf.h` → broad stale-object ripple (measured anchor: full native
  build = 18 622 compile units ≈ 2 h cold on this box). DTB-only edits have ZERO ripple.
  The 7-line config drift vs the repo is deliberately tolerated for now.
- Keep builddir identity for any rebuild: same `O=build/native/src/out`, same source path
  (documented cache-key drift lesson, docs/caching-strategy.md #85). If iterating >2 builds,
  wrap compiler with ccache (`CC="ccache clang"`); the 4.1 GB `build/cache_ccache_x86_64`
  store belongs to the pmbootstrap/chroot flow — do NOT count on cross-flow hits.
- Serial + NCM access must survive every step (they are the debugging lifeline). Never
  remove/rebind the rescue composite while connected over it.
- Append all evidence to `build/native/logs/` (s0-*.txt, s1-*.txt, ...). Keep the
  rollback kit (`build/native/rollback-20261229`, f1-verified hashes in HANDOFF §8-9).

## Phase S0 — Live probe (NO build, NO flash, reversible) — DO THIS FIRST

Goal: find out whether the pre-built display stack probes clean, before spending any
image/rebuild time.

1. Assemble the display module closure from `build/native/src/out` into a staging tree
   (mirror `make-rootfs-extras.sh` §4 technique):
   - `mkdir -p $ST/lib/modules/$KVER && cp -a src/out drivers/gpu <etc>` — or minimally:
     run `depmod -b $ST -a $KVER` over a copy, then enumerate with
     `modprobe --show-depends -b $ST msm` and copy each listed path (+ anything the panel
     bridge chain needs: drm display-helper bridges, `panel-samsung-s6e3hc2`, dsi hosts).
   - Simplest robust variant: tar the whole `drivers/gpu` + `sound`? No — keep it lean:
     everything under `kernel/drivers/gpu/**` plus whatever depmod lists. Deps outside
     drivers/gpu (e.g. `drm` core is builtin here — verify: `CONFIG_DRM=m` means drm.ko
     itself is ALSO needed; include `kernel/drivers/gpu/drm/drm.ko*`, `drm-*-helper`? —
     let `modprobe --show-depends` decide, do not guess).
2. Transfer to phone (prefer http-server pull over NCM; see access notes above), unpack
   into `/lib/modules/$(uname -r)/`, run `depmod -a $(uname -r)` on-device.
3. `modprobe msm` (deps auto-resolve). Watch BOTH:
   - serial: `dmesg | tail` for mdss/dpu/dsi/panel probe lines and errors;
   - host: `ls /sys/class/graphics/ /sys/class/drm/` via serial, and watch the PHYSICAL
     panel for logo→console/logoff transition.
4. Classify the result:
   - **fb appears / panel changes** → SUCCESS, proceed to S1. Note whether screen is
     console-visible or dark (backlight caveat) — both acceptable, record which.
   - **probe errors (clocks/regulators/DP)** → capture exact dmesg; attempt only DTB-level
     fixes in S2. If the failure is unfixable without deep driver work, STOP and report;
     do not rabbit-hole (docs policy: display was deliberately deferred).
   - **module load fails outright** (vermagic/kver mismatch) → verify KVER strings match;
     re-stage from the correct directory.
5. Cleanup if aborting: `rm -rf /lib/modules/$(uname -r)/kernel/drivers/gpu` on-device +
   `depmod -a` (live state returns to baseline; nothing was flashed).

Acceptance S0: documented verdict in `build/native/logs/s0-probe.txt` with dmesg excerpts
and panel photo/description.  --> MET (verdict + dmesg excerpts in the log; panel state =
black per user, no photo). One probe item left open (dispcc bind), see log §3.

## S0 RESULTS (executed 2026-12-30) — read `build/native/logs/s0-probe.txt` before continuing

- Closure method worked: `modprobe --show-depends` over `p5work/kernel/modules` gave a complete
  18-module set (list in log §1a); staged via http pull, `depmod -a`, `modprobe msm` +
  `modprobe panel-samsung-s6e3hc2` — rc=0, no vermagic issues.
- Root cause of the frozen pipeline: NOT the panel/DSI/DP drivers. `msm-mdss` dies in
  `really_probe -> __genpd_dev_pm_attach -> driver_deferred_probe_check_state` (-ETIMEDOUT:
  the boot deferred-probe window from `CONFIG_DRIVER_DEFERRED_PROBE_TIMEOUT` had already
  expired) because `power-domains = <&dispcc MDSS_GDSC>` has no provider — the dispcc device
  never bound. `mdss_probe` never ran (zero mdss dmesg lines). DTS/DTB are fine; ICC is a
  non-issue (node has no `interconnects` property → `of_icc_get` returns NULL, tolerated).
- The dispcc module EXISTS and is correct: `dispcc-sm8250.ko` with SM7250 support
  (kernel/linux e3213e711, ancestor of HEAD; `of:N*T*Cqcom,sm7250-dispcc` alias verified in
  the built module). It was simply in no loaded module set (not in the 24-module rootfs
  closure, not in msm's modprobe deps — DT providers are invisible to modprobe).
- After staging `dispcc-sm8250.ko.zst` on-device + depmod + modprobe (rc=0, `dispcc_sm8250`
  in lsmod, driver `disp_cc-sm8250` in sysfs): af00000 STILL unbound, no probe attempt,
  `devices_deferred` empty. OPEN — next action is the manual bind (log §3). DSI-phy parent
  clocks are NOT a deadlock (clk orphans missing fw_name parents and auto-reparents on later
  clk init — `clk_core_reparent_orphans`); adreno is bound, so the single-card component
  master will bind once DPU/DSI components arrive.
- S1 implication: the persistence set = 18-module closure + `dispcc-sm8250.ko.zst`, with
  dispcc modprobed explicitly (order vs. msm TBD by the S0 continuation). Live cmdline has
  `console=null` (this plan's "console=tty0" assumption is wrong) — re-check what fbcon shows
  and whether a `console=` addition is wanted before judging "console view vs dark".
- Panel: black, stuck logo gone (user-confirmed). Our modules touched no display hardware;
  the black state is the panel/bootloader splash timing out, not a side effect of the probe.

## Phase S1 — Make it persist (still NO kernel rebuild)

1. New staging step (copy the `make-rootfs-extras.sh` pattern into e.g.
   `build/native/make-screen-modules.sh`): stage the SAME display closure that S0 proved,
   into the rootfs repack input, next to the venus closure.
2. Load mechanism — mirror the MANUAL venus precedent (bring-up script modprobes; no
   automatic modules-load.d consumer exists on-image). Options, pick one:
   - prepend `modprobe msm` (+deps via depmod) to the existing bring-up/init path, or
   - tiny openrc service `screen-modules` in boot runlevel, before anything graphical.
   Keep it idempotent (`modprobe -n` guard / `|| true`).
3. Repack rootfs with the SAME tools as I1 (`tools/mkcpio.py` + `lz4 -l -12`), per
   `logs/i1-rootfs-extras.txt`.
4. Flash: `reboot bootloader` from the serial shell (remote-OK), wait for fastboot
   enumeration on THIS host, `fastboot flash userdata` (slot b rules apply; use the
   established `../fastboot/fb`-style flow / `scripts/avb-sign.sh` only if vbmeta is
   part of the changed set — userdata-only should not require re-signing vbmeta).
5. Post-reboot verification (serial is guaranteed alive):
   - `ls /sys/class/drm/` non-empty; `cat /proc/fb` shows a real fb; `cat /proc/consoles`
     lists tty0; panel shows console view OR is dark (record which);
   - REGRESSION CHECK: serial ACM shell works, NCM `172.16.42.1` pings + dropbear answers,
     gadget composite still enumerates (host `lsusb` shows REDFIN0001).

Acceptance S1: fresh boot lands on console-view-or-dark WITHOUT manual intervention,
access paths intact, evidence in `build/native/logs/s1-*.txt`.

## Phase S2 — Only if S0 exposed a fixable defect

In order of increasing cost:

1. **DTB-only fix** (zero autoconf ripple): edit
   `kernel/linux/arch/arm64/boot/dts/qcom/sm7250-google-redfin.dts` (display nodes live
   there: `mdss` @1519, `dsi0` @1618, `panel` @2493; reset GPIO/TE notes at @2485).
   Rebuild ONLY the dtb target in `src/out` (~1 min), re-stage via
   `make-p5work-kernel.sh` (copies `redfin.dtb` + repacks Image.lz4 untouched), flash
   `boot_b` (+ `dtbo_b`/`vbmeta_b` per the established signing flow). Iterate over serial.
2. **Config symbol change**: adopt the repo config (absorbs the 7-line drift) in ONE
   deliberate build; expect the autoconf.h ripple: narrow ~15–45 min, wide up to ~2 h.
   Wrap in ccache first if more than one iteration is expected. Never zap caches/trees.
3. Backlight properness (separate, optional): add a backlight consumer node once the
   panel path is proven; without it, outcome is binary visible/dark per bootloader state.

## Known traps (do not re-discover)

- Host routing trap (§ Measured/host) — re-apply /32 route or everything "hangs".
- Split-marker needed for serial output parsing (echo-back defeats naive markers).
- `modules-initfs` in device-google-redfin is EMPTY ON PURPOSE (USB built-in); adding
  entries there affects initramfs composition — prefer rootfs staging + explicit modprobe.
- Panel MPS/brightness: no backlight driver ⇒ don't chase "screen too dim" as a bug.
- The nasjelly/ffs.tc absence on this boot is OUT OF SCOPE here; don't conflate the two
  bring-ups (see HANDOFF + nasjelly-tcd README for that track).

## Rollback

- S0: delete staged modules on-device (above) — instant.
- S1: reflash the previous userdata image from the rollback kit
  (`build/native/rollback-20261229` / f1-verified hashes, HANDOFF §8-9).
- S2 boot flashes: restore `boot_b`/`dtbo_b`/`vbmeta_b` from the same kit. Slot b only.