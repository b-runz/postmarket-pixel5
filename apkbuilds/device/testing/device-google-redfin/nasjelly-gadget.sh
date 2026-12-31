#!/bin/sh
# redfin nasjelly transcode gadget (plan §11.3 D4): add an f_fs function
# (ffs.tc) to the USB gadget the initramfs composed (rndis.usb0 stays intact),
# so the phone presents ONE composite device carrying the vendor-specific
# bulk OUT/IN pair the nasjelly-tcd appliance protocol rides on.
#
# MODELED ON serial-console.sh (same unbind -> modify -> rebind skeleton),
# with one deliberate difference: this script LEAVES THE UDC UNBOUND. A
# configfs composite binds only when EVERY linked function is ready, and an
# f_fs function becomes ready only when its daemon writes descriptors through
# ep0 (kernel recon @ 1afdfe0ab: f_fs.c ffs_do_functionfs_bind returns -ENODEV
# while !desc_ready). nasjelly-tcd performs those writes and then binds the
# UDC itself; it also waits patiently for functions/ffs.tc to appear, so
# service-order races self-heal. Binding here instead would fail the whole
# composite bind (taking usb0/RNDIS down with it) until the daemon caught up.
#
# SINGLE-UDC REALITY (resolution of spec D1/D4 "create g-tc"): this phone has
# one peripheral-mode UDC (dwc3) and one UDC binds ONE gadget — two separately
# bound gadgets cannot coexist. The correct composition is therefore adding
# ffs.tc as a FUNCTION of the EXISTING composite next to rndis.usb0 (exactly
# how serial-console.sh adds acm.gs0, proven acceptable brief
# re-enumeration). Consequence: the composite enumerates once with BOTH the
# RNDIS network function and the vendor f_fs interface.
#
# VID/PID policy (RESOLVED — D1 pin landed via dev-pass 2026-12-31 F6):
# the host-discovery values 0x1234:0x0001 (nasjelly src/usb_dev.rs
# DEFAULT_VID/PID) are pinned HERE, at step 2b, on every boot. Accepting
# that the WHOLE composite device identity changes, rndis included: Linux
# hosts match RNDIS by class, so usb0/SSH is unaffected, and the nasjelly
# host config carries BOTH ids in its `candidates` during the transition
# (campaign R7). deviceinfo_usb_idVendor/idProduct carry the same pair for
# the initfs composition, so image-built and live-composed gadgets agree.
# bDeviceClass stays the composite's own; our INTERFACE carries class 0xFF
# from the descriptor blob the daemon writes.
#
# Runs as an openrc boot-runlevel oneshot from /etc/init.d/nasjelly-gadget;
# idempotent and safe on every reboot. ROOTFS BOOT ONLY — never touches the
# initramfs/rescue path (spec D4 hard rule): it only live-reconfigures the
# configfs instance the initramfs already composed, never any initfs file.

GADGET_BASE=/sys/kernel/config/usb_gadget
FFS_FUNC=ffs.tc   # configfs function dir name
FFS_NAME=tc       # instance suffix == the functionfs mount source the daemon uses

log() {
	logger -t nasjelly-gadget "$*" 2>/dev/null || echo "nasjelly-gadget: $*" >&2
}

# --- 1. configfs mounted? ---------------------------------------------------
if [ ! -d "$GADGET_BASE" ]; then
	if ! mount -t configfs none /sys/kernel/config; then
		log "cannot mount configfs; gadget setup skipped"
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
log "working on gadget $gadget"

# --- 2b. pin the D1 host-discovery identity (0x1234:0x0001) ------------------
# Idempotent; unbinds first when needed (identity writes land at the next
# bind/enumeration — step 5 leaves the UDC unbound and nasjelly-tcd binds).
udc="$(cat "$gadget/UDC" 2>/dev/null)"
if [ -n "$udc" ]; then
	echo "" > "$gadget/UDC" || log "warning: failed to unbind UDC ($udc) for the ID pin"
fi
old_vid="$(cat "$gadget/idVendor" 2>/dev/null)"
old_pid="$(cat "$gadget/idProduct" 2>/dev/null)"
if echo 0x1234 > "$gadget/idVendor" && echo 0x0001 > "$gadget/idProduct"; then
	if [ "$old_vid:$old_pid" != "0x1234:0x0001" ]; then
		log "pinned D1 identity ${old_vid}:${old_pid} -> 0x1234:0x0001"
	fi
else
	log "warning: could not pin idVendor/idProduct (keeping ${old_vid}:${old_pid})"
fi

# --- 3. add the f_fs function (skip entirely when already present) ----------
if [ -d "$gadget/functions/$FFS_FUNC" ]; then
	log "functions/$FFS_FUNC already present — nothing to add"
else
	# unbind first: composite functions cannot be added while bound
	# (serial-console.sh step-3 pattern)
	udc="$(cat "$gadget/UDC" 2>/dev/null)"
	if [ -n "$udc" ]; then
		echo "" > "$gadget/UDC" || log "warning: failed to unbind UDC ($udc)"
	fi

	if ! mkdir "$gadget/functions/$FFS_FUNC"; then
		log "failed to create functions/$FFS_FUNC"
		exit 1
	fi
	log "created functions/$FFS_FUNC (functionfs source name '$FFS_NAME')"
fi

# --- 4. link the function into the existing configuration -------------------
config=""
for c in "$gadget"/configs/c*; do
	if [ -d "$c" ]; then
		config="$c"
		break
	fi
done
if [ -z "$config" ]; then
	log "no gadget configuration found under $gadget/configs"
	exit 1
fi
if [ ! -e "$config/$FFS_FUNC" ]; then
	if ! ln -s "$gadget/functions/$FFS_FUNC" "$config/"; then
		log "failed to link $FFS_FUNC into $(basename "$config")"
		exit 1
	fi
	log "linked $FFS_FUNC into $(basename "$config")"
else
	log "$FFS_FUNC already linked into $(basename "$config")"
fi

# --- 5. leave the UDC unbound; log bring-up candidates -----------------------
# (deliverable: "wait-for-and-log ep node candidates": for f_fs the ep nodes
#  are NOT /dev nodes — they appear inside the DAEMON's functionfs mount as
#  ep0/ep1/ep2 by declaration index once nasjelly-tcd writes descriptors.
#  Nothing to wait for at this stage; log expectations + sweep /dev anyway.)
log "leaving UDC unbound: nasjelly-tcd binds after writing the f_fs descriptors"
for u in /sys/class/udc/*; do
	if [ -d "$u" ]; then
		log "UDC candidate: $u"
	fi
done
for p in /dev/ffs* /dev/gadget* /dev/ep*; do
	if [ -e "$p" ]; then
		log "/dev candidate (unexpected for f_fs, logged for D1 evidence): $p"
	fi
done
log "expected ep nodes after daemon start: /run/nasjelly-tcd/ffs/{ep0,ep1,ep2}"
log "expect one composite re-enumeration when nasjelly-tcd binds (brief usb0 bounce; unudhcpd re-serves DHCP)"

exit 0
