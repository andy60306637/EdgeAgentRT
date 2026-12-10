# Argus camera path leaks one kmalloc-256 object per frame on L4T R36.4.4 (about 630 MB a day at
# 30 fps): host1x-fence's FENCE_EXTRACT ioctl never drops its fence reference on success.
# NVIDIA's fix is in linux-nv-oot jetson_36.5; drop this when moving to R36.5 or later.
FILESEXTRAPATHS:prepend := "${THISDIR}/files:"
SRC_URI += "file://0001-host1x-fence-Fix-fence-leak-in-fence_extract.patch"
