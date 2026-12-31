#!/bin/bash
# avb-sign.sh — apply the pixel5-kernel AVB chain to postmarketOS boot images.
#
# What this does (the pixel5-kernel "working flow", read-only reference):
#   1. avbtool add_hash_footer on boot.img / vendor_boot.img / dtbo.img
#      (fixed partition sizes, fixed zero salt -> byte-identical rebuilds)
#   2. avbtool make_vbmeta_image, SHA256_RSA2048-signed, with hash descriptors
#      for all three images (the AVB chain: vbmeta -> boot/vendor_boot/dtbo)
#   3. verify the whole chain with the same key
#
# Reference flow (reference by path only — NEVER copy its keys/secrets here):
#   /home/brj/source/pixel5-private/images.sh   (lines 18-26: footer + vbmeta + verify)
#   /home/brj/source/pixel5-private/config.sh   (partition sizes, salt, rollback index)
#   /home/brj/source/pixel5-private/flash.sh    (flash boot/vendor_boot/dtbo/vbmeta, slot b)
#
# The signing key is passed as a path via the AVB_KEY env var. It is read in
# place by avbtool; its contents are never copied, printed, or committed.
#
# Usage:
#   AVB_KEY=/path/to/avb.pem scripts/avb-sign.sh <input-dir> <output-dir>
#
# <input-dir> must contain the pmOS header-v3 set from one `pmbootstrap install`
# run: boot.img, vendor_boot.img, dtbo.img. Inputs are never modified; signed
# copies + vbmeta.img are written to <output-dir>.
#
# Partition sizes are the redfin GPT sizes (fastboot getvar partition-size:*:
# boot/vendor_boot 0x06000000, dtbo 0x01000000), same values as pixel5-kernel's
# config.sh. Override via env if a device differs.
set -euo pipefail

: "${AVB_KEY:?set AVB_KEY to the path of the AVB RSA private key (reference only, never copy it)}"
[ -r "$AVB_KEY" ] || { echo "avb-sign.sh: AVB_KEY not readable: $AVB_KEY" >&2; exit 1; }

if [ $# -lt 2 ]; then
    echo "usage: AVB_KEY=... $0 <input-dir> <output-dir>" >&2
    exit 1
fi
IN="$1"; OUT="$2"
mkdir -p "$OUT"

BOOT_SIZE=${BOOT_SIZE:-100663296}          # 0x06000000 (redfin boot/vendor_boot)
VENDOR_BOOT_SIZE=${VENDOR_BOOT_SIZE:-100663296}
DTBO_SIZE=${DTBO_SIZE:-16777216}           # 0x01000000 (redfin dtbo)
# Fixed zero salt so a rebuild is byte-identical (pixel5-kernel config.sh AVB_SALT).
SALT=${SALT:-0000000000000000000000000000000000000000000000000000000000000000}
ROLLBACK_INDEX=${ROLLBACK_INDEX:-1699142400}
ROLLBACK_LOCATION=${ROLLBACK_LOCATION:-0}
ALGORITHM=${ALGORITHM:-SHA256_RSA2048}
AVB=${AVBTOOL:-avbtool}

for f in boot.img vendor_boot.img dtbo.img; do
    [ -f "$IN/$f" ] || { echo "avb-sign.sh: missing $IN/$f" >&2; exit 1; }
    # Refuse to double-sign: an existing AVB hash footer lives in the last 64 bytes.
    if [ "$(tail -c 64 "$IN/$f" | od -An -tx1 -N4 | tr -d ' \n')" = "41564266" ]; then
        echo "avb-sign.sh: $IN/$f already has an AVB footer; refusing to re-sign" >&2
        exit 1
    fi
    cp -f "$IN/$f" "$OUT/$f"
done

# 1) Hash footers. add_hash_footer pads each image to its exact partition size,
#    so the flashed image covers the whole partition the ABL hashes.
"$AVB" add_hash_footer --image "$OUT/boot.img" \
    --partition_name boot --partition_size "$BOOT_SIZE" --salt "$SALT"
"$AVB" add_hash_footer --image "$OUT/vendor_boot.img" \
    --partition_name vendor_boot --partition_size "$VENDOR_BOOT_SIZE" --salt "$SALT"
"$AVB" add_hash_footer --image "$OUT/dtbo.img" \
    --partition_name dtbo --partition_size "$DTBO_SIZE" --salt "$SALT"

# 2) Signed vbmeta chaining all three images (pixel5-kernel images.sh:21-24).
"$AVB" make_vbmeta_image --output "$OUT/vbmeta.img" \
    --algorithm "$ALGORITHM" --key "$AVB_KEY" \
    --rollback_index "$ROLLBACK_INDEX" --rollback_index_location "$ROLLBACK_LOCATION" \
    --include_descriptors_from_image "$OUT/boot.img" \
    --include_descriptors_from_image "$OUT/vendor_boot.img" \
    --include_descriptors_from_image "$OUT/dtbo.img"

# 3) Verify the chain (pixel5-kernel images.sh:25-26).
"$AVB" verify_image --image "$OUT/vbmeta.img" --key "$AVB_KEY" --follow_chain_partitions
for p in boot vendor_boot dtbo; do
    "$AVB" verify_image --image "$OUT/$p.img" >/dev/null
done

# 4) This ABL requires the boot.img kernel to be an lz4 FRAME (magic 04224d18)
#    (pixel5-kernel flash.sh:22-27). Header v3: kernel starts at offset 4096.
[ "$(xxd -s 4096 -l 4 -p "$OUT/boot.img")" = "04224d18" ] || {
    echo "avb-sign.sh: boot.img kernel magic at 4096 is not 04224d18" >&2; exit 1; }

echo "avb-sign.sh OK: $OUT"
sha256sum "$OUT"/boot.img "$OUT"/vendor_boot.img "$OUT"/dtbo.img "$OUT"/vbmeta.img