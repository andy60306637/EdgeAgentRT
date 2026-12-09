SUMMARY = "EdgeAgentRT: event-driven embedded AI agent runtime"
HOMEPAGE = "https://github.com/andy60306637/EdgeAgentRT"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=89aea4e17d99a7cacdbeed46a0096b10"

# Development builds use externalsrc (yocto/kas/dev.yml), so no fetch happens.
# Release builds must override SRCREV with the tagged commit (no AUTOREV:
# reproducibility NFR). The all-zero placeholder only satisfies the parser and
# makes a non-externalsrc fetch fail loudly.
SRC_URI = "git://github.com/andy60306637/EdgeAgentRT.git;protocol=https;branch=main"
SRCREV ?= "0000000000000000000000000000000000000000"
PV = "0.0.1+git"

S = "${WORKDIR}/git"

inherit cmake pkgconfig systemd useradd python3-dir

# edgeagent-simapp (the simulated product, ${PN}-simapp): log4cplus, GStreamer, OpenSSL.
DEPENDS = "log4cplus gstreamer1.0 openssl libpcap sqlite3"

EXTRA_OECMAKE = " \
    -DEDGEAGENT_BUILD_TESTS=OFF \
    -DEDGEAGENT_SYSTEMD_UNITDIR=${systemd_system_unitdir} \
"

do_install:append() {
    install -d ${D}${PYTHON_SITEPACKAGES_DIR}
    cp -R --no-preserve=ownership ${S}/ai_worker ${D}${PYTHON_SITEPACKAGES_DIR}/
    find ${D}${PYTHON_SITEPACKAGES_DIR} -name '__pycache__' -prune -exec rm -rf {} +

    # Recovery policy: root-owned, group-readable; agentd can read it, never rewrite it.
    # Helper config: root only (ADR-21); agentd cannot read or change the helper's allow-list.
    install -d -m 0750 ${D}${sysconfdir}/edgeagentrt
    install -m 0640 ${S}/configs/recovery-policy.json ${D}${sysconfdir}/edgeagentrt/recovery-policy.json
    install -m 0600 ${S}/configs/helper.json ${D}${sysconfdir}/edgeagentrt/helper.json
    install -d ${D}${sysconfdir}/default
    install -m 0644 ${S}/configs/edgeagent-capture.default ${D}${sysconfdir}/default/edgeagent-capture
    chown root:edgeagent ${D}${sysconfdir}/edgeagentrt ${D}${sysconfdir}/edgeagentrt/recovery-policy.json
    chown root:root ${D}${sysconfdir}/edgeagentrt/helper.json
    # C1: applications agentd investigates (one file each; the simapp one ships with ${PN}-simapp).
    install -d -m 0750 ${D}${sysconfdir}/edgeagentrt/apps.d
    chown root:edgeagent ${D}${sysconfdir}/edgeagentrt/apps.d
    if [ -e ${D}${bindir}/edgeagent-simapp ]; then
        install -m 0640 ${S}/configs/apps.d/edgeagent-simapp.conf ${D}${sysconfdir}/edgeagentrt/apps.d/
        chown root:edgeagent ${D}${sysconfdir}/edgeagentrt/apps.d/edgeagent-simapp.conf
    fi
}

# Separate service accounts (plan §6.2): agentd, ai-worker, llama-server.
# The action-helper runs as root in a strict sandbox (ADR-21: no polkit on this image).
USERADD_PACKAGES = "${PN}"
GROUPADD_PARAM:${PN} = "--system edgeagent"
USERADD_PARAM:${PN} = " \
    --system --home-dir /var/lib/edgeagent --no-create-home --shell /sbin/nologin \
        --gid edgeagent edgeagent; \
    --system --no-create-home --shell /sbin/nologin --user-group edgeagent-ai; \
    --system --no-create-home --shell /sbin/nologin --user-group --groups video edgeagent-llm; \
    --system --no-create-home --shell /sbin/nologin --gid edgeagent edgeagent-cap; \
    --system --home-dir /var/lib/edgeagent-simapp --no-create-home --shell /sbin/nologin \
        --user-group --groups video edgeagent-simapp \
"
# edgeagent-llm joins "video" for CUDA: /dev/nvmap, /dev/nvhost-*-gpu and /dev/nvgpu/igpu0/*
# are root:video 0660 (verified on device 2026-11-29, docs/platform/environment.md).
# Profiler/debug nodes stay root-only, which is what we want.

PACKAGES =+ "${PN}-ai-worker ${PN}-simapp"

FILES:${PN} += " \
    ${systemd_system_unitdir}/agentd.service \
    ${systemd_system_unitdir}/edgeagent-helper.service \
    ${systemd_system_unitdir}/edgeagent-llm.service \
    ${systemd_system_unitdir}/edgeagent-capture.service \
    ${sysconfdir}/default/edgeagent-capture \
    ${sbindir}/edgeagent-helper \
    ${sbindir}/edgeagent-capture \
    ${datadir}/edgeagentrt \
"
CONFFILES:${PN} = "${sysconfdir}/edgeagentrt/recovery-policy.json ${sysconfdir}/edgeagentrt/helper.json \
                   ${sysconfdir}/default/edgeagent-capture"

# The simulated product (docs/design/sim-product-app.md). In the release image too (owner,
# 2026-12-02): with no root-owned scenario file it injects nothing.
FILES:${PN}-simapp = " \
    ${bindir}/edgeagent-simapp \
    ${libexecdir}/edgeagent-simapp \
    ${sysconfdir}/edgeagent-simapp \
    ${sysconfdir}/edgeagentrt/apps.d/edgeagent-simapp.conf \
    ${sysconfdir}/systemd/network/10-sim0.netdev \
    ${sysconfdir}/systemd/network/10-sim0.network \
    ${systemd_system_unitdir}/edgeagent-simapp.service \
"
CONFFILES:${PN}-simapp = "${sysconfdir}/edgeagent-simapp/app.conf ${sysconfdir}/edgeagentrt/apps.d/edgeagent-simapp.conf"
# videotestsrc: the fallback without a camera; coreelements (fakesink) is in gstreamer1.0.
# openssl-bin: tls-init creates the per-device key. dummy: the sim0 interface.
RDEPENDS:${PN}-simapp = " \
    ${PN} \
    gstreamer1.0 \
    gstreamer1.0-plugins-base-videotestsrc \
    openssl-bin \
"
RRECOMMENDS:${PN}-simapp = "kernel-module-dummy"
SYSTEMD_PACKAGES = "${PN} ${PN}-simapp"
SYSTEMD_SERVICE:${PN}-simapp = "edgeagent-simapp.service"
SYSTEMD_AUTO_ENABLE:${PN}-simapp = "enable"

FILES:${PN}-ai-worker = "${PYTHON_SITEPACKAGES_DIR}/ai_worker"
RDEPENDS:${PN}-ai-worker = " \
    python3-core \
    python3-json \
    python3-logging \
    python3-netclient \
    python3-asyncio \
"

SYSTEMD_SERVICE:${PN} = "agentd.service edgeagent-helper.service edgeagent-capture.service"
# edgeagent-llm.service is installed but never enabled: agentd starts it on demand (T06).
# Type=notify with a thread-aware watchdog since T09 (2026-12-01): enabled at boot.
# Experiments that run their own agentd stop this unit first.
SYSTEMD_AUTO_ENABLE:${PN} = "enable"
