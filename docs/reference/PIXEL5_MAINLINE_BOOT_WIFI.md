# Pixel 5 Mainline Bring-Up: Boot + WiFi Only

This guide is the shortest sensible path to getting a Pixel 5 (`redfin`) to boot a mainline kernel and then bring up WiFi with `ath11k`.

Scope:

- boot a mainline kernel on Pixel 5
- use a very small Alpine userspace first
- get onboard WiFi working

Out of scope:

- display
- cameras
- audio
- sensors
- modem
- Android userspace compatibility
- full postmarketOS packaging until after basic boot works

This is written against the device information already present in:

- `/home/brj/source/redfin-msm-qpr1/arch/arm64/boot/dts/google/lito-redbull-common.dtsi`
- `/home/brj/source/redfin-msm-qpr1/arch/arm64/boot/dts/google/lito-redbull-memory.dtsi`
- `/home/brj/source/redfin-msm-qpr1/arch/arm64/boot/dts/google/lito-redfin-usb.dtsi`
- `/home/brj/source/redfin-msm-qpr1/drivers/net/wireless/cnss2/bus.h`
- `/home/brj/source/redfin-msm-qpr1/drivers/bluetooth/bluetooth-power.c`

Important device facts taken from that tree:

- SoC is `sm7250` / `lito`
- storage is UFS
- USB-C/PMIC stack is `pm8150`, `pm8150l`, `pm8150a`, `pm7250b`
- WiFi chipset is very likely `QCA6390`
- downstream vendor WiFi uses `cnss2` + `qcacld-3.0`, but mainline target should be `ath11k`

`QCA6390` is not guessed blindly here:

- `/home/brj/source/redfin-msm-qpr1/drivers/net/wireless/cnss2/bus.h` contains device ID `0x1101` for `QCA6390`
- `/home/brj/source/redfin-msm-qpr1/drivers/bluetooth/bluetooth-power.c` matches `compatible = "qca,qca6390"`

## 1. Strategy

Do this in two phases.

Phase 1:

- boot a mainline kernel
- mount a tiny Alpine rootfs or initramfs
- ignore everything non-essential

Phase 2:

- enable PCIe root complex
- add the `QCA6390` endpoint node
- load `ath11k_pci`

Do not start with display. Do not start with full postmarketOS packaging. Boot first.

## 2. What To Reuse From Downstream

From the downstream DTS, only carry over the board description that matters for early boot:

- compatible string and board identity
- reserved memory that is still needed for safe boot logs
- UFS supply wiring
- minimal USB-C power/input path
- volume-up key for recovery/debug

Concrete downstream details already visible:

- volume up key is on `pm8150l_gpios 5`
- UFS PHY supplies use `pm8150_l5` and `pm8150_l9`
- UFS host uses `pm8150a_l7` and `pm8150_s4`
- optional SD card GPIO is `tlmm 69`, but Pixel 5 does not need SD bring-up
- downstream reserved memory adds `ramoops`

Do not carry over:

- display nodes
- camera nodes
- vendor thermal policy
- CNSS/ICNSS nodes
- giant Android reserved-memory carveouts unless mainline proves they are needed

For first boot, `ramoops` is worth keeping. Most of the other downstream carveouts are not.

## 3. Create A Minimal Mainline Device Tree

In your mainline kernel tree, add a new board DTS for Pixel 5.

Suggested name:

- `arch/arm64/boot/dts/qcom/sm7250-google-redfin.dts`

This filename is an inference. Mainline naming may differ slightly in your kernel version.

Base it on:

- the upstream `sm7250` SoC `.dtsi`
- upstream PMIC `.dtsi` files for `pm8150`, `pm8150a`, `pm8150l`, `pm7250b`

Your first DTS should contain only:

- root node with `model` and `compatible`
- memory node
- `chosen`
- `reserved-memory` with `ramoops`
- `gpio-keys` for volume-up
- UFS PHY + UFS host supply hookups
- minimal USB-C / charger connector description if needed for stable power
- PCIe root complex enabled

Do not add display or touchscreen.

### Minimal DTS shape

Use this as a skeleton, not as a copy-paste final DTS:

```dts
/dts-v1/;

#include "sm7250.dtsi"
/* include the upstream PMIC dtsi files used by your kernel version */

/ {
	model = "Google Pixel 5";
	compatible = "google,redfin", "qcom,sm7250";

	chosen {
		bootargs = "clk_ignore_unused pd_ignore_unused";
	};

	gpio-keys {
		compatible = "gpio-keys";

		vol_up {
			label = "volume_up";
			linux,code = <115>;
			gpios = <&pm8150l_gpios 5 GPIO_ACTIVE_LOW>;
			wakeup-source;
		};
	};
};

&ufsphy_mem {
	status = "okay";
	vdda-phy-supply = <&pm8150_l5>;
	vdda-pll-supply = <&pm8150_l9>;
};

&ufshc_mem {
	status = "okay";
	vcc-supply = <&pm8150a_l7>;
	vccq2-supply = <&pm8150_s4>;
};
```

