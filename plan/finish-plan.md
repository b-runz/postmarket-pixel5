# Finish plan: Pixel 5 (redfin) — Alpine/pmOS + Venus HEVC transcode build

> Goal: the build **just works** from a clean git checkout of versioned files,
> using pmbootstrap's normal flow (config + APKBUILDs + kernel patches), with no
> custom build scripts, no machine-specific steps outside the repo, and no APKBUILD
> fixes needed at commit time.
>
> This is the distilled, minimal version of the finish plan: everything that is
> machine-specific or procedural (`/tmp` configs, host-side kernel builds,
> hand-written rootfs scripts) is replaced by committed configuration and patches.
> H5/device verification and docs are intentionally out of scope.

## Core principle

Run the build exactly how postmarketOS is designed to run:

1. `git clone` this distribution repo (plus the kernel submodule)
2. `pmbootstrap init -c configs/pmbootstrap.cfg` → one config file, nothing in `/tmp`
3. `pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin` → standard chroot/abuild flow
4. `pmbootstrap install` → standard rootfs install
5. Flash per the normal pmOS device flow

Nothing above requires a shell script, a host-side kernel build, or remembered
manual steps. The only things that vary from a stock setup are:

* a committed pmbootstrap config pointing `aports` at this repo's package tree,
* three copied APKBUILD packages from `pm_os_redfin`,
* one git submodule pointing at `redfin-linux` (commit `6ae7be967`),
* optionally kernel patches on the `redfin` branch (e.g. text_offset).

## Repo layout

```
pixel5-pmos-distribution/
├── plan/
│   └── finish-plan.md       # this document
├── configs/
│   └── pmbootstrap.cfg      # committed pmbootstrap config (replaces /tmp config)
├── apkbuilds/
│   ├── linux-google-redfin/      # APKBUILD + config copied from pm_os_redfin
│   ├── device-google-redfin/     # APKBUILD + payload files copied from pm_os_redfin
│   └── firmware-google-redfin/   # APKBUILD + vendored venus/dtbo copied from pm_os_redfin
├── kernel/
│   └── linux/                  # git submodule → redfin-linux @ 6ae7be967
├── .gitignore
└── README.md                   # pointers to original repos; never edit originals here
```

All files under `apkbuilds/` and `kernel/linux/` are copies of (or submodule
links to) original files in your existing repos (`pm_os_redfin`,
`redfin-linux`). Originals are never modified by this repo.

## Required commits (in order)

### 1. Commit the pmbootstrap config (`configs/pmbootstrap.cfg`)

The working config values come from `/tmp/opencode/pmb-solver.cfg` before it
is wiped:

```
[pmbootstrap]
aports = <absolute path to this repo>/apkbuilds   # or wherever the package tree lives
device = google-redfin
extra_space = 2048
is_default_channel = True
service_manager = openrc
timezone = Europe/Copenhagen
ui = none
user = mainline
work = <your pmOS work dir>

[providers]

[mirrors]
alpine = http://dl-3.alpinelinux.org/alpine/
```

Commit exactly this (with your work path). This is the single configuration
artifact; nothing else outside the repo is needed to build.

### 2. Copy the three APKBUILD packages from `pm_os_redfin`

Copy — do not modify — these directories wholesale into `apkbuilds/`:

* `pmaports/device/testing/linux-google-redfin/` (APKBUILD + kernel config)
* `pmaports/device/testing/device-google-redfin/` (APKBUILD + payload + hooks)
* `pmaports/device/testing/firmware-google-redfin/` (APKBUILD + venus + dtbo)

The linux APKBUILD already contains the fixes (no-op `build()`, contents-copy
into the versioned module dir, text_offset printf, lz4 framing). No script or
patch is needed to keep them correct.

### 3. Add the kernel submodule

`kernel/linux` → `redfin-linux` at commit `6ae7be967`, tag `next-20261021`
present (needed for the `CONFIG_LOCALVERSION_AUTO` release suffix).

### 4. Kernel fixes — allowed, but striving for standard

Kernel patches are permitted on the `redfin` branch of the submodule (one
logical change per commit, series style). Prefer `redfin-linux` being the single
source of kernel truth: anything that can be expressed as a kernel patch should
live there, not as an APKBUILD workaround. The text_offset fix is the candidate
— confirm whether pmOS's standard install flow already produces the ABL header
before adding a patch.

## What is NOT needed (deliberately excluded)

* No `tools/build-kernel.sh`, `tools/build-rootfs-img.sh`, `tools/pmb-init.sh`
  — pmbootstrap performs all of these natively.
* No host-side kernel build into `.output` — the chroot build in `build()`
  handles compilation with pinned `makedepends`.
* No `/tmp` scripts, no `~/.config` dependency, no remembered manual steps.
* No whole-APK or whole-image sha256 reproduction gate (abuild signing
  timestamps and mkfs timestamps make them non-deterministic); reproduction is
  verified at content level by re-running the normal flow.

## Reproduction test (one-time acceptance run)

From a clean clone:

1. `git submodule update --init` (kernel repo reachable via `.gitmodules`)
2. `pmbootstrap init -c configs/pmbootstrap.cfg`
3. `pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin`
4. `pmbootstrap install`
5. Record: kernel release string, DTB sha256, module count, vmlinuz offset-8
   bytes (`00 00 08 00 00 00 00 00`), lz4 frame magic `04 22 4d 18`.

Repeat the same steps later; matching content values = reproduced.

## Out of scope

* H5 on-device verification, `docs/HEVC-RESULTS.md`, watchdog/resolv concerns
  (handled in another session).
* README/PLAN doc refresh of `pm_os_redfin`.
* Remotes, tags, pushes, GitHub repos (owner, manual).
* `pixel5-kernel` (holds the AVB private key — keep local/private).
