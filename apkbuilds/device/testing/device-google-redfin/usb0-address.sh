#!/bin/sh
# Idempotently assert the device-side USB network address before unudhcpd
# serves on it.
#
# History: the initramfs (postmarketos-base init_functions.sh start_unudhcpd)
# assigns 172.16.42.1/16 and that kernel state was EXPECTED to survive
# switch_root (see pmos-default-route.start). In practice the assignment
# raced the gadget bind + host enumeration and silently did not stick
# (normal-os session 2026-12-31: pristine composite enumerated, host ARP
# requests left cleanly, zero replies — no address on the interface).
# This oneshot runs in the boot runlevel BEFORE unudhcpd.usb0 and simply
# makes the address true, however the link came up (NCM or RNDIS, initfs
# or late cable plug).
#
# Interface discovery prefers the ifname exported by the composed configfs
# function (works for ncm/rndis/alike), then conventional names. Bounded
# retry (~10 s): the netdev may take a moment to appear after UDC bind.
CFG=/sys/kernel/config/usb_gadget
ADDR="172.16.42.1/16"
iface=""
i=0
while [ "$i" -lt 10 ]; do
	for f in "$CFG"/g*/functions/*/ifname; do
		[ -e "$f" ] || continue
		n="$(cat "$f" 2>/dev/null)"
		if [ -n "$n" ] && [ -d "/sys/class/net/$n" ]; then
			iface="$n"
			break
		fi
	done
	if [ -z "$iface" ]; then
		for n in usb0 rndis0 ncm0; do
			if [ -d "/sys/class/net/$n" ]; then
				iface="$n"
				break
			fi
		done
	fi
	[ -n "$iface" ] && break
	i=$((i + 1))
	sleep 1
done
if [ -z "$iface" ]; then
	echo "usb0-address: no usb network interface appeared; DHCP will fail visibly" >&2
	exit 0
fi
ip link set "$iface" up 2>/dev/null
if ip addr replace "$ADDR" dev "$iface" 2>/dev/null; then
	echo "usb0-address: $ADDR on $iface"
else
	echo "usb0-address: failed to assign $ADDR to $iface" >&2
fi
exit 0