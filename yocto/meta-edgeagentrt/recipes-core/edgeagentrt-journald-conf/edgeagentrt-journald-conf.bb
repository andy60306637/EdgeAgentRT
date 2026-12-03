SUMMARY = "EdgeAgentRT journald settings: persistent journal with a size cap"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://10-edgeagentrt.conf"
S = "${WORKDIR}"

inherit allarch

do_install() {
    install -d ${D}${systemd_unitdir}/journald.conf.d
    install -m 0644 ${WORKDIR}/10-edgeagentrt.conf ${D}${systemd_unitdir}/journald.conf.d/
}

FILES:${PN} = "${systemd_unitdir}/journald.conf.d/10-edgeagentrt.conf"
