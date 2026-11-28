#!/bin/sh
# SPDX-License-Identifier: MIT
# Install the RK3588 vendor GPU stack on Armbian (edge kernel) from the latest GitHub releases:
# mali-valhall-g610-dkms (Mali kbase), libmali-valhall-g610-g29p1 (libmali, its glvnd EGL vendor and
# the WSI layer), mesa-cix's Rockchip build (zink for desktop GL, replacing the installed Mesa
# packages) and xwayland +cixmali. Then switch to the vendor stack; reboot to use it.
#   sh install-rk-gpu.sh [-n]      -n: dry run (shows what apt would do, changes nothing)
set -eu
dry=; [ "${1:-}" = -n ] && dry=1
# The vendor stack needs two kernel patches from mali-dkms (kernel-patches/): with panthor out of the
# way, the display controller's render node is the only one, and libmali and the WSI layer allocate
# from the uncached dma-buf heap.
missing=
for r in /sys/class/drm/renderD*; do
	if [ "$(basename "$(readlink -f "$r/device/driver")")" = rockchip-drm ]; then render=1; fi
done
[ -n "${render:-}" ] || missing="$missing 0002-drm-rockchip-expose-render-node"
[ -e /dev/dma_heap/system-uncached ] || missing="$missing 0003-dma-buf-system-heap-add-system-uncached"
if [ -n "$missing" ]; then
	echo "This kernel lacks mali-dkms's patches:$missing" >&2
	echo "(https://github.com/ginkage/mali-dkms/tree/main/kernel-patches): build the kernel with them first." >&2
	exit 1
fi
[ -n "$dry" ] || [ "$(id -u)" = 0 ] || exec sudo sh "$0" "$@"
dir=$(mktemp -d); trap 'rm -rf "$dir"' EXIT
chmod 755 "$dir"   # apt reads local debs as _apt: mktemp's 0700 makes it fall back to root, with a warning
fetch() { # repo, asset regex: download the newest release asset matching it
	url=$(curl -fsSL "https://api.github.com/repos/ginkage/$1/releases?per_page=100" | grep -o 'https://[^"]*\.deb' | grep -E "/$2" | head -1)
	[ -n "$url" ] || { echo "no $2 in ginkage/$1 releases" >&2; exit 1; }
	f="$dir/$(echo "${url##*/}" | sed 's/%2B/+/g')"
	curl -fsSL -o "$f" "$url"; chmod 644 "$f"
}
fetch mali-dkms 'mali-valhall-g610-dkms_'; fetch libmali-rockchip 'libmali-valhall-g610-g29p1_'; fetch xserver 'xwayland_24\.'
for p in $(dpkg-query -W -f '${db:Status-Abbrev} ${Package} ${source:Package}\n' | awk '$1 == "ii" && $3 == "mesa" {print $2}'); do
	# every installed binary of the Mesa source (they are version-locked together), in mesa-cix's
	# Rockchip build (+rk; the CIX build is +cix)
	fetch mesa-cix "${p%%:*}_[^/]*%2Brk"
done
# The standalone WSI layer package diverts the layer libmali bundles: libmali's goes with mali-switch.
remove=; dpkg-query -W -f '${db:Status-Abbrev}' libvulkan-wsi-layer 2>/dev/null | grep -q '^ii' && remove=libvulkan-wsi-layer-
# DKMS needs the running kernel's headers: Armbian's package, at the installed kernel's version.
. /etc/armbian-release
hdr=; [ -d "/lib/modules/$(uname -r)/build" ] || hdr="linux-headers-$BRANCH-$LINUXFAMILY=$(dpkg-query -W -f '${Version}' "linux-image-$BRANCH-$LINUXFAMILY")"
if [ -n "$dry" ]; then ls "$dir"; apt-get -s install $hdr $remove "$dir"/*.deb | grep -E '^(Inst|Remv)|upgraded'; exit; fi
# Keep these builds: a newer distro Mesa or Xwayland would otherwise replace them (and drop the Mali changes).
printf 'Package: src:mesa\nPin: version /\\+rk/\nPin-Priority: 1001\n\nPackage: xwayland\nPin: version /\\+cixmali/\nPin-Priority: 1001\n' > /etc/apt/preferences.d/rk-gpu.pref
apt-get install $hdr $remove "$dir"/*.deb
mali-switch mali && echo "Reboot to start the vendor stack (sudo mali-switch panthor + reboot switches back)."