Use the downstream file below as the reference for those UFS rails:

- `/home/brj/source/redfin-msm-qpr1/arch/arm64/boot/dts/google/lito-redbull-common.dtsi`

## 4. Keep Reserved Memory Minimal

For first mainline boot, only keep what helps you debug crashes.

Add:

- `ramoops`
- one `reserved-memory` region for it

Use the downstream file only as a map:

- `/home/brj/source/redfin-msm-qpr1/arch/arm64/boot/dts/google/lito-redbull-memory.dtsi`

Do not port these on day one:

- `modem_wlan_mem`
- PIL firmware carveouts
- display splash regions
- Google-specific debug metadata pools

Reason:

- those regions exist for the downstream Android stack
- they are not automatically required by a simple mainline boot
- `ath11k` should not need the downstream `cnss2` reserved-memory model

If mainline later crashes because a carveout is genuinely required, add it then.

## 5. Kernel Config: Only Enable What You Need

Start from an upstream ARM64 defconfig, then add the minimum required options.

Core:

- `CONFIG_ARM64=y`
- `CONFIG_ARCH_QCOM=y`
- `CONFIG_SERIAL_QCOM_GENI=y`
- `CONFIG_SERIAL_QCOM_GENI_CONSOLE=y`
- `CONFIG_PINCTRL_QCOM=y`
- `CONFIG_QCOM_RPMH=y`
- `CONFIG_INTERCONNECT_QCOM=y`
- `CONFIG_QCOM_COMMAND_DB=y`
- `CONFIG_QCOM_AOSS_QMP=y`
- `CONFIG_QCOM_PDC=y`
- `CONFIG_PM=y`

Storage and boot:

- `CONFIG_SCSI_UFSHCD=y`
- `CONFIG_SCSI_UFS_QCOM=y`
- `CONFIG_PHY_QCOM_QMP_UFS=y`
- `CONFIG_EXT4_FS=y`
- `CONFIG_F2FS_FS=y`
- `CONFIG_DEVTMPFS=y`
- `CONFIG_DEVTMPFS_MOUNT=y`

USB:

- `CONFIG_USB_XHCI_HCD=y`
- `CONFIG_USB_DWC3=y`
- `CONFIG_USB_DWC3_QCOM=y`
- `CONFIG_TYPEC=y`
- `CONFIG_TYPEC_TCPM=y`
- `CONFIG_QCOM_PMIC_TYPEC=y`
- `CONFIG_QCOM_PMIC_PDCHARGER_ULOG=y` if your tree has it

PCIe and WiFi:

- `CONFIG_PCI=y`
- `CONFIG_PCIE_QCOM=y`
- `CONFIG_MHI_BUS=y`
- `CONFIG_MHI_BUS_PCI_GENERIC=y`
- `CONFIG_ATH11K=y`
- `CONFIG_ATH11K_PCI=y`
- `CONFIG_ATH11K_DEBUGFS=y`
- `CONFIG_FW_LOADER=y`

Debug:

- `CONFIG_PSTORE=y`
- `CONFIG_PSTORE_RAM=y`
- `CONFIG_MAGIC_SYSRQ=y`
- `CONFIG_DEBUG_FS=y`

Avoid loading the config with unrelated device drivers. Keep it small.

## 6. Build A Tiny Alpine Userspace First

Do not jump into full postmarketOS immediately.

Use one of these:

1. Alpine minirootfs on an ext4 root partition
2. Alpine-based initramfs with BusyBox, `udev`, `wpa_supplicant`, and firmware

The fastest path is a small initramfs.

Minimum contents:

- `/init`
- BusyBox
- `mdev` or `udev`
- `mount`
- `ip`
- `wpa_supplicant`
- `udhcpc`
- firmware under `/lib/firmware`

If you prefer a disk rootfs, keep the initramfs tiny and pass:

```text
root=/dev/sdaX rootwait rw
```

If you do not know your block device mapping yet, start with an initramfs shell and inspect `/sys/block` first.

## 7. Build The Kernel

Example:

```bash
make ARCH=arm64 defconfig
make ARCH=arm64 menuconfig
make ARCH=arm64 -j$(nproc) Image.gz dtbs
```

Expected outputs:

- `arch/arm64/boot/Image.gz`
- your `redfin` DTB

If your boot flow wants an uncompressed kernel, use `Image` instead of `Image.gz`.

## 8. Boot It Without Flashing First

Use temporary boot, not permanent flashing.

Recommended approach:

