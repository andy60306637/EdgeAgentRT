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
"
