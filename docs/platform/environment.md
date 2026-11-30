# Platform environment manifest (S01)

Two columns: what the build configuration says, and what is verified on the device.
Fill "Device" only from command output on the board. Attach the raw output in
`docs/experiments/`.

**Device column status:** collected 2026-11-29 on the **previous image**
(`visionrt-demo-image`, tegra-demo-distro `my-distro` 1.0.0), not yet on `edgeagentrt-image`.
Same BSP commits, so hardware/BSP rows carry over; rows marked ⟳ must be re-checked after
flashing `edgeagentrt-image`. Raw output: `docs/experiments/S01-device-inventory-2026-11-29.txt`.

| Item | Build-side (expected) | Device (verified) |
| --- | --- | --- |
| Module / carrier | Orin Nano 4GB (p3767-0004) / p3768 devkit | ✅ "NVIDIA Jetson Orin Nano Engineering Reference Developer Kit Super", compatible `nvidia,p3768-0000+p3767-0004-super` |
| Boot device | NVMe (`nvme0n1p1`) | ✅ `/` on `/dev/nvme0n1p1` ext4. Note: filesystem is 28 GiB on a 237 GiB partition (not grown) |
| BSP | L4T R36.4.4 / JetPack 6.2.1, meta-tegra scarthgap | ✅ tegra-* packages 36.4.4 |
| Kernel | 5.15.148-l4t-r36.4.4 | ✅ `5.15.148-l4t-r36.4.4-1012.12+gc8a82765359e`, SMP PREEMPT |
| DTB / power | `tegra234-p3768-0000+p3767-0004-nv-super.dtb`, nvpmodel `p3767_0004_super` | ✅ extlinux FDT matches; `nvpmodel -q` = 25W (mode 1) |
| CPU | 6× Cortex-A78AE, max 1728 MHz in 25W; optional cap `edgeagentrt-cpufreq-cap` is off by default | ✅ cpus 0-5 online, max 1728 MHz. ✅ Stable under sustained llama.cpp CPU/GPU load at 1728 MHz with the **original devkit PSU** (2026-11-30 soak). ⚠ A non-original adapter hard-hung the board under that load (reset_reason `BPMPWDT`). Always use the original supply. See `docs/experiments/2026-11-30-cpu-hang-bisection.md` |
| RAM visible to Linux | ~3603 MB | ✅ 3602 MB (`free`), tegrastats 3603 MB |
| Swap / zram | none configured | ✅ none; `CONFIG_ZRAM=m` (module available, not loaded) |
| cgroup | systemd 255 (expect cgroup v2 unified) | ✅ cgroup2 at `/sys/fs/cgroup` (nsdelegate, memory_recursiveprot); controllers cpuset cpu io memory hugetlb pids; Default{CPU,Memory}Accounting=yes |
| PSI | enabled via `psi.cfg` fragment | ⟳ ❌ on old image: `# CONFIG_PSI is not set`, no `/proc/pressure` (expected; fragment only in edgeagentrt-image) |
| Watchdog | ARM SBSA watchdog | ✅ `/dev/watchdog0` (0600 root); systemd RuntimeWatchdogUSec=0, RebootWatchdogUSec=1min |
| CUDA | 12.6 | ✅ cuda-* 12.6.68 packages, `libcuda.so.1.1`; ⟳ libcublas/libcudart not installed on old image (llama-cpp pulls them in) |
| TensorRT / DeepStream | — | TensorRT 10.3.0.30, DeepStream 7.1 (old image only) |
| GPU device nodes | — | ✅ `/dev/nvmap`, `/dev/nvhost-{gpu,as-gpu,ctrl-gpu,tsg-gpu,…}`, `/dev/nvgpu/igpu0/{as,channel,ctrl,tsg,…}` are `root:video` 0660; profiler/debug nodes are `root:root`. `/dev/nvidia{0,ctl,-modeset}` 0666; `/dev/dri/renderD*` `root:render` 0666. `video` = gid 44 |
| Python | 3.12 (no pip) | ✅ 3.12.12; asyncio/json/logging OK; **no `sqlite3` module, no pip** |
| Userland | — | BusyBox 1.36.1 coreutils (`head -1`, `stat -f` unsupported); no gcc/cmake; strace present |
| Logging | — | ⚠ `/var/log` → `/var/volatile/log` (tmpfs); journal is volatile (9.6 MB in RAM), lost on reboot |
| VM sysctls | — | overcommit_memory=0, swappiness=60, min_free_kbytes=45056 |
| Thermal / fan | | ✅ zones cpu/gpu/cv0-2/soc0-2/tj (cv* read EAGAIN when idle); idle ≈ 42–44 °C; `pwm-fan` cooling device (max state 3), nvfancontrol running |
| Power rails (INA3221 hwmon) | | ✅ hwmon0 `ina3221` @ i2c 1-0040: in1 VDD_IN, in2 VDD_CPU_GPU_CV, in3 VDD_SOC |
| Boot time | — | ⟳ 7.1 s kernel + 9.1 s userspace = 16.2 s |
| Idle memory of `edgeagentrt-image` | | ⟳ not yet flashed. Old image idle: 444 MB used / 3158 MB available (`free`), 346 MB (tegrastats), with nvargus-daemon (57 MB RSS) + camera-kiosk gst (31 MB) running |
| Idle power | — | ⟳ old image: VDD_IN ≈ 4.6 W, VDD_CPU_GPU_CV ≈ 0.41 W, VDD_SOC ≈ 1.55 W |

## Inventory commands (read-only)

The target uses BusyBox coreutils, so use BusyBox-compatible flags (`head -n N`, not `head -N`).

```bash
cat /etc/os-release; uname -a
cat /proc/cmdline
cat /proc/device-tree/model; grep FDT /boot/extlinux/extlinux.conf
findmnt /; lsblk
free -m; head -n 20 /proc/meminfo
cat /proc/swaps
df -h
opkg list-installed | grep -E 'cuda|tensorrt|l4t|nvpmodel|llama|edgeagentrt'
nvpmodel -q
grep cgroup /proc/mounts; cat /sys/fs/cgroup/cgroup.controllers
cat /proc/pressure/memory
zcat /proc/config.gz | grep -E 'CONFIG_(PSI|MEMCG|CGROUP_BPF|SECCOMP_FILTER|ZRAM|ARM_SBSA_WATCHDOG)[ =]'
for z in /sys/class/thermal/thermal_zone*; do echo "$(cat $z/type) $(cat $z/temp)"; done
for f in /sys/class/hwmon/hwmon*/in*_label; do echo "$f: $(cat $f)"; done
ls -l /dev/nvmap /dev/nvhost-* /dev/nvidia* /dev/dri; ls -lR /dev/nvgpu
systemctl show -p RuntimeWatchdogUSec -p DefaultMemoryAccounting
readlink -f /var/log; journalctl --disk-usage
tegrastats --interval 1000 & sleep 5; kill %1
systemd-analyze; systemctl --failed
```
