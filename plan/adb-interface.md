# Plan: RNDIS USB network, no ADB

> Branch: `adb-interface` (the name is kept; ADB was dropped, see below).
> Status: **spec only, nothing implemented or tested on the phone yet.**
> Items marked **[verify]** must be confirmed on the phone before the change
> is committed to the device package.

## Decision

**ADB is dropped.** It was evaluated as a replacement for how the host reaches
the phone. With the USB network in place, SSH already gives the shell, file
transfer and the reboot-to-fastboot step, so ADB would add a daemon, a gadget
change and a host-key setup for nothing. Decided with the owner, 2026-12-23.

**What remains is one change:** the USB network function of the gadget
switches from CDC-NCM to RNDIS, set with
`deviceinfo_usb_network_function="rndis.usb0"`.

## What changes and what stays

| | Now | After |
|---|---|---|
| USB network function | `ncm.usb0` (pmOS default) | `rndis.usb0` |
| Phone address | `172.16.42.1/16` on `usb0` | same |
| DHCP | `unudhcpd` on the phone offers the host `172.16.42.2` | same |
| Host side | static `172.16.42.2` + NAT | same |
| How the host reaches the phone | SSH | SSH, unchanged |
| `scripts/build-and-flash.sh` | — | unchanged |

- **No kernel work.** The config already has the RNDIS gadget function built
  in (`CONFIG_USB_CONFIGFS_RNDIS=y`, `CONFIG_USB_F_RNDIS=y`).
  `CONFIG_USB_NET_RNDIS_HOST` being off only concerns the phone acting as a
  USB host, which it does not do here.
- **Interface name.** pmOS reads the interface name from the gadget function;
  for RNDIS it is `usb0` as well **[verify]**. The `unudhcpd.usb0` service and
  the two `local.d` scripts depend on that name.
- **Host driver.** Linux hosts handle an RNDIS gadget with the `cdc_ether` or
  `rndis_host` driver **[verify]** on the actual host.

## Steps

### 1. Test on the running phone (no package change)

Override the variable without touching packaged files, then rebuild the
initramfs, as pmOS documents for this switch:

```sh
echo 'deviceinfo_usb_network_function="rndis.usb0"' | sudo tee -a /etc/deviceinfo
sudo mkinitfs
```

Reboot and check over SSH, saving the output to `docs/evidence/R1/`:

1. `/etc/deviceinfo` in the running system and in the initramfs show the
   RNDIS line **[verify]** that the override wins over the packaged file.
2. `cat /sys/kernel/config/usb_gadget/g1/functions/rndis.usb0/ifname` is
   `usb0`.
3. `ip -4 addr show usb0` still has `172.16.42.1/16`; `pidof unudhcpd` finds
   the server for `usb0`.
4. On the host: the USB ethernet interface comes up with `172.16.42.2`, ping
   and SSH to `172.16.42.1` work, and `ip route` on the phone has the default
   route via `172.16.42.2`.
5. `date` on the phone is no longer 1970 after boot (the NTP script ran).

This edit lives only on that phone and is lost on the next flash; it is for
testing only.

### 2. Make it part of the distribution

Add the line to the committed deviceinfo of the device package
(`apkbuilds/device/testing/device-google-redfin/deviceinfo`, the
`deviceinfo_usb_network_function` key exists in `deviceinfo_schema.toml`),
bump `pkgrel` in the APKBUILD and regenerate `sha512sums`:

```sh
PMB_CHANNELS_CFG=configs/channels.cfg pmbootstrap -c configs/pmbootstrap.cfg checksum device-google-redfin
```

`pmbootstrap install` rebuilds the initramfs with it. No hand-edit of the
rootfs image is involved.

### 3. Verify from a clean clone

Run `scripts/build-and-flash.sh` in the default clean mode and repeat the
checks of step 1 on the freshly flashed phone, plus the existing boot check
(uname, slot, vbmeta digest) and one HEVC decode comparison. Save the results
under `docs/evidence/R1/`. They are the first reference run with RNDIS; the
H3–H6 reference runs used NCM.

### 4. Documentation

State in `README.md` that this device uses RNDIS instead of the pmOS default
NCM, and why. Historical evidence in `docs/evidence/H3`–`H6` stays as
recorded.

## Files

| File | Change |
|---|---|
| `apkbuilds/device/testing/device-google-redfin/deviceinfo` | add `deviceinfo_usb_network_function="rndis.usb0"` with a comment |
| `apkbuilds/device/testing/device-google-redfin/APKBUILD` | `pkgrel`, `sha512sums` |
| `README.md`, `docs/evidence/R1/` | documentation, evidence |

Not touched: kernel source and config, `scripts/`, the other files of the
device package, `plan/finish-plan.md`.

## Notes

- **Why RNDIS.** The owner's choice. NCM is the pmOS default since 2023 and
  works on recent Windows and Linux hosts; RNDIS is deprecated on recent
  Windows. Switching back is removing the one line.
- **DHCP direction.** This plan keeps DHCP as it is today (the phone serves the
  host). A DHCP server on the host side is not part of it.
- **Risk.** If the host cannot use the RNDIS function, the phone is unreachable
  over USB after the initramfs starts. Recovery is the bootloader (Power +
  Volume Down) and a reflash with the line removed. The test in step 1 is
  run first for that reason. Never relock the bootloader.
- **Rollback.** Remove the line, bump `pkgrel`, reinstall.
