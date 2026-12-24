#!/bin/bash
# build-and-flash.sh — Pixel 5 (redfin): clean clone -> USB network + SSH,
# using the normal pmbootstrap flow plus the one documented non-standard step
# (AVB signing with the owner's key, which this device's ABL requires).
#
# Build modes (kernel source for linux-google-redfin; see README.md):
#   clean (default): the APKBUILD's standard pmaports source — the GitHub
#       tarball pinned to _commit (source= + sha512sums). Needs no local
#       kernel checkout/submodule; only the pinned tarball checksum.
#   MODE=mirror: offline fallback. Creates the bare mirror of the submodule in
#       $WORK/cache_git/redfin-linux.git and drops a marker file next to it;
#       the kernel APKBUILD then clones the mirror in prepare() (git-verified
#       at the pinned commit) instead of downloading the tarball. No network
#       needed for the kernel source.
#   DEV=1: fast dev loop. The kernel package builds with pmbootstrap's
#       standard local-tree option 'pmbootstrap build --lax --src=kernel/linux'
#       (--lax keeps the build chroot so the rsynced source copy and the build
#       objects persist between runs -> incremental rebuilds). The host
#       checkout is only READ by this mode. Takes precedence over MODE for the
#       kernel package. NOTE: the rsync excludes .git, so DEV builds' kernel
#       release string has no git-describe suffix (see README "Build modes").
#
# Stages:
#   1. stale-state cleanup (dangling loops, stale chroot_native/dev bind
#      mounts - see docs/evidence/H5/boot-failure-rootcause.md - the old
#      envkernel-era kernel packages, and the old rootfs chroot, so the
#      reproduction cannot silently reuse them)
#   2. kernel source setup (per mode: clean = verify the APKBUILD checksum is
#      ready; mirror = bare mirror + marker; DEV = submodule exclude setup)
#   3. pmbootstrap init (non-interactive: every prompt answered with the
#      config default; "zap chroots" = y gives the fresh state; SKIPPED in DEV
#      mode when already initialized, so the build chroot survives for the
#      incremental loop)
#   4. pmbootstrap build linux-google-redfin device-google-redfin firmware-google-redfin
#   5. pmbootstrap install --password <dummy>
#   6. scripts/avb-sign.sh — the pixel5-kernel AVB chain (hash footers +
#      SHA256_RSA2048 vbmeta, fixed salt) over the boot set from stage 5;
#      the key is supplied via AVB_KEY (never committed)
#   7. enter fastboot from the running system: reboot(2) RESTART2 "bootloader"
#      via the qcom-pon reboot-mode driver (the same mechanism as
#      pixel5-kernel's reboot2; no partition is touched)
#   8. flash slot b — boot/vendor_boot/dtbo (pmbootstrap flasher, the staged
#      AVB-signed images; --no-install keeps the flasher from regenerating
#      unsigned boot images), vbmeta_b (raw fastboot: pmbootstrap's
#      flash_vbmeta would generate a verification-DISABLED vbmeta, which is
#      not our chain), userdata (pmbootstrap flasher flash_rootfs), then
#      set_active b. Partitions touched: boot_b, vendor_boot_b, dtbo_b,
#      vbmeta_b, userdata ONLY. Never: bootloader, radio, super, metadata.
#   9. wait for the USB network (172.16.42.1) + SSH, print kernel/slot/id
#
# Prerequisites (README.md "Clean-clone reproduction"):
#   - run from the root of a checkout of this repo (mirror/DEV modes need the
#     kernel submodule initialized: git submodule update --init fetches it from
#     https://github.com/b-runz/mainline-redfin-kernel.git; clean mode does not)
#   - pmbootstrap >= 3.13, fastboot, sshpass, avbtool, sudo (passwordless for
#     the cleanup stage) on the host
#   - AVB_KEY=/path/to/avb.pem (the AVB RSA private key, read in place by
#     avbtool, never copied or committed)
#   - the phone either in fastboot, or running pmOS with SSH on
#     172.16.42.1 (for the RESTART2 step; not needed with IMAGES_ONLY=1). If
#     neither: put it into fastboot manually (hold Power + Volume Down).
#
# Usage:
#   AVB_KEY=/path/to/avb.pem scripts/build-and-flash.sh
#   IMAGES_ONLY=1 AVB_KEY=... scripts/build-and-flash.sh  # build + sign, no device
#   MODE=mirror AVB_KEY=... scripts/build-and-flash.sh    # offline mirror fallback
#   DEV=1 AVB_KEY=... scripts/build-and-flash.sh          # fast dev loop (--src)
#
# Env overrides:
#   AVB_KEY        path to the AVB RSA private key (required).
#   MODE           clean|mirror (default: clean) - kernel source mode.
#   DEV            1 = fast dev loop for the kernel package (--src=kernel/linux,
#                  --lax); takes precedence over MODE for the kernel package.
#   BUILD_ONLY     1 = stop after the build stage (no install/sign/flash);
#                  for verification runs that only need the packages.
#   IMAGES_ONLY    1 = stop after AVB signing (no fastboot/device stage); for
#                  CI builds that output the boot set + rootfs image.
#   FORCE          1 = force-rebuild the kernel package even when pmbootstrap
#                  considers it up-to-date (e.g. after a DEV build replaced it
#                  with a same-version apk, or to re-verify a build).
#   PMOS_PASSWORD  password for the device user (install + SSH);
#                  default: flow-test-dummy (the H5/H6 test value)
#   PMB_CONFIG     pmbootstrap config file (default: configs/pmbootstrap.cfg)
#
# A full log is written to $WORK/h6-build-and-flash.log.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO"

