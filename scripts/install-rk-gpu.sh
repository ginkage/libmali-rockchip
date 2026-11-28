#!/bin/sh
# SPDX-License-Identifier: MIT
# Install the RK3588 vendor GPU stack on Armbian (edge kernel) from the latest GitHub releases:
# mali-valhall-g610-dkms (Mali kbase), libmali-valhall-g610-g29p1 (libmali, its glvnd EGL vendor and
# the WSI layer), mesa-cix's Mesa (Armbian's, plus zink for desktop GL on libmali, replacing the installed
# Mesa packages) and xwayland +cixmali. Then switch to the vendor stack; reboot to use it. The kernel needs
# mali-dkms's kernel-patches (0002 and 0003). Nothing here depends on the running kernel, so it also
# runs in an image build's chroot (Armbian's customize-image.sh, with -y).
#   sh install-rk-gpu.sh [-n] [-y]   -n: dry run (shows what apt would do, changes nothing)
#                                    -y: no confirmation
set -eu
dry=; yes=
for a; do case $a in -n) dry=1 ;; -y) yes=-y ;; *) echo "usage: $0 [-n] [-y]" >&2; exit 1 ;; esac; done
[ -n "$dry" ] || [ "$(id -u)" = 0 ] || exec sudo sh "$0" "$@"
dir=$(mktemp -d); trap 'rm -rf "$dir"' EXIT
chmod 755 "$dir"   # apt reads local debs as _apt: mktemp's 0700 makes it fall back to root, with a warning
fetch() { # repo, asset regex: download the newest release asset matching it (one API request per repo)
	[ -e "$dir/.$1" ] || curl -fsSL "https://api.github.com/repos/ginkage/$1/releases?per_page=100" | grep -o 'https://[^"]*\.deb' > "$dir/.$1"
	url=$(grep -E "/$2" "$dir/.$1" | head -1)
	[ -n "$url" ] || { echo "no $2 in ginkage/$1 releases" >&2; exit 1; }
	f="$dir/$(echo "${url##*/}" | sed 's/%2B/+/g')"
	curl -fsSL -o "$f" "$url"; chmod 644 "$f"
}
fetch mali-dkms 'mali-valhall-g610-dkms_'; fetch libmali-rockchip 'libmali-valhall-g610-g29p1_'; fetch xserver 'xwayland_24\.'
for p in $(dpkg-query -W -f '${db:Status-Abbrev} ${Package} ${source:Package}\n' | awk '$1 == "ii" && $3 == "mesa" {print $2}'); do
	# every installed binary of the Mesa source (they are version-locked together), in mesa-cix's build
	# (+cix, for both SoCs; older +rk releases are mesaaco's Mesa)
	fetch mesa-cix "${p%%:*}_[^/]*%2Bcix"
done
# DKMS builds the module for every kernel with headers: Armbian's package, at the installed kernel's version.
# The kernel package names the branch: /etc/armbian-release has no BRANCH until the first boot.
. /etc/armbian-release
img=$(dpkg-query -W -f '${db:Status-Abbrev} ${Package}\n' "linux-image-*-$LINUXFAMILY" 2>/dev/null | awk '$1 ~ /^.i/ {print $2; exit}')
h=linux-headers-${img#linux-image-}
hdr=; dpkg-query -W -f '${db:Status-Abbrev}' "$h" 2>/dev/null | grep -q '^.i' || hdr="$h=$(dpkg-query -W -f '${Version}' "$img")"
if [ -n "$dry" ]; then ls "$dir"; apt-get -s install $hdr "$dir"/*.deb | grep -E '^(Inst|Remv)|upgraded'; exit; fi
# Keep these builds: a newer distro Mesa or Xwayland would otherwise replace them (and drop the Mali changes).
printf 'Package: src:mesa\nPin: version /\\+cix/\nPin-Priority: 1001\n\nPackage: xwayland\nPin: version /\\+cixmali/\nPin-Priority: 1001\n' > /etc/apt/preferences.d/rk-gpu.pref
# --allow-downgrades: Armbian may have rebuilt the same Mesa with a higher revision.
apt-get install $yes --allow-downgrades $hdr "$dir"/*.deb
mali-switch mali && echo "Reboot to start the vendor stack (sudo mali-switch panthor + reboot switches back)."
