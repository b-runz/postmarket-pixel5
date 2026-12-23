# Plan: ADB interface — replace the usb0 network with ADB

> Branch: `adb-interface`. Status: **spec only, nothing implemented or tested on
> the phone yet.** Items marked **[verify]** are assumptions that the Phase 0
> spike must confirm before any package change.

## Goal

After boot, the host talks to the Pixel 5 over exactly one channel: ADB over
the USB cable (`adb shell`, `adb push` / `adb pull`). The CDC-NCM `usb0`
network (`172.16.42.1`), `unudhcpd`, the host-side NAT and the SSH-based steps
of `scripts/build-and-flash.sh` are removed.

Decisions taken with the owner (2026-12-23):

| Question | Decision |
|---|---|
| Outbound network on the phone (apk, time) | `adb reverse` to a host-side HTTP proxy; time is pushed by the host. Comparison with RNDIS + DHCP below. |
| Initramfs | Not modified. Upstream `postmarketos-initramfs` still brings up its NCM gadget during boot; the main system replaces it. |
| SSH | `sshd` stays installed as a fallback. With no usb0 it is unreachable over USB unless a network function or Wi-Fi is added later. |

## Current state (what this replaces)

- `postmarketos-initramfs` creates gadget `g1` with `ncm.usb0`, assigns
  `172.16.42.1/16`, starts `unudhcpd`, and starts the debug shell's telnet
  server on failure. The gadget and `unudhcpd` survive `switch_root`.
- `device-google-redfin` installs `unudhcpd.usb0` in the boot runlevel,
  `40-pmos-default-route.start` (default route via `172.16.42.2`) and
  `50-pmos-time-sync.start` (NTP over the host NAT link).
- `scripts/build-and-flash.sh` uses SSH for step 7 (RESTART2 to fastboot) and
  step 9 (boot wait), and lists `sshpass` as a host prerequisite.
- Kernel config already has what ADB needs, built in: `CONFIG_USB_DWC3_QCOM=y`
  (dual role), `CONFIG_USB_CONFIGFS=y`, `CONFIG_USB_CONFIGFS_F_FS=y`,
  `CONFIG_USB_F_FS=y`, `CONFIG_CONFIGFS_FS=y`. **No kernel or kernel-config
  change.**

## Design

### Phone side

**1. New OpenRC service in `device-google-redfin`** (working name
`adb-gadget`, boot runlevel, supervised with `supervise-daemon` so a crashed
`adbd` is restarted). One helper script, run as root, does in this order:

1. Stop what the initramfs left behind: kill any `unudhcpd`, write an empty
   string to `g1/UDC`, remove every function link and function under
   `/sys/kernel/config/usb_gadget/g1`, remove `g1`.
2. Create the ADB gadget: `g1` with the pmOS USB IDs and strings (same identity
   the initramfs used), one configuration containing `ffs.adb` only.
3. `mount -t functionfs adb /dev/usb-ffs/adb`. The FunctionFS instance name must
   match the part after `ffs.`.
4. Start `adbd`. It must open `ep0` and the bulk endpoints before the gadget is
   bound.
5. Bind: write the UDC name (first entry of `/sys/class/udc`, overridable in
   `/etc/conf.d/adb-gadget`) to `g1/UDC`.

The helper stays in the foreground for the life of `adbd`; on stop it unbinds
and unmounts so the service can restart cleanly.

**2. Device package cleanup** — remove `unudhcpd-usb0.conf`,
`pmos-default-route.start`, `pmos-time-sync.start`, the `unudhcpd.usb0` service
symlink and the `unudhcpd` / `unudhcpd-openrc` dependencies; add `adbd`;
bump `pkgrel`; regenerate `sha512sums`.

**3. Host authorization** — AOSP `adbd` normally requires the RSA public key of
the host to be authorized, and without an Android framework nothing shows an
allow dialog. The owner's host public key (`~/.android/adbkey.pub`) is
therefore shipped in the device package and installed where `adbd` reads
authorized keys. The key is public, so committing it breaks no secret rule; a
new host needs a package rebuild with its key added.

**4. Outbound network through `adb reverse`**

- Host runs a plain HTTP forward proxy on its loopback (for example tinyproxy
  on `127.0.0.1:8888`) and runs `adb reverse tcp:8888 tcp:8888`. From the phone
  the proxy is `http://127.0.0.1:8888`.
- Phone sets `http_proxy` (and `no_proxy=127.0.0.1,localhost`) in
  `/etc/profile.d/`. It is harmless when no host is attached: connections are
  refused quickly.
- The proxy resolves mirror host names, so the phone needs no DNS.
- Time replaces `50-pmos-time-sync.start`: after `adb wait-for-device` the host
  runs `date -u -s @<epoch>` over `adb shell`. NTP is UDP and cannot cross an
  `adb reverse` tunnel.

### Host side (`scripts/build-and-flash.sh`)

| Step | Now | With ADB |
|---|---|---|
| 7. Enter fastboot | `sshpass` + SSH + `sudo -S python3` RESTART2 | Same RESTART2 call through `adb shell`, no password. `adb reboot bootloader` may be simpler; **[verify]** the standalone `adbd` supports it. |
| 9. Boot wait | Poll `172.16.42.1` + SSH | `adb wait-for-device`, then `adb shell uname -r` and the same slot / digest query |
| After boot | Nothing | `adb reverse` + time push |

