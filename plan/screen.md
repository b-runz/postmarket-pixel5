# screen.md — spec: get console view (or controlled black screen) instead of the frozen bootloader logo

Status: S0 + S0-continuation EXECUTED 2026-12-30 (probe + manual binds only — nothing
flashed, no build). Evidence: `build/native/logs/s0-probe.txt`, `s0b-*.txt` (committed copies
in `docs/evidence/`). The dispcc fix WORKS (manual bind → display clocks + `mdss_gdsc` genpd
registered), and rebinding msm-mdss brings the stack up partway — but it hits a hardware wall:
**`DSI PLL(0) lock failed, status=0x0`** → DSI/panel never init, no fb0/card0. That is the
S2 "deep driver work" rabbit-hole case, and the user's goal (**black after kernel+userland,
persistent**) does not need a working display. PIVOT: deterministic black via the panel's PMIC
reset GPIO (`pm7250b_gpios 5` = pmic@2 = gpiochip2). See "Current state" below. Panel: BLACK
(user-confirmed).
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

## Current state (session 2, 2026-12-30) — S0 continuation done; pivot to panel-reset for a deterministic black

**S0 continuation — the dispcc fix works; the display stack then hits a hardware wall.**

1. dispcc manual bind WORKS: `echo af00000.clock-controller >
   /sys/bus/platform/drivers/disp_cc-sm8250/bind` binds it (driver `disp_cc-sm8250`; a second
   bind returns -EBUSY). Its probe registers the display clocks (`disp_cc_mdss_mdp_clk`
   345 MHz, `ahb`/`vsync` 19.2 MHz; `byte0/byte1/esc0/esc1` correctly ORPHANED at 0 Hz pending
   the DSI-phy parents) AND registers the **`mdss_gdsc` genpd (status ON)** — the exact
   power-domain provider that blocked msm. (Why the probe did not fire automatically after
   modprobe is still unexplained, but the manual bind resolves it.)

2. msm-mdss rebind (`echo ae00000.display-subsystem > .../msm-mdss/bind`, rc=0) brings the
   stack up partway: `mdss_probe` → `of_platform_populate` creates `ae94000.dsi`,
   `ae94400.phy`, `ae01000.display-controller`. `ae01000.display-controller` binds `msm_dpu`;
   `ae94400.phy` binds `msm_dsi_phy` — then **`DSI PLL(0) lock failed, status=0x00000000`**
   (`dsi_phy_7nm.c:392`). The DSI PHY (qcom,dsi-phy-7nm; its iface/ref clocks come from dispcc)
   PLL will not lock, so the DSI link never initializes. `ae94000.dsi` stays UNBOUND, **no
   `panel@0` platform device appears, no fb0/card0**. The follow-on `dsi0_phy_pll_out_dsiclk
   already disabled/unprepared` clk WARNINGs are error-path cleanup noise, not the cause. The
   system stays alive (serial/NCM intact).

3. Verdict: the DSI PLL lock failure is deep PHY/clock bring-up — precisely the S2 "do not
   rabbit-hole" case. The user's goal (black after kernel+userland, persistent) does NOT need a
   working display stack, so we stop here on the console/fbcon track.

**PIVOT — deterministic black via the panel's PMIC reset GPIO.**
- The panel has a hardware reset: `reset-gpios = <&pm7250b_gpios 5 GPIO_ACTIVE_LOW>` (panel
  node, sm7250-google-redfin.dts). pm7250b = **pmic@2** = **gpiochip2**
  (`c440000.spmi:pmic@2:gpio@c000`, driver `qcom-spmi-gpio`); gpio5 currently reads
  `out high` (= reset deasserted, panel running). Holding the line asserted (ACTIVE_LOW →
  physical low) keeps the panel controller in reset → AMOLED pixels off → true black. No
  display stack, no DSI, no backlight involvement.
- Why this lever: deterministic, independent of the broken DSI PHY, reversible (drive high to
  deassert), and safe (the panel is otherwise unused; the DSI host is unbound).
- Implementation candidates (choose one):
  a. **DTB gpio-hog** under `&pm7250b_gpios` for gpio 5 — gpiolib applies it at chip
     registration (early kernel, pre-userland) using the SAME DT specifier as the panel node,
     so it is immune to offset-numbering guesswork. Cost: DTB rebuild + `boot_b` reflash
     (S2.1 flow). Value semantics from `gpiochip_add_hog` (gpiolib.c): `output-low`→
     `GPIOD_OUT_LOW`, `output-high`→`GPIOD_OUT_HIGH`; the value is LOGICAL, so under
     ACTIVE_LOW "assert reset" = logical 1 = `output-high` — VERIFY direction on hardware
     before flashing.
  b. **Userspace tool + boot service** — cross-compile a tiny static gpiochip-ioctl binary,
     drive the line from an openrc boot service; reflash `userdata` (S1 flow, safer partition,
     live-testable before committing). Requires resolving the DT-offset→chip-line mapping and
     shipping the tool. The phone has NO gpio tools (busybox only, no python).
- OPEN before implementing: (1) confirm the exact /dev/gpiochip2 line for DT
  `<&pm7250b_gpios 5>` (qcom-spmi-gpio of_xlate); (2) confirm the active-low hog direction (a);
  (3) user OK with "black from early kernel" (gpio-hog) vs "black after userland" (service).

**On-device state right now (this boot; nothing flashed):**
- Staged under /lib/modules: the 18-module display closure + `dispcc-sm8250.ko.zst`; depmod run.
- Bound: af00000→disp_cc-sm8250; ae00000→msm-mdss; ae01000→msm_dpu; ae94400→msm_dsi_phy (PLL
  lock failed); adreno. Unbound: ae94000.dsi. No panel device, no fb0/card0.
- Panel: BLACK (user-confirmed before AND after the rebind — the DSI never initialized, so the
  panel is in whatever state the bootloader left it).
- Access paths intact: NCM SSH 172.16.42.1 OK, serial ACM present.
- Rollback: unbind (echo > .../unbind) or remove the staged modules + depmod; or reboot.

**"Why is it black now?" caveat:** session 1 saw the frozen logo, session 2 sees black — with
no display-stack involvement in either. The blanking cause is unidentified (panel/ABL timeout or
power). That is exactly why the pivot uses an ACTIVE reset-GPIO assertion rather than relying on
the current (unexplained, possibly non-deterministic) black state.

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