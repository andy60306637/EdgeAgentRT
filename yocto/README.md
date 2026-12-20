# Yocto integration

`meta-edgeagentrt` builds a **headless** image for Jetson Orin Nano 4GB
(no X11/Wayland/Weston) on top of OE4T `meta-tegra` (L4T R36.4.4 / JetPack 6.2.1, scarthgap).
Rationale: [ADR-20](../docs/adr/ADR-20-yocto-headless-platform.md).

| Path | Content |
| --- | --- |
| `kas/edgeagentrt.yml` | base/release config, pinned layer revisions |
| `kas/dev.yml` | dev overlay: externalsrc from this tree, debug tools, post-install logging |
| `meta-edgeagentrt/conf/distro/edgeagentrt-headless.conf` | headless systemd distro |
| `meta-edgeagentrt/recipes-core/images/edgeagentrt-image.bb` | the image |
| `meta-edgeagentrt/recipes-ai/llama-cpp` | llama.cpp with CUDA sm_87 (pinned tag) |
| `meta-edgeagentrt/recipes-edgeagentrt` | agentd + ai-worker + service accounts |
| `meta-edgeagentrt/recipes-core/edgeagentrt-journald-conf` | persistent journal (256 MiB cap); `/var/log` is on disk (`VOLATILE_LOG_DIR = "no"`) |
| `meta-edgeagentrt/recipes-kernel/linux` | kernel fragments: `CONFIG_PSI`, `CONFIG_NET_SCH_NETEM=m` |
| `patches/meta-tegra/` | local fixes to upstream meta-tegra, applied by kas on checkout (`initrd-flash` unmount fix) |

## Build

```bash
pip install --user kas            # kas >= 2.6
yocto/scripts/kas-build.sh dev    # first build: hours; reuse DL_DIR/SSTATE_DIR if you have them
```

Outputs: `../build-EdgeAgentRT/tmp-glibc/deploy/images/p3768-0000-p3767-0004/` (TMPDIR
is kept outside the repo on purpose, see `kas-build.sh`; override with `YOCTO_BUILD_DIR`)
(`edgeagentrt-image-*.tegraflash.tar.gz`). Unpack it and, with the board in
recovery mode, run `./initrd-flash` (NVMe rootfs), as with any meta-tegra image.
On a desktop host, close file-manager windows: the board's partitions get
auto-mounted during flashing; the bundled meta-tegra patch unmounts them.

First login: both images ship root with an empty password that is already
expired. The first login, on the serial console or with an interactive
`ssh root@<board>`, must set a password. SSH does not ask for the current
password: it goes straight to `New password:`. Afterwards the session either
continues or closes; if it closes, log in again with the new password. Until
then, anyone who can reach the board can do this first login, so do it right
after flashing. Afterwards an empty password is refused (PAM `nullresetok`).
Commands that have no terminal, such as `ssh-copy-id` or `ssh root@<board> cmd`,
fail with "Password change required but no TTY available" until the first login
is done. Run `ssh-copy-id root@<board>` after it.

Camera: `kas/edgeagentrt.yml` sets the IMX219 CAM1 (CSI-C) overlay in `extlinux.conf`
(`UBOOT_EXTLINUX_FDTOVERLAYS`, with `UBOOT_EXTLINUX_FDT` = the Super DTB from
`KERNEL_DEVICETREE`, which OE4T requires for `OVERLAYS`). The dev image adds `tcpdump`
(meta-networking), `tc` and the netem module.

## Status

First image built 2026-11-30 and running on the board. Weights are never packaged from git.
