# Plan: ADB interface — the host operates the phone over ADB only

> Branch: `adb-interface`. Status: **spec only, nothing implemented or tested on
> the phone yet.** Items marked **[verify]** are assumptions that the Phase 0
> spike must confirm before any package change.

## Goal

After boot, the host works on the Pixel 5 through exactly one interface: ADB
over the USB cable (`adb shell`, `adb push` / `adb pull`, reboot to fastboot).
The SSH-based steps of `scripts/build-and-flash.sh` are replaced by adb.

The USB network (`usb0`) stays, as a plain uplink for the phone's own traffic
(apk, NTP). It needs no host-side proxy, and the network setup that is proven
in `docs/evidence/H3`–`H6` is not changed.

Decisions with the owner (2026-12-23, revised the same day):

| Question | Decision |
|---|---|
| How the host talks to the phone | ADB only. SSH is no longer used by the scripts. |
| Outbound network on the phone | Over `usb0`, as today. No `adb reverse`, no reverse proxy. |
| USB gadget | One gadget with two functions: the existing network function plus ADB. |
| Initramfs | Not modified. |
| SSH | `sshd` stays installed and stays reachable over `usb0`, as a fallback. |

## Current state (what this changes, and what it keeps)

Kept as is:

- `postmarketos-initramfs` creates gadget `g1` with the network function,
  assigns `172.16.42.1/16` to `usb0`, and starts `unudhcpd`, which offers the
  host `172.16.42.2`. The gadget and `unudhcpd` survive `switch_root`.
- `device-google-redfin` installs `unudhcpd.usb0`, `40-pmos-default-route.start`
  (default route via `172.16.42.2`) and `50-pmos-time-sync.start`.
- The host NATs the phone's traffic over `172.16.42.2`.

Changed:

- `scripts/build-and-flash.sh` step 7 (RESTART2 to fastboot) and step 9 (boot
  wait) use SSH and `sshpass`. They move to adb.

No kernel work: the config already has, built in, `CONFIG_USB_DWC3_QCOM=y`
(dual role), `CONFIG_USB_CONFIGFS=y`, `CONFIG_USB_CONFIGFS_F_FS=y`,
`CONFIG_USB_F_FS=y` and `CONFIG_CONFIGFS_FS=y`.

## Design

### Phone side

**1. New OpenRC service in `device-google-redfin`** (working name `adb-gadget`,
boot runlevel, supervised with `supervise-daemon` so a crashed `adbd` is
restarted). One helper script, run as root:

1. Find the gadget left by the initramfs at `/sys/kernel/config/usb_gadget/g1`
   and its configuration. Write an empty string to `g1/UDC` to unbind it.
2. Create `functions/ffs.adb` and link it into the existing configuration next
   to the network function. The network function, the USB IDs and the strings
   are not touched.
3. `mount -t functionfs adb /dev/usb-ffs/adb`. The FunctionFS instance name must
   match the part after `ffs.`.
4. Start `adbd`. It must open `ep0` and the bulk endpoints before the gadget is
   bound.
5. Bind again: write the UDC name (first entry of `/sys/class/udc`, overridable
   in `/etc/conf.d/adb-gadget`) to `g1/UDC`.

The helper stays in the foreground for the life of `adbd`. On stop it unbinds,
removes only `ffs.adb`, binds again and unmounts, so the network keeps working
without the service.

**2. Device package** — add the `adbd` dependency, the service, the helper and
the authorized host key file; bump `pkgrel`; regenerate `sha512sums`. The
network files stay.

**3. Host authorization** — AOSP `adbd` normally requires the RSA public key of
the host to be authorized, and without an Android framework nothing shows an
allow dialog. The owner's host public key (`~/.android/adbkey.pub`) is
therefore shipped in the device package and installed where `adbd` reads
authorized keys. The key is public, so committing it breaks no secret rule; a
new host needs a package rebuild with its key added.

**4. Network** — no change. `usb0`, `unudhcpd`, the default route and the NTP
script stay, and the host keeps NATing. Nothing is forwarded through adb.

### Host side (`scripts/build-and-flash.sh`)

| Step | Now | With ADB |
|---|---|---|
| 7. Enter fastboot | `sshpass` + SSH + `sudo -S python3` RESTART2 | Same RESTART2 call through `adb shell`, no password. `adb reboot bootloader` may be simpler; **[verify]** the standalone `adbd` supports it. |
| 9. Boot wait | Poll `172.16.42.1` + SSH | `adb wait-for-device`, then `adb shell uname -r` and the same slot / digest query |

