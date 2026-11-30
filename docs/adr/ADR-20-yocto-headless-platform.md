# ADR-20: Headless Yocto image (OE4T meta-tegra) as the target platform

- Status: Accepted
- Date: 2026-11-29

## Context

The board has 3603 MB of RAM visible to Linux, shared by CPU and GPU. On an earlier
OE4T image, a DeepStream ResNet18 FP16 pipeline (VisionRT) left only about 1 GB free.
That 1 GB has to hold agentd, the Python worker, llama-server, model weights, KV cache
and a safety margin. A desktop OS spends a large part of this budget on a GUI stack
the runtime does not need.

## Decision

Build a custom headless image with Yocto (scarthgap) and OE4T `meta-tegra`
(L4T R36.4.4 / JetPack 6.2.1). The image has systemd and no X11, Wayland or Weston.
The distro, image, kernel fragments and recipes live in `yocto/meta-edgeagentrt`.
Layer revisions are pinned in `yocto/kas/edgeagentrt.yml`.

## Alternatives considered

- **Ubuntu JetPack (stock L4T rootfs).** Easiest path: apt, native builds, and most
  community llama.cpp guides target it. Rejected: larger and less controlled memory
  baseline, desktop by default, harder to reproduce exactly.
- **Ubuntu JetPack, GUI removed by hand.** Saves memory, but is a manual and
  undocumented state that is hard to rebuild.

## Consequences

- Clean, reproducible memory baseline. Every package in the rootfs is declared.
- The kernel can be tuned. The stock config lacks `CONFIG_PSI`; a fragment enables it.
- No compiler or pip on the target. Everything is cross-built: llama.cpp, agentd, and
  any Python dependency each need a recipe. The ai-worker is therefore stdlib-only.
- Longer iteration loop (bitbake + opkg/NFS deploy). Mitigated with externalsrc and
  sstate reuse.
- Plan §10.3 inventory commands that assume Ubuntu (`dpkg-query nvidia-jetpack`)
  are replaced; see `docs/platform/environment.md`.

## Evidence

- Image manifest and kernel `.config` of the earlier OE4T build of this board.
- Baseline memory of `edgeagentrt-image` (S01, 2026-11-30, after a fresh boot, idle):
  - 321 MB used and 3281 MB available (`free`); tegrastats RAM 288 MB.
  - The earlier VisionRT-era image used 444 MB and had 3158 MB available, with its camera stack running.
  - Boot time 12.2 s, against 16.2 s for that image.
  - Source: `docs/platform/environment.md`.