log() { printf '[build-and-flash %s] %s\n' "$(date -Is)" "$*"; }
die() { log "ERROR: $*" >&2; exit 1; }

# Retry a whole command on transient failure. run 51384679221 died in the
# install stage on "apk: DNS: transient error" (a GitHub-hosted-runner DNS
# blip during a package download) AFTER the ~2 h kernel build. Retrying the
# WHOLE command is safe for the resumable stages: pmbootstrap skips
# already-installed packages and never redoes built APKs, so a retry costs
# only the unfinished part. NOT used for the build stage: its failure modes
# are deterministic compile errors (a retry would burn hours and the 360-min
# job timeout - a timed-out job is 'cancelled', so no package cache is
# banked at all, unlike a plain failure).
retry() {
    local attempts=$1 delay=$2 rc=0 i=1
    shift 2
    while :; do
        rc=0
        "$@" || rc=$?
        if [ "$rc" -eq 0 ]; then
            return 0
        fi
        if [ "$i" -ge "$attempts" ]; then
            log "command failed (exit $rc) after $attempts attempt(s): $*"
            return "$rc"
        fi
        log "command failed (attempt $i/$attempts, exit $rc) - retrying in ${delay}s: $*"
        sleep "$delay"
        i=$((i + 1))
    done
}

# --- environment -----------------------------------------------------------
# This tree's aports (apkbuilds/) has no git remote of its own, so pmbootstrap
# cannot derive channels.cfg from a remote: point it at the committed file.
export PMB_CHANNELS_CFG="$REPO/configs/channels.cfg"

CFG="${PMB_CONFIG:-$REPO/configs/pmbootstrap.cfg}"
[ -f "$CFG" ] || die "config not found: $CFG"
WORK="$(sed -n 's/^work[[:space:]]*=[[:space:]]*//p' "$CFG" | head -1)"
[ -n "$WORK" ] || die "no work path in $CFG"

# The host /tmp is a quota-limited tmpfs on this machine: small writes fail
# with EDQUOT (this broke 'tac' in early runs, and would break avbtool's RSA
# signing tempfiles and pmbootstrap's own host-side tempfile use). Point
# TMPDIR at the roomy work dir for everything the script runs on the host.
# Safe for chroot commands: pmbootstrap builds their environment from
# scratch ("sudo env -i ..."), so TMPDIR does not leak inside the chroot.
# $WORK/tmp can end up root-owned (pmbootstrap creates parts of the work dir
# as root); fix the ownership instead of failing (same pattern as cache_git).
mkdir -p "$WORK/tmp"
if [ ! -w "$WORK/tmp" ]; then
    log "making $WORK/tmp writable by $(id -un)"
    sudo chown "$(id -un):$(id -gn)" "$WORK/tmp"
fi
export TMPDIR="$WORK/tmp"

DEVICE=google-redfin
ROOTFS_CHROOT="$WORK/chroot_rootfs_$DEVICE"
BOOT_DIR="$ROOTFS_CHROOT/boot"
AVB_OUT="$WORK/h6-avb"
LOG="$WORK/h6-build-and-flash.log"
PASS="${PMOS_PASSWORD:-flow-test-dummy}"
DEVICE_IP="172.16.42.1"
KERNEL_APORT="$REPO/apkbuilds/device/testing/linux-google-redfin/APKBUILD"