The poll of `172.16.42.1` can stay as an optional check that the network came
up. Drop `sshpass` from the prerequisites; add the adb client
(`android-tools-adb` or the host distro's equivalent). The phone must be the
only attached adb device, or be selected with `ANDROID_SERIAL`. `PMOS_PASSWORD`
stays because `pmbootstrap install` still sets it for the kept sshd.

Partitions flashed, the AVB step, build modes and `IMAGES_ONLY` / CI are
unchanged.

## Where `adbd` comes from

Alpine's `android-tools-adb` contains only the `adb` client. Options:

| Option | Cost | Note |
|---|---|---|
| Alpine `testing/adbd` (`0_git20261018-r0`, aarch64) | 41 KiB, but depends on `art_standalone` (18 MiB download, 28 MiB installed) | Fastest prototype. It ships `/usr/bin/adbd` only, no service. **[verify]** that pmbootstrap's chroot and rootfs have Alpine's `testing` repository enabled; otherwise a local aport is required. |
| Own aport `apkbuilds/testing/adbd` | Build work: AOSP adbd patched for musl | Self-contained, no ART dependency. Debian's `android-platform-tools` packaging builds `adbd` from the same source as `adb`, and qualcomm-linux ships it with a gadget script (`adbd-usb-gadget`) that is a good reference. |

Decision after the Phase 0 spike: start with Alpine's package, switch to an
aport only if the ART dependency or the repository question is a problem.

## Network function: NCM (kept) or RNDIS

The existing gadget uses CDC-NCM and works on this host, so the plan keeps it.
Switching to RNDIS is one line in `deviceinfo`
(`deviceinfo_usb_network_function="rndis.usb0"`) and a rebuilt initramfs; it is
only worth doing if another host (for example an older Windows machine)
recognizes RNDIS but not NCM. Recent Windows and Linux support NCM, and pmOS
made NCM its default in 2023.

## Rollout (each phase ends with a commit on this branch, no push)

### Phase 0 — Spike, no package changes (results go to `docs/evidence/ADB-1/`)

On the running phone over the current SSH path, by hand:

1. Install the candidate `adbd`; run the gadget steps from the design by hand.
2. Record: does `adb devices` show the phone and does `adb shell` work; the
   output of `adb shell id` (root, or Android's `shell` uid 2000 after dropping
   privileges).
3. Record how host keys are authorized (which file or environment variable the
   built `adbd` reads).
4. Record whether `adb reboot bootloader` reaches fastboot.
5. Record the host `dmesg` when the gadget is rebound with the extra function.
   The host may log `device firmware changed` and re-enumerate; confirm both
   `adb` and the network interface come back, otherwise use a distinct serial
   number for the ADB configuration.
6. Check whether `usbmux` / `usbmode` is installed in the rootfs and whether it
   reacts to the gadget being unbound and rebound.

Exit: a written answer for each **[verify]** item above, or a recorded blocker.

### Phase 1 — ADB next to the network

Add the gadget service to the device package and switch `build-and-flash.sh`
steps 7 and 9 to adb. Exit: `scripts/build-and-flash.sh` completes with no SSH
use, on three consecutive runs including one initiated while the phone is
running pmOS, with `usb0` networking still working in each run.

### Phase 2 — Acceptance through adb only

Run the HEVC checks with `adb push`, `adb shell` and `adb pull`. Exit: they
match the reference values in `docs/evidence/H6/`, and nothing the host runs
against the phone uses SSH or scp any more.

### Phase 3 — Documentation

Update `README.md` (prerequisites, steps 7 and 9, quirks) and
`docs/HEVC-RESULTS.md` commands. Historical evidence in
`docs/evidence/H3`–`H6` stays as recorded.

## Files

| File | Change |
|---|---|
| `apkbuilds/device/testing/device-google-redfin/APKBUILD` | `adbd` dependency, new files in `source=` and `package()`, `pkgrel`, `sha512sums` |
| `…/device-google-redfin/adb-gadget` (new) | OpenRC init script |
| `…/device-google-redfin/pmos-usb-adb` (new) | gadget helper |
| `…/device-google-redfin/adb_keys` (new) | authorized host public key(s) |
| `apkbuilds/testing/adbd/APKBUILD` | only if Alpine's package is not usable |
| `scripts/build-and-flash.sh` | steps 7 and 9, prerequisites |
| `README.md`, `docs/HEVC-RESULTS.md` | Phase 3 |

Not touched: kernel source and config, `deviceinfo`, the network files of the
device package, `scripts/avb-sign.sh`, `plan/finish-plan.md`.

## Risks and recovery

- **No way in if ADB fails after the initramfs.** SSH over `usb0` is still the
  fallback, and the initramfs debug shell (`pmos.debug-shell` on the cmdline,
  telnet over its `usb0`) is unaffected. The last resort stays the bootloader
  (Power + Volume Down) and a reflash of the last signed boot set. Never relock
  the bootloader.
- **Gadget rebind.** Unbinding and rebinding `g1` briefly interrupts the
  network once per boot. If the host does not recover the device, Phase 0 item
  5 shows it before any package change.
- **Privilege model.** Which user `adb shell` runs as is decided in Phase 0.
  The scripts need root for RESTART2; if `adbd` drops privileges, they go
  through `su`.
- **Unconfirmed slot.** Existing quirk: an unconfirmed slot drops to fastboot
  after a reboot. Unchanged by this plan.
- **Rollback.** Revert the branch; `master` keeps the SSH flow.
