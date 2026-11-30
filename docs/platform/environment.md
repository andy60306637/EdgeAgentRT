# Platform environment manifest (S01)

Two columns: what the build configuration says, and what is verified on the device.
Fill "Device" only from command output on the board. Attach the raw output in
`docs/experiments/`.

**Device column status:** re-collected 2026-11-30 on **`edgeagentrt-image`** (dev profile, flashed
2026-11-30), after a fresh reboot and ~3 min settle, with no benchmark processes running, on the
original devkit power supply. Raw output: `docs/experiments/S01-device-inventory-2026-11-30-edgeagentrt-image.txt`.
The first pass on the previous `visionrt-demo-image` (2026-11-29) is kept for comparison in
`docs/experiments/S01-device-inventory-2026-11-29.txt`.

| Item | Build-side (expected) | Device (verified) |
| --- | --- | --- |
| Module / carrier | Orin Nano 4GB (p3767-0004) / p3768 devkit | ✅ "NVIDIA Jetson Orin Nano Engineering Reference Developer Kit Super", compatible `nvidia,p3768-0000+p3767-0004-super` |
| Boot device | NVMe (`nvme0n1p1`) | ✅ `/` on `/dev/nvme0n1p1` ext4; ESP `nvme0n1p10` on `/boot/efi`. ⚠ The filesystem is 28 GiB (7340032×4 KiB) on a 237 GiB partition, not grown. Rootfs use is 1.0 GiB as flashed |
| BSP | L4T R36.4.4 / JetPack 6.2.1, meta-tegra scarthgap | ✅ tegra-* packages 36.4.4 |
| Kernel | 5.15.148-l4t-r36.4.4 | ✅ `5.15.148-l4t-r36.4.4-1012.12+gc8a82765359e`, SMP PREEMPT |
| DTB / power | `tegra234-p3768-0000+p3767-0004-nv-super.dtb`, nvpmodel `p3767_0004_super` | ✅ DTB comes from the bootloader (UEFI). extlinux has no `FDT` line and `/boot` has no `devicetree/` dir. compatible `nvidia,p3768-0000+p3767-0004-super`. `nvpmodel -q` = 25W (mode 1) |
| CPU | 6× Cortex-A78AE, max 1728 MHz in 25W; optional cap `edgeagentrt-cpufreq-cap` is off by default | ✅ cpus 0-5 online, max 1728 MHz. ✅ Stable under sustained llama.cpp CPU/GPU load at 1728 MHz with the **original devkit PSU** (2026-11-30 soak). ⚠ A non-original adapter hard-hung the board under that load (reset_reason `BPMPWDT`). Always use the original supply. See `docs/experiments/2026-11-30-cpu-hang-bisection.md` |
| RAM visible to Linux | ~3603 MB | ✅ 3602 MB (`free`), tegrastats 3603 MB |
| Swap / zram | none configured | ✅ none; `CONFIG_ZRAM=m` (module available, not loaded) |
| cgroup | systemd 255 (expect cgroup v2 unified) | ✅ cgroup2 at `/sys/fs/cgroup` (nsdelegate, memory_recursiveprot); controllers cpuset cpu io memory hugetlb pids; Default{CPU,Memory}Accounting=yes |
| PSI | enabled via `psi.cfg` fragment | ✅ `CONFIG_PSI=y`, not default-disabled. `/proc/pressure/{cpu,memory,io}` exist; idle avg10 is 0.00. `edgeagent-snapshot` reports all three with status `ok` |
| Watchdog | ARM SBSA watchdog | ✅ `/dev/watchdog0` (0600 root); systemd RuntimeWatchdogUSec=0, RebootWatchdogUSec=1min. Not fed by systemd yet (T09) |
| CUDA | 12.6 | ✅ cuda-cudart 12.6.68, libcublas/libcublasLt 12.6.1.4, `libcuda.so.1.1`. `llama-bench --list-devices` reports `CUDA0: Orin (3602 MiB, 3124 MiB free)` |
| TensorRT / DeepStream | — (added only for E4) | not installed in `edgeagentrt-image` (the old image had TensorRT 10.3.0.30 and DeepStream 7.1) |
| GPU device nodes | — | ✅ `/dev/nvmap`, `/dev/nvhost-{gpu,as-gpu,ctrl-gpu,tsg-gpu,…}` and `/dev/nvgpu/igpu0/{as,channel,ctrl,tsg,power}` are `root:video` 0660. Profiler/debug/sched nodes are `root:root`. `/dev/nvidia{0,ctl}` are 0666 (no `nvidia-modeset`, since there is no display stack). `/dev/dri/renderD128` is `root:render` 0666. `video` = gid 44, member `edgeagent-llm` |
| Python | 3.12 (no pip) | ✅ 3.12.12; asyncio/json/logging OK; `ai_worker` importable from site-packages. **No `sqlite3` module and no pip.** The `sqlite3` CLI 3.45.3 and `libsqlite3` are present for the C++ side |
| Userland | — | BusyBox 1.36.1 coreutils (no `head -1`, `stat -f`, `getent`, `ip -br`); devtools present: strace, gdbserver, htop, lsof, rsync, sqlite3. **No `systemd-analyze`**, so read boot time from `journalctl -b \| grep "Startup finished"` |
| Logging | — | ⚠ `/var/log` → `/var/volatile/log` (tmpfs); journal is volatile (9.3 MB in RAM) and lost on reboot. `CONFIG_PSTORE=y`, but `PSTORE_RAM=m` is not loaded, so `/sys/fs/pstore` is empty. A hard hang therefore leaves no on-device evidence (see the 2026-11-30 hang write-up) |
| VM sysctls | — | overcommit_memory=0, swappiness=60, min_free_kbytes=45056 |
| Thermal / fan | | ✅ zones cpu/gpu/cv0-2/soc0-2/tj (cv* read EAGAIN when idle). Idle is ≈ 47–50 °C, up to 60.5 °C under the llama.cpp soak. `pwm-fan` cooling device (max state 3), nvfancontrol running |
| Power rails (INA3221 hwmon) | | ✅ hwmon0 `ina3221` @ i2c 1-0040: in1 VDD_IN, in2 VDD_CPU_GPU_CV, in3 VDD_SOC |
| Boot time | — | ✅ 5.6 s kernel + 6.6 s userspace = **12.2 s** (old image: 16.2 s) |
| Idle memory of `edgeagentrt-image` | | ✅ `free`: 321 MB used / **3281 MB available**; tegrastats RAM 288 MB. Largest RSS: systemd 11 MB, udevd 10 MB, sshd 8 MB. 217 processes, 20 running services, agentd disabled. (Old image: 444 MB used / 3158 MB available, with the camera stack running). ⚠ After running models, the GGUF file stays in page cache and MemAvailable reads ~2.8 GB until caches are dropped (3304 MiB after `drop_caches`); record the cache state in memory baselines |
| Idle power | — | ✅ 30 s average (INA3221): VDD_IN **4.64 W**, VDD_CPU_GPU_CV 0.55 W, VDD_SOC 1.43 W. CPUs idle at 729.6 MHz, EMC 2133 MHz, GPU 305 MHz |
| Network | systemd-networkd DHCP on wired | ✅ `enP8p1s0` routable/configured (DHCP lease 192.168.0.200 from the LAN); Wi-Fi `wlP1p1s0` and `can0` unmanaged/off |
| EdgeAgentRT packages | edgeagentrt, edgeagentrt-ai-worker, llama-cpp, edgeagentrt-cpufreq-cap | ✅ All installed. `agentd` and `edgeagent-snapshot` are in `/usr/bin`; `/etc/edgeagentrt/policy.json` is `root:edgeagent` 0640; schemas are in `/usr/share/edgeagentrt/schemas`. Service accounts `edgeagent` (996), `edgeagent-ai` (995) and `edgeagent-llm` (994, +video) exist. llama.cpp is b12843 (`918fe468db`) |

