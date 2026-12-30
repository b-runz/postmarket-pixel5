# screen-restore.md — plan: get the panel Linux-owned at boot (console or controlled dark), matching the mainline-redfin-kernel GitHub version

Status: PLAN (written 2026-12-30). NOT executed yet. Supersedes the panel-reset-GPIO pivot in
plan/screen.md "Current state" — that pivot is no longer needed once the real gap is understood
(see Known fact 4). Exploration spec + S0/S0b evidence remain in plan/screen.md and
docs/evidence/S0*.txt.

Goal: after a cold boot the panel is owned by Linux — EITHER the fbcon console OR deliberately
dark — instead of the frozen ABL logo. Access paths (serial ACM console, NCM SSH) must not
regress at any step. Slot b only.

## Known facts (verified live + in-source, 2026-12-30 — trust these over guesses)

1. **Local == GitHub.** `b-runz/mainline-redfin-kernel` @ `redfin` == local submodule HEAD ==
   `1afdfe0ab` (checked via `git ls-remote` over HTTPS; `redfin` is the only branch). The local
   kernel IS the GitHub version — nothing to fetch, no newer commit, no worktree/branch swap.
   (git-over-SSH is unauthenticated on this box and `gh` is not installed; HTTPS works.)

2. **The source DTS ENABLES the display — there is no DTS bug.** (Corrects an earlier session
   claim.) In `sm7250-google-redfin.dts` the base nodes `mdss_dsi0: dsi@ae94000` and
   `mdss_dsi0_phy: phy@ae94400` carry `status = "disabled"`, BUT label-override fragments near
   the end of the same file re-enable and wire them:
   - `&mdss_dsi0 { status = "okay"; vdda-supply = <&vreg_l9a_1p2>; panel: panel@0 {
       compatible = "samsung,s6e3hc2"; reset-gpios = <&pm7250b_gpios 5 GPIO_ACTIVE_LOW>;
       port { panel_in: endpoint { remote-endpoint = <&mdss_dsi0_out>; }; }; }; };`
   - `&mdss_dsi0_out { data-lanes = <0 1 2 3>; remote-endpoint = <&panel_in>; };`
   - `&mdss_dsi0_phy { status = "okay"; vdds-supply = <&vreg_l5a_0p88>; };`
   After dtc merge: dsi0/phy0 = okay, panel@0 attached under dsi0, endpoints wired — byte-for-byte
   consistent with every built DTB artifact in the workspace (Dec 20–29). The 2nd DSI
   (ae96000/ae96400) stays disabled (unused). **A clean native build from this source therefore
   produces a correct, display-enabled DTB.** `of_platform` skips `disabled` nodes
   (drivers/of/platform.c: `of_platform_device_create_pdata` bails on `!of_device_is_available`),
   so the overrides are what make the devices appear — they are present and correct.

3. **Kernel code is complete.** msm/mdss, dpu, dispcc-sm8250 (with SM7250 support, e3213e711),
   dsi-phy-7nm, and the s6e3hc2 panel driver (a950c6944) are all ancestors of HEAD. The
   "no extra code needed" statement holds — the drivers exist.

4. **THE REAL GAP — display drivers are modules and nothing loads them at boot.** Config has
   `CONFIG_DRM_MSM=m`, `CONFIG_SM_DISPCC_8250=m`, `CONFIG_DRM_PANEL_SAMSUNG_S6E3HC2=m` (same in
   the repo config `config-google-redfin.aarch64` and the build config). Proof it does not
   happen today: the freshly-rebooted phone (uptime ~2940 s, zero intervention) shows
   `lsmod` display count **0**, no `/sys/class/drm` card, only the virtual `fbcon`. There is no
   modules-load.d consumer / hotplug coldplug for these on this image (modules-initfs is
   deliberately empty; venus is brought up manually). → The missing piece is a **boot-time module
   load path**, not the DTB and not driver code.

