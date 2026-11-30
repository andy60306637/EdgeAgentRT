SUMMARY = "Optional boot-time CPU frequency cap for Jetson Orin Nano 4GB"
DESCRIPTION = "Off by default. When CPU_MAX_KHZ is set, caps the CPU clusters \
below the 25W top bin; a fallback for weaker power supplies, which hard-hang \
the board under sustained SIMD-heavy load at 1.728 GHz."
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
