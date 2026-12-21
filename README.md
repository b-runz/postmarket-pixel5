# Pixel 5 (redfin) pmOS distribution layout

This repository is the recovery and rebuild setup (the original `pm_os_redfin` tree was lost on 2026-12-21; see `plan/finish-plan.md`) and a clean-checkout reproduction setup for the Pixel 5
(postmarketOS / Alpine, codenamed `redfin`, SoC SM7250). It follows the normal
pmbootstrap flow: one committed config, standard APKBUILD packages (the kernel
builds from source inside the pmbootstrap chroot), and one kernel submodule.
The only non-standard step is the AVB signing of the boot set (this device's
ABL only boots images signed with the owner's chain) — it is scripted and
documented below.

## Contents

- `plan/finish-plan.md` — the finish-line plan (configs + kernel patches only;
  H5/device verification out of scope).
- `configs/pmbootstrap.cfg` — committed pmbootstrap config (relative `aports`
  path: works from the root of any checkout; see below).
- `configs/channels.cfg` — channels file used via `PMB_CHANNELS_CFG` (this
  tree's `apkbuilds/` has no git remote of its own).
- `apkbuilds/` — the three device APKBUILD packages
  (`device/testing/{linux,device,firmware}-google-redfin`) plus the pmaports
  infrastructure files pmbootstrap needs from the aports root
  (`pmaports.cfg`, `kconfigcheck.toml`, `kconfig-generic.toml`).
- `kernel/linux/` — git submodule → `mainline-redfin-kernel` @ `6ae7be967`
  (`https://github.com/b-runz/mainline-redfin-kernel.git`, branch `redfin` —
  the pinned kernel the `linux-google-redfin` APKBUILD builds from).
- `keys/` — **the AVB signing key, in plaintext, by owner decision** (plus the
  derived public key, the vbmeta descriptor reference, the device test
  credentials, and `verify.sh`). **This repo must stay private.** See
  `keys/README.md` for the security warning, fingerprints, trust model and
  rotation procedure.
- `scripts/avb-sign.sh` — applies the pixel5-kernel AVB chain (hash footers +
  SHA256_RSA2048 vbmeta, fixed salt) to a pmOS header-v3 boot set. The key
  defaults to the repo's `keys/avb.pem` (`$AVB_KEY` overrides).
- `scripts/build-and-flash.sh` — the documented clean-clone flow (see below).
- `docs/evidence/` — H3/H4 reference runs and the H5/H6 reproduction records.

## Reproducibility chain & security note

The build is fully reproducible from a clean clone: every key/credential
artifact needed is committed (owner decision 2026-12-21, overriding the
earlier "never copy keys" rule):

- `keys/avb.pem` — the AVB RSA-2048 private key that signs the vbmeta chaining
  boot/vendor_boot/dtbo (SHA256_RSA2048, rollback index 1699142400, fixed zero
  salt, redfin GPT partition sizes — all recorded in `keys/README.md` and
  baked into `scripts/avb-sign.sh`).
- `keys/device-credentials.txt` — the `mainline`/`flow-test-dummy` device user
  (dummy test values; SSH is password-only, no keys baked in).
- The phone trusts the key because its bootloader is **unlocked** (ABL accepts
  owner-signed vbmeta, `verifiedbootstate=orange`; no `avb_custom_key`/pkmd).
  Never relock the bootloader.
- Verified 2026-12-21: re-signing with the in-repo key reproduces every
  flashed set byte-identically, and the vbmeta digests equal the device's
  recorded `androidboot.vbmeta.digest` values (dry-run record in
  `keys/README.md`).

**Consequence: the repo must remain PRIVATE.** If the key ever leaks, rotate
it (procedure in `keys/README.md`). No pushes/tags from automation — the owner
controls remotes.

## Original repos (keep untouched)

This repo references, but does not own, the following source-of-truth repos:

- Kernel source: **`https://github.com/b-runz/mainline-redfin-kernel.git`**
  (branch `redfin`, pinned at `6ae7be967f090f18504731052fcd708ebf11312a`) —
  this is the `.gitmodules` URL and the source the `linux-google-redfin`
  APKBUILD builds from (see "Build modes" below). The owner pushes it
  manually (no pushes/tags from automation). Note: while the repo is still
  PRIVATE, `git submodule update --init` over the https URL needs credentials
  (use the SSH form `git@github.com:b-runz/mainline-redfin-kernel.git` or a
  credential helper); once it is pushed, making it PUBLIC is recommended —
  it contains only kernel source (linux-next + the redfin branch commits),
  no keys — which also lets the tarball fetch + `pmbootstrap checksum` work
  without credentials.
- `/home/brj/source/pixel-pmos/pm_os_redfin` — APKBUILD package sources
  (historical; this repo's `apkbuilds/` is now self-contained)
- `/home/brj/source/pixel-pmos/redfin-vpu` — Venus VPU static-analysis report

Historical note (2026-12-21 tree loss): the kernel was temporarily restored
as a local bare repo (`/home/brj/source/pixel-pmos/redfin-linux`, cloned from
this repo's `.git/modules/kernel/linux`) while the GitHub remote did not yet
exist. That local path is no longer referenced by this repo; the submodule
URL is the GitHub remote above.

Do not edit these repos from within this distribution repo.

## Build modes (kernel source for `linux-google-redfin`)

The kernel APKBUILD is standard pmaports-style: its `source=` is the pinned
commit as a GitHub tarball
(`https://github.com/b-runz/mainline-redfin-kernel/archive/<commit>.tar.gz`,
checksummed via `sha512sums`). `scripts/build-and-flash.sh` selects how the
kernel source reaches the build chroot:

| Mode | Invocation | Kernel source in the chroot | Network for the kernel | Release string |
|---|---|---|---|---|
| **clean** (default) | `scripts/build-and-flash.sh` | tarball via `source=` (abuild fetch + checksum verify) | yes | `7.3.0-next-20261021` (no git suffix — tarballs carry no `.git`) |
| **mirror** (offline fallback) | `MODE=mirror scripts/build-and-flash.sh` | bare mirror `$WORK/cache_git/redfin-linux.git`, `git clone`d by `prepare()` at the pinned commit (git-verified; marker file in `$WORK/cache_git`) | no | `7.3.0-next-20261021-00075-g6ae7be967f09` — **matches the H5/H6 reference** (the clone keeps the git metadata for `CONFIG_LOCALVERSION_AUTO=y`) |
| **DEV** (fast loop) | `DEV=1 scripts/build-and-flash.sh` | `pmbootstrap build --lax --src=kernel/linux` — pmbootstrap's standard local-tree option; rsync of the working tree (excludes `.git/` + gitignored files) | no | `7.3.0-next-20261021` (the rsync has no `.git`, so no git-describe suffix) |

Notes:

- **Clean mode prerequisites (one-time, owner):** push the kernel repo, then
  generate the tarball checksum ONCE:
  `PMB_CHANNELS_CFG=configs/channels.cfg pmbootstrap -c configs/pmbootstrap.cfg checksum linux-google-redfin`
  (the committed `sha512sums` carries a `PENDING` placeholder until then; the
  script's clean mode refuses to start with a clear message instead of
  failing hours into the build). If the kernel repo is private, the checksum
  step (and any tarball fetch) needs credentials — prefer making the kernel
  repo public (kernel source only, no secrets; the distribution repo with the
  AVB key stays private).
- **DEV loop:** `--lax` keeps the build chroot between runs, so the rsynced
  source copy (`/tmp/pmbootstrap-local-source-copy` in the chroot) and the
  build objects persist — edit a kernel file, re-run, and only the changed
  objects rebuild. The host checkout is only READ (build artifacts never land
  in `kernel/linux`; a manual `make O=out ...` dir is kept out of git status
  via the submodule's `.git/info/exclude`, added by the script — never the
  kernel's tracked `.gitignore`). `pmbootstrap init` is skipped when already
  initialized for this checkout (its "zap chroots" would destroy the
  incremental objects).
- **Snapshot pkgver for `--src` builds:** pmbootstrap stamps DEV/mirror
  builds with a date-stamped snapshot pkgver (`7.3.0_p<timestamp>`, Alpine's
  `_p` convention) — they never replace the official `7.3.0-r1` apk.
  `pmbootstrap install` right after a DEV run therefore installs the DEV apk
  (highest version wins — intended for the dev loop); the script's stage-1
  cleanup drops `_p*` apks on every run, so reference (clean/mirror) runs
  install the official package again. `FORCE=1` forces a rebuild manually.
- **`BUILD_ONLY=1`** stops after the build stage (no install/sign/flash) —
  for verification runs that only need the packages.
- pmbootstrap 3.13 builds **strict by default** (zaps the build chroots at
  build start). The script passes `--lax` because stage 3's `pmbootstrap init`
  already zapped everything (fresh state) — the build-time zap would only
  double the work. Manual `pmbootstrap build` runs keep the strict default.
- The DTB (`sm7250-google-redfin.dtb`) and the module set are compiled from
  the same source/config in all modes; only the version-tagged artifacts
  (kernel release string, vmlinuz, module vermagic) differ between the
  git-suffix and no-suffix cases.

## Clean-clone reproduction

Goal: from a clean clone of this repo, reach USB networking + SSH + HEVC
decode on the Pixel 5 using the normal pmbootstrap flow plus the documented
AVB step. Recorded result: `docs/evidence/H6/` (matches the H5/H3/H4 content
values).

### Prerequisites (host)

- `pmbootstrap` ≥ 3.13, `fastboot`, `sshpass`, `avbtool` (1.4.0), passwordless
  `sudo` (only for the stale-loop/mount cleanup stage), ~10 GiB free in the
  work dir.
- The kernel repo at the `.gitmodules` URL
  (`https://github.com/b-runz/mainline-redfin-kernel.git`, branch `redfin`)
  so `git submodule update --init` works. If it is still private, use the SSH
  form or a credential helper (see "Original repos").
- No external key material: the AVB signing key ships in this repo
  (`keys/avb.pem`, `AVB_KEY` env overrides) — **the clone must stay private**
  (owner decision 2026-12-21; see the security note above and
  `keys/README.md`).
- The phone: either already in fastboot, or running pmOS with SSH reachable at
  `172.16.42.1` (the script reboots it into fastboot itself — see step 4). If
  neither, put it into fastboot manually (hold Power + Volume Down).

### Steps

```sh
git clone <this repo> /home/brj/pmos-work/clean-clone
cd /home/brj/pmos-work/clean-clone
git submodule update --init          # kernel @ 6ae7be967 from the GitHub kernel repo
keys/verify.sh                       # optional: check the in-repo key fingerprints
scripts/build-and-flash.sh           # full log: /home/brj/pmos-work/h6-build-and-flash.log
```

Modes (`MODE=mirror`, `DEV=1`, `BUILD_ONLY=1`, `FORCE=1`) are documented in
"Build modes" above; the default run below is clean mode (standard tarball
source — needs the pushed kernel repo + the one-time checksum step).

`scripts/build-and-flash.sh` runs, in order (run it from the repo root):

1. **Stale-state cleanup** — detaches dangling loop devices and removes the
   stale `chroot_native/dev/install*` bind mounts (these broke `pmbootstrap
   install` with ENXIO during H5 — see
   `docs/evidence/H5/boot-failure-rootcause.md`), removes the old rootfs
   chroot, and deletes envkernel-era kernel packages (`7.3.0_p2026...`) that
   would otherwise outrank the from-source package.
2. **Kernel source setup** (per mode — see "Build modes") — common: verifies
   submodule HEAD == APKBUILD `_commit`. clean: removes any stale mirror
   marker and checks the tarball checksum is ready (dies early with the
   `pmbootstrap checksum` instructions otherwise). mirror: bare-clones the
   submodule into `$WORK/cache_git/redfin-linux.git` (pmbootstrap bind-mounts
   that dir into every chroot as `/mnt/pmbootstrap/git`) and drops the marker
   file that switches the APKBUILD to the mirror path. DEV: sets up the
   submodule's `.git/info/exclude` (`out/`).
3. **`pmbootstrap init`** — non-interactive (`yes ""`): every prompt takes the
   config default; "zap chroots" = y gives the fresh state. Requires
   `PMB_CHANNELS_CFG=configs/channels.cfg` (exported by the script; also
   needed for any manual pmbootstrap command on this tree — `apkbuilds/` has
   no git remote, so pmbootstrap cannot derive channels.cfg itself).
4. **`pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin`**
   (with `--lax`; `--src=kernel/linux` + the marker in mirror/DEV modes) —
   the kernel APKBUILD builds from source in the chroot: clean mode's
   `prepare()` uses the checksum-verified tarball unpack phase; mirror mode's
   `prepare()` clones the bare mirror and checks out the pinned commit
   (git-verified); DEV mode's builds from the rsynced working tree. The
   committed `config-google-redfin.aarch64` becomes `.config`, `make Image
   modules`, then packages modules/DTB/`vmlinuz` (text_offset `0x80000` +
   lz4 frame, the redfin ABL requirements). No `--envkernel`, no `/mnt/linux`.
5. **`pmbootstrap install --password flow-test-dummy`** — one install run
   produces the boot set + the 4Kn-sector userdata GPT image
   (`deviceinfo_rootfs_image_sector_size="4096"`; root cause:
   `docs/evidence/H5/boot-failure-rootcause.md`).
6. **AVB signing** — `scripts/avb-sign.sh` over the install's boot set with
   the repo's in-tree key (`keys/avb.pem`; fixed salt → deterministic), signed
   copies staged back into the chroot's `boot/` dir. Run `keys/verify.sh
   <output-dir>` afterwards to check the chain against the recorded
   device-accepted digests.
7. **Enter fastboot** — if the phone is running pmOS: `reboot(2)`
   `RESTART2 "bootloader"` over SSH (the qcom-pon reboot-mode mechanism, the
   same one pixel5-kernel's `reboot2` uses — no partition is touched).
8. **Flash slot b** — `pmbootstrap flasher flash_kernel --no-install` (boot +
   vendor_boot, the staged signed images; `--no-install` stops the flasher
   regenerating unsigned ones), `flasher flash_dtbo`, raw `fastboot flash
   vbmeta_b` (pmbootstrap's `flash_vbmeta` would generate a
   verification-disabled vbmeta — not our chain), `flasher flash_rootfs`
   (userdata), `set_active b`, `reboot`. Partitions touched: **boot_b,
   vendor_boot_b, dtbo_b, vbmeta_b, userdata ONLY** — never bootloader, radio,
   super, or metadata.
9. **Boot wait** — polls `172.16.42.1` + SSH, prints kernel/slot/id.

Then run the Phase 2 device checks (HEVC decode verification — commands and
reference values in `docs/HEVC-RESULTS.md` and `docs/evidence/H6/`).

### Notes / known quirks

- **`PMB_CHANNELS_CFG` is required** for every pmbootstrap command on this
  tree (no git remote in `apkbuilds/`). The committed `configs/channels.cfg`
  sets `branch_pmaports=master` for `edge` on purpose so `pmbootstrap init`'s
  branch-switch logic is a no-op here (it would otherwise try to fetch a
  nonexistent `main` branch of this repo).
- **kconfigcheck.toml** (verbatim upstream pmaports file) is required by
  `pmbootstrap flasher flash_kernel` / `kconfig check`. **kconfig-generic.toml**
  is only read for APKBUILDs with `options="pmb:generic-kernel"` (none here;
  upstream pmaports does not ship the file either) — it is an empty, commented
  placeholder.
- **pmOS does not confirm A/B slot boots on this device.** After a reboot of a
  slot that was never "confirmed", ABL marks the slot unbootable and drops to
  fastboot instead of booting. The flash flow is unaffected (it flashes and
  boots in one pass); if the phone ever ends up back in fastboot after a
  reboot, recovery = reflash the last signed boot set + `set_active b` +
  `reboot` (proven 2026-12-21, `docs/evidence/H6/`).
- The device user password for the test image is the dummy
  `flow-test-dummy` (`PMOS_PASSWORD` env override); SSH auth is
  password-only, no keys are baked in. Recorded in
  `keys/device-credentials.txt` (dummy values, not secrets).
- **The AVB key is committed in plaintext** (`keys/avb.pem`) by owner decision
  for reproducible builds — **keep this repo private**; rotate the key if it
  is ever exposed (procedure + fingerprints in `keys/README.md`).
