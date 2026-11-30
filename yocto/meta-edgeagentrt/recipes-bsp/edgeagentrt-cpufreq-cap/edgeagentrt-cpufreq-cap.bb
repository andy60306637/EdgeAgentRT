SUMMARY = "Boot-time CPU frequency cap for Jetson Orin Nano 4GB stability"
DESCRIPTION = "Caps the CPU clusters below the 25W top bin (1.728 GHz), where \
sustained SIMD-heavy load hard-hangs the module (BPMP watchdog reset)."
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10"

SRC_URI = " \
    file://edgeagentrt-cpufreq-cap.sh \
    file://edgeagentrt-cpufreq-cap.service \
    file://edgeagentrt-cpufreq-cap.default \
"
S = "${WORKDIR}"

inherit systemd allarch

do_install() {
    install -D -m 0755 ${S}/edgeagentrt-cpufreq-cap.sh ${D}${sbindir}/edgeagentrt-cpufreq-cap
    install -D -m 0644 ${S}/edgeagentrt-cpufreq-cap.service ${D}${systemd_system_unitdir}/edgeagentrt-cpufreq-cap.service
    install -D -m 0644 ${S}/edgeagentrt-cpufreq-cap.default ${D}${sysconfdir}/default/edgeagentrt-cpufreq-cap
}

SYSTEMD_SERVICE:${PN} = "edgeagentrt-cpufreq-cap.service"
SYSTEMD_AUTO_ENABLE:${PN} = "enable"
CONFFILES:${PN} = "${sysconfdir}/default/edgeagentrt-cpufreq-cap"