# --- mode selection ---------------------------------------------------------
MODE="${MODE:-clean}"
DEV="${DEV:-0}"
BUILD_ONLY="${BUILD_ONLY:-0}"
IMAGES_ONLY="${IMAGES_ONLY:-0}"
FORCE="${FORCE:-0}"
case "$MODE" in
    clean|mirror) ;;
    *) die "MODE must be clean or mirror (got: $MODE)" ;;
esac
case "$DEV$BUILD_ONLY$IMAGES_ONLY$FORCE" in
    *[!01]*) die "DEV/BUILD_ONLY/IMAGES_ONLY/FORCE must be 0 or 1" ;;
esac
# The mirror marker steers the kernel APKBUILD (tarball vs offline mirror);
# it lives in $WORK/cache_git, which pmbootstrap bind-mounts into every chroot
# as /mnt/pmbootstrap/git. (--src builds need NO staleness marker: pmbootstrap
# stamps them with a date-stamped snapshot pkgver - 7.3.0_p<timestamp>,
# Alpine's _p convention - so they never replace the official-version apk,
# and stage 1d drops _p apks on every run.)
MIRROR_MARKER="$WORK/cache_git/redfin-linux.mirror-mode"

: "${AVB_KEY:?set AVB_KEY to the path of the AVB RSA private key (never commit the key)}"
[ -r "$AVB_KEY" ] || die "AVB_KEY not readable: $AVB_KEY"

mkdir -p "$WORK"
exec > >(tee -a "$LOG") 2>&1

pmb() { pmbootstrap -c "$CFG" "$@"; }

ssh_device() {
    sshpass -p "$PASS" ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o ConnectTimeout=10 -o ServerAliveInterval=5 -o ServerAliveCountMax=3 \
        "mainline@$DEVICE_IP" "$@"
}

