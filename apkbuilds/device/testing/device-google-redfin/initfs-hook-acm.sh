#!/bin/sh
# redfin initfs hook: compose the CDC-ACM console function (acm.gs0) into the
# USB gadget early, from the initramfs /hooks phase (init_2nd.sh, before the
# rootfs is mounted).
#
# Why here: on this port the rootfs serial-console service's reconfiguration
# cycle (unbind UDC -> add acm.gs0 -> rebind) was observed on 2026-12-23 to
# leave the composite with dead bulk endpoints afterwards (control path fine,
# ALL bulk transfers time out on every function incl. rndis; a fresh boot's
# single-bind initfs-stage gadget is healthy -- see plan/serial.md incident
# log). Doing the cycle ONCE here -- before udev/rootfs services exist, while
# the initramfs is quiet -- and making the rootfs service skip reconfiguration
# when acm.gs0 already exists, avoids stacking destructive cycles.
#
# Rules:
#   - idempotent (every boot; skips when acm.gs0 exists)
#   - never brick boot: every failure path restores the UDC binding so the
#     rndis network function keeps working
#   - no agetty here: the rootfs serial-console service owns the getty

kmsg() { echo "redfin-acm-hook: $*" > /dev/kmsg 2>/dev/null; }

GADGET_BASE=/sys/kernel/config/usb_gadget

if [ ! -d "$GADGET_BASE" ]; then
	mount -t configfs none /sys/kernel/config 2>/dev/null
fi
if [ ! -d "$GADGET_BASE" ]; then
	kmsg "configfs unavailable; skipping ACM composition"
	exit 0
fi

gadget=""
for d in "$GADGET_BASE"/g*; do
	if [ -d "$d" ]; then
		gadget="$d"
		break
	fi
done
if [ -z "$gadget" ]; then
	kmsg "no gadget dir under $GADGET_BASE; skipping"
	exit 0
fi

if [ -d "$gadget/functions/acm.gs0" ]; then
	kmsg "acm.gs0 already present; nothing to do"
	exit 0
fi

udc="$(cat "$gadget/UDC" 2>/dev/null)"
kmsg "composing acm.gs0 (udc='${udc}')"

# Functions cannot be added or linked while the gadget is bound.
if [ -n "$udc" ]; then
	echo "" > "$gadget/UDC" 2>/dev/null || kmsg "warning: unbind failed"
fi
sleep 1

restore_udc() {
	# Best effort: put the gadget back so networking survives our failure.
	if [ -n "$udc" ]; then
		echo "$udc" > "$gadget/UDC" 2>/dev/null || kmsg "warning: restore-bind failed"
	fi
}

if ! mkdir "$gadget/functions/acm.gs0"; then
	kmsg "mkdir functions/acm.gs0 failed; restoring UDC"
	restore_udc
	exit 0
fi

config=""
for c in "$gadget"/configs/c*; do
	if [ -d "$c" ]; then
		config="$c"
		break
	fi
done
if [ -z "$config" ]; then
	kmsg "no gadget configuration found; removing acm.gs0, restoring UDC"
	rmdir "$gadget/functions/acm.gs0" 2>/dev/null
	restore_udc
	exit 0
fi

if ! ln -s "$gadget/functions/acm.gs0" "$config/"; then
	kmsg "failed to link acm.gs0 into $(basename "$config"); cleaning up, restoring UDC"
	rmdir "$gadget/functions/acm.gs0" 2>/dev/null
	restore_udc
	exit 0
fi

if [ -z "$udc" ]; then
	kmsg "gadget was unbound before; leaving it unbound (rootfs service will handle)"
	exit 0
fi

sleep 1
if ! echo "$udc" > "$gadget/UDC"; then
	kmsg "REBIND FAILED - gadget left unbound; rootfs service will retry"
	exit 1
fi

# Verify the controller comes back up ('configured' = bound + enumerated).
i=0
state=""
while [ $i -lt 20 ]; do
	state="$(cat /sys/class/udc/"$udc"/state 2>/dev/null)"
	[ "$state" = "configured" ] && break
	sleep 1
	i=$((i + 1))
done
kmsg "rebound; udc state='${state}' after ${i}s; linked: $(ls "$config" 2>/dev/null | tr '\n' ' ')"
exit 0
