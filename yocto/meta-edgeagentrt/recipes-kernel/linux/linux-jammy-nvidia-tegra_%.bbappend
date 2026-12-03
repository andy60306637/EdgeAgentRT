# Kernel config fragments for EdgeAgentRT observability.
# The stock L4T R36.4.4 config has "# CONFIG_PSI is not set" (checked 2026-11-29).
FILESEXTRAPATHS:prepend := "${THISDIR}/files:"

SRC_URI += "file://psi.cfg file://netem.cfg"