# --- stage 1: stale-state cleanup ------------------------------------------
stage_cleanup() {
    log "== stage 1/9: stale-state cleanup =="
    # 1a. dangling loop devices (back-file carries the " (deleted)" suffix;
    #     pmbootstrap's own cleanup cannot match those - rootcause doc).
    local lo
    while read -r lo; do
        [ -n "$lo" ] || continue
        log "detaching dangling loop $lo"
        sudo losetup -d "$lo" 2>/dev/null || true
    done < <(sudo losetup -a 2>/dev/null | awk '/\(deleted\)/ { split($1, a, ":"); print a[1] }')
    # 1b. stale bind mounts inside chroot_native/dev (install/installp1/
    #     installp2 and loop partitions of dead loops). bind_file() skips an
    #     already-mounted destination, so a stale installp2 makes the next
    #     mkfs.ext4 hit the dead device (ENXIO) - rootcause doc.
    local tgt
    while read -r tgt; do
        [ -n "$tgt" ] || continue
        log "unmounting stale mount $tgt"
        sudo umount "$tgt" 2>/dev/null || true
    done < <(findmnt -rn -o TARGET,SOURCE 2>/dev/null | awk '$2 ~ /deleted/ {print $1}')
    for m in install installp1 installp2; do
        sudo umount "$WORK/chroot_native/dev/$m" 2>/dev/null || true
    done
    # 1c. the rootfs chroot: unmount EVERYTHING still mounted inside it (a
    #     failed/interrupted run leaves /proc, /sys, the /dev tmpfs and the
    #     cache bind mounts behind; rm -rf into a mounted /proc spews
    #     thousands of errors and fails), plus the chroot_native-side bind of
    #     it, then remove it. A fresh rootfs chroot is part of the
    #     reproduction (an old one still has envkernel-era packages
    #     installed, which apk will not downgrade away). Stale mounts inside
    #     chroot_native are cleared the same way (pmbootstrap re-mounts what
    #     it needs on the next command; its ismount check would otherwise
    #     keep a stale bind, e.g. of /mnt/pmaports).
    local ch m
    for ch in "$WORK/chroot_native" "$ROOTFS_CHROOT"; do
        [ -d "$ch" ] || continue
        # Reverse the findmnt order (deepest mounts first) with awk - NOT
        # "tac": tac buffers through /tmp, which is a quota-limited tmpfs on
        # this host and made the pipeline silently produce nothing (runs 6/7
        # then rm -rf'd into a still-mounted /proc).
        while read -r m; do
            [ -n "$m" ] || continue
            sudo umount "$m" 2>/dev/null || sudo umount -l "$m" 2>/dev/null || true
        done < <(findmnt -rn -o TARGET 2>/dev/null | grep "^$ch/" |
            awk '{l[NR]=$0} END {for (i=NR; i>0; i--) print l[i]}')
    done
    # Safety guard: never rm -rf into anything still mounted.
    if findmnt -rn -o TARGET 2>/dev/null | grep -q "^$ROOTFS_CHROOT/"; then
        log "mounts remain under $ROOTFS_CHROOT after cleanup - lazy-unmount pass"
        findmnt -rn -o TARGET 2>/dev/null | grep "^$ROOTFS_CHROOT/" |
            awk '{l[NR]=$0} END {for (i=NR; i>0; i--) print l[i]}' |
            while read -r m; do
                sudo umount -l "$m" 2>/dev/null || true
            done
    fi
    if findmnt -rn -o TARGET 2>/dev/null | grep -q "^$ROOTFS_CHROOT/"; then
        die "cannot unmount everything under $ROOTFS_CHROOT - refusing to rm -rf into mounts; clean up manually"
    fi
    # (chroots and package files are root-owned: pmbootstrap builds as root)
    sudo rm -rf "$ROOTFS_CHROOT"
    # 1d. date-stamped snapshot kernel packages (pkgver 7.3.0_p<timestamp>...:
    #     envkernel-era builds, and any DEV=1/MODE=mirror --src build - both
    #     get the _p<timestamp> pkgver from pmbootstrap): they outrank the
    #     official from-source package (7.3.0-r1) in apk's version ordering
    #     and would be installed instead of it.
    local removed_stale=0 f
    for f in "$WORK"/packages/*/aarch64/linux-google-redfin-7.3.0_p*.apk; do
        [ -e "$f" ] || continue
        sudo rm -f "$f" && removed_stale=1
    done
    # 1e. if stale packages were removed, the local repo indexes are stale by
    #     definition (they still list the removed files: pmbootstrap would
    #     then skip needed builds - "up to date" on a too-high stale version -
    #     and install would fail with "package mentioned in index not
    #     found"). Drop them; the build stage rebuilds what is missing and
    #     pmbootstrap re-indexes after each successful build. On reruns with
    #     no stale packages the indexes are left ALONE - they are current, so
    #     up-to-date packages are NOT rebuilt (the kernel build takes ~2.5 h).
    if [ "$removed_stale" = 1 ]; then
        log "stale packages removed - dropping local repo indexes"
        sudo find "$WORK/packages" -name APKINDEX.tar.gz -delete 2>/dev/null || true
    fi
    log "cleanup done"
}

# --- stage 2: kernel source setup (per mode) ---------------------------------
# Common to all modes: the submodule HEAD must equal the APKBUILD's pinned
# _commit. Mode-specific:
#   DEV=1   - kernel builds via --src=kernel/linux; no mirror/marker needed.
#             Also keep a manual in-tree build dir (make O=out ...) out of git
#             status via the submodule's .git/info/exclude (NEVER the kernel's
#             tracked .gitignore - it belongs to the kernel repo).
#   mirror  - bare mirror of the submodule in $WORK/cache_git + marker file;
#             the APKBUILD clones the mirror in prepare() (git-verified).
#   clean   - standard tarball path; no local submodule needed (the APKBUILD
#             pins _commit and verifies the tarball's sha512sum). Remove any
#             stale marker and verify the checksum is ready.
stage_source() {
    log "== stage 2/9: kernel source setup (MODE=$MODE DEV=$DEV) =="
    local commit sub_head
    commit="$(sed -n 's/^_commit=//p' "$KERNEL_APORT")"
    [ -n "$commit" ] || die "no _commit= line in $KERNEL_APORT"
    # Only mirror/DEV modes read the local submodule; clean mode fetches the
    # pinned tarball from GitHub, so it works from a checkout with no kernel
    # checkout at all (e.g. GitHub Actions).
    if [ "$DEV" = 1 ] || [ "$MODE" = mirror ]; then
        sub_head="$(git -C "$REPO/kernel/linux" rev-parse HEAD 2>/dev/null)" \
            || die "kernel/linux submodule not checked out (run: git submodule update --init)"
        if [ "$sub_head" != "$commit" ]; then
            die "submodule HEAD ($sub_head) != APKBUILD _commit ($commit) - update one of them"
        fi
    fi
    # $WORK/cache_git can be root-owned (pmbootstrap creates parts of the work
    # dir as root); pmbootstrap's own intent is that it is owned by the host
    # user, so fix the ownership instead of failing.
    if [ ! -w "$WORK/cache_git" ]; then
        log "making $WORK/cache_git writable by $(id -un)"
        sudo mkdir -p "$WORK/cache_git"
        sudo chown "$(id -un):$(id -gn)" "$WORK/cache_git"
    fi

    if [ "$DEV" = 1 ]; then
        # DEV loop: remove a stale mirror marker so the tree state is
        # unambiguous (the kernel package builds from the working tree via
        # --src regardless of the mirror).
        rm -f "$MIRROR_MARKER"
        local gd excl
        gd="$(git -C "$REPO/kernel/linux" rev-parse --absolute-git-dir)"
        excl="$gd/info/exclude"
        mkdir -p "$gd/info"
        if ! grep -qxF 'out/' "$excl" 2>/dev/null; then
            {
                echo ""
                echo "# Added by scripts/build-and-flash.sh (DEV loop): keep a manual"
                echo "# out-of-tree build dir (make O=out ...) out of git status. The"
                echo "# kernel's tracked .gitignore is left untouched; --src builds"
                echo "# happen in the pmbootstrap chroot and never write here."
                echo "out/"
            } >> "$excl"
            log "added out/ to the submodule's .git/info/exclude"
        fi
        log "DEV mode: kernel package will build via --src=$REPO/kernel/linux (--lax)"
        return 0
    fi

    if [ "$MODE" = mirror ]; then
        local mirror
        mirror="$WORK/cache_git/redfin-linux.git"
        if [ ! -d "$mirror" ] || ! git -C "$mirror" cat-file -e "$commit^{commit}" 2>/dev/null; then
            log "creating bare mirror $mirror from the submodule"
            rm -rf "$mirror"
            git clone --bare "$REPO/kernel/linux" "$mirror"
        fi
        git -C "$mirror" cat-file -e "$commit^{commit}" || die "mirror $mirror lacks the pinned commit"
        # The marker switches the APKBUILD to the mirror path (prepare()
        # clones instead of the tarball being fetched - which is not
        # fetchable offline). Content: the pinned commit (informational).
        printf '%s\n' "$commit" > "$MIRROR_MARKER"
        log "mirror OK (pinned commit $commit) + marker $MIRROR_MARKER"
        return 0
    fi

    # clean/standard mode: the tarball path. Remove any stale marker and make
    # sure the APKBUILD's tarball checksum is ready BEFORE spending hours in
    # the build stage.
    rm -f "$MIRROR_MARKER"
    if grep -q '^PENDING' "$KERNEL_APORT"; then
        die "the kernel tarball checksum is still a PENDING placeholder.
Once the kernel repo is pushed (https://github.com/b-runz/mainline-redfin-kernel.git,
branch redfin @ $commit), run ONCE:
  PMB_CHANNELS_CFG=configs/channels.cfg pmbootstrap -c configs/pmbootstrap.cfg checksum linux-google-redfin
Or build offline/without the tarball: MODE=mirror $0  /  DEV=1 $0"
    fi
    if ! grep -Eq '^[0-9a-f]{128}  mainline-redfin-kernel-' "$KERNEL_APORT"; then
        die "sha512sums has no entry for the kernel tarball (a 'pmbootstrap checksum'
run while a mirror marker was present drops it). Regenerate:
  rm -f $MIRROR_MARKER
  PMB_CHANNELS_CFG=configs/channels.cfg pmbootstrap -c configs/pmbootstrap.cfg checksum linux-google-redfin"
    fi
    log "clean mode: tarball checksum present (pinned commit $commit)"
}

# --- stage 3: pmbootstrap init ----------------------------------------------
# DEV loop exception: 'pmbootstrap init' zaps ALL chroots (fresh-state
# reproducibility), which would destroy the build chroot that --lax --src
# builds rely on for their incremental objects. So in DEV mode, skip init
# when the tree is already initialized for THIS checkout (chroot_native
# present + the config's aports path is this checkout's apkbuilds).
stage_init() {
    local aports_line
    aports_line="$(sed -n 's/^aports[[:space:]]*=[[:space:]]*//p' "$CFG" | head -1)"
    if [ "$DEV" = 1 ] && [ -d "$WORK/chroot_native" ] \
        && [ "$aports_line" = "$REPO/apkbuilds" ]; then
        log "== stage 3/9: pmbootstrap init SKIPPED (DEV mode: already initialized for this checkout; build chroot kept for incremental --src builds) =="
        return 0
    fi
    log "== stage 3/9: pmbootstrap init (non-interactive) =="
    # Reset aports to the committed RELATIVE path before init. init re-saves
    # the config with the absolute path it resolved; when this checkout lives
    # inside $WORK (e.g. /home/brj/pmos-work/clean-clone), pmbootstrap's init
    # would then mistake that for its default pmaports location ("aports under
    # work" => $WORK/cache_git/pmaports) and clone upstream pmaports instead -
    # which has no redfin device. Found on the fourth run; the reset makes
    # every run start from the tree's own apkbuilds/ regardless of checkout
    # location.
    sed -i 's|^aports[[:space:]]*=.*|aports = apkbuilds|' "$CFG"
    # Every prompt is answered with the config default (empty line):
    # work/pmaports path kept; channel edge; device google-redfin; user
    # mainline; ui none; openrc; "Change them?" n; extra packages none;
    # timezone/locale/hostname kept; copy SSH keys n; build outdated during
    # install y; zap chroots y (fresh state for the reproduction).
    # Finite newline input, NOT "yes": with pipefail, an infinite writer
    # getting SIGPIPE when pmbootstrap exits would make the pipeline exit
    # 141 and kill the script under set -e (found on the third run).
    printf '\n%.0s' $(seq 1 60) | pmb init
}

