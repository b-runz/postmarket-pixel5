#!/usr/bin/env bash
set -euo pipefail
# toolchain-pin.sh — pyenv-style toolchain pinning for the redfin kernel build.
#
#   check   (default) compare chroot toolchain + host pmbootstrap against the
#           pins in configs/toolchain.versions; exit 1 on any drift/missing.
#           Read-only — safe to run anytime, even mid-build.
#   status  same comparison plus world-holds/repos/backups overview, no verdict.
#   apply   align the chroot to the pins (apk add exact versions, falling back
#           to build/toolchain-apk-backup/*.apk when a version was pruned
#           upstream) and write exact-version holds into the chroot's
#           /etc/apk/world so apk can never move them again. Refuses to run
#           while a build/apk operation is active.
#   bump    print the deliberate-toolchain-refresh procedure.
#
# Rationale + full workflow: ~/cleanup-plan-pixel5.md ("Fast-pickup setup").

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CFG="$REPO/configs/pmbootstrap.cfg"
PINFILE="$REPO/configs/toolchain.versions"
CHANNELS="$REPO/configs/channels.cfg"
WORK="$(sed -n 's/^work[[:space:]]*=[[:space:]]*//p' "$CFG" | head -1)"
CHROOT="$WORK/chroot_native"
DB="$CHROOT/lib/apk/db/installed"
WORLD="$CHROOT/etc/apk/world"
BACKUP="$WORK/toolchain-apk-backup"
PARSER_SENTINEL="may repeat keys"

die()  { echo "toolchain-pin: $*" >&2; exit 1; }
log()  { echo "== $*"; }

pins()       { grep -vE '^[[:space:]]*(#|$)' "$PINFILE" | grep -v '^host\.'; }
host_pins()  { grep -E '^host\.' "$PINFILE" || true; }

db_ver() { # $1 = package name; prints installed version or nothing
    awk -v P="$1" '$0=="P:"P{found=1; next} found && /^V:/{print substr($0,3); exit}' "$DB" 2>/dev/null
}

pmb_module_file() {
    # Probe with pmbootstrap's OWN interpreter (host `python3` may be a newer
    # version via pyenv/etc. that cannot even import pmb — see 2026-12-28 find).
    local interp
    interp="$(head -n1 "$(command -v pmbootstrap)" 2>/dev/null | sed -e 's/^#![[:space:]]*//' -e 's/[[:space:]]*-.*$//')"
    { [ -n "$interp" ] && [ -x "$interp" ]; } || interp=python3
    "$interp" -c 'import pmb.core.apk_package as m; print(m.__file__)' 2>/dev/null || true
}

guard_busy() {
    if pgrep -f 'abuild -d|/sbin/apk' >/dev/null 2>&1; then
        die "a build/apk operation looks active — retry when the machine is idle"
    fi
}

