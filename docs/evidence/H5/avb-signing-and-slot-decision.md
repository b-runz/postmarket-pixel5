# H5 Phase 1 (continued) — AVB signing via the pixel5-kernel flow; slot decision

Date: 2026-12-21 ~05:40 CET. Host: nuc. Device: Pixel 5 (redfin), serial 0A211FDD4001BN, in fastboot.

## What was studied (pixel5-kernel, read-only; keys never copied)

The owner-proven AVB chain lives in `/home/brj/source/pixel5-kernel` (reference by path only):

- `images.sh:12-26` — builds header-v3 boot/vendor_boot with mkbootimg, then:
  1. `avbtool add_hash_footer` on boot (partition_name `boot`, size 100663296),
     vendor_boot (size 100663296), dtbo (size 16777216), fixed zero salt
     (`config.sh` `AVB_SALT`, "fixed so a rebuild is byte-identical").
     `add_hash_footer` pads each image to the exact partition size, so the flashed
     bytes cover the whole partition the ABL hashes.
  2. `avbtool make_vbmeta_image --algorithm SHA256_RSA2048 --key keys/avb.pem
     --rollback_index 1699142400 --rollback_index_location 0` plus
     `--include_descriptors_from_image` for all three images → the vbmeta that
     chains boot/vendor_boot/dtbo.
  3. `avbtool verify_image --key ... --follow_chain_partitions` on the vbmeta and
     per-image verification.
- `flash.sh:36-52` — flashes **boot_b, vendor_boot_b, dtbo_b, vbmeta_b**, then
  `set_active b`, `reboot`. The flow's slot is **b** (hardcoded). Precondition
  checks: product=redfin, unlocked=yes, exact image sizes, lz4-frame kernel magic.
- `config.sh` — `BOOT_PART_SIZE=100663296`, `VENDOR_BOOT_PART_SIZE=100663296`,
  `DTBO_PART_SIZE=16777216`, `ROLLBACK_INDEX=1699142400`, `OS_VERSION=14.0.0`,
  `OS_PATCH_LEVEL=2023-11` (matches the pmOS deviceinfo custom args).

The AVB private key is at `/home/brj/source/pixel5-kernel/keys/avb.pem` (PKCS#8
RSA private key, 2048 bit — confirmed via `openssl pkey -pubout` public-key info
only). It is referenced by path via the `AVB_KEY` env var and is never copied,
printed, or committed anywhere in this repo.

## What was produced (pmbootstrap way)

`scripts/avb-sign.sh` (this repo) applies exactly the flow above to the pmOS
header-v3 set from the ONE verified `pmbootstrap install` run (hashes below match
`image-sha256.txt`; inputs are never modified, outputs are fresh copies):

    AVB_KEY=/home/brj/source/pixel5-kernel/keys/avb.pem \
      scripts/avb-sign.sh /home/brj/pmos-work/chroot_rootfs_google-redfin/boot \
                          /home/brj/pmos-work/h5-avb

Inputs (verified originals, from phase1-verification.md / image-sha256.txt):

    230de3e17acfe9f0acc0d450055d9389fdd53cea7da9c6d864cd6a80de0f1a15  boot.img
    09022577bced6b5f8611cd0417e2f34483f10e3759fce1342f21178fb5822c3e  vendor_boot.img
    50a758a154e63f16f27baaf3a981602968ed3a4cf12fc0dda8853e027a0648af  dtbo.img

Signed outputs in /home/brj/pmos-work/h5-avb (deterministic: a clean re-run
produced identical hashes):

    e52ff40ae4dc1072a50f58fda984af65716952a3a6bf6120a67db757d09fbba8  boot.img        (100663296 B, padded to partition size)
    3d08600aa2c81213ae6bf216e25bfcc95373bf90bdfc5c2792bb691372574fb7  vendor_boot.img (100663296 B)
    6b0432b03a605cff4679b6fb197ac98342afa6f2ae5dc57ba6abe5e9e29b7b48  dtbo.img        (16777216 B)
    97b8751bfdf9e6516d05cf3f7c3ea19b53a63b4d3f391aa3afd511851588e01f  vbmeta.img      (1728 B)

Verification (avbtool 1.4.0, same as the flow's vendored version):
`verify_image --key $AVB_KEY --follow_chain_partitions` on vbmeta.img: OK;
vbmeta struct SHA256_RSA2048 verified; boot/vendor_boot/dtbo hash descriptors
verified. Content regions of the signed images are byte-identical to the
verified originals (footer is append-only); vendor_boot cmdline still carries
`pmos_boot_uuid=a06fa8c3-...` / `pmos_root_uuid=39953d06-...` matching the
already-flashed userdata GPT image; boot.img kernel at offset 4096 is lz4 frame
`04224d18`. Rootfs untouched — no hand-edits.

## Slot decision — REPORT BEFORE FLASHING SLOT B (pre-authorization conditions checked)

Task rule: follow what pixel5-kernel's flow does regarding slot. Slot a is
owner-approved unconditionally; slot b only if (1) the flow requires it and
(2) the owner-proven H3/H4 path used it — and report before flashing b.

1. The flow requires b: `pixel5-kernel/flash.sh` hardcodes `_b` for all four
   partitions and runs `set_active b` (lines 41-52).
2. The owner-proven H3/H4 path used b: OUTCOME.md historical note — "the proven
   H3/H4 SSH+HEVC runs booted from slot _b (H3 dmesg: androidboot.slot_suffix=_b,
   slot_successful=yes)".

Both conditions hold, so per the pre-authorization this run flashes **slot b**:
`boot_b`, `vendor_boot_b`, `dtbo_b`, `vbmeta_b` (the vbmeta partition for the
slot the flow uses), then `set_active b`, `reboot`. This document is the report
made before flashing b.

Partitions touched: boot_b, vendor_boot_b, dtbo_b, vbmeta_b ONLY (+ set_active b).
Never touched: bootloader, radio, super, metadata, vbmeta_system, slot a.
userdata: already flashed in Phase 1 (standard GPT image, UUIDs match this boot
set's cmdline; userdata is not slot-suffixed) — no re-flash needed.

Device state before flashing (pre-flash-getvar-avb.txt): current-slot:a,
slot-retry-count:a:3 (Phase 1 attempts), slot-retry-count:b:1, product:redfin,
unlocked:yes, secure:yes, PRODUCTION. vbmeta_a/b present, 0x10000 each.