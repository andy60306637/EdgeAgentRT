SUMMARY = "EdgeAgentRT runtime and platform packages"
LICENSE = "MIT"

PACKAGE_ARCH = "${TUNE_PKGARCH}"

inherit packagegroup

PACKAGES = "${PN} ${PN}-devtools"

RDEPENDS:${PN} = " \
    edgeagentrt \
    edgeagentrt-ai-worker \
    edgeagentrt-simapp \
    llama-cpp \
    tegra-tools-tegrastats \
    tegra-nvpmodel \
    edgeagentrt-cpufreq-cap \
    procps \
    util-linux \
    sqlite3 \
    edgeagentrt-journald-conf \
    kernel-module-dummy \
    iproute2 \
    iproute2-ss \
    ethtool \
    iputils-ping \
    curl \
    gstreamer1.0 \
    gstreamer1.0-plugins-base \
    gstreamer1.0-plugins-nvarguscamerasrc \
    gstreamer1.0-plugins-nvvidconv \
    tegra-argus-daemon \
    tegra-libraries-camera \
    v4l-utils \
"

# Pulled in only by the dev kas overlay.
RDEPENDS:${PN}-devtools = " \
    strace \
    gdbserver \
    htop \
    lsof \
    sysstat \
    python3-unittest \
    nfs-utils-client \
    rsync \
    tcpdump \
    iproute2-tc \
    kernel-module-sch-netem \
"
