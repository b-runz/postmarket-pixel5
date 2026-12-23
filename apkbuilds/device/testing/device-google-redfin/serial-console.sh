#!/bin/sh
# redfin serial console (plan/serial.md phase 1): add a CDC-ACM function to
# the USB gadget the initramfs composed (rndis.usb0 stays intact), then serve
# a login shell on /dev/ttyGS0 at 115200 baud over the USB cable.
#
# Runs as an openrc boot-runlevel service (command_background) from
# /etc/init.d/serial-console; idempotent and safe on every reboot. No root
# needed beyond what openrc already is; no kernel change required
# (CONFIG_USB_CONFIGFS_ACM=y in linux-google-redfin).

GADGET_BASE=/sys/kernel/config/usb_gadget
BAUD=115200
TTY=ttyGS0

log() {
	logger -t serial-console "$*" 2>/dev/null || echo "serial-console: $*" >&2
	echo "serial-console: $*" > /dev/kmsg 2>/dev/null || true
}

# --- 1. configfs mounted? ---------------------------------------------------
if [ ! -d "$GADGET_BASE" ]; then
	if ! mount -t configfs none /sys/kernel/config; then
		log "cannot mount configfs; gadget reconfiguration skipped"
		exit 1
	fi
fi

# --- 2. find the gadget dir (pmOS/initfs names it g*, usually g1) -----------
gadget=""
for d in "$GADGET_BASE"/g*; do
	if [ -d "$d" ]; then
		gadget="$d"
		break
	fi
done
if [ -z "$gadget" ]; then
	log "no USB gadget found under $GADGET_BASE"
	exit 1
fi

# --- 3. decide whether reconfiguration is needed -----------------------------
# The initfs hook (usr/share/mkinitfs/hooks/50-redfin-acm-console.sh) normally
# composes acm.gs0 during the initramfs phase. On this port an unbind/add/
# rebind cycle performed HERE (rootfs, post-udev) was observed on 2026-12-23
# to leave the composite's bulk endpoints dead (see plan/serial.md incident
# log). So: only run the destructive cycle when WE have to add the function;
# if it already exists, go straight to the getty and never touch the UDC.
udc="$(cat "$gadget/UDC" 2>/dev/null)"
created=0

if [ -d "$gadget/functions/acm.gs0" ]; then
	log "acm.gs0 already present; skipping UDC reconfiguration"
else
	# --- 4. unbind, add + link the ACM function ------------------------------
	# Composite functions cannot be added while the gadget is bound.
	if [ -n "$udc" ]; then
		echo "" > "$gadget/UDC" || log "warning: failed to unbind UDC ($udc)"
	fi
	mkdir "$gadget/functions/acm.gs0" || {
		log "failed to create functions/acm.gs0"
		exit 1
	}
	created=1
	config=""
	for c in "$gadget"/configs/c*; do
		if [ -d "$c" ]; then
			config="$c"
			break
		fi
	done
	if [ -z "$config" ]; then
		log "no gadget configuration found; removing acm.gs0"
		rmdir "$gadget/functions/acm.gs0" 2>/dev/null
		exit 1
	fi
	ln -s "$gadget/functions/acm.gs0" "$config/" || {
		log "failed to link acm.gs0 into $(basename "$config")"
		rmdir "$gadget/functions/acm.gs0" 2>/dev/null
		exit 1
	}
	log "added acm.gs0 to $(basename "$config")"

	# --- 5. rebind so the host re-enumerates with the extra interface pair ----
	# If the UDC was unbound before (no cable/host present), leave it unbound.
	if [ -n "$udc" ]; then
		sleep 1
		if ! echo "$udc" > "$gadget/UDC"; then
			log "failed to rebind UDC ($udc); serial port may not appear"
		fi
	fi
fi

# --- 6. wait for the serial port, then hand over to agetty ------------------
i=0
while [ ! -e "/dev/$TTY" ]; do
	sleep 2
	i=$((i + 1))
	if [ "$i" -ge 60 ]; then
		log "/dev/$TTY did not appear after $((i * 2))s; giving up"
		exit 1
	fi
done

agetty=$(command -v agetty || echo /sbin/agetty)
log "starting $agetty $BAUD $TTY"
exec "$agetty" "$BAUD" "$TTY" linux