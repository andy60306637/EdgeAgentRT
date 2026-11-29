SUMMARY = "EdgeAgentRT headless runtime image"
DESCRIPTION = "Console-only image for Jetson Orin Nano 4GB: systemd, CUDA, \
llama.cpp and the EdgeAgentRT runtime. No X11, Wayland or Weston."
LICENSE = "MIT"

inherit core-image

IMAGE_FEATURES += "ssh-server-openssh package-management"

CORE_IMAGE_BASE_INSTALL += "packagegroup-edgeagentrt"

# Development conveniences are added by yocto/kas/dev.yml, not here, so the
# release image stays free of debug-tweaks and debug tools.