## Inventory commands (read-only)

The target uses BusyBox coreutils, so use BusyBox-compatible flags (`head -n N`, not `head -N`).

```bash
cat /etc/os-release; uname -a
cat /proc/cmdline
cat /proc/device-tree/model; cat /boot/extlinux/extlinux.conf   # no FDT line: DTB comes from UEFI
findmnt /; lsblk
free -m; head -n 20 /proc/meminfo
cat /proc/swaps
df -h
opkg list-installed | grep -E 'cuda|tensorrt|l4t|nvpmodel|llama|edgeagentrt'
nvpmodel -q
grep cgroup /proc/mounts; cat /sys/fs/cgroup/cgroup.controllers
cat /proc/pressure/{cpu,memory,io}
edgeagent-snapshot --sample-ms 1000 --top 5
zcat /proc/config.gz | grep -E 'CONFIG_(PSI|MEMCG|CGROUP_BPF|SECCOMP_FILTER|ZRAM|ARM_SBSA_WATCHDOG)[ =]'
for z in /sys/class/thermal/thermal_zone*; do echo "$(cat $z/type) $(cat $z/temp)"; done
for f in /sys/class/hwmon/hwmon*/in*_label; do echo "$f: $(cat $f)"; done
ls -l /dev/nvmap /dev/nvhost-* /dev/nvidia* /dev/dri; ls -lR /dev/nvgpu
systemctl show -p RuntimeWatchdogUSec -p DefaultMemoryAccounting
readlink -f /var/log; journalctl --disk-usage
tegrastats --interval 1000 & sleep 5; kill %1
journalctl -b | grep 'Startup finished'; systemctl --failed   # no systemd-analyze in image
```

Full script: `tools/platform/s01-inventory.sh`. Run it on the board over ssh: `ssh root@<board> sh -s < tools/platform/s01-inventory.sh > docs/experiments/S01-....txt`. Supplementary boot-time and extlinux commands are at the end of the 2026-11-30 raw file.

## Follow-ups from this inventory

- **Crash evidence:** the board can hard-hang without leaving logs. Consider one or both of:
  - `VOLATILE_LOG_DIR = "no"` plus a journald size cap;
  - loading `ramoops` (pstore RAM) so a panic or hang leaves a record.
- **Rootfs size:** the 28 GiB ext4 sits on a 237 GiB partition. Grow it (resize2fs at first boot), or add a
  data partition before models, SQLite and benchmark data accumulate.
- **Python `sqlite3`:** not needed by the current design (SQLite stays in the C++ single writer, plan §4.3).
  Add `python3-sqlite3` only if ai_worker ever needs it.
- **Boot timing:** add `systemd-analyze` to the devtools packagegroup for boot-time breakdowns.