Also: drop `DEVICE_IP` and `sshpass` from the prerequisites; add the adb client
(`android-tools-adb` or the host distro's equivalent) and the proxy; the phone
must be the only attached adb device or be selected with `ANDROID_SERIAL`.
`PMOS_PASSWORD` stays because `pmbootstrap install` still sets it for the
kept sshd.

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

## adb reverse versus RNDIS + DHCP

Both keep ADB as the only way the host operates the phone. The difference is
what else the gadget carries.

| | ADB only + `adb reverse` (chosen) | ADB + network function (RNDIS or NCM), host runs DHCP + NAT |
|---|---|---|
| USB functions on the phone | 1 (`ffs.adb`) | 2 (`ffs.adb` + network) |
| Phone network setup | none | DHCP client (`udhcpc`) on the USB interface |
| Host setup | HTTP proxy on loopback, one `adb reverse` | DHCP server + NAT (NetworkManager shared mode, or dnsmasq + nftables) |
| Protocols | TCP only; each forwarded port is set up by hand | Any IP protocol, any port |
| apk, HTTP(S) mirrors | Works through the proxy **[verify]** apk's proxy handling | Works natively |
| Time | Pushed by the host over `adb shell` | NTP works |
| SSH fallback | Unreachable | Reachable again over USB |
| Named-interface dependence | No interface name anywhere | A `usb0` again |

- **What is simplest:** the effort is similar in count (one host piece and one
  phone piece each). `adb reverse` is the least work on the phone (no IP
  configuration at all) and removes `unudhcpd`, the NAT script and the route
  script. Host DHCP is the less special-purpose solution and becomes the
  simpler one as soon as UDP, a second port or the SSH fallback over USB is
  wanted.
- **RNDIS or NCM:** if a network function is added later, use NCM rather than
  RNDIS. pmOS made NCM the default in 2023 and RNDIS is deprecated on recent
  Windows and Linux hosts.
- **Reversibility:** the gadget is configfs. Adding `ncm.usb0` next to `ffs.adb`
  later is a few lines in the same helper plus a DHCP client, so this choice
  does not lock anything in.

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
5. Record the host `dmesg` when the gadget switches from NCM to ADB on the same
   serial number. The host may log `device firmware changed` and re-enumerate;
   confirm `adb` still finds the device, otherwise use a distinct serial number
   for the ADB gadget.
6. Check whether the initramfs has a kernel-commandline switch to skip its USB
   network. If one exists, setting it avoids the NCM phase during boot
   entirely; if not, accept the short NCM phase.
7. Check whether `usbmux` / `usbmode` is installed in the rootfs and whether it
   acts on `g1`.

Exit: a written answer for each **[verify]** item above, or a recorded blocker.

### Phase 1 — ADB next to the network (safe to test)

Add the gadget service with `ffs.adb` **and** `ncm.usb0` so SSH stays available
while ADB is proven. Switch `build-and-flash.sh` steps 7 and 9 to adb. Exit:
`scripts/build-and-flash.sh` completes with no SSH use, on three consecutive
runs including one initiated while the phone is running pmOS.

### Phase 2 — ADB only

Remove the NCM function, `unudhcpd`, the route and time scripts; add the proxy
and time push. Exit: fresh flash from a clean clone reaches `adb shell`; no
`usb0` in `ip link`; `apk add` / `apk update` succeed through the reverse proxy;
the clock is set; the Phase 2 HEVC checks pass when run through `adb push`,
`adb shell` and `adb pull`.

### Phase 3 — Documentation

Update `README.md` (goal line, prerequisites, steps 7 and 9, quirks),
`docs/HEVC-RESULTS.md` commands, and the flash `README.txt` produced by the CI
workflow if it mentions SSH. Historical evidence in `docs/evidence/H3`–`H6`
stays as recorded.

## Files

| File | Change |
|---|---|
| `apkbuilds/device/testing/device-google-redfin/APKBUILD` | dependencies, `source=`, install lines, `pkgrel`, `sha512sums` |
| `…/device-google-redfin/adb-gadget` (new) | OpenRC init script |
| `…/device-google-redfin/pmos-usb-adb` (new) | gadget helper |
| `…/device-google-redfin/adb_keys` (new) | authorized host public key(s) |
| `…/device-google-redfin/adb-proxy.sh` (new) | `/etc/profile.d/` proxy settings |
| `…/device-google-redfin/unudhcpd-usb0.conf`, `pmos-default-route.start`, `pmos-time-sync.start` | removed in Phase 2 |
| `apkbuilds/testing/adbd/APKBUILD` | only if Alpine's package is not usable |
| `scripts/build-and-flash.sh` | steps 7, 9, reverse + time push, prerequisites |
| `README.md`, `docs/HEVC-RESULTS.md`, `.github/workflows/build-images.yml` | Phase 3 |

Not touched: kernel source and config, `deviceinfo` (flash method stays
`fastboot`), `scripts/avb-sign.sh`, `plan/finish-plan.md`.

## Risks and recovery

- **No way in if ADB fails after the initramfs.** SSH is then unreachable too.
  The bootloader is always reachable with Power + Volume Down, so recovery is
  a reflash of the last signed boot set; Phase 1 exists to avoid needing it.
  The initramfs debug shell (`pmos.debug-shell` on the cmdline, telnet over
  its usb0) is unaffected because the initramfs is not modified. Never relock
  the bootloader.
- **Privilege model.** Which user `adb shell` runs as is decided in Phase 0.
  The scripts need root for RESTART2 and `date`; if `adbd` drops privileges,
  they go through `su`. Security is comparable to today's password-only SSH on
  a USB-only link, and stronger if key authorization is the only way in.
- **Unconfirmed slot.** Existing quirk: an unconfirmed slot drops to fastboot
  after a reboot. Unchanged by this plan.
- **Rollback.** Revert the branch; `master` keeps the NCM / SSH flow.