# --- stage 4: build ----------------------------------------------------------
stage_build() {
    log "== stage 4/9: pmbootstrap build =="
    # 4a: reindex the local package repos from the apks PRESENT, before the
    # build starts. pmbootstrap's get_status() decides "already built" from
    # the local APKINDEX, NOT from apk file existence (pmb/build/other.py:
    # a pmb.parse.apkindex.package() miss => BuildStatus.NEW) - a CI
    # cache-hit run restores .apk files only (the cache entries carry no
    # APKINDEX.tar.gz), so without this every restored package looks NEW and
    # gets rebuilt from scratch (run 51457381945: kernel cache HIT, ~2 h
    # rebuild anyway). index_repo() is a no-op where packages/<channel>/<arch>/
    # doesn't exist (fresh local runs), and pmbootstrap's build init
    # generates the abuild signing key there when config_abuild/abuild.conf
    # is absent, so the index's abuild-sign always has a key.
    log "== stage 4a: pre-build index (from restored/cached apks) =="
    pmb index || log "WARNING: pre-build 'pmbootstrap index' failed (non-fatal; build proceeds)"
    # --lax in every mode: stage 3's init already zapped the chroots (fresh
    # state), and pmbootstrap's strict default would zap + recreate them AGAIN
    # at build start (double work). --lax also keeps the build chroot between
    # runs, which the DEV loop's incremental rebuilds need.
    if [ "$DEV" = 1 ]; then
        # Fast dev loop: pmbootstrap's standard local-tree option. pmbootstrap
        # rsyncs the working tree (excluding .git/ and gitignored files) into
        # the chroot; prepare() builds from it (no mirror marker -> see the
        # APKBUILD header). The host checkout is only READ. --src forces a
        # rebuild every run and stamps the apk with a date-stamped snapshot
        # pkgver (7.3.0_p<timestamp>, Alpine's _p convention) - it never
        # replaces the official-version apk, and stage 1d drops _p apks on
        # every run. (install picks the highest version, so 'pmbootstrap
        # install' right after a DEV run uses the DEV apk - intended for the
        # dev loop.) NOTE: --src can only build ONE package at a time.
        pmb build --lax --src="$REPO/kernel/linux" linux-google-redfin
        pmb build --lax device-google-redfin firmware-google-redfin
    else
        local kforce=""
        if [ "$FORCE" = 1 ]; then
            log "FORCE=1 - forcing the kernel rebuild"
            kforce="--force"
        fi
        if [ "$MODE" = mirror ]; then
            # Offline fallback: --src + the mirror marker (stage 2) -> the
            # APKBUILD's prepare() builds from the bare mirror (git clone at
            # the pinned commit, git-verified). The rsynced working tree is
            # not used (prepare() replaces it). Like any --src build, the apk
            # gets the _p<timestamp> snapshot pkgver.
            pmb build --lax $kforce --src="$REPO/kernel/linux" linux-google-redfin
            pmb build --lax device-google-redfin firmware-google-redfin
        else
            # clean/standard: the APKBUILD's tarball source= (stage 2 verified
            # the pushed-commit checksum step). Official-version apk.
            pmb build --lax $kforce linux-google-redfin device-google-redfin firmware-google-redfin
        fi
    fi
    # 4b: belt-and-braces re-index of the local repos from the packages
    # present (pmbootstrap/abuild already re-index after each successful
    # build - verified: the APKINDEX appeared right after the kernel build -
    # so this only matters if that ever changes). Non-fatal: it needs the
    # chroot's /mnt/pmbootstrap/packages mount, which the build just set up;
    # if it ever fails, the install stage still resolves the built apks
    # because the builds re-indexed themselves.
    log "== stage 4b: pmbootstrap index (belt-and-braces) =="
    pmb index || log "WARNING: 'pmbootstrap index' failed (non-fatal; builds re-index themselves)"
}