5. cmdline carries `console=null` (NOT `console=tty0` as the old screen.md spec assumed). fbcon
   still registers when fb0 appears, but no kernel console is bound to it. The success state
   (visible console vs controlled dark) must be decided — see Open decisions.

6. Prior MANUAL probe (docs/evidence/S0b) brought the stack up partway with the enabled DTB but
   hit `DSI PLL(0) lock failed, status=0x0` under hand-sequenced modprobe+bind (and dispcc had
   to be bound manually — it did not auto-probe on hot-modprobe). A CLEAN cold boot (normal
   ordering, deferred-probe window active, proper load sequence) may behave differently. Treat
   the PLL failure as "to re-verify on a clean boot", not as a confirmed hardware wall.

7. Phone state: rebooted ~49 min ago; ramdisk rootfs reset wiped the S0-staged modules; the
   dropbear host key + auth were regenerated → SSH currently refuses us. Serial
   (`/dev/ttyACM0`, root shell, no login) is alive and is the lifeline. Panel is under
   bootloader control.

## Constraints (inherited from plan/screen.md + HANDOFF-nasjelly-redfin.md)

- Flash slot b only: `boot_b`, `dtbo_b`, `vbmeta_b`, `userdata_b`/userdata. NEVER touch
  bootloader, radio, `super`, `metadata`.
- No pmbootstrap chroot. Native flow only (`build/native/*`).
- Do NOT edit `.config` unless forced (autoconf.h ripple). User has ACCEPTED a full ~40 min
  native rebuild round-trip to regenerate the DTB/kernel/modules cleanly.
- Keep builddir identity for any rebuild (`O=build/native/src/out`, same source path). Wrap the
  compiler in ccache if iterating more than once.
- Serial + NCM access must survive every step. Append evidence to `build/native/logs/`. Keep the
  rollback kit (`build/native/rollback-20261229`, f1-verified hashes, HANDOFF §8-9).

## Phases

### P0 — Access + baseline (reversible, no build/flash)
- Re-establish SSH over serial (accept-new the regenerated host key; reinstall the dropbear
  `authorized_keys`/config into the running rootfs) OR consciously adopt a serial-driven
  workflow for this effort. Re-apply the host `/32` route to 172.16.42.1 if network churned.
- Record baseline → `logs/r0-baseline.txt`: `uname -r`, cmdline, `ls /sys/class/drm` (expect
  empty), `lsmod` display count (expect 0), panel state (user observation), `dmesg | tail`.

### P1 — Confirm source parity + DTB gate (cheap, seconds)
- `git -C kernel/linux fetch origin` (HTTPS) and confirm HEAD == `origin/redfin` == `1afdfe0ab`;
  confirm the `&mdss_dsi0` / `&mdss_dsi0_phy` / `&mdss_dsi0_out` override fragments are present
  with `status = "okay"`.
- DTB-only compile (`make … ARCH=arm64 LLVM=1 O=build/native/src/out sm7250-google-redfin.dtb`,
  ~seconds) → decompile → GATE: `dsi@ae94000` okay, `phy@ae94400` okay, `panel@0`
  (samsung,s6e3hc2) nested under dsi0, `mdss_dsi0_out`↔`panel_in` wired. If the gate fails,
  STOP — the tree is not what we think it is.

### P2 — Native build (FULL, ~40 min, accepted by user)
- Full native build (same `O=build/native/src/out` identity) producing Image + redfin.dtb +
  modules; stage via `make-p5work-kernel.sh` (text_offset 0x80000 patch → `Image.lz4`,
  `redfin.dtb`, `dtbo.img` from nomatch.dts, `modules_install`). ccache-wrap if iterating.
- GATE: decompile `p5work/kernel/redfin.dtb` → dsi0/phy0 okay + panel present; module set
  present = the S0 18-module display closure (plan/screen.md §S0 RESULTS / s0-probe.txt §1a)
  PLUS `dispcc-sm8250.ko.zst`. Record sha256sums → `logs/r2-build.txt`.