1. Leave stock Android partitions in place.
2. Keep stock `vendor_boot` on the phone.
3. Build a test `boot.img` containing:
   - mainline kernel
   - your initramfs
   - your DTB if your boot tooling expects it
4. Use `fastboot boot` first.

Why this matters:

- you avoid bricking the daily slot
- you can iterate quickly
- vendor firmware blobs already present on the device remain available

Because Pixel boot image parameters vary by Android generation, extract the stock image metadata first with `unpack_bootimg` and mirror the header version, page size, and command line layout when generating your test image.

## 9. First-Boot Success Criteria

Your first milestone is not networking. It is:

- kernel decompresses
- device tree is accepted
- initramfs runs
- you get a shell
- UFS is stable enough to mount storage if needed

If that fails:

1. strip the DTS back further
2. keep only SoC, PMIC, memory, `chosen`, UFS
3. remove all optional board devices
4. read `ramoops` after reboot

## 10. Bring Up PCIe Before WiFi

Do not add the WiFi endpoint until the PCIe root complex is alive.

Next milestone:

- enable the correct Qualcomm PCIe controller in DTS
- confirm link training
- confirm the endpoint enumerates on the bus

From here, your test is simple:

```bash
lspci -nn
```

You want to eventually see Qualcomm Atheros device `17cb:1101`, which matches `QCA6390` in:

- `/home/brj/source/redfin-msm-qpr1/drivers/net/wireless/cnss2/bus.h`

If the root complex does not come up, solve that before touching `ath11k`.

## 11. Add The WiFi Endpoint

Once PCIe works, add only the upstream-style `QCA6390` endpoint node and required power/reset wiring.

Directionally, the node should be:

- under the correct PCIe root complex
- compatible with `qcom,qca6390`
- wired for MHI
- supplied by the board regulators actually used for the WLAN rail

Do not try to port downstream `cnss2` glue into mainline.

For this project, the rule is:

- downstream `cnss2` is a reference
- upstream target is `ath11k_pci`

Also do not import downstream `modem_wlan_mem` unless `ath11k` proves it needs some specific memory region. Usually that is the wrong direction for mainline.

## 12. Install Firmware Early

Put the `ath11k` firmware into the initramfs or Alpine rootfs before testing WiFi.

You need the `QCA6390` firmware directory under:

```text
/lib/firmware/ath11k/QCA6390/hw2.0/
```

Make sure the board file is present too:

- `board-2.bin`

If firmware is missing, the driver may probe the PCI device but fail to start the radio.

## 13. Load WiFi In The Simplest Possible Way

Once PCIe enumeration works:

```bash
modprobe mhi_pci_generic
modprobe ath11k_pci
dmesg | tail -n 200
```

Expected result:

- firmware loads
- `wlan0` or similar interface appears

Then:

```bash
ip link set wlan0 up
wpa_supplicant -B -i wlan0 -c /etc/wpa_supplicant/wpa_supplicant.conf
udhcpc -i wlan0
```

## 14. What To Debug If WiFi Fails

If `lspci` does not show the device:

- PCIe root complex is still wrong
- endpoint reset or enable GPIO may be missing
- WLAN rail may be off

If `lspci` works but `ath11k` fails:

- firmware path is wrong
- board file is missing
- MHI is not up
- your endpoint DTS node is incomplete

If the driver probes then crashes:

- remove all downstream-only memory carveouts
- keep the DTS minimal
- inspect `dmesg`
- inspect `ramoops`

## 15. Only After That, Wrap It In postmarketOS

Once you have:

- mainline boot
- Alpine shell
- PCIe
- working `ath11k`

then create the proper postmarketOS device package.

At that point, postmarketOS becomes packaging work, not board bring-up work.

The pmOS package should initially contain only:

- your kernel package
- your DTB
- firmware package
- a tiny userspace

Do not add display or extra device enablement until the boot-plus-WiFi baseline is stable.

## 16. Recommended Bring-Up Order

1. New `redfin` DTS with only UFS, PMIC, memory, and key input.
2. Boot a mainline kernel with a tiny Alpine initramfs.
3. Confirm shell access and persistent crash logs.
4. Enable the correct PCIe controller.
5. Confirm `17cb:1101` appears on PCIe.
6. Add the `QCA6390` endpoint node.
7. Add `ath11k` firmware.
8. Bring up WiFi.
9. Only then package for postmarketOS.

## 17. The Short Version

If you want the minimum practical recipe:

1. Ignore everything except UFS, PMIC, and PCIe.
2. Write a tiny `redfin` mainline DTS from the downstream board files.
3. Boot a temporary `boot.img` with a tiny Alpine initramfs.
4. Get a shell.
5. Make PCIe enumerate `17cb:1101`.
6. Use `ath11k_pci`, not `cnss2`.
7. Add firmware.
8. Package it for pmOS only after it already works.