# --- stage 5: install --------------------------------------------------------
stage_install() {
    log "== stage 5/9: pmbootstrap install =="
    # 3 attempts, 20 s apart: this is the flow's biggest network phase
    # (native-chroot + device-chroot package installs from the Alpine edge
    # mirrors); run 51384679221 died here on a transient DNS error after the
    # kernel build. install is resumable - a retry redoes only what is
    # missing (apk skips installed packages; the boot-set/image steps
    # regenerate cleanly over a partial rootfs chroot).
    retry 3 20 pmb install --password "$PASS"
}

# --- stage 6: AVB signing ----------------------------------------------------
stage_sign() {
    log "== stage 6/9: AVB signing (scripts/avb-sign.sh) =="
    [ -f "$BOOT_DIR/boot.img" ] || die "boot set missing in $BOOT_DIR (install stage failed?)"
    rm -rf "$AVB_OUT"
    AVB_KEY="$AVB_KEY" "$REPO/scripts/avb-sign.sh" "$BOOT_DIR" "$AVB_OUT"
    # Stage the signed set where the pmbootstrap flasher picks it up
    # ($BOOT = chroot_rootfs_google-redfin/boot inside the native chroot).
    # sudo: the install generates the boot set as root (rootfs-chroot ops),
    # so the files are not replaceable by the invoking user (run 12:
    # "cp: cannot remove .../boot.img: Permission denied").
    sudo cp -f "$AVB_OUT"/boot.img "$AVB_OUT"/vendor_boot.img "$AVB_OUT"/dtbo.img "$BOOT_DIR"/
    sha256sum "$AVB_OUT"/*.img > "$WORK/h6-avb-sha256.txt"
    log "signed boot set staged into $BOOT_DIR (hashes: $WORK/h6-avb-sha256.txt)"
}

# --- stage 7: enter fastboot --------------------------------------------------
enter_fastboot() {
    log "== stage 7/9: entering fastboot =="
    if fastboot devices 2>/dev/null | grep -q .; then
        log "device already in fastboot"
        return 0
    fi
    # reboot(2) LINUX_REBOOT_CMD_RESTART2 "bootloader": the qcom-pon
    # reboot-mode driver writes the PMIC magic, ABL enters fastboot on the
    # next boot. (Same mechanism as pixel5-kernel's reboot2; arm64 syscall
    # 142, LINUX_REBOOT_MAGIC1=0xfee1dead, MAGIC2=672274793,
    # CMD_RESTART2=0xA1B2C3D4.) Requires pmOS running with SSH.
    log "sending RESTART2 'bootloader' to the running device over SSH"
    # The reboot syscall does not return when it succeeds: ssh ends when the
    # device disappears (ServerAlive* settings above) - hence "|| true".
    ssh_device "echo '$PASS' | sudo -S python3 -c '
import ctypes,sys
libc=ctypes.CDLL(None,use_errno=True)
libc.syscall.restype=ctypes.c_long
libc.syscall.argtypes=[ctypes.c_long,ctypes.c_long,ctypes.c_long,ctypes.c_long,ctypes.c_void_p]
buf=ctypes.create_string_buffer(b\"bootloader\")
rc=libc.syscall(142,0xfee1dead,672274793,0xA1B2C3D4,ctypes.byref(buf))
sys.exit(0 if rc==0 else 1)'" || true
    local i
    for i in $(seq 1 60); do
        if fastboot devices 2>/dev/null | grep -q .; then
            log "device is in fastboot"
            return 0
        fi
        sleep 3
    done
    die "device did not enter fastboot - is it running pmOS with SSH at $DEVICE_IP? (otherwise: hold Power+VolumeDown to enter fastboot manually)"
}

# --- stage 8: flash slot b ----------------------------------------------------
# fastboot getvar with retries. NOTE: this fastboot (android-tools 37.0.0)
# prints the getvar RESULT ON STDERR (run 13/14: "fastboot product '' !=
# redfin" / "getvar product not answered" while the device was fine -
# 2>/dev/null discarded the answer). Merge stderr into stdout and parse;
# the "Finished. Total time..." line is filtered out by the sed.
fb_getvar() {
    local i out
    for i in 1 2 3 4 5; do
        out="$(fastboot getvar "$1" 2>&1 |
            sed -n "s/^$1:[[:space:]]*//p" | tr -d '\r' | head -1)"
        if [ -n "$out" ]; then
            printf '%s' "$out"
            return 0
        fi
        sleep 2
    done
    return 1
}

