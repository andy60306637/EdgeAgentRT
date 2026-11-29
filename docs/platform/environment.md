# Platform environment manifest (S01)

Two columns: what the build configuration says, and what is verified on the device.
Fill "Device" only from command output on the board. Attach the raw output in
`docs/experiments/`.

| Item | Build-side (expected) | Device (verified) |
| --- | --- | --- |
| Module / carrier | Orin Nano 4GB (p3767-0004) / p3768 devkit | |
| Boot device | NVMe (`nvme0n1p1`) | |
| BSP | L4T R36.4.4 / JetPack 6.2.1, meta-tegra scarthgap | |
| Kernel | 5.15.148-l4t-r36.4.4 | |
| DTB / power | `tegra234-p3768-0000+p3767-0004-nv-super.dtb`, nvpmodel `p3767_0004_super` | |
| RAM visible to Linux | ~3603 MB (earlier image) | |
| Swap / zram | none configured | |
| cgroup | systemd 255 (expect cgroup v2 unified) | |
| PSI | enabled via `psi.cfg` fragment | |
| CUDA | 12.6 | |
| Python | 3.12 (no pip) | |
| Thermal / fan | | |
| Power rails (INA3221 hwmon) | | |
| Idle memory of `edgeagentrt-image` | | |

## Inventory commands (read-only)

```bash
cat /etc/os-release; uname -a
cat /proc/cmdline
free -m; cat /proc/meminfo | head -20
swapon --show
df -h
opkg list-installed | grep -E 'cuda|tensorrt|l4t|nvpmodel|llama|edgeagentrt'
nvpmodel -q
stat -fc %T /sys/fs/cgroup; cat /sys/fs/cgroup/cgroup.controllers
cat /proc/pressure/memory
ls /sys/class/thermal/; cat /sys/class/thermal/thermal_zone*/type
for h in /sys/class/hwmon/hwmon*; do echo "$h $(cat $h/name)"; done
ls -l /dev/nvmap /dev/nvhost-* /dev/nvgpu 2>/dev/null
tegrastats --interval 1000 & sleep 5; kill %1
systemd-analyze; systemctl --failed
```
