#!/bin/sh
# redfin initfs hook (/hooks-cleanup phase): persist the initramfs logs into
# the freshly mounted rootfs for post-mortem debugging. The USB console is not
# always reachable (e.g. when gadget composition misbehaves), so a copy of the
# init log and the boot-time dmesg on-disk is cheap insurance.
#
# Runs after /sysroot is mounted and before switch_root (init_2nd.sh).

[ -f /pmOS_init.log ] || exit 0

mkdir -p /sysroot/var/log 2>/dev/null
cp /pmOS_init.log /sysroot/var/log/redfin-init.log 2>/dev/null
dmesg > /sysroot/var/log/redfin-dmesg-init.log 2>/dev/null
exit 0