stage_flash() {
    log "== stage 8/9: flashing slot b (boot/vendor_boot/dtbo/vbmeta/userdata ONLY) =="
    local product unlocked slot
    product="$(fb_getvar product)" || die "fastboot getvar product not answered (device in fastboot and ready?)"
    unlocked="$(fb_getvar unlocked)" || die "fastboot getvar unlocked not answered"
    [ "$product" = "redfin" ] || die "fastboot product '$product' != redfin"
    [ "$unlocked" = "yes" ] || die "fastboot unlocked '$unlocked' != yes"
    # Make b the current slot so the flasher's unsuffixed partitions land on
    # slot b (the H5 flow flashed slot b exclusively; slot a stays untouched).
    slot="$(fb_getvar current-slot || true)"
    log "current-slot: ${slot:-<unknown>}"
    [ "$slot" = "b" ] || fastboot --set-active=b
    # Kernel set: pmbootstrap flasher on the staged AVB-signed images.
    # --no-install: without it the flasher rebuilds the initramfs and
    # regenerates boot.img (unsigned), replacing the staged signed ones.
    # header_version 3 => flash_kernel also flashes vendor_boot.
    pmb flasher flash_kernel --no-install
    pmb flasher flash_dtbo
    # vbmeta: raw fastboot with the owner-signed vbmeta (our chain). pmbootstrap's
    # flash_vbmeta would generate a verification-disabled vbmeta instead.
    fastboot flash vbmeta_b "$AVB_OUT/vbmeta.img"
    # Rootfs: the 4Kn-sector GPT image from the same install run.
    pmb flasher flash_rootfs
    fastboot --set-active=b
    fastboot reboot
    log "slot b flashed (boot_b vendor_boot_b dtbo_b vbmeta_b userdata), rebooting"
}