cmd_check() {
    local fail=0 pkg want got line mf
    [ -f "$PINFILE" ] || die "missing $PINFILE"
    [ -f "$DB" ] || die "native chroot DB not found ($DB) — pmbootstrap init first?"
    log "chroot toolchain pins ($CHROOT)"
    while read -r line; do
        pkg=${line%%=*}; want=${line#*=}
        got="$(db_ver "$pkg")" || got=""
        if   [ -z "$got" ]; then echo "  [MISSING] $pkg want=$want"; fail=1
        elif [ "$got" != "$want" ]; then echo "  [DRIFT]   $pkg want=$want got=$got"; fail=1
        else echo "  [OK]      $pkg=$got"; fi
    done < <(pins)
    local nohold=0
    while read -r line; do
        pkg=${line%%=*}
        grep -q "^${pkg}=" "$WORLD" 2>/dev/null || { echo "  [NO-HOLD] $pkg unconstrained in /etc/apk/world (run: apply)"; nohold=1; }
    done < <(pins)
    log "host (Arch) expectations"
    while read -r line; do
        case ${line%%=*} in
            host.pmbootstrap)
                want=${line#*=}
                got="$(pacman -Q pmbootstrap 2>/dev/null | awk '{print $2}')" || got=""
                if [ "$got" = "$want" ]; then echo "  [OK]      pmbootstrap $got"
                else echo "  [DRIFT]   pmbootstrap want=$want got=${got:-none} (pacman -Syu moved it?)"; fail=1; fi ;;
        esac
    done < <(host_pins)
    mf="$(pmb_module_file)"
    if [ -n "$mf" ] && grep -q "$PARSER_SENTINEL" "$mf" 2>/dev/null; then
        echo "  [OK]      repeated-key APKINDEX parser patch present"
    else
        echo "  [PATCH-MISSING] parser patch absent — re-run: sudo ~/.local/bin/fix-apkindex-parser.py"
        fail=1
    fi
    if [ $fail -eq 0 ] && [ $nohold -eq 0 ]; then echo "RESULT: ALL PINNED COMPONENTS MATCH (holds in place)"
    else echo "RESULT: ACTION NEEDED (drift above${nohold:+, holds missing})"; fi
    return $((fail + nohold))
}

cmd_status() {
    printf '%-24s %-14s %-14s\n' PACKAGE PINNED INSTALLED
    local line pkg want got
    while read -r line; do
        pkg=${line%%=*}; want=${line#*=}; got="$(db_ver "$pkg")" || got="-"
        printf '%-24s %-14s %-14s\n' "$pkg" "$want" "${got:--}"
    done < <(pins)
    log "world holds currently in place:"; grep -E '=' "$WORLD" 2>/dev/null || echo "  (none — run apply)"
    log "chroot apk repositories:"; sed 's/^/  /' "$CHROOT/etc/apk/repositories" 2>/dev/null
    log "channels.cfg alpine feed:"; grep -n 'mirrordir_alpine' "$CHANNELS" | sed 's/^/  /'
    log "local .apk backup:"; echo "  $BACKUP ($(ls "$BACKUP" 2>/dev/null | wc -l) files, $(du -sh "$BACKUP" 2>/dev/null | cut -f1))"
}

cmd_apply() {
    guard_busy
    [ -f "$DB" ] || die "native chroot DB not found ($DB)"
    log "aligning chroot to pinned versions"
    local line pkg want got bak
    while read -r line; do
        pkg=${line%%=*}; want=${line#*=}
        got="$(db_ver "$pkg")" || got=""
        if [ "$got" = "$want" ]; then echo "  [skip] $pkg already $want"; continue; fi
        echo "  [fix]  $pkg: ${got:-missing} -> $want"
        if ! sudo chroot "$CHROOT" /sbin/apk add --no-cache "${pkg}=${want}" 2>>"$WORK/.tpin-err"; then
            bak="$(ls "$BACKUP"/"${pkg}-${want}"* 2>/dev/null | head -1)" || bak=""
            if [ -n "$bak" ]; then
                sudo cp "$bak" "$CHROOT/tmp/pin.apk"
                if ! sudo chroot "$CHROOT" /sbin/apk add --no-cache /tmp/pin.apk 2>>"$WORK/.tpin-err"; then
                    echo "  [FAIL] $pkg (feed+backup both failed; see $WORK/.tpin-err)"; rm -f "$CHROOT/tmp/pin.apk"; continue
                fi
                rm -f "$CHROOT/tmp/pin.apk"
            else
                echo "  [FAIL] $pkg not offerable from feed nor backup (see $WORK/.tpin-err)"; continue
            fi
        fi
    done < <(pins)
    log "writing exact-version holds into /etc/apk/world"
    [ -f "$WORLD.orig-pins" ] || sudo cp "$WORLD" "$WORLD.orig-pins"
    while read -r line; do
        pkg=${line%%=*}; want=${line#*=}
        # Delimiter '/' (never appears in package names); NOT '\|..\|' -
        # escaped pipes are literals under -E and break the address regex.
        sudo sed -i -E "/^${pkg}([<>=~!].*)?\$/d" "$WORLD"
        echo "${pkg}=${want}" | sudo tee -a "$WORLD" >/dev/null
    done < <(pins)
    log "final verification"
    cmd_check || true
}

cmd_bump() {
    cat <<'EOF'
Deliberate toolchain refresh ("bump day") — this is the ONLY way versions move:

  1. Edit configs/toolchain.versions to the new versions you want
     (find candidates: the frozen feed serves them, e.g. from
      build/chroot_native/etc/apk/repositories targets).
  2. Optional feed thaw: configs/channels.cfg mirrordir_alpine back to edge
     if the target versions only exist there; refreeze afterwards.
  3. scripts/toolchain-pin.sh apply      (installs exact versions + rewrites holds)
  4. Expect ONE full kernel rebuild (new compiler => caches invalidated BY DESIGN).
     Run it unattended/uncapped; it re-warms ccache for everything after.
  5. Verify device boots as usual, then: git commit configs/toolchain.versions
     (and refresh build/toolchain-apk-backup/ from cache_apk_x86_64 for the new set).

Reminder: NEVER run 'pmbootstrap zap' — it destroys exactly the caches this
scheme preserves. The "native chroot older than 2 days" warning is bait.
EOF
}

case "${1:-check}" in
    check)  cmd_check ;;
    status) cmd_status ;;
    apply)  cmd_apply ;;
    bump)   cmd_bump ;;
    -h|--help|help) sed -n '2,17p' "${BASH_SOURCE[0]}" ;;
    *) die "unknown subcommand '${1}' (check|status|apply|bump)" ;;
esac
