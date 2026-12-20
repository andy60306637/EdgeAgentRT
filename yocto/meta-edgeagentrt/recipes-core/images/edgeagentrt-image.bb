SUMMARY = "EdgeAgentRT headless runtime image"
DESCRIPTION = "Console-only image for Jetson Orin Nano 4GB: systemd, CUDA, \
llama.cpp and the EdgeAgentRT runtime. No X11, Wayland or Weston."
LICENSE = "MIT"

inherit core-image

IMAGE_FEATURES += "ssh-server-openssh package-management"

CORE_IMAGE_BASE_INSTALL += "packagegroup-edgeagentrt"

# Development conveniences are added by yocto/kas/dev.yml, not here, so the
# release image stays free of debug tools.

# Root's first login sets its password (owner decision, 2026-12-20). Root ships
# with an empty password that is already expired, so the first login, on the
# console or over SSH, must choose one before anything else. PAM accepts the
# empty password only while that change is forced (pam_unix nullresetok, not
# nullok): once a password is set, an empty one is refused everywhere, also if
# it is later cleared with `passwd -d`. sshd hands empty passwords to PAM only
# with PermitEmptyPasswords. Root may log in over SSH with a password or a key.
IMAGE_FEATURES += "empty-root-password allow-root-login"
ROOTFS_POSTPROCESS_COMMAND += "edgeagentrt_root_first_login "

edgeagentrt_root_first_login () {
	shadow=${IMAGE_ROOTFS}${sysconfdir}/shadow
	grep -q '^root::' $shadow || bbfatal "edgeagentrt_root_first_login: root's password field in $shadow is not empty"
	# Field 3 = 0: the password must be changed at the next login (shadow(5)).
	sed -i 's/^root::[0-9]*:/root::0:/' $shadow
	grep -q '^root::0:' $shadow || bbfatal "edgeagentrt_root_first_login: could not expire root's password"

	found=0
	for f in ${IMAGE_ROOTFS}${sysconfdir}/pam.d/*; do
		[ -f "$f" ] || continue
		if grep -Eq 'pam_unix\.so.*\bnullok(_secure)?\b' "$f"; then
			sed -i -E '/pam_unix\.so/ s/\bnullok(_secure)?\b/nullresetok/' "$f"
			found=1
		fi
	done
	grep -q 'pam_unix\.so.*\bnullresetok\b' ${IMAGE_ROOTFS}${sysconfdir}/pam.d/common-auth || \
		bbfatal "edgeagentrt_root_first_login: common-auth does not use pam_unix nullresetok"

	for config in sshd_config sshd_config_readonly; do
		if [ -e ${IMAGE_ROOTFS}${sysconfdir}/ssh/$config ]; then
			sed -i 's/^[#[:space:]]*PermitEmptyPasswords.*/PermitEmptyPasswords yes/' ${IMAGE_ROOTFS}${sysconfdir}/ssh/$config
		fi
	done
	grep -q '^PermitEmptyPasswords yes' ${IMAGE_ROOTFS}${sysconfdir}/ssh/sshd_config || \
		bbfatal "edgeagentrt_root_first_login: sshd_config has no PermitEmptyPasswords line"
}
