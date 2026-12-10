# Kernel leak in the Argus camera path: host1x-fence backport

Date: 2026-12-10. Board: Jetson Orin Nano 4GB, `edgeagentrt-image` 624c06f, kernel
5.15.148-l4t-r36.4.4, IMX219 on CAM1 at 1920×1080, 30 fps (`edgeagent-simapp`).

## The leak

With the camera streaming, the kmalloc-256 slab grows by one object per frame and is never freed:
- After E4 and 25.6 h of uptime: 2,728,416 objects, and `SUnreclaim` was 737 MB.
- The rate between two samples 23.4 h apart: 29.6 objects/s, which is one per frame at 30 fps.
- That is about 630 MB a day. On a 4 GB board it runs a long camera run out of memory, which
  happened once on 2026-12-09.

NVIDIA's forum has the same report for r36.4 ("Kernel memory leak per-frame with Argus cameras").
NVIDIA's answer there was that the fence leak fix is in the rel-36 code line.

## The fix

In linux-nv-oot it is commit `03dd3ecc` "gpu: host1x-fence: Fix fence leak in fence_extract":
- The `FENCE_EXTRACT` ioctl put the fence only on its error path. The fix adds
  `dma_fence_put(fence)` on the success path.
- It is in tag `jetson_36.5`, not in `jetson_36.4.4` or `jetson_36.4.7` (checked with
  `git merge-base`). The source built for this image (`nvidia-kernel-oot` 36.4.4) does not have it.

**Backported here:**
- `yocto/meta-edgeagentrt/recipes-kernel/nvidia-kernel-oot/nvidia-kernel-oot_36.4.4.bbappend`;
- the patch file `files/0001-host1x-fence-Fix-fence-leak-in-fence_extract.patch`.

Only `host1x-fence.ko` changes. The vermagic is the same as the running kernel's, so the module
can be swapped without a reflash.

**On the board:**
- The rebuilt, stripped module (sha256 `ab7ebfce…`) replaced
  `/lib/modules/5.15.148-l4t-r36.4.4-1012.12+gc8a82765359e/updates/drivers/gpu/host1x-fence/host1x-fence.ko`.
- The original (sha256 `d15e00b7…`) is kept at `/root/host1x-fence.ko.orig-36.4.4`.
- The board was then rebooted.
- The next image build includes the patch through the bbappend.

## Check after the fix

The camera streamed at 30 fps. kmalloc-256 objects and `SUnreclaim` were sampled once a minute:

| Uptime (s) | kmalloc-256 objects | SUnreclaim (kB) | simapp fps |
|---|---|---|---|
| 68 | 10,704 | 56,044 | 29.9 |
| 189 | 10,684 | 56,664 | 29.3 |
| 310 | 10,730 | 56,796 | 29.5 |
| 431 | 10,767 | 57,196 | 29.8 |
| 552 | 10,722 | 57,076 | 29.9 |
| 673 | 10,656 | 57,176 | 30.0 |

The figures:
- **Without the fix:** 10 minutes would have added about 17,800 objects.
- **With the fix:** the count moved within about ±100.
- **Camera:** it kept 29.3–30.0 fps, and `nvargus-daemon` and simapp ran normally.

E5's 72 h soak records kmalloc-256 throughout and is the long-run check.

**To undo:** copy `/root/host1x-fence.ko.orig-36.4.4` back over the module and reboot.

**Not included:** linux-nv-oot `8d112b32` ("vi5: fix vi5_channel_error_recover memory leak",
`jetson_36.5`). It fixes a leak on the VI error-recovery path, not per frame, and is left for the
move to R36.5.
