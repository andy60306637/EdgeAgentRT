# pseudo backport

Copied unchanged from poky `scarthgap` at `1397cd8503` (2026-11-24):
pseudo 1.9.12+git (`e627b0dcb639f387db935fae1f9b93b30cded5e1`), recipe metadata MIT.

Why: the pinned poky (`7e8674996b`) ships pseudo 1.9.0, which fails every
`do_package` on an Ubuntu 22.04 host after the libc6 2.35-0ubuntu3.18 update
(tar under pseudo: "got *at() syscall for unknown directory", EFAULT). Upstream
scarthgap fixed this with the pseudo openat2/EFAULT updates. Backporting only
pseudo keeps the rest of the layer set identical to the build proven on the board.

Drop this directory when the poky pin is bumped past these pseudo updates.
