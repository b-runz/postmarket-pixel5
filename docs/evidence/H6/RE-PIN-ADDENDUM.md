# H6 evidence addendum — kernel re-pin (2026-12-21)

This addendum is recorded ALONGSIDE the H6 evidence; the H6 files in this
directory (`REPRODUCTION.md`, `PHASE2-RESULTS.md`, the `*.txt`/`*.log`
records) are **historical and stay as-is** — they record the old pin and are
not rewritten.

## What changed

The H5/H6 reference kernel was pinned at `6ae7be967f090f18504731052fcd708ebf11312a`
(release string `7.3.0-next-20261021-00075-g6ae7be967f09`). That exact commit
was never pushed to the kernel GitHub remote
(`https://github.com/b-runz/mainline-redfin-kernel.git`); the pushed `redfin`
history is the **content-identical** (same tree `66791e65…`, empty diff, same
author/date/message) but SHA-diverged `1afdfe0ab03e5c4251186bb0f47ff861a5a9dd02`
(no merge-base — the local recovery clone was shallow, so the two histories
are parallel re-creations of the same 75 redfin commits above the
`next-20261021` tag).

By owner decision the project is **re-pinned to `1afdfe0ab`**. The original
`6ae7be967` is preserved locally as the submodule's `redfin-original` branch
(untouched).

## Effect on the recorded reference values

- **Kernel release string (git-describe suffix): CHANGES.**
  `…-00075-g6ae7be967f09` (old pin, the H5/H6 reference) →
  `…-00075-g1afdfe0ab03e` (new pin; `setlocalversion` emits the first 12 SHA
  chars — the owner's note abbreviated it `g1afdfe0ab03`). This is the new
  reference release string for git-based (mirror) builds. The commit count
  (`00075`) is unchanged — the two histories are parallel (75 commits above
  the tag).
- **Clean-mode tarball builds carry NO git suffix** (`7.3.0-next-20261021`):
  GitHub tarballs contain no `.git`. Property of tarball builds, not a content
  difference.
- **Content gates: UNCHANGED** (the tree is byte-identical across the re-pin):

  | gate | H5/H6 reference | after re-pin |
  |---|---|---|
  | DTB sha256 (sm7250-google-redfin.dtb) | `c6bf3511db79f04c2c4a82c86528daf2bf1c9643c9bd9bf6e2aa7b1b12a21da9` (77526 B) | identical |
  | module count (`.ko.zst` in the kernel apk) | 1734 | identical |
  | vmlinuz text_offset (offset 8, decompressed) | `00 00 08 00 00 00 00 00` | identical |
  | vmlinuz lz4 frame magic (offset 0) | `04 22 4d 18` | identical |

The clean-mode tarball build with the new pin (run after the H6-era mirror
run) re-verifies these content gates; the exact release strings it produces
are recorded in the verification log / docs/HEVC-RESULTS.md ("Kernel re-pin").

## Where the full record lives

- docs/HEVC-RESULTS.md — "Kernel re-pin (2026-12-21)" section (full record).
- README.md — "Build modes" (+ kernel repo/pin descriptions).
- apkbuilds/device/testing/linux-google-redfin/APKBUILD — the `_commit=` pin.