### P3 — Boot-time display load (the actual fix for the frozen logo)
- New `build/native/make-screen-modules.sh` (mirror `make-rootfs-extras.sh` §4 technique + the
  S0 closure list): stage the display closure + `dispcc-sm8250` into the rootfs repack input.
- Add a loader in the `boot` runlevel — tiny openrc service `screen-display` (or prepend to the
  existing bring-up/init path), idempotent (`modprobe -n` guard / `|| true`, bounded waits):
  1. `modprobe dispcc-sm8250`; ensure `af00000.clock-controller` binds — FALLBACK if it does not
     auto-probe (S0 fact 6): `echo af00000.clock-controller >
     /sys/bus/platform/drivers/disp_cc-sm8250/bind`.
  2. `modprobe msm` (+deps via depmod), `modprobe panel-samsung-s6e3hc2`.
  3. Poll for `/sys/class/drm/card0` (bounded timeout).
  4. Outcome per the decided success state: leave fbcon (console) OR explicitly blank the fb for
     a controlled-dark result. (Open decision 1.)
- Repack rootfs with the SAME tools as I1 (`tools/mkcpio.py` + `lz4 -l -12`), per
  `logs/i1-rootfs-extras.txt`; keep the ≤85 MiB vendor_boot guard.

### P4 — Flash slot b
- From the serial shell: `reboot bootloader`; wait for fastboot enumeration on THIS host.
- Flash `boot_b` (Image.lz4 + redfin.dtb). Flash `dtbo_b` only if dtbo changed. Re-sign
  `vbmeta_b` ONLY if the changed set includes it (`scripts/avb-sign.sh` / the established
  `../fastboot/fb`-style flow). Flash `userdata_b` (the new rootfs with staged modules +
  loader). userdata-only normally needs no vbmeta re-sign; a boot change may — follow the
  established signing flow. Verify hashes against the rollback-kit conventions.

### P5 — Cold-boot verification (serial guaranteed; user watches the physical panel)
- Physical panel: logo → Linux takeover → console-or-dark. RECORD which.
- Serial checks: `ls /sys/class/drm/` (card0 present), `cat /proc/fb` (a real fb),
  `cat /proc/consoles`, `lsmod` display count > 0, `af00000` + `ae00000` + panel bound, and
  `dmesg | grep -iE "mdss|dpu|dsi|panel|pll"` confirming the DSI PLL LOCKS (no `-110`, no
  `lock failed`).
- If `DSI PLL(0) lock failed` recurs on a CLEAN boot: capture full dmesg; that becomes the next
  debug target (PHY/clock bring-up). Per S2 policy, STOP and report — do not rabbit-hole.

### P6 — Regression + persistence
- Serial ACM shell works; NCM `172.16.42.1` pings + dropbear answers (SSH restored); gadget
  composite still enumerates (host `lsusb` shows REDFIN0001).
- One more reboot → the display state reproduces unattended (persistence proven).

## Rollback
- Reflash the previous `boot_b`/`userdata_b` from `build/native/rollback-20261229` (f1-verified
  hashes, HANDOFF §8-9). Slot b only.
- Pre-flash aborts: revert any submodule edits; on-device remove the staged modules
  (`rm -rf /lib/modules/$(uname -r)/kernel/drivers/gpu` + the dispcc file; `depmod -a`) or just
  reboot (ramdisk rootfs resets anyway).

## Open decisions (need user input before/at execution)
1. **Success state**: console-VISIBLE vs controlled-DARK? cmdline is `console=null`, so a visible
   console may need an extra `console=`/fbcon binding decision. This drives P3 step 4 and the
   P5 acceptance criterion.
2. **Upstream**: commit the (already-correct) DTS confirmation + the new loader/staging to the
   submodule and push to GitHub so future clean builds reproduce this, or keep local-only?
3. **Access**: restore SSH (reinstall keys over serial) or stay serial-driven for this effort?