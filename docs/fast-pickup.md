# Fast pickup: keeping months-apart kernel rebuilds short

This repo's build state is engineered so that picking the project up weeks or
months later costs MINUTES, not the ~2 h full kernel rebuild - unless you
deliberately change the toolchain. All machinery is in-repo under `scripts/`
and `configs/`.

## The one command

    scripts/kbuild            # pin gate -> build kernel apk -> report artifact
    scripts/kbuild doctor     # read-only health overview (run this first)

`kbuild` refuses to build unless the environment verifiably matches the pinned
toolchain (`configs/toolchain.versions`): frozen Alpine feed
(`configs/channels.cfg`, v3.25), exact-version holds in the chroot's
`/etc/apk/world`, host pmbootstrap version, APKINDEX parser patch. Realign a
drifted environment with `scripts/kbuild --fix`. `scripts/build-and-flash.sh`
runs the same gate as its stage 0 (`SKIP_PIN_GATE=1` bypasses once).

## What lives where (the environment IS these directories)

| Path (repo root unless noted) | What it is | If lost ... |
|---|---|---|
| `build/chroot_native` | the toolchain (clang23/lld23/llvm23/musl/headers) + build env | recoverable: feed + pins + holds reinstall it (minutes; no kernel recompile IF ccache survived) |
| `build/cache_ccache_x86_64` | compiled-object cache - THE rebuild-saver | untouched files recompile (slow) |
| `build/toolchain-apk-backup/` | immortal pinned `.apk`s + `freezes/` audit snapshots | pinned versions could become uninstallable if feeds prune them |
| `build/cache_git/redfin-linux.git` + `.mirror-mode` marker | local bare mirror (offline kernel source) | regenerates from the submodule (cheap, local) |
| `configs/toolchain.versions` | the pins (committed) | n/a |
| `~/source/toolchain-snapshots/` (OUTSIDE repo) | `kbuild save` archives: ccache + pinned apks + cfgs + manifest | restore point for disk loss / machine migration |

## Expected times

| Event | Time |
|---|---|
| Pickup, nothing changed | quick resume/skip off warm caches |
| Mainline merge / DTS-config edit | minutes .. <1 h (only touched translation units recompile) |
| Deliberate toolchain bump (`toolchain-pin.sh bump`) | ONE full rebuild by design, then fast again |

## Merging upstream mainline (your commits on top)

1. Merge/rebase upstream into branch `redfin` in `kernel/linux` (submodule).
2. Bump `_commit=` in `apkbuilds/device/testing/linux-google-redfin/APKBUILD`
   to the new HEAD (`build-and-flash.sh` verifies submodule HEAD == pin).
3. Commit both repos; push (clean/tarball mode needs the pushed commit; mirror
   mode works offline - the script recreates the bare mirror automatically).
4. Clean mode only - regenerate the tarball checksum once per new pin:
   `PMB_CHANNELS_CFG=configs/channels.cfg pmbootstrap -c configs/pmbootstrap.cfg checksum linux-google-redfin`
5. Build: expect minutes-scale, NOT a full rebuild (feeds frozen + holds keep
   the toolchain identical meanwhile).

## Durability: save / restore / freeze

    scripts/kbuild save                  # archive ccache + pinned apks + cfgs + manifest
                                         # (default dest ~/source/toolchain-snapshots,
                                         #  override: KBUILD_SNAP_DIR or positional arg)
    scripts/kbuild restore <dir>         # back into the workdir; --force moves live
                                         # targets aside (*.pre-restore-*), never deletes
    scripts/kbuild freeze                # audit: EVERY installed package version

Copy `~/source/toolchain-snapshots/` to external storage periodically - the
whole build environment then outlives this machine. Each snapshot is roughly
ccache-sized (~2 G); keep the last few, prune older ones manually.

## Golden rules

- **NEVER run `pmbootstrap zap`** - the "native chroot older than 2 days"
  warning is bait; zap destroys the chroot + world holds this scheme preserves.
  (ccache lives OUTSIDE the chroot in `cache_ccache_x86_64` and survives a zap,
  but restore `chroot_native/etc/ccache.conf` - max_size=10G, compression=true -
  if the chroot is ever recreated.)
- Keep `--lax` (kbuild and build-and-flash.sh already pass it).
- After any host `pacman -Syu`: run `scripts/toolchain-pin.sh check`. If it
  reports PATCH-MISSING, re-run `sudo ~/.local/bin/fix-apkindex-parser.py`
  (persistent copy of the APKINDEX repeated-key parser patch). Optional
  hardening: `IgnorePkg+=(pmbootstrap)` in `/etc/pacman.conf`.
- Occasionally prune stale timestamped (`_p*`) kernel apks in `build/packages/`
  (~54 M each; mirror/--src builds stamp a unique version every run).
- Toolchain changes ONLY via: edit `configs/toolchain.versions` ->
  `scripts/toolchain-pin.sh apply` -> one full rebuild by design -> commit the
  pins -> refresh `build/toolchain-apk-backup/` -> `kbuild save`.

## Machine-specific bits (not portable as-is)

- `configs/pmbootstrap.cfg` carries ABSOLUTE `aports`/`work` paths (this
  pmbootstrap fork double-joins relative aports and crashes otherwise). On
  another machine adjust those two lines - or let `kbuild save`/`restore`
  carry them.
- Host Python: pmbootstrap runs off its own shebang interpreter (the 3.14
  site-packages tree); the shell `python3` may be a newer version (pyenv).
  Never probe `pmb` modules with bare `python3` - use pmbootstrap's own
  interpreter (toolchain-pin.sh does exactly that).