# --- stage 9: boot wait -------------------------------------------------------
stage_boot_wait() {
    log "== stage 9/9: waiting for USB network + SSH =="
    local i
    for i in $(seq 1 60); do
        if ping -c 1 -W 2 "$DEVICE_IP" >/dev/null 2>&1; then
            log "device answers ping at $DEVICE_IP"
            break
        fi
        sleep 3
    done
    ping -c 1 -W 2 "$DEVICE_IP" >/dev/null 2>&1 || die "device never answered ping at $DEVICE_IP"
    for i in $(seq 1 100); do
        if ssh_device "true" >/dev/null 2>&1; then
            log "SSH is up"
            ssh_device 'uname -r; cat /proc/cmdline | tr " " "\n" | grep -E "slot_suffix|vbmeta.digest"; id | head -1'
            return 0
        fi
        sleep 3
    done
    die "SSH never came up at $DEVICE_IP"
}

log "build-and-flash start (repo: $REPO, work: $WORK, MODE=$MODE DEV=$DEV BUILD_ONLY=$BUILD_ONLY IMAGES_ONLY=$IMAGES_ONLY FORCE=$FORCE)"
stage_cleanup
stage_source
stage_init
stage_build
if [ "$BUILD_ONLY" = 1 ]; then
    log "BUILD_ONLY=1 - stopping after the build stage (no install/sign/flash)"
    log "DONE (build-only): packages in $WORK/packages"
    exit 0
fi
stage_install
stage_sign
if [ "$IMAGES_ONLY" = 1 ]; then
    log "IMAGES_ONLY=1 - stopping after AVB signing (no fastboot/device stage)"
    log "signed boot set: $AVB_OUT"
    log "rootfs image: $WORK/chroot_native/home/pmos/rootfs/$DEVICE.img"
    log "packages: $WORK/packages"
    log "DONE (images-only)"
    exit 0
fi
enter_fastboot
stage_flash
stage_boot_wait
log "DONE: USB network + SSH reached via the normal flow"
