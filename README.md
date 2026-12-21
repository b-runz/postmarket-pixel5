# Pixel 5 (redfin) pmOS distribution layout

This repository is the recovery and rebuild setup (the original `pm_os_redfin` tree was lost on 2026-12-21; see `plan/finish-plan.md`) and a clean-checkout reproduction setup for the Pixel 5
(postmarketOS / Alpine, codenamed `redfin`, SoC SM7250). It follows the normal
pmbootstrap flow: one committed config, standard APKBUILD packages, and one
kernel submodule. No custom build scripts.

## Contents

- `plan/finish-plan.md` — the finish-line plan (configs + kernel patches only;
  no custom scripts; H5/device verification out of scope).
- `configs/pmbootstrap.cfg` — committed pmbootstrap config.
- `apkbuilds/` — copies of the three device APKBUILD packages from
  `pm_os_redfin/pmaports/device/testing/`. Originals are never modified here.
- `kernel/linux/` — git submodule → `redfin-linux` @ `6ae7be967`.

## Original repos (keep untouched)

This repo references, but does not own, the following source-of-truth repos:

- `/home/brj/source/pixel-pmos/pm_os_redfin` — APKBUILD package sources
- `/home/brj/source/pixel-pmos/redfin-linux` — kernel source (submodule)
- `/home/brj/source/pixel-pmos/redfin-vpu` — Venus VPU static-analysis report

Do not edit these repos from within this distribution repo.
